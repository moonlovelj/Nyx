#include "VirtualShadowMap.h.slang"
#include "../../Shared/VirtualShadowMapCullShared.h"

StructuredBuffer<VsmShadowView> g_VsmShadowViews;
StructuredBuffer<DirectionalVsmAddressGpu> g_DirectionalVsmAddresses;
ByteAddressBuffer g_VsmPageRequestMask;
StructuredBuffer<uint> g_VsmPreviousToCurrentViewIds;
StructuredBuffer<VsmInvalidationPageRange> g_VsmInvalidationPageRanges;
StructuredBuffer<uint> g_VsmEmptyPhysicalPagesSRV;
StructuredBuffer<VsmEvictionCandidate> g_VsmEvictionCandidatesSRV;
ByteAddressBuffer g_VsmPhysicalPageUsedMaskSRV;
StructuredBuffer<VsmPageRenderRequest> g_VsmPageRenderRequestsSRV;
ByteAddressBuffer g_VsmPageManagementCountersSRV;
ByteAddressBuffer g_VsmCullCounters;
ByteAddressBuffer g_VsmStreamingIncompletePages;

RWStructuredBuffer<uint> g_VsmCurrentPageTable;
RWStructuredBuffer<VsmPhysicalPageMetadata> g_VsmPhysicalPageMetadataUAV;
RWStructuredBuffer<VsmPhysicalPageView> g_VsmPhysicalPageViewsUAV;
RWStructuredBuffer<uint> g_VsmEmptyPhysicalPagesUAV;
RWStructuredBuffer<VsmEvictionCandidate> g_VsmEvictionCandidatesUAV;
RWStructuredBuffer<VsmPageRenderRequest> g_VsmPageRenderRequests;
RWByteAddressBuffer g_VsmPhysicalPageUsedMaskUAV;
RWByteAddressBuffer g_VsmPageManagementCounters;

struct VsmPageManagementConstants
{
    uint FrameNumber;
    uint ViewCount;
    uint PreviousViewCount;
    uint AllocationClass;
    uint InvalidationCount;
    uint InvalidateAllViews;
    uint StreamingRetryBudget;
    uint StreamingUploadVersion;
};

struct MarkPhysicalPageRenderedConstants
{
    uint FirstRenderRequestIndex;
    uint RenderRequestCount;
    uint AddressType;
    uint RequireCullSuccess;
    uint StreamingUploadVersion;
};

struct MarkVsmViewDirtyConstants
{
    uint ViewId;
};

ConstantBuffer<VsmPageManagementConstants> g_VsmPageManagement;
ConstantBuffer<MarkPhysicalPageRenderedConstants> g_MarkPhysicalPageRendered;
ConstantBuffer<MarkVsmViewDirtyConstants> g_MarkVsmViewDirty;

uint GetRequestedPageTableIndex(uint wordIndex, uint bitIndex)
{
    return wordIndex * VSM_REQUEST_MASK_WORD_BITS + bitIndex;
}

bool IsCoarseFallbackView(VsmShadowView shadowView)
{
    return (shadowView.Flags & VSM_SHADOW_VIEW_FLAG_COARSE_FALLBACK) != 0u;
}

bool ShouldProcessView(VsmShadowView shadowView)
{
    bool processCoarse = g_VsmPageManagement.AllocationClass == VSM_PAGE_ALLOCATION_CLASS_COARSE;
    return IsCoarseFallbackView(shadowView) == processCoarse;
}

bool TryGetRequestedVirtualPage(VsmShadowView shadowView, uint pageTableIndex, out int2 virtualPage)
{
    if (shadowView.AddressType == VSM_ADDRESS_TYPE_DIRECTIONAL_CLIPMAP)
    {
        DirectionalVsmAddressGpu addressData = g_DirectionalVsmAddresses[shadowView.AddressDataIndex];
        virtualPage = GetDirectionalVsmGlobalPage(pageTableIndex, addressData);
        return true;
    }

    if (shadowView.AddressType == VSM_ADDRESS_TYPE_LOCAL_PERSPECTIVE)
    {
        virtualPage = int2(GetVsmPageTableCoord(pageTableIndex));
        return true;
    }

    virtualPage = int2(0);
    return false;
}

