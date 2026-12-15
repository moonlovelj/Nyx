# Nyx Architecture & Technical Reference

[← Back to README](../README.md) · [Build, Run & Usage Guide](Usage.md)

## Frame Pipeline

```mermaid
flowchart LR
    VIS["2-Pass HZB Visibility<br/>DAG Cull · Alpha-Test · VisBuffer"]

    VIS --> GBUF["VisBuffer Resolve<br/>96 bpp G-Buffer"]
    VIS --> VSM["Directional VSM<br/>LRU · Alpha-Test · HZB Depth"]

    GBUF --> GTAO["XeGTAO<br/>Ambient Occlusion"]
    GTAO --> LIGHT["Deferred PBR Lighting<br/>SMRT · IBL · Skybox"]
    VSM ---> LIGHT

    LIGHT --> RECON["Motion Vectors<br/>DLSS / DLAA / TAA"]
    RECON --> POST["Auto-Exposure · Bloom<br/>GT7 Tone Map · HDR10"]

    VIS -.-> VT["VT Streaming (.nyxvt)<br/>Sampler Feedback · CopyTiles"]
    GBUF -.-> VT
    VSM -.-> VT

    VIS -.-> VG["VG Streaming (.mini)<br/>256 KiB LZ4 · Relocation"]
    VSM -.-> VG
```

### Runtime Frame Sequence

| Stage | Execution Details |
| --- | --- |
| **1. Two-Pass HZB Visibility** | Pass 0 (prev HZB) & Pass 1 (Pass 0 HZB) each run GPU instance/8-way DAG culling (logging missing VG groups), indirect `DispatchMesh` with alpha-cutout (**VT Sampler Feedback**) + `64-bit InterlockedMax` into `R32G32_UINT` VisBuffer (`32b depth \| 25b cmd \| 7b tri`), `ExportDepth`, and HZB mip gen. |
| **2. VSM Page Mark & Alloc** | Receiver depth marks required directional clipmap pages; hits reuse cached pages while misses allocate via GPU LRU eviction. |
| **3. VisBuffer Resolve** | Runs while main visible-meshlet data is live, decoding a **96 bpp G-Buffer** (`R16G16_UNORM` oct normal + `R8G8B8A8_UNORM_SRGB` base color + `R8G8B8A8_UNORM` material) and capturing **VT Sampler Feedback**. |
| **4. Multi-View VSM Depth** | Two-pass HZB shadow culling & rasterization (requests missing shadow VG groups; alpha-test casters write VT feedback and flag incomplete pages on fallback mips). |
| **5. AO & Deferred PBR** | XeGTAO, pre-integrated HDRI IBL (diffuse/specular LD + BRDF LUT), deferred PBR + directional SMRT soft shadows (adaptive bias + screen-space trace), and skybox. |
| **6. Reconstruction & HDR** | Camera + rigid-object motion vectors (from VisBuffer) and pre-exposure feed **DLSS / DLAA / TAA** → output-res dual-speed histogram auto-exposure, 5-octave HDR bloom, and **GT7** tone mapping (HDR10 Rec.2020 PQ / SDR). |

---

## Subsystems

### 1. Virtualized Geometry (`.mini` v37)

- **Offline Build (`.gltf`/`.glb` → `.mini`)**:
  - Imports hierarchy, materials, cameras, rigid animations, `EXT_meshopt_compression`, and `EXT_mesh_gpu_instancing`.
  - Partitions meshes into meshlets (max **64 verts / 84 tris**, group size **32**), iteratively simplifies into a continuous LOD DAG with monotonic parent error, and builds a resident 8-way BVH.
  - **Codecs (`Compressed1Codec.h` / `AttributeCodec.h`)**: `D3D12_VERTEX_FORMAT_COMPRESSED1` positions (24-bit anchors + shared exponent + variable-bit offsets), **21-bit `1447×1447` octahedral normals** (packed to 32-bit with 10-bit tangent angle + 1-bit sign when tangents exist), and **variable-bit (`0..24b`) quantized 2D UVs**.
  - Packs root & streaming groups into **256 KiB** LZ4-compressed pages with bounded async file writes.
