// Copyright (c) 2026 The Namecoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_NAMES_STATE_COMMITMENT_H
#define BITCOIN_NAMES_STATE_COMMITMENT_H

#include <primitives/transaction.h>
#include <script/script.h>
#include <uint256.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

class CNameData;

namespace name_state
{

using RawName = std::vector<unsigned char>;
using KeyFunction = std::function<uint256(std::span<const unsigned char>)>;

/** Maximum encoded proof accepted or emitted by this prototype. */
inline constexpr size_t MAX_PROOF_BYTES{1024 * 1024};

/** The exact active-name record fields committed by radix v1. */
struct Record
{
    uint32_t update_height{0};
    COutPoint update_outpoint{};
    RawName value{};
    CScript owner_script{};

    static Record FromNameData(const CNameData& data);

    friend bool operator==(const Record&, const Record&) = default;
};

/** SHA256d(raw_name), retained in Core's raw uint256 byte order. */
uint256 KeyForName(std::span<const unsigned char> raw_name);

/** H("NMC1RCRD" || exact_record_body). */
uint256 HashRecord(const Record& record);

enum class ProofStatus
{
    INCLUSION,
    ABSENCE,
};

struct ProofResult
{
    ProofStatus status;
    std::optional<Record> record;
};

namespace detail
{
struct RadixNode;
} // namespace detail

/**
 * Canonical path-compressed binary Merkle radix map.
 *
 * Nodes are immutable and updates path-copy.  Copies therefore preserve their
 * root snapshots.  The injectable key function exists for deterministic tests,
 * including collision buckets; production callers should use the default.
 */
class RadixTree
{
private:
    std::shared_ptr<const detail::RadixNode> m_root;
    size_t m_size{0};
    KeyFunction m_key_function;

public:
    explicit RadixTree(KeyFunction key_function = {});

    uint256 GetRoot() const;
    size_t Size() const { return m_size; }
    bool Empty() const { return m_size == 0; }

    /** Insert or replace exactly one raw name. */
    bool Set(const RawName& raw_name, const Record& record);
    /** Erase exactly one raw name, returning whether it was present. */
    bool Erase(const RawName& raw_name);
    std::optional<Record> Find(const RawName& raw_name) const;

    /** Return std::nullopt when no bounded proof can be encoded. */
    std::optional<std::vector<unsigned char>> CreateProof(const RawName& raw_name) const;
};

/** Strictly verify and consume one bounded radix v1 proof. */
std::optional<ProofResult> VerifyProof(
    const uint256& expected_root,
    const RawName& raw_name,
    std::span<const unsigned char> proof,
    KeyFunction key_function = {});

} // namespace name_state

#endif // BITCOIN_NAMES_STATE_COMMITMENT_H
