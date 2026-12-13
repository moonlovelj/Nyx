#pragma once

#include "pch.h"
#include "DescriptorHeap.h"
#include "GpuMemory.h"
#include "GpuResource.h"
#include "NyxVtContainer.h"
#include "MaterialBindingShared.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

class CommandContext;

namespace TextureStreaming
{
    inline constexpr uint8_t kMinMipFeedbackUnused = 0xFFu;
    inline constexpr uint32_t kFeedbackReadbackSlotCount = 3u;
    inline constexpr uint32_t kTileStagingBufferBytes = 65536u; // 64 KiB standard tile staging buffer
    inline constexpr uint32_t kMaxStreamableMips = 16u;

    // Captures the real D3D12 GetResourceTiling layout for a 2D virtual texture.
    struct TextureTilingLayout
    {
        uint32_t TextureWidth = 0;
        uint32_t TextureHeight = 0;
        uint32_t MipCount = 0;
        uint32_t NumTilesForEntireResource = 0;
        D3D12_PACKED_MIP_INFO PackedMipInfo = {};
        D3D12_TILE_SHAPE StandardTileShape = {};
        std::vector<D3D12_SUBRESOURCE_TILING> SubresourceTilings;

        uint32_t GetFirstResidentMip() const;
        uint32_t GetStreamableMipCount() const;
        uint32_t GetResidentTileCount() const;
        bool HasPackedMipTail() const { return PackedMipInfo.NumPackedMips > 0 && PackedMipInfo.NumTilesForPackedMips > 0; }
        bool IsStreamable() const;
    };

    struct VirtualTileCoord
    {
        uint32_t MipLevel = 0;
        uint32_t TileX = 0;
        uint32_t TileY = 0;

        bool operator==(const VirtualTileCoord& other) const = default;
    };

    struct FeedbackGridDesc
    {
        uint32_t RegionWidthTexels = 0;
        uint32_t RegionHeightTexels = 0;
        uint32_t GridWidth = 0;
        uint32_t GridHeight = 0;
    };

    struct SparseTextureCreateOptions
    {
        // Applied ONLY when falling back to ordinary resident texture loading;
        // ignored for sparse VT textures (which always start at disk mip 0).
        size_t FallbackMaxSize = 0;
        bool ForceSRGB = false;
        bool EnableVirtualTexturing = true;
        bool SamplerAddressingCompatible = true;
    };

    // Single virtual texture resource (sparse Reserved Resource with pooled D3D12MA resident tail,
    // MIN_MIP_OPAQUE sampler feedback map, and R8_UNORM MinMip residency map;
    // or an ordinary resident texture on fallback).
    class SparseTexture : public GpuResource
    {
    public:
        SparseTexture()
        {
            m_SrvHandle.ptr = D3D12_GPU_VIRTUAL_ADDRESS_UNKNOWN;
            m_FeedbackClearUavCpu.ptr = D3D12_GPU_VIRTUAL_ADDRESS_UNKNOWN;
        }
        ~SparseTexture() { Destroy(); }

        SparseTexture(const SparseTexture&) = delete;
        SparseTexture& operator=(const SparseTexture&) = delete;

        void Destroy() override;

        bool IsValid() const { return m_pResource != nullptr; }
        bool IsSparse() const { return m_IsSparse; }
        bool HasFeedback() const { return m_IsSparse && m_FeedbackTexture.GetResource() != nullptr; }
        bool HasMinMip() const { return m_IsSparse && m_MinMipTexture.GetResource() != nullptr; }

        ID3D12Heap* GetResidentTailHeap() const
        {
            return m_ResidentTailAllocation != nullptr ? m_ResidentTailAllocation->GetHeap() : nullptr;
        }
        D3D12MA::Allocation* GetResidentTailAllocation() const { return m_ResidentTailAllocation.Get(); }
        uint32_t GetResidentTailHeapTileOffset() const { return m_ResidentTailHeapTileOffset; }
        uint32_t GetResidentTailTileCount() const { return m_ResidentTailTileCount; }
        D3D12_CPU_DESCRIPTOR_HANDLE GetSRV() const { return m_SrvHandle; }

