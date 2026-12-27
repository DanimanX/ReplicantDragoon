# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for ReplicantDragoon Python tooling and Panzer Dragoon Orta recipe."""
import gzip
import json
from pathlib import Path
import struct
import tempfile
import unittest

import build_game
import extract_iso

ROOT = Path(__file__).resolve().parents[1]


class TestExtractIso(unittest.TestCase):
    def test_validate_relpath_accepts_normal_paths(self):
        extract_iso.validate_relpath("default.xbe")
        extract_iso.validate_relpath("st01/stage01.mdb")

    def test_validate_relpath_rejects_traversal_and_reserved(self):
        for bad in ("../evil", "a/../b", "CON.txt", "st01/nul", "bad:name"):
            with self.assertRaises(ValueError):
                extract_iso.validate_relpath(bad)

    def test_synthetic_xdvdfs_extract(self):
        # Build a minimal valid XISO image containing one file ("hello.txt")
        with tempfile.TemporaryDirectory() as tmp:
            iso = Path(tmp) / "test.xiso.iso"
            payload = b"Panzer Dragoon Orta XDVDFS Test"
            # Sector 32 = header, Sector 33 = root dir, Sector 34 = file data
            buf = bytearray(35 * 2048)
            hdr_off = 32 * 2048
            buf[hdr_off:hdr_off + 20] = extract_iso.XDVDFS_MAGIC
            struct.pack_into("<II", buf, hdr_off + 20, 33, 32)
            buf[hdr_off + 2028:hdr_off + 2048] = extract_iso.XDVDFS_MAGIC
            dir_off = 33 * 2048
            name = b"hello.txt"
            struct.pack_into("<HHIIBB", buf, dir_off, 0, 0, 34, len(payload), 0x20, len(name))
            buf[dir_off + 14:dir_off + 14 + len(name)] = name
            buf[34 * 2048:34 * 2048 + len(payload)] = payload
            iso.write_bytes(buf)

            out_dir = Path(tmp) / "disc"
            log_file = Path(tmp) / "extract.log"
            files = extract_iso.extract_xdvdfs_python(iso, out_dir, log_file)
            self.assertEqual(files, {"hello.txt": len(payload)})
            self.assertEqual((out_dir / "hello.txt").read_bytes(), payload)


class TestPdoRecipe(unittest.TestCase):
    def test_pdo_usa_recipe_present_and_valid(self):
        recipe_dir = ROOT / "tools" / "pdo-usa"
        funcs_gz = recipe_dir / "functions.json.gz"
        self.assertTrue(funcs_gz.is_file(), "tools/pdo-usa/functions.json.gz missing")
        funcs = json.loads(gzip.decompress(funcs_gz.read_bytes()).decode("utf-8"))
        self.assertGreater(len(funcs), 15000)

        manual = json.loads((recipe_dir / "manual_functions.json").read_text(encoding="utf-8"))
        self.assertIsInstance(manual, list)
        seeds = json.loads((recipe_dir / "seed_functions.json").read_text(encoding="utf-8"))
        self.assertIsInstance(seeds, list)

    def test_versions_table_matches_usa_xbe(self):
        xbe_hash = "c1af4eafccc02e11105d606b177263216cb7aa71bf1fbe8486ddfc3b1b848d2c"
        self.assertIn(xbe_hash, build_game.VERSIONS)
        entry = build_game.VERSIONS[xbe_hash]
        self.assertEqual(entry["recipe"], "pdo-usa")
        self.assertEqual(entry["forwards"], "program_forwards_pdo.c")
        self.assertEqual(entry["ebp"], 0)


if __name__ == "__main__":
    unittest.main()
