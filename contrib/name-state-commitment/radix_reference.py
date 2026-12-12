#!/usr/bin/env python3
# Copyright (c) 2026 The Namecoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Independent reference model for the experimental NMC1 radix format.

This is consensus-review tooling, not a production proof server.  It deliberately
builds a canonical tree from a complete map instead of mirroring the C++ update
algorithm.  All integers and hashes use the byte order specified in spvtodo01.
"""

from __future__ import annotations

from dataclasses import dataclass
import hashlib
from typing import Callable, Mapping

MAX_PROOF_BYTES = 1_048_576
ZERO32 = bytes(32)


def sha256d(data: bytes) -> bytes:
    return hashlib.sha256(hashlib.sha256(data).digest()).digest()


def u16le(value: int) -> bytes:
    assert 0 <= value <= 0xFFFF
    return value.to_bytes(2, "little")


def u32le(value: int) -> bytes:
    assert 0 <= value <= 0xFFFFFFFF
    return value.to_bytes(4, "little")


def tagged(tag: bytes, body: bytes) -> bytes:
    assert len(tag) == 8
    return sha256d(tag + body)


def bits(data: bytes):
    for byte in data:
        for shift in range(7, -1, -1):
            yield (byte >> shift) & 1


def pack_bits(values) -> bytes:
    values = list(values)
    result = bytearray((len(values) + 7) // 8)
    for index, bit in enumerate(values):
        assert bit in (0, 1)
        result[index // 8] |= bit << (7 - index % 8)
    return bytes(result)


@dataclass(frozen=True)
class Record:
    update_height: int
    outpoint: bytes
    value: bytes
    owner_script: bytes

    def body(self) -> bytes:
        if len(self.outpoint) != 36:
            raise ValueError("outpoint must use exact 36-byte consensus serialization")
        return (
            u32le(self.update_height)
            + self.outpoint
            + u32le(len(self.value))
            + self.value
            + u32le(len(self.owner_script))
            + self.owner_script
        )

    def hash(self) -> bytes:
        return tagged(b"NMC1RCRD", self.body())


@dataclass(frozen=True)
class Leaf:
    key: bytes
    entries: tuple[tuple[bytes, bytes], ...]

    def hash(self) -> bytes:
        body = bytearray(self.key)
        body += u32le(len(self.entries))
        for name, record_hash in self.entries:
            body += u32le(len(name)) + name + record_hash
        return tagged(b"NMC1LEAF", bytes(body))


@dataclass(frozen=True)
class Extension:
    prefix: tuple[int, ...]
    child: object

    def hash(self) -> bytes:
        return tagged(
            b"NMC1EXTN",
            u16le(len(self.prefix)) + pack_bits(self.prefix) + self.child.hash(),
        )


@dataclass(frozen=True)
class Branch:
    left: object
    right: object

    def hash(self) -> bytes:
        left = self.left.hash()
        right = self.right.hash()
        if left == ZERO32 or right == ZERO32:
            raise ValueError("compressed branches cannot have empty children")
        return tagged(b"NMC1BRCH", left + right)


def key_bits(key: bytes) -> tuple[int, ...]:
    if len(key) != 32:
        raise ValueError("radix keys are 32 bytes")
    return tuple(bits(key))


def build_tree(
    records: Mapping[bytes, Record],
    key_hash: Callable[[bytes], bytes] = sha256d,
):
    buckets = {}
    for name, record in records.items():
        key = key_hash(name)
        buckets.setdefault(key, []).append((name, record.hash()))

    leaves = []
    for key, entries in buckets.items():
        entries.sort(key=lambda item: item[0])
        if len({name for name, _ in entries}) != len(entries):
            raise ValueError("duplicate raw name")
        leaves.append(Leaf(key, tuple(entries)))
    leaves.sort(key=lambda leaf: key_bits(leaf.key))

    def build(items, depth: int):
        if not items:
            return None
        if len(items) == 1:
            return items[0]
        first = key_bits(items[0].key)
        last = key_bits(items[-1].key)
        common = depth
        while common < 256 and first[common] == last[common]:
            common += 1
        if common == 256:
            raise ValueError("distinct leaves cannot have duplicate keys")
        split = first[common]
        assert split != last[common]
        midpoint = next(
            index
            for index, leaf in enumerate(items)
            if key_bits(leaf.key)[common] != split
        )
        branch = Branch(
            build(items[:midpoint], common + 1),
            build(items[midpoint:], common + 1),
        )
        if common > depth:
            return Extension(key_bits(items[0].key)[depth:common], branch)
        return branch

    return build(leaves, 0)


def root(records: Mapping[bytes, Record], key_hash=sha256d) -> bytes:
    tree = build_tree(records, key_hash)
    return ZERO32 if tree is None else tree.hash()


def prove(
    records: Mapping[bytes, Record],
    name: bytes,
    key_hash: Callable[[bytes], bytes] = sha256d,
) -> bytes:
    tree = build_tree(records, key_hash)
    query = key_hash(name)
    query_bits = key_bits(query)
    if tree is None:
        return bytes((1, 0)) + u16le(0)

    frames = []
    node = tree
    depth = 0
    terminal = 1
    while True:
        if isinstance(node, Extension):
            frames.append((depth, node))
            matched = node.prefix == query_bits[depth : depth + len(node.prefix)]
            depth += len(node.prefix)
            if not matched:
                terminal = 1
                break
            node = node.child
            continue
        if isinstance(node, Branch):
            frames.append((depth, node))
            direction = query_bits[depth]
            sibling = node.right if direction == 0 else node.left
            frames[-1] = (depth, (node, sibling))
            node = node.left if direction == 0 else node.right
            depth += 1
            continue
        assert isinstance(node, Leaf)
        terminal = 2
        break

    encoded = bytearray((1, terminal)) + u16le(len(frames))
    for _, frame in frames:
        if isinstance(frame, Extension):
            encoded.append(1)
            encoded += u16le(len(frame.prefix))
            encoded += pack_bits(frame.prefix)
            encoded += frame.child.hash()
        else:
            _, sibling = frame
            encoded.append(0)
            encoded += sibling.hash()

    if terminal == 2:
        encoded += node.key + u32le(len(node.entries))
        selected = None
        for entry_name, record_hash in node.entries:
            encoded += u32le(len(entry_name)) + entry_name + record_hash
            if entry_name == name:
                selected = records[name]
        if selected is not None:
            body = selected.body()
            encoded += u32le(len(body)) + body

    if len(encoded) > MAX_PROOF_BYTES:
        raise ValueError("proof exceeds availability budget")
    return bytes(encoded)


class Reader:
    def __init__(self, data: bytes):
        self.data = data
        self.offset = 0

    def take(self, length: int) -> bytes:
        if length < 0 or length > len(self.data) - self.offset:
            raise ValueError("truncated proof")
        result = self.data[self.offset : self.offset + length]
        self.offset += length
        return result

    def u8(self) -> int:
        return self.take(1)[0]

    def u16(self) -> int:
        return int.from_bytes(self.take(2), "little")

    def u32(self) -> int:
        return int.from_bytes(self.take(4), "little")


def parse_prefix(reader: Reader, bit_length: int) -> tuple[int, ...]:
    if not 0 < bit_length <= 256:
        raise ValueError("invalid extension length")
    packed = reader.take((bit_length + 7) // 8)
    if bit_length % 8 and packed[-1] & ((1 << (8 - bit_length % 8)) - 1):
        raise ValueError("nonzero extension padding")
    return tuple(bits(packed))[:bit_length]


def parse_record_body(body: bytes) -> Record:
    reader = Reader(body)
    height = reader.u32()
    outpoint = reader.take(36)
    value = reader.take(reader.u32())
    script = reader.take(reader.u32())
    if reader.offset != len(body):
        raise ValueError("trailing record bytes")
    return Record(height, outpoint, value, script)


def verify(
    proof: bytes,
    name: bytes,
    expected_root: bytes,
    key_hash: Callable[[bytes], bytes] = sha256d,
) -> Record | None:
    """Verify and return an included record, or None for canonical absence."""
    if len(proof) > MAX_PROOF_BYTES:
        raise ValueError("proof exceeds availability budget")
    if len(expected_root) != 32:
        raise ValueError("root must be 32 bytes")
    reader = Reader(proof)
    if reader.u8() != 1:
        raise ValueError("unsupported proof version")
    terminal = reader.u8()
    if terminal not in (0, 1, 2):
        raise ValueError("unknown terminal")
    frame_count = reader.u16()
    if frame_count > 256:
        raise ValueError("too many internal frames")
    if terminal == 0:
        if frame_count or reader.offset != len(proof) or expected_root != ZERO32:
            raise ValueError("malformed empty-root proof")
        return None

    query = key_hash(name)
    query_bits = key_bits(query)
    depth = 0
    frames = []
    for index in range(frame_count):
        kind = reader.u8()
        if kind == 0:
            if depth >= 256:
                raise ValueError("branch exceeds key depth")
            sibling = reader.take(32)
            if sibling == ZERO32:
                raise ValueError("empty branch child")
            frames.append((depth, kind, query_bits[depth], sibling, None))
            depth += 1
        elif kind == 1:
            prefix_length = reader.u16()
            prefix = parse_prefix(reader, prefix_length)
            child = reader.take(32)
            if child == ZERO32 or depth + prefix_length > 256:
                raise ValueError("invalid extension")
            matched = prefix == query_bits[depth : depth + prefix_length]
            frames.append((depth, kind, prefix, child, matched))
            depth += prefix_length
            if not matched:
                if terminal != 1 or index != frame_count - 1:
                    raise ValueError("extension mismatch must be final")
            elif terminal == 1 and index == frame_count - 1:
                raise ValueError("matching extension is not an absence terminal")
            if matched and index == frame_count - 1 and terminal == 2:
                raise ValueError("extension child cannot be a leaf")
            if index + 1 < frame_count and reader.data[reader.offset] != 0:
                raise ValueError("continuing extension child must be a branch")
        else:
            raise ValueError("unknown internal frame")

    if terminal == 1:
        if not frames or frames[-1][1] != 1 or frames[-1][4] is not False:
            raise ValueError("missing extension-mismatch terminal")
        current = frames[-1][3]
        remaining = frames
    else:
        key = reader.take(32)
        count = reader.u32()
        if count == 0:
            raise ValueError("empty leaves are not canonical")
        if count > (len(reader.data) - reader.offset) // 36:
            raise ValueError("impossible bucket count")
        entries = []
        included_body = None
        previous_name = None
        for _ in range(count):
            entry_name = reader.take(reader.u32())
            record_hash = reader.take(32)
            if previous_name is not None and entry_name <= previous_name:
                raise ValueError("noncanonical collision bucket")
            previous_name = entry_name
            if key_hash(entry_name) != key:
                raise ValueError("bucket entry has wrong key")
            if entry_name == name:
                if included_body is not None:
                    raise ValueError("duplicate requested name")
                included_body = True
            entries.append((entry_name, record_hash))
        if included_body is True:
            included_body = reader.take(reader.u32())
        if reader.offset != len(reader.data):
            raise ValueError("trailing leaf or record data")
        if depth > 256:
            raise ValueError("leaf exceeds key depth")
        other = key_bits(key)
        if other[:depth] != query_bits[:depth]:
            raise ValueError("leaf is not on the requested path")
        if key == query and depth < 256 and other[depth:] != query_bits[depth:]:
            raise ValueError("unreachable exact-key leaf")
        current = Leaf(key, tuple(entries)).hash()
        remaining = frames

    for frame_depth, kind, first, second, matched in reversed(remaining):
        if kind == 0:
            left, right = (current, second) if first == 0 else (second, current)
            current = tagged(b"NMC1BRCH", left + right)
        else:
            is_terminal_mismatch = terminal == 1 and frame_depth == frames[-1][0] and matched is False
            if matched is not True and not is_terminal_mismatch:
                raise ValueError("unhandled earlier extension mismatch")
            if not is_terminal_mismatch and second != current:
                raise ValueError("extension child hash mismatch")
            current = tagged(b"NMC1EXTN", u16le(len(first)) + pack_bits(first) + current)

    if current != expected_root:
        raise ValueError("root mismatch")
    if terminal != 2:
        return None
    if included_body is None:
        return None
    record = parse_record_body(included_body)
    if record.hash() != dict(entries)[name]:
        raise ValueError("record hash mismatch")
    return record
