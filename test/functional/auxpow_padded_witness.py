#!/usr/bin/env python3
# Copyright (c) 2026 Daniel Kraft
# Distributed under the MIT software license, see the accompanying
# file license.txt or http://www.opensource.org/licenses/mit-license.php.

"""AuxPoW parent-coinbase witness padding must not invalidate the child block.

The child block hash commits only to the pure child header; the AuxPoW
payload (including the parent block's coinbase witness) is not part of the
child block identity.  AuxPoW verification uses the parent coinbase *txid*,
which is unaffected by witness data.

This test submits a valid AuxPoW block whose parent coinbase witness is
padded so that the block passes CheckBlock's stripped-size check but
exceeds MAX_BLOCK_WEIGHT, and then submits the same block (same child
block hash) with the unpadded AuxPoW.  The padded submission must be
rejected without permanently marking the honest block hash invalid:
the honest resubmission must be explicitly accepted (submitblock
returns None on success).
"""

from test_framework.blocktools import add_witness_commitment, create_block, create_coinbase
from test_framework.messages import (
    CAuxPow,
    CTxInWitness,
    MAX_BLOCK_WEIGHT,
    uint256_from_compact,
)
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal

from test_framework.auxpow_testing import computeAuxpow

from io import BytesIO


class AuxpowPaddedWitnessTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.setup_clean_chain = True
        self.extra_args = [["-whitelist=127.0.0.1"]]

    def run_test(self):
        node = self.nodes[0]

        self.log.info("Creating a valid AuxPoW block with a witness commitment...")
        blk, blk_hash = self.create_block()
        honest = self.add_auxpow(blk, blk_hash, padded=False)
        # Build a second, identical block (same child block hash) for the
        # padded variant; add_auxpow mutates the block in place.
        blk2, blk_hash2 = self.create_block()
        assert_equal(blk_hash2, blk_hash)
        padded = self.add_auxpow(blk2, blk_hash, padded=True)

        # Sanity: padding only the parent coinbase witness must not change
        # either the child block hash or the parent coinbase txid.
        assert_equal(honest.hash_hex, blk_hash)
        assert_equal(padded.hash_hex, blk_hash)
        assert_equal(honest.auxpow.txid_hex, padded.auxpow.txid_hex)
        assert len(padded.serialize()) > len(honest.serialize())

        # Sanity: the padded block must pass CheckBlock's stripped-size
        # check (stripped_size * 4 <= MAX_BLOCK_WEIGHT) but exceed the
        # block weight limit, so that the failure is (currently) a
        # cacheable bad-blk-weight rejection in ContextualCheckBlock.
        stripped = len(padded.serialize(with_witness=False))
        total = len(padded.serialize(with_witness=True))
        assert stripped * 4 <= MAX_BLOCK_WEIGHT
        assert 3 * stripped + total > MAX_BLOCK_WEIGHT

        tip = node.getbestblockhash()
        self.log.info("Submitting block with padded AuxPoW parent coinbase witness...")
        padded_result = node.submitblock(padded.serialize().hex())
        self.log.info(f"Padded submission result: {padded_result!r}")
        # The padded block itself is rejected (its AuxPoW pushes the
        # block over the weight limit), but the rejection must not be
        # cached against the child block hash.
        assert_equal(padded_result, 'bad-blk-weight')
        assert_equal(node.getbestblockhash(), tip)

        self.log.info("Submitting the same block with the honest (unpadded) AuxPoW...")
        honest_result = node.submitblock(honest.serialize().hex())
        self.log.info(f"Honest submission result: {honest_result!r}")

        # The honest submission must be explicitly accepted (submitblock
        # returns None on success), proving the padded submission did not
        # permanently invalidate the honest block hash.
        assert_equal(honest_result, None)
        assert_equal(node.getbestblockhash(), blk_hash)

    def create_block(self):
        """Create a valid block on the current tip, marked as AuxPoW.

        The witness commitment gives the child coinbase a witness, so the
        with-witness serialization is strictly larger than the
        without-witness one.  This lets the padded AuxPoW push the block
        over the weight limit while still passing the stripped-size check.
        """
        best_hash = self.nodes[0].getbestblockhash()
        best_block = self.nodes[0].getblock(best_hash)
        height = best_block["height"] + 1
        time = best_block["time"] + 1

        block = create_block(int(best_hash, 16), create_coinbase(height), ntime=time)
        block.mark_auxpow()
        add_witness_commitment(block)
        return block, block.hash_hex

    def add_auxpow(self, block, blk_hash, padded):
        """Attach a valid AuxPoW to the block, optionally padding the
        parent coinbase witness so that the block exceeds MAX_BLOCK_WEIGHT
        while its stripped size still passes CheckBlock."""
        target = b"%064x" % uint256_from_compact(block.nBits)
        auxpow_hex = computeAuxpow(blk_hash, target, True)
        auxpow = CAuxPow()
        auxpow.deserialize(BytesIO(bytes.fromhex(auxpow_hex)))
        block.auxpow = auxpow

        if padded:
            # Pad the parent coinbase witness with a single large stack
            # element.  The witness is not part of the parent coinbase
            # txid, so AuxPoW verification is unaffected.
            # Size the padding so that the stripped size (which, due to
            # TX_WITH_WITNESS in CAuxPow serialization, includes the
            # parent coinbase witness) is exactly MAX_BLOCK_WEIGHT / 4:
            # CheckBlock passes, but the weight check fails.  Adjust the
            # data length iteratively to absorb the segwit marker/flag
            # and compact-size overhead.
            target_stripped = MAX_BLOCK_WEIGHT // 4
            data_len = target_stripped - len(block.serialize(with_witness=False))
            for _ in range(4):
                witness = CTxInWitness()
                witness.scriptWitness.stack = [b"\x00" * data_len]
                auxpow.wit.vtxinwit = [witness]
                stripped = len(block.serialize(with_witness=False))
                if stripped == target_stripped:
                    break
                data_len += target_stripped - stripped
            else:
                raise AssertionError(f"could not size padding: stripped={stripped}")
            assert data_len > 252

        return block


if __name__ == "__main__":
    AuxpowPaddedWitnessTest(__file__).main()
