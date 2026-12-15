# Build, Run & Usage Guide

[← Back to README](../README.md) · [Architecture & Technical Reference](Architecture.md)

## Requirements

| Category | Requirement |
| --- | --- |
| **OS & Toolchain** | Windows 10/11 (x64) · Visual Studio 2022 (*Desktop development with C++*) · NuGet · Git & Git LFS |
| **GPU (Required)** | DX12 GPU + driver with **Mesh Shaders**, **SM 6.6**, and **64-bit typed texture atomics** (`RWTexture2D<uint64_t>`) |
| **GPU (Optional)** | **Hardware VT**: Tiled Resources Tier 2 + Sampler Feedback Tier 0.9 · **DLAA/DLSS**: NVIDIA RTX GPU (both fall back automatically) |
| **Large Scenes (Zorah)** | 16 GB+ VRAM · 32–48 GB RAM (first-time cache build) · NVMe SSD (see disk sizes below) |

> Slang and DXC are bundled under `MiniEngine/ThirdParty`. Once submodules and `Packages/` are present, builds run offline.

---

## Clone & Build

```powershell
git lfs install
git clone --recurse-submodules https://github.com/moonlovelj/Nyx.git
cd Nyx
```

Missing submodules or LFS files after a plain clone?

```powershell
git submodule update --init --recursive
git -C MiniEngine/SceneViewer/Assets/bistro-metalrough lfs pull
```

- **Visual Studio**: Open `Nyx.sln`, select **`Release | Windows`** (x64), and build **`SceneViewer`** (NuGet restores automatically).
- **CLI (MSBuild)**: Restore `packages.config` once, then build (solution platform **`Windows`** maps to project platform `x64`):

```powershell
nuget restore Nyx.sln
msbuild Nyx.sln /t:SceneViewer /p:Configuration=Release /p:Platform=Windows /m

# Optional: build without the NVIDIA DLSS SDK submodule
msbuild Nyx.sln /t:SceneViewer /p:Configuration=Release /p:Platform=Windows /p:NyxEnableDlss=false /m
```

Outputs and runtime DLLs (Slang, DXC, Agility SDK, DLSS) are copied to `MiniEngine\Build\x64\Release\Output\SceneViewer\`.

---

## Preparing NVIDIA Zorah Scenes

Place external scenes under `MiniEngine\SceneViewer\Assets\` (git-ignored; also auto-listed in `Application / GLTF`).

| Variant | Direct Archive | Unique / Instanced Tris | Textures | Disk Space |
| --- | --- | ---: | ---: | --- |
| **Untextured (v2)** | [`zorah_main_public.v2.gltf.7z`](https://developer.download.nvidia.com/ProGraphics/nvpro-samples/zorah_main_public.v2.gltf.7z) | **1.63B** / **18.94B** | 0 | `~36 GiB` (`9.3` src + `25.9` `.mini`) |
| **Textured (v1)** | [`zorah_textured_public.v1.7z`](https://developer.download.nvidia.com/ProGraphics/nvpro-samples/zorah_textured_public.v1.7z) | **3.31B** / **18.93B** | 4,418 | `~300–350 GB` peak (`78` src + `85` DDS + `131` caches) |

> Archive URLs originate from NVIDIA's [`vk_lod_clusters` Zorah Demo Scene page](https://github.com/nvpro-samples/vk_lod_clusters/blob/main/docs/scenes.md#zorah-demo-scene) — check that upstream page if NVIDIA rotates direct `.7z` links.

### 1. Zorah Untextured (Ready Out of the Box)

```powershell
7z x zorah_main_public.v2.gltf.7z -oMiniEngine\SceneViewer\Assets\
.\MiniEngine\Build\x64\Release\Output\SceneViewer\SceneViewer.exe -model Assets\zorah_main_public.v2.gltf\zorah_main_public.v2.gltf
```

### 2. Zorah Textured (One-Time KTX2 → BC7 DDS Conversion)

Zorah Textured ships Zstd-compressed KTX2 textures (BC5 normals & `R=Roughness, G=Metallic` BC5). Convert once with Python 3.11+ and 7-Zip:

```powershell
# 1. Extract to MiniEngine\SceneViewer\Assets\zorah_textured_public.v1\
7z x zorah_textured_public.v1.7z -oMiniEngine\SceneViewer\Assets\

# 2. Convert KTX2 -> DX10 BC7 DDS (~85.2 GiB in textures_dds/) & emit zorah_textured_public.v1.dds.gltf (resumable)
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\MiniEngine\Tools\TextureTools\Convert-ZorahTextures.ps1 -DownloadKtx

