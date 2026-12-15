#!/usr/bin/env python3
"""Convert Zorah's BCn/Zstd KTX2 assets with Khronos ktx and Microsoft texconv.

No third-party Python packages. See Convert-ZorahTextures.md for usage and scope.
The script packages raw BC blocks in a DDS header; it implements no image codec.
"""

from __future__ import annotations

import argparse
from collections import Counter
from contextlib import contextmanager
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from urllib.parse import unquote, urlsplit


HERE = Path(__file__).resolve().parent
DEFAULT_ASSET = HERE.parents[1] / "SceneViewer/Assets/zorah_textured_public.v1"
KTX_MAGIC = b"\xabKTX 20\xbb\r\n\x1a\n"
OWNER = "Nyx Zorah DDS converter"
RECIPE_VERSION = 3
MARKER_NAME = ".zorah-conversion.json"
# kind: (KTX VkFormat, intermediate DXGI_FORMAT, bytes per BC block)
FORMATS = {
    "BaseColor": (146, 99, 16),  # BC7_UNORM_SRGB
    "Emissive": (146, 99, 16),
    "Normal": (141, 83, 16),     # BC5_UNORM
    "MetallicRoughness": (141, 83, 16),
    "Specular": (139, 80, 8),    # BC4_UNORM
}
SUFFIX = re.compile(r"_(BaseColor|Emissive|Normal|MetallicRoughness|Specular)(?:\.\d+)?\.ktx2$", re.I)


def fail(message: str):
    raise ValueError(message)


def read_json(path: Path):
    with path.open(encoding="utf-8-sig") as stream:
        return json.load(stream)


