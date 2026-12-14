#!/usr/bin/env python3
# Copyright (c) 2026 The Namecoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Generate independent byte-exact vectors for the name-state radix prototype.

This is deliberately a naive sorted-map implementation.  It does not model the
C++ insertion/deletion algorithm.  Hash bytes everywhere are Core's raw uint256
order; reverse them only for the explicitly labelled display fields.
"""

import hashlib
import json
import sys


def h(data):
    return hashlib.sha256(hashlib.sha256(data).digest()).digest()


def u16(n):
    return n.to_bytes(2, "little")


def u32(n):
    return n.to_bytes(4, "little")


def bit(key, depth):
    return (key[depth // 8] >> (7 - depth % 8)) & 1


def pack(bits):
    out = bytearray((len(bits) + 7) // 8)
    for i, value in enumerate(bits):
        if value:
            out[i // 8] |= 0x80 >> (i % 8)
    return bytes(out)


def record_body(record):
    return (
        u32(record["update_height"])
        + bytes.fromhex(record["txid_raw"])
        + u32(record["vout"])
        + u32(len(bytes.fromhex(record["value"])))
        + bytes.fromhex(record["value"])
        + u32(len(bytes.fromhex(record["owner_script"])))
        + bytes.fromhex(record["owner_script"])
    )


def record_hash(record):
    return h(b"NMC1RCRD" + record_body(record))


def leaf_preimage(key, entries):
    entries = sorted(entries, key=lambda entry: bytes.fromhex(entry["name"]))
    return (
        key
        + u32(len(entries))
        + b"".join(
            u32(len(bytes.fromhex(entry["name"])))
            + bytes.fromhex(entry["name"])
            + record_hash(entry["record"])
            for entry in entries
        )
    )


def leaf_hash(key, entries):
    return h(b"NMC1LEAF" + leaf_preimage(key, entries))


def extension_hash(prefix, child):
    return h(b"NMC1EXTN" + u16(len(prefix)) + pack(prefix) + child)


def branch_hash(left, right):
    assert left != bytes(32) and right != bytes(32)
    return h(b"NMC1BRCH" + left + right)


def build(groups, depth=0):
    """Return (kind, hash, payload), splitting a sorted key-group map."""
    if len(groups) == 1:
        key = next(iter(groups))
        return ("leaf", leaf_hash(key, groups[key]), (key, groups[key]))

    keys = sorted(groups)
    split = depth
    while bit(keys[0], split) == bit(keys[-1], split):
        split += 1
    left = {key: value for key, value in groups.items() if not bit(key, split)}
    right = {key: value for key, value in groups.items() if bit(key, split)}
    left_node = build(left, split + 1)
    right_node = build(right, split + 1)
    branch = ("branch", branch_hash(left_node[1], right_node[1]), (left_node, right_node))
    if split == depth:
        return branch
    prefix = [bit(keys[0], i) for i in range(depth, split)]
    return ("extension", extension_hash(prefix, branch[1]), (prefix, branch))


def proof_for(root, query_key, query_name):
    frames = []
    node = root
    terminal_kind = 2
    depth = 0
    while node[0] != "leaf":
        if node[0] == "branch":
            left, right = node[2]
            selected = right if bit(query_key, depth) else left
            sibling = left if selected is right else right
            frames.append((0, 1, sibling[1]))
            depth += 1
            node = selected
        else:
            prefix, branch = node[2]
            frames.append((1, len(prefix), (prefix, branch[1])))
            if any(bit(query_key, depth + i) != value for i, value in enumerate(prefix)):
                terminal_kind = 1
                node = None
                break
            depth += len(prefix)
            node = branch

    out = bytearray((1, terminal_kind)) + bytearray(u16(len(frames)))
    for tag, _, payload in frames:
        out.append(tag)
        if tag == 0:
            out += payload
        else:
            prefix, child_hash = payload
            out += u16(len(prefix)) + pack(prefix) + child_hash
    if terminal_kind == 1:
        return bytes(out), False

    key, entries = node[2]
    out += leaf_preimage(key, entries)
    included = False
    if key == query_key:
        for entry in entries:
            if bytes.fromhex(entry["name"]) == query_name:
                body = record_body(entry["record"])
                out += u32(len(body)) + body
                included = True
                break
    return bytes(out), included


def key_sha256d(name):
    return h(name)


def key_zero(_name):
    return bytes(32)


def make_vector(label, entries, query, key_function, key_mode):
    query_name = bytes.fromhex(query)
    groups = {}
    for entry in entries:
        key = key_function(bytes.fromhex(entry["name"]))
        groups.setdefault(key, []).append(entry)
    if not groups:
        return {
            "label": label,
            "key_mode": key_mode,
            "entries": entries,
            "query": query,
            "root": bytes(32).hex(),
            "root_display": bytes(32).hex(),
            "proof": "01000000",
            "included": False,
        }
    root = build(groups)
    proof, included = proof_for(root, key_function(query_name), query_name)
    return {
        "label": label,
        "key_mode": key_mode,
        "entries": entries,
        "query": query,
        "root": root[1].hex(),
        "root_display": root[1][::-1].hex(),
        "proof": proof.hex(),
        "included": included,
    }


def main():
    record1 = {
        "update_height": 0x12345678,
        "txid_raw": bytes(range(32)).hex(),
        "txid_display": bytes(range(32))[::-1].hex(),
        "vout": 0x78563412,
        "value": "004e4d43ff",
        "owner_script": "6a0474657374",
    }
    record2 = {
        "update_height": 42,
        "txid_raw": "ff" * 32,
        "txid_display": "ff" * 32,
        "vout": 7,
        "value": "",
        "owner_script": "51",
    }
    name1 = "642f6578616d706c65"
    name1_key = key_sha256d(bytes.fromhex(name1))
    name2 = None
    for i in range(1000):
        candidate = f"d/other-{i}".encode()
        # A five-bit common prefix exercises non-byte-aligned extension packing.
        if key_sha256d(candidate)[0] >> 3 == name1_key[0] >> 3:
            name2 = candidate.hex()
            break
    assert name2 is not None
    entries = [{"name": name1, "record": record1}, {"name": name2, "record": record2}]

    # Find a query that terminates at the two-leaf root extension mismatch.
    mismatch_query = None
    groups = {key_sha256d(bytes.fromhex(e["name"])): [e] for e in entries}
    root = build(groups)
    assert root[0] == "extension"
    prefix = root[2][0]
    for i in range(1000):
        candidate = f"d/absent-{i}".encode()
        key = key_sha256d(candidate)
        if any(bit(key, j) != value for j, value in enumerate(prefix)):
            mismatch_query = candidate.hex()
            break
    assert mismatch_query is not None

    collision_entries = [
        {"name": "ff00", "record": record2},
        {"name": "01", "record": record1},
        {"name": "80", "record": record2},
    ]
    vectors = [
        make_vector("empty", [], name1, key_sha256d, "sha256d"),
        make_vector("single-inclusion", entries[:1], name1, key_sha256d, "sha256d"),
        make_vector("single-different-key-absence", entries[:1], name2, key_sha256d, "sha256d"),
        make_vector("two-first-inclusion", entries, name1, key_sha256d, "sha256d"),
        make_vector("two-second-inclusion", entries, name2, key_sha256d, "sha256d"),
        make_vector("two-extension-mismatch", entries, mismatch_query, key_sha256d, "sha256d"),
        make_vector("collision-first-inclusion", collision_entries, "01", key_zero, "zero"),
        make_vector("collision-last-inclusion", collision_entries, "ff00", key_zero, "zero"),
        make_vector("collision-bucket-absence", collision_entries, "02", key_zero, "zero"),
    ]
    json.dump(vectors, sys.stdout, indent=2)
    sys.stdout.write("\n")


if __name__ == "__main__":
    main()
