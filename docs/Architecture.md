# Nyx Architecture & Technical Reference

This document details Nyx's rendering pipeline, offline asset formats, GPU-driven streaming architecture, and memory management design.

## Frame Pipeline

```mermaid
flowchart LR
    A[Instance & DAG<br/>BVH Culling] --> B[2-Pass Visibility<br/>DispatchMesh + HZB]
    B --> C[VSM Request<br/>& GPU LRU Alloc]
    C --> D[VisBuffer Resolve<br/>96 bpp G-Buffer]
    D --> E[Multi-View VSM<br/>Depth + HZB]
    E --> F[XeGTAO + Deferred<br/>Lighting & SMRT]
    F --> G[Motion Vectors<br/>DLSS / TAA + GT7 HDR]
    B -.-> H[VG Page Requests<br/>Async I/O + LZ4]
    D -.-> I[Sampler Feedback<br/>VT Tile Streaming]
```

### Runtime Frame Sequence

1. **Instance & Hierarchy Culling** — GPU-driven instance frustum culling followed by persistent/batched DAG/BVH traversal using screen-space pixel error thresholds and adaptive LOD bias.
2. **Two-Pass Visibility Buffer** — Indirect `DispatchMesh` renders surviving meshlets into a visibility buffer with depth export and hierarchical-Z (HZB) occlusion culling (main pass + post-HZB pass).
3. **VSM Page Analysis & Allocation** — Visible receiver depth marks required directional clipmap pages; cached pages are reused while misses allocate physical pages via GPU LRU eviction.
4. **Visibility Buffer Resolve** — Material shading inputs are decoded into a compact **96 bpp G-Buffer** (octahedral normals + sRGB base color + material attributes) while capturing hardware **Sampler Feedback** for virtual texturing.
5. **Directional VSM Depth Rendering** — Multi-view GPU-driven shadow rendering with two-pass HZB culling, coarse-page fallback, and budgeted retries for streaming-incomplete pages.
6. **Lighting & Reconstruction** — XeGTAO, deferred PBR lighting with directional SMRT soft shadows (adaptive receiver bias + short-range screen-space tracing), skybox, camera + rigid-object motion vectors, DLSS / DLAA / TAA reconstruction, and GT7 HDR tone mapping.

---

## Subsystems

### 1. Virtualized Geometry (`.mini`)

- **Offline / First-Load Conversion (`.gltf`/`.glb` → `.mini`)**:
  1. Parse scene hierarchy, materials, cameras, and rigid animations.
  2. Partition meshes into meshlets (max **64 vertices**, max **84 triangles**) and group them (group size **32**).
  3. Iteratively simplify meshlet groups to construct a continuous multi-level LOD DAG.
  4. Compress meshlet vertex positions with `D3D12_VERTEX_FORMAT_COMPRESSED1` and pack compressed vertex attributes.
  5. Build 8-way BVH hierarchy nodes and streaming metadata.
  6. Pack root and streaming geometry groups into **256 KB** pages and compress each page with LZ4.
  7. Stream metadata and compressed page blobs into `.mini` with bounded async writes.
- **Runtime Streaming & Defragmentation**:
  - **Page size**: `256 KB` · **Chunk size**: `32 MB` (128 slots per chunk).
  - Root pages are pinned on load to guarantee coarse fallback geometry while fine LOD pages stream in via overlapped async I/O and LZ4 decompression.
  - Under changing views, sparse geometry chunks are actively drained via GPU-to-GPU page relocation (`CopyBufferRegion`), returning empty chunks to the VRAM pool.

### 2. Hardware Virtual Texturing (`.nyxvt`)

- **Offline Container**: Scene material textures are compiled into a single scene-wide `.nyxvt` container (BC7 for LDR, BC6H for HDR, tiled 64 KB mip tiles + packed mip tails; GPU-accelerated BC encoding with CPU fallback, lossless repacking for authored BC6H/BC7 DDS inputs).
- **Runtime Streaming**:
  - Uses **D3D12 Tiled Resources (Tier 2)** + **Sampler Feedback (Tier 0.9)** with batched feedback readback and zero-allocation tile I/O.
  - Automatically falls back to resident texture loading on GPUs without hardware VT support.
  - Employs **two-frame GPU `CopyTiles` heap compaction** and sparse-heap draining to reclaim physical tile heaps without stalling rendering.

