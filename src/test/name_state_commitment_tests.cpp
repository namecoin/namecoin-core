// Copyright (c) 2026 The Namecoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <names/state_commitment.h>

#include <hash.h>
#include <test/data/name_state_radix_vectors.json.h>
#include <test/util/json.h>
#include <test/util/setup_common.h>
#include <univalue.h>
#include <util/strencodings.h>
#include <util/string.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <map>
#include <numeric>
#include <random>
#include <string>
#include <utility>

using name_state::KeyFunction;
using name_state::ProofStatus;
using name_state::RadixTree;
using name_state::RawName;
using name_state::Record;

namespace
{

RawName FromHex(const std::string& hex)
{
    return ParseHex(hex);
}

uint256 HashFromRawHex(const std::string& hex)
{
    return uint256{ParseHex(hex)};
}

Record ReadRecord(const UniValue& value)
{
    Record record;
    record.update_height = value["update_height"].getInt<uint32_t>();
    record.update_outpoint = COutPoint{
        Txid::FromUint256(HashFromRawHex(value["txid_raw"].get_str())),
        value["vout"].getInt<uint32_t>()};
    record.value = FromHex(value["value"].get_str());
    const auto owner_script{FromHex(value["owner_script"].get_str())};
    record.owner_script.assign(owner_script.begin(), owner_script.end());
    BOOST_CHECK_EQUAL(record.update_outpoint.hash.GetHex(), value["txid_display"].get_str());
    return record;
}

Record MakeRecord(uint32_t seed)
{
    uint256 txid;
    for (unsigned i{0}; i < 32; ++i) txid.begin()[i] = seed + i;
    Record record;
    record.update_height = 1000 + seed;
    record.update_outpoint = COutPoint{Txid::FromUint256(txid), seed};
    record.value = {0, static_cast<unsigned char>(seed), 0xff};
    const RawName owner_script{0x6a, 2, static_cast<unsigned char>(seed),
                               static_cast<unsigned char>(seed >> 8)};
    record.owner_script.assign(owner_script.begin(), owner_script.end());
    return record;
}

RawName MakeName(unsigned i)
{
    const std::string name{"d/test-" + util::ToString(i)};
    return RawName{name.begin(), name.end()};
}

uint256 ZeroKey(std::span<const unsigned char>)
{
    return uint256::ZERO;
}

uint256 KeyWithFirstByte(unsigned char first)
{
    uint256 key;
    key.begin()[0] = first;
    return key;
}

std::optional<name_state::ProofResult> Verify(
    const RadixTree& tree, const RawName& name,
    const std::vector<unsigned char>& proof, bool zero_key = false)
{
    return name_state::VerifyProof(
        tree.GetRoot(), name, proof, zero_key ? KeyFunction{ZeroKey} : KeyFunction{});
}

} // anonymous namespace

