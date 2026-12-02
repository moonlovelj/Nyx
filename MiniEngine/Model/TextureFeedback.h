#pragma once

#include "SparseTexture.h"

#include <cstddef>
#include <cstdint>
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
    class FeedbackCollector
    {
    public:
        void Reset();
        void RegisterTexture(uint32_t textureId, SparseTexture* texture);
        void SetMaxTexturesPerCapture(uint32_t maxTextures); // 0 = unlimited

        bool BeginCapture(CommandContext& ctx, ID3D12DescriptorHeap* shaderVisibleHeap);
        bool ResolveCapture(CommandContext& ctx);
        void CommitCapture(uint64_t fenceValue);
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

        static void ClearFeedbackTextures(
            CommandContext& ctx,
            ID3D12DescriptorHeap* shaderVisibleHeap,
            const std::vector<SparseTexture*>& textures);

        std::vector<RegisteredEntry> m_Entries;
        ReadbackSlot m_Slots[kFeedbackReadbackSlotCount];
        uint32_t m_MaxTexturesPerCapture = 0u;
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