### 3. Directional Virtual Shadow Maps (VSM)

- Camera-centered directional clipmaps backed by a rectangular **8192 × 4096** physical page pool (**2,048** 128×128 pages).
- Persistent cross-frame shadow page caching with GPU LRU eviction and automatic per-bounds invalidation for animated objects.
- **Streaming-Aware Shadow Refresh**: If a shadow page renders while target geometry LODs are still streaming in, it is flagged incomplete; its cached depth remains sampleable, and once new geometry uploads complete, incomplete pages are refreshed under a per-frame retry budget (tunable under `Renderer/VSM`).
- Soft shadows use directional **SMRT** with adaptive receiver bias and short-range screen-space tracing.

### 4. Unified VRAM Management & Streaming Governance

- **D3D12 Memory Allocator (D3D12MA)** manages pooled GPU allocations across dedicated pools (`VT Physical Tile Pool`, `VT Resident Tails`, `VG Geometry Chunks`, `Render Targets`, `Static Default`, and `Staging`).
- Optional temporal, post-process, display, and particle render targets are allocated on demand.
- **Shared VRAM Pressure Controller**: Continuously monitors OS DXGI local video memory budget (`Ample` / `Tight` / `OverBudget`) and coordinates both **VG adaptive LOD scale** and **VT adaptive mip bias** alongside real-time heap compaction.
- Live telemetry is exposed in the always-available **Streaming Stats HUD**, plus on-demand D3D12MA JSON dumps (`-dumpGpuMem` or `Graphics/GPU Memory/Dump D3D12MA Stats JSON`) visualizable via `MiniEngine/Tools/GpuMemDumpVis/GpuMemDumpVis.py`.

---

## Shader Toolchain

- **Model Shaders (`MiniEngine/Model/Shaders/*.slang`)**: Compiled at runtime to **Shader Model 6.6 DXIL** via bundled **Slang** and **DXC**. Slang reflection generates root signatures and binds parameters by name (`ProgramManager` / `ProgramBinder`).
- **Core Post-Process Shaders (`MiniEngine/Core/Shaders/*.hlsl`)**: Compiled offline during MSBuild via `FxCompile` (`-HV 2021`).
- Packaged builds resolve shaders from their bundled `MiniEngine` tree; local builds fall back to the repository source tree.

---

## Technical Snapshot

| Component | Details |
| --- | --- |
| Language / API | C++20 · DirectX 12 (Right-handed coordinate convention) |
| Shader Pipeline | Runtime Slang ([version](../MiniEngine/ThirdParty/Slang/NyxSlangSdk.props)) + DXC ([version](../MiniEngine/ThirdParty/DXC/NyxDxcSdk.props)) · SM 6.6 |
| D3D12 Agility SDK | See `MiniEngine/Core/packages.config` & `D3D12SDKVersion` in `SceneViewer/Main.cpp` |
| GPU Memory | D3D12MA pooled allocator + shared VG/VT pressure controller |
| Meshlet Defaults | Max 64 vertices · Max 84 triangles · Group size 32 · 8-way BVH |
| Geometry Compression | `D3D12_VERTEX_FORMAT_COMPRESSED1` positions + compressed attributes + LZ4 pages |
| G-Buffer Layout | Compact 96 bpp (octahedral normals + sRGB base color) |
| VG Streaming | 256 KB pages · 32 MB chunks · GPU relocation & sparse-chunk draining |
| VT Streaming | `.nyxvt` BC6H/BC7 · Tiled Resources + Sampler Feedback · GPU `CopyTiles` compaction |
| Shadow Maps | Directional VSM clipmaps · 8192×4096 pool (2,048 pages) · GPU LRU · SMRT |
| Reconstruction / Tone Map | NVIDIA DLSS / DLAA (with TAA fallback) · GT7 HDR Tone Mapping |