BOOST_FIXTURE_TEST_SUITE(name_state_commitment_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(independent_python_vectors)
{
    for (const UniValue tests{read_json(json_tests::name_state_radix_vectors)};
         const auto& vector : tests.getValues()) {
        BOOST_TEST_CONTEXT(vector["label"].get_str()) {
            const bool zero_key{vector["key_mode"].get_str() == "zero"};
            RadixTree tree{zero_key ? KeyFunction{ZeroKey} : KeyFunction{}};
            for (const auto& entry : vector["entries"].getValues()) {
                const RawName name{FromHex(entry["name"].get_str())};
                const Record record{ReadRecord(entry["record"])};
                BOOST_REQUIRE(tree.Set(name, record));
                BOOST_REQUIRE(tree.Find(name));
                BOOST_CHECK(*tree.Find(name) == record);
            }
            BOOST_CHECK_EQUAL(tree.Size(), vector["entries"].size());

            const uint256 expected_root{HashFromRawHex(vector["root"].get_str())};
            BOOST_CHECK_EQUAL(tree.GetRoot().GetHex(), expected_root.GetHex());
            BOOST_CHECK_EQUAL(tree.GetRoot().GetHex(), vector["root_display"].get_str());

            const RawName query{FromHex(vector["query"].get_str())};
            const auto proof{tree.CreateProof(query)};
            BOOST_REQUIRE(proof);
            BOOST_CHECK_EQUAL(HexStr(*proof), vector["proof"].get_str());

            const auto result{Verify(tree, query, *proof, zero_key)};
            BOOST_REQUIRE(result);
            BOOST_CHECK(result->record.has_value() == vector["included"].get_bool());
            BOOST_CHECK_EQUAL(
                result->status == ProofStatus::INCLUSION,
                vector["included"].get_bool());
            if (vector["included"].get_bool()) {
                const Record expected{ReadRecord(
                    vector["entries"].getValues()[0]["record"])};
                bool found{false};
                for (const auto& entry : vector["entries"].getValues()) {
                    if (entry["name"].get_str() == vector["query"].get_str()) {
                        BOOST_CHECK(*result->record == ReadRecord(entry["record"]));
                        found = true;
                    }
                }
                BOOST_REQUIRE(found);
                (void)expected;
            }
        }
    }
}

BOOST_AUTO_TEST_CASE(raw_key_and_record_order)
{
    const UniValue tests{read_json(json_tests::name_state_radix_vectors)};
    const auto& vector{tests.getValues()[1]};
    BOOST_REQUIRE_EQUAL(vector["label"].get_str(), "single-inclusion");
    const auto& entry{vector["entries"].getValues()[0]};
    const RawName name{FromHex(entry["name"].get_str())};
    const Record record{ReadRecord(entry["record"])};
    const auto proof_bytes{FromHex(vector["proof"].get_str())};

    const uint256 expected_key{std::span<const unsigned char>{proof_bytes}.subspan(4, 32)};
    BOOST_CHECK_EQUAL(name_state::KeyForName(name).GetHex(), expected_key.GetHex());

    const size_t name_size{name.size()};
    const uint256 expected_record_hash{
        std::span<const unsigned char>{proof_bytes}.subspan(4 + 32 + 4 + 4 + name_size, 32)};
    BOOST_CHECK_EQUAL(name_state::HashRecord(record).GetHex(), expected_record_hash.GetHex());

    // Raw txid bytes are 00..1f, while Core display reverses them.
    BOOST_CHECK_EQUAL(
        record.update_outpoint.hash.GetHex(),
        "1f1e1d1c1b1a191817161514131211100f0e0d0c0b0a09080706050403020100");
}

BOOST_AUTO_TEST_CASE(insertion_deletion_permutations_and_snapshots)
{
    std::vector<RawName> names;
    std::vector<Record> records;
    for (unsigned i{0}; i < 24; ++i) {
        names.push_back(MakeName(i));
        records.push_back(MakeRecord(i));
    }

    std::vector<unsigned> order(24);
    std::iota(order.begin(), order.end(), 0);
    std::mt19937 rng{12345};
    RadixTree baseline;
    for (unsigned i{0}; i < 24; ++i) BOOST_REQUIRE(baseline.Set(names[i], records[i]));

    for (unsigned round{0}; round < 12; ++round) {
        std::shuffle(order.begin(), order.end(), rng);
        RadixTree tree;
        for (const unsigned i : order) BOOST_REQUIRE(tree.Set(names[i], records[i]));
        BOOST_CHECK_EQUAL(tree.GetRoot().GetHex(), baseline.GetRoot().GetHex());
    }

    const uint256 snapshot_root{baseline.GetRoot()};
    RadixTree snapshot{baseline};
    for (unsigned i{0}; i < 24; ++i) BOOST_REQUIRE(baseline.Set(names[i], MakeRecord(100 + i)));
    BOOST_CHECK_EQUAL(snapshot.GetRoot().GetHex(), snapshot_root.GetHex());
    BOOST_CHECK_EQUAL(snapshot.Size(), 24U);
    BOOST_CHECK(*snapshot.Find(names[0]) == records[0]);
    BOOST_CHECK_NE(baseline.GetRoot().GetHex(), snapshot.GetRoot().GetHex());

    std::vector<RawName> obsolete;
    for (unsigned i{0}; i < 12; ++i) obsolete.push_back(MakeName(100 + i));
    std::vector<unsigned> deletion_order(12);
    std::iota(deletion_order.begin(), deletion_order.end(), 0);
    for (unsigned round{0}; round < 12; ++round) {
        std::shuffle(deletion_order.begin(), deletion_order.end(), rng);
        RadixTree tree{snapshot};
        for (const auto& name : obsolete) BOOST_REQUIRE(tree.Set(name, MakeRecord(200)));
        BOOST_REQUIRE_EQUAL(tree.Size(), 36U);
        for (unsigned deleted{0}; deleted < deletion_order.size(); ++deleted) {
            const unsigned i{deletion_order[deleted]};
            BOOST_TEST_CONTEXT("round " << round << ", deletion " << deleted << ", obsolete " << i) {
                BOOST_REQUIRE(tree.Find(obsolete[i]));
                BOOST_REQUIRE(tree.Erase(obsolete[i]));
                BOOST_CHECK(!tree.Find(obsolete[i]));
                BOOST_CHECK_EQUAL(tree.Size(), 35U - deleted);
                BOOST_CHECK_EQUAL(snapshot.Size(), 24U);
            }
        }
        BOOST_CHECK_EQUAL(tree.GetRoot().GetHex(), snapshot_root.GetHex());
        BOOST_CHECK_EQUAL(tree.Size(), 24U);
    }

    const auto unchanged{snapshot.GetRoot()};
    BOOST_CHECK(!snapshot.Erase(MakeName(999)));
    BOOST_CHECK_EQUAL(snapshot.GetRoot().GetHex(), unchanged.GetHex());
    for (const auto& name : names) BOOST_REQUIRE(snapshot.Erase(name));
    BOOST_CHECK(snapshot.Empty());
    BOOST_CHECK(snapshot.GetRoot().IsNull());
}

BOOST_AUTO_TEST_CASE(every_absence_terminal_and_collision_buckets)
{
    const RawName a{'a'}, b{'b'}, q{'q'};
    const Record record{MakeRecord(1)};

    RadixTree empty;
    const auto empty_proof{empty.CreateProof(a)};
    BOOST_REQUIRE(empty_proof);
    BOOST_CHECK_EQUAL(HexStr(*empty_proof), "01000000");
    const auto empty_result{Verify(empty, a, *empty_proof)};
    BOOST_REQUIRE(empty_result);
    BOOST_CHECK(empty_result->status == ProofStatus::ABSENCE);

    RadixTree single;
    BOOST_REQUIRE(single.Set(a, record));
    const auto leaf_proof{single.CreateProof(b)};
    BOOST_REQUIRE(leaf_proof);
    BOOST_CHECK_EQUAL((*leaf_proof)[1], 2);
    const auto leaf_result{Verify(single, b, *leaf_proof)};
    BOOST_REQUIRE(leaf_result);
    BOOST_CHECK(leaf_result->status == ProofStatus::ABSENCE);

    KeyFunction keys{[](std::span<const unsigned char> name) {
        const std::string value{name.begin(), name.end()};
        if (value == "a") return KeyWithFirstByte(0xc0);
        if (value == "b") return KeyWithFirstByte(0xe0);
        return KeyWithFirstByte(0x00);
    }};
    RadixTree extension{keys};
    BOOST_REQUIRE(extension.Set(a, record));
    BOOST_REQUIRE(extension.Set(b, MakeRecord(2)));
    const auto mismatch_proof{extension.CreateProof(q)};
    BOOST_REQUIRE(mismatch_proof);
    BOOST_CHECK_EQUAL((*mismatch_proof)[1], 1);
    const auto mismatch{name_state::VerifyProof(
        extension.GetRoot(), q, *mismatch_proof, keys)};
    BOOST_REQUIRE(mismatch);
    BOOST_CHECK(mismatch->status == ProofStatus::ABSENCE);

    const std::vector<RawName> collision_names{{0xff, 0x00}, {0x01}, {0x80}};
    RadixTree collisions{ZeroKey};
    for (unsigned i{0}; i < collision_names.size(); ++i) {
        BOOST_REQUIRE(collisions.Set(collision_names[i], MakeRecord(i)));
    }
    for (unsigned i{0}; i < collision_names.size(); ++i) {
        const auto proof{collisions.CreateProof(collision_names[i])};
        BOOST_REQUIRE(proof);
        const auto result{Verify(collisions, collision_names[i], *proof, true)};
        BOOST_REQUIRE(result);
        BOOST_CHECK(result->status == ProofStatus::INCLUSION);
        BOOST_CHECK(*result->record == MakeRecord(i));
    }

    const RawName absent{0x02};
    const auto absent_proof{collisions.CreateProof(absent)};
    BOOST_REQUIRE(absent_proof);
    BOOST_CHECK_EQUAL((*absent_proof)[1], 2);
    const auto absent_result{Verify(collisions, absent, *absent_proof, true)};
    BOOST_REQUIRE(absent_result);
    BOOST_CHECK(absent_result->status == ProofStatus::ABSENCE);
    BOOST_CHECK(!absent_result->record);

    const auto bucket_root{collisions.GetRoot()};
    BOOST_REQUIRE(collisions.Erase(collision_names[0]));
    BOOST_CHECK_NE(collisions.GetRoot().GetHex(), bucket_root.GetHex());
    RadixTree remaining{ZeroKey};
    BOOST_REQUIRE(remaining.Set(collision_names[2], MakeRecord(2)));
    BOOST_REQUIRE(remaining.Set(collision_names[1], MakeRecord(1)));
    BOOST_CHECK_EQUAL(collisions.GetRoot().GetHex(), remaining.GetRoot().GetHex());
}

BOOST_AUTO_TEST_CASE(boundary_depth_and_256_internal_frames)
{
    const RawName target{0xff, 0xff};
    KeyFunction keys{[](std::span<const unsigned char> name) {
        uint256 key;
        if (!(name.size() == 2 && name[0] == 0xff && name[1] == 0xff)) {
            BOOST_REQUIRE_EQUAL(name.size(), 2U);
            BOOST_REQUIRE_EQUAL(name[0], 0);
            const unsigned depth{name[1]};
            key.begin()[depth / 8] |= 0x80U >> (depth % 8);
        }
        return key;
    }};

    RadixTree tree{keys};
    BOOST_REQUIRE(tree.Set(target, MakeRecord(255)));
    for (unsigned depth{0}; depth < 256; ++depth) {
        BOOST_REQUIRE(tree.Set(RawName{0, static_cast<unsigned char>(depth)}, MakeRecord(depth)));
    }
    BOOST_CHECK_EQUAL(tree.Size(), 257U);

    const auto proof{tree.CreateProof(target)};
    BOOST_REQUIRE(proof);
    BOOST_CHECK_EQUAL((*proof)[1], 2);
    BOOST_CHECK_EQUAL((*proof)[2], 0);
    BOOST_CHECK_EQUAL((*proof)[3], 1);
    const auto result{name_state::VerifyProof(tree.GetRoot(), target, *proof, keys)};
    BOOST_REQUIRE(result);
    BOOST_CHECK(result->status == ProofStatus::INCLUSION);
    BOOST_CHECK(*result->record == MakeRecord(255));

    for (int depth{255}; depth >= 0; --depth) {
        BOOST_REQUIRE(tree.Erase(RawName{0, static_cast<unsigned char>(depth)}));
    }
    RadixTree single{keys};
    BOOST_REQUIRE(single.Set(target, MakeRecord(255)));
    BOOST_CHECK_EQUAL(tree.GetRoot().GetHex(), single.GetRoot().GetHex());

    // Two keys differing only at bit 255 use a 255-bit extension, a branch,
    // and a leaf at depth 256 without exceeding the two-frame path.
    const RawName left{'l'}, right{'r'};
    KeyFunction last_bit{[](std::span<const unsigned char> name) {
        uint256 key;
        if (name.size() == 1 && name[0] == 'r') key.begin()[31] = 1;
        return key;
    }};
    RadixTree deep{last_bit};
    BOOST_REQUIRE(deep.Set(left, MakeRecord(1)));
    BOOST_REQUIRE(deep.Set(right, MakeRecord(2)));
    const auto deep_proof{deep.CreateProof(right)};
    BOOST_REQUIRE(deep_proof);
    BOOST_CHECK_EQUAL((*deep_proof)[2], 2);
    BOOST_CHECK_EQUAL((*deep_proof)[3], 0);
    const auto deep_result{name_state::VerifyProof(
        deep.GetRoot(), right, *deep_proof, last_bit)};
    BOOST_REQUIRE(deep_result);
    BOOST_CHECK(deep_result->status == ProofStatus::INCLUSION);
}

namespace
{

void TestAppendU16(std::vector<unsigned char>& out, uint16_t value)
{
    out.push_back(value);
    out.push_back(value >> 8);
}

void TestAppendU32(std::vector<unsigned char>& out, uint32_t value)
{
    for (unsigned i{0}; i < 4; ++i) out.push_back(value >> (8 * i));
}

void TestAppendHash(std::vector<unsigned char>& out, const uint256& hash)
{
    out.insert(out.end(), hash.begin(), hash.end());
}

uint256 TestTaggedHash(const char (&tag)[9], const std::vector<unsigned char>& body)
{
    CHash256 hasher;
    hasher.Write({reinterpret_cast<const unsigned char*>(tag), 8});
    hasher.Write(body);
    uint256 result;
    hasher.Finalize(result);
    return result;
}

bool TestKeyBit(const uint256& key, unsigned depth)
{
    return (key.begin()[depth / 8] & (0x80U >> (depth % 8))) != 0;
}

using ReferenceEntries = std::vector<std::pair<RawName, Record>>;
using ReferenceGroups = std::map<uint256, ReferenceEntries>;
using ReferenceRawBucket = std::vector<std::pair<RawName, uint256>>;

void TestAppendLeafBody(
    std::vector<unsigned char>& out, const uint256& key,
    const ReferenceRawBucket& entries)
{
    TestAppendHash(out, key);
    TestAppendU32(out, entries.size());
    for (const auto& [name, record_hash] : entries) {
        TestAppendU32(out, name.size());
        out.insert(out.end(), name.begin(), name.end());
        TestAppendHash(out, record_hash);
    }
}

uint256 ReferenceRawLeafHash(const uint256& key, const ReferenceRawBucket& entries)
{
    std::vector<unsigned char> body;
    TestAppendLeafBody(body, key, entries);
    return TestTaggedHash("NMC1LEAF", body);
}

std::vector<unsigned char> ReferenceLeafProof(
    const uint256& key, const ReferenceRawBucket& entries)
{
    std::vector<unsigned char> proof{1, 2, 0, 0};
    TestAppendLeafBody(proof, key, entries);
    return proof;
}

std::vector<unsigned char> TestRecordBody(const Record& record)
{
    std::vector<unsigned char> body;
    TestAppendU32(body, record.update_height);
    TestAppendHash(body, record.update_outpoint.hash.ToUint256());
    TestAppendU32(body, record.update_outpoint.n);
    TestAppendU32(body, record.value.size());
    body.insert(body.end(), record.value.begin(), record.value.end());
    TestAppendU32(body, record.owner_script.size());
    body.insert(body.end(), record.owner_script.begin(), record.owner_script.end());
    return body;
}

uint256 TestRecordBodyHash(const std::vector<unsigned char>& body)
{
    return TestTaggedHash("NMC1RCRD", body);
}

std::vector<unsigned char> ReferenceRecordProof(
    const uint256& key, const RawName& name, const std::vector<unsigned char>& body)
{
    auto proof{ReferenceLeafProof(key, {{name, TestRecordBodyHash(body)}})};
    TestAppendU32(proof, body.size());
    proof.insert(proof.end(), body.begin(), body.end());
    return proof;
}

uint256 ReferenceRecordRoot(
    const uint256& key, const RawName& name, const std::vector<unsigned char>& body)
{
    return ReferenceRawLeafHash(key, {{name, TestRecordBodyHash(body)}});
}

uint256 ReferenceLeafHash(const uint256& key, ReferenceEntries entries)
{
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        return a.first < b.first;
    });
    ReferenceRawBucket bucket;
    for (const auto& [name, record] : entries) {
        bucket.emplace_back(name, name_state::HashRecord(record));
    }
    return ReferenceRawLeafHash(key, bucket);
}

