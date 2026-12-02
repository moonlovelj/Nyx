#include "TextureFeedback.h"

#include "../Core/CommandContext.h"
#include "../Core/CommandListManager.h"
#include "../Core/GraphicsCore.h"

#include <algorithm>

namespace TextureStreaming
{
    namespace
    {
        void ComputeRegionTileRangeForMip(
            const TextureTilingLayout& tiling,
            uint32_t mip,
            uint32_t x0,
            uint32_t x1,
            uint32_t y0,
            uint32_t y1,
            uint32_t& outMinTileX,
            uint32_t& outMaxTileX,
            uint32_t& outMinTileY,
            uint32_t& outMaxTileY)
        {
            const uint32_t mipW = Graphics::ComputeNyxVtMipExtent(tiling.TextureWidth, mip);
            const uint32_t mipH = Graphics::ComputeNyxVtMipExtent(tiling.TextureHeight, mip);
            const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[mip];
            const uint32_t tileW = tiling.StandardTileShape.WidthInTexels;
            const uint32_t tileH = tiling.StandardTileShape.HeightInTexels;

            const uint32_t minTexX = static_cast<uint32_t>((static_cast<uint64_t>(x0) * mipW) / tiling.TextureWidth);
            const uint32_t maxTexX = static_cast<uint32_t>((static_cast<uint64_t>(x1 - 1u) * mipW) / tiling.TextureWidth);
            const uint32_t minTexY = static_cast<uint32_t>((static_cast<uint64_t>(y0) * mipH) / tiling.TextureHeight);
            const uint32_t maxTexY = static_cast<uint32_t>((static_cast<uint64_t>(y1 - 1u) * mipH) / tiling.TextureHeight);

            outMinTileX = std::min(minTexX / tileW, static_cast<uint32_t>(sub.WidthInTiles) - 1u);
            outMaxTileX = std::min(maxTexX / tileW, static_cast<uint32_t>(sub.WidthInTiles) - 1u);
            outMinTileY = std::min(minTexY / tileH, static_cast<uint32_t>(sub.HeightInTiles) - 1u);
            outMaxTileY = std::min(maxTexY / tileH, static_cast<uint32_t>(sub.HeightInTiles) - 1u);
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
        std::vector<uint32_t> mipTileOffsets;
        uint32_t totalStreamableTiles = 0u;
        if (minMipFeedbackData == nullptr || !Detail::BuildMipTileOffsets(tiling, mipTileOffsets, totalStreamableTiles))
            return;

        const FeedbackGridDesc grid = ComputeFeedbackGridDesc(
            tiling.TextureWidth, tiling.TextureHeight, regionWidthTexels, regionHeightTexels);
        if (grid.GridWidth == 0u || grid.GridHeight == 0u)
            return;

        const uint32_t rowPitch = (feedbackRowPitchBytes == 0u) ? grid.GridWidth : feedbackRowPitchBytes;
        if (rowPitch < grid.GridWidth ||
            minMipFeedbackSize < static_cast<size_t>(grid.GridHeight - 1u) * rowPitch + grid.GridWidth)
            return;

        const uint32_t streamableMips = tiling.GetStreamableMipCount();
        std::vector<uint64_t> requestedBits((totalStreamableTiles + 63u) / 64u, 0ull);

        for (uint32_t ry = 0u; ry < grid.GridHeight; ++ry)
        {
            const uint8_t* feedbackRow = minMipFeedbackData + static_cast<size_t>(ry) * rowPitch;
            const uint32_t y0 = ry * regionHeightTexels;
            const uint32_t y1 = std::min(tiling.TextureHeight, y0 + regionHeightTexels);
            if (y0 >= y1) continue;

            for (uint32_t rx = 0u; rx < grid.GridWidth; ++rx)
            {
                const uint8_t minMip = feedbackRow[rx];
                if (minMip == kMinMipFeedbackUnused || minMip >= streamableMips)
                    continue;
                const uint32_t x0 = rx * regionWidthTexels;
                const uint32_t x1 = std::min(tiling.TextureWidth, x0 + regionWidthTexels);
                if (x0 >= x1) continue;

                for (uint32_t mip = minMip; mip < streamableMips; ++mip)
                {
                    uint32_t minTx = 0u, maxTx = 0u, minTy = 0u, maxTy = 0u;
                    ComputeRegionTileRangeForMip(tiling, mip, x0, x1, y0, y1, minTx, maxTx, minTy, maxTy);
                    const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[mip];
                    for (uint32_t ty = minTy; ty <= maxTy; ++ty)
                    {
                        const uint32_t rowBase = mipTileOffsets[mip] + ty * sub.WidthInTiles;
                        for (uint32_t tx = minTx; tx <= maxTx; ++tx)
                            requestedBits[(rowBase + tx) >> 6u] |= (1ull << ((rowBase + tx) & 63u));
                    }
                }
            }
        }

        // Emit deduplicated pages coarse-to-fine so parent pages precede child pages.
        for (uint32_t mip = streamableMips; mip-- > 0u;)
        {
            const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[mip];
            for (uint32_t ty = 0u; ty < sub.HeightInTiles; ++ty)
            {
                const uint32_t rowBase = mipTileOffsets[mip] + ty * sub.WidthInTiles;
                for (uint32_t tx = 0u; tx < sub.WidthInTiles; ++tx)
                {
                    const uint32_t bit = rowBase + tx;
                    if ((requestedBits[bit >> 6u] & (1ull << (bit & 63u))) != 0ull)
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
        outMinMipMap.clear();
        if (grid.GridWidth == 0u || grid.GridHeight == 0u)
            return;

        const uint8_t residentMipByte = static_cast<uint8_t>(std::min<uint32_t>(tiling.GetFirstResidentMip(), 255u));
        outMinMipMap.assign(static_cast<size_t>(grid.GridWidth) * grid.GridHeight, residentMipByte);

        std::vector<uint32_t> mipTileOffsets;
        uint32_t totalStreamableTiles = 0u;
        if (tileResidentFlags == nullptr ||
            !Detail::BuildMipTileOffsets(tiling, mipTileOffsets, totalStreamableTiles) ||
            tileResidentCount < totalStreamableTiles)
            return;

        // Sweep coarse-to-fine; descend from mip+1 to mip only when every covered tile at mip is resident.
        for (uint32_t mip = tiling.GetStreamableMipCount(); mip-- > 0u;)
        {
            const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[mip];
            const uint8_t expectedParent = static_cast<uint8_t>(mip + 1u);
            for (uint32_t ry = 0u; ry < grid.GridHeight; ++ry)
            {
                const uint32_t y0 = ry * grid.RegionHeightTexels;
                const uint32_t y1 = std::min(tiling.TextureHeight, y0 + grid.RegionHeightTexels);
                if (y0 >= y1) continue;
                uint8_t* outRow = outMinMipMap.data() + static_cast<size_t>(ry) * grid.GridWidth;
                for (uint32_t rx = 0u; rx < grid.GridWidth; ++rx)
                {
                    if (outRow[rx] != expectedParent) continue;
                    const uint32_t x0 = rx * grid.RegionWidthTexels;
                    const uint32_t x1 = std::min(tiling.TextureWidth, x0 + grid.RegionWidthTexels);
                    if (x0 >= x1) continue;

                    uint32_t minTx = 0u, maxTx = 0u, minTy = 0u, maxTy = 0u;
                    ComputeRegionTileRangeForMip(tiling, mip, x0, x1, y0, y1, minTx, maxTx, minTy, maxTy);

                    bool allResident = true;
                    for (uint32_t ty = minTy; ty <= maxTy && allResident; ++ty)
                    {
                        const uint32_t rowBase = mipTileOffsets[mip] + ty * sub.WidthInTiles;
                        for (uint32_t tx = minTx; tx <= maxTx; ++tx)
                            if (tileResidentFlags[rowBase + tx] == 0u) { allResident = false; break; }
                    }
                    if (allResident)
                        outRow[rx] = static_cast<uint8_t>(mip);
                }
            }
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

        std::vector<D3D12_RESOURCE_BARRIER> barriers;
        barriers.reserve(textures.size());
        for (SparseTexture* tex : textures)
        {
            if (tex->m_FeedbackState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
            {
                barriers.push_back(CD3DX12_RESOURCE_BARRIER::Transition(
                    tex->m_FeedbackResource.Get(), tex->m_FeedbackState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                tex->m_FeedbackState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
        }
        if (!barriers.empty())
            cmdList->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());

        const UINT clearValues[4] = { 0xFFu, 0xFFu, 0xFFu, 0xFFu };
        barriers.clear();
        for (SparseTexture* tex : textures)
        {
            cmdList->ClearUnorderedAccessViewUint(
                tex->m_FeedbackUavShaderVisible, tex->m_FeedbackClearUavCpu,
                tex->m_FeedbackResource.Get(), clearValues, 0u, nullptr);
            barriers.push_back(CD3DX12_RESOURCE_BARRIER::UAV(tex->m_FeedbackResource.Get()));
            tex->m_FeedbackInitialized = true;
        }
        cmdList->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
    }

    void FeedbackCollector::Reset()
    {
        m_Entries.clear();
        for (ReadbackSlot& slot : m_Slots)
            slot = {};
        m_NextBatchCursor = m_PendingBatchCursor = m_NextWriteSlot = m_NextReadSlot = 0u;
        m_ActiveSlot = UINT32_MAX;
        m_ActiveShaderVisibleHeap = nullptr;
        m_HasActiveCapture = m_ActiveResolved = false;
    }

    void FeedbackCollector::SetMaxTexturesPerCapture(uint32_t maxTextures) { m_MaxTexturesPerCapture = maxTextures; }

    void FeedbackCollector::RegisterTexture(uint32_t textureId, SparseTexture* texture)
    {
        if (texture == nullptr || !texture->HasFeedback())
            return;
        for (const RegisteredEntry& e : m_Entries)
            if (e.Texture == texture) return;
        texture->m_FeedbackInitialized = false;
        m_Entries.push_back(RegisteredEntry{ textureId, texture });
    }

    bool FeedbackCollector::BeginCapture(CommandContext& ctx, ID3D12DescriptorHeap* shaderVisibleHeap)
    {
        if (m_HasActiveCapture || m_Entries.empty() || shaderVisibleHeap == nullptr)
            return false;

        std::vector<RegisteredEntry> eligible;
        eligible.reserve(m_Entries.size());
        std::vector<SparseTexture*> uninitialized;
        for (const RegisteredEntry& e : m_Entries)
        {
            if (e.Texture != nullptr && e.Texture->HasFeedback() &&
                e.Texture->m_FeedbackUavShaderVisible.IsShaderVisible() &&
                e.Texture->m_FeedbackClearUavCpu.ptr != D3D12_GPU_VIRTUAL_ADDRESS_UNKNOWN)
            {
                eligible.push_back(e);
                if (!e.Texture->m_FeedbackInitialized)
                    uninitialized.push_back(e.Texture);
            }
        }
        if (eligible.empty())
            return false;

        // One-time 0xFF initialization across all newly registered textures so feedback written
        // before a texture's first Resolve slice accumulates validly instead of touching undefined data.
        ClearFeedbackTextures(ctx, shaderVisibleHeap, uninitialized);

        ReadbackSlot& slot = m_Slots[m_NextWriteSlot];
        if (slot.Pending)
            return false;

        const uint32_t n = static_cast<uint32_t>(eligible.size());
        const uint32_t batchCount = (m_MaxTexturesPerCapture == 0u || m_MaxTexturesPerCapture >= n)
            ? n : m_MaxTexturesPerCapture;
        m_NextBatchCursor %= n;

        slot.CapturedEntries.clear();
        slot.CapturedEntries.reserve(batchCount);
        for (uint32_t i = 0u; i < batchCount; ++i)
            slot.CapturedEntries.push_back(eligible[(m_NextBatchCursor + i) % n]);
        m_PendingBatchCursor = (m_NextBatchCursor + batchCount) % n;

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
        if (slot.CapturedEntries.empty())
            return false;

        ctx.FlushResourceBarriers();
        ID3D12GraphicsCommandList* cmdList = ctx.GetCommandList();
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList1> cmdList1;
        if (FAILED(cmdList->QueryInterface(MY_IID_PPV_ARGS(&cmdList1))))
            return false;

        std::vector<D3D12_RESOURCE_BARRIER> barriers;
        barriers.reserve(slot.CapturedEntries.size() * 2u);
        for (const RegisteredEntry& e : slot.CapturedEntries)
        {
            SparseTexture* tex = e.Texture;
            if (tex->m_FeedbackState != D3D12_RESOURCE_STATE_RESOLVE_SOURCE)
            {
                barriers.push_back(CD3DX12_RESOURCE_BARRIER::Transition(
                    tex->m_FeedbackResource.Get(), tex->m_FeedbackState, D3D12_RESOURCE_STATE_RESOLVE_SOURCE));
                tex->m_FeedbackState = D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
            }
            if (tex->m_FeedbackReadbackStates[m_ActiveSlot] != D3D12_RESOURCE_STATE_RESOLVE_DEST)
            {
                barriers.push_back(CD3DX12_RESOURCE_BARRIER::Transition(
                    tex->m_FeedbackReadbackBuffers[m_ActiveSlot].Get(),
                    tex->m_FeedbackReadbackStates[m_ActiveSlot], D3D12_RESOURCE_STATE_RESOLVE_DEST));
                tex->m_FeedbackReadbackStates[m_ActiveSlot] = D3D12_RESOURCE_STATE_RESOLVE_DEST;
            }
        }
        if (!barriers.empty())
            cmdList->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());

        barriers.clear();
        std::vector<SparseTexture*> resolvedTextures;
        resolvedTextures.reserve(slot.CapturedEntries.size());
        for (const RegisteredEntry& e : slot.CapturedEntries)
        {
            SparseTexture* tex = e.Texture;
            cmdList1->ResolveSubresourceRegion(
                tex->m_FeedbackReadbackBuffers[m_ActiveSlot].Get(), 0u, 0u, 0u,
                tex->m_FeedbackResource.Get(), 0u, nullptr,
                DXGI_FORMAT_R8_UINT, D3D12_RESOLVE_MODE_DECODE_SAMPLER_FEEDBACK);
            barriers.push_back(CD3DX12_RESOURCE_BARRIER::Transition(
                tex->m_FeedbackResource.Get(), D3D12_RESOURCE_STATE_RESOLVE_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
            tex->m_FeedbackState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            resolvedTextures.push_back(tex);
        }
        cmdList->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());

        // Clear after Resolve so textures outside the current time-slice retain accumulated
        // MIN_MIP feedback (e.g., from cached VSM shadow page renders) until their slice runs.
        ClearFeedbackTextures(ctx, m_ActiveShaderVisibleHeap, resolvedTextures);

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
            slot.CapturedEntries.clear();
        }
        m_HasActiveCapture = m_ActiveResolved = false;
        m_ActiveSlot = UINT32_MAX;
        m_ActiveShaderVisibleHeap = nullptr;
    }

    bool FeedbackCollector::PollCompletedFeedback(std::vector<FeedbackReadbackResult>& outResults)
    {
        outResults.clear();
        while (m_Slots[m_NextReadSlot].Pending)
        {
            ReadbackSlot& slot = m_Slots[m_NextReadSlot];
            if (!Graphics::g_CommandManager.IsFenceComplete(slot.FenceValue))
                break;

            for (const RegisteredEntry& e : slot.CapturedEntries)
            {
                SparseTexture* tex = e.Texture;
                ID3D12Resource* rb = (tex != nullptr && tex->HasFeedback())
                    ? tex->m_FeedbackReadbackBuffers[m_NextReadSlot].Get() : nullptr;
                const FeedbackGridDesc grid = tex ? tex->GetFeedbackGrid() : FeedbackGridDesc{};
                const size_t bytes = static_cast<size_t>(grid.GridWidth) * grid.GridHeight;
                if (rb == nullptr || bytes == 0u)
                    continue;

                const D3D12_RANGE readRange = { 0u, bytes };
                const D3D12_RANGE noWrite = { 0u, 0u };
                void* mapped = nullptr;
                if (SUCCEEDED(rb->Map(0u, &readRange, &mapped)) && mapped != nullptr)
                {
                    FeedbackReadbackResult r;
                    r.TextureId = e.TextureId;
                    r.Texture = tex;
                    r.Grid = grid;
                    r.MinMipData.assign(static_cast<const uint8_t*>(mapped), static_cast<const uint8_t*>(mapped) + bytes);
                    rb->Unmap(0u, &noWrite);

                    ResolveMinMipPageRequests(
                        tex->GetTilingLayout(), grid.RegionWidthTexels, grid.RegionHeightTexels,
                        r.MinMipData.data(), r.MinMipData.size(), r.RequestedTiles);
                    outResults.push_back(std::move(r));
                }
            }

            slot = {};
            m_NextReadSlot = (m_NextReadSlot + 1u) % kFeedbackReadbackSlotCount;
        }
        return !outResults.empty();
    }
}
