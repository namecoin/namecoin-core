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
    const std::string name{"d/test-" + std::to_string(i)};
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

uint256 ReferenceLeafHash(const uint256& key, ReferenceEntries entries)
{
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        return a.first < b.first;
    });
    std::vector<unsigned char> body;
    TestAppendHash(body, key);
    TestAppendU32(body, entries.size());
    for (const auto& [name, record] : entries) {
        TestAppendU32(body, name.size());
        body.insert(body.end(), name.begin(), name.end());
        TestAppendHash(body, name_state::HashRecord(record));
    }
    return TestTaggedHash("NMC1LEAF", body);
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

BOOST_AUTO_TEST_SUITE_END()