uint256 ReferenceExtensionHash(const std::vector<bool>& prefix, const uint256& child)
{
    std::vector<unsigned char> packed((prefix.size() + 7) / 8, 0);
    for (size_t i{0}; i < prefix.size(); ++i) {
        if (prefix[i]) packed[i / 8] |= 0x80U >> (i % 8);
    }
    std::vector<unsigned char> body;
    TestAppendU16(body, prefix.size());
    body.insert(body.end(), packed.begin(), packed.end());
    TestAppendHash(body, child);
    return TestTaggedHash("NMC1EXTN", body);
}

uint256 ReferenceBranchHash(const uint256& left, const uint256& right)
{
    std::vector<unsigned char> body;
    TestAppendHash(body, left);
    TestAppendHash(body, right);
    return TestTaggedHash("NMC1BRCH", body);
}

uint256 ReferenceRoot(
    const std::map<RawName, Record>& values, const KeyFunction& key_function)
{
    if (values.empty()) return uint256::ZERO;
    ReferenceGroups groups;
    for (const auto& [name, record] : values) {
        groups[key_function(name)].emplace_back(name, record);
    }

    std::function<uint256(const ReferenceGroups&, unsigned)> build;
    build = [&](const ReferenceGroups& level, unsigned depth) -> uint256 {
        if (level.size() == 1) return ReferenceLeafHash(level.begin()->first, level.begin()->second);
        const auto first{level.begin()->first};
        const auto last{level.rbegin()->first};
        unsigned split{depth};
        while (TestKeyBit(first, split) == TestKeyBit(last, split)) ++split;

        ReferenceGroups left, right;
        for (const auto& [key, entries] : level) {
            (TestKeyBit(key, split) ? right : left).emplace(key, entries);
        }
        const uint256 left_hash{build(left, split + 1)};
        const uint256 right_hash{build(right, split + 1)};
        const uint256 branch{ReferenceBranchHash(left_hash, right_hash)};
        if (split == depth) return branch;

        std::vector<bool> prefix;
        for (unsigned i{depth}; i < split; ++i) prefix.push_back(TestKeyBit(first, i));
        return ReferenceExtensionHash(prefix, branch);
    };
    return build(groups, 0);
}

