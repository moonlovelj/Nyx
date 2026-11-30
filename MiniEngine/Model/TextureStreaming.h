#pragma once

#include "../Core/pch.h"
#include "../Core/GpuResource.h"
#include "../Core/NyxVtContainer.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

class CommandContext;

namespace TextureStreaming
{
    inline constexpr uint8_t kMinMipFeedbackUnused = 0xFFu;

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

        // First mip that stays permanently mapped in the resident tail heap:
        // - PackedMipInfo.NumStandardMips when a packed mip tail exists (NumPackedMips > 0).
        // - PackedMipInfo.NumStandardMips - 1 when there is no packed tail (coarsest mip pinned).
        uint32_t GetFirstResidentMip() const;

        // Number of streamable standard mips: [0 .. GetStreamableMipCount() - 1].
        uint32_t GetStreamableMipCount() const;

        // Number of 64 KiB tiles required in the separate resident tail heap.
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
    };

    // Single virtual texture resource (either sparse Reserved Resource with a separate
    // resident tail heap, or an ordinary resident Committed Resource when falling back).
    class SparseTexture : public GpuResource
    {
    public:
        SparseTexture() { m_SrvHandle.ptr = D3D12_GPU_VIRTUAL_ADDRESS_UNKNOWN; }
        ~SparseTexture() { Destroy(); }

        SparseTexture(const SparseTexture&) = delete;
        SparseTexture& operator=(const SparseTexture&) = delete;

        void Destroy() override;

        bool IsValid() const { return m_pResource != nullptr; }
        bool IsSparse() const { return m_IsSparse; }

        ID3D12Heap* GetResidentTailHeap() const { return m_ResidentTailHeap.Get(); }
        uint32_t GetResidentTailTileCount() const { return m_ResidentTailTileCount; }
        D3D12_CPU_DESCRIPTOR_HANDLE GetSRV() const { return m_SrvHandle; }

        const TextureTilingLayout& GetTilingLayout() const { return m_Tiling; }
        const Graphics::NyxVtTextureDesc& GetSourceDesc() const { return m_SourceDesc; }
        DXGI_FORMAT GetGpuFormat() const { return m_GpuFormat; }
        uint32_t GetGpuWidth() const { return m_GpuWidth; }
        uint32_t GetGpuHeight() const { return m_GpuHeight; }
        uint32_t GetGpuMipCount() const { return m_GpuMipCount; }
        uint32_t GetStartMip() const { return m_StartMip; }

    private:
        friend HRESULT CreateSparseTextureFromNyxVt(
            ID3D12Device* device,
            ID3D12CommandQueue* commandQueue,
            const Graphics::NyxVtContainer& container,
            uint32_t textureId,
            const SparseTextureCreateOptions& options,
            D3D12_CPU_DESCRIPTOR_HANDLE srvHandle,
            SparseTexture& outTexture,
            std::string* outError);

        Microsoft::WRL::ComPtr<ID3D12Heap> m_ResidentTailHeap;
        D3D12_CPU_DESCRIPTOR_HANDLE m_SrvHandle = {};
        TextureTilingLayout m_Tiling;
        Graphics::NyxVtTextureDesc m_SourceDesc;
        DXGI_FORMAT m_GpuFormat = DXGI_FORMAT_UNKNOWN;
        uint32_t m_GpuWidth = 0;
        uint32_t m_GpuHeight = 0;
        uint32_t m_GpuMipCount = 0;
        uint32_t m_StartMip = 0;
        uint32_t m_ResidentTailTileCount = 0;
        bool m_IsSparse = false;
    };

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

    // Pure CPU page request resolver:
    // Directly consumes the real GetResourceTiling layout, feedback region dimensions, and decoded
    // MIN_MIP feedback map (row-major GridWidth * GridHeight uint8_t values, 0xFF = unaccessed).
    // Skips 0xFF and already-resident mips, deduplicates virtual pages, and fills all parent pages
    // along the mip chain up to (but excluding) tiling.GetFirstResidentMip().
    // Results are emitted in deterministic coarse-to-fine order (MipLevel descending, TileY, TileX).
    void ResolveMinMipPageRequests(
        const TextureTilingLayout& tiling,
        uint32_t regionWidthTexels,
        uint32_t regionHeightTexels,
        const uint8_t* minMipFeedbackData,
        size_t minMipFeedbackSize,
        std::vector<VirtualTileCoord>& outRequests,
        uint32_t feedbackRowPitchBytes = 0);

    // Creates a sparse Reserved Resource for eligible BC6H/BC7 textures with NumStandardMips > 0
    // (always from disk mip 0, ignoring FallbackMaxSize) with its packed mip tail (or coarsest mip
    // when NumPackedMips == 0) mapped in a separate resident tail heap and uploaded via .nyxvt
    // ReadTail/ReadTile. Falls back to ordinary resident texture creation (honoring FallbackMaxSize)
    // when VT is disabled/unsupported, the texture is non-BC6H/BC7 or unaligned without device
    // support, or NumStandardMips == 0.
    HRESULT CreateSparseTextureFromNyxVt(
        ID3D12Device* device,
        ID3D12CommandQueue* commandQueue,
        const Graphics::NyxVtContainer& container,
        uint32_t textureId,
        const SparseTextureCreateOptions& options,
        D3D12_CPU_DESCRIPTOR_HANDLE srvHandle,
        SparseTexture& outTexture,
        std::string* outError = nullptr);

    // Maps a single streamable standard tile (mip < GetFirstResidentMip()) to a 64 KiB physical heap tile.
    bool MapStandardTile(
        ID3D12CommandQueue* commandQueue,
        const SparseTexture& texture,
        uint32_t mip,
        uint32_t tileX,
        uint32_t tileY,
        ID3D12Heap* physicalHeap,
        uint32_t heapTileOffset,
        std::string* outError = nullptr);

    // Unmaps a single streamable standard tile (maps to NULL). Never unmaps the resident tail.
    bool UnmapStandardTile(
        ID3D12CommandQueue* commandQueue,
        const SparseTexture& texture,
        uint32_t mip,
        uint32_t tileX,
        uint32_t tileY,
        std::string* outError = nullptr);

    // Uploads tightly packed BC block bytes for a single streamable standard tile via CopyTextureRegion,
    // clamping the copy region to the mip's actual block-aligned dimensions.
    // Caller must ensure the texture is transitioned to D3D12_RESOURCE_STATE_COPY_DEST.
    bool UploadStandardTile(
        CommandContext& ctx,
        const SparseTexture& texture,
        uint32_t mip,
        uint32_t tileX,
        uint32_t tileY,
        const uint8_t* tileData,
        size_t tileDataSize,
        std::string* outError = nullptr);
}