        ID3D12Resource* GetFeedbackResource() { return m_FeedbackTexture.GetResource(); }
        const ID3D12Resource* GetFeedbackResource() const { return m_FeedbackTexture.GetResource(); }
        D3D12MA::Allocation* GetFeedbackAllocation() { return m_FeedbackTexture.GetAllocation(); }
        const D3D12MA::Allocation* GetFeedbackAllocation() const { return m_FeedbackTexture.GetAllocation(); }
        GpuResource& GetFeedbackTexture() { return m_FeedbackTexture; }
        const GpuResource& GetFeedbackTexture() const { return m_FeedbackTexture; }
        GpuResource& GetMinMipTexture() { return m_MinMipTexture; }
        const GpuResource& GetMinMipTexture() const { return m_MinMipTexture; }
        const D3D12_MIP_REGION& GetFeedbackMipRegion() const { return m_FeedbackMipRegion; }
        const FeedbackGridDesc& GetFeedbackGrid() const { return m_FeedbackGrid; }
        uint32_t GetFeedbackDescriptorIndex() const { return m_FeedbackDescriptorIndex; }
        uint32_t GetMinMipDescriptorIndex() const { return m_MinMipDescriptorIndex; }

        bool BindFeedbackDescriptor(
            ID3D12Device* device,
            DescriptorHandle shaderVisibleHandle,
            uint32_t descriptorIndex);

        bool BindMinMipDescriptor(
            ID3D12Device* device,
            DescriptorHandle shaderVisibleHandle,
            uint32_t descriptorIndex);

        const TextureTilingLayout& GetTilingLayout() const { return m_Tiling; }
        const Graphics::NyxVtTextureDesc& GetSourceDesc() const { return m_SourceDesc; }
        DXGI_FORMAT GetGpuFormat() const { return m_GpuFormat; }
        uint32_t GetGpuWidth() const { return m_GpuWidth; }
        uint32_t GetGpuHeight() const { return m_GpuHeight; }
        uint32_t GetGpuMipCount() const { return m_GpuMipCount; }
        uint32_t GetStartMip() const { return m_StartMip; }

    private:
        friend class FeedbackCollector;
        friend HRESULT CreateSparseTextureFromNyxVt(
            ID3D12Device* device,
            ID3D12CommandQueue* commandQueue,
            const Graphics::NyxVtContainer& container,
            uint32_t textureId,
            const SparseTextureCreateOptions& options,
            D3D12_CPU_DESCRIPTOR_HANDLE srvHandle,
            SparseTexture& outTexture,
            std::string* outError);

        Microsoft::WRL::ComPtr<D3D12MA::Allocation> m_ResidentTailAllocation;
        GpuResource m_FeedbackTexture;
        GpuResource m_MinMipTexture;

        D3D12_CPU_DESCRIPTOR_HANDLE m_SrvHandle = {};
        D3D12_CPU_DESCRIPTOR_HANDLE m_FeedbackClearUavCpu = {};
        DescriptorHandle m_FeedbackUavShaderVisible;
        uint32_t m_FeedbackDescriptorIndex = MATERIAL_INVALID_DESCRIPTOR_INDEX;
        uint32_t m_MinMipDescriptorIndex = MATERIAL_INVALID_DESCRIPTOR_INDEX;

        D3D12_MIP_REGION m_FeedbackMipRegion = {};
        FeedbackGridDesc m_FeedbackGrid = {};
        TextureTilingLayout m_Tiling;
        Graphics::NyxVtTextureDesc m_SourceDesc;
        DXGI_FORMAT m_GpuFormat = DXGI_FORMAT_UNKNOWN;
        uint32_t m_GpuWidth = 0;
        uint32_t m_GpuHeight = 0;
        uint32_t m_GpuMipCount = 0;
        uint32_t m_StartMip = 0;
        uint32_t m_ResidentTailHeapTileOffset = 0;
        uint32_t m_ResidentTailTileCount = 0;
        bool m_IsSparse = false;
        bool m_FeedbackInitialized = false;
    };

