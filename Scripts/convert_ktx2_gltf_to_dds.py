#!/usr/bin/env python3
"""
Batch-convert KTX2 textures referenced by a glTF 2.0 scene (such as NVIDIA Zorah
`zorah_textured_public.v1`) into DirectX 10 BC7 DDS files compatible with Nyx's
Virtual Texturing (.nyxvt) pipeline and shaders, then rewrite the glTF image URIs.

Conversion rules:
  - BC7_SRGB / BC7_UNORM with full mip chain (e.g. _BaseColor, _Emissive):
      Lossless Zstd unpack directly into a DX10 BC7 DDS (zero recompression;
      hits Nyx's fast lossless repack path during .nyxvt compilation).
  - BC5_UNORM Normal maps (_Normal):
      Zstd unpack -> CPU decode to RGBA8 + Z reconstruction (`--reconstruct-z`)
      -> GPU BC7_UNORM compression via texconv.exe.
  - BC5_UNORM MetallicRoughness (_MetallicRoughness, Zorah R=Roughness, G=Metallic):
      Zstd unpack -> CPU decode to RGBA8 -> GPU BC7_UNORM with `--swizzle 1rg1`
      (remaps to glTF/Nyx convention: R=1, G=Roughness, B=Metallic, A=1).
  - BC4_UNORM Specular / Occlusion (_Specular, _Occlusion):
      Zstd unpack -> CPU decode to RGBA8 -> GPU BC7_UNORM with `--swizzle rrrr`
      (or `rrr1` for occlusion).

Requires Python 3.14+ (stdlib `compression.zstd`) or `zstandard`/`pyzstd` on older Python,
plus `MiniEngine/Tools/TextureTools/texconv.exe`.
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass
import json
import os
from pathlib import Path
import queue
import shutil
import struct
import subprocess
import sys
import threading
import time
import urllib.parse
from typing import Callable

try:
    from compression import zstd as _stdlib_zstd  # Python 3.14+ (PEP 784)

    def zstd_decompress(data: bytes) -> bytes:
        return _stdlib_zstd.decompress(data)
except ImportError:
    try:
        import zstandard as _zstandard  # type: ignore

        _TLS = threading.local()

        def zstd_decompress(data: bytes) -> bytes:
            dctx = getattr(_TLS, "dctx", None)
            if dctx is None:
                dctx = _zstandard.ZstdDecompressor()
                _TLS.dctx = dctx
            return dctx.decompress(data)
    except ImportError:
        try:
            import pyzstd as _pyzstd  # type: ignore

            def zstd_decompress(data: bytes) -> bytes:
                return _pyzstd.decompress(data)
        except ImportError as exc:  # pragma: no cover
            raise SystemExit(
                "Error: Zstd support is unavailable. Run with Python 3.14+ "
                "(built-in compression.zstd) or install `zstandard` / `pyzstd`."
            ) from exc


# KTX2 constants
KTX2_MAGIC = b"\xabKTX 20\xbb\r\n\x1a\n"
KTX2_SUPERCOMP_NONE = 0
KTX2_SUPERCOMP_ZSTD = 2

VK_FORMAT_BC4_UNORM_BLOCK = 139
VK_FORMAT_BC5_UNORM_BLOCK = 141
VK_FORMAT_BC7_UNORM_BLOCK = 145
VK_FORMAT_BC7_SRGB_BLOCK = 146

# DXGI_FORMAT constants
DXGI_FORMAT_BC4_UNORM = 80
DXGI_FORMAT_BC5_UNORM = 83
DXGI_FORMAT_BC7_UNORM = 98
DXGI_FORMAT_BC7_UNORM_SRGB = 99

VK_TO_DXGI: dict[int, tuple[int, int]] = {
    VK_FORMAT_BC4_UNORM_BLOCK: (DXGI_FORMAT_BC4_UNORM, 8),
    VK_FORMAT_BC5_UNORM_BLOCK: (DXGI_FORMAT_BC5_UNORM, 16),
    VK_FORMAT_BC7_UNORM_BLOCK: (DXGI_FORMAT_BC7_UNORM, 16),
    VK_FORMAT_BC7_SRGB_BLOCK: (DXGI_FORMAT_BC7_UNORM_SRGB, 16),
}

# DDS constants
DDS_MAGIC = b"DDS "
DDSD_CAPS = 0x1
DDSD_HEIGHT = 0x2
DDSD_WIDTH = 0x4
DDSD_PIXELFORMAT = 0x1000
DDSD_MIPMAPCOUNT = 0x20000
DDSD_LINEARSIZE = 0x80000
DDPF_FOURCC = 0x4
DDSCAPS_COMPLEX = 0x8
DDSCAPS_TEXTURE = 0x1000
DDSCAPS_MIPMAP = 0x400000
D3D10_RESOURCE_DIMENSION_TEXTURE2D = 3
DDS_DX10_HEADER_BYTES = 148


@dataclass(frozen=True)
class Ktx2Header:
    vk_format: int
    width: int
    height: int
    depth: int
    layer_count: int
    face_count: int
    level_count: int
    supercompression: int


@dataclass(frozen=True)
class TextureTask:
    src_path: Path
    dst_path: Path
    category: str  # "direct_srgb", "direct_linear", "normal_bc5", "mr_bc5", "specular_bc4", "occlusion_bc4"
    expected_dxgi: int
    header: Ktx2Header


def full_mip_count(width: int, height: int) -> int:
    count = 1
    dim = max(width, height)
    while dim > 1:
        dim >>= 1
        count += 1
    return count


def bc_mip_bytes(width: int, height: int, mip: int, bytes_per_block: int) -> int:
    mw = max(1, width >> mip)
    mh = max(1, height >> mip)
    return ((mw + 3) // 4) * ((mh + 3) // 4) * bytes_per_block


def expected_bc_dds_size(width: int, height: int, levels: int, bytes_per_block: int) -> int:
    total = DDS_DX10_HEADER_BYTES
    for lv in range(levels):
        total += bc_mip_bytes(width, height, lv, bytes_per_block)
    return total


def read_ktx2_header(path: Path) -> Ktx2Header:
    with path.open("rb") as fp:
        hdr = fp.read(48)
    if len(hdr) < 48 or hdr[:12] != KTX2_MAGIC:
        raise ValueError(f"Not a valid KTX2 file: {path}")
    vk_fmt, _type_size, w, h, d, layers, faces, levels, supercomp = struct.unpack("<9I", hdr[12:48])
    return Ktx2Header(
        vk_format=vk_fmt,
        width=w,
        height=h,
        depth=d,
        layer_count=layers,
        face_count=faces,
        level_count=max(1, levels),
        supercompression=supercomp,
    )


def build_dx10_dds_header(width: int, height: int, levels: int, dxgi_format: int, bytes_per_block: int) -> bytes:
    flags = DDSD_CAPS | DDSD_HEIGHT | DDSD_WIDTH | DDSD_PIXELFORMAT | DDSD_LINEARSIZE
    caps = DDSCAPS_TEXTURE
    if levels > 1:
        flags |= DDSD_MIPMAPCOUNT
        caps |= DDSCAPS_COMPLEX | DDSCAPS_MIPMAP

    pitch_or_linear = bc_mip_bytes(width, height, 0, bytes_per_block)
    ddspf = struct.pack("<2I4s5I", 32, DDPF_FOURCC, b"DX10", 0, 0, 0, 0, 0)
    dds_hdr = (
        struct.pack("<7I44s", 124, flags, height, width, pitch_or_linear, 1, levels, b"\x00" * 44)
        + ddspf
        + struct.pack("<5I", caps, 0, 0, 0, 0)
    )
    dx10_hdr = struct.pack("<5I", dxgi_format, D3D10_RESOURCE_DIMENSION_TEXTURE2D, 0, 1, 0)
    return DDS_MAGIC + dds_hdr + dx10_hdr


def is_valid_existing_dds(path: Path, width: int, height: int, levels: int, expected_dxgi: int, bytes_per_block: int = 16) -> bool:
    if not path.is_file():
        return False
    expected_size = expected_bc_dds_size(width, height, levels, bytes_per_block)
    if path.stat().st_size != expected_size:
        return False
    with path.open("rb") as fp:
        hdr = fp.read(DDS_DX10_HEADER_BYTES)
    if len(hdr) != DDS_DX10_HEADER_BYTES or hdr[:4] != DDS_MAGIC:
        return False
    size, _flags, h, w, _pitch, _depth, mips = struct.unpack("<7I", hdr[4:32])
    fourcc = hdr[84:88]
    dxgi_fmt, res_dim, _misc, arr_size, _misc2 = struct.unpack("<5I", hdr[128:148])
    return (
        size == 124
        and fourcc == b"DX10"
        and res_dim == D3D10_RESOURCE_DIMENSION_TEXTURE2D
        and arr_size == 1
        and w == width
        and h == height
        and mips == levels
        and dxgi_fmt == expected_dxgi
    )


def unpack_ktx2_to_dds(src_path: Path, dst_path: Path, override_dxgi: int | None = None, atomic: bool = True) -> None:
    data = src_path.read_bytes()
    if len(data) < 80 or data[:12] != KTX2_MAGIC:
        raise ValueError(f"Invalid KTX2 header: {src_path}")

    vk_fmt, _type_size, w, h, d, layers, faces, levels, supercomp = struct.unpack("<9I", data[12:48])
    levels = max(1, levels)
    if d > 1 or layers > 1 or faces != 1:
        raise ValueError(f"Unsupported non-2D KTX2 (d={d}, layers={layers}, faces={faces}): {src_path}")
    if vk_fmt not in VK_TO_DXGI:
        raise ValueError(f"Unsupported KTX2 VkFormat {vk_fmt}: {src_path}")
    if supercomp not in (KTX2_SUPERCOMP_NONE, KTX2_SUPERCOMP_ZSTD):
        raise ValueError(f"Unsupported KTX2 supercompressionScheme {supercomp}: {src_path}")

    dxgi_fmt, bpb = VK_TO_DXGI[vk_fmt]
    if override_dxgi is not None:
        dxgi_fmt = override_dxgi

    header_bytes = build_dx10_dds_header(w, h, levels, dxgi_fmt, bpb)
    mips: list[bytes] = []
    for lv in range(levels):
        idx_off = 80 + lv * 24
        byte_off, byte_len, uncomp_len = struct.unpack("<3Q", data[idx_off : idx_off + 24])
        chunk = data[byte_off : byte_off + byte_len]
        if supercomp == KTX2_SUPERCOMP_ZSTD:
            raw = zstd_decompress(chunk)
        else:
            raw = chunk
        expected_len = bc_mip_bytes(w, h, lv, bpb)
        if len(raw) != uncomp_len or len(raw) != expected_len:
            raise ValueError(
                f"Mip {lv} byte size mismatch in {src_path}: got {len(raw)}, "
                f"ktx2 says {uncomp_len}, expected {expected_len}"
            )
        mips.append(raw)

    dst_path.parent.mkdir(parents=True, exist_ok=True)
    if atomic:
        tmp_path = dst_path.with_name(f"{dst_path.name}.tmp.{os.getpid()}.{threading.get_ident()}")
        try:
            with tmp_path.open("wb") as out:
                out.write(header_bytes)
                for mip_data in mips:
                    out.write(mip_data)
            os.replace(tmp_path, dst_path)
        except BaseException:
            tmp_path.unlink(missing_ok=True)
            raise
    else:
        with dst_path.open("wb") as out:
            out.write(header_bytes)
            for mip_data in mips:
                out.write(mip_data)


def infer_slot_from_filename(name: str) -> str:
    stem = name.split(".", 1)[0].lower()
    if stem.endswith("_normal"):
        return "normal"
    if stem.endswith("_metallicroughness"):
        return "metallicRoughness"
    if stem.endswith("_specular"):
        return "specular"
    if stem.endswith("_occlusion"):
        return "occlusion"
    if stem.endswith("_basecolor") or stem.endswith("_emissive"):
        return "srgb"
    return "linear"


def collect_gltf_image_slots(gltf: dict) -> dict[int, set[str]]:
    textures = gltf.get("textures", [])
    slots: dict[int, set[str]] = {}

    def record(view: dict | None, slot_name: str) -> None:
        if not isinstance(view, dict) or "index" not in view:
            return
        tex_idx = view["index"]
        if not (0 <= tex_idx < len(textures)):
            return
        src_idx = textures[tex_idx].get("source")
        if src_idx is not None:
            slots.setdefault(src_idx, set()).add(slot_name)

    for mat in gltf.get("materials", []):
        pbr = mat.get("pbrMetallicRoughness", {})
        record(pbr.get("baseColorTexture"), "baseColor")
        record(pbr.get("metallicRoughnessTexture"), "metallicRoughness")
        record(mat.get("normalTexture"), "normal")
        record(mat.get("occlusionTexture"), "occlusion")
        record(mat.get("emissiveTexture"), "emissive")
        spec = mat.get("extensions", {}).get("KHR_materials_specular", {})
        record(spec.get("specularTexture"), "specular")
        record(spec.get("specularColorTexture"), "specularColor")
    return slots


def classify_texture(src_path: Path, used_slots: set[str], hdr: Ktx2Header) -> tuple[str, int]:
    if hdr.vk_format not in VK_TO_DXGI:
        raise ValueError(f"Unsupported VkFormat {hdr.vk_format} in {src_path}")
    if hdr.width % 4 != 0 or hdr.height % 4 != 0:
        raise ValueError(f"Non-multiple-of-4 dimensions ({hdr.width}x{hdr.height}) in {src_path}")

    has_full_mips = hdr.level_count == full_mip_count(hdr.width, hdr.height)
    if not has_full_mips:
        raise ValueError(
            f"Texture {src_path} does not have a full mip chain "
            f"(has {hdr.level_count}, expected {full_mip_count(hdr.width, hdr.height)})"
        )

    is_srgb_slot = bool(used_slots & {"baseColor", "emissive", "specularColor"})
    is_normal_slot = "normal" in used_slots
    is_mr_slot = "metallicRoughness" in used_slots
    is_spec_slot = "specular" in used_slots
    is_occ_slot = "occlusion" in used_slots

    if not used_slots:
        inferred = infer_slot_from_filename(src_path.name)
        is_srgb_slot = inferred == "srgb"
        is_normal_slot = inferred == "normal"
        is_mr_slot = inferred == "metallicRoughness"
        is_spec_slot = inferred == "specular"
        is_occ_slot = inferred == "occlusion"

    # Conflict check for BC5/BC4 semantic transforms
    semantic_modes = sum([is_srgb_slot, is_normal_slot, is_mr_slot, is_spec_slot, is_occ_slot])
    if semantic_modes > 1 and hdr.vk_format in (VK_FORMAT_BC5_UNORM_BLOCK, VK_FORMAT_BC4_UNORM_BLOCK):
        raise ValueError(f"Conflicting material slots {used_slots} on BC4/BC5 texture {src_path}")

    if hdr.vk_format == VK_FORMAT_BC7_SRGB_BLOCK:
        return ("direct_srgb", DXGI_FORMAT_BC7_UNORM_SRGB) if is_srgb_slot else ("direct_linear", DXGI_FORMAT_BC7_UNORM)

    if hdr.vk_format == VK_FORMAT_BC7_UNORM_BLOCK:
        return ("direct_srgb", DXGI_FORMAT_BC7_UNORM_SRGB) if is_srgb_slot else ("direct_linear", DXGI_FORMAT_BC7_UNORM)

    if hdr.vk_format == VK_FORMAT_BC5_UNORM_BLOCK:
        if is_normal_slot:
            return ("normal_bc5", DXGI_FORMAT_BC7_UNORM)
        if is_mr_slot:
            return ("mr_bc5", DXGI_FORMAT_BC7_UNORM)
        raise ValueError(f"BC5 texture {src_path} has unexpected material slot(s): {used_slots}")

    if hdr.vk_format == VK_FORMAT_BC4_UNORM_BLOCK:
        if is_spec_slot:
            return ("specular_bc4", DXGI_FORMAT_BC7_UNORM)
        if is_occ_slot:
            return ("occlusion_bc4", DXGI_FORMAT_BC7_UNORM)
        return ("specular_bc4", DXGI_FORMAT_BC7_UNORM)

    raise AssertionError("Unreachable")


def run_texconv(texconv: Path, args: list[str]) -> None:
    cmd = [str(texconv), "-nologo", "-y", *args]
    proc = subprocess.run(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    if proc.returncode != 0:
        raise RuntimeError(f"texconv failed (exit {proc.returncode}): {' '.join(cmd)}\n{proc.stdout}")


def prepare_transcode_item(
    idx_in_batch: int,
    task: TextureTask,
    batch_dir: Path,
    texconv: Path,
) -> Path:
    stem = f"item_{idx_in_batch:04d}"
    bc_in = batch_dir / "in" / f"{stem}.dds"
    rgba_dir = batch_dir / "rgba"
    rgba_dir.mkdir(parents=True, exist_ok=True)

    unpack_ktx2_to_dds(task.src_path, bc_in, atomic=False)
    try:
        # Step 1 (CPU): Decompress BC5/BC4 -> R8G8B8A8_UNORM (all mips).
        # Note: For normal maps, `--reconstruct-z` MUST run when outputting uncompressed
        # RGBA8 (texconv skips Z reconstruction if compressing directly BC5->BC7).
        # For MR/Specular, swizzling MUST happen on 4-channel RGBA8 in Step 2 so B/A channels
        # are not truncated by BC5's R8G8 or BC4's R8 intermediate decompression format.
        step1_args = ["-f", "R8G8B8A8_UNORM", "-dx10", "--single-proc", "-o", str(rgba_dir)]
        if task.category == "normal_bc5":
            step1_args.append("--reconstruct-z")
        step1_args.append(str(bc_in))
        run_texconv(texconv, step1_args)
    finally:
        bc_in.unlink(missing_ok=True)

    rgba_out = rgba_dir / f"{stem}.dds"
    if not rgba_out.is_file():
        raise RuntimeError(f"Expected intermediate RGBA8 DDS missing: {rgba_out}")
    return rgba_out


def compress_transcode_batch(
    category: str,
    batch: list[TextureTask],
    batch_dir: Path,
    rgba_paths: list[Path],
    texconv: Path,
    gpu_adapter: int | None,
    bc_quick: bool,
) -> None:
    out_dir = batch_dir / "out"
    out_dir.mkdir(parents=True, exist_ok=True)
    flist = batch_dir / "flist.txt"
    flist.write_text("\n".join(str(p) for p in rgba_paths) + "\n", encoding="utf-8")

    args = ["-f", "BC7_UNORM", "-dx10"]
    if category == "mr_bc5":
        args.extend(["--swizzle", "1rg1"])
    elif category == "specular_bc4":
        args.extend(["--swizzle", "rrrr"])
    elif category == "occlusion_bc4":
        args.extend(["--swizzle", "rrr1"])

    if gpu_adapter is None:
        args.append("-nogpu")
    else:
        args.extend(["-gpu", str(gpu_adapter)])

    if bc_quick:
        args.extend(["-bc", "q"])

    args.extend(["-o", str(out_dir), "-flist", str(flist)])
    run_texconv(texconv, args)

    # Verify and atomically publish each output DDS to its final destination.
    for idx, task in enumerate(batch):
        produced = out_dir / f"item_{idx:04d}.dds"
        if not is_valid_existing_dds(
            produced,
            task.header.width,
            task.header.height,
            task.header.level_count,
            task.expected_dxgi,
            bytes_per_block=16,
        ):
            raise RuntimeError(f"Produced DDS failed header/size validation for {task.src_path}: {produced}")
        task.dst_path.parent.mkdir(parents=True, exist_ok=True)
        os.replace(produced, task.dst_path)


def format_eta(seconds: float) -> str:
    if seconds < 0 or seconds > 1e8:
        return "--:--"
    s = int(seconds)
    h, rem = divmod(s, 3600)
    m, sec = divmod(rem, 60)
    return f"{h:d}:{m:02d}:{sec:02d}" if h else f"{m:02d}:{sec:02d}"


def run_direct_tasks(tasks: list[TextureTask], workers: int) -> None:
    if not tasks:
        return
    print(f"\n[Phase 1/2] Lossless Zstd unpack -> BC7 DX10 DDS ({len(tasks)} textures, {workers} threads)...")
    t0 = time.perf_counter()
    done = 0

    def _work(task: TextureTask) -> None:
        unpack_ktx2_to_dds(task.src_path, task.dst_path, override_dxgi=task.expected_dxgi, atomic=True)

    with ThreadPoolExecutor(max_workers=workers) as pool:
        futures = [pool.submit(_work, t) for t in tasks]
        for fut in as_completed(futures):
            fut.result()
            done += 1
            if done % 100 == 0 or done == len(tasks):
                dt = max(time.perf_counter() - t0, 1e-6)
                rate = done / dt
                eta = (len(tasks) - done) / rate
                print(
                    f"  Direct BC7: {done}/{len(tasks)} ({done * 100.0 / len(tasks):.1f}%) "
                    f"| {rate:.1f} tex/s | ETA {format_eta(eta)}",
                    flush=True,
                )


def run_transcode_tasks(
    tasks_by_category: dict[str, list[TextureTask]],
    tmp_root: Path,
    texconv: Path,
    cpu_workers: int,
    gpu_workers: int,
    batch_size: int,
    gpu_adapter: int | None,
    bc_quick: bool,
) -> None:
    batches: list[tuple[int, str, list[TextureTask]]] = []
    batch_id = 0
    for cat in ("normal_bc5", "mr_bc5", "specular_bc4", "occlusion_bc4"):
        items = tasks_by_category.get(cat, [])
        for start in range(0, len(items), batch_size):
            batches.append((batch_id, cat, items[start : start + batch_size]))
            batch_id += 1

    total_textures = sum(len(b[2]) for b in batches)
    if total_textures == 0:
        return

    gpu_workers = max(1, gpu_workers)
    mode_str = f"GPU adapter {gpu_adapter} x{gpu_workers}" if gpu_adapter is not None else f"CPU (-nogpu) x{gpu_workers}"
    qual_str = "quick (-bc q)" if bc_quick else "default"
    print(
        f"\n[Phase 2/2] Channel-fix + BC7_UNORM transcode ({total_textures} textures in {len(batches)} batches, "
        f"CPU decode threads={cpu_workers}, batch_size={batch_size}, {mode_str}, quality={qual_str})..."
    )

    # Bounded queue keeps at most gpu_workers+1 prepared RGBA8 batches on disk at once.
    ready_q: queue.Queue[tuple[int, str, list[TextureTask], Path, list[Path]] | None] = queue.Queue(
        maxsize=gpu_workers + 1
    )
    stop_event = threading.Event()
    errors: list[BaseException] = []
    errors_lock = threading.Lock()
    progress_lock = threading.Lock()
    done_count = 0
    t0 = time.perf_counter()

    def record_error(exc: BaseException) -> None:
        with errors_lock:
            errors.append(exc)
        stop_event.set()

    def producer() -> None:
        try:
            with ThreadPoolExecutor(max_workers=cpu_workers) as pool:
                for bid, cat, batch in batches:
                    if stop_event.is_set():
                        break
                    batch_dir = tmp_root / f"batch_{bid:05d}_{cat}"
                    if batch_dir.exists():
                        shutil.rmtree(batch_dir, ignore_errors=True)
                    batch_dir.mkdir(parents=True, exist_ok=True)
                    try:
                        futs = [
                            pool.submit(prepare_transcode_item, idx, task, batch_dir, texconv)
                            for idx, task in enumerate(batch)
                        ]
                        rgba_paths = [f.result() for f in futs]
                    except BaseException:
                        shutil.rmtree(batch_dir, ignore_errors=True)
                        raise
                    while not stop_event.is_set():
                        try:
                            ready_q.put((bid, cat, batch, batch_dir, rgba_paths), timeout=0.5)
                            break
                        except queue.Full:
                            continue
                    else:
                        shutil.rmtree(batch_dir, ignore_errors=True)
                        break
        except BaseException as exc:
            record_error(exc)
        finally:
            for _ in range(gpu_workers):
                ready_q.put(None)

    def consumer() -> None:
        nonlocal done_count
        while True:
            item = ready_q.get()
            if item is None:
                break
            _bid, cat, batch, batch_dir, rgba_paths = item
            try:
                if stop_event.is_set():
                    continue
                compress_transcode_batch(
                    cat, batch, batch_dir, rgba_paths, texconv, gpu_adapter, bc_quick
                )
            except BaseException as exc:
                record_error(exc)
                continue
            finally:
                shutil.rmtree(batch_dir, ignore_errors=True)

            with progress_lock:
                done_count += len(batch)
                dt = max(time.perf_counter() - t0, 1e-6)
                rate = done_count / dt
                eta = (total_textures - done_count) / rate
                print(
                    f"  Transcode BC7 [{cat}]: {done_count}/{total_textures} "
                    f"({done_count * 100.0 / total_textures:.1f}%) "
                    f"| {rate:.2f} tex/s | ETA {format_eta(eta)}",
                    flush=True,
                )

    prod_thread = threading.Thread(target=producer, name="cpu-decode-producer", daemon=True)
    cons_threads = [
        threading.Thread(target=consumer, name=f"gpu-bc7-consumer-{i}", daemon=True)
        for i in range(gpu_workers)
    ]
    prod_thread.start()
    for t in cons_threads:
        t.start()

    try:
        prod_thread.join()
        for t in cons_threads:
            t.join()
    except BaseException:
        stop_event.set()
        while not ready_q.empty():
            leftover = ready_q.get_nowait()
            if leftover is not None:
                shutil.rmtree(leftover[3], ignore_errors=True)
        raise

    if errors:
        raise errors[0]


def rewrite_gltf_uris(gltf: dict, out_gltf_path: Path, in_place: bool) -> int:
    rewritten = 0
    for img in gltf.get("images", []):
        uri = img.get("uri")
        if isinstance(uri, str) and uri.lower().endswith(".ktx2"):
            img["uri"] = uri[:-5] + ".dds"
            if "mimeType" in img:
                img["mimeType"] = "image/vnd-ms.dds"
            rewritten += 1

    if in_place:
        backup_path = out_gltf_path.with_name(out_gltf_path.name + ".ktx2.bak")
        if not backup_path.exists():
            shutil.copy2(out_gltf_path, backup_path)
            print(f"Backed up original glTF to: {backup_path}")

    tmp_gltf = out_gltf_path.with_name(out_gltf_path.name + f".tmp.{os.getpid()}")
    try:
        with tmp_gltf.open("w", encoding="utf-8", newline="\n") as fp:
            json.dump(gltf, fp, ensure_ascii=False, separators=(",", ":"))
        os.replace(tmp_gltf, out_gltf_path)
    except BaseException:
        tmp_gltf.unlink(missing_ok=True)
        raise
    return rewritten


def parse_args() -> argparse.Namespace:
    repo_root = Path(__file__).resolve().parent.parent
    default_texconv = repo_root / "MiniEngine" / "Tools" / "TextureTools" / "texconv.exe"

    parser = argparse.ArgumentParser(
        description="Convert Zorah/glTF KTX2 (Zstd BCn) textures to Nyx-compatible BC7 DX10 DDS files."
    )
    parser.add_argument("--gltf", type=Path, required=True, help="Path to source .gltf file.")
    parser.add_argument(
        "--output-gltf",
        type=Path,
        default=None,
        help="Path for rewritten .gltf file (default: <stem>.dds.gltf next to --gltf, unless --in-place).",
    )
    parser.add_argument(
        "--in-place",
        action="store_true",
        help="Rewrite --gltf in place (creates a one-time .ktx2.bak backup).",
    )
    parser.add_argument(
        "--skip-gltf-rewrite",
        action="store_true",
        help="Convert textures only without writing the rewritten .gltf file.",
    )
    parser.add_argument(
        "--texconv",
        type=Path,
        default=default_texconv,
        help=f"Path to DirectXTex texconv.exe (default: {default_texconv}).",
    )
    parser.add_argument(
        "--workers",
        type=int,
        default=min(16, max(4, os.cpu_count() or 8)),
        help="Parallel CPU worker threads for Zstd unpack and BC5/BC4 decode (default: min(16, cpu_count)).",
    )
    parser.add_argument(
        "--gpu-workers",
        type=int,
        default=2,
        help="Concurrent texconv GPU BC7 compression worker processes (default: 2).",
    )
    parser.add_argument(
        "--batch-size",
        type=int,
        default=8,
        help="Number of textures per texconv GPU -flist batch (default: 8).",
    )
    parser.add_argument(
        "--gpu",
        type=int,
        default=0,
        help="D3D11 GPU adapter index for texconv BC7 compression (default: 0).",
    )
    parser.add_argument("--nogpu", action="store_true", help="Disable GPU compression in texconv.")
    parser.add_argument(
        "--bc-quick",
        action="store_true",
        help="Pass `-bc q` to texconv for ~2x faster BC7 encoding (slightly lower quality).",
    )
    parser.add_argument(
        "--force",
        action="store_true",
        help="Reconvert even if a valid target .dds already exists.",
    )
    parser.add_argument(
        "--limit",
        type=int,
        default=0,
        help="Convert at most N textures (for testing). Implies --skip-gltf-rewrite unless --output-gltf is given.",
    )
    parser.add_argument(
        "--category",
        choices=("all", "direct", "normal", "mr", "specular"),
        default="all",
        help="Restrict conversion to a single category (for testing/partial runs).",
    )
    parser.add_argument("--dry-run", action="store_true", help="Inspect and report conversion plan only.")
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    gltf_path = args.gltf.resolve()
    if not gltf_path.is_file():
        print(f"Error: glTF not found: {gltf_path}", file=sys.stderr)
        return 1

    texconv_path = args.texconv.resolve()
    if not texconv_path.is_file():
        print(f"Error: texconv.exe not found: {texconv_path}", file=sys.stderr)
        return 1

    if args.in_place and args.output_gltf is not None:
        print("Error: --in-place and --output-gltf are mutually exclusive.", file=sys.stderr)
        return 1

    base_dir = gltf_path.parent
    print(f"Loading glTF: {gltf_path}")
    with gltf_path.open("r", encoding="utf-8") as fp:
        gltf = json.load(fp)

    image_slots = collect_gltf_image_slots(gltf)
    images = gltf.get("images", [])

    # Deduplicate by resolved source path and inspect KTX2 headers in parallel.
    unique_entries: dict[Path, set[str]] = {}
    for idx, img in enumerate(images):
        uri = img.get("uri")
        if not isinstance(uri, str) or not uri.lower().endswith(".ktx2"):
            continue
        rel = urllib.parse.unquote(uri)
        src_path = (base_dir / rel).resolve()
        unique_entries.setdefault(src_path, set()).update(image_slots.get(idx, set()))

    print(f"Found {len(unique_entries)} unique KTX2 textures referenced in glTF. Scanning headers...")

    def _inspect(item: tuple[Path, set[str]]) -> TextureTask:
        src_path, slots = item
        if not src_path.is_file():
            raise FileNotFoundError(f"Missing KTX2 file referenced by glTF: {src_path}")
        hdr = read_ktx2_header(src_path)
        category, expected_dxgi = classify_texture(src_path, slots, hdr)
        dst_path = src_path.with_suffix(".dds")
        return TextureTask(src_path, dst_path, category, expected_dxgi, hdr)

    all_tasks: list[TextureTask] = []
    with ThreadPoolExecutor(max_workers=args.workers) as pool:
        for task in pool.map(_inspect, unique_entries.items()):
            all_tasks.append(task)

    # Filter by category if requested
    cat_filter: dict[str, set[str]] = {
        "all": {"direct_srgb", "direct_linear", "normal_bc5", "mr_bc5", "specular_bc4", "occlusion_bc4"},
        "direct": {"direct_srgb", "direct_linear"},
        "normal": {"normal_bc5"},
        "mr": {"mr_bc5"},
        "specular": {"specular_bc4", "occlusion_bc4"},
    }
    selected = [t for t in all_tasks if t.category in cat_filter[args.category]]
    if args.limit > 0:
        selected = selected[: args.limit]

    # Check existing valid DDS files for resumability
    pending: list[TextureTask] = []
    skipped = 0
    if args.force:
        pending = selected
    else:
        def _needs_work(task: TextureTask) -> tuple[TextureTask, bool]:
            ok = is_valid_existing_dds(
                task.dst_path,
                task.header.width,
                task.header.height,
                task.header.level_count,
                task.expected_dxgi,
                bytes_per_block=16,
            )
            return task, not ok

        with ThreadPoolExecutor(max_workers=args.workers) as pool:
            for task, need in pool.map(_needs_work, selected):
                if need:
                    pending.append(task)
                else:
                    skipped += 1

    counts: dict[str, int] = {}
    est_bytes = 0
    for t in pending:
        counts[t.category] = counts.get(t.category, 0) + 1
        est_bytes += expected_bc_dds_size(t.header.width, t.header.height, t.header.level_count, 16)

    print(
        f"Plan: total_selected={len(selected)}, already_valid_skipped={skipped}, to_convert={len(pending)} "
        f"(~{est_bytes / (1024**3):.2f} GiB output)"
    )
    for cat, cnt in sorted(counts.items()):
        print(f"  {cat:16s}: {cnt}")

    if args.dry_run:
        return 0

    direct_tasks = [t for t in pending if t.category in ("direct_srgb", "direct_linear")]
    transcode_by_cat: dict[str, list[TextureTask]] = {}
    for t in pending:
        if t.category not in ("direct_srgb", "direct_linear"):
            transcode_by_cat.setdefault(t.category, []).append(t)

    t_start = time.perf_counter()
    run_direct_tasks(direct_tasks, workers=args.workers)

    # Keep temporary batch folder on the same volume as the asset for O(1) atomic os.replace()
    tmp_root = base_dir / f".tmp_ktx2_to_dds_{os.getpid()}"
    try:
        run_transcode_tasks(
            transcode_by_cat,
            tmp_root=tmp_root,
            texconv=texconv_path,
            cpu_workers=args.workers,
            gpu_workers=args.gpu_workers,
            batch_size=max(1, args.batch_size),
            gpu_adapter=None if args.nogpu else args.gpu,
            bc_quick=args.bc_quick,
        )
    finally:
        if tmp_root.exists():
            shutil.rmtree(tmp_root, ignore_errors=True)

    should_rewrite = not args.skip_gltf_rewrite and (args.limit == 0 or args.output_gltf is not None)
    if should_rewrite:
        if args.in_place:
            out_gltf = gltf_path
        elif args.output_gltf is not None:
            out_gltf = args.output_gltf.resolve()
        else:
            out_gltf = gltf_path.with_name(gltf_path.stem + ".dds.gltf")
        rewritten = rewrite_gltf_uris(gltf, out_gltf, in_place=args.in_place)
        print(f"\nRewrote {rewritten} image URIs -> {out_gltf}")

    total_dt = time.perf_counter() - t_start
    print(f"\nDone in {format_eta(total_dt)} ({total_dt:.1f}s).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
