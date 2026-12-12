// Copyright (c) 2026 The Namecoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <names/state_commitment.h>

#include <crypto/common.h>
#include <hash.h>
#include <names/common.h>
#include <util/check.h>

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
    AssertUnreachable();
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
        AssertUnreachable();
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
            if (!selected) {
                if (other->kind == NodeKind::LEAF) return other;

                // Collapsing the branch must retain the bit that selected the
                // surviving child.  Leaves absorb it implicitly; extensions
                // and branches need an explicit path bit at this depth.
                std::vector<bool> prefix{!right};
                if (other->kind == NodeKind::EXTENSION) {
                    prefix.insert(prefix.end(), other->prefix.begin(), other->prefix.end());
                    return MakeExtension(std::move(prefix), other->child);
                }
                return MakeExtension(std::move(prefix), other);
            }
            return right ? MakeBranch(other, selected) : MakeBranch(selected, other);
        }
        }
        AssertUnreachable();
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

namespace
{

struct ProofFrame
{
    NodeKind kind;
    unsigned depth;
    std::vector<bool> prefix;
    uint256 child_hash;
    uint256 sibling_hash;
};

class ProofReader
{
private:
    std::span<const unsigned char> m_data;
    size_t m_pos{0};

public:
    explicit ProofReader(std::span<const unsigned char> data) : m_data{data} {}

    size_t Remaining() const { return m_data.size() - m_pos; }
    bool Done() const { return m_pos == m_data.size(); }

    bool ReadBytes(size_t size, std::span<const unsigned char>& out)
    {
        if (size > Remaining()) return false;
        out = m_data.subspan(m_pos, size);
        m_pos += size;
        return true;
    }

    bool ReadU8(uint8_t& value)
    {
        std::span<const unsigned char> bytes;
        if (!ReadBytes(1, bytes)) return false;
        value = bytes[0];
        return true;
    }

    bool ReadU16(uint16_t& value)
    {
        std::span<const unsigned char> bytes;
        if (!ReadBytes(2, bytes)) return false;
        value = static_cast<uint16_t>(bytes[0])
                | (static_cast<uint16_t>(bytes[1]) << 8);
        return true;
    }

    bool ReadU32(uint32_t& value)
    {
        std::span<const unsigned char> bytes;
        if (!ReadBytes(4, bytes)) return false;
        value = ReadLE32(bytes.data());
        return true;
    }

    bool ReadHash(uint256& value)
    {
        std::span<const unsigned char> bytes;
        if (!ReadBytes(32, bytes)) return false;
        value = uint256{bytes};
        return true;
    }
};

std::optional<std::vector<bool>> UnpackPrefix(
    uint16_t bit_length, std::span<const unsigned char> packed)
{
    if (bit_length == 0 || packed.size() != (bit_length + 7U) / 8U) {
        return std::nullopt;
    }
    if (bit_length % 8 != 0) {
        const unsigned unused{8U - static_cast<unsigned>(bit_length % 8)};
        const unsigned char mask{static_cast<unsigned char>((1U << unused) - 1U)};
        if ((packed.back() & mask) != 0) return std::nullopt;
    }

    std::vector<bool> bits;
    bits.reserve(bit_length);
    for (unsigned i{0}; i < bit_length; ++i) {
        bits.push_back((packed[i / 8] & (0x80U >> (i % 8))) != 0);
    }
    return bits;
}

std::optional<Record> ParseRecordBody(
    std::span<const unsigned char> body, const uint256& expected_hash)
{
    if (HashRecordBody(body) != expected_hash) return std::nullopt;
    ProofReader reader{body};
    Record record;
    uint32_t update_height;
    std::span<const unsigned char> txid_bytes;
    uint32_t vout;
    uint32_t value_size;
    uint32_t script_size;
    std::span<const unsigned char> value;
    std::span<const unsigned char> script;
    if (!reader.ReadU32(update_height)
        || !reader.ReadBytes(32, txid_bytes)
        || !reader.ReadU32(vout)
        || !reader.ReadU32(value_size)
        || !reader.ReadBytes(value_size, value)
        || !reader.ReadU32(script_size)
        || !reader.ReadBytes(script_size, script)
        || !reader.Done()) {
        return std::nullopt;
    }

    record.update_height = update_height;
    record.update_outpoint = COutPoint{
        Txid::FromUint256(uint256{txid_bytes}), vout};
    record.value.assign(value.begin(), value.end());
    record.owner_script.assign(script.begin(), script.end());
    return record;
}

} // anonymous namespace

