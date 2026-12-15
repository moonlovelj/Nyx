# Third-Party Notices

This repository includes third-party code and content. Those components remain
under their own licenses.

## Included Components

| Component | License | Local notice |
| --- | --- | --- |
| [Microsoft MiniEngine](https://github.com/microsoft/DirectX-Graphics-Samples/tree/master/MiniEngine) | MIT | [License.txt](MiniEngine/License.txt) |
| [Dear ImGui](https://github.com/ocornut/imgui) | MIT | [LICENSE.txt](MiniEngine/ThirdParty/imgui/LICENSE.txt) |
| [stb](https://github.com/nothings/stb), modified copies in ImGui | MIT or public-domain dedication | [rectpack](MiniEngine/ThirdParty/imgui/imstb_rectpack.h), [textedit](MiniEngine/ThirdParty/imgui/imstb_textedit.h), [truetype](MiniEngine/ThirdParty/imgui/imstb_truetype.h) |
| [meshoptimizer](https://github.com/zeux/meshoptimizer) | MIT | [LICENSE.md](MiniEngine/ThirdParty/meshoptimizer/LICENSE.md) |
| [LZ4](https://github.com/lz4/lz4) | BSD 2-Clause | [LICENSE](MiniEngine/ThirdParty/lz4/LICENSE) |
| [cgltf](https://github.com/jkuhlmann/cgltf) | MIT | [LICENSE](MiniEngine/ThirdParty/cgltf/LICENSE) |
| [nlohmann/json](https://github.com/nlohmann/json) | MIT; embedded notices retained | [json.hpp](MiniEngine/ThirdParty/nlohmann/json.hpp) |
| [Slang](https://github.com/shader-slang/slang) | Apache-2.0 WITH LLVM-exception | [LICENSE](MiniEngine/ThirdParty/Slang/LICENSE) |
| [NVIDIA DLSS / NGX SDK 310.9.16](https://github.com/NVIDIA/DLSS/tree/v310.9.16), optional | NVIDIA RTX SDKs License | [LICENSE.txt](MiniEngine/ThirdParty/DLSS/LICENSE.txt) |
| [DXC](https://github.com/microsoft/DirectXShaderCompiler) | MIT, LLVM/NCSA, Microsoft terms | [MIT](MiniEngine/ThirdParty/DXC/LICENSE-MIT.txt), [LLVM](MiniEngine/ThirdParty/DXC/LICENSE-LLVM.txt), [Microsoft](MiniEngine/ThirdParty/DXC/LICENSE-MS.txt) |
| [AMD D3D12 Memory Allocator (v3.3.1)](https://github.com/GPUOpen-LibrariesAndSDKs/D3D12MemoryAllocator) | MIT | [LICENSE.txt](MiniEngine/ThirdParty/D3D12MA/LICENSE.txt) |

## SDK and NuGet Dependencies

DLSS-enabled packages include the production `nvngx_dlss.dll` and its NVIDIA license listed above.

Package versions are recorded in each project's `packages.config`. Local package
notices are available under `Packages/` after NuGet restore.

| Component | License / notice |
| --- | --- |
| [DirectXTex](https://github.com/microsoft/DirectXTex) | [MIT](https://github.com/microsoft/DirectXTex/blob/main/LICENSE) |
| [DirectXMesh](https://github.com/microsoft/DirectXMesh) | [MIT](https://github.com/microsoft/DirectXMesh/blob/main/LICENSE) |
| [DirectXMath](https://github.com/microsoft/DirectXMath), supplied by the Windows SDK | [MIT](https://github.com/microsoft/DirectXMath/blob/main/LICENSE) |
| [zlib](https://zlib.net/) | zlib license, retained in the package's `zlib.h` |
| [PIX Event Runtime](https://devblogs.microsoft.com/pix/winpixeventruntime/) | MIT; see the package's `license.txt` |
| [D3D12 Agility SDK](https://www.nuget.org/packages/Microsoft.Direct3D.D3D12/1.621.0) | Microsoft terms for the runtime (`LICENSE.txt`); MIT for code covered by `LICENSE-CODE.txt` |

## Adapted Rendering Code

| Source | Upstream license / copyright | Local implementation |
| --- | --- | --- |
| [Intel XeGTAO](https://github.com/GameTechDev/XeGTAO) | [MIT](https://github.com/GameTechDev/XeGTAO/blob/master/LICENSE), Intel Corporation | [Integration](MiniEngine/Core/PostProcess/XeGTAO.cpp), [shaders](MiniEngine/Core/Shaders/XeGTAOCommon.hlsli) |
| [Intel TAA](https://github.com/GameTechDev/TAA) | MIT, 2019-2020 Intel Corporation; notice retained in the shader | [TemporalBlendCS.hlsl](MiniEngine/Core/Shaders/TemporalBlendCS.hlsl) |
| GT7 Tone Mapping (SIGGRAPH 2025) | MIT, 2025 Polyphony Digital Inc.; notice retained in the shader | [GT7ToneMapping.hlsli](MiniEngine/Core/Shaders/GT7ToneMapping.hlsli) |

## Tool Dependencies

These are used by separate utilities, rather than SceneViewer.

| Component | License | Tool |
| --- | --- | --- |
| [FreeType](https://freetype.org/) | [FTL or GPLv2](https://freetype.org/license) | [SDFFontCreator](MiniEngine/Tools/SDFFontCreator/) |

## Assets

[Bistro Metallic-Roughness](https://github.com/moonlovelj/bistro-metalrough):
[MIT](MiniEngine/SceneViewer/Assets/bistro-metalrough/LICENSE), Copyright (c) 2023 NVIDIA GameWorks.

External showcase datasets such as the [NVIDIA Zorah public glTF exports](https://github.com/nvpro-samples/vk_lod_clusters/blob/main/docs/scenes.md#zorah-demo-scene)
(`zorah_main_public.v2.gltf` and `zorah_textured_public.v1`) are not distributed
in this repository or prebuilt releases; when downloaded separately from NVIDIA,
they are governed by the MIT `LICENSE` included in their respective archives.

Scene assets and external datasets may have separate license and usage
restrictions. Verify asset terms before redistribution.