uint256 DifferentialTestKey(std::span<const unsigned char> name)
{
    // Sixteen keys force both long common prefixes and many collision buckets.
    uint256 key;
    if (!name.empty()) key.begin()[0] = name[0] & 0x0f;
    return key;
}

} // anonymous namespace

BOOST_AUTO_TEST_CASE(naive_map_differential_randomized)
{
    std::mt19937 rng{0x4e4d4331};
    std::vector<RawName> names;
    for (unsigned i{0}; i < 48; ++i) {
        names.push_back(RawName{
            static_cast<unsigned char>(i),
            static_cast<unsigned char>(i * 37),
            static_cast<unsigned char>(rng())});
    }

    for (unsigned round{0}; round < 16; ++round) {
        std::map<RawName, Record> expected;
        RadixTree tree{DifferentialTestKey};
        for (unsigned operation{0}; operation < 80; ++operation) {
            const auto& name{names[rng() % names.size()]};
            BOOST_TEST_CONTEXT(
                "round " << round << ", operation " << operation
                         << ", name " << HexStr(name)) {
                if (rng() % 100 < 60) {
                    const Record record{MakeRecord(rng() % 10000)};
                    BOOST_REQUIRE(tree.Set(name, record));
                    expected[name] = record;
                } else {
                    const bool present{expected.erase(name) != 0};
                    BOOST_CHECK_EQUAL(tree.Erase(name), present);
                }

                BOOST_REQUIRE_EQUAL(tree.Size(), expected.size());
                const auto expected_it{expected.find(name)};
                const auto actual{tree.Find(name)};
                BOOST_REQUIRE_EQUAL(actual.has_value(), expected_it != expected.end());
                if (expected_it != expected.end()) BOOST_CHECK(*actual == expected_it->second);

                const uint256 expected_root{ReferenceRoot(expected, DifferentialTestKey)};
                BOOST_REQUIRE_EQUAL(tree.GetRoot().GetHex(), expected_root.GetHex());
                const auto proof{tree.CreateProof(name)};
                BOOST_REQUIRE(proof);
                const auto result{name_state::VerifyProof(
                    expected_root, name, *proof, DifferentialTestKey)};
                BOOST_REQUIRE(result);
                BOOST_REQUIRE_EQUAL(
                    result->status == ProofStatus::INCLUSION,
                    expected_it != expected.end());
                if (expected_it != expected.end()) {
                    BOOST_REQUIRE(result->record);
                    BOOST_CHECK(*result->record == expected_it->second);
                } else {
                    BOOST_CHECK(!result->record);
                }
            }
        }

        std::vector<std::pair<RawName, Record>> entries{
            expected.begin(), expected.end()};
        std::shuffle(entries.begin(), entries.end(), rng);
        RadixTree rebuilt{DifferentialTestKey};
        for (const auto& [name, record] : entries) BOOST_REQUIRE(rebuilt.Set(name, record));
        BOOST_CHECK_EQUAL(
            rebuilt.GetRoot().GetHex(), tree.GetRoot().GetHex());

        std::shuffle(entries.begin(), entries.end(), rng);
        auto remaining{expected};
        for (const auto& [name, record] : entries) {
            BOOST_TEST_CONTEXT("final deletion, round " << round << ", name " << HexStr(name)) {
                BOOST_REQUIRE(tree.Erase(name));
                remaining.erase(name);
                BOOST_CHECK_EQUAL(
                    tree.GetRoot().GetHex(),
                    ReferenceRoot(remaining, DifferentialTestKey).GetHex());
            }
        }
        BOOST_CHECK(tree.Empty());
        BOOST_CHECK(tree.GetRoot().IsNull());
    }
}

