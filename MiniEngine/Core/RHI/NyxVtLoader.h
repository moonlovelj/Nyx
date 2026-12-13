#pragma once

#include "NyxVtContainer.h"
#include <d3d12.h>
#include <optional>
#include <string>

namespace D3D12MA { class Allocation; }

namespace Graphics
{
    struct NyxVtLoadOptions
    {
        size_t MaxSize = 0; // 0 = original resolution
        bool ForceSRGB = false;
        // Optional override for D3D12_FEATURE_D3D12_OPTIONS8::UnalignedBlockTexturesSupported (for tests).
        std::optional<bool> UnalignedBlockTexturesOverride;
    };

    struct NyxVtLoadResult
    {
        uint32_t StartMip = 0;
        uint32_t GpuWidth = 0;
        uint32_t GpuHeight = 0;
        uint32_t GpuMipCount = 0;
        DXGI_FORMAT GpuFormat = DXGI_FORMAT_UNKNOWN;
        bool UsedUnalignedBlockFallback = false;
    };

    uint32_t ComputeNyxVtStartMip(const NyxVtTextureDesc& desc, size_t maxSize);

    // Non-VT resident loading path for .nyxvt textures:
    // - Computes startMip from maxSize (0 preserves original resolution) and maps startMip..MipCount-1 to GPU mip 0..N-1.
    // - Evaluates 4-texel block alignment on the GPU top mip (startMip) and queries
    //   D3D12_FEATURE_D3D12_OPTIONS8::UnalignedBlockTexturesSupported to select either
    //   original-size BC7 (uploaded via ReadTile/ReadTail + CopyTextureRegion) or RGBA8 CPU fallback.
    HRESULT CreateResidentTextureFromNyxVt(
        ID3D12Device* device,
        const NyxVtContainer& container,
        uint32_t textureId,
        const NyxVtLoadOptions& options,
        ID3D12Resource** outTexture,
        D3D12MA::Allocation** outAllocation,
        D3D12_CPU_DESCRIPTOR_HANDLE srvHandle,
        NyxVtLoadResult* outResult = nullptr,
        std::string* outError = nullptr);
}
