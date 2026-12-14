<div align="center">

# Nyx

**A modern DirectX 12 renderer exploring Nanite-style virtualized geometry, hardware virtual texturing, and cached virtual shadow maps at multi-billion-triangle scale.**

[![DirectX 12](https://img.shields.io/badge/DirectX-12%20SM%206.6-107C10?logo=windows)](MiniEngine/Core/packages.config)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus)](Nyx.sln)
[![Slang](https://img.shields.io/badge/Shaders-Slang%20%2B%20DXC-blueviolet)](MiniEngine/ThirdParty/Slang/NyxSlangSdk.props)
[![DLSS](https://img.shields.io/badge/Upscaling-DLSS%20%2F%20DLAA-76B900?logo=nvidia)](docs/Usage.md#controls--runtime-ui)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

[▶ Watch Demo](https://youtu.be/qEDjjx6uO6U) · [⬇ Latest Release](https://github.com/moonlovelj/Nyx/releases/latest) · [Showcase](#showcase) · [Pipeline](#pipeline-overview) · [Quick Start](#quick-start) · [Architecture](docs/Architecture.md)

<br>

<a href="https://youtu.be/qEDjjx6uO6U">
  <img src="Images/Zorah/Lit.avif" alt="NVIDIA Zorah Textured rendered in Nyx at 4K" width="100%">
</a>

<sub>
<b>NVIDIA Zorah (Textured)</b> — <b>3.31B unique / 7.34B instanced triangles</b> · <b>4,418 textures</b> · <b>130.8 GB</b> streamed on demand in <b>~7.8 GB VRAM</b> at <b>40–60 FPS (up to 80 FPS, 4K DLSS Quality, HDR10)</b>.<br>
Captured on Intel Core i7-14700KF · 48 GB RAM · NVIDIA GeForce RTX 4070 Ti SUPER (16 GB) · <a href="Images/Zorah/Lit.avif">View 4K AVIF</a> · <a href="https://youtu.be/qEDjjx6uO6U">Watch on YouTube</a>
</sub>

</div>

---

## Highlights

| Subsystem | Key Capabilities |
| --- | --- |
| **Virtualized Geometry** | Continuous meshlet LOD DAG/BVH · Indirect `DispatchMesh` · Two-pass HZB occlusion culling · `D3D12_VERTEX_FORMAT_COMPRESSED1` positions & compressed attributes · 256 KB LZ4 pages in 32 MB chunks with GPU page relocation & sparse-chunk draining |
| **Virtual Texturing** | Scene-wide `.nyxvt` BC6H/BC7 tiled mip container · D3D12 Tiled Resources + Sampler Feedback · Zero-allocation tile I/O · Two-frame GPU `CopyTiles` heap compaction · Automatic resident fallback |
| **Virtual Shadow Maps** | Camera-centered directional clipmaps · 8192×4096 physical page pool (2,048 pages) · Persistent GPU LRU caching · Dynamic-object invalidation · Two-pass HZB multi-view culling · Streaming-aware shadow refresh · Directional SMRT soft shadows |
| **Modern DX12 Pipeline** | Visibility buffer → compact **96 bpp G-Buffer** · Runtime **Slang + DXC** SM 6.6 compilation & reflection binding · **D3D12MA** pooled VRAM with shared VG/VT pressure & adaptive LOD/Mip bias · XeGTAO · NVIDIA DLSS/DLAA · GT7 HDR tone mapping |

---

## Showcase

*All screenshots below are UI-free **4K 10-bit HDR10 (Rec.2020 PQ) AVIF** captures taken after streaming stabilizes (`IO = 0`, `LOD 1.00x`, `Mip +0.00`).*

### NVIDIA Zorah (Textured) — 7.34 Billion Instanced Triangles

| Unique Triangles | Instanced Triangles | Materials / Textures | Streamed Disk Cache (`.mini` + `.nyxvt`) | 4K Runtime (RTX 4070 Ti SUPER) |
| ---: | ---: | ---: | ---: | ---: |
| **3,310,614,344** | **7,343,389,620** | **1,514** / **4,418** | **130.8 GB** (`71.9 GB` + `58.8 GB`) | **40–60 FPS** (up to 80) · **5.9–10.0 GB VRAM** |

▶ **Walkthroughs:** [Zorah Textured (YouTube)](https://youtu.be/qEDjjx6uO6U) · [Zorah Untextured — 18.9B Instanced Tris, 90–110 FPS (YouTube)](https://youtu.be/Dmw5AwuPuoE)

*Six visualization modes captured from the exact same pixel-locked 4K camera:*

<a href="Images/Zorah/Zorah_Merge.avif">
  <img src="Images/Zorah/Zorah_Merge_Compress.avif" alt="Six pixel-locked 4K views of Zorah Textured: Lit, Meshlet LOD, Meshlet ID, Triangle, VSM Clipmap Level, and VSM Page Cache" width="100%">
</a>

<p align="center">
  <b>4K Views:</b>
  <a href="Images/Zorah/Lit.avif">Lit</a> ·
  <a href="Images/Zorah/LOD.avif">Meshlet LOD</a> ·
  <a href="Images/Zorah/Meshlet.avif">Meshlet ID</a> ·
  <a href="Images/Zorah/Triangle.avif">Triangle</a> ·
  <a href="Images/Zorah/VSMClip.avif">VSM Clipmap</a> ·
  <a href="Images/Zorah/VSMPage.avif">VSM Page Cache</a> ·
  <a href="Images/Zorah/Zorah_Merge.avif"><b>Full 7680 × 2880 Mosaic</b></a>
</p>

<table>
  <tr>
    <td width="50%"><a href="Images/Zorah/1.avif"><img src="Images/Zorah/1.avif" alt="Zorah Textured: Grand courtyard, central fountain, and vaulted pavilion" width="100%"></a></td>
    <td width="50%"><a href="Images/Zorah/2.avif"><img src="Images/Zorah/2.avif" alt="Zorah Textured: Palace guard, soaring kites, fountain, and gilded dome" width="100%"></a></td>
  </tr>
</table>

<details>
<summary><b>More Zorah Textured views (3 additional captures)</b></summary>
<br>
<table>
  <tr>
    <td width="33%"><a href="Images/Zorah/3.avif"><img src="Images/Zorah/3.avif" alt="Zorah Textured: Sunken garden and sculpted marble colonnades" width="100%"></a></td>
    <td width="33%"><a href="Images/Zorah/4.avif"><img src="Images/Zorah/4.avif" alt="Zorah Textured: Coffered gilded ceiling dome interior" width="100%"></a></td>
    <td width="33%"><a href="Images/Zorah/5.avif"><img src="Images/Zorah/5.avif" alt="Zorah Textured: Gilded bronze palace portal and sculptural micro-relief" width="100%"></a></td>
  </tr>
</table>
</details>

---

### Amazon Lumberyard Bistro — Virtual Texturing, GT7 HDR & VSM

| Unique / Instanced Triangles | Materials / Textures | Streamed Disk Cache | 4K Runtime (RTX 4070 Ti SUPER) |
| ---: | ---: | ---: | ---: |
| **1.75M** / **4.21M** | **254** / **573** | **1.43 GB** (`55.5 MB` `.mini` + `1.37 GB` `.nyxvt`) | **90–110 FPS** · **~2.3 GB VRAM** |

▶ **Walkthrough:** [Watch Bistro on YouTube](https://youtu.be/uQAsROciOqk)

<a href="Images/Bistro/main.avif">
  <img src="Images/Bistro/main.avif" alt="Bistro rendered in Nyx at 4K: Le Petit Coin frontage, Vespa, and sunlit Parisian street" width="100%">
</a>

<table>
  <tr>
    <td width="50%"><a href="Images/Bistro/1.avif"><img src="Images/Bistro/1.avif" alt="Bistro: Elevated corner overview of Le Petit Coin and cobblestone square" width="100%"></a></td>
    <td width="50%"><a href="Images/Bistro/3.avif"><img src="Images/Bistro/3.avif" alt="Bistro: Parisian boulevard looking through the stone archway toward the roundabout" width="100%"></a></td>
  </tr>
</table>

<details>
<summary><b>More Bistro views (3 additional captures)</b></summary>
<br>
<table>
  <tr>
    <td width="33%"><a href="Images/Bistro/2.avif"><img src="Images/Bistro/2.avif" alt="Bistro: Close-up of Vespa, chalkboard menu, and cafe doorway" width="100%"></a></td>
    <td width="33%"><a href="Images/Bistro/4.avif"><img src="Images/Bistro/4.avif" alt="Bistro: Roundabout courtyard and sunlit Linden tree" width="100%"></a></td>
    <td width="33%"><a href="Images/Bistro/5.avif"><img src="Images/Bistro/5.avif" alt="Bistro: Side-street terrace tables and cafe awnings" width="100%"></a></td>
  </tr>
</table>
</details>

---

## Pipeline Overview

```mermaid
flowchart LR
    A[Instance & DAG<br/>BVH Culling] --> B[2-Pass Visibility<br/>DispatchMesh + HZB]
    B --> C[VSM Page Request<br/>& GPU LRU Alloc]
    C --> D[VisBuffer Resolve<br/>96 bpp G-Buffer]
    D --> E[Multi-View VSM<br/>Depth + HZB]
    E --> F[XeGTAO + Deferred<br/>Lighting & SMRT]
    F --> G[Motion Vectors<br/>DLSS / TAA + GT7 HDR]
    B -.-> H[VG Streaming<br/>256 KB LZ4 Pages]
    D -.-> I[VT Streaming<br/>Sampler Feedback]
```

Built on Microsoft MiniEngine (right-handed DX12 path) with runtime **Slang + DXC** shader compilation and reflection-driven root signatures.  
→ See **[Architecture & Technical Reference](docs/Architecture.md)** for full details on offline `.mini`/`.nyxvt` compilation, compression codecs, GPU heap compaction, shared VRAM pressure governance, and VSM streaming refresh.

---

## Quick Start

### Run Prebuilt Release

Download the Windows x64 archive from the [latest release](https://github.com/moonlovelj/Nyx/releases/latest), extract it, and run `LaunchBistro.cmd`.

### Build from Source

Requires Windows 10/11, Visual Studio 2022 (C++ desktop workload), Git LFS, and a DX12 Mesh Shader / SM 6.6 GPU. Slang and DXC are bundled offline.

```powershell
git lfs install
git clone --recurse-submodules https://github.com/moonlovelj/Nyx.git
cd Nyx
```

Open **`Nyx.sln`**, select **`Release | Windows`** (x64), and build **`SceneViewer`** (or via MSBuild: `msbuild MiniEngine\SceneViewer\SceneViewer.sln /p:Configuration=Release /p:Platform=Windows /m`).

### Run Showcase Scenes

From `MiniEngine\Build\x64\Release\Output\SceneViewer\`:

```powershell
# Included Bistro scene (via submodule)
.\SceneViewer.exe -model .\Assets\bistro-metalrough\bistro_metalrough.gltf

# NVIDIA Zorah Textured (downloaded separately into Assets\zorah_textured_public.v1\)
.\SceneViewer.exe -model .\Assets\zorah_textured_public.v1\zorah_textured_public.v1.dds.gltf
```

Press **`Backspace`** for engine tuning & visualization modes (hold **`Alt`** to interact), **`WASD / QE`** + mouse to fly, and mouse wheel to scale speed.  
→ See **[Build, Run & Usage Guide](docs/Usage.md)** for all CLI flags, DLSS options, and repository layout.

---

## Acknowledgements

- **Scenes**: NVIDIA Zorah · [Bistro Metallic-Roughness](https://github.com/moonlovelj/bistro-metalrough) (based on Amazon Lumberyard Bistro)
- **Foundation & SDKs**: [Microsoft MiniEngine](https://github.com/microsoft/DirectX-Graphics-Samples/tree/master/MiniEngine) · [DirectX 12 Agility SDK](https://devblogs.microsoft.com/directx/gettingstarted-dx12agility/) · [Slang](https://github.com/shader-slang/slang) · [DXC](https://github.com/microsoft/DirectXShaderCompiler) · [NVIDIA DLSS SDK](https://github.com/NVIDIA/DLSS) · [PIX Event Runtime](https://devblogs.microsoft.com/pix/winpixeventruntime/)
- **Libraries**: [D3D12 Memory Allocator](https://github.com/GPUOpen-LibrariesAndSDKs/D3D12MemoryAllocator) · [meshoptimizer](https://github.com/zeux/meshoptimizer) · [DirectXTex](https://github.com/microsoft/DirectXTex) · [DirectXMesh](https://github.com/microsoft/DirectXMesh) · [DirectXMath](https://github.com/microsoft/DirectXMath) · [lz4](https://github.com/lz4/lz4) · [cgltf](https://github.com/jkuhlmann/cgltf) · [Dear ImGui](https://github.com/ocornut/imgui) · [Intel XeGTAO](https://github.com/GameTechDev/XeGTAO) · [Intel TAA](https://github.com/GameTechDev/TAA)
- **Research & Inspiration**: [Unreal Engine Nanite (SIGGRAPH 2021)](https://advances.realtimerendering.com/s2021/Karis_Nanite_SIGGRAPH_Advances_2021_final.pdf) · GT7 Tone Mapping (Polyphony Digital, SIGGRAPH 2025) · [vk_lod_clusters](https://github.com/nvpro-samples/vk_lod_clusters) · [nanite-webgpu](https://github.com/Scthe/nanite-webgpu)

## License

Nyx source code is licensed under the **MIT License** ([LICENSE](LICENSE)). Third-party components retain their original licenses ([THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)). Scene assets may carry separate licenses and redistribution terms.
