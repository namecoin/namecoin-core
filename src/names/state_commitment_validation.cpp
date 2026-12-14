// Copyright (c) 2026 The Namecoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <names/state_commitment_validation.h>

#include <coins.h>
#include <names/common.h>
#include <primitives/block.h>

#include <cstring>
#include <memory>

namespace name_state
{
namespace
{

constexpr unsigned char COMMITMENT_VERSION{1};
constexpr size_t COMMITMENT_PAYLOAD_SIZE{4 + 1 + 32};
constexpr size_t COMMITMENT_SCRIPT_SIZE{2 + COMMITMENT_PAYLOAD_SIZE};
constexpr unsigned char COMMITMENT_MAGIC[4]{'N', 'M', 'C', '1'};

} // namespace

std::optional<uint256> ComputeActiveNameStateRoot(const CCoinsView& view, unsigned state_height)
{
    RadixTree tree;
    std::unique_ptr<CNameIterator> iterator{view.IterateNames()};
    if (!iterator) return std::nullopt;
    iterator->seek({});

    valtype name;
    CNameData data;
    while (iterator->next(name, data)) {
        if (data.isExpired(state_height + 1)) continue;
        if (!tree.Set(name, Record::FromNameData(data))) return std::nullopt;
    }
    return tree.GetRoot();
}

CTxOut MakeNameStateCommitmentOutput(const uint256& root)
{
    std::vector<unsigned char> payload(COMMITMENT_PAYLOAD_SIZE);
    std::memcpy(payload.data(), COMMITMENT_MAGIC, 4);
    payload[4] = COMMITMENT_VERSION;
    std::memcpy(payload.data() + 5, root.data(), 32);

    CTxOut output;
    output.nValue = 0;
    output.scriptPubKey = CScript() << OP_RETURN << payload;
    assert(output.scriptPubKey.size() == COMMITMENT_SCRIPT_SIZE);
    return output;
}

bool IsNameStateCommitmentCandidate(const CTxOut& output)
{
    const CScript& script{output.scriptPubKey};
    if (script.size() < 6 || script[0] != OP_RETURN) return false;

    // NMC1 v1 uses a single direct push.  Recognise malformed direct-push
    // lengths and trailing bytes as commitments too, so they cannot be used
    // to bypass duplicate or canonical-encoding checks after activation.
    if (script[1] > OP_PUSHDATA1 - 1) return false;
    return std::memcmp(script.data() + 2, COMMITMENT_MAGIC, 4) == 0;
}

CommitmentCheck CheckNameStateCommitment(const CBlock& block, const std::optional<uint256>& expected_root)
{
    if (block.vtx.empty() || !block.vtx[0]->IsCoinBase()) {
        return {CommitmentStatus::MALFORMED, std::nullopt};
    }

    const CTxOut* candidate{nullptr};
    size_t count{0};
    for (const CTxOut& output : block.vtx[0]->vout) {
        if (!IsNameStateCommitmentCandidate(output)) continue;
        ++count;
        candidate = &output;
    }
    if (count == 0) return {CommitmentStatus::MISSING, std::nullopt};
    if (count != 1) return {CommitmentStatus::DUPLICATE, std::nullopt};

    const CScript& script{candidate->scriptPubKey};
    if (candidate->nValue != 0 || script.size() != COMMITMENT_SCRIPT_SIZE
        || script[1] != COMMITMENT_PAYLOAD_SIZE || script[6] != COMMITMENT_VERSION) {
        return {CommitmentStatus::MALFORMED, std::nullopt};
    }

    const uint256 root{std::span<const unsigned char>{script}.subspan(7, 32)};
    if (expected_root && root != *expected_root) {
        return {CommitmentStatus::WRONG_ROOT, root};
    }
    return {CommitmentStatus::VALID, root};
}

} // namespace name_state
