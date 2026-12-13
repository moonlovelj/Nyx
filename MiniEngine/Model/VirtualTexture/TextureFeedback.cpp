#include "TextureFeedback.h"

#include "CommandContext.h"
#include "CommandListManager.h"
#include "GpuMemory.h"
#include "GraphicsCore.h"
#include "Math/Common.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <intrin.h>
#include <string>

namespace TextureStreaming
{
    namespace
    {
        constexpr size_t kStackBitsetWords = 64u; // Covers up to 4096 streamable tiles without heap allocation.

        bool BuildMipTileOffsetsFixed(
            const TextureTilingLayout& tiling,
            uint32_t (&outOffsets)[kMaxStreamableMips],
            uint32_t& outStreamableMips,
            uint32_t& outTotalStreamableTiles)
        {
            outStreamableMips = 0u;
            outTotalStreamableTiles = 0u;
            if (!tiling.IsStreamable())
                return false;

            const uint32_t streamableMips = tiling.GetStreamableMipCount();
            if (streamableMips == 0u || streamableMips > kMaxStreamableMips)
                return false;

            for (uint32_t mip = 0u; mip < streamableMips; ++mip)
            {
                const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[mip];
                if (sub.WidthInTiles == 0u || sub.HeightInTiles == 0u)
                    return false;
                outOffsets[mip] = outTotalStreamableTiles;
                outTotalStreamableTiles += static_cast<uint32_t>(sub.WidthInTiles) * sub.HeightInTiles;
            }
            outStreamableMips = streamableMips;
            return outTotalStreamableTiles > 0u;
        }

        bool IsPow2OneToOneFeedbackGrid(
            const TextureTilingLayout& tiling,
            uint32_t regionWidthTexels,
            uint32_t regionHeightTexels)
        {
            const uint32_t tileW = tiling.StandardTileShape.WidthInTexels;
            const uint32_t tileH = tiling.StandardTileShape.HeightInTexels;
            return std::has_single_bit(tiling.TextureWidth) &&
                std::has_single_bit(tiling.TextureHeight) &&
                std::has_single_bit(tileW) &&
                std::has_single_bit(tileH) &&
                tiling.TextureWidth >= tileW &&
                tiling.TextureHeight >= tileH &&
                regionWidthTexels == tileW &&
                regionHeightTexels == tileH;
        }

        struct AxisTileRange
        {
            uint16_t MinTile = 0u;
            uint16_t MaxTile = 0u;
        };

        void BuildAxisTileRangesForMip(
            uint32_t textureExtent,
            uint32_t mipExtent,
            uint32_t tileExtent,
            uint32_t tilesInAxis,
            uint32_t regionExtent,
            uint32_t gridCount,
            AxisTileRange* outRanges)
        {
            const uint32_t maxTileIndex = tilesInAxis - 1u;
            for (uint32_t r = 0u; r < gridCount; ++r)
            {
                const uint32_t p0 = r * regionExtent;
                const uint32_t p1 = std::min(textureExtent, p0 + regionExtent);
                if (p0 >= p1)
                {
                    outRanges[r] = { 1u, 0u };
                    continue;
                }
                const uint32_t minTex = static_cast<uint32_t>((static_cast<uint64_t>(p0) * mipExtent) / textureExtent);
                const uint32_t maxTex = static_cast<uint32_t>((static_cast<uint64_t>(p1 - 1u) * mipExtent) / textureExtent);
                outRanges[r].MinTile = static_cast<uint16_t>(std::min(minTex / tileExtent, maxTileIndex));
                outRanges[r].MaxTile = static_cast<uint16_t>(std::min(maxTex / tileExtent, maxTileIndex));
            }
        }

        bool IsAllUnusedFeedback(const uint8_t* data, size_t size)
        {
            size_t i = 0u;
            for (; i + sizeof(uint64_t) <= size; i += sizeof(uint64_t))
            {
                uint64_t word = 0ull;
                std::memcpy(&word, data + i, sizeof(uint64_t));
                if (word != ~0ull)
                    return false;
            }
            for (; i < size; ++i)
            {
                if (data[i] != kMinMipFeedbackUnused)
                    return false;
            }
            return true;
        }
    } // namespace

    // -------------------------------------------------------------------------
    // CPU feedback decoding & MinMip residency map computation
    // -------------------------------------------------------------------------