BOOST_AUTO_TEST_CASE(malformed_envelopes_and_root_valid_paths)
{
    const RawName present{'a'}, query{'q'};
    const ReferenceRawBucket bucket{{present, name_state::HashRecord(MakeRecord(1))}};
    const uint256 leaf_key{uint256::ZERO};
    const uint256 leaf{ReferenceRawLeafHash(leaf_key, bucket)};
    const auto leaf_proof{ReferenceLeafProof(leaf_key, bucket)};
    const auto valid{name_state::VerifyProof(leaf, query, leaf_proof, ZeroKey)};
    BOOST_REQUIRE(valid);
    BOOST_CHECK(valid->status == ProofStatus::ABSENCE);

    // Every proper prefix of a nonempty proof is truncated, never absence.
    for (size_t size{0}; size < leaf_proof.size(); ++size) {
        BOOST_TEST_CONTEXT("truncated leaf proof size " << size) {
            BOOST_CHECK(!name_state::VerifyProof(
                leaf, query, std::span<const unsigned char>{leaf_proof}.first(size), ZeroKey));
        }
    }
    for (const unsigned char trailing : {0, 1}) {
        auto proof{leaf_proof};
        proof.push_back(trailing);
        BOOST_CHECK(!name_state::VerifyProof(leaf, query, proof, ZeroKey));
    }

    auto bad_version{leaf_proof};
    bad_version[0] = 2;
    BOOST_CHECK(!name_state::VerifyProof(leaf, query, bad_version, ZeroKey));
    auto bad_terminal{leaf_proof};
    bad_terminal[1] = 3;
    BOOST_CHECK(!name_state::VerifyProof(leaf, query, bad_terminal, ZeroKey));
    BOOST_CHECK(!name_state::VerifyProof(
        uint256::ZERO, query, std::vector<unsigned char>{1, 0, 1, 1}, ZeroKey));
    BOOST_CHECK(!name_state::VerifyProof(
        leaf, query, std::vector<unsigned char>{1, 0, 0, 0}, ZeroKey));
    BOOST_CHECK(!name_state::VerifyProof(
        uint256::ZERO, query, std::vector<unsigned char>{1, 0, 1, 0}, ZeroKey));
    BOOST_CHECK(!name_state::VerifyProof(
        uint256::ZERO, query, std::vector<unsigned char>{1, 0, 0, 0, 0}, ZeroKey));
    BOOST_CHECK(!name_state::VerifyProof(
        uint256::ZERO, query, std::vector<unsigned char>{1, 1, 0, 0}, ZeroKey));

    const auto append_terminal{[&](std::vector<unsigned char>& proof) {
        proof.insert(proof.end(), leaf_proof.begin() + 4, leaf_proof.end());
    }};
    const auto append_extension{[](std::vector<unsigned char>& proof,
                                   uint16_t bit_length,
                                   const std::vector<unsigned char>& packed,
                                   const uint256& child) {
        proof.push_back(1);
        TestAppendU16(proof, bit_length);
        proof.insert(proof.end(), packed.begin(), packed.end());
        TestAppendHash(proof, child);
    }};

    // A normal branch and terminal leaf are the positive path control.
    const uint256 sibling{KeyWithFirstByte(0x42)};
    const uint256 branch_root{ReferenceBranchHash(leaf, sibling)};
    std::vector<unsigned char> branch_proof{1, 2, 1, 0, 0};
    TestAppendHash(branch_proof, sibling);
    append_terminal(branch_proof);
    BOOST_REQUIRE(name_state::VerifyProof(branch_root, query, branch_proof, ZeroKey));
    auto unknown_tag{branch_proof};
    unknown_tag[4] = 2;
    BOOST_CHECK(!name_state::VerifyProof(branch_root, query, unknown_tag, ZeroKey));

    // The malformed roots below are recomputed from the supplied shapes.
    // An extension chain would otherwise recompute to this exact root.
    const uint256 inner_extension{ReferenceExtensionHash({0}, branch_root)};
    const uint256 outer_extension{ReferenceExtensionHash({0}, inner_extension)};
    std::vector<unsigned char> chain_proof{1, 2, 3, 0};
    append_extension(chain_proof, 1, {0}, inner_extension);
    append_extension(chain_proof, 1, {0}, branch_root);
    chain_proof.push_back(0);
    TestAppendHash(chain_proof, sibling);
    append_terminal(chain_proof);
    BOOST_CHECK(!name_state::VerifyProof(outer_extension, query, chain_proof, ZeroKey));

    // A continuing extension must reveal a branch, not a terminal leaf.
    const uint256 unary_extension{ReferenceExtensionHash({0}, leaf)};
    std::vector<unsigned char> extension_leaf_proof{1, 2, 1, 0};
    append_extension(extension_leaf_proof, 1, {0}, leaf);
    append_terminal(extension_leaf_proof);
    BOOST_CHECK(!name_state::VerifyProof(
        unary_extension, query, extension_leaf_proof, ZeroKey));

    // A zero sibling is invalid even when its hash is committed by the root.
    const uint256 right_key{KeyWithFirstByte(0x80)};
    const uint256 right_leaf{ReferenceRawLeafHash(right_key, bucket)};
    const uint256 zero_child_root{ReferenceBranchHash(uint256::ZERO, right_leaf)};
    std::vector<unsigned char> zero_child_proof{1, 2, 1, 0, 0};
    TestAppendHash(zero_child_proof, uint256::ZERO);
    const auto right_leaf_proof{ReferenceLeafProof(right_key, bucket)};
    zero_child_proof.insert(
        zero_child_proof.end(), right_leaf_proof.begin() + 4, right_leaf_proof.end());
    const KeyFunction right_keys{[right_key](std::span<const unsigned char>) {
        return right_key;
    }};
    BOOST_CHECK(!name_state::VerifyProof(
        zero_child_root, query, zero_child_proof, right_keys));

    // Positive extension-mismatch control, followed by noncanonical padding.
    const uint256 opaque_child{KeyWithFirstByte(0x24)};
    const uint256 mismatch_root{ReferenceExtensionHash({1, 0, 0}, opaque_child)};
    std::vector<unsigned char> mismatch_proof{1, 1, 1, 0};
    append_extension(mismatch_proof, 3, {0x80}, opaque_child);
    const auto mismatch{name_state::VerifyProof(mismatch_root, query, mismatch_proof, ZeroKey)};
    BOOST_REQUIRE(mismatch);
    BOOST_CHECK(mismatch->status == ProofStatus::ABSENCE);

    std::vector<unsigned char> padding_body;
    TestAppendU16(padding_body, 3);
    padding_body.push_back(0x81);
    TestAppendHash(padding_body, opaque_child);
    const uint256 padding_root{TestTaggedHash("NMC1EXTN", padding_body)};
    auto bad_padding{mismatch_proof};
    bad_padding[7] = 0x81;
    BOOST_CHECK(!name_state::VerifyProof(padding_root, query, bad_padding, ZeroKey));
    auto mismatch_trailing{mismatch_proof};
    mismatch_trailing.push_back(0);
    BOOST_CHECK(!name_state::VerifyProof(mismatch_root, query, mismatch_trailing, ZeroKey));

    auto matching_mismatch{mismatch_proof};
    matching_mismatch[7] = 0;
    const uint256 matching_root{ReferenceExtensionHash({0, 0, 0}, opaque_child)};
    BOOST_CHECK(!name_state::VerifyProof(matching_root, query, matching_mismatch, ZeroKey));

    const uint256 empty_prefix_root{ReferenceExtensionHash({}, opaque_child)};
    std::vector<unsigned char> empty_prefix_proof{1, 1, 1, 0};
    append_extension(empty_prefix_proof, 0, {}, opaque_child);
    BOOST_CHECK(!name_state::VerifyProof(
        empty_prefix_root, query, empty_prefix_proof, ZeroKey));

    const uint256 zero_extension_root{ReferenceExtensionHash({1}, uint256::ZERO)};
    std::vector<unsigned char> zero_extension_proof{1, 1, 1, 0};
    append_extension(zero_extension_proof, 1, {0x80}, uint256::ZERO);
    BOOST_CHECK(!name_state::VerifyProof(
        zero_extension_root, query, zero_extension_proof, ZeroKey));

    // A 256-bit extension would put its required branch child beyond depth 255.
    std::vector<unsigned char> packed_256(32, 0);
    packed_256[0] = 0x80;
    std::vector<unsigned char> depth_body;
    TestAppendU16(depth_body, 256);
    depth_body.insert(depth_body.end(), packed_256.begin(), packed_256.end());
    TestAppendHash(depth_body, opaque_child);
    const uint256 excessive_depth_root{TestTaggedHash("NMC1EXTN", depth_body)};
    std::vector<unsigned char> excessive_depth_proof{1, 1, 1, 0};
    append_extension(excessive_depth_proof, 256, packed_256, opaque_child);
    BOOST_CHECK(!name_state::VerifyProof(
        excessive_depth_root, query, excessive_depth_proof, ZeroKey));
}

