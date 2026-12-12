// Copyright (c) 2026 The Namecoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <names/state_commitment.h>

#include <crypto/common.h>
#include <hash.h>
#include <names/common.h>

#include <algorithm>
#include <cassert>
#include <limits>
#include <stdexcept>
#include <utility>

namespace name_state::detail
{

enum class NodeKind
{
    LEAF,
    EXTENSION,
    BRANCH,
};

struct BucketEntry
{
    RawName name;
    uint256 record_hash;
    Record record;
};

struct RadixNode
{
    NodeKind kind;
    uint256 hash;

    // Leaf.
    uint256 key;
    std::vector<BucketEntry> bucket;

    // Extension.  The child is always a branch.
    std::vector<bool> prefix;
    std::shared_ptr<const RadixNode> child;

    // Branch.
    std::shared_ptr<const RadixNode> left;
    std::shared_ptr<const RadixNode> right;
};

} // namespace name_state::detail

namespace name_state
{
namespace
{

using detail::BucketEntry;
using detail::NodeKind;
using detail::RadixNode;
using NodePtr = std::shared_ptr<const RadixNode>;

void AppendU16(std::vector<unsigned char>& out, uint16_t value)
{
    out.push_back(static_cast<unsigned char>(value));
    out.push_back(static_cast<unsigned char>(value >> 8));
}

void AppendU32(std::vector<unsigned char>& out, uint32_t value)
{
    out.push_back(static_cast<unsigned char>(value));
    out.push_back(static_cast<unsigned char>(value >> 8));
    out.push_back(static_cast<unsigned char>(value >> 16));
    out.push_back(static_cast<unsigned char>(value >> 24));
}

void AppendHash(std::vector<unsigned char>& out, const uint256& hash)
{
    out.insert(out.end(), hash.begin(), hash.end());
}

uint256 TaggedHash(const char (&tag)[9], std::span<const unsigned char> body)
{
    CHash256 hasher;
    hasher.Write({reinterpret_cast<const unsigned char*>(tag), 8});
    hasher.Write(body);
    uint256 result;
    hasher.Finalize(result);
    return result;
}

std::optional<size_t> RecordBodySize(const Record& record)
{
    if (record.value.size() > std::numeric_limits<uint32_t>::max()
        || record.owner_script.size() > std::numeric_limits<uint32_t>::max()) {
        return std::nullopt;
    }
    return 4 + 32 + 4 + 4 + record.value.size() + 4 + record.owner_script.size();
}

std::vector<unsigned char> SerializeRecordBody(const Record& record)
{
    const auto size{RecordBodySize(record)};
    if (!size) throw std::invalid_argument{"oversized name-state record"};

    std::vector<unsigned char> out;
    out.reserve(*size);
    AppendU32(out, record.update_height);
    AppendHash(out, record.update_outpoint.hash.ToUint256());
    AppendU32(out, record.update_outpoint.n);
    AppendU32(out, static_cast<uint32_t>(record.value.size()));
    out.insert(out.end(), record.value.begin(), record.value.end());
    AppendU32(out, static_cast<uint32_t>(record.owner_script.size()));
    out.insert(out.end(), record.owner_script.begin(), record.owner_script.end());
    assert(out.size() == *size);
    return out;
}

uint256 HashRecordBody(std::span<const unsigned char> body)
{
    return TaggedHash("NMC1RCRD", body);
}

std::vector<unsigned char> SerializeLeaf(
    const uint256& key, const std::vector<BucketEntry>& bucket)
{
    assert(!bucket.empty());
    assert(bucket.size() <= std::numeric_limits<uint32_t>::max());
    std::vector<unsigned char> out;
    AppendHash(out, key);
    AppendU32(out, static_cast<uint32_t>(bucket.size()));
    for (const auto& entry : bucket) {
        assert(entry.name.size() <= std::numeric_limits<uint32_t>::max());
        AppendU32(out, static_cast<uint32_t>(entry.name.size()));
        out.insert(out.end(), entry.name.begin(), entry.name.end());
        AppendHash(out, entry.record_hash);
    }
    return out;
}

uint256 HashLeaf(const uint256& key, const std::vector<BucketEntry>& bucket)
{
    const auto leaf{SerializeLeaf(key, bucket)};
    return TaggedHash("NMC1LEAF", leaf);
}

bool KeyBit(const uint256& key, unsigned depth)
{
    assert(depth < 256);
    return (key.begin()[depth / 8] & (0x80U >> (depth % 8))) != 0;
}

std::vector<unsigned char> PackBits(const std::vector<bool>& bits)
{
    assert(!bits.empty());
    std::vector<unsigned char> packed((bits.size() + 7) / 8, 0);
    for (size_t i{0}; i < bits.size(); ++i) {
        if (bits[i]) packed[i / 8] |= 0x80U >> (i % 8);
    }
    return packed;
}

std::vector<bool> KeyBits(const uint256& key, unsigned begin, unsigned length)
{
    assert(begin <= 256 && length <= 256 - begin);
    std::vector<bool> bits;
    bits.reserve(length);
    for (unsigned i{0}; i < length; ++i) bits.push_back(KeyBit(key, begin + i));
    return bits;
}

uint256 HashExtension(const std::vector<bool>& prefix, const uint256& child)
{
    assert(!prefix.empty());
    assert(prefix.size() <= std::numeric_limits<uint16_t>::max());
    std::vector<unsigned char> body;
    AppendU16(body, static_cast<uint16_t>(prefix.size()));
    const auto packed{PackBits(prefix)};
    body.insert(body.end(), packed.begin(), packed.end());
    AppendHash(body, child);
    return TaggedHash("NMC1EXTN", body);
}

uint256 HashBranch(const uint256& left, const uint256& right)
{
    assert(!left.IsNull());
    assert(!right.IsNull());
    std::vector<unsigned char> body;
    body.reserve(64);
    AppendHash(body, left);
    AppendHash(body, right);
    return TaggedHash("NMC1BRCH", body);
}

NodePtr MakeLeaf(const uint256& key, std::vector<BucketEntry> bucket)
{
    assert(!bucket.empty());
    auto node{std::make_shared<RadixNode>()};
    node->kind = NodeKind::LEAF;
    node->key = key;
    node->bucket = std::move(bucket);
    node->hash = HashLeaf(node->key, node->bucket);
    return node;
}

NodePtr MakeExtension(std::vector<bool> prefix, NodePtr child)
{
    assert(!prefix.empty());
    assert(child && child->kind == NodeKind::BRANCH);
    auto node{std::make_shared<RadixNode>()};
    node->kind = NodeKind::EXTENSION;
    node->prefix = std::move(prefix);
    node->child = std::move(child);
    node->hash = HashExtension(node->prefix, node->child->hash);
    return node;
}

NodePtr MakeBranch(NodePtr left, NodePtr right)
{
    assert(left && right);
    auto node{std::make_shared<RadixNode>()};
    node->kind = NodeKind::BRANCH;
    node->left = std::move(left);
    node->right = std::move(right);
    node->hash = HashBranch(node->left->hash, node->right->hash);
    return node;
}

NodePtr MakeSingleEntryLeaf(
    const uint256& key, const RawName& name, const Record& record)
{
    return MakeLeaf(key, {{name, HashRecord(record), record}});
}

bool MatchesPrefix(
    const uint256& key, unsigned depth, const std::vector<bool>& prefix)
{
    assert(depth <= 256 && prefix.size() <= 256 - depth);
    for (size_t i{0}; i < prefix.size(); ++i) {
        if (KeyBit(key, depth + i) != prefix[i]) return false;
    }
    return true;
}

unsigned CommonPrefixLength(
    const uint256& a, const uint256& b, unsigned depth)
{
    while (depth < 256 && KeyBit(a, depth) == KeyBit(b, depth)) ++depth;
    return depth;
}

NodePtr WrapBranch(
    const uint256& key, unsigned depth, unsigned split, NodePtr branch)
{
    assert(depth <= split && split < 256);
    assert(branch && branch->kind == NodeKind::BRANCH);
    if (depth == split) return branch;
    return MakeExtension(KeyBits(key, depth, split - depth), std::move(branch));
}

const BucketEntry* FindEntry(
    const NodePtr& node, const uint256& key, const RawName& name,
    unsigned depth = 0)
{
    if (!node) return nullptr;
    switch (node->kind) {
    case NodeKind::LEAF: {
        if (node->key != key) return nullptr;
        const auto it{std::lower_bound(
            node->bucket.begin(), node->bucket.end(), name,
            [](const BucketEntry& entry, const RawName& value) {
                return entry.name < value;
            })};
        if (it == node->bucket.end() || it->name != name) return nullptr;
        return &*it;
    }
    case NodeKind::EXTENSION:
        if (!MatchesPrefix(key, depth, node->prefix)) return nullptr;
        return FindEntry(node->child, key, name, depth + node->prefix.size());
    case NodeKind::BRANCH:
        assert(depth < 256);
        return FindEntry(
            KeyBit(key, depth) ? node->right : node->left,
            key, name, depth + 1);
    }
    assert(false);
}

} // anonymous namespace

Record Record::FromNameData(const CNameData& data)
{
    return Record{
        static_cast<uint32_t>(data.getHeight()),
        data.getUpdateOutpoint(),
        data.getValue(),
        data.getAddress(),
    };
}

uint256 KeyForName(std::span<const unsigned char> raw_name)
{
    CHash256 hasher;
    hasher.Write(raw_name);
    uint256 result;
    hasher.Finalize(result);
    return result;
}

uint256 HashRecord(const Record& record)
{
    const auto body{SerializeRecordBody(record)};
    return HashRecordBody(body);
}

RadixTree::RadixTree(KeyFunction key_function)
    : m_key_function{key_function ? std::move(key_function) : KeyFunction{KeyForName}}
{
}

uint256 RadixTree::GetRoot() const
{
    return m_root ? m_root->hash : uint256::ZERO;
}

bool RadixTree::Set(const RawName& raw_name, const Record& record)
{
    if (raw_name.size() > std::numeric_limits<uint32_t>::max()
        || !RecordBodySize(record)) {
        return false;
    }

    const uint256 key{m_key_function(raw_name)};
    bool inserted{false};

    std::function<NodePtr(const NodePtr&, unsigned)> insert;
    insert = [&](const NodePtr& node, unsigned depth) -> NodePtr {
        if (!node) {
            inserted = true;
            return MakeSingleEntryLeaf(key, raw_name, record);
        }

        switch (node->kind) {
        case NodeKind::LEAF: {
            if (node->key == key) {
                auto bucket{node->bucket};
                const auto it{std::lower_bound(
                    bucket.begin(), bucket.end(), raw_name,
                    [](const BucketEntry& entry, const RawName& value) {
                        return entry.name < value;
                    })};
                const BucketEntry replacement{raw_name, HashRecord(record), record};
                if (it != bucket.end() && it->name == raw_name) {
                    *it = replacement;
                } else {
                    bucket.insert(it, replacement);
                    inserted = true;
                }
                return MakeLeaf(key, std::move(bucket));
            }

            const unsigned split{CommonPrefixLength(key, node->key, depth)};
            assert(split < 256);
            auto new_leaf{MakeSingleEntryLeaf(key, raw_name, record)};
            NodePtr branch;
            if (KeyBit(key, split)) {
                branch = MakeBranch(node, new_leaf);
            } else {
                branch = MakeBranch(new_leaf, node);
            }
            inserted = true;
            return WrapBranch(key, depth, split, std::move(branch));
        }
        case NodeKind::EXTENSION: {
            unsigned common{0};
            while (common < node->prefix.size()
                   && KeyBit(key, depth + common) == node->prefix[common]) {
                ++common;
            }
            if (common == node->prefix.size()) {
                auto child{insert(node->child, depth + common)};
                return MakeExtension(node->prefix, std::move(child));
            }

            const unsigned split{depth + common};
            auto new_leaf{MakeSingleEntryLeaf(key, raw_name, record)};
            std::vector<bool> remaining(
                node->prefix.begin() + common + 1, node->prefix.end());
            NodePtr old_child{node->child};
            if (!remaining.empty()) {
                old_child = MakeExtension(std::move(remaining), std::move(old_child));
            }

            NodePtr branch;
            if (KeyBit(key, split)) {
                branch = MakeBranch(old_child, new_leaf);
            } else {
                branch = MakeBranch(new_leaf, old_child);
            }
            inserted = true;

            if (common == 0) return branch;
            std::vector<bool> prefix(
                node->prefix.begin(), node->prefix.begin() + common);
            return MakeExtension(std::move(prefix), std::move(branch));
        }
        case NodeKind::BRANCH: {
            assert(depth < 256);
            if (KeyBit(key, depth)) {
                return MakeBranch(node->left, insert(node->right, depth + 1));
            }
            return MakeBranch(insert(node->left, depth + 1), node->right);
        }
        }
        assert(false);
    };

    m_root = insert(m_root, 0);
    if (inserted) ++m_size;
    return true;
}

bool RadixTree::Erase(const RawName& raw_name)
{
    if (!m_root) return false;
    const uint256 key{m_key_function(raw_name)};
    bool erased{false};

    std::function<NodePtr(const NodePtr&, unsigned)> erase;
    erase = [&](const NodePtr& node, unsigned depth) -> NodePtr {
        assert(node);
        switch (node->kind) {
        case NodeKind::LEAF: {
            if (node->key != key) return node;
            const auto it{std::lower_bound(
                node->bucket.begin(), node->bucket.end(), raw_name,
                [](const BucketEntry& entry, const RawName& value) {
                    return entry.name < value;
                })};
            if (it == node->bucket.end() || it->name != raw_name) return node;
            erased = true;
            if (node->bucket.size() == 1) return nullptr;
            auto bucket{node->bucket};
            bucket.erase(bucket.begin() + (it - node->bucket.begin()));
            return MakeLeaf(key, std::move(bucket));
        }
        case NodeKind::EXTENSION: {
            if (!MatchesPrefix(key, depth, node->prefix)) return node;
            auto child{erase(node->child, depth + node->prefix.size())};
            if (!erased || child == node->child) return node;
            assert(child);
            if (child->kind == NodeKind::LEAF) return child;
            if (child->kind == NodeKind::EXTENSION) {
                auto prefix{node->prefix};
                prefix.insert(prefix.end(), child->prefix.begin(), child->prefix.end());
                return MakeExtension(std::move(prefix), child->child);
            }
            return MakeExtension(node->prefix, std::move(child));
        }
        case NodeKind::BRANCH: {
            assert(depth < 256);
            const bool right{KeyBit(key, depth)};
            auto selected{erase(right ? node->right : node->left, depth + 1)};
            if (!erased || selected == (right ? node->right : node->left)) return node;
            const auto& other{right ? node->left : node->right};
            if (!selected) return other;
            return right ? MakeBranch(other, selected) : MakeBranch(selected, other);
        }
        }
        assert(false);
    };

    m_root = erase(m_root, 0);
    if (erased) {
        assert(m_size > 0);
        --m_size;
    }
    return erased;
}

std::optional<Record> RadixTree::Find(const RawName& raw_name) const
{
    const uint256 key{m_key_function(raw_name)};
    const auto* entry{FindEntry(m_root, key, raw_name)};
    if (!entry) return std::nullopt;
    return entry->record;
}

} // namespace name_state
