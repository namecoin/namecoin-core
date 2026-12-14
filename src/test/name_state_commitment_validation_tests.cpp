// Copyright (c) 2026 The Namecoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <boost/test/unit_test.hpp>

#include <names/state_commitment_validation.h>
#include <primitives/block.h>
#include <uint256.h>

namespace
{

CBlock CoinbaseBlock(const std::vector<CTxOut>& outputs)
{
    CMutableTransaction coinbase;
    coinbase.vin.resize(1);
    coinbase.vin[0].prevout.SetNull();
    coinbase.vout = outputs;

    CBlock block;
    block.vtx.push_back(MakeTransactionRef(std::move(coinbase)));
    return block;
}

const CTxOut PAYOUT{50 * COIN, CScript() << OP_TRUE};

} // namespace

BOOST_AUTO_TEST_SUITE(name_state_commitment_validation_tests)

BOOST_AUTO_TEST_CASE(canonical_output_and_position_independence)
{
    const uint256 root{uint256::ONE};
    const CTxOut commitment{name_state::MakeNameStateCommitmentOutput(root)};
    BOOST_CHECK_EQUAL(commitment.nValue, 0);
    BOOST_CHECK_EQUAL(commitment.scriptPubKey.size(), 39U);
    BOOST_CHECK_EQUAL(commitment.scriptPubKey[0], OP_RETURN);
    BOOST_CHECK_EQUAL(commitment.scriptPubKey[1], 37);
    BOOST_CHECK_EQUAL(commitment.scriptPubKey[2], 'N');
    BOOST_CHECK_EQUAL(commitment.scriptPubKey[3], 'M');
    BOOST_CHECK_EQUAL(commitment.scriptPubKey[4], 'C');
    BOOST_CHECK_EQUAL(commitment.scriptPubKey[5], '1');
    BOOST_CHECK_EQUAL(commitment.scriptPubKey[6], 1);

    for (const auto& outputs : {
             std::vector<CTxOut>{PAYOUT, commitment},
             std::vector<CTxOut>{commitment, PAYOUT},
             std::vector<CTxOut>{PAYOUT, commitment, PAYOUT},
         }) {
        const CBlock block{CoinbaseBlock(outputs)};
        const auto check{name_state::CheckNameStateCommitment(block, root)};
        BOOST_CHECK(check.status == name_state::CommitmentStatus::VALID);
        BOOST_REQUIRE(check.root);
        BOOST_CHECK(*check.root == root);
    }
}

BOOST_AUTO_TEST_CASE(missing_duplicate_and_wrong_root)
{
    const uint256 root{uint256::ONE};
    const CTxOut commitment{name_state::MakeNameStateCommitmentOutput(root)};
    BOOST_CHECK(name_state::CheckNameStateCommitment(CoinbaseBlock({PAYOUT}), root).status
                == name_state::CommitmentStatus::MISSING);
    BOOST_CHECK(name_state::CheckNameStateCommitment(
                    CoinbaseBlock({PAYOUT, commitment, commitment}), root).status
                == name_state::CommitmentStatus::DUPLICATE);
    BOOST_CHECK(name_state::CheckNameStateCommitment(
                    CoinbaseBlock({PAYOUT, commitment}), uint256::ZERO).status
                == name_state::CommitmentStatus::WRONG_ROOT);
}

BOOST_AUTO_TEST_CASE(malformed_commitments)
{
    const uint256 root{uint256::ONE};
    CTxOut malformed{name_state::MakeNameStateCommitmentOutput(root)};
    malformed.nValue = 1;
    BOOST_CHECK(name_state::CheckNameStateCommitment(
                    CoinbaseBlock({PAYOUT, malformed}), root).status
                == name_state::CommitmentStatus::MALFORMED);

    malformed = name_state::MakeNameStateCommitmentOutput(root);
    malformed.scriptPubKey[6] = 2;
    BOOST_CHECK(name_state::CheckNameStateCommitment(
                    CoinbaseBlock({PAYOUT, malformed}), root).status
                == name_state::CommitmentStatus::MALFORMED);

    malformed.scriptPubKey = CScript() << OP_RETURN
        << std::vector<unsigned char>{'N', 'M', 'C', '1', 1};
    BOOST_CHECK(name_state::CheckNameStateCommitment(
                    CoinbaseBlock({PAYOUT, malformed}), root).status
                == name_state::CommitmentStatus::MALFORMED);

    malformed = name_state::MakeNameStateCommitmentOutput(root);
    malformed.scriptPubKey << OP_0;
    BOOST_CHECK(name_state::CheckNameStateCommitment(
                    CoinbaseBlock({PAYOUT, malformed}), root).status
                == name_state::CommitmentStatus::MALFORMED);
}

BOOST_AUTO_TEST_CASE(unrelated_outputs_are_not_commitments)
{
    const uint256 root{uint256::ONE};
    const CTxOut unrelated{0, CScript() << OP_RETURN
        << std::vector<unsigned char>{'N', 'M', 'C', '2', 1, 2, 3}};
    BOOST_CHECK(name_state::CheckNameStateCommitment(
                    CoinbaseBlock({PAYOUT, unrelated}), root).status
                == name_state::CommitmentStatus::MISSING);

    std::vector<unsigned char> noncanonical{'N', 'M', 'C', '1', 1};
    noncanonical.resize(37, 0);
    const CTxOut pushdata{0, CScript() << OP_RETURN << OP_PUSHDATA1
        << static_cast<unsigned char>(noncanonical.size()) << noncanonical};
    BOOST_CHECK(name_state::CheckNameStateCommitment(
                    CoinbaseBlock({PAYOUT, pushdata}), root).status
                == name_state::CommitmentStatus::MISSING);
}

BOOST_AUTO_TEST_SUITE_END()