BOOST_AUTO_TEST_CASE(malformed_root_valid_collision_buckets)
{
    const RawName first{0x01}, second{0x02}, query{0x03};
    const uint256 first_hash{name_state::HashRecord(MakeRecord(1))};
    const uint256 second_hash{name_state::HashRecord(MakeRecord(2))};
    const ReferenceRawBucket sorted{{first, first_hash}, {second, second_hash}};

    const auto valid_proof{ReferenceLeafProof(uint256::ZERO, sorted)};
    const uint256 valid_root{ReferenceRawLeafHash(uint256::ZERO, sorted)};
    const auto valid{name_state::VerifyProof(valid_root, query, valid_proof, ZeroKey)};
    BOOST_REQUIRE(valid);
    BOOST_CHECK(valid->status == ProofStatus::ABSENCE);

    const ReferenceRawBucket unsorted{{second, second_hash}, {first, first_hash}};
    BOOST_CHECK(!name_state::VerifyProof(
        ReferenceRawLeafHash(uint256::ZERO, unsorted), query,
        ReferenceLeafProof(uint256::ZERO, unsorted), ZeroKey));
    const ReferenceRawBucket duplicate{{first, first_hash}, {first, second_hash}};
    BOOST_CHECK(!name_state::VerifyProof(
        ReferenceRawLeafHash(uint256::ZERO, duplicate), query,
        ReferenceLeafProof(uint256::ZERO, duplicate), ZeroKey));
    const ReferenceRawBucket empty;
    BOOST_CHECK(!name_state::VerifyProof(
        ReferenceRawLeafHash(uint256::ZERO, empty), query,
        ReferenceLeafProof(uint256::ZERO, empty), ZeroKey));

    // The requested raw name cannot prove absence under a different key.
    const uint256 different_key{KeyWithFirstByte(1)};
    const ReferenceRawBucket requested_entry{{query, first_hash}};
    BOOST_CHECK(!name_state::VerifyProof(
        ReferenceRawLeafHash(different_key, requested_entry), query,
        ReferenceLeafProof(different_key, requested_entry), ZeroKey));

    // Omitting a colliding entry cannot turn an inclusion into an absence.
    const ReferenceRawBucket omitted{{second, second_hash}};
    BOOST_CHECK(!name_state::VerifyProof(
        valid_root, first, ReferenceLeafProof(uint256::ZERO, omitted), ZeroKey));

    auto impossible_count{valid_proof};
    impossible_count.resize(4 + 32);
    TestAppendU32(impossible_count, 0xffffffffU);
    BOOST_CHECK(!name_state::VerifyProof(valid_root, query, impossible_count, ZeroKey));
}