def atomic_bytes(path: Path, data: bytes):
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, name = tempfile.mkstemp(prefix=".zorah-", suffix=".tmp", dir=path.parent)
    try:
        with os.fdopen(fd, "wb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(name, path)
    finally:
        Path(name).unlink(missing_ok=True)


def atomic_json(path: Path, value):
    atomic_bytes(path, (json.dumps(value, ensure_ascii=False, indent=2) + "\n").encode("utf-8"))


def digest(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def file_stamp(path: Path) -> dict:
    stat = path.stat()
    return {"size": stat.st_size, "mtime_ns": stat.st_mtime_ns}


def block_size(width: int, height: int, level: int, block_bytes: int) -> int:
    return ((max(1, width >> level) + 3) // 4) * ((max(1, height >> level) + 3) // 4) * block_bytes


@dataclass(frozen=True)
class Texture:
    source: Path
    relative: Path
    kind: str
    width: int
    height: int
    levels: int
    stamp: dict

    @property
    def raw_dxgi(self):
        return FORMATS[self.kind][1]

    @property
    def final_dxgi(self):
        return 99 if self.kind in ("BaseColor", "Emissive") else 98

    @property
    def raw_bytes(self):
        return sum(block_size(self.width, self.height, level, FORMATS[self.kind][2]) for level in range(self.levels))

    @property
    def output_bytes(self):
        return 148 + sum(block_size(self.width, self.height, level, 16) for level in range(self.levels))

    @property
    def output_relative(self):
        return self.relative.with_suffix(".dds")


def inspect_texture(source: Path, texture_root: Path) -> Texture:
    match = SUFFIX.search(source.name)
    if not match:
        fail(f"Unknown texture suffix (no channel layout can be inferred): {source}")
    kind = next(name for name in FORMATS if name.lower() == match[1].lower())
    if not source.resolve().is_relative_to(texture_root):
        fail(f"Texture escapes the source texture directory: {source}")
    stamp = file_stamp(source)
    with source.open("rb") as stream:
        header = stream.read(80)
        if len(header) != 80 or header[:12] != KTX_MAGIC:
            fail(f"Not a KTX2 file: {source}")
        values = struct.unpack("<13I2Q", header[12:])
        vk, type_size, width, height, depth, layers, faces, levels, compression = values[:9]
        dfd_offset, dfd_length, kvd_offset, kvd_length, sgd_offset, sgd_length = values[9:]
        if vk != FORMATS[kind][0] or type_size != 1 or compression not in (0, 2):
            fail(f"{source.name}: expected {kind} BCn with Zstd/no supercompression, got VkFormat={vk}, scheme={compression}")
        if depth != 0 or layers != 0 or faces != 1:
            fail(f"Only non-array 2D textures are supported: {source}")
        if not (4 <= width <= 16384 and 4 <= height <= 16384 and width % 4 == height % 4 == 0):
            fail(f"Unsupported Direct3D BC texture dimensions {width}x{height}: {source}")
        if levels != max(width, height).bit_length():
            fail(f"A complete mip chain is required: {source}")
        for level in range(levels):
            entry = stream.read(24)
            if len(entry) != 24:
                fail(f"Truncated level index: {source}")
            offset, length, uncompressed = struct.unpack("<3Q", entry)
            expected = block_size(width, height, level, FORMATS[kind][2])
            if uncompressed != expected or not length or offset < 80 + 24 * levels or offset + length > stamp["size"]:
                fail(f"Invalid mip {level} size/offset: {source}")
        if not (28 <= dfd_length <= 65536 and dfd_offset + dfd_length <= stamp["size"]):
            fail(f"Invalid data format descriptor: {source}")
        stream.seek(dfd_offset)
        dfd = stream.read(dfd_length)
        expected_transfer = 2 if kind in ("BaseColor", "Emissive") else 1
        if dfd[14] != expected_transfer or dfd[15] & 1:
            fail(f"Unexpected color transfer function or premultiplied alpha: {source}")
        if kvd_length > 1024 * 1024 or kvd_offset + kvd_length > stamp["size"] or sgd_length:
            fail(f"Unsupported/invalid metadata: {source}")
        stream.seek(kvd_offset)
        metadata = stream.read(kvd_length)
        cursor = 0
        while cursor < len(metadata):
            if cursor + 4 > len(metadata):
                fail(f"Truncated key/value data: {source}")
            size = struct.unpack_from("<I", metadata, cursor)[0]
            cursor += 4
            item = metadata[cursor:cursor + size]
            if len(item) != size or b"\0" not in item:
                fail(f"Invalid key/value data: {source}")
            key, value = item.split(b"\0", 1)
            value = value.rstrip(b"\0")
            if key == b"KTXorientation" and value != b"rd":
                fail(f"Unsupported texture orientation {value!r}: {source}")
            expected_swizzle = {"MetallicRoughness": b"1rg1", "Specular": b"111r"}.get(kind, b"rgba")
            if key == b"KTXswizzle" and value not in (b"rgba", expected_swizzle):
                fail(f"Unsupported KTX channel swizzle {value!r}: {source}")
            cursor += (size + 3) & ~3
    return Texture(source, source.relative_to(texture_root), kind, width, height, levels, stamp)


def dds_header(texture: Texture) -> bytes:
    # Microsoft DDS_HEADER (124 bytes), followed by DDS_HEADER_DXT10 (20 bytes).
    flags = 0x1007 | 0x80000 | 0x20000
    caps = 0x1000 | 0x8 | 0x400000
    fields = [124, flags, texture.height, texture.width,
              block_size(texture.width, texture.height, 0, FORMATS[texture.kind][2]), 0, texture.levels]
    fields += [0] * 11
    fields += [32, 4, int.from_bytes(b"DX10", "little"), 0, 0, 0, 0, 0]
    fields += [caps, 0, 0, 0, 0]
    return b"DDS " + struct.pack("<31I", *fields) + struct.pack("<5I", texture.raw_dxgi, 3, 0, 1, 0)


def check_dds(path: Path, texture: Texture):
    with path.open("rb") as stream:
        header = stream.read(148)
    if len(header) != 148 or header[:4] != b"DDS " or header[84:88] != b"DX10":
        fail(f"Invalid DX10 DDS: {path}")
    size, flags, height, width = struct.unpack_from("<4I", header, 4)
    levels = struct.unpack_from("<I", header, 28)[0]
    dxgi, dimension, misc, array_size, alpha = struct.unpack_from("<5I", header, 128)
    if (size, width, height, levels, dxgi, dimension, misc, array_size) != (
            124, texture.width, texture.height, texture.levels, texture.final_dxgi, 3, 0, 1):
        fail(f"DDS dimensions/mips/format do not match the conversion plan: {path}")
    if path.stat().st_size != texture.output_bytes:
        fail(f"DDS has an incomplete or unexpected payload: {path}")


def run_tool(arguments, log=None) -> str:
    command = [str(arg) for arg in arguments]
    result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, encoding="utf-8", errors="replace",
                            creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0)
    if log is not None:
        log.write(f"\n$ {subprocess.list2cmdline(command)}\n{result.stdout}\nexit={result.returncode}\n")
        log.flush()
    if result.returncode:
        fail(f"Tool failed ({result.returncode}): {subprocess.list2cmdline(command)}\n{result.stdout[-6000:]}")
    return result.stdout.strip()


def locate_tool(explicit: str | None, name: str, candidates: list[Path]) -> Path:
    if explicit:
        candidates = [Path(explicit)]
    else:
        found = shutil.which(name)
        if found:
            candidates.insert(0, Path(found))
    for candidate in candidates:
        if candidate.is_file():
            return candidate.resolve()
    fail(f"Cannot find {name}. Use --{name.removesuffix('.exe')} PATH; for KTX run Convert-ZorahTextures.ps1 -DownloadKtx.")


def cache_record(texture: Texture, recipe: dict) -> dict:
    return {"source": texture.source.as_posix(), "source_stamp": texture.stamp,
            "kind": texture.kind, "recipe": recipe}


def cache_path(destination: Path) -> Path:
    return destination.with_suffix(".dds.zorah.json")


def cached(texture: Texture, destination: Path, recipe: dict) -> bool:
    try:
        record = read_json(cache_path(destination))
        if any(record.get(key) != value for key, value in cache_record(texture, recipe).items()):
            return False
        if record.get("output_stamp") != file_stamp(destination):
            return False
        check_dds(destination, texture)
        return True
    except (OSError, ValueError, TypeError, AttributeError):
        return False


def clamp_normal_z(path: Path):
    """Guard texconv's sqrt(1-x*x-y*y) against BC5 quantization overshoot.

    texconv stores a negative sqrt as zero in RGBA8. A BC5 tangent normal uses
    the positive Z hemisphere, whose encoded blue range is [128,255]. Clamping
    the expanded blue bytes implements the missing saturation at the equator.
    This touches only texconv's generated RGBA DDS, never source pixels/files.
    """
    table = bytes(max(128, value) for value in range(256))
    with path.open("r+b") as stream:
        header = stream.read(148)
        if len(header) != 148 or header[:4] != b"DDS " or header[84:88] != b"DX10" or struct.unpack_from("<I", header, 128)[0] != 28:
            fail(f"Expected RGBA8 DDS before normal saturation: {path}")
        while True:
            offset = stream.tell()
            block = bytearray(stream.read(4 * 1024 * 1024))
            if not block:
                break
            if len(block) % 4:
                fail(f"Truncated RGBA8 pixels: {path}")
            blue = block[2::4]
            saturated = blue.translate(table)
            if blue != saturated:
                block[2::4] = saturated
                stream.seek(offset)
                stream.write(block)


def convert_one(texture: Texture, output: Path, ktx: Path, texconv: Path, recipe: dict, log):
    destination = output / texture.output_relative
    destination.parent.mkdir(parents=True, exist_ok=True)
    # Owned temporary directory is on the output volume, so publication is atomic.
    with tempfile.TemporaryDirectory(prefix=".zorah-work-", dir=output) as temporary:
        work = Path(temporary).resolve()
        if not work.is_relative_to(output) or work == output:
            fail("Temporary directory escaped the output directory")
        raw = work / "raw"
        run_tool([ktx, "extract", "--raw", "--level", "all", texture.source, raw], log)
        intermediate = work / "texture.dds"
        with intermediate.open("wb") as target:
            target.write(dds_header(texture))
            for level in range(texture.levels):
                source = raw / f"output_level{level}.raw"
                expected = block_size(texture.width, texture.height, level, FORMATS[texture.kind][2])
                if source.stat().st_size != expected:
                    fail(f"KTX extraction produced an incorrect mip size: {source}")
                with source.open("rb") as stream:
                    shutil.copyfileobj(stream, target)
        result = intermediate
        if texture.kind not in ("BaseColor", "Emissive"):
            # Older texconv (including the bundled 2025.7 build) runs transforms
            # on its decompressor's R8/RG8 intermediate and silently discards new
            # channels. Expand to RGBA in a separate invocation BEFORE swizzling
            # or reconstructing Z. Keep every authored mip, without gamma changes.
            expanded = work / "expanded"
            expanded.mkdir()
            run_tool([texconv, "-nologo", "-dx10", "-f", "R8G8B8A8_UNORM", "-m", str(texture.levels),
                      "-o", expanded, intermediate], log)
            intermediate = expanded / intermediate.name
            if texture.kind == "Normal":
                reconstructed = work / "reconstructed"
                reconstructed.mkdir()
                run_tool([texconv, "-nologo", "-dx10", "--reconstruct-z", "-f", "R8G8B8A8_UNORM",
                          "-m", str(texture.levels), "-o", reconstructed, intermediate], log)
                intermediate = reconstructed / intermediate.name
                clamp_normal_z(intermediate)
            processed = work / "processed"
            processed.mkdir()
            operations = {
                "Normal": [],
                "MetallicRoughness": ["--swizzle", "1rg1"],
                # KHR_materials_specular stores its scalar in alpha, not red.
                "Specular": ["--swizzle", "111r"],
            }
            command = [texconv, "-nologo", "-dx10", "-f", "BC7_UNORM", "-m", str(texture.levels),
                       "-sepalpha", "-o", processed, *operations[texture.kind]]
            if recipe["cpu"]:
                command.append("-nogpu")
            command.append(intermediate)
            run_tool(command, log)
            result = processed / intermediate.name
        check_dds(result, texture)
        if file_stamp(texture.source) != texture.stamp:
            fail(f"Source changed during conversion; rerun after editing is finished: {texture.source}")
        os.replace(result, destination)
        record = cache_record(texture, recipe)
        record["output_stamp"] = file_stamp(destination)
        atomic_json(cache_path(destination), record)


def local_uri(uri: str, parent: Path) -> Path:
    parsed = urlsplit(uri)
    if parsed.scheme or parsed.netloc or parsed.query or parsed.fragment:
        fail(f"Expected a local image URI, got: {uri}")
    return (parent / unquote(parsed.path)).resolve()


def rewrite_gltf(document: dict, gltf: Path, textures: list[Texture], output: Path) -> int:
    lookup = {texture.source.resolve(): texture for texture in textures}
    count = 0
    for image in document.get("images", []):
        uri = image.get("uri", "")
        is_ktx = urlsplit(uri).path.lower().endswith(".ktx2")
        if not is_ktx:
            if image.get("mimeType") == "image/ktx2":
                fail("Embedded/non-file KTX2 images are not supported")
            continue
        source = local_uri(uri, gltf.parent)
        if source not in lookup:
            fail(f"glTF references a missing or out-of-scope KTX2: {uri}")
        destination = output / lookup[source].output_relative
        # Nyx consumes filesystem paths directly; retain filename spelling and UDIM suffixes.
        image["uri"] = destination.relative_to(gltf.parent).as_posix()
        image.pop("mimeType", None)
        count += 1
    if not count:
        fail("The glTF contains no external KTX2 image references")
    return count


@contextmanager
def output_lock(output: Path):
    with (output / ".conversion.lock").open("a+b") as lock:
        if lock.tell() == 0:
            lock.write(b"0")
            lock.flush()
        lock.seek(0)
        if os.name == "nt":
            import msvcrt
            msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl
            fcntl.flock(lock.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        try:
            yield
        finally:
            lock.seek(0)
            if os.name == "nt":
                msvcrt.locking(lock.fileno(), msvcrt.LK_UNLCK, 1)
            else:
                fcntl.flock(lock.fileno(), fcntl.LOCK_UN)


def check_owner(output: Path, gltf: Path, output_gltf: Path) -> dict:
    identity = {"owner": OWNER, "source_gltf": gltf.as_posix(), "output_gltf": output_gltf.as_posix()}
    marker = output / MARKER_NAME
    if marker.exists():
        state = read_json(marker)
        if any(state.get(key) != value for key, value in identity.items()):
            fail(f"Output directory belongs to another conversion: {output}")
        return state
    if output.exists() and any(path.name != ".conversion.lock" for path in output.iterdir()):
        fail(f"Refusing to use a nonempty output directory without a converter marker: {output}")
    if output_gltf.exists():
        fail(f"Refusing to overwrite an existing glTF not created by this converter: {output_gltf}")
    return identity


@contextmanager
def conversion_session(output: Path, gltf: Path, output_gltf: Path):
    output.mkdir(parents=True, exist_ok=True)
    with output_lock(output):
        state = check_owner(output, gltf, output_gltf)
        if not (output / MARKER_NAME).exists():
            atomic_json(output / MARKER_NAME, state)
        with (output / "conversion.log").open("a", encoding="utf-8") as log:
            yield log


def publish_gltf(output_gltf: Path, document: dict, output: Path, state: dict):
    data = (json.dumps(document, ensure_ascii=False, indent=2) + "\n").encode("utf-8")
    new_hash = hashlib.sha256(data).hexdigest()
    if output_gltf.exists():
        old_hash = digest(output_gltf)
        if old_hash not in (new_hash, state.get("gltf_sha256"), state.get("pending_gltf_sha256")):
            fail(f"Generated glTF was edited externally; preserving it: {output_gltf}")
        if old_hash == new_hash:
            state["gltf_sha256"] = new_hash
            state.pop("pending_gltf_sha256", None)
            atomic_json(output / MARKER_NAME, state)
            return  # Preserve its mtime, avoiding an unnecessary .mini geometry rebuild.
    state["pending_gltf_sha256"] = new_hash
    atomic_json(output / MARKER_NAME, state)
    atomic_bytes(output_gltf, data)
    state["gltf_sha256"] = new_hash
    state.pop("pending_gltf_sha256", None)
    atomic_json(output / MARKER_NAME, state)


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--asset-dir", type=Path, default=DEFAULT_ASSET)
    parser.add_argument("--gltf", help="Source .gltf filename in asset-dir (defaults to asset-dir name + .gltf)")
    parser.add_argument("--output-dir", default="textures_dds", help="New texture directory relative to asset-dir")
    parser.add_argument("--output-gltf", help="New .gltf filename in asset-dir (defaults to <source>.dds.gltf)")
    parser.add_argument("--ktx", help="Path to Khronos ktx.exe (4.4.2 tested)")
    parser.add_argument("--texconv", help="Path to Microsoft texconv.exe")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--dry-run", action="store_true", help="Read-only inventory, validation and size estimate; no tools required")
    mode.add_argument("--sample", action="store_true", help="Convert the smallest texture of each kind; never publish a glTF")
    parser.add_argument("--force", action="store_true", help="Rebuild converter-owned DDS outputs instead of resuming")
    parser.add_argument("--cpu", action="store_true", help="Disable GPU BC7 compression in texconv")
    args = parser.parse_args(argv)
    asset = args.asset_dir.resolve(strict=True)
    gltf = (asset / (args.gltf or (asset.name + ".gltf"))).resolve(strict=True)
    source_stamp = file_stamp(gltf)
    texture_root = (asset / "textures").resolve(strict=True)
    output = (asset / args.output_dir).resolve()
    output_gltf = (asset / (args.output_gltf or (gltf.stem + ".dds.gltf"))).resolve()
    if gltf.parent != asset or output_gltf.parent != asset or output_gltf.suffix.lower() != ".gltf" or output_gltf == gltf:
        fail("Input and output glTF must be different .gltf files directly inside asset-dir")
    if not output.is_relative_to(asset) or output == asset or output.is_relative_to(texture_root) or texture_root.is_relative_to(output):
        fail("Output directory must be inside asset-dir and separate from the original textures directory")
    textures = [inspect_texture(path, texture_root) for path in sorted(texture_root.rglob("*"))
                if path.is_file() and path.suffix.lower() == ".ktx2"]
    if not textures:
        fail(f"No KTX2 textures found in {texture_root}")
    destinations = [str(texture.output_relative).casefold() for texture in textures]
    if len(set(destinations)) != len(destinations):
        fail("Two source textures map to the same DDS filename")
    document = read_json(gltf)
    reference_count = rewrite_gltf(document, gltf, textures, output)
    state = check_owner(output, gltf, output_gltf)
    total_bytes = sum(texture.output_bytes for texture in textures)
    counts = Counter(texture.kind for texture in textures)
    print(f"Source: {gltf}\nTextures: {len(textures)}; glTF KTX2 image references: {reference_count}", flush=True)
    print("Kinds: " + ", ".join(f"{kind}={counts[kind]}" for kind in FORMATS), flush=True)
    print(f"DDS payload estimate: {total_bytes / 2**30:.2f} GiB (all original mip levels).\nOutput: {output}\nNew glTF: {output_gltf}", flush=True)
    if args.dry_run:
        print(f"Free space: {shutil.disk_usage(asset).free / 2**30:.2f} GiB. Dry run: no files changed.")
        return 0
    ktx = locate_tool(args.ktx, "ktx.exe", [HERE / ".tools/ktx-4.4.2/bin/ktx.exe",
                                         Path(os.environ.get("ProgramFiles", "C:/Program Files")) / "KTX-Software/bin/ktx.exe"])
    texconv = locate_tool(args.texconv, "texconv.exe", [HERE / "texconv.exe"])
    versions = {"ktx": run_tool([ktx, "--version"]), "texconv": run_tool([texconv, "--version"])}
    print("Tools: " + "; ".join(versions.values()), flush=True)
    recipe = {"version": RECIPE_VERSION, "ktx_sha256": digest(ktx), "texconv_sha256": digest(texconv), "cpu": args.cpu}
    selected = textures
    if args.sample:
        selected = [min((item for item in textures if item.kind == kind), key=lambda item: item.raw_bytes)
                    for kind in FORMATS if counts[kind]]
    pending = [item for item in selected if args.force or not cached(item, output / item.output_relative, recipe)]
    # Conservative: count rebuilt files in full plus workspace and 1 GiB headroom.
    def scratch_bytes(item):
        rgba = 0 if item.kind in ("BaseColor", "Emissive") else sum(
            max(1, item.width >> level) * max(1, item.height >> level) * 4 for level in range(item.levels))
        return item.raw_bytes * 2 + item.output_bytes + rgba * (2 if item.kind == "Normal" else 1)

    scratch = max((scratch_bytes(item) for item in pending), default=0)
    needed = sum(item.output_bytes for item in pending) + scratch + (2**30 if pending else 0)
    if shutil.disk_usage(asset).free < needed:
        fail(f"Not enough free space: need about {needed / 2**30:.2f} GiB for pending outputs/workspace; originals are retained")
    with conversion_session(output, gltf, output_gltf) as log:
        log.write(f"\n=== {time.strftime('%Y-%m-%d %H:%M:%S')} {json.dumps(versions)} ===\n")
        start = time.monotonic()
        completed = 0
        for index, texture in enumerate(selected, 1):
            destination = output / texture.output_relative
            if not args.force and cached(texture, destination, recipe):
                print(f"[{index}/{len(selected)}] cached {texture.relative}", flush=True)
                continue
            print(f"[{index}/{len(selected)}] converting {texture.relative}", flush=True)
            convert_one(texture, output, ktx, texconv, recipe, log)
            completed += 1
        if args.sample:
            print("Sample completed. No glTF published; rerun without --sample for the full conversion.", flush=True)
        else:
            for texture in textures:
                if file_stamp(texture.source) != texture.stamp or not cached(texture, output / texture.output_relative, recipe):
                    fail(f"Final validation failed: {texture.source}")
            if file_stamp(gltf) != source_stamp:
                fail("Source glTF changed during conversion; rerun to regenerate its DDS references")
            # Reload ownership under the lock; another completed run may have published the glTF.
            state = check_owner(output, gltf, output_gltf)
            publish_gltf(output_gltf, document, output, state)
            print(f"Ready: {output_gltf}", flush=True)
        print(f"Converted {completed}; reused {len(selected) - completed}; elapsed {time.monotonic() - start:.1f}s. Originals preserved.", flush=True)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt:
        print("\nInterrupted. Completed DDS files can be reused by rerunning the same command.", file=sys.stderr)
        raise SystemExit(130)
    except (OSError, ValueError, KeyError, TypeError, struct.error) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        raise SystemExit(1)