    void ResolveMinMipPageRequests(
        const TextureTilingLayout& tiling,
        uint32_t regionWidthTexels,
        uint32_t regionHeightTexels,
        const uint8_t* minMipFeedbackData,
        size_t minMipFeedbackSize,
        std::vector<VirtualTileCoord>& outRequests,
        uint32_t feedbackRowPitchBytes)
    {
        outRequests.clear();
        uint32_t mipTileOffsets[kMaxStreamableMips] = {};
        uint32_t streamableMips = 0u;
        uint32_t totalStreamableTiles = 0u;
        if (minMipFeedbackData == nullptr ||
            !BuildMipTileOffsetsFixed(tiling, mipTileOffsets, streamableMips, totalStreamableTiles))
        {
            return;
        }

        const FeedbackGridDesc grid = ComputeFeedbackGridDesc(
            tiling.TextureWidth, tiling.TextureHeight, regionWidthTexels, regionHeightTexels);
        if (grid.GridWidth == 0u || grid.GridHeight == 0u)
            return;

        const uint32_t rowPitch = (feedbackRowPitchBytes == 0u) ? grid.GridWidth : feedbackRowPitchBytes;
        if (rowPitch < grid.GridWidth ||
            minMipFeedbackSize < static_cast<size_t>(grid.GridHeight - 1u) * rowPitch + grid.GridWidth)
        {
            return;
        }

        const size_t wordCount = (static_cast<size_t>(totalStreamableTiles) + 63u) / 64u;
        uint64_t stackBits[kStackBitsetWords];
        std::vector<uint64_t> heapBits;
        uint64_t* requestedBits = stackBits;
        if (wordCount <= kStackBitsetWords)
        {
            std::memset(stackBits, 0, wordCount * sizeof(uint64_t));
        }
        else
        {
            heapBits.assign(wordCount, 0ull);
            requestedBits = heapBits.data();
        }

        if (IsPow2OneToOneFeedbackGrid(tiling, regionWidthTexels, regionHeightTexels))
        {
            // Mark only the finest requested mip per feedback cell, then propagate upward to parent mips.
            bool anyRequested = false;
            for (uint32_t ry = 0u; ry < grid.GridHeight; ++ry)
            {
                const uint8_t* feedbackRow = minMipFeedbackData + static_cast<size_t>(ry) * rowPitch;
                for (uint32_t rx = 0u; rx < grid.GridWidth; ++rx)
                {
                    const uint8_t minMip = feedbackRow[rx];
                    if (minMip == kMinMipFeedbackUnused || minMip >= streamableMips)
                        continue;

                    const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[minMip];
                    const uint32_t tx = std::min(rx >> minMip, static_cast<uint32_t>(sub.WidthInTiles) - 1u);
                    const uint32_t ty = std::min(ry >> minMip, static_cast<uint32_t>(sub.HeightInTiles) - 1u);
                    const uint32_t bit = mipTileOffsets[minMip] + ty * sub.WidthInTiles + tx;
                    requestedBits[bit >> 6u] |= (1ull << (bit & 63u));
                    anyRequested = true;
                }
            }

            if (!anyRequested)
                return;

            for (uint32_t mip = 0u; mip + 1u < streamableMips; ++mip)
            {
                const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[mip];
                const D3D12_SUBRESOURCE_TILING& parentSub = tiling.SubresourceTilings[mip + 1u];
                const uint32_t mipStart = mipTileOffsets[mip];
                const uint32_t mipCount = static_cast<uint32_t>(sub.WidthInTiles) * sub.HeightInTiles;
                const uint32_t mipEnd = mipStart + mipCount;
                const uint32_t parentOffset = mipTileOffsets[mip + 1u];
                const uint32_t parentMaxTx = static_cast<uint32_t>(parentSub.WidthInTiles) - 1u;
                const uint32_t parentMaxTy = static_cast<uint32_t>(parentSub.HeightInTiles) - 1u;
                const bool widthPow2 = std::has_single_bit(static_cast<uint32_t>(sub.WidthInTiles));
                const uint32_t widthShift = widthPow2 ? static_cast<uint32_t>(std::countr_zero(static_cast<uint32_t>(sub.WidthInTiles))) : 0u;
                const uint32_t widthMask = sub.WidthInTiles - 1u;

                const size_t firstWord = mipStart >> 6u;
                const size_t lastWord = (mipEnd - 1u) >> 6u;
                for (size_t w = firstWord; w <= lastWord; ++w)
                {
                    uint64_t word = requestedBits[w];
                    if (w == firstWord && (mipStart & 63u) != 0u)
                        word &= (~0ull << (mipStart & 63u));
                    if (w == lastWord && (mipEnd & 63u) != 0u)
                        word &= ((1ull << (mipEnd & 63u)) - 1ull);

                    unsigned long bitIndex = 0u;
                    while (_BitScanForward64(&bitIndex, word))
                    {
                        word &= (word - 1ull);
                        const uint32_t local = static_cast<uint32_t>((w << 6u) + bitIndex) - mipStart;
                        const uint32_t tx = widthPow2 ? (local & widthMask) : (local % sub.WidthInTiles);
                        const uint32_t ty = widthPow2 ? (local >> widthShift) : (local / sub.WidthInTiles);
                        const uint32_t ptx = std::min(tx >> 1u, parentMaxTx);
                        const uint32_t pty = std::min(ty >> 1u, parentMaxTy);
                        const uint32_t parentBit = parentOffset + pty * parentSub.WidthInTiles + ptx;
                        requestedBits[parentBit >> 6u] |= (1ull << (parentBit & 63u));
                    }
                }
            }
        }
        else
        {
            // General non-power-of-two or mismatched region size path: factor X/Y range divisions out of the 2D loop.
            const uint32_t tileW = tiling.StandardTileShape.WidthInTexels;
            const uint32_t tileH = tiling.StandardTileShape.HeightInTexels;
            constexpr size_t kStackAxisMax = 128u;
            AxisTileRange xStack[kStackAxisMax];
            AxisTileRange yStack[kStackAxisMax];
            std::vector<AxisTileRange> xHeap;
            std::vector<AxisTileRange> yHeap;
            AxisTileRange* xRanges = xStack;
            AxisTileRange* yRanges = yStack;
            if (grid.GridWidth > kStackAxisMax)
            {
                xHeap.resize(grid.GridWidth);
                xRanges = xHeap.data();
            }
            if (grid.GridHeight > kStackAxisMax)
            {
                yHeap.resize(grid.GridHeight);
                yRanges = yHeap.data();
            }

            uint8_t globalMinMip = kMinMipFeedbackUnused;
            for (uint32_t ry = 0u; ry < grid.GridHeight; ++ry)
            {
                const uint8_t* feedbackRow = minMipFeedbackData + static_cast<size_t>(ry) * rowPitch;
                for (uint32_t rx = 0u; rx < grid.GridWidth; ++rx)
                {
                    if (feedbackRow[rx] < globalMinMip)
                        globalMinMip = feedbackRow[rx];
                }
            }
            if (globalMinMip >= streamableMips)
                return;

            for (uint32_t mip = globalMinMip; mip < streamableMips; ++mip)
            {
                const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[mip];
                const uint32_t mipW = Graphics::ComputeNyxVtMipExtent(tiling.TextureWidth, mip);
                const uint32_t mipH = Graphics::ComputeNyxVtMipExtent(tiling.TextureHeight, mip);
                BuildAxisTileRangesForMip(tiling.TextureWidth, mipW, tileW, sub.WidthInTiles, regionWidthTexels, grid.GridWidth, xRanges);
                BuildAxisTileRangesForMip(tiling.TextureHeight, mipH, tileH, sub.HeightInTiles, regionHeightTexels, grid.GridHeight, yRanges);

                const uint32_t mipOffset = mipTileOffsets[mip];
                for (uint32_t ry = 0u; ry < grid.GridHeight; ++ry)
                {
                    const AxisTileRange yr = yRanges[ry];
                    if (yr.MinTile > yr.MaxTile)
                        continue;

                    const uint8_t* feedbackRow = minMipFeedbackData + static_cast<size_t>(ry) * rowPitch;
                    for (uint32_t rx = 0u; rx < grid.GridWidth; ++rx)
                    {
                        const uint8_t minMip = feedbackRow[rx];
                        if (minMip > mip)
                            continue;

                        const AxisTileRange xr = xRanges[rx];
                        if (xr.MinTile > xr.MaxTile)
                            continue;

                        for (uint32_t ty = yr.MinTile; ty <= yr.MaxTile; ++ty)
                        {
                            const uint32_t rowBase = mipOffset + ty * sub.WidthInTiles;
                            for (uint32_t tx = xr.MinTile; tx <= xr.MaxTile; ++tx)
                                requestedBits[(rowBase + tx) >> 6u] |= (1ull << ((rowBase + tx) & 63u));
                        }
                    }
                }
            }
        }

        // Emit deduplicated pages coarse-to-fine using bit-scanning so parent pages precede child pages.
        for (uint32_t mip = streamableMips; mip-- > 0u;)
        {
            const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[mip];
            const uint32_t mipStart = mipTileOffsets[mip];
            const uint32_t mipCount = static_cast<uint32_t>(sub.WidthInTiles) * sub.HeightInTiles;
            const uint32_t mipEnd = mipStart + mipCount;
            const bool widthPow2 = std::has_single_bit(static_cast<uint32_t>(sub.WidthInTiles));
            const uint32_t widthShift = widthPow2 ? static_cast<uint32_t>(std::countr_zero(static_cast<uint32_t>(sub.WidthInTiles))) : 0u;
            const uint32_t widthMask = sub.WidthInTiles - 1u;

            const size_t firstWord = mipStart >> 6u;
            const size_t lastWord = (mipEnd - 1u) >> 6u;
            for (size_t w = firstWord; w <= lastWord; ++w)
            {
                uint64_t word = requestedBits[w];
                if (w == firstWord && (mipStart & 63u) != 0u)
                    word &= (~0ull << (mipStart & 63u));
                if (w == lastWord && (mipEnd & 63u) != 0u)
                    word &= ((1ull << (mipEnd & 63u)) - 1ull);

                unsigned long bitIndex = 0u;
                while (_BitScanForward64(&bitIndex, word))
                {
                    word &= (word - 1ull);
                    const uint32_t local = static_cast<uint32_t>((w << 6u) + bitIndex) - mipStart;
                    const uint32_t tx = widthPow2 ? (local & widthMask) : (local % sub.WidthInTiles);
                    const uint32_t ty = widthPow2 ? (local >> widthShift) : (local / sub.WidthInTiles);
                    outRequests.push_back(VirtualTileCoord{ mip, tx, ty });
                }
            }
        }
    }

