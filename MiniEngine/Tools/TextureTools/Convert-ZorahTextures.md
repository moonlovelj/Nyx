# Zorah KTX2 → Nyx BC7 DDS Batch Converter

Dedicated converter for NVIDIA's [`zorah_textured_public.v1`](https://developer.download.nvidia.com/ProGraphics/nvpro-samples/zorah_textured_public.v1.7z) BCn + Zstd KTX2 export ([upstream scene index](https://github.com/nvpro-samples/vk_lod_clusters/blob/main/docs/scenes.md#zorah-demo-scene); **not** a generic KTX2 transcoder). All original `.ktx2`, `.gltf`, and mesh files stay untouched.

**Requirements**: Windows x64 · Python 3.11+ (stdlib only) · bundled `texconv.exe` · 7-Zip (for `-DownloadKtx`, or pass `-KtxExe`) · **~85.2 GiB** free disk for converted DDS alongside the `~78 GiB` source.

## Run

From the repository root (GPU BC7 encoding by default; safe to interrupt & resume):

```powershell
# Full conversion (~85.2 GiB in textures_dds/ + atomic publish of zorah_textured_public.v1.dds.gltf)
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\MiniEngine\Tools\TextureTools\Convert-ZorahTextures.ps1 -DownloadKtx

# Optional pre-flight checks (no .dds.gltf published):
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\MiniEngine\Tools\TextureTools\Convert-ZorahTextures.ps1 -DryRun
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\MiniEngine\Tools\TextureTools\Convert-ZorahTextures.ps1 -DownloadKtx -Sample
```

- `-DownloadKtx` fetches official Khronos KTX-Software v4.4.2 (~6.1 MiB), verifies its SHA-256 hash, and extracts `bin\*` locally into `.tools\ktx-4.4.2\` without modifying `PATH` or the registry.
- Re-runs reuse verified `.dds` outputs and preserve `zorah_textured_public.v1.dds.gltf`'s mtime when unchanged (avoiding unnecessary `.mini` rebuilds). See **[Usage Guide](../../../docs/Usage.md#preparing-nvidia-zorah-scenes)** to launch.

## Conversion Rules

| Suffix | Source KTX2 | Output DX10 DDS | Processing |
| --- | --- | --- | --- |
| `_BaseColor`, `_Emissive` | BC7 sRGB | `BC7_UNORM_SRGB` | Zero-recompression raw BC7 repack across all mips |
| `_Normal` | BC5 UNORM (XY) | `BC7_UNORM` (XYZ) | Expand RGBA8 → reconstruct +Z → clamp B `>= 128` → encode BC7 |
| `_MetallicRoughness` | BC5 (`R=Rough, G=Metal`) | `BC7_UNORM` | Expand RGBA8 → swizzle `(1, R, G, 1)` (`G=Rough, B=Metal`) → encode BC7 |
| `_Specular` | BC4 (`R=Spec`) | `BC7_UNORM` | Expand RGBA8 → swizzle `(1, 1, 1, R)` (alpha convention) → encode BC7 |

- **Two-step RGBA8 expansion**: Prevents `texconv` from truncating swizzled/reconstructed channels on `R8`/`RG8` intermediates.
- **BC5 normal equator clamp**: Clamps reconstructed RGBA8 blue bytes to `[128, 255]` so BC5 quantization overshoot (`x² + y² > 1`) never writes `0` (backward normal).

## Options

| Flag | Description |
| --- | --- |
| `-DownloadKtx` | Fetch & verify portable Khronos `ktx.exe` v4.4.2 via 7-Zip |
| `-DryRun` | Read-only KTX2 header/URI validation and disk size estimate (no `ktx.exe` needed) |
| `-Sample` | Convert only the smallest texture per kind (up to 5) without publishing `.dds.gltf` |
| `-Force` / `-Cpu` | Rebuild converter-owned `.dds` outputs / disable GPU BC7 encoding (`-nogpu`) |
| `-AssetDirectory` · `-Gltf` · `-OutputDirectory` · `-OutputGltf` | Override scene folder, input/output `.gltf`, or output subfolder (`textures_dds`) |
| `-KtxExe` · `-TexconvExe` | Override tool binary paths |
