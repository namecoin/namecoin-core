// Copyright (c) 2026 The Namecoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef H_BITCOIN_NAMES_STATE_COMMITMENT_VALIDATION
#define H_BITCOIN_NAMES_STATE_COMMITMENT_VALIDATION

#include <names/state_commitment.h>
#include <primitives/transaction.h>

#include <optional>

class CBlock;
class CCoinsView;

namespace name_state
{

/** Recompute Active(H) from Core's validated parent name view.
 *
 * This deliberately scans the complete name view for the experimental
 * prototype.  It is not the persistent snapshot implementation required for
 * production activation.  Expiration is evaluated at H+1, after ConnectBlock's
 * full post-state transition at H.
 */
std::optional<uint256> ComputeActiveNameStateRoot(const CCoinsView& view, unsigned state_height);

/** Exact zero-value OP_RETURN output committing one NMC1 v1 root. */
CTxOut MakeNameStateCommitmentOutput(const uint256& root);

/** Whether an output is a canonical-push NMC1 lookalike and therefore must be
 * validated rather than ignored after activation. */
bool IsNameStateCommitmentCandidate(const CTxOut& output);

enum class CommitmentStatus
{
    VALID,
    MISSING,
    DUPLICATE,
    MALFORMED,
    WRONG_ROOT,
};

struct CommitmentCheck
{
    CommitmentStatus status;
    std::optional<uint256> root;
};

/** Require exactly one canonical NMC1 output in the coinbase and, when given,
 * the exact expected parent-state root. */
CommitmentCheck CheckNameStateCommitment(
    const CBlock& block, const std::optional<uint256>& expected_root = std::nullopt);

} // namespace name_state

#endif // H_BITCOIN_NAMES_STATE_COMMITMENT_VALIDATION
