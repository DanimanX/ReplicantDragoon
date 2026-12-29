# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for the offline BYOD HD texture pack generator (tools/build_texture_pack.py)."""
from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import struct
import tempfile
import time
import unittest

try:
    import numpy as np
    from PIL import Image
    _HAS_IMAGING = True
except ImportError:  # pragma: no cover
    np = None  # type: ignore[assignment]
    Image = None  # type: ignore[assignment]
    _HAS_IMAGING = False

import build_texture_pack as btp


def _expected_mip_chain_bytes(w: int, h: int, mips: int, block_bytes: int | None) -> int:
    total = 0
    cw, ch = w, h
    for _ in range(mips):
        if block_bytes is not None:
            total += ((cw + 3) // 4) * ((ch + 3) // 4) * block_bytes
        else:
            total += cw * ch * 4
        cw = max(1, cw // 2)
        ch = max(1, ch // 2)
    return total


class TestCanonicalHash(unittest.TestCase):
    def test_matches_cpp_dxt1_vector(self):
        # Exact test vector from recomp-runtime/custom_textures_test.cpp
        dxt1_block = bytes([0x00, 0xF8, 0x1F, 0x00, 0xAA, 0x55, 0x00, 0xFF])
        h1 = btp.recomp_custom_texture_hash(
            format_byte=btp.FMT_DXT1,
            width=4,
            height=4,
            linear=False,
            texture_bytes=dxt1_block,
            bits_per_pixel=4,
        )
        self.assertEqual(h1, 0x3DE4E06E3076E510)
        stem = btp.recomp_custom_texture_filename_stem(btp.FMT_DXT1, 4, 4, h1)
        self.assertEqual(stem, "0c_4x4_3de4e06e3076e510")

        # Trailing mip-1 bytes must not alter mip-0 hash
        h2 = btp.recomp_custom_texture_hash(
            format_byte=btp.FMT_DXT1,
            width=4,
            height=4,
            linear=False,
            texture_bytes=dxt1_block + b"\x77" * 8,
            bits_per_pixel=4,
        )
        self.assertEqual(h2, h1)

    def test_linear_pitch_and_p8_palette_hashing(self):
        # Linear 2x2 32-bit rows with 16-byte pitch must hash only row_bytes (8 bytes/row)
        row0 = b"\x01\x02\x03\x04\x05\x06\x07\x08"
        row1 = b"\x11\x12\x13\x14\x15\x16\x17\x18"
        packed = row0 + row1
        pitched = row0 + b"\xaa" * 8 + row1 + b"\xbb" * 8
        h_packed = btp.recomp_custom_texture_hash(0x12, 2, 2, True, packed, bits_per_pixel=32, pitch=8)
        h_pitched = btp.recomp_custom_texture_hash(0x12, 2, 2, True, pitched, bits_per_pixel=32, pitch=16)
        self.assertEqual(h_packed, h_pitched)

        # P8 pads short palette with zeros to 1024 bytes
        indices = bytes(range(16))
        pal_short = b"\x10\x20\x30\xff" * 4
        pal_padded = pal_short + b"\x00" * (1024 - len(pal_short))
        hp1 = btp.recomp_custom_texture_hash(btp.FMT_P8, 4, 4, False, indices, bits_per_pixel=8, palette_bytes=pal_short)
        hp2 = btp.recomp_custom_texture_hash(btp.FMT_P8, 4, 4, False, indices, bits_per_pixel=8, palette_bytes=pal_padded)
        self.assertEqual(hp1, hp2)


class TestImageProcessingAndTiers(unittest.TestCase):
    def test_tier_target_dimensions_and_caps(self):
        self.assertEqual(btp.compute_target_size(256, 256, "1080p"), (512, 512))
        self.assertEqual(btp.compute_target_size(512, 512, "1080p"), (1024, 1024))
        self.assertEqual(btp.compute_target_size(1024, 1024, "1080p"), (1024, 1024))

        self.assertEqual(btp.compute_target_size(256, 256, "2k"), (1024, 1024))
        self.assertEqual(btp.compute_target_size(512, 512, "2k"), (2048, 2048))

        self.assertEqual(btp.compute_target_size(64, 64, "4k"), (512, 512))
        self.assertEqual(btp.compute_target_size(128, 128, "4k"), (1024, 1024))
        self.assertEqual(btp.compute_target_size(256, 256, "4k"), (2048, 2048))
        self.assertEqual(btp.compute_target_size(512, 512, "4k"), (4096, 4096))
        self.assertEqual(btp.compute_target_size(1024, 1024, "4k"), (4096, 4096))

    @unittest.skipUnless(_HAS_IMAGING, "Pillow and numpy required for image processing tests")
    def test_alpha_bleed_eliminates_dark_halo_fringes(self):
        # 32x32 sprite: pure bright red opaque center (alpha=255), pure black transparent outer (alpha=0)
        arr = np.zeros((32, 32, 4), dtype=np.uint8)
        arr[8:24, 8:24] = [255, 40, 20, 255]
        src = Image.fromarray(arr, mode="RGBA")

        upscaled = btp.process_texture_image(src, 128, 128, upscaler="hq", format_byte=btp.FMT_DXT5)
        out = np.asarray(upscaled, dtype=np.uint8)
        self.assertEqual(out.shape, (128, 128, 4))

        # Check semi-transparent boundary pixels (0 < alpha < 255)
        edge_mask = (out[:, :, 3] > 0) & (out[:, :, 3] < 255)
        self.assertTrue(np.any(edge_mask), "Expected anti-aliased edge pixels")
        edge_rgb = out[edge_mask][:, :3]
        # Without alpha-bleed, RGB would bleed toward 0; with alpha-bleed, red stays near 255
        self.assertGreater(float(np.min(edge_rgb[:, 0])), 230.0)
        self.assertLess(float(np.max(edge_rgb[:, 2])), 40.0)

    @unittest.skipUnless(_HAS_IMAGING, "Pillow and numpy required for image processing tests")
    def test_png_pack_all_tiers_and_manifest(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            dump_dir = root / "dump"
            out_dir = root / "custom_textures"
            dump_dir.mkdir(parents=True)

            # Synthetic 32x32 RGBA texture with partial alpha
            arr = np.zeros((32, 32, 4), dtype=np.uint8)
            yy, xx = np.mgrid[0:32, 0:32]
            arr[:, :, 0] = (xx * 8).astype(np.uint8)
            arr[:, :, 1] = (yy * 8).astype(np.uint8)
            arr[:, :, 2] = 180
            arr[:, :, 3] = np.where((xx >= 4) & (xx < 28) & (yy >= 4) & (yy < 28), 220, 0).astype(np.uint8)
            stem = "0f_32x32_a1b2c3d4e5f60718"
            Image.fromarray(arr, mode="RGBA").save(dump_dir / f"{stem}.png")

            summary = btp.build_texture_packs(
                output_dir=out_dir,
                tiers=("1080p", "2k", "4k"),
                out_format="png",
                upscaler="hq",
                input_dir=dump_dir,
                jobs=2,
                skip_existing=True,
            )
            self.assertEqual(summary["source_count"], 1)

            expected_dims = {"1080p": (64, 64), "2k": (128, 128), "4k": (256, 256)}
            for tier, (ew, eh) in expected_dims.items():
                tier_dir = out_dir / tier
                tex_file = tier_dir / f"{stem}.png"
                manifest_file = tier_dir / "pack.json"
                self.assertTrue(tex_file.is_file(), f"Missing {tex_file}")
                self.assertTrue(manifest_file.is_file(), f"Missing {manifest_file}")

                with Image.open(tex_file) as im:
                    self.assertEqual(im.mode, "RGBA")
                    self.assertEqual(im.size, (ew, eh))
                    out_arr = np.asarray(im)
                    self.assertGreater(int(out_arr[:, :, 3].max()), 200)
                    self.assertEqual(int(out_arr[0, 0, 3]), 0)

                manifest = json.loads(manifest_file.read_text(encoding="utf-8"))
                self.assertEqual(manifest["tier"], tier)
                self.assertEqual(manifest["texture_count"], 1)
                self.assertEqual(manifest["format"], "png")
                self.assertEqual(manifest["upscaler"], "hq")
                self.assertEqual(manifest["textures"][0]["stem"], stem)
                self.assertEqual(manifest["textures"][0]["width"], ew)
                self.assertEqual(manifest["textures"][0]["height"], eh)
                self.assertEqual(manifest["textures"][0]["file"], f"{stem}.png")


@unittest.skipUnless(_HAS_IMAGING, "Pillow and numpy required for binary format pack tests")
class TestBinaryFormatsAndIncremental(unittest.TestCase):
    def test_ptex_header_and_mip_chain_match_cpp(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            dump_dir = root / "dump"
            out_dir = root / "pack"
            dump_dir.mkdir()

            stem = "0c_16x16_1234567890abcdef"
            Image.new("RGBA", (16, 16), (0xFE, 0x20, 0x10, 0xFF)).save(dump_dir / f"{stem}.png")

            btp.build_texture_packs(
                output_dir=out_dir,
                tiers=("1080p",),
                out_format="ptex",
                upscaler="lanczos",
                input_dir=dump_dir,
                jobs=1,
            )
            ptex_path = out_dir / "1080p" / f"{stem}.ptex"
            raw = ptex_path.read_bytes()
            self.assertGreaterEqual(len(raw), 24)
            magic, ver, fmt, w, h, mips = struct.unpack_from("<4s5I", raw, 0)
            self.assertEqual(magic, b"PTEX")
            self.assertEqual(ver, 1)
            self.assertEqual(fmt, 0)  # BGRA8
            self.assertEqual((w, h), (32, 32))
            self.assertEqual(mips, 6)  # 32, 16, 8, 4, 2, 1
            expected_payload = _expected_mip_chain_bytes(w, h, mips, block_bytes=None)
            self.assertEqual(len(raw) - 24, expected_payload)
            # BGRA8 byte order check (R=0xFE, G=0x20, B=0x10, A=0xFF -> B,G,R,A)
            self.assertEqual(raw[24:28], bytes([0x10, 0x20, 0xFE, 0xFF]))

    def test_dds_bgra8_fallback_and_magick_bc3(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            dump_dir = root / "dump"
            dump_dir.mkdir()
            stem = "0e_16x16_abcdef0123456789"
            Image.new("RGBA", (16, 16), (40, 80, 120, 200)).save(dump_dir / f"{stem}.png")

            # 1. BGRA8 uncompressed DDS fallback
            out_bgra = root / "pack_bgra"
            btp.build_texture_packs(
                output_dir=out_bgra,
                tiers=("1080p",),
                out_format="dds",
                upscaler="lanczos",
                input_dir=dump_dir,
                jobs=1,
                use_magick=False,
            )
            raw = (out_bgra / "1080p" / f"{stem}.dds").read_bytes()
            self.assertEqual(raw[:4], b"DDS ")
            hdr_size, _flags, h, w, _pitch, _depth, mips = struct.unpack_from("<7I", raw, 4)
            self.assertEqual(hdr_size, 124)
            self.assertEqual((w, h, mips), (32, 32, 6))
            pf_size, pf_flags, fourcc, rgb_bits, r_m, g_m, b_m, a_m = struct.unpack_from("<8I", raw, 76)
            self.assertEqual(pf_size, 32)
            self.assertEqual(pf_flags & 0x40, 0x40)
            self.assertEqual(fourcc, 0)
            self.assertEqual(rgb_bits, 32)
            self.assertEqual((r_m, g_m, b_m, a_m), (0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000))
            self.assertEqual(len(raw) - 128, _expected_mip_chain_bytes(32, 32, 6, block_bytes=None))

            # 2. If ImageMagick magick is installed, also verify BC3/DXT5 DDS output
            if shutil.which("magick"):
                out_bc3 = root / "pack_bc3"
                btp.build_texture_packs(
                    output_dir=out_bc3,
                    tiers=("1080p",),
                    out_format="dds",
                    upscaler="lanczos",
                    input_dir=dump_dir,
                    jobs=1,
                    use_magick=True,
                )
                raw_bc3 = (out_bc3 / "1080p" / f"{stem}.dds").read_bytes()
                self.assertEqual(raw_bc3[:4], b"DDS ")
                hdr_size, _flags, h2, w2, _pitch2, _depth2, mips2 = struct.unpack_from("<7I", raw_bc3, 4)
                self.assertEqual(hdr_size, 124)
                self.assertEqual((w2, h2, mips2), (32, 32, 6))
                pf_flags2 = struct.unpack_from("<I", raw_bc3, 80)[0]
                self.assertEqual(pf_flags2 & 0x04, 0x04)
                self.assertEqual(raw_bc3[84:88], b"DXT5")
                self.assertEqual(len(raw_bc3) - 128, _expected_mip_chain_bytes(32, 32, 6, block_bytes=16))

    def test_skip_existing_and_overwrite(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            dump_dir = root / "dump"
            out_dir = root / "pack"
            dump_dir.mkdir()
            stem = "0c_16x16_fedcba9876543210"
            Image.new("RGBA", (16, 16), (10, 200, 30, 255)).save(dump_dir / f"{stem}.png")

            s1 = btp.build_texture_packs(
                output_dir=out_dir,
                tiers=("1080p",),
                out_format="png",
                upscaler="hq",
                input_dir=dump_dir,
                jobs=1,
                skip_existing=True,
            )
            self.assertEqual(s1["counts"]["1080p"], {"generated": 1, "skipped": 0})
            out_file = out_dir / "1080p" / f"{stem}.png"
            mtime_first = out_file.stat().st_mtime_ns

            time.sleep(0.02)
            s2 = btp.build_texture_packs(
                output_dir=out_dir,
                tiers=("1080p",),
                out_format="png",
                upscaler="hq",
                input_dir=dump_dir,
                jobs=1,
                skip_existing=True,
            )
            self.assertEqual(s2["counts"]["1080p"], {"generated": 0, "skipped": 1})
            self.assertEqual(out_file.stat().st_mtime_ns, mtime_first)
            self.assertEqual(s2["manifests"]["1080p"]["texture_count"], 1)

            # Force overwrite regenerates file
            s3 = btp.build_texture_packs(
                output_dir=out_dir,
                tiers=("1080p",),
                out_format="png",
                upscaler="hq",
                input_dir=dump_dir,
                jobs=1,
                skip_existing=False,
            )
            self.assertEqual(s3["counts"]["1080p"], {"generated": 1, "skipped": 0})
            self.assertGreater(out_file.stat().st_mtime_ns, mtime_first)

    def test_synthetic_txrb_disc_extraction(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            disc_dir = root / "disc"
            out_dir = root / "custom_textures"
            disc_dir.mkdir()

            # Build a synthetic TXRB archive with one 4x4 DXT1 texture matching the C++ test vector
            dxt1_block = bytes([0x00, 0xF8, 0x1F, 0x00, 0xAA, 0x55, 0x00, 0xFF])
            txb_bytes = (
                struct.pack("<4s3I", b"TXRB", 1, 0, 0)
                + struct.pack("<4I", 0, 4, 0x000105, 0)
                + dxt1_block
            )
            (disc_dir / "unit_test.txb").write_bytes(txb_bytes)

            summary = btp.build_texture_packs(
                output_dir=out_dir,
                tiers=("1080p",),
                out_format="png",
                upscaler="hq",
                disc_dir=disc_dir,
                jobs=1,
            )
            self.assertEqual(summary["source_count"], 1)
            expected_file = out_dir / "1080p" / "0c_4x4_3de4e06e3076e510.png"
            self.assertTrue(expected_file.is_file())
            with Image.open(expected_file) as im:
                self.assertEqual(im.size, (8, 8))


if __name__ == "__main__":
    unittest.main()