VsmPhysicalPageMetadata MakePhysicalPageMetadata(uint viewId, VsmShadowView shadowView, int2 virtualPage)
{
    VsmPhysicalPageMetadata metadata = {};
    metadata.StableShadowMapId = shadowView.StableShadowMapId;
    metadata.AddressGeneration = shadowView.AddressGeneration;
    metadata.AddressType = shadowView.AddressType;
    metadata.Layer = shadowView.Layer;
    metadata.VirtualPage = virtualPage;
    metadata.Flags = VSM_PHYSICAL_PAGE_METADATA_VALID;
    metadata.LastRequestedFrame = g_VsmPageManagement.FrameNumber;
    metadata.OwnerViewId = viewId;
    return metadata;
}

bool TryClaimPhysicalPage(uint physicalPageIndex)
{
    uint wordIndex = physicalPageIndex >> VSM_REQUEST_MASK_WORD_LOG2;
    uint bitMask = 1u << (physicalPageIndex & VSM_REQUEST_MASK_WORD_BIT_MASK);

    uint previousMask;
    g_VsmPhysicalPageUsedMaskUAV.InterlockedOr(wordIndex * sizeof(uint), bitMask, previousMask);
    return (previousMask & bitMask) == 0u;
}

void AppendRenderRequest(uint viewId, uint pageTableIndex, uint physicalPageIndex, uint flags)
{
    uint renderRequestIndex;
    g_VsmPageManagementCounters.InterlockedAdd(VSM_RENDER_REQUEST_COUNT_OFFSET, 1u, renderRequestIndex);
    if (renderRequestIndex >= VSM_PHYSICAL_PAGE_CAPACITY)
        return;

    VsmPageRenderRequest renderRequest;
    renderRequest.ViewId = viewId;
    renderRequest.PageTableIndex = pageTableIndex;
    renderRequest.PhysicalPageIndex = physicalPageIndex;
    renderRequest.Flags = flags;
    g_VsmPageRenderRequests[renderRequestIndex] = renderRequest;
}

bool TryGetCachedPageTableIndex(VsmShadowView shadowView, int2 virtualPage, out uint pageTableIndex)
{
    pageTableIndex = 0u;
    uint2 pageTableCoord;
    if (shadowView.AddressType == VSM_ADDRESS_TYPE_DIRECTIONAL_CLIPMAP)
    {
        DirectionalVsmAddressGpu addressData = g_DirectionalVsmAddresses[shadowView.AddressDataIndex];
        if (!IsVsmPageInsideWindow(virtualPage, addressData.AddressAndWindowOriginPage.zw))
            return false;

        pageTableCoord = GetVsmPageTableCoord(virtualPage);
    }
    else if (shadowView.AddressType == VSM_ADDRESS_TYPE_LOCAL_PERSPECTIVE)
    {
        if (any(virtualPage < int2(0)) || any(virtualPage >= int2(VSM_PAGE_TABLE_DIM)))
            return false;

        pageTableCoord = uint2(virtualPage);
    }
    else
    {
        return false;
    }

    pageTableIndex = GetVsmPageTableIndex(pageTableCoord);
    return IsVsmPageRequested(g_VsmPageRequestMask, shadowView, pageTableCoord);
}

