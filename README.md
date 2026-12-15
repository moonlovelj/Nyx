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
<b>NVIDIA Zorah (Textured)</b> — <b>3.31B unique / 18.93B instanced triangles</b> · <b>4,418 textures</b> · <b>130.7 GiB</b> streamed on demand in <b>~7.8 GB VRAM</b> at <b>40–60 FPS (up to 80 FPS, 4K DLSS Quality, HDR10)</b>.<br>
Captured on Intel Core i7-14700KF · 48 GB RAM · NVIDIA GeForce RTX 4070 Ti SUPER (16 GB) · <a href="Images/Zorah/Lit.avif">View 4K AVIF</a> · <a href="https://youtu.be/qEDjjx6uO6U">Watch on YouTube</a>
</sub>

</div>

---

## Highlights

| Subsystem | Key Capabilities |
| --- | --- |
| **Virtualized Geometry** | Continuous meshlet LOD DAG/BVH · 2-pass HZB culling & 64-bit atomic VisBuffer · `COMPRESSED1` positions & packed attributes · 256 KiB LZ4 pages / 32 MiB chunks with GPU relocation |
| **Virtual Texturing** | LZ4-compressed `.nyxvt` (BC6H/BC7) · D3D12 Tiled Resources + Sampler Feedback · 64 KiB tiles / 64 MiB heaps · Zero-alloc I/O & two-frame `CopyTiles` compaction |
| **Virtual Shadow Maps** | 16-level 16K² directional clipmaps · 8192×4096 physical pool (2,048 pages) · GPU LRU cache & dynamic invalidation · VG/VT streaming-aware refresh · Directional SMRT |
| **Modern DX12 Pipeline** | Compact **96 bpp G-Buffer** · Runtime **Slang + DXC** (SM 6.6) · **D3D12MA** pooled VRAM & shared VG/VT pressure control · XeGTAO & HDRI IBL · DLSS/DLAA · GT7 HDR |

---

## Showcase

*All screenshots below are UI-free **4K 10-bit HDR10 (Rec.2020 PQ) AVIF** captures taken after streaming stabilizes (`IO = 0`, `LOD 1.00x`, `Mip +0.00`).*

### NVIDIA Zorah (Textured) — 18.93 Billion Instanced Triangles

| Unique Triangles | Instanced Triangles | Materials / Textures | Streamed Disk Cache (`.mini` + `.nyxvt`) | 4K Runtime (RTX 4070 Ti SUPER) |
| ---: | ---: | ---: | ---: | ---: |
| **3,310,614,344** | **18,930,392,835** | **1,514** / **4,418** | **130.7 GiB** (`71.9 GiB` + `58.8 GiB`) | **40–60 FPS** (up to 80) · **5.9–10.0 GB VRAM** |