BOOST_AUTO_TEST_CASE(strict_record_preimages_and_proof_limits)
{
    const RawName name{'n'}, absent{'a'};
    const Record record{MakeRecord(7)};
    const auto body{TestRecordBody(record)};
    BOOST_CHECK_EQUAL(
        name_state::HashRecord(record).GetHex(), TestRecordBodyHash(body).GetHex());
    const uint256 root{ReferenceRecordRoot(uint256::ZERO, name, body)};
    const auto proof{ReferenceRecordProof(uint256::ZERO, name, body)};
    const auto valid{name_state::VerifyProof(root, name, proof, ZeroKey)};
    BOOST_REQUIRE(valid);
    BOOST_REQUIRE(valid->status == ProofStatus::INCLUSION);
    BOOST_REQUIRE(valid->record);
    BOOST_CHECK(*valid->record == record);

    // A present bucket entry must have exactly one complete record preimage.
    for (size_t size{0}; size < proof.size(); ++size) {
        BOOST_TEST_CONTEXT("truncated inclusion proof size " << size) {
            BOOST_CHECK(!name_state::VerifyProof(
                root, name, std::span<const unsigned char>{proof}.first(size), ZeroKey));
        }
    }
    auto trailing{proof};
    trailing.push_back(0);
    BOOST_CHECK(!name_state::VerifyProof(root, name, trailing, ZeroKey));
    BOOST_CHECK(!name_state::VerifyProof(root, absent, proof, ZeroKey));
    BOOST_CHECK(!name_state::VerifyProof(
        root, name, ReferenceLeafProof(
                        uint256::ZERO, {{name, TestRecordBodyHash(body)}}), ZeroKey));

    auto wrong_record{proof};
    wrong_record.back() ^= 1;
    BOOST_CHECK(!name_state::VerifyProof(root, name, wrong_record, ZeroKey));
    auto impossible_outer_length{proof};
    const size_t outer_length_offset{proof.size() - body.size() - 4};
    for (unsigned i{0}; i < 4; ++i) impossible_outer_length[outer_length_offset + i] = 0xff;
    BOOST_CHECK(!name_state::VerifyProof(root, name, impossible_outer_length, ZeroKey));

    // Recompute both the record commitment and root for malformed bodies. This
    // distinguishes strict body parsing from an unrelated root mismatch.
    for (size_t size{0}; size < body.size(); ++size) {
        const std::vector<unsigned char> truncated{body.begin(), body.begin() + size};
        BOOST_TEST_CONTEXT("root-valid truncated record body size " << size) {
            BOOST_CHECK(!name_state::VerifyProof(
                ReferenceRecordRoot(uint256::ZERO, name, truncated), name,
                ReferenceRecordProof(uint256::ZERO, name, truncated), ZeroKey));
        }
    }
    auto body_trailing{body};
    body_trailing.push_back(0);
    BOOST_CHECK(!name_state::VerifyProof(
        ReferenceRecordRoot(uint256::ZERO, name, body_trailing), name,
        ReferenceRecordProof(uint256::ZERO, name, body_trailing), ZeroKey));

    auto huge_value_length{body};
    for (unsigned i{0}; i < 4; ++i) huge_value_length[40 + i] = 0xff;
    BOOST_CHECK(!name_state::VerifyProof(
        ReferenceRecordRoot(uint256::ZERO, name, huge_value_length), name,
        ReferenceRecordProof(uint256::ZERO, name, huge_value_length), ZeroKey));
    auto huge_script_length{body};
    const size_t script_length_offset{44 + record.value.size()};
    for (unsigned i{0}; i < 4; ++i) huge_script_length[script_length_offset + i] = 0xff;
    BOOST_CHECK(!name_state::VerifyProof(
        ReferenceRecordRoot(uint256::ZERO, name, huge_script_length), name,
        ReferenceRecordProof(uint256::ZERO, name, huge_script_length), ZeroKey));

    // Empty variable-length fields remain canonical and are not truncations.
    Record empty_fields{record};
    empty_fields.value.clear();
    empty_fields.owner_script.clear();
    const auto empty_body{TestRecordBody(empty_fields)};
    const auto empty_result{name_state::VerifyProof(
        ReferenceRecordRoot(uint256::ZERO, name, empty_body), name,
        ReferenceRecordProof(uint256::ZERO, name, empty_body), ZeroKey)};
    BOOST_REQUIRE(empty_result);
    BOOST_REQUIRE(empty_result->record);
    BOOST_CHECK(*empty_result->record == empty_fields);

    RadixTree tree{ZeroKey};
    BOOST_REQUIRE(tree.Set(name, record));
    const auto small_proof{tree.CreateProof(name)};
    BOOST_REQUIRE(small_proof);
    const size_t overhead{small_proof->size() - record.value.size()};

    Record exact_limit{record};
    exact_limit.value.resize(name_state::MAX_PROOF_BYTES - overhead);
    BOOST_REQUIRE(tree.Set(name, exact_limit));
    const auto exact_proof{tree.CreateProof(name)};
    BOOST_REQUIRE(exact_proof);
    BOOST_REQUIRE_EQUAL(exact_proof->size(), name_state::MAX_PROOF_BYTES);
    const auto exact_result{Verify(tree, name, *exact_proof, true)};
    BOOST_REQUIRE(exact_result);
    BOOST_REQUIRE(exact_result->record);
    BOOST_CHECK_EQUAL(exact_result->record->value.size(), exact_limit.value.size());

    Record over_limit{exact_limit};
    over_limit.value.push_back(0);
    BOOST_REQUIRE(tree.Set(name, over_limit));
    BOOST_CHECK(!tree.CreateProof(name));
    const std::vector<unsigned char> oversize(name_state::MAX_PROOF_BYTES + 1, 0);
    BOOST_CHECK(!Verify(tree, name, oversize, true));
}

BOOST_AUTO_TEST_SUITE_END()
