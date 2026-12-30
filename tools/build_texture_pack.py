#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline/local BYOD 1080p / 2K / 4K HD Texture Pack Generator for ReplicantDragoon.

Generates custom replacement texture packs compatible with
``recomp-runtime/custom_textures.cpp`` from:
  1. Dumped guest textures (``--input <dump_dir>`` produced with
     ``RECOMP_DUMP_TEXTURES=1``), and/or
  2. Legal user-extracted disc TXRB archives (``--disc <disc_dir>``).

This tool contains zero copyrighted game assets. Output packs belong under
``private/`` or the user's ``RECOMP_CUSTOM_TEXTURES`` directory.
"""
from __future__ import annotations

import argparse
from concurrent.futures import ProcessPoolExecutor, as_completed
from dataclasses import dataclass
import json
import math
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from typing import Any, Dict, Iterable, List, Optional, Sequence, Tuple

try:
    import numpy as np  # type: ignore[import-not-found]
except ImportError:  # pragma: no cover
    np = None  # type: ignore[assignment]

try:
    from PIL import Image  # type: ignore[import-not-found]
except ImportError:  # pragma: no cover
    Image = None  # type: ignore[assignment]

try:
    from scipy import ndimage  # type: ignore[import-not-found]
except ImportError:  # pragma: no cover
    ndimage = None  # type: ignore[assignment]

HAS_IMAGING_DEPS: bool = (np is not None) and (Image is not None)

# Xbox NV2A / D3D8 format bytes matching recomp-runtime/d3d_texture_model.h
FMT_A8R8G8B8 = 0x06
FMT_P8 = 0x0B
FMT_DXT1 = 0x0C
FMT_DXT3 = 0x0E
FMT_DXT5 = 0x0F

COMPRESSED_FORMATS = frozenset({FMT_DXT1, FMT_DXT3, FMT_DXT5})

# Tier definitions: (scale_factor, max_dimension_px)
TIERS: Dict[str, Tuple[int, int]] = {
    "1080p": (2, 1024),
    "2k": (4, 2048),
    "4k": (8, 4096),
}
TIER_ORDER: Tuple[str, ...] = ("1080p", "2k", "4k")

VALID_FORMATS: Tuple[str, ...] = ("png", "dds", "ptex")
VALID_UPSCALERS: Tuple[str, ...] = ("auto", "hq", "realesrgan", "lanczos")

STEM_FULL_RE = re.compile(r"^([0-9a-fA-F]{2})_(\d+)x(\d+)_([0-9a-fA-F]{16})$")
STEM_HASH_RE = re.compile(r"^([0-9a-fA-F]{16})$")

MAX_CUSTOM_DIM = 4096
MAX_MIP_LEVELS = 14


# ---------------------------------------------------------------------------
# Canonical FNV-1a 64-bit Texture Hash & Filename Stem (matches custom_textures.cpp)
# ---------------------------------------------------------------------------

def _fnv1a_mix_bytes(h: int, data: bytes | bytearray | memoryview) -> int:
    prime = 0x100000001B3
    mask = 0xFFFFFFFFFFFFFFFF
    for b in data:
        h = ((h ^ b) * prime) & mask
    return h


def _fnv1a_mix_u32(h: int, val: int) -> int:
    return _fnv1a_mix_bytes(h, struct.pack("<I", val & 0xFFFFFFFF))


def recomp_custom_texture_hash(
    format_byte: int,
    width: int,
    height: int,
    linear: bool,
    texture_bytes: bytes | bytearray | memoryview,
    bits_per_pixel: int = 32,
    pitch: int = 0,
    palette_bytes: Optional[bytes] = None,
) -> int:
    """Compute canonical 64-bit FNV-1a content hash matching C++ ``recomp_custom_texture_hash``."""
    if not texture_bytes or width <= 0 or height <= 0:
        return 0

    h = 0xCBF29CE484222325
    h = _fnv1a_mix_u32(h, 0x52445458)  # "RDTX"
    h = _fnv1a_mix_u32(h, format_byte & 0xFF)
    h = _fnv1a_mix_u32(h, width)
    h = _fnv1a_mix_u32(h, height)
    h = _fnv1a_mix_u32(h, 1 if linear else 0)

    view = memoryview(texture_bytes)
    nbytes = len(view)

    if format_byte in COMPRESSED_FORMATS:
        block_bytes = 8 if format_byte == FMT_DXT1 else 16
        mip0 = ((width + 3) // 4) * ((height + 3) // 4) * block_bytes
        h = _fnv1a_mix_bytes(h, view[: min(mip0, nbytes)])
    elif linear:
        bpp = bits_per_pixel // 8
        row_bytes = width * (bpp if bpp else 4)
        eff_pitch = pitch if pitch >= row_bytes else row_bytes
        for y in range(height):
            off = y * eff_pitch
            if off + row_bytes > nbytes:
                break
            h = _fnv1a_mix_bytes(h, view[off : off + row_bytes])
    else:
        bpp = 1 if format_byte == FMT_P8 else (bits_per_pixel // 8)
        mip0 = width * height * (bpp if bpp else 4)
        h = _fnv1a_mix_bytes(h, view[: min(mip0, nbytes)])
        if format_byte == FMT_P8 and palette_bytes:
            pal = (bytes(palette_bytes) + b"\x00" * 1024)[:1024]
            h = _fnv1a_mix_bytes(h, pal)

    return h if h != 0 else 1


def recomp_custom_texture_filename_stem(
    format_byte: int, width: int, height: int, content_hash: int
) -> str:
    """Format canonical filename stem ``<fmt2>_<w>x<h>_<16hex>``."""
    return f"{format_byte & 0xFF:02x}_{width}x{height}_{content_hash & 0xFFFFFFFFFFFFFFFF:016x}"


def parse_stem_metadata(stem: str) -> Optional[Tuple[Optional[int], Optional[int], Optional[int], str]]:
    """Parse ``(format_byte, width, height, hash_hex)`` from a stem, or None if invalid."""
    m = STEM_FULL_RE.match(stem)
    if m:
        return int(m.group(1), 16), int(m.group(2)), int(m.group(3)), m.group(4).lower()
    m2 = STEM_HASH_RE.match(stem)
    if m2:
        return None, None, None, m2.group(1).lower()
    return None


# ---------------------------------------------------------------------------
# DXT1 / DXT3 / DXT5 & NV2A Swizzle Decoders (for optional --disc TXRB support)
# ---------------------------------------------------------------------------

def _unpack_rgb565(c: np.ndarray) -> np.ndarray:
    r5 = (c >> 11) & 0x1F
    g6 = (c >> 5) & 0x3F
    b5 = c & 0x1F
    r = (r5 << 3) | (r5 >> 2)
    g = (g6 << 2) | (g6 >> 4)
    b = (b5 << 3) | (b5 >> 2)
    return np.stack([r, g, b], axis=-1).astype(np.uint16)


def decode_dxt_mip_to_rgba8(
    format_byte: int, data: bytes | bytearray | memoryview, width: int, height: int
) -> np.ndarray:
    """Decode DXT1 (0x0c), DXT3 (0x0e), or DXT5 (0x0f) bytes to (H, W, 4) uint8 RGBA."""
    bx = (width + 3) // 4
    by = (height + 3) // 4
    block_bytes = 8 if format_byte == FMT_DXT1 else 16
    need = bx * by * block_bytes
    buf = np.frombuffer(data, dtype=np.uint8, count=min(len(data), need))
    if buf.size < need:
        padded = np.zeros(need, dtype=np.uint8)
        padded[: buf.size] = buf
        buf = padded
    blocks = buf.reshape(by, bx, block_bytes)

    cblk = blocks if format_byte == FMT_DXT1 else blocks[:, :, 8:16]
    c0 = cblk[:, :, 0].astype(np.uint16) | (cblk[:, :, 1].astype(np.uint16) << 8)
    c1 = cblk[:, :, 2].astype(np.uint16) | (cblk[:, :, 3].astype(np.uint16) << 8)

    p0 = _unpack_rgb565(c0)  # (by, bx, 3)
    p1 = _unpack_rgb565(c1)

    pal = np.zeros((by, bx, 4, 4), dtype=np.uint8)
    pal[:, :, 0, :3] = p0
    pal[:, :, 0, 3] = 255
    pal[:, :, 1, :3] = p1
    pal[:, :, 1, 3] = 255

    if format_byte == FMT_DXT1:
        four_color = c0 > c1
        pal_3c = np.zeros_like(pal)
        # 4-color mode
        pal[:, :, 2, :3] = (2 * p0 + p1 + 1) // 3
        pal[:, :, 2, 3] = 255
        pal[:, :, 3, :3] = (p0 + 2 * p1 + 1) // 3
        pal[:, :, 3, 3] = 255
        # 3-color + transparent mode
        pal_3c[:, :, 0] = pal[:, :, 0]
        pal_3c[:, :, 1] = pal[:, :, 1]
        pal_3c[:, :, 2, :3] = (p0 + p1) >> 1
        pal_3c[:, :, 2, 3] = 255
        pal_3c[:, :, 3, :] = 0
        pal = np.where(four_color[:, :, None, None], pal, pal_3c)
    else:
        pal[:, :, 2, :3] = (2 * p0 + p1 + 1) // 3
        pal[:, :, 2, 3] = 255
        pal[:, :, 3, :3] = (p0 + 2 * p1 + 1) // 3
        pal[:, :, 3, 3] = 255

    cidx = (
        cblk[:, :, 4].astype(np.uint32)
        | (cblk[:, :, 5].astype(np.uint32) << 8)
        | (cblk[:, :, 6].astype(np.uint32) << 16)
        | (cblk[:, :, 7].astype(np.uint32) << 24)
    )
    shifts = (np.arange(16, dtype=np.uint32) * 2).reshape(1, 1, 16)
    indices = (cidx[:, :, None] >> shifts) & 3  # (by, bx, 16)

    # Gather RGBA from palette
    row_idx = np.arange(by)[:, None, None]
    col_idx = np.arange(bx)[None, :, None]
    texels = pal[row_idx, col_idx, indices]  # (by, bx, 16, 4)

    if format_byte == FMT_DXT3:
        ab = blocks[:, :, :8]  # (by, bx, 8)
        p_idx = np.arange(16)
        nib = (ab[:, :, p_idx >> 1] >> ((p_idx & 1) * 4)) & 0x0F
        texels[:, :, :, 3] = (nib | (nib << 4)).astype(np.uint8)
    elif format_byte == FMT_DXT5:
        a0 = blocks[:, :, 0].astype(np.uint16)
        a1 = blocks[:, :, 1].astype(np.uint16)
        alut = np.zeros((by, bx, 8), dtype=np.uint8)
        alut[:, :, 0] = a0
        alut[:, :, 1] = a1
        gt = a0 > a1
        for k in range(1, 7):
            v_gt = ((7 - k) * a0 + k * a1 + 3) // 7
            if k <= 4:
                v_le = ((5 - k) * a0 + k * a1 + 2) // 5
            elif k == 5:
                v_le = np.zeros_like(a0)
            else:
                v_le = np.full_like(a0, 255)
            alut[:, :, k + 1] = np.where(gt, v_gt, v_le).astype(np.uint8)

        abits = np.zeros((by, bx), dtype=np.uint64)
        for b_i in range(6):
            abits |= blocks[:, :, 2 + b_i].astype(np.uint64) << np.uint64(8 * b_i)
        ashifts = (np.arange(16, dtype=np.uint64) * np.uint64(3)).reshape(1, 1, 16)
        a_sel = ((abits[:, :, None] >> ashifts) & np.uint64(7)).astype(np.intp)
        texels[:, :, :, 3] = alut[row_idx, col_idx, a_sel]

    # Reshape (by, bx, 4, 4, 4) -> (by*4, bx*4, 4) and crop to (height, width)
    img = texels.reshape(by, bx, 4, 4, 4).transpose(0, 2, 1, 3, 4).reshape(by * 4, bx * 4, 4)
    return img[:height, :width, :]


def _spread_bits_vec(coords: np.ndarray, mask: int) -> np.ndarray:
    res = np.zeros_like(coords, dtype=np.uint32)
    bit = 1
    m = mask
    while m:
        low = m & -m
        res = np.where((coords & bit) != 0, res | low, res)
        m &= ~low
        bit <<= 1
    return res


def unswizzle_bgra8_to_rgba8(data: bytes | bytearray | memoryview, width: int, height: int) -> np.ndarray:
    """Unswizzle NV2A Morton-ordered BGRA8 bytes into (H, W, 4) uint8 RGBA."""
    mask_x = 0
    mask_y = 0
    bit = 1
    slot = 1
    while bit < width or bit < height:
        if bit < width:
            mask_x |= slot
            slot <<= 1
        if bit < height:
            mask_y |= slot
            slot <<= 1
        bit <<= 1

    sx = _spread_bits_vec(np.arange(width, dtype=np.uint32), mask_x)
    sy = _spread_bits_vec(np.arange(height, dtype=np.uint32), mask_y)
    offsets = sy[:, None] | sx[None, :]

    arr = np.frombuffer(data, dtype=np.uint8, count=width * height * 4).reshape(width * height, 4)
    bgra = arr[offsets]
    rgba = bgra[:, :, [2, 1, 0, 3]].copy()
    return rgba


@dataclass(frozen=True)
class DiscTextureEntry:
    source_path: Path
    entry_index: int
    format_byte: int
    width: int
    height: int
    mip0_bytes: bytes
    content_hash: int
    stem: str

    def decode_rgba(self) -> Image.Image:
        if self.format_byte in COMPRESSED_FORMATS:
            arr = decode_dxt_mip_to_rgba8(self.format_byte, self.mip0_bytes, self.width, self.height)
        elif self.format_byte == FMT_A8R8G8B8:
            arr = unswizzle_bgra8_to_rgba8(self.mip0_bytes, self.width, self.height)
        else:
            raise ValueError(f"Unsupported format byte {self.format_byte:#x}")
        return Image.fromarray(arr)


def parse_txrb_file(path: Path) -> List[DiscTextureEntry]:
    """Parse a Panzer Dragoon Orta ``TXRB`` texture archive safely."""
    data = path.read_bytes()
    if len(data) < 16 or data[:4] != b"TXRB":
        return []

    count = struct.unpack_from("<I", data, 4)[0]
    if count == 0 or count > 1024:
        return []

    entries: List[DiscTextureEntry] = []
    pos = 16
    nbytes = len(data)

    for idx in range(count):
        if pos + 16 > nbytes:
            break
        _v0, dim_raw, fmt_raw, mips_raw = struct.unpack_from("<4I", data, pos)
        pos += 16

        w = dim_raw & 0xFFFF
        h = ((dim_raw >> 16) & 0xFFFF) or w
        if w == 0 or h == 0 or w > MAX_CUSTOM_DIM or h > MAX_CUSTOM_DIM:
            break

        b1 = (fmt_raw >> 8) & 0xFF
        b2 = (fmt_raw >> 16) & 0xFF
        if b2 == 0 and (b1 & 3) == 1:
            fmt_byte = FMT_DXT1
        elif b2 == 0 and (b1 & 3) == 2:
            fmt_byte = FMT_DXT3
        elif b2 == 4:
            fmt_byte = FMT_DXT5
        elif b2 == 1:
            fmt_byte = FMT_A8R8G8B8
        else:
            break

        levels = max(1, mips_raw)
        if levels > MAX_MIP_LEVELS:
            break

        total_bytes = 0
        mip0_size = 0
        for lvl in range(levels):
            cw = max(1, w >> lvl)
            ch = max(1, h >> lvl)
            if fmt_byte == FMT_DXT1:
                sz = ((cw + 3) // 4) * ((ch + 3) // 4) * 8
            elif fmt_byte in (FMT_DXT3, FMT_DXT5):
                sz = ((cw + 3) // 4) * ((ch + 3) // 4) * 16
            else:
                sz = cw * ch * 4
            if lvl == 0:
                mip0_size = sz
            total_bytes += sz

        if total_bytes <= 0 or pos + total_bytes > nbytes:
            break

        mip0_bytes = data[pos : pos + mip0_size]
        pos += total_bytes

        content_hash = recomp_custom_texture_hash(
            format_byte=fmt_byte,
            width=w,
            height=h,
            linear=False,
            texture_bytes=mip0_bytes,
            bits_per_pixel=32,
        )
        stem = recomp_custom_texture_filename_stem(fmt_byte, w, h, content_hash)
        entries.append(
            DiscTextureEntry(
                source_path=path,
                entry_index=idx,
                format_byte=fmt_byte,
                width=w,
                height=h,
                mip0_bytes=mip0_bytes,
                content_hash=content_hash,
                stem=stem,
            )
        )

    return entries


# ---------------------------------------------------------------------------
# High-Quality Image Processing Pipeline
# ---------------------------------------------------------------------------

def _nearest_opaque_indices_numpy(transparent: np.ndarray) -> Tuple[np.ndarray, np.ndarray]:
    """Pure-NumPy Jump Flooding Algorithm (JFA+1) fallback for EDT nearest indices."""
    h, w = transparent.shape
    ys, xs = np.indices((h, w), dtype=np.int32)
    best_y = np.where(transparent, -1, ys)
    best_x = np.where(transparent, -1, xs)
    best_d2 = np.where(transparent, np.int64(1 << 60), np.int64(0))

    max_dim = max(h, w)
    step = 1
    while step < max_dim:
        step <<= 1
    steps: List[int] = []
    s = step >> 1
    while s >= 1:
        steps.append(s)
        s >>= 1
    steps.append(1)

    offsets = (
        (-1, -1), (-1, 0), (-1, 1),
        (0, -1),           (0, 1),
        (1, -1),  (1, 0),  (1, 1),
    )
    for k in steps:
        for dy, dx in offsets:
            oy = dy * k
            ox = dx * k
            dst_y0 = max(0, -oy)
            dst_y1 = min(h, h - oy)
            dst_x0 = max(0, -ox)
            dst_x1 = min(w, w - ox)
            if dst_y0 >= dst_y1 or dst_x0 >= dst_x1:
                continue
            src_y0 = dst_y0 + oy
            src_y1 = dst_y1 + oy
            src_x0 = dst_x0 + ox
            src_x1 = dst_x1 + ox

            cand_y = best_y[src_y0:src_y1, src_x0:src_x1]
            valid = cand_y >= 0
            if not np.any(valid):
                continue
            cand_x = best_x[src_y0:src_y1, src_x0:src_x1]
            dy_arr = (cand_y - ys[dst_y0:dst_y1, dst_x0:dst_x1]).astype(np.int64)
            dx_arr = (cand_x - xs[dst_y0:dst_y1, dst_x0:dst_x1]).astype(np.int64)
            cand_d2 = dy_arr * dy_arr + dx_arr * dx_arr

            cur_d2 = best_d2[dst_y0:dst_y1, dst_x0:dst_x1]
            better = valid & (cand_d2 < cur_d2)
            if np.any(better):
                cur_d2[better] = cand_d2[better]
                best_y[dst_y0:dst_y1, dst_x0:dst_x1][better] = cand_y[better]
                best_x[dst_y0:dst_y1, dst_x0:dst_x1][better] = cand_x[better]

    return best_y, best_x


def alpha_bleed_inpaint(rgba: np.ndarray) -> np.ndarray:
    """Inpaint RGB channels where alpha == 0 from nearest visible pixel via EDT.

    Eliminates dark/white halo fringes along transparent sprite, foliage, and
    HUD edges during resampling and mipmap generation.
    """
    if rgba.ndim != 3 or rgba.shape[2] != 4:
        raise ValueError("Expected (H, W, 4) RGBA array")

    alpha = rgba[:, :, 3]
    transparent = alpha == 0
    if not np.any(transparent) or np.all(transparent):
        return rgba

    if ndimage is not None:
        indices = ndimage.distance_transform_edt(
            transparent, return_distances=False, return_indices=True
        )
        src_y, src_x = indices[0], indices[1]
    else:
        src_y, src_x = _nearest_opaque_indices_numpy(transparent)

    out = rgba.copy()
    out[transparent, 0] = rgba[src_y[transparent], src_x[transparent], 0]
    out[transparent, 1] = rgba[src_y[transparent], src_x[transparent], 1]
    out[transparent, 2] = rgba[src_y[transparent], src_x[transparent], 2]
    return out


def _is_hard_alpha_or_tiny(rgba: np.ndarray, format_byte: Optional[int]) -> bool:
    h, w = rgba.shape[:2]
    if min(w, h) < 32 or max(w, h) <= 32:
        return True
    if format_byte is not None and format_byte not in COMPRESSED_FORMATS and format_byte != FMT_A8R8G8B8:
        return True
    alpha = rgba[:, :, 3]
    has_trans = np.any(alpha < 255)
    if has_trans:
        binary_alpha = np.all((alpha <= 2) | (alpha >= 253))
        if binary_alpha:
            # 1-bit cutout masks or sparse HUD overlays: skip deblocking if sparse
            opaque_ratio = float(np.mean(alpha >= 253))
            if opaque_ratio < 0.85:
                return True
    return False


def dxt_deblock_rgb(rgba: np.ndarray, format_byte: Optional[int] = None) -> np.ndarray:
    """Gentle boundary-aware DXT 4x4 block deblocking on low-res diffuse textures.

    Smooths only modest discontinuities across 4x4 block seams (x % 4 == 0,
    y % 4 == 0) while preserving sharp edges, 1-bit alpha masks, and tiny UI
    icons untouched.
    """
    h, w = rgba.shape[:2]
    if _is_hard_alpha_or_tiny(rgba, format_byte):
        return rgba

    rgb = rgba[:, :, :3].astype(np.float32)
    # Only attenuate small block-boundary steps (typical DXT 4x4 quantization seams)
    sigma2 = 18.0 * 18.0
    strength = 0.28

    if h >= 8:
        ys = np.arange(4, h, 4)
        top = rgb[ys - 1]
        bot = rgb[ys]
        diff = bot - top
        dist2 = np.mean(diff * diff, axis=-1, keepdims=True)
        weight = strength * np.exp(-dist2 / sigma2)
        delta = diff * weight
        rgb[ys - 1] = top + delta
        rgb[ys] = bot - delta

    if w >= 8:
        xs = np.arange(4, w, 4)
        left = rgb[:, xs - 1]
        right = rgb[:, xs]
        diff = right - left
        dist2 = np.mean(diff * diff, axis=-1, keepdims=True)
        weight = strength * np.exp(-dist2 / sigma2)
        delta = diff * weight
        rgb[:, xs - 1] = left + delta
        rgb[:, xs] = right - delta

    out = rgba.copy()
    out[:, :, :3] = np.clip(np.rint(rgb), 0, 255).astype(np.uint8)
    return out


def _sobel_xy_numpy(y: np.ndarray) -> Tuple[np.ndarray, np.ndarray]:
    """Pure-NumPy Sobel gradients matching ``scipy.ndimage.sobel(..., mode='nearest')``."""
    p = np.pad(y, 1, mode="edge")
    gx = (
        (p[:-2, 2:] + 2.0 * p[1:-1, 2:] + p[2:, 2:])
        - (p[:-2, :-2] + 2.0 * p[1:-1, :-2] + p[2:, :-2])
    )
    gy = (
        (p[2:, :-2] + 2.0 * p[2:, 1:-1] + p[2:, 2:])
        - (p[:-2, :-2] + 2.0 * p[:-2, 1:-1] + p[:-2, 2:])
    )
    return gx, gy


def _gaussian_filter_numpy(y: np.ndarray, sigma: float) -> np.ndarray:
    """Pure-NumPy separable 2D Gaussian blur matching ``scipy.ndimage.gaussian_filter``."""
    radius = max(1, int(4.0 * sigma + 0.5))
    offs = np.arange(-radius, radius + 1, dtype=np.float32)
    kernel = np.exp(-0.5 * (offs / np.float32(sigma)) ** 2)
    kernel /= kernel.sum()

    h, w = y.shape
    px = np.pad(y, ((0, 0), (radius, radius)), mode="edge")
    tmp = np.zeros_like(y, dtype=np.float32)
    for idx, weight in enumerate(kernel):
        tmp += weight * px[:, idx : idx + w]

    py = np.pad(tmp, ((radius, radius), (0, 0)), mode="edge")
    out = np.zeros_like(y, dtype=np.float32)
    for idx, weight in enumerate(kernel):
        out += weight * py[idx : idx + h, :]
    return out


def _enhance_detail_2x(rgb_u8: np.ndarray) -> np.ndarray:
    """Edge-preserving detail restoration + subtle local micro-contrast on RGB."""
    rgb = rgb_u8.astype(np.float32)
    y = 0.299 * rgb[:, :, 0] + 0.587 * rgb[:, :, 1] + 0.114 * rgb[:, :, 2]

    # Gradient magnitude to protect smooth gradients from noise amplification
    if ndimage is not None:
        gx = ndimage.sobel(y, axis=1, mode="nearest") / 4.0
        gy = ndimage.sobel(y, axis=0, mode="nearest") / 4.0
        y_blur_fine = ndimage.gaussian_filter(y, sigma=0.85, mode="nearest")
        y_blur_med = ndimage.gaussian_filter(y, sigma=2.2, mode="nearest")
    else:
        gx, gy = _sobel_xy_numpy(y)
        gx /= 4.0
        gy /= 4.0
        y_blur_fine = _gaussian_filter_numpy(y, sigma=0.85)
        y_blur_med = _gaussian_filter_numpy(y, sigma=2.2)

    grad = np.hypot(gx, gy)
    edge_weight = np.clip(grad / 24.0, 0.15, 1.0)

    # High-frequency detail (unsharp mask) clamped to prevent ringing halos
    detail_fine = np.clip((y - y_blur_fine) * 0.42 * edge_weight, -18.0, 18.0)

    # Subtle local micro-contrast
    detail_micro = np.clip((y - y_blur_med) * 0.10, -8.0, 8.0)

    delta = (detail_fine + detail_micro)[:, :, None]
    enhanced = np.clip(np.rint(rgb + delta), 0, 255).astype(np.uint8)
    return enhanced


def _upscale_alpha_clean(
    alpha_src: np.ndarray, target_w: int, target_h: int, hard_alpha: bool
) -> np.ndarray:
    if np.all(alpha_src == 255):
        return np.full((target_h, target_w), 255, dtype=np.uint8)
    a_img = Image.fromarray(alpha_src).resize(
        (target_w, target_h), Image.Resampling.LANCZOS
    )
    a_arr = np.asarray(a_img, dtype=np.float32)
    if hard_alpha:
        # Crisp anti-aliased edge for 1-bit cutout masks without mushy halos
        a_arr = 255.0 / (1.0 + np.exp(-0.14 * (a_arr - 127.5)))
        a_arr = np.where(a_arr < 4.0, 0.0, np.where(a_arr > 251.0, 255.0, a_arr))
    return np.clip(np.rint(a_arr), 0, 255).astype(np.uint8)


def compute_target_size(src_w: int, src_h: int, tier: str) -> Tuple[int, int]:
    """Compute target ``(width, height)`` for a given tier."""
    scale, max_dim = TIERS[tier]
    longest = max(src_w, src_h)
    if longest <= 0:
        raise ValueError(f"Invalid source dimensions {src_w}x{src_h}")
    factor = min(float(scale), float(max_dim) / float(longest))
    out_w = max(1, min(max_dim, int(round(src_w * factor))))
    out_h = max(1, min(max_dim, int(round(src_h * factor))))
    return out_w, out_h


def _progressive_hq_upscale(
    rgba: np.ndarray, target_w: int, target_h: int, hard_alpha: bool
) -> Image.Image:
    h, w = rgba.shape[:2]
    if target_w == w and target_h == h:
        return Image.fromarray(rgba)

    rgb_cur = rgba[:, :, :3]
    cur_w, cur_h = w, h

    # Multi-stage 2x progressive Lanczos3 + edge-preserving detail restoration
    while cur_w * 2 <= target_w and cur_h * 2 <= target_h:
        nxt_w = cur_w * 2
        nxt_h = cur_h * 2
        rgb_up = np.asarray(
            Image.fromarray(rgb_cur).resize((nxt_w, nxt_h), Image.Resampling.LANCZOS),
            dtype=np.uint8,
        )
        rgb_cur = _enhance_detail_2x(rgb_up)
        cur_w, cur_h = nxt_w, nxt_h

    if cur_w != target_w or cur_h != target_h:
        rgb_cur = np.asarray(
            Image.fromarray(rgb_cur).resize(
                (target_w, target_h), Image.Resampling.LANCZOS
            ),
            dtype=np.uint8,
        )

    alpha_up = _upscale_alpha_clean(rgba[:, :, 3], target_w, target_h, hard_alpha)
    out = np.dstack([rgb_cur, alpha_up])
    return Image.fromarray(out)


def _realesrgan_upscale(
    rgba: np.ndarray,
    target_w: int,
    target_h: int,
    hard_alpha: bool,
    realesrgan_bin: str,
    model_name: str,
) -> Image.Image:
    h, w = rgba.shape[:2]
    if target_w == w and target_h == h:
        return Image.fromarray(rgba)

    with tempfile.TemporaryDirectory(prefix="realesrgan_") as td:
        td_path = Path(td)
        in_png = td_path / "in.png"
        out_png = td_path / "out.png"
        Image.fromarray(rgba[:, :, :3]).save(in_png)

        scale_arg = 4 if max(target_w / max(1, w), target_h / max(1, h)) > 2.0 else 2
        cmd = [
            realesrgan_bin,
            "-i",
            str(in_png),
            "-o",
            str(out_png),
            "-s",
            str(scale_arg),
            "-n",
            model_name,
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0 or not out_png.is_file():
            raise RuntimeError(f"realesrgan failed ({res.returncode}): {res.stderr.strip()}")

        with Image.open(out_png) as sr_img:
            sr_rgb = sr_img.convert("RGB")
            if sr_rgb.size != (target_w, target_h):
                sr_rgb = sr_rgb.resize((target_w, target_h), Image.Resampling.LANCZOS)
            rgb_arr = np.asarray(sr_rgb, dtype=np.uint8)

    alpha_up = _upscale_alpha_clean(rgba[:, :, 3], target_w, target_h, hard_alpha)
    return Image.fromarray(np.dstack([rgb_arr, alpha_up]))


def _torch_upscale(
    rgba: np.ndarray,
    target_w: int,
    target_h: int,
    hard_alpha: bool,
    torch_model_path: str,
) -> Image.Image:
    import torch  # type: ignore[import-not-found]

    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    model = torch.jit.load(torch_model_path, map_location=device)
    model.eval()
    rgb_t = torch.from_numpy(rgba[:, :, :3]).permute(2, 0, 1).unsqueeze(0).float().to(device) / 255.0
    with torch.no_grad():
        out_t = model(rgb_t).squeeze(0).clamp(0.0, 1.0)
    rgb_arr = (out_t.permute(1, 2, 0).cpu().numpy() * 255.0 + 0.5).astype(np.uint8)
    if rgb_arr.shape[1] != target_w or rgb_arr.shape[0] != target_h:
        rgb_arr = np.asarray(
            Image.fromarray(rgb_arr).resize(
                (target_w, target_h), Image.Resampling.LANCZOS
            ),
            dtype=np.uint8,
        )
    alpha_up = _upscale_alpha_clean(rgba[:, :, 3], target_w, target_h, hard_alpha)
    return Image.fromarray(np.dstack([rgb_arr, alpha_up]))


def resolve_upscaler(
    requested: str,
    realesrgan_bin: Optional[str] = None,
    torch_model: Optional[str] = None,
) -> Tuple[str, Optional[str]]:
    """Resolve effective upscaler name and optional binary/model path."""
    rg_path = realesrgan_bin or shutil.which("realesrgan-ncnn-vulkan")
    if requested == "auto":
        if torch_model:
            return "torch", torch_model
        if rg_path:
            return "realesrgan", rg_path
        return "hq", None
    if requested == "realesrgan":
        if not rg_path:
            raise FileNotFoundError(
                "realesrgan-ncnn-vulkan not found on PATH; pass --realesrgan-bin or use --upscaler hq"
            )
        return "realesrgan", rg_path
    if requested in ("hq", "lanczos"):
        return requested, None
    raise ValueError(f"Unsupported upscaler: {requested}")


def process_texture_image(
    src_img: Image.Image,
    target_w: int,
    target_h: int,
    upscaler: str = "hq",
    format_byte: Optional[int] = None,
    realesrgan_bin: Optional[str] = None,
    realesrgan_model: str = "realesrgan-x4plus",
    torch_model: Optional[str] = None,
) -> Image.Image:
    """Run full pre-upscale alpha-bleed, DXT deblock, and upscaling pipeline."""
    rgba = np.asarray(src_img.convert("RGBA"), dtype=np.uint8)
    alpha_raw = rgba[:, :, 3]
    hard_alpha = bool(np.any(alpha_raw < 255) and np.all((alpha_raw <= 2) | (alpha_raw >= 253)))

    # 1. Pre-upscale alpha-bleed inpainting (eliminates transparent edge halos)
    rgba = alpha_bleed_inpaint(rgba)

    # 2. Pre-upscale gentle DXT 4x4 block deblocking on low-res diffuse textures
    if upscaler != "lanczos":
        rgba = dxt_deblock_rgb(rgba, format_byte=format_byte)

    # 3. Upscale
    if upscaler == "lanczos":
        rgb_up = Image.fromarray(rgba[:, :, :3]).resize(
            (target_w, target_h), Image.Resampling.LANCZOS
        )
        alpha_up = _upscale_alpha_clean(rgba[:, :, 3], target_w, target_h, hard_alpha=False)
        return Image.fromarray(np.dstack([np.asarray(rgb_up, dtype=np.uint8), alpha_up]))
    if upscaler == "realesrgan":
        assert realesrgan_bin is not None
        return _realesrgan_upscale(
            rgba, target_w, target_h, hard_alpha, realesrgan_bin, realesrgan_model
        )
    if upscaler == "torch":
        assert torch_model is not None
        return _torch_upscale(rgba, target_w, target_h, hard_alpha, torch_model)
    return _progressive_hq_upscale(rgba, target_w, target_h, hard_alpha)


# ---------------------------------------------------------------------------
# Output Encoders: PNG, PTEX, DDS (BC3/DXT5 via magick or BGRA8 fallback)
# ---------------------------------------------------------------------------

def generate_bgra8_mip_chain(rgba_img: Image.Image) -> Tuple[int, int, int, bytes]:
    """Generate full Lanczos mipmap chain in BGRA8 byte order."""
    w, h = rgba_img.size
    if w <= 0 or h <= 0 or w > MAX_CUSTOM_DIM or h > MAX_CUSTOM_DIM:
        raise ValueError(f"Texture dimensions {w}x{h} out of range 1..{MAX_CUSTOM_DIM}")

    # Alpha-bleed mip0 RGB before downsampling mips so mipmaps don't darken edges
    mip0_rgba = alpha_bleed_inpaint(np.asarray(rgba_img.convert("RGBA"), dtype=np.uint8))
    rgb_base = Image.fromarray(mip0_rgba[:, :, :3])
    a_base = Image.fromarray(mip0_rgba[:, :, 3])
    has_alpha = bool(np.any(mip0_rgba[:, :, 3] < 255))

    chunks: List[bytes] = []
    cw, ch = w, h
    mips = 0
    while mips < MAX_MIP_LEVELS:
        if mips == 0:
            cur_rgba = mip0_rgba
        else:
            rgb_m = np.asarray(rgb_base.resize((cw, ch), Image.Resampling.LANCZOS), dtype=np.uint8)
            if has_alpha:
                a_m = np.asarray(a_base.resize((cw, ch), Image.Resampling.LANCZOS), dtype=np.uint8)
            else:
                a_m = np.full((ch, cw), 255, dtype=np.uint8)
            cur_rgba = np.dstack([rgb_m, a_m])
        # RGBA -> BGRA
        bgra = cur_rgba[:, :, [2, 1, 0, 3]]
        chunks.append(np.ascontiguousarray(bgra).tobytes())
        mips += 1
        if cw == 1 and ch == 1:
            break
        cw = max(1, cw // 2)
        ch = max(1, ch // 2)

    return w, h, mips, b"".join(chunks)


def encode_ptex_bytes(rgba_img: Image.Image) -> bytes:
    """Encode image as PTEX v1 container matching ``recomp_custom_textures_parse_ptex``."""
    w, h, mips, payload = generate_bgra8_mip_chain(rgba_img)
    header = struct.pack("<4s5I", b"PTEX", 1, 0, w, h, mips)
    return header + payload


def encode_dds_bgra8_bytes(rgba_img: Image.Image) -> bytes:
    """Encode image as uncompressed BGRA8 DDS with full Lanczos mipmap chain."""
    w, h, mips, payload = generate_bgra8_mip_chain(rgba_img)
    # DDSD_CAPS (0x1) | HEIGHT (0x2) | WIDTH (0x4) | PITCH (0x8) | PIXELFORMAT (0x1000) | MIPMAPCOUNT (0x20000)
    dw_flags = 0x0002100F
    dw_caps = 0x00401008 if mips > 1 else 0x00001000
    header = bytearray(128)
    header[0:4] = b"DDS "
    struct.pack_into("<7I", header, 4, 124, dw_flags, h, w, w * 4, 0, mips)
    # DDS_PIXELFORMAT at offset 76 (32 bytes)
    struct.pack_into(
        "<8I",
        header,
        76,
        32,          # dwSize
        0x41,        # DDPF_RGB | DDPF_ALPHAPIXELS
        0,           # dwFourCC
        32,          # dwRGBBitCount
        0x00FF0000,  # RMask
        0x0000FF00,  # GMask
        0x000000FF,  # BMask
        0xFF000000,  # AMask
    )
    struct.pack_into("<5I", header, 108, dw_caps, 0, 0, 0, 0)
    return bytes(header) + payload


def _expected_mip_count(w: int, h: int) -> int:
    return min(MAX_MIP_LEVELS, int(math.floor(math.log2(max(w, h)))) + 1)


def save_texture_output(
    rgba_img: Image.Image,
    out_path: Path,
    out_format: str,
    magick_bin: Optional[str] = None,
) -> None:
    """Save processed RGBA image to ``out_path`` in ``png``, ``ptex``, or ``dds``."""
    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = out_path.with_name(f".{out_path.name}.tmp.{os.getpid()}")

    try:
        if out_format == "png":
            rgba_img.save(tmp_path, format="PNG", compress_level=6)
        elif out_format == "ptex":
            tmp_path.write_bytes(encode_ptex_bytes(rgba_img))
        elif out_format == "dds":
            w, h = rgba_img.size
            wrote_bc3 = False
            if magick_bin and w >= 4 and h >= 4 and (w % 4 == 0) and (h % 4 == 0):
                mips = _expected_mip_count(w, h)
                src_png = out_path.with_name(f".{out_path.name}.src.{os.getpid()}.png")
                dds_tmp = out_path.with_name(f".{out_path.name}.tmp.{os.getpid()}.dds")
                try:
                    rgba_img.save(src_png, format="PNG", compress_level=1)
                    res = subprocess.run(
                        [
                            magick_bin,
                            str(src_png),
                            "-define",
                            "dds:compression=dxt5",
                            "-define",
                            f"dds:mipmaps={mips}",
                            str(dds_tmp),
                        ],
                        capture_output=True,
                    )
                    if res.returncode == 0 and dds_tmp.is_file() and dds_tmp.stat().st_size >= 128:
                        dds_tmp.replace(tmp_path)
                        wrote_bc3 = True
                finally:
                    if src_png.exists():
                        src_png.unlink()
                    if dds_tmp.exists():
                        dds_tmp.unlink()
            if not wrote_bc3:
                tmp_path.write_bytes(encode_dds_bgra8_bytes(rgba_img))
        else:
            raise ValueError(f"Unsupported output format: {out_format}")

        tmp_path.replace(out_path)
    finally:
        if tmp_path.exists():
            tmp_path.unlink()


# ---------------------------------------------------------------------------
# Input Discovery & Parallel Job Execution
# ---------------------------------------------------------------------------

@dataclass(frozen=True)
class TextureJob:
    stem: str
    hash_hex: str
    format_byte: Optional[int]
    src_width: int
    src_height: int
    tier: str
    target_width: int
    target_height: int
    out_path: Path
    out_format: str
    upscaler: str
    realesrgan_bin: Optional[str]
    realesrgan_model: str
    torch_model: Optional[str]
    magick_bin: Optional[str]
    skip_existing: bool
    input_png_path: Optional[Path] = None
    disc_txb_path: Optional[Path] = None
    disc_entry_index: Optional[int] = None


def _load_dump_manifest(dump_dir: Path) -> Dict[str, Dict[str, Any]]:
    manifest_file = dump_dir / "dump_manifest.jsonl"
    meta: Dict[str, Dict[str, Any]] = {}
    if not manifest_file.is_file():
        return meta
    for line in manifest_file.read_text(encoding="utf-8", errors="replace").splitlines():
        line = line.strip()
        if not line:
            continue
        try:
            obj = json.loads(line)
        except json.JSONDecodeError:
            continue
        h = str(obj.get("hash", "")).lower()
        if h:
            meta[h] = obj
    return meta


def discover_dump_sources(
    dump_dir: Path,
) -> List[Tuple[str, str, Optional[int], int, int, Path]]:
    """Return ``(stem, hash_hex, format_byte, w, h, path)`` for each valid dumped PNG."""
    manifest = _load_dump_manifest(dump_dir)
    found: Dict[str, Tuple[str, str, Optional[int], int, int, Path]] = {}

    for entry in sorted(dump_dir.iterdir()):
        if not entry.is_file() or entry.suffix.lower() != ".png":
            continue
        parsed = parse_stem_metadata(entry.stem)
        if not parsed:
            continue
        fmt_byte, w, h, hash_hex = parsed
        if w is None or h is None:
            m_info = manifest.get(hash_hex)
            if m_info:
                fmt_byte = int(m_info["fmt"]) if "fmt" in m_info else fmt_byte
                w = int(m_info["w"]) if "w" in m_info else w
                h = int(m_info["h"]) if "h" in m_info else h
        if w is None or h is None:
            with Image.open(entry) as im:
                w, h = im.size
        found[entry.stem] = (entry.stem, hash_hex, fmt_byte, w, h, entry)

    return list(found.values())


def discover_disc_txrb_files(disc_dir: Path) -> List[Path]:
    """Walk ``disc_dir`` safely (no symlink traversal) for ``*.txb`` files."""
    txbs: List[Path] = []
    for root, dirs, files in os.walk(disc_dir, followlinks=False):
        dirs[:] = sorted(d for d in dirs if not d.startswith("."))
        for name in sorted(files):
            if name.lower().endswith(".txb"):
                txbs.append(Path(root) / name)
    return txbs


def _run_texture_job(job: TextureJob) -> Dict[str, Any]:
    if job.skip_existing and job.out_path.is_file() and job.out_path.stat().st_size > 0:
        return {
            "status": "skipped",
            "tier": job.tier,
            "stem": job.stem,
            "hash": job.hash_hex,
            "source_format": f"{job.format_byte:02x}" if job.format_byte is not None else None,
            "src_width": job.src_width,
            "src_height": job.src_height,
            "width": job.target_width,
            "height": job.target_height,
            "file": job.out_path.name,
            "size_bytes": job.out_path.stat().st_size,
        }

    if job.input_png_path is not None:
        with Image.open(job.input_png_path) as im:
            src_img = im.convert("RGBA")
    elif job.disc_txb_path is not None and job.disc_entry_index is not None:
        entries = parse_txrb_file(job.disc_txb_path)
        src_img = entries[job.disc_entry_index].decode_rgba()
    else:
        raise ValueError(f"Job {job.stem} has neither input PNG nor disc TXRB source")

    out_img = process_texture_image(
        src_img=src_img,
        target_w=job.target_width,
        target_h=job.target_height,
        upscaler=job.upscaler,
        format_byte=job.format_byte,
        realesrgan_bin=job.realesrgan_bin,
        realesrgan_model=job.realesrgan_model,
        torch_model=job.torch_model,
    )
    save_texture_output(
        rgba_img=out_img,
        out_path=job.out_path,
        out_format=job.out_format,
        magick_bin=job.magick_bin,
    )
    return {
        "status": "generated",
        "tier": job.tier,
        "stem": job.stem,
        "hash": job.hash_hex,
        "source_format": f"{job.format_byte:02x}" if job.format_byte is not None else None,
        "src_width": job.src_width,
        "src_height": job.src_height,
        "width": out_img.width,
        "height": out_img.height,
        "file": job.out_path.name,
        "size_bytes": job.out_path.stat().st_size,
    }


def parse_tiers_arg(raw_tiers: str) -> List[str]:
    val = raw_tiers.strip().lower()
    if val == "all":
        return list(TIER_ORDER)
    parts = [p.strip() for p in val.split(",") if p.strip()]
    if not parts:
        raise ValueError("No tiers specified")
    out: List[str] = []
    for p in parts:
        if p not in TIERS:
            raise ValueError(f"Unknown tier '{p}'; expected one of {', '.join(TIER_ORDER)}, all")
        if p not in out:
            out.append(p)
    return out


def build_texture_packs(
    output_dir: Path,
    tiers: Sequence[str],
    out_format: str = "png",
    upscaler: str = "auto",
    input_dir: Optional[Path] = None,
    disc_dir: Optional[Path] = None,
    jobs: Optional[int] = None,
    skip_existing: bool = True,
    realesrgan_bin: Optional[str] = None,
    realesrgan_model: str = "realesrgan-x4plus",
    torch_model: Optional[str] = None,
    use_magick: bool = True,
) -> Dict[str, Any]:
    """Build custom texture packs for all requested tiers and write ``pack.json`` manifests."""
    if input_dir is None and disc_dir is None:
        raise ValueError("At least one of input_dir (--input) or disc_dir (--disc) must be provided")
    if out_format not in VALID_FORMATS:
        raise ValueError(f"Unsupported format '{out_format}'; expected one of {VALID_FORMATS}")

    eff_upscaler, upscaler_ref = resolve_upscaler(
        upscaler, realesrgan_bin=realesrgan_bin, torch_model=torch_model
    )
    magick_bin = shutil.which("magick") if (out_format == "dds" and use_magick) else None

    # Collect unique source textures keyed by canonical stem
    sources_by_stem: Dict[str, Dict[str, Any]] = {}
    if input_dir is not None:
        if not input_dir.is_dir():
            raise FileNotFoundError(f"Input dump directory not found: {input_dir}")
        for stem, hash_hex, fmt_byte, w, h, path in discover_dump_sources(input_dir):
            sources_by_stem[stem] = {
                "stem": stem,
                "hash_hex": hash_hex,
                "format_byte": fmt_byte,
                "w": w,
                "h": h,
                "input_png_path": path,
                "disc_txb_path": None,
                "disc_entry_index": None,
            }

    if disc_dir is not None:
        if not disc_dir.is_dir():
            raise FileNotFoundError(f"Disc directory not found: {disc_dir}")
        for txb in discover_disc_txrb_files(disc_dir):
            for entry in parse_txrb_file(txb):
                if entry.stem not in sources_by_stem:
                    sources_by_stem[entry.stem] = {
                        "stem": entry.stem,
                        "hash_hex": f"{entry.content_hash:016x}",
                        "format_byte": entry.format_byte,
                        "w": entry.width,
                        "h": entry.height,
                        "input_png_path": None,
                        "disc_txb_path": txb,
                        "disc_entry_index": entry.entry_index,
                    }

    all_jobs: List[TextureJob] = []
    for tier in tiers:
        tier_dir = output_dir / tier
        tier_dir.mkdir(parents=True, exist_ok=True)
        for src in sources_by_stem.values():
            tw, th = compute_target_size(src["w"], src["h"], tier)
            all_jobs.append(
                TextureJob(
                    stem=src["stem"],
                    hash_hex=src["hash_hex"],
                    format_byte=src["format_byte"],
                    src_width=src["w"],
                    src_height=src["h"],
                    tier=tier,
                    target_width=tw,
                    target_height=th,
                    out_path=tier_dir / f"{src['stem']}.{out_format}",
                    out_format=out_format,
                    upscaler=eff_upscaler,
                    realesrgan_bin=upscaler_ref if eff_upscaler == "realesrgan" else None,
                    realesrgan_model=realesrgan_model,
                    torch_model=upscaler_ref if eff_upscaler == "torch" else None,
                    magick_bin=magick_bin,
                    skip_existing=skip_existing,
                    input_png_path=src["input_png_path"],
                    disc_txb_path=src["disc_txb_path"],
                    disc_entry_index=src["disc_entry_index"],
                )
            )

    tier_results: Dict[str, List[Dict[str, Any]]] = {t: [] for t in tiers}
    counts: Dict[str, Dict[str, int]] = {t: {"generated": 0, "skipped": 0} for t in tiers}

    if all_jobs:
        workers = jobs if (jobs is not None and jobs > 0) else (os.cpu_count() or 1)
        if workers == 1 or len(all_jobs) == 1:
            for job in all_jobs:
                res = _run_texture_job(job)
                tier_results[res["tier"]].append(res)
                counts[res["tier"]][res["status"]] += 1
        else:
            with ProcessPoolExecutor(max_workers=workers) as pool:
                futures = [pool.submit(_run_texture_job, job) for job in all_jobs]
                for fut in as_completed(futures):
                    res = fut.result()
                    tier_results[res["tier"]].append(res)
                    counts[res["tier"]][res["status"]] += 1

    manifests: Dict[str, Dict[str, Any]] = {}
    for tier in tiers:
        scale, max_dim = TIERS[tier]
        tex_list = sorted(tier_results[tier], key=lambda item: item["stem"])
        for item in tex_list:
            item.pop("tier", None)
        manifest = {
            "tier": tier,
            "scale": scale,
            "max_dimension": max_dim,
            "texture_count": len(tex_list),
            "format": out_format,
            "upscaler": eff_upscaler,
            "textures": tex_list,
        }
        manifest_path = output_dir / tier / "pack.json"
        manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        manifests[tier] = manifest

    return {
        "output_dir": str(output_dir),
        "source_count": len(sources_by_stem),
        "upscaler": eff_upscaler,
        "format": out_format,
        "counts": counts,
        "manifests": manifests,
    }


def _default_output_dir(input_dir: Optional[Path], disc_dir: Optional[Path]) -> Path:
    if input_dir is not None:
        return input_dir.parent if input_dir.name == "dump" else input_dir / "custom_textures"
    assert disc_dir is not None
    return disc_dir / "custom_textures"


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Build 1080p / 2K / 4K HD custom texture packs for ReplicantDragoon."
    )
    parser.add_argument(
        "--input",
        type=Path,
        default=None,
        help="Directory of dumped guest PNGs (RECOMP_DUMP_TEXTURES=1).",
    )
    parser.add_argument(
        "--disc",
        type=Path,
        default=None,
        help="Extracted disc directory containing *.txb (TXRB) archives.",
    )
    parser.add_argument(
        "--output",
        type=Path,
        default=None,
        help="Custom textures root directory (defaults to parent of dump/ or <disc>/custom_textures).",
    )
    parser.add_argument(
        "--tiers",
        "--tier",
        dest="tiers",
        default="1080p,2k,4k",
        help="Comma-separated tiers (1080p,2k,4k) or 'all' (default: 1080p,2k,4k).",
    )
    parser.add_argument(
        "--format",
        choices=VALID_FORMATS,
        default="png",
        help="Output texture format: png (default), dds, or ptex.",
    )
    parser.add_argument(
        "--upscaler",
        choices=VALID_UPSCALERS,
        default="auto",
        help="Upscaler backend: auto (default), hq, realesrgan, or lanczos.",
    )
    parser.add_argument(
        "--realesrgan-bin",
        default=None,
        help="Optional path to realesrgan-ncnn-vulkan binary.",
    )
    parser.add_argument(
        "--realesrgan-model",
        default="realesrgan-x4plus",
        help="Model name passed to realesrgan-ncnn-vulkan (default: realesrgan-x4plus).",
    )
    parser.add_argument(
        "--torch-model",
        default=None,
        help="Optional TorchScript super-resolution model path (used when --upscaler auto).",
    )
    parser.add_argument(
        "--jobs",
        "-j",
        type=int,
        default=None,
        help="Worker process count (default: CPU core count).",
    )
    parser.add_argument(
        "--skip-existing",
        dest="skip_existing",
        action="store_true",
        default=True,
        help="Skip textures whose output file already exists (default: ON).",
    )
    parser.add_argument(
        "--no-skip-existing",
        "--overwrite",
        dest="skip_existing",
        action="store_false",
        help="Regenerate existing output files.",
    )
    args = parser.parse_args(argv)

    if args.input is None and args.disc is None:
        parser.error("At least one of --input or --disc is required")

    tiers = parse_tiers_arg(args.tiers)
    output_dir = args.output or _default_output_dir(args.input, args.disc)

    summary = build_texture_packs(
        output_dir=output_dir,
        tiers=tiers,
        out_format=args.format,
        upscaler=args.upscaler,
        input_dir=args.input,
        disc_dir=args.disc,
        jobs=args.jobs,
        skip_existing=args.skip_existing,
        realesrgan_bin=args.realesrgan_bin,
        realesrgan_model=args.realesrgan_model,
        torch_model=args.torch_model,
    )
    for tier in tiers:
        c = summary["counts"][tier]
        print(
            f"[pack] tier={tier} format={summary['format']} upscaler={summary['upscaler']} "
            f"generated={c['generated']} skipped={c['skipped']} -> {output_dir / tier}"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
