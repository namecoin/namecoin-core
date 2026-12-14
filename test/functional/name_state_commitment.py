#!/usr/bin/env python3
# Copyright (c) 2026 The Namecoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.

"""End-to-end tests for the experimental delayed NMC1 name-state root."""

from io import BytesIO
from pathlib import Path
import sys

sys.path.insert (0, str (Path (__file__).resolve ().parents[2]
                         / "contrib" / "name-state-commitment"))

from radix_reference import Record, root as radix_root  # type: ignore[import-not-found]

from test_framework.address import address_to_scriptpubkey
from test_framework.auxpow import reverseHex
from test_framework.auxpow_testing import (
  computeAuxpow,
  mineAuxpowBlock,
)
from test_framework.blocktools import (
  add_witness_commitment,
  create_block,
  create_coinbase,
)
from test_framework.messages import (
  CAuxPow,
  CTxOut,
  uint256_from_compact,
)
from test_framework.names import NameTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error

ACTIVATION_HEIGHT = 501
NAME_EXPIRATION_DEPTH = 30
NMC1_PREFIX = bytes.fromhex ("6a254e4d433101")
ZERO32 = bytes (32)


def commitmentScript (root):
  return NMC1_PREFIX + root


class NameStateCommitmentTest (NameTestFramework):

  def set_test_params (self):
    self.setup_clean_chain = True
    self.setup_name_test ([[
      "-allowexpired",
      "-limitnamechains=10",
      "-namehistory",
      f"-namestateactivationheight={ACTIVATION_HEIGHT}",
    ]])

  def activeRoot (self, state_height):
    """Independently construct R(state_height) from raw name RPC data."""
    rows = self.node.name_scan ("", 500, {
      "nameEncoding": "hex",
      "valueEncoding": "hex",
    })
    records = {}
    for row in rows:
      # ConnectBlock(H) applies ExpireNames(H+1).  In particular, a name
      # with expires_in == 1 is still RPC-active but absent from R(H).
      if row["height"] + NAME_EXPIRATION_DEPTH <= state_height + 1:
        continue
      name = bytes.fromhex (row["name"])
      outpoint = (bytes.fromhex (row["txid"])[::-1]
                  + row["vout"].to_bytes (4, "little"))
      owner_script = bytes (address_to_scriptpubkey (row["address"]))
      records[name] = Record (
        update_height=row["height"],
        outpoint=outpoint,
        value=bytes.fromhex (row["value"]),
        owner_script=owner_script,
      )
    return radix_root (records)

  def nextCommitment (self):
    tmpl = self.node.getblocktemplate ({"rules": ["segwit"]})
    script = bytes.fromhex (tmpl["name_state_commitment"])
    assert_equal (script[:7], NMC1_PREFIX)
    assert_equal (len (script), 39)
    return tmpl, script

  def checkNextRoot (self):
    expected = self.activeRoot (self.node.getblockcount ())
    tmpl, script = self.nextCommitment ()
    assert_equal (script[7:], expected)
    return tmpl, script

  def blockCommitment (self, block_hash):
    block = self.node.getblock (block_hash, 2)
    found = []
    for output in block["tx"][0]["vout"]:
      script = bytes.fromhex (output["scriptPubKey"]["hex"])
      if script.startswith (NMC1_PREFIX):
        assert_equal (output["value"], 0)
        assert_equal (len (script), 39)
        found.append (script[7:])
    assert_equal (len (found), 1)
    return found[0]

  def buildBlock (self, outputs, commitment_position=None):
    """Build a validly AuxPoW-sealed block with caller-chosen NMC1 outputs."""
    best_hash = self.node.getbestblockhash ()
    best = self.node.getblock (best_hash)
    height = best["height"] + 1
    block = create_block (
      int (best_hash, 16),
      create_coinbase (height),
      ntime=best["time"] + 1,
    )
    add_witness_commitment (block)
    if commitment_position is None:
      block.vtx[0].vout.extend (outputs)
    else:
      for offset, output in enumerate (outputs):
        block.vtx[0].vout.insert (commitment_position + offset, output)
    block.hashMerkleRoot = block.calc_merkle_root ()
    block.mark_auxpow ()

    block_hash = block.hash_hex
    target = b"%064x" % uint256_from_compact (block.nBits)
    auxpow_hex = computeAuxpow (block_hash, target, True)
    block.auxpow = CAuxPow ()
    block.auxpow.deserialize (BytesIO (bytes.fromhex (auxpow_hex)))
    return block, block_hash

  def submitAuxblock (self, auxblock):
    target = reverseHex (auxblock["_target"])
    proof = computeAuxpow (auxblock["hash"], target, True)
    assert self.node.submitauxblock (auxblock["hash"], proof)
    return auxblock["hash"]

  def rejectCommitmentBlock (self, outputs):
    tip = self.node.getbestblockhash ()
    block, _ = self.buildBlock (outputs)
    assert_equal (self.node.submitblock (block.serialize ().hex ()),
                  "bad-name-state-commitment")
    assert_equal (self.node.getbestblockhash (), tip)

  def run_test (self):
    self.node = self.nodes[0]
    node = self.node
    payout = node.get_deterministic_priv_key ().address

    self.log.info ("Check preactivation lookalikes and the activation boundary")
    self.generate (node, ACTIVATION_HEIGHT - 2)
    assert "name_state_commitment" not in node.getblocktemplate (
      {"rules": ["segwit"]})
    preactivation, preactivation_hash = self.buildBlock ([
      CTxOut (0, commitmentScript (ZERO32)),
      CTxOut (0, commitmentScript (ZERO32)),
    ])
    assert_equal (node.submitblock (preactivation.serialize ().hex ()), None)
    assert_equal (node.getbestblockhash (), preactivation_hash)
    assert_equal (node.getblockcount (), ACTIVATION_HEIGHT - 1)

    tmpl, empty_script = self.checkNextRoot ()
    assert_equal (empty_script[7:], ZERO32)
    assert "default_witness_commitment" in tmpl

    self.log.info ("Reject missing, duplicate, malformed and wrong roots")
    self.rejectCommitmentBlock ([])
    self.rejectCommitmentBlock ([
      CTxOut (0, empty_script),
      CTxOut (0, empty_script),
    ])
    unknown_version = bytearray (empty_script)
    unknown_version[6] = 2
    self.rejectCommitmentBlock ([CTxOut (0, bytes (unknown_version))])
    self.rejectCommitmentBlock ([
      CTxOut (0, b"\x6a\x05NMC1\x01"),
    ])
    self.rejectCommitmentBlock ([CTxOut (1, empty_script)])
    self.rejectCommitmentBlock ([
      CTxOut (0, commitmentScript (bytes ([1]) * 32)),
    ])

    self.log.info ("Accept an external GBT coinbase with NMC1 at position zero")
    activated, activated_hash = self.buildBlock (
      [CTxOut (0, empty_script)], commitment_position=0)
    scripts = [output.scriptPubKey.hex ()
               for output in activated.vtx[0].vout]
    assert tmpl["default_witness_commitment"] in scripts
    assert_equal (activated.vtx[0].vout[0].scriptPubKey, empty_script)
    assert_equal (node.submitblock (activated.serialize ().hex ()), None)
    assert_equal (node.getbestblockhash (), activated_hash)
    assert_equal (node.getblockcount (), ACTIVATION_HEIGHT)
    assert_equal (self.blockCommitment (activated_hash), ZERO32)

    self.log.info ("Check internal mining and cached AuxPoW submission")
    internal_hash = self.generate (node, 1)[0]
    assert_equal (self.blockCommitment (internal_hash), ZERO32)
    cached = node.createauxblock (payout)
    assert_equal (node.createauxblock (payout)["hash"], cached["hash"])
    auxpow_hash = self.submitAuxblock (cached)
    assert_equal (self.blockCommitment (auxpow_hash), ZERO32)

    self.log.info ("Check chained same-block updates and regeneration")
    stale = node.createauxblock (payout)
    name = "d/state"
    first_new = node.name_new (name)
    second_new = node.name_new (name)
    self.generate (node, 12)
    registration = self.firstupdateName (0, name, first_new, "first")
    update1 = node.name_update (name, "second")
    update2 = node.name_update (name, "third")
    regenerated = self.generateblock (
      node, payout, [registration, update1, update2])
    self.checkName (0, name, "third", None, False)
    assert_equal (self.blockCommitment (regenerated["hash"]), ZERO32)

    _, registered_script = self.checkNextRoot ()
    assert registered_script[7:] != ZERO32
    registered_tip = self.generate (node, 1)[0]
    assert_equal (self.blockCommitment (registered_tip),
                  registered_script[7:])

    refreshed = node.createauxblock (payout)
    assert_equal (refreshed["previousblockhash"], registered_tip)
    assert refreshed["hash"] != stale["hash"]
    stale_target = reverseHex (stale["_target"])
    stale_proof = computeAuxpow (stale["hash"], stale_target, True)
    assert_raises_rpc_error (-8, "block hash unknown", node.submitauxblock,
                             stale["hash"], stale_proof)
    refreshed_hash = self.submitAuxblock (refreshed)
    assert_equal (self.blockCommitment (refreshed_hash),
                  registered_script[7:])

    self.log.info ("Restore a byte-identical root over a two-block reorg")
    reorg_tip = node.getbestblockhash ()
    fork_height = node.getblockcount () - 1
    fork_hash = node.getblockhash (fork_height)
    node.invalidateblock (fork_hash)
    assert_equal (node.getblockcount (), fork_height - 1)
    self.checkNextRoot ()
    node.reconsiderblock (fork_hash)
    assert_equal (node.getbestblockhash (), reorg_tip)
    _, restored_script = self.checkNextRoot ()
    assert_equal (restored_script, registered_script)

    self.log.info ("Check the exact ExpireNames(H+1) root boundary")
    update_height = node.name_show (name)["height"]
    expiry_height = update_height + NAME_EXPIRATION_DEPTH
    self.generate (node, expiry_height - node.getblockcount () - 2)
    assert_equal (node.name_show (name)["expires_in"], 2)
    _, before_expiry = self.checkNextRoot ()
    assert before_expiry[7:] != ZERO32

    self.generate (node, 1)
    assert_equal (node.name_show (name)["expires_in"], 1)
    _, after_expiry = self.checkNextRoot ()
    assert_equal (after_expiry[7:], ZERO32)
    expiry_commitment = self.generate (node, 1)[0]
    assert_equal (self.blockCommitment (expiry_commitment), ZERO32)
    assert node.name_show (name)["expired"]

    self.log.info ("Check re-registration, restart and nonzero AuxPoW roots")
    rebirth = self.firstupdateName (0, name, second_new, "reborn")
    rebirth_block = self.generateblock (node, payout, [rebirth])
    self.checkName (0, name, "reborn", None, False)
    assert_equal (self.blockCommitment (rebirth_block["hash"]), ZERO32)

    _, rebirth_script = self.checkNextRoot ()
    assert rebirth_script[7:] != ZERO32
    self.restart_node (0)
    self.node = self.nodes[0]
    node = self.node
    _, restarted_script = self.checkNextRoot ()
    assert_equal (restarted_script, rebirth_script)

    nonzero_auxpow = mineAuxpowBlock (node, payout)
    assert_equal (self.blockCommitment (nonzero_auxpow), rebirth_script[7:])
    self.checkNextRoot ()


if __name__ == "__main__":
  NameStateCommitmentTest (__file__).main ()
