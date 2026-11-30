#pragma once

#include "../Core/pch.h"
#include "../Core/DescriptorHeap.h"
#include "../Core/GpuResource.h"
#include "../Core/NyxVtContainer.h"
#include "MaterialBindingShared.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

class CommandContext;
class Model;

namespace TextureStreaming
{
    inline constexpr uint8_t kMinMipFeedbackUnused = 0xFFu;
    inline constexpr uint32_t kFeedbackReadbackSlotCount = 3u;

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
        // True iff every sampler referencing this texture satisfies the active
        // SamplerFeedbackTier addressing rules (WRAP/CLAMP only on TIER_0_9).
        bool SamplerAddressingCompatible = true;
    };

    // Single virtual texture resource (either sparse Reserved Resource with a separate
    // resident tail heap + MIN_MIP_OPAQUE sampler feedback map & readback ring buffers,
    // or an ordinary resident Committed Resource when falling back).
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
        bool HasFeedback() const { return m_IsSparse && m_FeedbackResource != nullptr; }

        ID3D12Heap* GetResidentTailHeap() const { return m_ResidentTailHeap.Get(); }
        uint32_t GetResidentTailTileCount() const { return m_ResidentTailTileCount; }
        D3D12_CPU_DESCRIPTOR_HANDLE GetSRV() const { return m_SrvHandle; }

        ID3D12Resource* GetFeedbackResource() const { return m_FeedbackResource.Get(); }
        const D3D12_MIP_REGION& GetFeedbackMipRegion() const { return m_FeedbackMipRegion; }
        const FeedbackGridDesc& GetFeedbackGrid() const { return m_FeedbackGrid; }
        uint32_t GetFeedbackDescriptorIndex() const { return m_FeedbackDescriptorIndex; }
        uint32_t GetReadbackBufferCount() const;

        // Creates the shader-visible sampler feedback UAV in the caller's CBV_SRV_UAV heap.
        bool BindFeedbackDescriptor(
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

        Microsoft::WRL::ComPtr<ID3D12Heap> m_ResidentTailHeap;
        Microsoft::WRL::ComPtr<ID3D12Resource> m_FeedbackResource;
        D3D12_RESOURCE_STATES m_FeedbackState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        Microsoft::WRL::ComPtr<ID3D12Resource> m_FeedbackReadbackBuffers[kFeedbackReadbackSlotCount];
        D3D12_RESOURCE_STATES m_FeedbackReadbackStates[kFeedbackReadbackSlotCount] = {
            D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_COMMON
        };

        D3D12_CPU_DESCRIPTOR_HANDLE m_SrvHandle = {};
        D3D12_CPU_DESCRIPTOR_HANDLE m_FeedbackClearUavCpu = {};
        DescriptorHandle m_FeedbackUavShaderVisible;
        uint32_t m_FeedbackDescriptorIndex = MATERIAL_INVALID_DESCRIPTOR_INDEX;

        D3D12_MIP_REGION m_FeedbackMipRegion = {};
        FeedbackGridDesc m_FeedbackGrid = {};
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

    struct FeedbackReadbackResult
    {
        uint32_t TextureId = 0;
        const SparseTexture* Texture = nullptr;
        FeedbackGridDesc Grid = {};
        std::vector<uint8_t> MinMipData;
        std::vector<VirtualTileCoord> RequestedTiles;
    };

    // Manages batched clear, cross-pass resolve, and fence-gated CPU readback across
    // a set of streamable virtual textures sharing one MIN_MIP feedback map each.
    class FeedbackCollector
    {
    public:
        void Reset();
        void RegisterTexture(uint32_t textureId, SparseTexture* texture);

        // Clears every registered feedback map once before the first feedback-writing pass,
        // using batched transitions and UAV barriers.
        bool BeginCapture(CommandContext& ctx, ID3D12DescriptorHeap* shaderVisibleHeap);

        // Decodes every captured feedback map once after all writing passes (including VSM)
        // finish, using batched transitions before and after ResolveSubresourceRegion.
        bool ResolveCapture(CommandContext& ctx);

        // Attaches the submitted GPU command list fence value to the resolved readback slot.
        void CommitCapture(uint64_t fenceValue);

        // Non-blocking CPU poll: reads ONLY slots whose GPU fence has already completed.
        bool PollCompletedFeedback(std::vector<FeedbackReadbackResult>& outResults);

    private:
        struct RegisteredEntry
        {
            uint32_t TextureId = 0;
            SparseTexture* Texture = nullptr;
        };

        struct ReadbackSlot
        {
            bool Pending = false;
            uint64_t FenceValue = 0;
            std::vector<RegisteredEntry> CapturedEntries;
        };

        std::vector<RegisteredEntry> m_Entries;
        ReadbackSlot m_Slots[kFeedbackReadbackSlotCount];
        uint32_t m_NextWriteSlot = 0;
        uint32_t m_NextReadSlot = 0;
        uint32_t m_ActiveSlot = UINT32_MAX;
        bool m_HasActiveCapture = false;
        bool m_ActiveResolved = false;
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

    bool IsVirtualTexturingEnabled();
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

    // Creates a sparse Reserved Resource + MIN_MIP_OPAQUE feedback map + readback ring buffers
    // for eligible BC6H/BC7 textures with NumStandardMips > 0, legal feedback region, and
    // TIER_0_9-compatible sampler addressing (always from disk mip 0, ignoring FallbackMaxSize).
    // Falls back to ordinary resident texture creation (honoring FallbackMaxSize) whenever any
    // prerequisite is not satisfied.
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

    // Scene-level sampler feedback integration driven by ModelInstanceManager and SceneViewer.
    void InitializeSceneFeedback(const Model& model);
    void ShutdownSceneFeedback();
    bool PollSceneFeedback(std::vector<FeedbackReadbackResult>* outResults = nullptr);
    bool BeginSceneFeedbackCapture(CommandContext& ctx);
    bool ResolveSceneFeedbackCapture(CommandContext& ctx);
    void CommitSceneFeedbackCapture(uint64_t fenceValue);
}
