#!/usr/bin/env python3
# Copyright (c) 2026 The Namecoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
import json
from pathlib import Path
import random
import unittest

from radix_reference import Record, prove, root, sha256d, verify


def record(seed: int) -> Record:
    return Record(
        update_height=100 + seed,
        outpoint=sha256d(b"txid" + bytes((seed,))) + seed.to_bytes(4, "little"),
        value=bytes((seed,)) * (seed + 1),
        owner_script=bytes((0x51, 0x51 + seed)),
    )


class RadixReferenceTest(unittest.TestCase):
    def test_empty(self):
        self.assertEqual(root({}), bytes(32))
        self.assertEqual(prove({}, b"d/absent").hex(), "01000000")
        self.assertIsNone(verify(prove({}, b"d/absent"), b"d/absent", root({})))

    def test_fixed_vectors(self):
        records = {b"d/alice": record(1), b"d/bob": record(2), b"dm/charlie": record(3)}
        expected = {
            "empty_root": bytes(32).hex(),
            "single_root": root({b"d/alice": records[b"d/alice"]}).hex(),
            "three_root": root(records).hex(),
            "alice_proof": prove(records, b"d/alice").hex(),
            "absent_proof": prove(records, b"d/nobody").hex(),
        }
        vector_path = Path(__file__).with_name("reference_vectors.json")
        if vector_path.exists():
            self.assertEqual(json.loads(vector_path.read_text()), expected)
        else:
            vector_path.write_text(json.dumps(expected, indent=2) + "\n")
        self.assertEqual(verify(prove(records, b"d/alice"), b"d/alice", root(records)), records[b"d/alice"])
        self.assertIsNone(verify(prove(records, b"d/nobody"), b"d/nobody", root(records)))

    def test_core_cpp_vectors(self):
        vector_path = (
            Path(__file__).resolve().parents[2]
            / "src/test/data/name_state_radix_vectors.json"
        )
        vectors = json.loads(vector_path.read_text())
        for vector in vectors:
            with self.subTest(vector=vector["label"]):
                records = {}
                for entry in vector["entries"]:
                    data = entry["record"]
                    outpoint = (
                        bytes.fromhex(data["txid_raw"])
                        + data["vout"].to_bytes(4, "little")
                    )
                    records[bytes.fromhex(entry["name"])] = Record(
                        data["update_height"],
                        outpoint,
                        bytes.fromhex(data["value"]),
                        bytes.fromhex(data["owner_script"]),
                    )
                key_hash = (lambda _: bytes(32)) if vector["key_mode"] == "zero" else sha256d
                expected_root = root(records, key_hash)
                self.assertEqual(expected_root.hex(), vector["root"])
                query = bytes.fromhex(vector["query"])
                expected_proof = prove(records, query, key_hash)
                self.assertEqual(expected_proof.hex(), vector["proof"])
                result = verify(bytes.fromhex(vector["proof"]), query, expected_root, key_hash)
                self.assertEqual(result is not None, vector["included"])

    def test_permutation_and_differential_proofs(self):
        rng = random.Random(0x4E4D4331)
        records = {f"d/name-{index}".encode(): record(index % 10) for index in range(80)}
        expected = root(records)
        items = list(records.items())
        for _ in range(20):
            rng.shuffle(items)
            self.assertEqual(root(dict(items)), expected)
        for index in range(100):
            name = f"d/name-{rng.randrange(100)}".encode()
            proof = prove(records, name)
            self.assertEqual(verify(proof, name, expected), records.get(name))

    def test_collision_bucket(self):
        records = {b"d/z": record(1), b"d/a": record(2), b"d/m": record(3)}
        def collision_hash(_):
            return bytes(32)

        expected = root(records, collision_hash)
        for name, value in records.items():
            self.assertEqual(verify(prove(records, name, collision_hash), name, expected, collision_hash), value)
        self.assertIsNone(verify(prove(records, b"d/b", collision_hash), b"d/b", expected, collision_hash))

    def test_extension_mismatch(self):
        keys = {
            b"zero": bytes(32),
            b"one": bytes((1,)) + bytes(31),
        }
        query = b"query"
        def key_hash(name):
            return keys.get(name, bytes((2,)) + bytes(31))

        records = {name: record(index) for index, name in enumerate(keys)}
        expected = root(records, key_hash)
        proof = prove(records, query, key_hash)
        self.assertEqual(proof[1], 1)
        self.assertIsNone(verify(proof, query, expected, key_hash))

    def test_malformed_twins(self):
        records = {f"d/{index}".encode(): record(index % 10) for index in range(20)}
        name = b"d/3"
        expected = root(records)
        proof = prove(records, name)
        for malformed in (
            proof + b"\x00",
            bytes((2,)) + proof[1:],
            bytes((1, 3)) + proof[2:],
            proof[:-1],
        ):
            with self.assertRaises(ValueError):
                verify(malformed, name, expected)
        with self.assertRaises(ValueError):
            verify(proof, name, bytes(32))
        changed = bytearray(proof)
        changed[-1] ^= 1
        with self.assertRaises(ValueError):
            verify(bytes(changed), name, expected)


if __name__ == "__main__":
    unittest.main()