    bool AreVirtualTextureTiersSupported(
        D3D12_TILED_RESOURCES_TIER tiledTier,
        D3D12_SAMPLER_FEEDBACK_TIER feedbackTier);
    bool IsSamplerAddressModeAllowedForFeedback(
        D3D12_SAMPLER_FEEDBACK_TIER feedbackTier,
        D3D12_TEXTURE_ADDRESS_MODE addressU,
        D3D12_TEXTURE_ADDRESS_MODE addressV);
    bool ComputeSamplerFeedbackMipRegion(
        uint32_t textureWidth,
        uint32_t textureHeight,
        uint32_t preferredTileWidthTexels,
        uint32_t preferredTileHeightTexels,
        D3D12_MIP_REGION& outRegion);
    bool IsVirtualTextureEligibleFormat(DXGI_FORMAT format);

    bool QueryResourceTilingLayout(
        ID3D12Device* device,
        ID3D12Resource* resource,
        TextureTilingLayout& outLayout);

    FeedbackGridDesc ComputeFeedbackGridDesc(
        uint32_t textureWidth,
        uint32_t textureHeight,
        uint32_t regionWidthTexels,
        uint32_t regionHeightTexels);

    void PopulateMaterialBindingVirtualTexture(
        Renderer::MaterialTextureBinding& binding,
        const SparseTexture& texture,
        uint32_t minMipSamplerDescriptorIndex);

    HRESULT CreateSparseTextureFromNyxVt(
        ID3D12Device* device,
        ID3D12CommandQueue* commandQueue,
        const Graphics::NyxVtContainer& container,
        uint32_t textureId,
        const SparseTextureCreateOptions& options,
        D3D12_CPU_DESCRIPTOR_HANDLE srvHandle,
        SparseTexture& outTexture,
        std::string* outError = nullptr);

    bool MapStandardTile(
        ID3D12CommandQueue* commandQueue,
        const SparseTexture& texture,
        uint32_t mip,
        uint32_t tileX,
        uint32_t tileY,
        ID3D12Heap* physicalHeap,
        uint32_t heapTileOffset,
        std::string* outError = nullptr);

    bool UnmapStandardTile(
        ID3D12CommandQueue* commandQueue,
        const SparseTexture& texture,
        uint32_t mip,
        uint32_t tileX,
        uint32_t tileY,
        std::string* outError = nullptr);

    bool UploadStandardTile(
        CommandContext& ctx,
        const SparseTexture& texture,
        uint32_t mip,
        uint32_t tileX,
        uint32_t tileY,
        const uint8_t* tileData,
        size_t tileDataSize,
        std::string* outError = nullptr);

    // Module-internal helpers shared by TextureFeedback and TextureStreaming.
    namespace Detail
    {
        HRESULT CreateDefaultTextureTileHeap(
            ID3D12Device* device,
            uint32_t tileCount,
            GpuMemoryPool pool,
            Microsoft::WRL::ComPtr<D3D12MA::Allocation>& outAllocation,
            const wchar_t* debugName = nullptr);

        bool BuildMipTileOffsets(
            const TextureTilingLayout& tiling,
            std::vector<uint32_t>& outMipTileOffsets,
            uint32_t& outTotalStreamableTiles);

        void StageAndCopyTextureRegion(
            CommandContext& ctx,
            ID3D12Resource* dstTexture,
            UINT dstSubresource,
            UINT dstX,
            UINT dstY,
            DXGI_FORMAT format,
            UINT boxWidthTexels,
            UINT boxHeightTexels,
            const uint8_t* srcData,
            UINT srcRowPitchBytes,
            UINT rowCount);
    }
}