std::optional<std::vector<unsigned char>> RadixTree::CreateProof(
    const RawName& raw_name) const
{
    if (raw_name.size() > std::numeric_limits<uint32_t>::max()) {
        return std::nullopt;
    }

    std::vector<unsigned char> out{1, 0, 0, 0};
    if (!m_root) return out;

    const uint256 requested_key{m_key_function(raw_name)};
    std::vector<ProofFrame> frames;
    NodePtr terminal;
    uint8_t terminal_kind{2};
    unsigned depth{0};
    NodePtr node{m_root};

    while (node) {
        switch (node->kind) {
        case NodeKind::LEAF:
            terminal = node;
            node.reset();
            break;
        case NodeKind::EXTENSION: {
            ProofFrame frame;
            frame.kind = NodeKind::EXTENSION;
            frame.depth = depth;
            frame.prefix = node->prefix;
            frame.child_hash = node->child->hash;
            frames.push_back(std::move(frame));
            depth += node->prefix.size();
            if (!MatchesPrefix(requested_key, depth - node->prefix.size(), node->prefix)) {
                terminal_kind = 1;
                node.reset();
            } else {
                node = node->child;
            }
            break;
        }
        case NodeKind::BRANCH: {
            assert(depth < 256);
            const bool right{KeyBit(requested_key, depth)};
            ProofFrame frame;
            frame.kind = NodeKind::BRANCH;
            frame.depth = depth;
            frame.sibling_hash = right ? node->left->hash : node->right->hash;
            frames.push_back(std::move(frame));
            node = right ? node->right : node->left;
            ++depth;
            break;
        }
        }
    }

    if (frames.size() > 256) return std::nullopt;
    out[1] = terminal_kind;
    out[2] = static_cast<unsigned char>(frames.size());
    out[3] = static_cast<unsigned char>(frames.size() >> 8);

    size_t encoded_size{4};
    for (const auto& frame : frames) {
        encoded_size += frame.kind == NodeKind::BRANCH
                            ? 33
                            : 35 + (frame.prefix.size() + 7) / 8;
    }

    const BucketEntry* included{nullptr};
    if (terminal) {
        size_t leaf_size{32 + 4};
        for (const auto& entry : terminal->bucket) {
            if (entry.name.size() > MAX_PROOF_BYTES) return std::nullopt;
            leaf_size += 4 + entry.name.size() + 32;
            if (leaf_size > MAX_PROOF_BYTES) return std::nullopt;
        }
        encoded_size += leaf_size;

        if (terminal->key == requested_key) {
            const auto it{std::lower_bound(
                terminal->bucket.begin(), terminal->bucket.end(), raw_name,
                [](const BucketEntry& entry, const RawName& value) {
                    return entry.name < value;
                })};
            if (it != terminal->bucket.end() && it->name == raw_name) {
                included = &*it;
                const auto body_size{RecordBodySize(included->record)};
                if (!body_size || *body_size > MAX_PROOF_BYTES) return std::nullopt;
                encoded_size += 4 + *body_size;
            }
        }
    }
    if (encoded_size > MAX_PROOF_BYTES) return std::nullopt;
    out.reserve(encoded_size);

    for (const auto& frame : frames) {
        if (frame.kind == NodeKind::BRANCH) {
            out.push_back(0);
            AppendHash(out, frame.sibling_hash);
        } else {
            out.push_back(1);
            AppendU16(out, static_cast<uint16_t>(frame.prefix.size()));
            const auto packed{PackBits(frame.prefix)};
            out.insert(out.end(), packed.begin(), packed.end());
            AppendHash(out, frame.child_hash);
        }
    }

    if (terminal) {
        const auto leaf{SerializeLeaf(terminal->key, terminal->bucket)};
        out.insert(out.end(), leaf.begin(), leaf.end());
        if (included) {
            const auto body{SerializeRecordBody(included->record)};
            AppendU32(out, static_cast<uint32_t>(body.size()));
            out.insert(out.end(), body.begin(), body.end());
        }
    }

    assert(out.size() == encoded_size);
    return out;
}

