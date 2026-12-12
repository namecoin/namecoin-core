# Namecoin name-state radix v1 prototype

**Status: experimental specification and prototype only.**  This document does
not activate a consensus rule, freeze a deployed wire format, or claim that the
radix design has passed independent review or mainnet-scale benchmarks.

The authenticated map contains raw Namecoin names and their active records.  A
key is the 32 raw bytes of `SHA256d(raw_name)`, in Core's internal `uint256`
byte order.  Bits are consumed from byte 0 through byte 31, most-significant
bit first.  Core's `GetHex()` displays these bytes in reverse order; display
hex is never used as hash input.

All hashes below are `H(x) = SHA256(SHA256(x))`.  Integers are unsigned and
little-endian.  The domain tags are exactly eight ASCII bytes each.

## Committed records and nodes

```
record_body = u32LE(update_height)
            || txid_raw32 || u32LE(vout)
            || u32LE(value_length) || value
            || u32LE(owner_script_length) || owner_script
recordHash  = H("NMC1RCRD" || record_body)

bucket_entry = u32LE(name_length) || raw_name || recordHash
leaf         = H("NMC1LEAF" || key32 || u32LE(bucket_count)
                 || bucket_entries)
extension    = H("NMC1EXTN" || u16LE(prefix_bit_length)
                 || packed_prefix || child_hash32)
branch       = H("NMC1BRCH" || left_hash32 || right_hash32)
```

The transaction id in an outpoint is its exact 32-byte consensus
serialization, not its reversed RPC display string.  The owner script is the
raw `scriptPubKey` retained in `CNameData`; value and script lengths are not
UI policy limits.

The empty root is 32 zero bytes.  A branch has two nonzero children.  A leaf
has a nonempty bucket.  Entries in a collision bucket are sorted by raw name
in unsigned lexicographic order and have no duplicate names.  Every entry in
one leaf has the same committed key.  No actual SHA256d collision is claimed;
tests inject a key function to exercise buckets.

An extension has a nonempty prefix and a branch child.  Prefix bits are packed
MSB-first and unused low bits in the final byte are zero.  A branch may directly
contain another branch.  A single leaf absorbs the remainder of its path.
Deletion collapses unary paths.  Consequently, a root is a function only of the
map contents, not of mutation history.

## Proof bytes

```
u8(version = 1) || u8(terminal_kind) || u16LE(internal_frame_count)
|| root_to_terminal_frames || terminal_data
```

There are at most 256 internal frames.  A branch frame is
`0x00 || sibling_hash32`.  At the current depth, the requested key bit selects
the current child and hence the sibling side.  An extension frame is
`0x01 || u16LE(prefix_bit_length) || packed_prefix || child_hash32`.

Terminal kinds are:

* **0 — empty root.**  No frames or terminal data; the expected root is zero.
* **1 — extension mismatch.**  The final frame is an extension whose prefix
  differs from the requested key at the current depth.  There is no terminal
  data.  Its opaque child hash is authenticated by the expected root, not
  shape-checked without a preimage.
* **2 — leaf.**  Terminal data starts with
  `key32 || u32LE(bucket_count) || bucket_entries`.  If and only if the exact
  raw name occurs in the exact key's bucket, this is followed by
  `u32LE(record_body_length) || record_body`.  Its hash must equal the bucket
  entry's record hash.

A different-key leaf and a same-key bucket without the requested raw name are
absence proofs and carry no record body.  Encountering the requested raw name
in a different computed key's bucket is malformed, not absence.  Inclusion and
absence are derived from the key/name match; there is no status flag to
override them.

A continuing extension's supplied child hash must equal the recomputed child
hash, and its revealed child must be a branch.  Extension chains, an extension
whose child is a leaf, empty prefixes, bad padding, zero branch children,
depths over 256 bits, duplicate or unsorted bucket names, missing or extra
record bytes, unknown tags/kinds, and trailing proof bytes are invalid.
Depth is the number of key bits consumed before a node.  A terminal exact-key
leaf absorbs the remaining bits through depth 256; a different-key leaf may
terminate earlier.  A branch consumes one bit, so its depth is at most 255.
An extension's child branch is at depth at most 255.

The prototype limits encoded proofs to 1 MiB.  Oversize or otherwise
unavailable proofs are resource failures, never absence.  Verifiers must check
all lengths against remaining input before allocating or reading and must
consume the entire proof.

## Scope boundary

This module does not compute `Active(H)`, connect blocks, persist snapshots,
create coinbase commitments, expose RPC, or integrate Electrum clients.  Those
are separate milestones.  A verified absence concerns only one authenticated
active-state snapshot; it is not a claim about historical registration,
mempool state, censorship, or currentness outside that snapshot.