# 3. Launch (first load builds .mini and losslessly repacks BC7 into .nyxvt)
.\MiniEngine\Build\x64\Release\Output\SceneViewer\SceneViewer.exe -model Assets\zorah_textured_public.v1\zorah_textured_public.v1.dds.gltf
```

→ Details (`-DryRun`, `-Sample`, channel swizzles, resume): **[Convert-ZorahTextures.md](../MiniEngine/Tools/TextureTools/Convert-ZorahTextures.md)**

---

## Command-Line Reference

`SceneViewer.exe` automatically sets its resource root (`MiniEngine\SceneViewer\` in source builds, or archive root in releases) as the working directory. Pass `-model` as `Assets\...` or an absolute path.

```powershell
# Default (bunny.gltf x10,000) / Bistro / custom instances / force rebuild
.\MiniEngine\Build\x64\Release\Output\SceneViewer\SceneViewer.exe
.\MiniEngine\Build\x64\Release\Output\SceneViewer\SceneViewer.exe -model Assets\bistro-metalrough\bistro_metalrough.gltf
.\MiniEngine\Build\x64\Release\Output\SceneViewer\SceneViewer.exe -model Assets\bunny\bunny.gltf -instances 10000 -rebuild 1
```

| Argument | Description |
| --- | --- |
| `-model <path>` | `.gltf` / `.glb` path (`Assets/...` or absolute) |
| `-instances <N>` | Model-level instance count (`1..1000000`, default `1`) |
| `-rebuild <0\|1>` | Force rebuild `.mini` and `.nyxvt` caches |
| `-vt <0\|1>` | Toggle hardware virtual texturing (default `1` if supported) |
| `-textureMaxSize <N>` | Max texture size for resident / VT-fallback textures (`0` = original) |
| `-dumpGpuMem <path.json>` | Auto-dump a D3D12MA VRAM snapshot JSON after startup |

---

## Controls & Runtime UI

| Input | Action |
| --- | --- |
| `W A S D` / `Q E` · Mouse | Fly & look |
| Mouse Wheel / `Left Shift` | Adjust fly speed / toggle `0.1x` fine movement |
| `Backspace` / Hold `Alt` | Toggle `Engine Tuning` UI / show cursor to interact |
| `Esc` | Exit |

| Menu Path | Purpose |
| --- | --- |
| `Visualize / View Mode` | `Lit`, `MeshletLOD`, `MeshletID`, `MeshletTriangle`, `MeshID`, `InstanceID`, `MaterialID`, `VSMPageState`, `VSMClipmapLevel`, `VSMDynamicInvalidation` |
| `Display Streaming Stats` | Toggle live VRAM & VG/VT streaming HUD (on by default) |
| `Application / GLTF` · `IBL` | Hot-switch scenes in `Assets/`, HDRIs in `Textures/HDRIs/`, or `Pause Animations` |
| `Graphics / AA` | `DLSS` (Quality default), `DLAA`, `TAA`, `Off`, plus diagnostics (disable when profiling) |
| `Graphics / HDR` · `Display` | `GT7` (`ICtCp`/`Jzazbz`) or `PBR Neutral`, auto-exposure, HDR10 nits, resolution (**Monitor Native** default) |
| `Camera` | `Lock Camera` (pixel-locked captures) · `Use glTF Camera` |
| `Viewer / Lighting` | Sun intensity (lux), color temperature (K), direction, angular size, VSM toggle/invalidate |

---

## Repository Layout

```text
Nyx/
├── Nyx.sln                   # Root solution (Core, Model, SceneViewer, Tests)
├── MiniEngine/
│   ├── Core/                 # DX12 RHI, D3D12MA, NyxVtContainer, Slang/DXC, XeGTAO, DLSS/TAA, GT7 HDR
│   ├── Model/
│   │   ├── AssetBuild/       # glTF import, meshlet/LOD DAG builder, .mini & .nyxvt compilers
│   │   ├── VirtualGeometry/  # 256 KiB LZ4 streaming, GPU relocation & sparse-chunk draining
│   │   ├── VirtualTexture/   # Tiled resources, sampler feedback, two-frame CopyTiles compaction
│   │   ├── VSM/              # Directional VSM clipmaps, GPU LRU cache, streaming refresh
│   │   ├── Scene/            # Renderer, ModelLoader, instancing, IBL
│   │   ├── Shared/           # C++/Slang shared structs, COMPRESSED1 & attribute codecs
│   │   └── Shaders/          # Runtime-compiled Slang SM 6.6 shaders
│   ├── SceneViewer/          # Interactive viewer, Assets/ & Textures/HDRIs/
│   ├── Tests/                # Unit & subsystem tests
│   ├── ThirdParty/           # Slang, DXC, D3D12MA, DLSS, meshoptimizer, lz4, cgltf, imgui
│   └── Tools/                # Zorah KTX2->DDS converter, GpuMemDumpVis, Mitsuba validation
├── Scripts/                  # Release packaging, glTF triangle counter & SDK update scripts
└── docs/                     # Architecture & usage documentation
```