    void ComputeMinMipResidencyMap(
        const TextureTilingLayout& tiling,
        const FeedbackGridDesc& grid,
        const uint8_t* tileResidentFlags,
        size_t tileResidentCount,
        std::vector<uint8_t>& outMinMipMap)
    {
        if (grid.GridWidth == 0u || grid.GridHeight == 0u)
        {
            outMinMipMap.clear();
            return;
        }

        const uint8_t residentMipByte = static_cast<uint8_t>(std::min<uint32_t>(tiling.GetFirstResidentMip(), 255u));
        outMinMipMap.assign(static_cast<size_t>(grid.GridWidth) * grid.GridHeight, residentMipByte);

        uint32_t mipTileOffsets[kMaxStreamableMips] = {};
        uint32_t streamableMips = 0u;
        uint32_t totalStreamableTiles = 0u;
        if (tileResidentFlags == nullptr ||
            !BuildMipTileOffsetsFixed(tiling, mipTileOffsets, streamableMips, totalStreamableTiles) ||
            tileResidentCount < totalStreamableTiles)
        {
            return;
        }

        if (IsPow2OneToOneFeedbackGrid(tiling, grid.RegionWidthTexels, grid.RegionHeightTexels))
        {
            // Each feedback cell maps to a single tile at every mip via right-shift.
            for (uint32_t mip = streamableMips; mip-- > 0u;)
            {
                const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[mip];
                const uint32_t maxTx = static_cast<uint32_t>(sub.WidthInTiles) - 1u;
                const uint32_t maxTy = static_cast<uint32_t>(sub.HeightInTiles) - 1u;
                const uint32_t mipOffset = mipTileOffsets[mip];
                const uint8_t expectedParent = static_cast<uint8_t>(mip + 1u);
                const uint8_t mipByte = static_cast<uint8_t>(mip);
                bool anyDescended = false;

                for (uint32_t ry = 0u; ry < grid.GridHeight; ++ry)
                {
                    const uint32_t ty = std::min(ry >> mip, maxTy);
                    const uint8_t* tileRow = tileResidentFlags + mipOffset + ty * sub.WidthInTiles;
                    uint8_t* outRow = outMinMipMap.data() + static_cast<size_t>(ry) * grid.GridWidth;
                    for (uint32_t rx = 0u; rx < grid.GridWidth; ++rx)
                    {
                        if (outRow[rx] == expectedParent && tileRow[std::min(rx >> mip, maxTx)] != 0u)
                        {
                            outRow[rx] = mipByte;
                            anyDescended = true;
                        }
                    }
                }
                if (!anyDescended)
                    break;
            }
            return;
        }

        const uint32_t tileW = tiling.StandardTileShape.WidthInTexels;
        const uint32_t tileH = tiling.StandardTileShape.HeightInTexels;
        constexpr size_t kStackAxisMax = 128u;
        AxisTileRange xStack[kStackAxisMax];
        AxisTileRange yStack[kStackAxisMax];
        std::vector<AxisTileRange> xHeap;
        std::vector<AxisTileRange> yHeap;
        AxisTileRange* xRanges = xStack;
        AxisTileRange* yRanges = yStack;
        if (grid.GridWidth > kStackAxisMax)
        {
            xHeap.resize(grid.GridWidth);
            xRanges = xHeap.data();
        }
        if (grid.GridHeight > kStackAxisMax)
        {
            yHeap.resize(grid.GridHeight);
            yRanges = yHeap.data();
        }

        // Sweep coarse-to-fine; descend from mip+1 to mip only when every covered tile at mip is resident.
        for (uint32_t mip = streamableMips; mip-- > 0u;)
        {
            const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[mip];
            const uint32_t mipW = Graphics::ComputeNyxVtMipExtent(tiling.TextureWidth, mip);
            const uint32_t mipH = Graphics::ComputeNyxVtMipExtent(tiling.TextureHeight, mip);
            BuildAxisTileRangesForMip(tiling.TextureWidth, mipW, tileW, sub.WidthInTiles, grid.RegionWidthTexels, grid.GridWidth, xRanges);
            BuildAxisTileRangesForMip(tiling.TextureHeight, mipH, tileH, sub.HeightInTiles, grid.RegionHeightTexels, grid.GridHeight, yRanges);

            const uint32_t mipOffset = mipTileOffsets[mip];
            const uint8_t expectedParent = static_cast<uint8_t>(mip + 1u);
            const uint8_t mipByte = static_cast<uint8_t>(mip);
            bool anyDescended = false;

            for (uint32_t ry = 0u; ry < grid.GridHeight; ++ry)
            {
                const AxisTileRange yr = yRanges[ry];
                if (yr.MinTile > yr.MaxTile)
                    continue;

                uint8_t* outRow = outMinMipMap.data() + static_cast<size_t>(ry) * grid.GridWidth;
                for (uint32_t rx = 0u; rx < grid.GridWidth; ++rx)
                {
                    if (outRow[rx] != expectedParent)
                        continue;

                    const AxisTileRange xr = xRanges[rx];
                    if (xr.MinTile > xr.MaxTile)
                        continue;

                    bool allResident = true;
                    for (uint32_t ty = yr.MinTile; ty <= yr.MaxTile && allResident; ++ty)
                    {
                        const uint32_t rowBase = mipOffset + ty * sub.WidthInTiles;
                        for (uint32_t tx = xr.MinTile; tx <= xr.MaxTile; ++tx)
                        {
                            if (tileResidentFlags[rowBase + tx] == 0u)
                            {
                                allResident = false;
                                break;
                            }
                        }
                    }
                    if (allResident)
                    {
                        outRow[rx] = mipByte;
                        anyDescended = true;
                    }
                }
            }
            if (!anyDescended)
                break;
        }
    }

