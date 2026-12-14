# Build, Run & Usage Guide

[← Back to README](../README.md) · [Architecture & Technical Reference](Architecture.md)

## System Requirements

- **OS**: Windows 10 / 11 (x64)
- **Toolchain**: Visual Studio 2022 (*Desktop development with C++* workload), NuGet package restore, Git & Git LFS
- **GPU (Required)**: DirectX 12 GPU and driver supporting **Mesh Shaders**, **Shader Model 6.6**, and **64-bit integer atomics on typed textures**
- **GPU (Optional)**:
  - **Hardware Virtual Texturing**: D3D12 Tiled Resources Tier 2 + Sampler Feedback Tier 0.9 (falls back to resident textures otherwise)
  - **DLAA / DLSS**: Compatible NVIDIA RTX GPU and driver (falls back to TAA otherwise)
- **Recommended for Large Scenes (e.g., Zorah Textured)**: High-VRAM GPU (16 GB+), 32–48 GB+ RAM (for first-time asset builds), NVMe SSD, and sufficient free disk space (`zorah_textured_public.v1` caches require ~131 GB)

> Slang and DXC binaries are bundled under `MiniEngine/ThirdParty`. Once submodules and NuGet packages are present, normal builds run offline.

---

## Clone & Build

```powershell
git lfs install
git clone --recurse-submodules https://github.com/moonlovelj/Nyx.git
cd Nyx
```

If you already cloned without submodules or LFS assets:

```powershell
git submodule update --init --recursive
git -C MiniEngine/SceneViewer/Assets/bistro-metalrough lfs pull
```

### Visual Studio

1. Open `Nyx.sln` (or `MiniEngine/SceneViewer/SceneViewer.sln`).
2. Select **`Release | Windows`** (builds x64 binaries).
3. Build and run **`SceneViewer`**.

### Command-Line MSBuild

> Note: The solution platform name is **`Windows`** (mapped internally to project platform `x64`).

```powershell
# Build SceneViewer
msbuild MiniEngine\SceneViewer\SceneViewer.sln /p:Configuration=Release /p:Platform=Windows /m

# Build without the NVIDIA DLSS SDK submodule
msbuild MiniEngine\SceneViewer\SceneViewer.sln /p:Configuration=Release /p:Platform=Windows /p:NyxEnableDlss=false /m
```

The build automatically copies the Slang runtime/standard module, `dxcompiler.dll`, `dxil.dll`, Agility SDK DLLs, and (when enabled) the DLSS production DLL into the output directory.

---

## Command-Line Reference

Run from `MiniEngine\Build\x64\Release\Output\SceneViewer\`:

```powershell
# Default startup (loads bunny.gltf with 10,000 instances)
.\SceneViewer.exe

# Bistro Metallic-Roughness (included via submodule)
.\SceneViewer.exe -model .\Assets\bistro-metalrough\bistro_metalrough.gltf

# NVIDIA Zorah Textured (downloaded separately into Assets\zorah_textured_public.v1\)
.\SceneViewer.exe -model .\Assets\zorah_textured_public.v1\zorah_textured_public.v1.dds.gltf

# Custom instancing / force cache rebuild
.\SceneViewer.exe -model .\Assets\bunny\bunny.gltf -instances 10000
.\SceneViewer.exe -model .\Assets\bunny\bunny.gltf -rebuild 1
```

| Argument | Description |
| --- | --- |
| `-model <path>` | Path to a `.gltf` / `.glb` scene (place custom assets under `MiniEngine/SceneViewer/Assets`) |
| `-instances <N>` | Instance count when used with `-model` (default `1`, clamped to `1..1000000`) |
| `-rebuild 1` | Force rebuild `.mini` and `.nyxvt` caches |
| `-vt <0\|1>` | Enable or disable hardware virtual texturing |
| `-vtUploadsPerFrame <1..256>` | Override per-frame virtual texture tile upload budget |
| `-vtFeedbackPerFrame <0..4096>` | Override per-frame sampler feedback processing budget |
| `-dumpGpuMem <path.json>` | Automatically dump a D3D12MA VRAM snapshot JSON after startup |

---

## Controls & Runtime UI

| Input | Action |
| --- | --- |
| `W A S D` / `Q E` | Move / vertical fly |
| Mouse | Look |
| Mouse Wheel | Adjust camera movement speed |
| `Shift` | Toggle fine movement |
| `Backspace` | Toggle engine tuning & debug UI |
| Hold `Alt` | Interact with ImGui panels |

### Key Tuning Options

- **`Visualize / View Mode`**: Switch between `Lit`, `MeshletLOD`, `MeshletID`, `MeshletTriangle`, `MeshID`, `InstanceID`, `MaterialID`, `VSMPageState`, `VSMClipmapLevel`, and `VSMDynamicInvalidation`.
- **`Display Streaming Stats`**: Toggle the live VRAM & VG/VT streaming HUD (enabled by default).
- **`Graphics / AA`**: Select `DLSS` (Quality default), `DLAA`, `TAA`, or `Off`. The panel also displays active render/output resolutions, fallback reasons, and diagnostic views (depth, motion vectors, exposure, reconstruction). Disable diagnostic views when profiling.
- **`Graphics / Display`**: Defaults to **Monitor Native** borderless fullscreen in physical pixels (unaffected by Windows DPI scaling). Choose a `Display Resolution` preset to switch to windowed mode.
- **`Camera / Lock Camera`**: Freeze camera pose for pixel-locked multi-mode comparisons.
- **`Application / Pause Animations`**: Freeze animated scene transforms at the current timestamp.

---

## Repository Layout

```text
Nyx/
├── Nyx.sln                        # Root solution (Core, Model, SceneViewer, Tests)
├── MiniEngine/
│   ├── Core/                      # DX12 RHI, D3D12MA memory, Slang compiler, post-processing, AA/DLSS
│   │   ├── Framework/             # Application loop, display, camera, input, profiling, ImGui
│   │   ├── RHI/                   # Command contexts, buffers, textures, GpuMemory (D3D12MA)
│   │   ├── ShaderCompiler/        # Runtime Slang + DXC compilation & reflection binding
│   │   ├── PostProcess/           # GT7 HDR tone mapping, XeGTAO, TAA/DLSS, bloom, motion blur
│   │   └── Shaders/               # Offline-compiled HLSL post-process shaders
│   ├── Model/                     # Asset conversion & GPU-driven rendering subsystems
│   │   ├── AssetBuild/            # glTF import, meshlet/LOD builder, .mini & .nyxvt compilers
│   │   ├── VirtualGeometry/       # Geometry streaming, page relocation, sparse-chunk draining
│   │   ├── VirtualTexture/        # Tiled resources, sampler feedback, GPU CopyTiles compaction
│   │   ├── VSM/                   # Directional virtual shadow maps, LRU cache, invalidation
│   │   ├── Scene/                 # Renderer, Model, ModelLoader, instancing, IBL
│   │   ├── Shared/                # CPU/GPU shared structs & vertex/attribute compression codecs
│   │   └── Shaders/               # Runtime-compiled Slang SM 6.6 shaders
│   ├── SceneViewer/               # Main interactive viewer application & sample assets
│   ├── Tests/                     # Unit & subsystem tests
│   ├── ThirdParty/                # Slang, DXC, D3D12MA, DLSS, meshoptimizer, lz4, cgltf, imgui
│   └── Tools/                     # D3D12MA visualizer, Mitsuba validation, texture tools
├── Scripts/                       # Release packaging & bundled SDK update scripts
└── docs/                          # Architecture & usage documentation
```