▶ **Walkthroughs:** [Zorah Textured (YouTube)](https://youtu.be/qEDjjx6uO6U) · [Zorah Untextured — 1.63B Unique / 18.94B Instanced Tris, 90–110 FPS, ~3 GB VRAM (YouTube)](https://youtu.be/Dmw5AwuPuoE)  
⬇ **Scenes:** [Zorah Textured (v1)](https://developer.download.nvidia.com/ProGraphics/nvpro-samples/zorah_textured_public.v1.7z) · [Zorah Untextured (v2)](https://developer.download.nvidia.com/ProGraphics/nvpro-samples/zorah_main_public.v2.gltf.7z) · [NVIDIA Upstream Index](https://github.com/nvpro-samples/vk_lod_clusters/blob/main/docs/scenes.md#zorah-demo-scene) · **[Setup Guide](docs/Usage.md#preparing-nvidia-zorah-scenes)**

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
| **1.75M** / **4.21M** | **254** / **573** | **1.43 GiB** (`55.6 MiB` `.mini` + `1.37 GiB` `.nyxvt`) | **90–110 FPS** · **~2.3 GB VRAM** |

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

Built on Microsoft MiniEngine (right-handed DX12) with runtime **Slang + DXC** shader compilation and reflection-driven binding.  
→ See **[Architecture & Technical Reference](docs/Architecture.md)** for `.mini`/`.nyxvt` formats, codecs, heap compaction, VRAM governance, and VSM refresh.

---

## Quick Start

### Prebuilt Release

Download the Windows x64 archive from [Releases](https://github.com/moonlovelj/Nyx/releases/latest), extract it, and run `LaunchBistro.cmd`.

### Build from Source

Requires Windows 10/11 (x64), Visual Studio 2022 (C++ desktop workload), Git LFS, and a DX12 Mesh Shader / SM 6.6 GPU. Slang and DXC are bundled offline.

```powershell
git lfs install
git clone --recurse-submodules https://github.com/moonlovelj/Nyx.git
cd Nyx
```

- **Visual Studio**: Open `Nyx.sln`, select **`Release | Windows`** (x64), and build **`SceneViewer`**.
- **CLI**: Run `nuget restore Nyx.sln`, then `msbuild Nyx.sln /t:SceneViewer /p:Configuration=Release /p:Platform=Windows /m`.

### Run Showcase Scenes

Place external scenes under `MiniEngine\SceneViewer\Assets\` (`SceneViewer` auto-detects `MiniEngine\SceneViewer\` as its resource root):

```powershell
# Bistro (included via submodule)
.\MiniEngine\Build\x64\Release\Output\SceneViewer\SceneViewer.exe -model Assets\bistro-metalrough\bistro_metalrough.gltf

# Zorah Untextured — 1.63B unique / 18.94B instanced tris
.\MiniEngine\Build\x64\Release\Output\SceneViewer\SceneViewer.exe -model Assets\zorah_main_public.v2.gltf\zorah_main_public.v2.gltf

# Zorah Textured — 3.31B unique / 18.93B instanced tris (requires one-time KTX2 -> DDS conversion)
.\MiniEngine\Build\x64\Release\Output\SceneViewer\SceneViewer.exe -model Assets\zorah_textured_public.v1\zorah_textured_public.v1.dds.gltf
```

**Controls:** `WASD / QE` + mouse to fly · `Left Shift` fine move · wheel speed · `Backspace` UI · hold `Alt` interact · `Esc` exit.  
→ See **[Build, Run & Usage Guide](docs/Usage.md)** for [Zorah setup & conversion](docs/Usage.md#preparing-nvidia-zorah-scenes), CLI flags, DLSS options, and repository layout.

---

## Acknowledgements

- **Scenes**: [NVIDIA Zorah](https://github.com/nvpro-samples/vk_lod_clusters/blob/main/docs/scenes.md#zorah-demo-scene) · [Bistro Metallic-Roughness](https://github.com/moonlovelj/bistro-metalrough) (based on Amazon Lumberyard Bistro)
- **Foundation & SDKs**: [Microsoft MiniEngine](https://github.com/microsoft/DirectX-Graphics-Samples/tree/master/MiniEngine) · [DirectX 12 Agility SDK](https://devblogs.microsoft.com/directx/gettingstarted-dx12agility/) · [Slang](https://github.com/shader-slang/slang) · [DXC](https://github.com/microsoft/DirectXShaderCompiler) · [NVIDIA DLSS SDK](https://github.com/NVIDIA/DLSS) · [PIX Event Runtime](https://devblogs.microsoft.com/pix/winpixeventruntime/)
- **Libraries**: [D3D12 Memory Allocator](https://github.com/GPUOpen-LibrariesAndSDKs/D3D12MemoryAllocator) · [meshoptimizer](https://github.com/zeux/meshoptimizer) · [DirectXTex](https://github.com/microsoft/DirectXTex) · [DirectXMesh](https://github.com/microsoft/DirectXMesh) · [DirectXMath](https://github.com/microsoft/DirectXMath) · [lz4](https://github.com/lz4/lz4) · [cgltf](https://github.com/jkuhlmann/cgltf) · [Dear ImGui](https://github.com/ocornut/imgui) · [Intel XeGTAO](https://github.com/GameTechDev/XeGTAO) · [Intel TAA](https://github.com/GameTechDev/TAA)
- **Research & Inspiration**: [Unreal Engine Nanite (SIGGRAPH 2021)](https://advances.realtimerendering.com/s2021/Karis_Nanite_SIGGRAPH_Advances_2021_final.pdf) · GT7 Tone Mapping (Polyphony Digital, SIGGRAPH 2025) · [vk_lod_clusters](https://github.com/nvpro-samples/vk_lod_clusters) · [nanite-webgpu](https://github.com/Scthe/nanite-webgpu)

## License

Nyx source code is licensed under the **MIT License** ([LICENSE](LICENSE)). Third-party components retain their original licenses ([THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)). Scene assets may carry separate licenses and redistribution terms.