bool TryAcquireStreamingRetry()
{
    uint budget = g_VsmPageManagement.StreamingRetryBudget;
    if (budget == 0u)
        return false;

    uint count = WaveActiveCountBits(true);
    uint rank = WavePrefixCountBits(true);
    uint firstTicket = budget;
    if (WaveIsFirstLane())
    {
        if (g_VsmPageManagementCounters.Load(VSM_STREAMING_RETRY_PAGE_COUNT_OFFSET) < budget)
        {
            g_VsmPageManagementCounters.InterlockedAdd(
                VSM_STREAMING_RETRY_PAGE_COUNT_OFFSET, count, firstTicket);
        }
    }

    firstTicket = WaveReadLaneFirst(firstTicket);
    return firstTicket + rank < budget;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void reuseCachedPhysicalPages(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    uint physicalPageIndex = dispatchThreadId.x;
    if (physicalPageIndex >= VSM_PHYSICAL_PAGE_CAPACITY)
        return;

    // Rotate admission order so a persistent missing region does not always win.
    physicalPageIndex = (physicalPageIndex + g_VsmPageManagement.FrameNumber *
        max(g_VsmPageManagement.StreamingRetryBudget, 1u)) % VSM_PHYSICAL_PAGE_CAPACITY;

    VsmPhysicalPageMetadata metadata = g_VsmPhysicalPageMetadataUAV[physicalPageIndex];
    if ((metadata.Flags & VSM_PHYSICAL_PAGE_METADATA_VALID) == 0u)
        return;

    if (metadata.OwnerViewId >= g_VsmPageManagement.PreviousViewCount)
    {
        metadata.Flags = 0u;
        g_VsmPhysicalPageMetadataUAV[physicalPageIndex] = metadata;
        return;
    }

    uint viewId = g_VsmPreviousToCurrentViewIds[metadata.OwnerViewId];
    if (viewId >= g_VsmPageManagement.ViewCount)
    {
        metadata.Flags = 0u;
        g_VsmPhysicalPageMetadataUAV[physicalPageIndex] = metadata;
        return;
    }

    VsmShadowView shadowView = g_VsmShadowViews[viewId];
    if (!IsVsmPhysicalPageOwnedByView(metadata, shadowView))
    {
        metadata.Flags = 0u;
        g_VsmPhysicalPageMetadataUAV[physicalPageIndex] = metadata;
        return;
    }

    metadata.OwnerViewId = viewId;
    metadata.Flags &= ~VSM_PHYSICAL_PAGE_METADATA_DYNAMIC_INVALIDATED_THIS_FRAME;
    // Apply before the request/window test, so dormant LRU pages cannot retain stale depth.
    bool isRendered = (metadata.Flags & VSM_PHYSICAL_PAGE_METADATA_RENDERED) != 0u;
    bool dirty = (metadata.Flags & VSM_PHYSICAL_PAGE_METADATA_DIRTY) != 0u;
    if (isRendered && !dirty)
    {
        bool invalidated = g_VsmPageManagement.InvalidateAllViews != 0u;
        for (uint i = 0u; i < g_VsmPageManagement.InvalidationCount; ++i)
        {
            VsmInvalidationPageRange range =
                g_VsmInvalidationPageRanges[viewId * g_VsmPageManagement.InvalidationCount + i];
            if (all(metadata.VirtualPage >= range.MinVirtualPage) && all(metadata.VirtualPage <= range.MaxVirtualPage))
            {
                invalidated = true;
                break;
            }
        }
        if (invalidated)
        {
            uint unused;
            g_VsmPageManagementCounters.InterlockedAdd(VSM_MARKED_DIRTY_PAGE_COUNT_OFFSET, 1u, unused);
            metadata.Flags |= VSM_PHYSICAL_PAGE_METADATA_DIRTY | VSM_PHYSICAL_PAGE_METADATA_DYNAMIC_INVALIDATED_THIS_FRAME;
        }
    }
    g_VsmPhysicalPageMetadataUAV[physicalPageIndex] = metadata;

    bool streamingIncomplete = (metadata.Flags & VSM_PHYSICAL_PAGE_METADATA_STREAMING_INCOMPLETE) != 0u;
    if (streamingIncomplete)
    {
        uint unused;
        g_VsmPageManagementCounters.InterlockedAdd(VSM_STREAMING_PENDING_PAGE_COUNT_OFFSET, 1u, unused);
    }

    uint pageTableIndex;
    if (!TryGetCachedPageTableIndex(shadowView, metadata.VirtualPage, pageTableIndex) ||
        !TryClaimPhysicalPage(physicalPageIndex))
    {
        return;
    }

    bool needsRender = !isRendered || (metadata.Flags & VSM_PHYSICAL_PAGE_METADATA_DIRTY) != 0u;
    // Incomplete depth remains usable. Only successful redraws advance the
    // checked upload version, so budget deferral and dormant pages retain work.
    if (!needsRender && streamingIncomplete &&
        metadata.LastStreamingUploadVersion != g_VsmPageManagement.StreamingUploadVersion)
        needsRender = TryAcquireStreamingRetry();

    metadata.LastRequestedFrame = g_VsmPageManagement.FrameNumber;
    g_VsmPhysicalPageMetadataUAV[physicalPageIndex] = metadata;
    g_VsmCurrentPageTable[shadowView.PageTableBase + pageTableIndex] =
        EncodeVsmPageTableEntry(physicalPageIndex, 0u);

    uint originalValue;
    if (needsRender)
    {
        uint renderRequestFlags = isRendered ? VSM_PAGE_RENDER_REQUEST_HISTORY_VALID : 0u;
        AppendRenderRequest(viewId, pageTableIndex, physicalPageIndex, renderRequestFlags);

        if (isRendered)
        {
            g_VsmPageManagementCounters.InterlockedAdd(
                VSM_HISTORY_VALID_REQUEST_COUNT_OFFSET,
                1u,
                originalValue);
        }
    }
    else
    {
        g_VsmPageManagementCounters.InterlockedAdd(VSM_CACHE_HIT_PAGE_COUNT_OFFSET, 1u, originalValue);
    }

    g_VsmPageManagementCounters.InterlockedAdd(VSM_REUSED_PAGE_COUNT_OFFSET, 1u, originalValue);
    if (IsCoarseFallbackView(shadowView))
    {
        g_VsmPageManagementCounters.InterlockedAdd(
            VSM_COARSE_MAPPED_PAGE_COUNT_OFFSET,
            1u,
            originalValue);
    }
}

uint BuildVsmEvictionAgeKey(uint lastRequestedFrame)
{
    uint age = min(g_VsmPageManagement.FrameNumber - lastRequestedFrame, VSM_EVICTION_AGE_MASK);
    return VSM_EVICTION_AGE_VALID_BIT | age;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void buildPhysicalPageAllocationLists(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    uint physicalPageIndex = dispatchThreadId.x;
    if (physicalPageIndex >= VSM_PHYSICAL_PAGE_CAPACITY)
        return;

    uint wordIndex = physicalPageIndex >> VSM_REQUEST_MASK_WORD_LOG2;
    uint bitMask = 1u << (physicalPageIndex & VSM_REQUEST_MASK_WORD_BIT_MASK);
    if ((g_VsmPhysicalPageUsedMaskSRV.Load(wordIndex * sizeof(uint)) & bitMask) != 0u)
        return;

    VsmPhysicalPageMetadata metadata = g_VsmPhysicalPageMetadataUAV[physicalPageIndex];
    uint pageIndex;
    if ((metadata.Flags & VSM_PHYSICAL_PAGE_METADATA_VALID) == 0u)
    {
        g_VsmPageManagementCounters.InterlockedAdd(VSM_EMPTY_PAGE_COUNT_OFFSET, 1u, pageIndex);
        g_VsmEmptyPhysicalPagesUAV[pageIndex] = physicalPageIndex;
    }
    else
    {
        g_VsmPageManagementCounters.InterlockedAdd(VSM_EVICTION_CANDIDATE_COUNT_OFFSET, 1u, pageIndex);

        VsmEvictionCandidate candidate;
        candidate.PhysicalPageIndex = physicalPageIndex;
        candidate.EvictionAgeKey = BuildVsmEvictionAgeKey(metadata.LastRequestedFrame);
        g_VsmEvictionCandidatesUAV[pageIndex] = candidate;
    }
}

uint AllocatePhysicalPage(out bool evicted)
{
    evicted = false;

    uint pageIndex;
    g_VsmPageManagementCounters.InterlockedAdd(VSM_EMPTY_PAGE_READ_OFFSET, 1u, pageIndex);
    if (pageIndex < g_VsmPageManagementCounters.Load(VSM_EMPTY_PAGE_COUNT_OFFSET))
        return g_VsmEmptyPhysicalPagesSRV[pageIndex];

    g_VsmPageManagementCounters.InterlockedAdd(VSM_EVICTION_CANDIDATE_READ_OFFSET, 1u, pageIndex);
    if (pageIndex < g_VsmPageManagementCounters.Load(VSM_EVICTION_CANDIDATE_COUNT_OFFSET))
    {
        evicted = true;
        return g_VsmEvictionCandidatesSRV[pageIndex].PhysicalPageIndex;
    }

    return VSM_INVALID_PHYSICAL_PAGE;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void allocateNewPages(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    uint wordIndex = dispatchThreadId.x;
    uint viewId = dispatchThreadId.y;
    if (wordIndex >= VSM_REQUEST_MASK_WORD_COUNT_PER_VIEW)
        return;

    VsmShadowView shadowView = g_VsmShadowViews[viewId];
    if (!ShouldProcessView(shadowView))
        return;

    uint requestWord = g_VsmPageRequestMask.Load(GetVsmRequestMaskWordByteAddress(shadowView, wordIndex));
    while (requestWord != 0u)
    {
        uint bitIndex = firstbitlow(requestWord);
        requestWord &= requestWord - 1u;

        uint pageTableIndex = GetRequestedPageTableIndex(wordIndex, bitIndex);
        uint pageTableEntryIndex = shadowView.PageTableBase + pageTableIndex;
        if (IsVsmPageTableEntryValid(g_VsmCurrentPageTable[pageTableEntryIndex]))
            continue;

        int2 virtualPage;
        if (!TryGetRequestedVirtualPage(shadowView, pageTableIndex, virtualPage))
            continue;

        bool evicted;
        uint physicalPageIndex = AllocatePhysicalPage(evicted);
        if (physicalPageIndex == VSM_INVALID_PHYSICAL_PAGE)
        {
            uint originalValue;
            g_VsmPageManagementCounters.InterlockedAdd(VSM_OVERFLOW_PAGE_COUNT_OFFSET, 1u, originalValue);
            if (IsCoarseFallbackView(shadowView))
            {
                g_VsmPageManagementCounters.InterlockedAdd(
                    VSM_COARSE_OVERFLOW_PAGE_COUNT_OFFSET,
                    1u,
                    originalValue);
            }
            continue;
        }

        g_VsmPhysicalPageMetadataUAV[physicalPageIndex] = MakePhysicalPageMetadata(viewId, shadowView, virtualPage);
        g_VsmCurrentPageTable[pageTableEntryIndex] = EncodeVsmPageTableEntry(physicalPageIndex, 0u);
        AppendRenderRequest(viewId, pageTableIndex, physicalPageIndex, 0u);

        uint originalValue;
        g_VsmPageManagementCounters.InterlockedAdd(VSM_NEW_PAGE_COUNT_OFFSET, 1u, originalValue);
        if (evicted)
        {
            g_VsmPageManagementCounters.InterlockedAdd(VSM_EVICTED_PAGE_COUNT_OFFSET, 1u, originalValue);
        }

        if (IsCoarseFallbackView(shadowView))
        {
            g_VsmPageManagementCounters.InterlockedAdd(
                VSM_COARSE_MAPPED_PAGE_COUNT_OFFSET,
                1u,
                originalValue);
        }
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void markViewDirty(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    uint physicalPageIndex = dispatchThreadId.x;
    if (physicalPageIndex >= VSM_PHYSICAL_PAGE_CAPACITY)
        return;

    VsmShadowView shadowView = g_VsmShadowViews[g_MarkVsmViewDirty.ViewId];
    VsmPhysicalPageMetadata metadata = g_VsmPhysicalPageMetadataUAV[physicalPageIndex];
    bool isRendered = (metadata.Flags & VSM_PHYSICAL_PAGE_METADATA_RENDERED) != 0u;
    bool isDirty = (metadata.Flags & VSM_PHYSICAL_PAGE_METADATA_DIRTY) != 0u;
    if (!IsVsmPhysicalPageOwnedByView(metadata, shadowView) || !isRendered || isDirty)
        return;

    metadata.Flags |= VSM_PHYSICAL_PAGE_METADATA_DIRTY;
    g_VsmPhysicalPageMetadataUAV[physicalPageIndex] = metadata;

    uint originalValue;
    g_VsmPageManagementCounters.InterlockedAdd(VSM_MARKED_DIRTY_PAGE_COUNT_OFFSET, 1u, originalValue);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void markPhysicalPageRendered(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    if (dispatchThreadId.x >= g_MarkPhysicalPageRendered.RenderRequestCount)
        return;

    uint renderRequestIndex = g_MarkPhysicalPageRendered.FirstRenderRequestIndex + dispatchThreadId.x;
    uint renderRequestCount = g_VsmPageManagementCountersSRV.Load(VSM_RENDER_REQUEST_COUNT_OFFSET);
    if (renderRequestIndex >= renderRequestCount)
        return;

    VsmPageRenderRequest request = g_VsmPageRenderRequestsSRV[renderRequestIndex];
    if (request.PhysicalPageIndex >= VSM_PHYSICAL_PAGE_CAPACITY)
        return;

    VsmShadowView shadowView = g_VsmShadowViews[request.ViewId];
    if (g_MarkPhysicalPageRendered.AddressType != VSM_ADDRESS_TYPE_INVALID &&
        shadowView.AddressType != g_MarkPhysicalPageRendered.AddressType)
    {
        return;
    }

    VsmPhysicalPageView pageView = g_VsmPhysicalPageViewsUAV[request.PhysicalPageIndex];
    if (pageView.PhysicalPageIndex != request.PhysicalPageIndex || pageView.ViewId != request.ViewId)
        return;

    VsmPhysicalPageMetadata metadata = g_VsmPhysicalPageMetadataUAV[request.PhysicalPageIndex];
    if (g_MarkPhysicalPageRendered.RequireCullSuccess != 0u &&
        g_VsmCullCounters.Load(VSM_CULL_OVERFLOW_COUNT_OFFSET) != 0u)
    {
        // The pool was cleared before culling; partial depth must not become a cache hit.
        metadata.Flags |= VSM_PHYSICAL_PAGE_METADATA_DIRTY;
        g_VsmPhysicalPageMetadataUAV[request.PhysicalPageIndex] = metadata;
        return;
    }
    metadata.Flags |= VSM_PHYSICAL_PAGE_METADATA_RENDERED;
    metadata.LastStreamingUploadVersion = g_MarkPhysicalPageRendered.StreamingUploadVersion;
    metadata.Flags &= ~(VSM_PHYSICAL_PAGE_METADATA_DIRTY | VSM_PHYSICAL_PAGE_METADATA_STREAMING_INCOMPLETE);
    uint physicalPageBit = 1u << (request.PhysicalPageIndex & 31u);
    if ((g_VsmStreamingIncompletePages.Load((request.PhysicalPageIndex >> 5u) * sizeof(uint)) & physicalPageBit) != 0u)
        metadata.Flags |= VSM_PHYSICAL_PAGE_METADATA_STREAMING_INCOMPLETE;
    g_VsmPhysicalPageMetadataUAV[request.PhysicalPageIndex] = metadata;

    pageView.PrevViewProjRow0 = pageView.ViewProjRow0;
    pageView.PrevViewProjRow1 = pageView.ViewProjRow1;
    pageView.PrevViewProjRow2 = pageView.ViewProjRow2;
    pageView.PrevViewProjRow3 = pageView.ViewProjRow3;
    g_VsmPhysicalPageViewsUAV[request.PhysicalPageIndex] = pageView;
}
