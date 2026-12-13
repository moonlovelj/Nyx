#pragma once

#include "SparseTexture.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <span>
#include <vector>

class CommandContext;

namespace TextureStreaming
{
    struct FeedbackReadbackResult
    {
        uint32_t TextureId = 0;
        const SparseTexture* Texture = nullptr;
        FeedbackGridDesc Grid = {};
        std::vector<uint8_t> MinMipData;
        std::vector<VirtualTileCoord> RequestedTiles;
    };

    // Time-sliced batched Resolve / post-resolve Clear / fence-gated CPU Readback across streamable VTs.
    // Strategy C: bounded DEFAULT scratch wave pool (1024 with Tight Alignment, 256 otherwise) +
    // 3 shared standard READBACK ring buffers with wave-batched CopyBufferRegion and single Map/Unmap per completed slot.
    class FeedbackCollector
    {
    public:
        static constexpr uint32_t kResolveWaveSizeTight = 1024u;
        static constexpr uint32_t kResolveWaveSizeDefault = 256u;
        static constexpr uint64_t kMaxPooledScratchBytes = 4096ull; // Covers up to 16Kx16K @ 256x256 grid; larger outliers use m_OversizedScratch.

        static uint32_t GetDefaultResolveWaveSize();

        FeedbackCollector() = default;
        ~FeedbackCollector() { Shutdown(); }

        FeedbackCollector(const FeedbackCollector&) = delete;
        FeedbackCollector& operator=(const FeedbackCollector&) = delete;

        void Reset();
        void Shutdown();
        void RegisterTexture(uint32_t textureId, SparseTexture* texture);
        void SetMaxTexturesPerCapture(uint32_t maxTextures); // 0 = unlimited
        void SetResolveWaveSize(uint32_t waveSize);          // 0 = hardware-adaptive default (1024 tight / 256 fallback)
        uint32_t GetResolveWaveSize() const;

        bool BeginCapture(CommandContext& ctx, ID3D12DescriptorHeap* shaderVisibleHeap);
        bool ResolveCapture(CommandContext& ctx);
        void CommitCapture(uint64_t fenceValue);
        std::span<const FeedbackReadbackResult> PollCompletedFeedback(bool copyRawMinMipData = false);

        uint32_t GetScratchBufferCount() const { return static_cast<uint32_t>(m_ScratchPool.size()); }
        uint64_t GetScratchBufferCapacityBytes() const { return m_ScratchCapacityBytes; }
        uint64_t GetOversizedScratchCapacityBytes() const { return m_OversizedScratchCapacityBytes; }
        uint32_t GetAllocatedReadbackBufferCount() const;
        uint64_t GetTotalReadbackBufferBytes() const;

    private:
        struct RegisteredEntry
        {
            uint32_t TextureId = 0;
            SparseTexture* Texture = nullptr;
        };

        struct CapturedEntry
        {
            uint32_t TextureId = 0;
            SparseTexture* Texture = nullptr;
            uint64_t ByteOffset = 0;
            uint32_t DecodedBytes = 0;
        };

        struct ReadbackSlot
        {
            bool Pending = false;
            uint64_t FenceValue = 0;
            uint64_t TotalDecodedBytes = 0;
            std::vector<CapturedEntry> CapturedEntries;
            GpuResource ReadbackBuffer;
            uint64_t ReadbackCapacityBytes = 0;
        };

        struct RetiredBuffer
        {
            uint64_t FenceValue = 0;
            GpuAllocatedResource Buffer;
        };

        void ClearFeedbackTextures(
            CommandContext& ctx,
            ID3D12DescriptorHeap* shaderVisibleHeap,
            const std::vector<SparseTexture*>& textures);

        static void ResetSlotMetadata(ReadbackSlot& slot);
        static uint64_t AcquireRetireFence();
        void RetireBuffer(GpuResource& resource, uint64_t fenceValue);
        void ReclaimRetiredBuffers();
        bool EnsureScratchPool(uint32_t neededCount, uint64_t requiredBytesPerEntry);
        bool EnsureOversizedScratchBuffer(uint64_t requiredBytes);
        bool EnsureReadbackBuffer(ReadbackSlot& slot, uint32_t slotIndex, uint64_t requiredBytes);

        std::vector<RegisteredEntry> m_Entries;
        std::vector<SparseTexture*> m_PendingInitTextures;
        std::vector<GpuResource> m_ScratchPool;
        uint64_t m_ScratchCapacityBytes = 0;
        GpuResource m_OversizedScratch;
        uint64_t m_OversizedScratchCapacityBytes = 0;
        ReadbackSlot m_Slots[kFeedbackReadbackSlotCount];
        std::deque<RetiredBuffer> m_RetiredBuffers;
        std::vector<SparseTexture*> m_InitBatchScratch;
        std::vector<SparseTexture*> m_ResolvedTexturesScratch;
        std::vector<uint32_t> m_PooledEntryIndicesScratch;
        std::vector<uint32_t> m_OversizedEntryIndicesScratch;
        std::vector<D3D12_RESOURCE_BARRIER> m_BarriersScratch;
        std::vector<FeedbackReadbackResult> m_PolledResultsPool;
        uint32_t m_MaxTexturesPerCapture = 0u;
        uint32_t m_ResolveWaveSize = 0u; // 0 = use GetDefaultResolveWaveSize()
        uint32_t m_NextBatchCursor = 0u;
        uint32_t m_PendingBatchCursor = 0u;
        uint32_t m_NextWriteSlot = 0u;
        uint32_t m_NextReadSlot = 0u;
        uint32_t m_ActiveSlot = UINT32_MAX;
        ID3D12DescriptorHeap* m_ActiveShaderVisibleHeap = nullptr;
        bool m_HasActiveCapture = false;
        bool m_ActiveResolved = false;
    };

    void ResolveMinMipPageRequests(
        const TextureTilingLayout& tiling,
        uint32_t regionWidthTexels,
        uint32_t regionHeightTexels,
        const uint8_t* minMipFeedbackData,
        size_t minMipFeedbackSize,
        std::vector<VirtualTileCoord>& outRequests,
        uint32_t feedbackRowPitchBytes = 0);

    void ComputeMinMipResidencyMap(
        const TextureTilingLayout& tiling,
        const FeedbackGridDesc& grid,
        const uint8_t* tileResidentFlags,
        size_t tileResidentCount,
        std::vector<uint8_t>& outMinMipMap);
}