- **Runtime Streaming**: **256 KiB pages** in **32 MiB chunks** (128 slots/chunk). Root pages stay pinned for instant coarse fallback; fine pages stream via async I/O + LZ4. Sparse chunks are drained via GPU `CopyBufferRegion` relocation (up to 16 pages / 4 MiB per frame) and returned to VRAM.

### 2. Hardware Virtual Texturing (`.nyxvt`)

- **Container**: Single scene-wide `.nyxvt` storing **64 KiB** mip tiles + packed mip tails with per-tile/tail **LZ4 compression** (`BC7` LDR / `BC6H` HDR; GPU BC encoder with CPU fallback; zero-recompression repack for authored BC6H/BC7 DDS).
- **Streaming**: D3D12 **Tiled Resources (Tier 2)** + **Sampler Feedback (Tier 0.9)** over **64 MiB physical heaps** (1,024 tiles/heap) and a persistent upload ring, with batched feedback readback, zero-alloc tile I/O, **two-frame GPU `CopyTiles` compaction**, and automatic resident fallback.

### 3. Directional Virtual Shadow Maps (VSM)

- **Layout**: Up to **16 camera-centered clipmap levels**, each **`16,384 × 16,384` virtual texels** (`128 × 128` pages, doubling from `5.12 m`), backed by an **`8,192 × 4,096`** physical pool (**2,048** `128×128` pages).
- **Caching & Invalidation**: Cross-frame persistent cache with GPU LRU eviction and automatic per-bounds invalidation for animated objects.
- **Streaming-Aware Refresh**: Pages rendered with missing geometry LODs or coarse alpha-test VT fallbacks stay sampleable but are flagged incomplete; once new VG or VT uploads land, they refresh under a per-frame retry budget (`Renderer/VSM`).
- **Filtering**: Directional **SMRT** with adaptive receiver bias and short-range screen-space tracing.

### 4. Unified VRAM Management & Shader Toolchain

- **D3D12MA Pools**: Dedicated pools (`VT Physical Tile Pool`, `VT Resident Tails`, `VG Geometry Chunks`, `Render Targets`, `Static Default`, `Staging`); optional temporal/DoF/motion-blur buffers are allocated on demand.
- **Shared Pressure Governance**: Monitors DXGI budget (`Ample` / `Tight` / `OverBudget`) to jointly drive **VG adaptive LOD scale**, **VT adaptive mip bias**, and heap compaction. Exposed via the **Streaming Stats HUD** and D3D12MA JSON dumps (`-dumpGpuMem` → `GpuMemDumpVis.py`).
- **Shaders**: Model shaders (`MiniEngine/Model/Shaders/**/*.slang`) compile at runtime via bundled **Slang + DXC** to SM 6.6 DXIL with reflection-driven binding; Core post-process shaders (`MiniEngine/Core/Shaders/*.hlsl`) compile offline via MSBuild `FxCompile` (`-HV 2021`).

---

## Technical Snapshot

| Component | Specification |
| --- | --- |
| Language / API | C++20 · DirectX 12 (Right-handed) |
| Shader & SDKs | Slang ([props](../MiniEngine/ThirdParty/Slang/NyxSlangSdk.props)) + DXC ([props](../MiniEngine/ThirdParty/DXC/NyxDxcSdk.props)) SM 6.6 · Agility SDK ([packages.config](../MiniEngine/Core/packages.config) / [Main.cpp](../MiniEngine/SceneViewer/Main.cpp)) |
| Virtualized Geometry | Max 64v / 84t · Group 32 · 8-way BVH · `COMPRESSED1` + 21b oct normal + var-bit UV · 256 KiB LZ4 / 32 MiB chunks |
| Virtual Texturing | LZ4 `.nyxvt` (`BC7`/`BC6H`) · 64 KiB tiles / 64 MiB heaps (1,024/heap) · two-frame `CopyTiles` compaction |
| Buffers & Shadows | 64b VisBuffer (`R32G32_UINT`) · 96 bpp G-Buffer (`R16G16_UNORM` + `RGBA8_SRGB` + `RGBA8_UNORM`) · 16× 16K² VSM / 8192×4096 pool |
| Lighting & Post | HDRI IBL · XeGTAO · SMRT · DLSS/DLAA (TAA fallback) · Dual-speed auto-exposure · 5-octave bloom · GT7 HDR |