    // -------------------------------------------------------------------------
    // FeedbackCollector (time-sliced batched Resolve / post-resolve Clear / Readback)
    // -------------------------------------------------------------------------

    void FeedbackCollector::ClearFeedbackTextures(
        CommandContext& ctx,
        ID3D12DescriptorHeap* shaderVisibleHeap,
        const std::vector<SparseTexture*>& textures)
    {
        if (textures.empty() || shaderVisibleHeap == nullptr)
            return;

        ctx.FlushResourceBarriers();
        ctx.SetDescriptorHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, shaderVisibleHeap);
        ID3D12GraphicsCommandList* cmdList = ctx.GetCommandList();

        m_BarriersScratch.clear();
        m_BarriersScratch.reserve(textures.size());
        for (SparseTexture* tex : textures)
        {
            GpuResource& feedback = tex->m_FeedbackTexture;
            if (feedback.GetUsageState() != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
            {
                m_BarriersScratch.push_back(CD3DX12_RESOURCE_BARRIER::Transition(
                    feedback.GetResource(), feedback.GetUsageState(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                feedback.SetUsageState(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
        }
        if (!m_BarriersScratch.empty())
            cmdList->ResourceBarrier(static_cast<UINT>(m_BarriersScratch.size()), m_BarriersScratch.data());

        const UINT clearValues[4] = { 0xFFu, 0xFFu, 0xFFu, 0xFFu };
        for (SparseTexture* tex : textures)
        {
            cmdList->ClearUnorderedAccessViewUint(
                tex->m_FeedbackUavShaderVisible, tex->m_FeedbackClearUavCpu,
                tex->m_FeedbackTexture.GetResource(), clearValues, 0u, nullptr);
            tex->m_FeedbackInitialized = true;
        }

        // Single global UAV barrier replaces up to thousands of per-resource UAV barriers.
        const D3D12_RESOURCE_BARRIER uavBarrier = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
        cmdList->ResourceBarrier(1u, &uavBarrier);
    }

    void FeedbackCollector::ResetSlotMetadata(ReadbackSlot& slot)
    {
        slot.Pending = false;
        slot.FenceValue = 0u;
        slot.TotalDecodedBytes = 0u;
        slot.CapturedEntries.clear();
    }

    uint64_t FeedbackCollector::AcquireRetireFence()
    {
        return Graphics::g_CommandManager.GetGraphicsQueue().IsReady()
            ? Graphics::g_CommandManager.GetGraphicsQueue().IncrementFence()
            : 0u;
    }

    void FeedbackCollector::RetireBuffer(GpuResource& resource, uint64_t fenceValue)
    {
        if (resource.GetResource() == nullptr)
            return;

        RetiredBuffer retired;
        retired.FenceValue = fenceValue;
        resource.DetachForDeferredRelease(retired.Buffer);
        resource.Destroy();
        m_RetiredBuffers.push_back(std::move(retired));
    }

    void FeedbackCollector::ReclaimRetiredBuffers()
    {
        while (!m_RetiredBuffers.empty())
        {
            const RetiredBuffer& front = m_RetiredBuffers.front();
            if (front.FenceValue != 0u && !Graphics::g_CommandManager.IsFenceComplete(front.FenceValue))
                break;
            m_RetiredBuffers.pop_front();
        }
    }

    uint32_t FeedbackCollector::GetDefaultResolveWaveSize()
    {
        return GpuMemory::IsTightAlignmentSupported() ? kResolveWaveSizeTight : kResolveWaveSizeDefault;
    }

    uint32_t FeedbackCollector::GetResolveWaveSize() const
    {
        return (m_ResolveWaveSize > 0u) ? m_ResolveWaveSize : GetDefaultResolveWaveSize();
    }

    bool FeedbackCollector::EnsureScratchPool(uint32_t neededCount, uint64_t requiredBytesPerEntry)
    {
        ASSERT(Graphics::g_Device != nullptr);
        ASSERT(requiredBytesPerEntry <= kMaxPooledScratchBytes);
        constexpr uint64_t kMinScratchBytes = 1024ull; // Covers up to 8Kx8K (32x32 grid) without resize.
        const uint32_t targetCount = std::min(neededCount, GetResolveWaveSize());
        if (targetCount == 0u || requiredBytesPerEntry == 0u)
            return false;

        if (requiredBytesPerEntry > m_ScratchCapacityBytes)
        {
            if (!m_ScratchPool.empty())
            {
                // Single queue fence signal shared across the entire retired scratch batch.
                const uint64_t retireFence = AcquireRetireFence();
                for (GpuResource& s : m_ScratchPool)
                    RetireBuffer(s, retireFence);
                m_ScratchPool.clear();
            }

            const uint64_t grown = std::min(kMaxPooledScratchBytes, std::max(requiredBytesPerEntry, m_ScratchCapacityBytes * 2ull));
            m_ScratchCapacityBytes = Math::AlignUp(std::max(kMinScratchBytes, grown), 256ull);
        }

        const D3D12_RESOURCE_DESC desc = CD3DX12_RESOURCE_DESC::Buffer(m_ScratchCapacityBytes);
        while (m_ScratchPool.size() < targetCount)
        {
            const std::wstring name = L"VT Feedback Resolve Scratch #" + std::to_wstring(m_ScratchPool.size());
            Microsoft::WRL::ComPtr<D3D12MA::Allocation> alloc;
            Microsoft::WRL::ComPtr<ID3D12Resource> res;
            if (FAILED(GpuMemory::CreateBuffer(
                Graphics::g_Device,
                desc,
                D3D12_RESOURCE_STATE_COMMON,
                D3D12_HEAP_TYPE_DEFAULT,
                GpuMemoryPool::Default,
                D3D12MA::ALLOCATION_FLAG_NONE,
                alloc.GetAddressOf(),
                res.GetAddressOf(),
                name.c_str())))
                return false;

            GpuResource entry;
            entry.Attach(res.Detach(), alloc.Detach(), D3D12_RESOURCE_STATE_COMMON);
            m_ScratchPool.push_back(std::move(entry));
        }

        return true;
    }

    bool FeedbackCollector::EnsureOversizedScratchBuffer(uint64_t requiredBytes)
    {
        ASSERT(Graphics::g_Device != nullptr);
        if (requiredBytes == 0u)
            return false;
        if (m_OversizedScratch.GetResource() != nullptr && requiredBytes <= m_OversizedScratchCapacityBytes)
            return true;

        if (m_OversizedScratch.GetResource() != nullptr)
            RetireBuffer(m_OversizedScratch, AcquireRetireFence());

        const uint64_t newCapacity = Math::AlignUp(std::max(requiredBytes, m_OversizedScratchCapacityBytes * 2ull), 256ull);
        const D3D12_RESOURCE_DESC desc = CD3DX12_RESOURCE_DESC::Buffer(newCapacity);
        Microsoft::WRL::ComPtr<D3D12MA::Allocation> alloc;
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        if (FAILED(GpuMemory::CreateBuffer(
            Graphics::g_Device,
            desc,
            D3D12_RESOURCE_STATE_COMMON,
            D3D12_HEAP_TYPE_DEFAULT,
            GpuMemoryPool::Default,
            D3D12MA::ALLOCATION_FLAG_NONE,
            alloc.GetAddressOf(),
            res.GetAddressOf(),
            L"VT Feedback Oversized Scratch")))
        {
            m_OversizedScratchCapacityBytes = 0u;
            return false;
        }

        m_OversizedScratch.Attach(res.Detach(), alloc.Detach(), D3D12_RESOURCE_STATE_COMMON);
        m_OversizedScratchCapacityBytes = newCapacity;
        return true;
    }

    bool FeedbackCollector::EnsureReadbackBuffer(ReadbackSlot& slot, uint32_t slotIndex, uint64_t requiredBytes)
    {
        ASSERT(Graphics::g_Device != nullptr);
        constexpr uint64_t kMinReadbackBytes = 4096ull;
        if (requiredBytes == 0u)
            return false;
        if (slot.ReadbackBuffer.GetResource() != nullptr && requiredBytes <= slot.ReadbackCapacityBytes)
            return true;

        if (slot.ReadbackBuffer.GetResource() != nullptr)
            RetireBuffer(slot.ReadbackBuffer, AcquireRetireFence());

        const uint64_t grown = std::max(requiredBytes, slot.ReadbackCapacityBytes * 2ull);
        const uint64_t newCapacity = Math::AlignUp(std::max(kMinReadbackBytes, grown), 256ull);
        const D3D12_RESOURCE_DESC desc = CD3DX12_RESOURCE_DESC::Buffer(newCapacity);
        const std::wstring name = L"VT Feedback Shared Readback Slot #" + std::to_wstring(slotIndex);

        Microsoft::WRL::ComPtr<D3D12MA::Allocation> alloc;
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        if (FAILED(GpuMemory::CreateBuffer(
            Graphics::g_Device,
            desc,
            D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_HEAP_TYPE_READBACK,
            GpuMemoryPool::Default,
            D3D12MA::ALLOCATION_FLAG_NONE,
            alloc.GetAddressOf(),
            res.GetAddressOf(),
            name.c_str())))
        {
            slot.ReadbackCapacityBytes = 0u;
            return false;
        }

        slot.ReadbackBuffer.Attach(res.Detach(), alloc.Detach(), D3D12_RESOURCE_STATE_COPY_DEST);
        slot.ReadbackCapacityBytes = newCapacity;
        return true;
    }

    uint32_t FeedbackCollector::GetAllocatedReadbackBufferCount() const
    {
        uint32_t count = 0u;
        for (const ReadbackSlot& slot : m_Slots)
            if (slot.ReadbackBuffer.GetResource() != nullptr) ++count;
        return count;
    }

    uint64_t FeedbackCollector::GetTotalReadbackBufferBytes() const
    {
        uint64_t total = 0u;
        for (const ReadbackSlot& slot : m_Slots)
            total += slot.ReadbackCapacityBytes;
        return total;
    }

    void FeedbackCollector::Reset()
    {
        ASSERT(!m_ActiveResolved, "FeedbackCollector::Reset called while a resolved GPU capture has not been committed.");
        m_Entries.clear();
        m_PendingInitTextures.clear();
        m_PolledResultsPool.clear();
        for (ReadbackSlot& slot : m_Slots)
            ResetSlotMetadata(slot);
        m_NextBatchCursor = m_PendingBatchCursor = 0u;
        m_NextReadSlot = m_NextWriteSlot;
        m_ActiveSlot = UINT32_MAX;
        m_ActiveShaderVisibleHeap = nullptr;
        m_HasActiveCapture = m_ActiveResolved = false;
        ReclaimRetiredBuffers();
    }

    void FeedbackCollector::Shutdown()
    {
        Reset();
        m_NextWriteSlot = m_NextReadSlot = 0u;
        for (GpuResource& s : m_ScratchPool)
            s.Destroy();
        m_ScratchPool.clear();
        m_ScratchCapacityBytes = 0u;

        m_OversizedScratch.Destroy();
        m_OversizedScratchCapacityBytes = 0u;

        for (ReadbackSlot& slot : m_Slots)
        {
            slot.ReadbackBuffer.Destroy();
            slot.ReadbackCapacityBytes = 0u;
        }

        for (RetiredBuffer& r : m_RetiredBuffers)
        {
            if (r.FenceValue != 0u && Graphics::g_CommandManager.GetGraphicsQueue().IsReady())
                Graphics::g_CommandManager.WaitForFence(r.FenceValue);
            r.Buffer.Reset();
        }
        m_RetiredBuffers.clear();
    }

    void FeedbackCollector::SetMaxTexturesPerCapture(uint32_t maxTextures) { m_MaxTexturesPerCapture = maxTextures; }

    void FeedbackCollector::SetResolveWaveSize(uint32_t waveSize) { m_ResolveWaveSize = waveSize; }

    void FeedbackCollector::RegisterTexture(uint32_t textureId, SparseTexture* texture)
    {
        if (texture == nullptr || !texture->HasFeedback())
            return;
        for (const RegisteredEntry& e : m_Entries)
            if (e.Texture == texture) return;
        texture->m_FeedbackInitialized = false;
        m_Entries.push_back(RegisteredEntry{ textureId, texture });
        m_PendingInitTextures.push_back(texture);
    }

    bool FeedbackCollector::BeginCapture(CommandContext& ctx, ID3D12DescriptorHeap* shaderVisibleHeap)
    {
        if (m_HasActiveCapture || m_Entries.empty() || shaderVisibleHeap == nullptr)
            return false;

        // One-time 0xFF initialization of newly registered textures without scanning all m_Entries every frame.
        if (!m_PendingInitTextures.empty())
        {
            m_InitBatchScratch.clear();
            size_t writeIdx = 0u;
            for (SparseTexture* tex : m_PendingInitTextures)
            {
                if (tex == nullptr || !tex->HasFeedback() || tex->m_FeedbackInitialized)
                    continue;

                if (tex->m_FeedbackUavShaderVisible.IsShaderVisible() &&
                    tex->m_FeedbackClearUavCpu.ptr != D3D12_GPU_VIRTUAL_ADDRESS_UNKNOWN)
                {
                    m_InitBatchScratch.push_back(tex);
                }
                else
                {
                    // Keep until the caller binds its shader-visible feedback UAV descriptor.
                    m_PendingInitTextures[writeIdx++] = tex;
                }
            }
            m_PendingInitTextures.resize(writeIdx);
            ClearFeedbackTextures(ctx, shaderVisibleHeap, m_InitBatchScratch);
        }

        ReadbackSlot& slot = m_Slots[m_NextWriteSlot];
        if (slot.Pending)
            return false;

        const uint32_t totalEntries = static_cast<uint32_t>(m_Entries.size());
        const uint32_t targetBatch = (m_MaxTexturesPerCapture == 0u || m_MaxTexturesPerCapture >= totalEntries)
            ? totalEntries : m_MaxTexturesPerCapture;
        m_NextBatchCursor %= totalEntries;

        slot.CapturedEntries.clear();
        slot.CapturedEntries.reserve(targetBatch);
        uint64_t byteOffset = 0u;
        uint32_t visited = 0u;
        for (; visited < totalEntries && slot.CapturedEntries.size() < targetBatch; ++visited)
        {
            const RegisteredEntry& reg = m_Entries[(m_NextBatchCursor + visited) % totalEntries];
            SparseTexture* tex = reg.Texture;
            if (tex == nullptr || !tex->HasFeedback() ||
                !tex->m_FeedbackUavShaderVisible.IsShaderVisible() ||
                tex->m_FeedbackClearUavCpu.ptr == D3D12_GPU_VIRTUAL_ADDRESS_UNKNOWN)
                continue;

            const FeedbackGridDesc& grid = tex->GetFeedbackGrid();
            const uint64_t decodedBytes = static_cast<uint64_t>(grid.GridWidth) * grid.GridHeight;
            if (decodedBytes == 0u)
                continue;

            slot.CapturedEntries.push_back(CapturedEntry{
                reg.TextureId, tex, byteOffset, static_cast<uint32_t>(decodedBytes) });
            byteOffset += decodedBytes;
        }
        slot.TotalDecodedBytes = byteOffset;
        if (slot.CapturedEntries.empty())
            return false;

        m_PendingBatchCursor = (m_NextBatchCursor + visited) % totalEntries;
        m_ActiveSlot = m_NextWriteSlot;
        m_ActiveShaderVisibleHeap = shaderVisibleHeap;
        m_HasActiveCapture = true;
        m_ActiveResolved = false;
        return true;
    }

    bool FeedbackCollector::ResolveCapture(CommandContext& ctx)
    {
        if (!m_HasActiveCapture || m_ActiveResolved || m_ActiveSlot >= kFeedbackReadbackSlotCount)
            return false;
        ReadbackSlot& slot = m_Slots[m_ActiveSlot];
        if (slot.CapturedEntries.empty() || slot.TotalDecodedBytes == 0u)
            return false;

        ReclaimRetiredBuffers();

        const uint32_t entryCount = static_cast<uint32_t>(slot.CapturedEntries.size());
        m_PooledEntryIndicesScratch.clear();
        m_OversizedEntryIndicesScratch.clear();
        uint64_t maxPooledBytes = 0u;
        uint64_t maxOversizedBytes = 0u;
        for (uint32_t i = 0u; i < entryCount; ++i)
        {
            const uint64_t bytes = slot.CapturedEntries[i].DecodedBytes;
            if (bytes <= kMaxPooledScratchBytes)
            {
                m_PooledEntryIndicesScratch.push_back(i);
                maxPooledBytes = std::max(maxPooledBytes, bytes);
            }
            else
            {
                m_OversizedEntryIndicesScratch.push_back(i);
                maxOversizedBytes = std::max(maxOversizedBytes, bytes);
            }
        }

        if (!m_PooledEntryIndicesScratch.empty() &&
            !EnsureScratchPool(static_cast<uint32_t>(m_PooledEntryIndicesScratch.size()), maxPooledBytes))
            return false;
        if (!m_OversizedEntryIndicesScratch.empty() &&
            !EnsureOversizedScratchBuffer(maxOversizedBytes))
            return false;
        if (!EnsureReadbackBuffer(slot, m_ActiveSlot, slot.TotalDecodedBytes))
            return false;

        ctx.FlushResourceBarriers();
        ID3D12GraphicsCommandList* cmdList = ctx.GetCommandList();
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList1> cmdList1;
        ASSERT_SUCCEEDED(cmdList->QueryInterface(MY_IID_PPV_ARGS(&cmdList1)));

        const uint32_t waveSize = GetResolveWaveSize();
        ID3D12Resource* sharedReadback = slot.ReadbackBuffer.GetResource();
        const uint32_t pooledCount = static_cast<uint32_t>(m_PooledEntryIndicesScratch.size());
        m_BarriersScratch.reserve(std::min(pooledCount, waveSize) * 2u);
        m_ResolvedTexturesScratch.clear();
        m_ResolvedTexturesScratch.reserve(entryCount);

        for (uint32_t waveStart = 0u; waveStart < pooledCount; waveStart += waveSize)
        {
            const uint32_t waveCount = std::min(waveSize, pooledCount - waveStart);

            // 1. Transition wave feedback sources -> RESOLVE_SOURCE and wave scratch buffers -> RESOLVE_DEST.
            m_BarriersScratch.clear();
            for (uint32_t i = 0u; i < waveCount; ++i)
            {
                GpuResource& feedback = slot.CapturedEntries[m_PooledEntryIndicesScratch[waveStart + i]].Texture->m_FeedbackTexture;
                if (feedback.GetUsageState() != D3D12_RESOURCE_STATE_RESOLVE_SOURCE)
                {
                    m_BarriersScratch.push_back(CD3DX12_RESOURCE_BARRIER::Transition(
                        feedback.GetResource(), feedback.GetUsageState(), D3D12_RESOURCE_STATE_RESOLVE_SOURCE));
                    feedback.SetUsageState(D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
                }

                GpuResource& scratch = m_ScratchPool[i];
                if (scratch.GetUsageState() != D3D12_RESOURCE_STATE_RESOLVE_DEST)
                {
                    m_BarriersScratch.push_back(CD3DX12_RESOURCE_BARRIER::Transition(
                        scratch.GetResource(), scratch.GetUsageState(), D3D12_RESOURCE_STATE_RESOLVE_DEST));
                    scratch.SetUsageState(D3D12_RESOURCE_STATE_RESOLVE_DEST);
                }
            }
            if (!m_BarriersScratch.empty())
                cmdList->ResourceBarrier(static_cast<UINT>(m_BarriersScratch.size()), m_BarriersScratch.data());

            // 2. Decode opaque sampler feedback into wave DEFAULT scratch buffers (DstX=0, DstY=0).
            for (uint32_t i = 0u; i < waveCount; ++i)
            {
                SparseTexture* tex = slot.CapturedEntries[m_PooledEntryIndicesScratch[waveStart + i]].Texture;
                cmdList1->ResolveSubresourceRegion(
                    m_ScratchPool[i].GetResource(), 0u, 0u, 0u,
                    tex->m_FeedbackTexture.GetResource(), 0u, nullptr,
                    DXGI_FORMAT_R8_UINT, D3D12_RESOLVE_MODE_DECODE_SAMPLER_FEEDBACK);
                m_ResolvedTexturesScratch.push_back(tex);
            }

            // 3. Transition wave scratch buffers -> COPY_SOURCE and feedback maps -> UNORDERED_ACCESS.
            m_BarriersScratch.clear();
            for (uint32_t i = 0u; i < waveCount; ++i)
            {
                GpuResource& feedback = slot.CapturedEntries[m_PooledEntryIndicesScratch[waveStart + i]].Texture->m_FeedbackTexture;
                GpuResource& scratch = m_ScratchPool[i];
                m_BarriersScratch.push_back(CD3DX12_RESOURCE_BARRIER::Transition(
                    scratch.GetResource(), D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE));
                scratch.SetUsageState(D3D12_RESOURCE_STATE_COPY_SOURCE);

                m_BarriersScratch.push_back(CD3DX12_RESOURCE_BARRIER::Transition(
                    feedback.GetResource(), D3D12_RESOURCE_STATE_RESOLVE_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                feedback.SetUsageState(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            cmdList->ResourceBarrier(static_cast<UINT>(m_BarriersScratch.size()), m_BarriersScratch.data());

            // 4. Pack decoded payloads contiguously into this slot's shared READBACK buffer (permanently COPY_DEST).
            for (uint32_t i = 0u; i < waveCount; ++i)
            {
                const CapturedEntry& entry = slot.CapturedEntries[m_PooledEntryIndicesScratch[waveStart + i]];
                cmdList->CopyBufferRegion(
                    sharedReadback, entry.ByteOffset,
                    m_ScratchPool[i].GetResource(), 0u,
                    entry.DecodedBytes);
            }
        }

        // Resolve rare oversized outlier feedback maps (> 4 KiB) serially through a single dedicated scratch buffer
        // so one outlier never inflates all 1024 pooled scratch buffers.
        for (uint32_t entryIdx : m_OversizedEntryIndicesScratch)
        {
            const CapturedEntry& entry = slot.CapturedEntries[entryIdx];
            SparseTexture* tex = entry.Texture;
            GpuResource& feedback = tex->m_FeedbackTexture;
            D3D12_RESOURCE_BARRIER preBarriers[2];
            UINT preCount = 0u;
            if (feedback.GetUsageState() != D3D12_RESOURCE_STATE_RESOLVE_SOURCE)
            {
                preBarriers[preCount++] = CD3DX12_RESOURCE_BARRIER::Transition(
                    feedback.GetResource(), feedback.GetUsageState(), D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
                feedback.SetUsageState(D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
            }
            if (m_OversizedScratch.GetUsageState() != D3D12_RESOURCE_STATE_RESOLVE_DEST)
            {
                preBarriers[preCount++] = CD3DX12_RESOURCE_BARRIER::Transition(
                    m_OversizedScratch.GetResource(), m_OversizedScratch.GetUsageState(), D3D12_RESOURCE_STATE_RESOLVE_DEST);
                m_OversizedScratch.SetUsageState(D3D12_RESOURCE_STATE_RESOLVE_DEST);
            }
            if (preCount > 0u)
                cmdList->ResourceBarrier(preCount, preBarriers);

            cmdList1->ResolveSubresourceRegion(
                m_OversizedScratch.GetResource(), 0u, 0u, 0u,
                feedback.GetResource(), 0u, nullptr,
                DXGI_FORMAT_R8_UINT, D3D12_RESOLVE_MODE_DECODE_SAMPLER_FEEDBACK);
            m_ResolvedTexturesScratch.push_back(tex);

            D3D12_RESOURCE_BARRIER postBarriers[2] = {
                CD3DX12_RESOURCE_BARRIER::Transition(
                    m_OversizedScratch.GetResource(), D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE),
                CD3DX12_RESOURCE_BARRIER::Transition(
                    feedback.GetResource(), D3D12_RESOURCE_STATE_RESOLVE_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
            };
            m_OversizedScratch.SetUsageState(D3D12_RESOURCE_STATE_COPY_SOURCE);
            feedback.SetUsageState(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            cmdList->ResourceBarrier(2u, postBarriers);

            cmdList->CopyBufferRegion(
                sharedReadback, entry.ByteOffset,
                m_OversizedScratch.GetResource(), 0u,
                entry.DecodedBytes);
        }

        // Clear after Resolve so textures outside the current time-slice retain accumulated
        // MIN_MIP feedback (e.g., from cached VSM shadow page renders) until their slice runs.
        ClearFeedbackTextures(ctx, m_ActiveShaderVisibleHeap, m_ResolvedTexturesScratch);

        m_ActiveResolved = true;
        return true;
    }

    void FeedbackCollector::CommitCapture(uint64_t fenceValue)
    {
        if (!m_HasActiveCapture || m_ActiveSlot >= kFeedbackReadbackSlotCount)
            return;
        ReadbackSlot& slot = m_Slots[m_ActiveSlot];
        if (m_ActiveResolved && fenceValue != 0u)
        {
            slot.Pending = true;
            slot.FenceValue = fenceValue;
            m_NextWriteSlot = (m_NextWriteSlot + 1u) % kFeedbackReadbackSlotCount;
            m_NextBatchCursor = m_PendingBatchCursor;
        }
        else
        {
            ResetSlotMetadata(slot);
        }
        m_HasActiveCapture = m_ActiveResolved = false;
        m_ActiveSlot = UINT32_MAX;
        m_ActiveShaderVisibleHeap = nullptr;
    }

    std::span<const FeedbackReadbackResult> FeedbackCollector::PollCompletedFeedback(bool copyRawMinMipData)
    {
        size_t writeIdx = 0u;
        ReclaimRetiredBuffers();

        while (m_Slots[m_NextReadSlot].Pending)
        {
            ReadbackSlot& slot = m_Slots[m_NextReadSlot];
            if (!Graphics::g_CommandManager.IsFenceComplete(slot.FenceValue))
                break;

            ID3D12Resource* rb = slot.ReadbackBuffer.GetResource();
            if (rb != nullptr && slot.TotalDecodedBytes > 0u)
            {
                const D3D12_RANGE readRange = { 0u, static_cast<SIZE_T>(slot.TotalDecodedBytes) };
                const D3D12_RANGE noWrite = { 0u, 0u };
                void* mapped = nullptr;
                ASSERT_SUCCEEDED(rb->Map(0u, &readRange, &mapped));
                ASSERT(mapped != nullptr);

                const uint8_t* baseBytes = static_cast<const uint8_t*>(mapped);
                if (m_PolledResultsPool.capacity() < writeIdx + slot.CapturedEntries.size())
                    m_PolledResultsPool.reserve(writeIdx + slot.CapturedEntries.size());
                for (const CapturedEntry& e : slot.CapturedEntries)
                {
                    SparseTexture* tex = e.Texture;
                    if (tex == nullptr || !tex->HasFeedback() || e.DecodedBytes == 0u)
                        continue;

                    const FeedbackGridDesc& grid = tex->GetFeedbackGrid();
                    const uint8_t* entryBytes = baseBytes + e.ByteOffset;
                    const bool allUnused = IsAllUnusedFeedback(entryBytes, e.DecodedBytes);

                    if (writeIdx == m_PolledResultsPool.size())
                        m_PolledResultsPool.emplace_back();
                    FeedbackReadbackResult& r = m_PolledResultsPool[writeIdx++];
                    r.TextureId = e.TextureId;
                    r.Texture = tex;
                    r.Grid = grid;
                    if (copyRawMinMipData)
                        r.MinMipData.assign(entryBytes, entryBytes + e.DecodedBytes);
                    else
                        r.MinMipData.clear();

                    if (!allUnused)
                    {
                        ResolveMinMipPageRequests(
                            tex->GetTilingLayout(), grid.RegionWidthTexels, grid.RegionHeightTexels,
                            entryBytes, e.DecodedBytes, r.RequestedTiles);
                    }
                    else
                    {
                        r.RequestedTiles.clear();
                    }
                }

                rb->Unmap(0u, &noWrite);
            }

            ResetSlotMetadata(slot);
            m_NextReadSlot = (m_NextReadSlot + 1u) % kFeedbackReadbackSlotCount;
        }
        return std::span<const FeedbackReadbackResult>(m_PolledResultsPool.data(), writeIdx);
    }
}