std::optional<ProofResult> VerifyProof(
    const uint256& expected_root, const RawName& raw_name,
    std::span<const unsigned char> proof, KeyFunction key_function)
{
    if (proof.size() > MAX_PROOF_BYTES || raw_name.size() > std::numeric_limits<uint32_t>::max()) {
        return std::nullopt;
    }
    if (!key_function) key_function = KeyForName;
    const uint256 requested_key{key_function(raw_name)};

    ProofReader reader{proof};
    uint8_t version;
    uint8_t terminal_kind;
    uint16_t frame_count;
    if (!reader.ReadU8(version) || !reader.ReadU8(terminal_kind)
        || !reader.ReadU16(frame_count)) {
        return std::nullopt;
    }
    if (version != 1 || terminal_kind > 2 || frame_count > 256) {
        return std::nullopt;
    }
    if (terminal_kind == 0) {
        if (frame_count != 0 || !reader.Done() || !expected_root.IsNull()) {
            return std::nullopt;
        }
        return ProofResult{ProofStatus::ABSENCE, std::nullopt};
    }

    std::vector<ProofFrame> frames;
    frames.reserve(frame_count);
    unsigned depth{0};
    bool previous_extension{false};
    bool mismatch_terminal{false};

    for (unsigned i{0}; i < frame_count; ++i) {
        uint8_t tag;
        if (!reader.ReadU8(tag) || tag > 1) return std::nullopt;
        if (previous_extension && tag != 0) return std::nullopt;

        ProofFrame frame;
        frame.depth = depth;
        if (tag == 0) {
            frame.kind = NodeKind::BRANCH;
            if (depth >= 256 || !reader.ReadHash(frame.sibling_hash)
                || frame.sibling_hash.IsNull()) {
                return std::nullopt;
            }
            ++depth;
            previous_extension = false;
        } else {
            frame.kind = NodeKind::EXTENSION;
            uint16_t prefix_length;
            if (!reader.ReadU16(prefix_length) || prefix_length == 0
                || depth >= 255 || prefix_length > 255 - depth) {
                return std::nullopt;
            }
            std::span<const unsigned char> packed;
            if (!reader.ReadBytes((prefix_length + 7U) / 8U, packed)) {
                return std::nullopt;
            }
            auto prefix{UnpackPrefix(prefix_length, packed)};
            if (!prefix || !reader.ReadHash(frame.child_hash)
                || frame.child_hash.IsNull()) {
                return std::nullopt;
            }
            frame.prefix = std::move(*prefix);
            const bool matches{MatchesPrefix(requested_key, depth, frame.prefix)};
            depth += prefix_length;
            previous_extension = true;

            if (!matches) {
                if (terminal_kind != 1 || i + 1 != frame_count) {
                    return std::nullopt;
                }
                mismatch_terminal = true;
            } else if (i + 1 == frame_count) {
                // A continuing extension must reveal its branch child.
                return std::nullopt;
            }
        }
        frames.push_back(std::move(frame));
    }

    if (terminal_kind == 1 && (!mismatch_terminal || !reader.Done())) {
        return std::nullopt;
    }
    if (terminal_kind == 2 && previous_extension) return std::nullopt;

    uint256 current;
    ProofResult result{ProofStatus::ABSENCE, std::nullopt};
    if (terminal_kind == 1) {
        current = frames.back().child_hash;
    } else {
        uint256 leaf_key;
        uint32_t bucket_count;
        if (!reader.ReadHash(leaf_key) || !reader.ReadU32(bucket_count)
            || bucket_count == 0 || bucket_count > reader.Remaining() / 36) {
            return std::nullopt;
        }

        std::vector<BucketEntry> bucket;
        bucket.reserve(bucket_count);
        for (uint32_t i{0}; i < bucket_count; ++i) {
            uint32_t name_size;
            std::span<const unsigned char> name;
            BucketEntry entry;
            if (!reader.ReadU32(name_size) || !reader.ReadBytes(name_size, name)
                || !reader.ReadHash(entry.record_hash)) {
                return std::nullopt;
            }
            entry.name.assign(name.begin(), name.end());
            if (!bucket.empty() && !(bucket.back().name < entry.name)) {
                return std::nullopt;
            }
            bucket.push_back(std::move(entry));
        }

        for (const auto& frame : frames) {
            if (frame.kind == NodeKind::BRANCH) {
                if (KeyBit(leaf_key, frame.depth) != KeyBit(requested_key, frame.depth)) {
                    return std::nullopt;
                }
            } else if (!MatchesPrefix(leaf_key, frame.depth, frame.prefix)) {
                return std::nullopt;
            }
        }

        const auto it{std::lower_bound(
            bucket.begin(), bucket.end(), raw_name,
            [](const BucketEntry& entry, const RawName& value) {
                return entry.name < value;
            })};
        const bool name_found{it != bucket.end() && it->name == raw_name};
        if (leaf_key != requested_key && name_found) return std::nullopt;

        if (leaf_key == requested_key && name_found) {
            uint32_t body_size;
            std::span<const unsigned char> body;
            if (!reader.ReadU32(body_size) || !reader.ReadBytes(body_size, body)
                || !reader.Done()) {
                return std::nullopt;
            }
            auto record{ParseRecordBody(body, it->record_hash)};
            if (!record) return std::nullopt;
            result.status = ProofStatus::INCLUSION;
            result.record = std::move(*record);
        } else if (!reader.Done()) {
            return std::nullopt;
        }
        current = HashLeaf(leaf_key, bucket);
    }

    for (auto it{frames.rbegin()}; it != frames.rend(); ++it) {
        if (current.IsNull()) return std::nullopt;
        if (it->kind == NodeKind::EXTENSION) {
            if (it->child_hash != current) return std::nullopt;
            current = HashExtension(it->prefix, current);
        } else {
            if (KeyBit(requested_key, it->depth)) {
                current = HashBranch(it->sibling_hash, current);
            } else {
                current = HashBranch(current, it->sibling_hash);
            }
        }
    }

    if (current.IsNull() || current != expected_root) return std::nullopt;
    return result;
}

} // namespace name_state
