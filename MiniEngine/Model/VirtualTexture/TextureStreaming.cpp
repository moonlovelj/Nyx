#include "TextureStreaming.h"

#include "Model.h"
#include "Renderer.h"
#include "CommandContext.h"
#include "CommandListManager.h"
#include "EngineTuning.h"
#include "GraphicsCore.h"
#include "Math/Common.h"
#include "TemporalEffects.h"
#include "Util/CommandLineArg.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace TextureStreaming
{
    namespace
    {
        using Clock = std::chrono::steady_clock;
        using MemoryPressure = Graphics::VideoMemoryPressure;

        // Core pipeline constants (not derivable from runtime tuning vars)
        constexpr uint32_t kDefaultTilesPerHeap = 1024u;              // 64 MiB per heap chunk (1024 * 64 KiB)
        constexpr uint32_t kDefaultMaxUploadsPerFrame = 128u;         // 8 MiB/frame upload cap
        constexpr uint32_t kDefaultMaxFeedbackTexturesPerFrame = 256u;
        constexpr uint32_t kMaxTileRelocationsPerFrame = 64u;         // 4 MiB GPU scratch buffer (64 * 64 KiB)
        constexpr uint32_t kPass1MaxTilesPerTexture = 32u;            // Prevents 1 texture from starving coarser mips
        constexpr uint32_t kUploadStagingSlotCount = 1536u;           // 96 MiB persistently mapped upload staging ring
        constexpr float    kMaxAdaptiveMipBias = 4.0f;
        constexpr uint32_t kFailedTileRetryCooldownFrames = 30u;

        // All VRAM-pressure-dependent streaming policies in one table
        struct PressurePolicy
        {
            uint32_t ColdEvictAgeFrames;     // Frame age before proactive cold eviction
            uint32_t MinUnusedCollections;   // Consecutive empty feedback cycles required
            uint32_t ProactiveEvictBudget;   // Step A cold unmap budget per frame
            uint32_t CompactionMarginHeaps;  // Spare headroom (in heaps) before draining
            uint32_t EmptyHeapRetireSeconds; // Delay before retiring an empty heap
            uint32_t MaxRetiresPerFrame;     // Max empty heaps retired / destroyed per frame
            float    BiasDeltaPerFrame;      // Adaptive Mip Bias step (negative = relax, positive = raise)
        };

        constexpr PressurePolicy kPressurePolicies[3] = {
            //                     Age  Unused  Proactive  MarginHeaps  RetireSec  MaxRetires  BiasDelta
            /* Ample      */ {     60u,    2u,       256u,          2u,        2u,         1u,   -0.005f },
            /* Tight      */ {     16u,    1u,       256u,          0u,        1u,         2u,    0.040f },
            /* OverBudget */ {      0u,    1u,       512u,          0u,        0u,         4u,    0.100f },
        };

        constexpr const PressurePolicy& GetPressurePolicy(MemoryPressure pressure)
        {
            switch (pressure)
            {
            case MemoryPressure::Tight:      return kPressurePolicies[1];
            case MemoryPressure::OverBudget: return kPressurePolicies[2];
            case MemoryPressure::Ample:
            default:                         return kPressurePolicies[0];
            }
        }

        constexpr uint32_t ComputeMaxPendingIoReads(uint32_t maxUploadsPerFrame)
        {
            return std::clamp(maxUploadsPerFrame * 4u, 128u, 512u);
        }

        struct TileSlotRef
        {
            uint16_t HeapIdx = UINT16_MAX;
            uint16_t SlotIdx = UINT16_MAX;
            bool IsValid() const { return HeapIdx != UINT16_MAX && SlotIdx != UINT16_MAX; }
        };

        struct ResidentRef
        {
            uint32_t TexIdx = UINT32_MAX;
            uint32_t FlatIdx = UINT32_MAX;
            bool IsValid() const { return TexIdx != UINT32_MAX && FlatIdx != UINT32_MAX; }
        };

        struct HeapChunk
        {
            Microsoft::WRL::ComPtr<D3D12MA::Allocation> Allocation;
            std::vector<uint16_t> FreeSlots;
            std::vector<ResidentRef> SlotOwners;
            uint32_t PendingDeferredCount = 0u;
            Clock::time_point EmptySince{};
            uint64_t RetireFence = 0u;
            Microsoft::WRL::ComPtr<D3D12MA::Allocation> RetiredAllocation;
            bool Draining = false;

            ID3D12Heap* GetHeap() const { return Allocation != nullptr ? Allocation->GetHeap() : nullptr; }
            bool IsActive() const { return Allocation != nullptr; }
            size_t EffectiveFreeSlotCount() const { return FreeSlots.size() + PendingDeferredCount; }
            uint32_t LiveTileCount(uint32_t tilesPerHeap) const
            {
                const size_t freeAndDeferred = FreeSlots.size() + PendingDeferredCount;
                return (IsActive() && freeAndDeferred < tilesPerHeap)
                    ? static_cast<uint32_t>(tilesPerHeap - freeAndDeferred)
                    : 0u;
            }
            bool IsCompletelyEmpty(uint32_t tilesPerHeap) const
            {
                return IsActive() && FreeSlots.size() == tilesPerHeap && PendingDeferredCount == 0u;
            }
        };

        // Dynamic chunked physical page pool, background ReadTile + LZ4 I/O workers, time-sliced LRU
        // eviction with VRAM-pressure watermarks, fence-gated slot/heap reclamation, and SceneGeneration filtering.
        struct TextureStreamer
        {
            enum class TileState : uint8_t { Unmapped, QueuedOrReading, ReadyToUpload, Mapped };
            using StagingBufferPtr = std::unique_ptr<std::array<uint8_t, kTileStagingBufferBytes>>;

            struct ManagedTile
            {
                uint16_t TileX = 0u;
                uint16_t TileY = 0u;
                TileSlotRef Slot = {};
                uint8_t MipLevel = 0u;
                TileState State = TileState::Unmapped;
                uint32_t ResidentIndex = UINT32_MAX;
                uint32_t ColdResidentIndex = UINT32_MAX;
                uint32_t ActiveListIndex = UINT32_MAX;
                uint32_t UnusedCollections = 0u;
                uint64_t LastUsedFrame = 0u;
                uint64_t LastTouchedTick = 0u;
                uint64_t RetryNotBeforeFrame = 0u;

                VirtualTileCoord GetCoord() const { return { MipLevel, TileX, TileY }; }
            };
            static_assert(sizeof(ManagedTile) == 56u, "Keep ManagedTile compact for large scenes.");

            struct StagedRelocation
            {
                uint32_t TexIdx = 0u;
                uint32_t FlatIdx = 0u;
                TileSlotRef SrcSlot = {};
                uint32_t ScratchSlotIdx = 0u;
            };

            struct EvictionCandidate
            {
                using Key = std::tuple<bool, uint32_t, uint32_t, uint64_t>;
                Key Priority = {};
                uint32_t TexIdx = 0u;
                uint32_t FlatIdx = 0u;
            };

            struct ManagedTexture
            {
                uint32_t NyxVtTextureId = 0u;
                SparseTexture* Texture = nullptr;
                std::vector<uint32_t> MipTileOffsets;
                std::vector<ManagedTile> Tiles;
                std::vector<uint32_t> ActiveTileIndices; // Tiles in ReadyToUpload or Mapped state
                std::vector<uint8_t> TileResidentFlags;
                std::vector<uint8_t> MinMipCpuData;
                bool MinMipDirty = false;
            };

            struct IoReadRequest
            {
                uint64_t SceneGeneration = 0u;
                std::shared_ptr<const Graphics::NyxVtContainer> Container;
                uint32_t ManagedTexIdx = 0u;
                uint32_t NyxVtTexId = 0u;
                VirtualTileCoord Coord = {};
                uint32_t FlatTileIdx = 0u;
                uint32_t SrcRowPitchBytes = 0u;
                uint32_t DstRowPitchBytes = 0u;
                uint32_t RowCount = 0u;
                uint32_t BoxWidthTexels = 0u;
                uint32_t BoxHeightTexels = 0u;
            };

            struct IoReadResult
            {
                uint64_t SceneGeneration = 0u;
                uint32_t ManagedTexIdx = 0u;
                uint32_t FlatTileIdx = 0u;
                uint32_t UploadSlot = UINT32_MAX;
                uint32_t DstRowPitchBytes = 0u;
                uint32_t BoxWidthTexels = 0u;
                uint32_t BoxHeightTexels = 0u;
                StagingBufferPtr StagingBuffer; // Fallback when UploadStagingBuffer slot is unavailable
                uint32_t ValidBytes = 0u;
                bool Success = false;
            };

            struct ReadyTile
            {
                uint32_t ManagedTexIdx = 0u;
                uint32_t FlatTileIdx = 0u;
                uint32_t UploadSlot = UINT32_MAX;
                uint32_t DstRowPitchBytes = 0u;
                uint32_t BoxWidthTexels = 0u;
                uint32_t BoxHeightTexels = 0u;
                StagingBufferPtr StagingBuffer;
                uint32_t ValidBytes = 0u;
            };

            struct MapOp
            {
                uint32_t TexIdx = 0u;
                uint32_t FlatIdx = 0u;
                TileSlotRef Slot = {};
            };

            struct UploadOp
            {
                uint32_t TexIdx = 0u;
                uint32_t FlatIdx = 0u;
                TileSlotRef Slot = {};
                uint32_t UploadSlot = UINT32_MAX;
                uint32_t DstRowPitchBytes = 0u;
                uint32_t BoxWidthTexels = 0u;
                uint32_t BoxHeightTexels = 0u;
                uint32_t ValidBytes = 0u;
                StagingBufferPtr Buf;
            };

            struct RelocateWriteOp
            {
                uint32_t TexIdx = 0u;
                uint32_t FlatIdx = 0u;
                TileSlotRef DstSlot = {};
                uint32_t ScratchSlotIdx = 0u;
            };

            struct RelocateReadOp
            {
                uint32_t TexIdx = 0u;
                uint32_t FlatIdx = 0u;
                uint32_t ScratchSlotIdx = 0u;
            };

            struct ColdNode
            {
                uint32_t FlatIdx = 0u;
                uint32_t NextNode = UINT32_MAX;
            };

            struct ColdTexGroup
            {
                uint32_t TexIdx = 0u;
                uint32_t HeadNode = UINT32_MAX;
                uint32_t DrainingCount = 0u;
                uint32_t TotalCount = 0u;
                uint32_t MaxUnused = 0u;
            };

            struct ReadyNode
            {
                uint32_t ReadyIdx = 0u;
                uint32_t NextNode = UINT32_MAX;
            };

            struct ReadyTexGroup
            {
                uint32_t TexIdx = 0u;
                uint32_t HeadNode = UINT32_MAX;
                uint32_t HotCount = 0u;
                uint32_t TotalCount = 0u;
                uint32_t MaxHotMip = 0u;
                uint32_t MaxColdMip = 0u;
                uint64_t MaxTouchTick = 0u;
            };

            struct ReadySortEntry
            {
                bool IsHot = false;
                uint8_t MipLevel = 0u;
                uint32_t TexIdx = 0u;
                uint64_t LastTouchedTick = 0u;
                uint32_t ReadyIdx = 0u;
            };

            bool Initialized = false;
            ID3D12Device* Device = nullptr;
            uint32_t TilesPerHeap = kDefaultTilesPerHeap;
            uint32_t MaxTileUploadsPerFrame = kDefaultMaxUploadsPerFrame;
            uint32_t MaxPendingIoReads = ComputeMaxPendingIoReads(kDefaultMaxUploadsPerFrame);
            uint32_t MaxFeedbackTexturesPerFrame = kDefaultMaxFeedbackTexturesPerFrame; // 0 = unlimited
            uint32_t FailedTileRetryCooldownFrames = kFailedTileRetryCooldownFrames;

            std::vector<HeapChunk> Heaps;
            uint32_t ActiveHeapCount = 0u;
            uint32_t TotalFreeSlots = 0u;
            uint32_t AllocatedTiles = 0u;
            uint32_t ResidentTailTiles = 0u;
            HRESULT LastHeapAllocResult = S_OK;

            std::deque<std::pair<TileSlotRef, uint64_t>> DeferredFreeSlots;
            std::vector<TileSlotRef> PendingEvictedThisFrame;

            GpuResource UploadStagingBuffer;
            uint8_t* UploadStagingPtr = nullptr;
            std::vector<uint32_t> FreeUploadSlots;
            std::deque<std::pair<uint32_t, uint64_t>> DeferredUploadSlots;
            std::vector<uint32_t> PendingUploadSlotsThisFrame;
            std::vector<uint32_t> ReclaimedUploadSlotsScratch;

            GpuResource RelocateScratchBuffer;
            std::vector<StagedRelocation> StagedRelocations;

            std::shared_ptr<const Graphics::NyxVtContainer> Container;
            std::vector<ManagedTexture> Textures;
            std::unordered_map<const SparseTexture*, uint32_t> TextureLookup;
            std::vector<ResidentRef> ResidentTiles;
            std::vector<ResidentRef> ColdResidentTiles;
            FeedbackCollector Collector;
            std::vector<ReadyTile> ReadyQueue;

            // Reusable per-frame flat scratch buffers (avoid steady-state heap allocations)
            std::array<std::vector<std::pair<uint32_t, uint32_t>>, kMaxStreamableMips> MipRequestBuckets;
            std::vector<ResidentRef> UnmapsScratch;
            std::vector<UploadOp> UploadsScratch;
            std::vector<MapOp> MapsScratch;
            std::vector<RelocateWriteOp> RelocateWritesScratch;
            std::vector<RelocateReadOp> RelocateReadsScratch;
            std::vector<uint32_t> DirtyMinMipScratch;
            std::vector<uint8_t> MinMipTempScratch;
            std::vector<ReadyTile> RemainingReadyScratch;
            std::vector<EvictionCandidate> DemandVictimsScratch;
            std::vector<uint32_t> TexGroupMapScratch;
            std::vector<ColdNode> ColdNodesScratch;
            std::vector<ColdTexGroup> ColdTexGroupsScratch;
            std::vector<uint32_t> ColdTieBreakScratch;
            std::vector<ReadyNode> ReadyNodesScratch;
            std::vector<ReadyTexGroup> ReadyTexGroupsScratch;
            std::vector<uint32_t> ReadyGroupOrderScratch;
            std::vector<uint32_t> ReadyHotOverflowScratch;
            std::vector<uint32_t> ReadyColdScratch;
            std::vector<ReadySortEntry> ReadySortScratch;
            std::vector<uint32_t> ReadyOrderScratch;
            std::vector<D3D12_TILED_RESOURCE_COORDINATE> TileCoordsScratch;
            std::vector<D3D12_TILE_REGION_SIZE> TileRegionsScratch;
            std::vector<D3D12_TILE_RANGE_FLAGS> TileFlagsScratch;
            std::vector<UINT> TileOffsetsScratch;
            std::vector<UINT> TileCountsScratch;

            mutable std::mutex IoMutex;
            std::condition_variable IoCv;
            std::deque<IoReadRequest> PendingReads;
            std::deque<IoReadResult> CompletedReads;
            std::vector<StagingBufferPtr> StagingPool;
            std::vector<std::thread> Workers;
            uint32_t ActiveWorkerReads = 0u;
            bool StopWorkers = false;

            std::atomic<uint64_t> AtomicSceneGen{ 0u };
            std::atomic<uint32_t> UploadVersion{ 0u };
            uint64_t SceneGeneration = 0u;
            uint64_t FrameCounter = 0u;
            uint64_t TouchTick = 0u;
            Graphics::VideoMemoryPressureBias PressureBias;

            ~TextureStreamer() { Shutdown(); }

            void AddActiveTile(uint32_t texIdx, uint32_t flatIdx)
            {
                ManagedTexture& tex = Textures[texIdx];
                ManagedTile& tile = tex.Tiles[flatIdx];
                if (tile.ActiveListIndex != UINT32_MAX)
                    return;
                tile.ActiveListIndex = static_cast<uint32_t>(tex.ActiveTileIndices.size());
                tex.ActiveTileIndices.push_back(flatIdx);
            }

            void RemoveActiveTile(uint32_t texIdx, uint32_t flatIdx)
            {
                ManagedTexture& tex = Textures[texIdx];
                ManagedTile& tile = tex.Tiles[flatIdx];
                const uint32_t idx = tile.ActiveListIndex;
                if (idx == UINT32_MAX)
                    return;
                ASSERT(idx < tex.ActiveTileIndices.size());
                if (idx + 1u < tex.ActiveTileIndices.size())
                {
                    const uint32_t movedFlat = tex.ActiveTileIndices.back();
                    tex.ActiveTileIndices[idx] = movedFlat;
                    tex.Tiles[movedFlat].ActiveListIndex = idx;
                }
                tex.ActiveTileIndices.pop_back();
                tile.ActiveListIndex = UINT32_MAX;
            }

            void AddColdResidentTile(uint32_t texIdx, uint32_t flatIdx)
            {
                ManagedTile& tile = Textures[texIdx].Tiles[flatIdx];
                if (tile.ColdResidentIndex != UINT32_MAX)
                    return;
                ASSERT(tile.State == TileState::Mapped && tile.UnusedCollections > 0u);
                tile.ColdResidentIndex = static_cast<uint32_t>(ColdResidentTiles.size());
                ColdResidentTiles.push_back({ texIdx, flatIdx });
            }

            void RemoveColdResidentTile(uint32_t texIdx, uint32_t flatIdx)
            {
                ManagedTile& tile = Textures[texIdx].Tiles[flatIdx];
                const uint32_t idx = tile.ColdResidentIndex;
                if (idx == UINT32_MAX)
                    return;
                ASSERT(idx < ColdResidentTiles.size());
                if (idx + 1u < ColdResidentTiles.size())
                {
                    const ResidentRef moved = ColdResidentTiles.back();
                    ColdResidentTiles[idx] = moved;
                    Textures[moved.TexIdx].Tiles[moved.FlatIdx].ColdResidentIndex = idx;
                }
                ColdResidentTiles.pop_back();
                tile.ColdResidentIndex = UINT32_MAX;
            }

            void ReleaseUploadSlot(uint32_t slot)
            {
                if (slot == UINT32_MAX)
                    return;
                std::lock_guard<std::mutex> lock(IoMutex);
                FreeUploadSlots.push_back(slot);
            }

            void CopyStagedTile(
                CommandContext& ctx,
                const SparseTexture& texture,
                uint32_t mip,
                uint32_t tileX,
                uint32_t tileY,
                uint32_t uploadSlot,
                uint32_t dstRowPitch,
                uint32_t boxWidthTexels,
                uint32_t boxHeightTexels)
            {
                const D3D12_TILE_SHAPE& shape = texture.GetTilingLayout().StandardTileShape;
                D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
                srcLoc.pResource = UploadStagingBuffer.GetResource();
                srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                srcLoc.PlacedFootprint.Offset = static_cast<UINT64>(uploadSlot) * kTileStagingBufferBytes;
                srcLoc.PlacedFootprint.Footprint = {
                    texture.GetGpuFormat(), boxWidthTexels, boxHeightTexels, 1u, dstRowPitch
                };

                D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
                dstLoc.pResource = const_cast<ID3D12Resource*>(texture.GetResource());
                dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dstLoc.SubresourceIndex = mip;

                const D3D12_BOX srcBox = { 0u, 0u, 0u, boxWidthTexels, boxHeightTexels, 1u };
                ctx.GetCommandList()->CopyTextureRegion(
                    &dstLoc, tileX * shape.WidthInTexels, tileY * shape.HeightInTexels, 0u, &srcLoc, &srcBox);
            }

            void ReleaseStaging(StagingBufferPtr buf)
            {
                if (buf == nullptr) return;
                std::lock_guard<std::mutex> lock(IoMutex);
                if (StagingPool.size() < static_cast<size_t>(MaxPendingIoReads) + MaxTileUploadsPerFrame)
                    StagingPool.push_back(std::move(buf));
            }

            uint16_t AllocateHeapChunk()
            {
                if (Device == nullptr || TilesPerHeap == 0u || TilesPerHeap > UINT16_MAX)
                    return UINT16_MAX;

                uint32_t idx = 0u;
                while (idx < Heaps.size() && (Heaps[idx].IsActive() || Heaps[idx].RetireFence != 0u))
                    ++idx;
                if (idx >= UINT16_MAX)
                    return UINT16_MAX;

                const std::wstring heapName = L"VT Physical Page Pool Heap #" + std::to_wstring(idx);
                Microsoft::WRL::ComPtr<D3D12MA::Allocation> allocation;
                const HRESULT hr = Detail::CreateDefaultTextureTileHeap(
                    Device,
                    TilesPerHeap,
                    ::GpuMemoryPool::VtPhysicalTilePool,
                    allocation,
                    heapName.c_str());
                if (FAILED(hr))
                {
                    if (hr != LastHeapAllocResult)
                        Utility::Printf("TextureStreaming: heap chunk allocation failed (0x%08X)\n", hr);
                    LastHeapAllocResult = hr;
                    return UINT16_MAX;
                }
                ASSERT(allocation != nullptr && allocation->GetHeap() != nullptr && allocation->GetOffset() == 0u,
                    "VtPhysicalTilePool (ALWAYS_COMMITTED) must allocate a dedicated ID3D12Heap at offset 0.");
                LastHeapAllocResult = S_OK;
#ifndef RELEASE
                allocation->GetHeap()->SetName(heapName.c_str());
#endif

                if (idx == Heaps.size())
                    Heaps.emplace_back();
                HeapChunk& chunk = Heaps[idx];
                chunk.Allocation = std::move(allocation);
                chunk.FreeSlots.resize(TilesPerHeap);
                for (uint32_t i = 0u; i < TilesPerHeap; ++i)
                    chunk.FreeSlots[i] = static_cast<uint16_t>(TilesPerHeap - 1u - i);
                chunk.SlotOwners.assign(TilesPerHeap, ResidentRef{});
                chunk.PendingDeferredCount = 0u;
                chunk.EmptySince = Clock::now();
                chunk.Draining = false;
                ++ActiveHeapCount;
                TotalFreeSlots += TilesPerHeap;
                return static_cast<uint16_t>(idx);
            }

            // Best-Fit: prefer the heap with the most live resident tiles (fewest free + pending-deferred slots)
            // so holes drain out of sparse heaps instead of refilling heaps awaiting fence reclamation.
            uint16_t FindAllocationHeap(bool excludeDraining = true, bool excludeEmpty = false) const
            {
                uint16_t best = UINT16_MAX;
                size_t bestEffectiveFree = SIZE_MAX;
                for (uint32_t i = 0u; i < Heaps.size(); ++i)
                {
                    const HeapChunk& h = Heaps[i];
                    if (!h.IsActive() || h.FreeSlots.empty()) continue;
                    if (excludeDraining && h.Draining) continue;
                    if (excludeEmpty && h.LiveTileCount(TilesPerHeap) == 0u) continue;
                    const size_t effectiveFree = h.EffectiveFreeSlotCount();
                    if (best == UINT16_MAX ||
                        effectiveFree < bestEffectiveFree ||
                        (effectiveFree == bestEffectiveFree && h.PendingDeferredCount < Heaps[best].PendingDeferredCount))
                    {
                        best = static_cast<uint16_t>(i);
                        bestEffectiveFree = effectiveFree;
                    }
                }
                return best;
            }

            void ClearDrainingHeaps()
            {
                for (HeapChunk& h : Heaps)
                    h.Draining = false;
            }

            uint32_t CountRelocationTargetFreeSlots(uint32_t excludeHeapIdx = UINT32_MAX, bool includeDeferred = false) const
            {
                uint32_t count = 0u;
                for (uint32_t i = 0u; i < Heaps.size(); ++i)
                {
                    if (i == excludeHeapIdx) continue;
                    const HeapChunk& h = Heaps[i];
                    if (!h.IsActive() || h.Draining || h.LiveTileCount(TilesPerHeap) == 0u) continue;
                    count += static_cast<uint32_t>(h.FreeSlots.size());
                    if (includeDeferred)
                        count += h.PendingDeferredCount;
                }
                return count;
            }

            bool EnsureRelocateScratchBuffer()
            {
                if (RelocateScratchBuffer.GetResource() != nullptr)
                    return true;
                if (Device == nullptr)
                    return false;

                const D3D12_RESOURCE_DESC desc = CD3DX12_RESOURCE_DESC::Buffer(
                    static_cast<UINT64>(kMaxTileRelocationsPerFrame) * D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES);
                Microsoft::WRL::ComPtr<D3D12MA::Allocation> alloc;
                Microsoft::WRL::ComPtr<ID3D12Resource> buf;
                if (FAILED(::GpuMemory::CreateBuffer(
                    Device,
                    desc,
                    D3D12_RESOURCE_STATE_COMMON,
                    D3D12_HEAP_TYPE_DEFAULT,
                    ::GpuMemoryPool::Default,
                    D3D12MA::ALLOCATION_FLAG_NONE,
                    alloc.GetAddressOf(),
                    buf.GetAddressOf(),
                    L"VT Tile Relocation Scratch Buffer")))
                    return false;
                RelocateScratchBuffer.Attach(buf.Detach(), alloc.Detach(), D3D12_RESOURCE_STATE_COMMON);
                return true;
            }

            uint16_t UpdateDrainingHeap(MemoryPressure pressure)
            {
                if (ActiveHeapCount <= 1u)
                {
                    ClearDrainingHeaps();
                    return UINT16_MAX;
                }

                for (uint32_t i = 0u; i < Heaps.size(); ++i)
                {
                    HeapChunk& h = Heaps[i];
                    if (!h.IsActive() || !h.Draining) continue;
                    const uint32_t live = h.LiveTileCount(TilesPerHeap);
                    if (live == 0u || live > CountRelocationTargetFreeSlots(i, /*includeDeferred=*/true))
                    {
                        h.Draining = false;
                        break;
                    }
                    return static_cast<uint16_t>(i);
                }

                // Select the sparsest non-full active heap (tail-most on tie) when other non-empty heaps meet the policy compaction margin.
                uint32_t candidate = UINT32_MAX;
                uint32_t candidateLive = UINT32_MAX;
                for (uint32_t i = 0u; i < Heaps.size(); ++i)
                {
                    const uint32_t live = Heaps[i].LiveTileCount(TilesPerHeap);
                    if (live == 0u) continue;
                    if (candidate == UINT32_MAX || live <= candidateLive)
                    {
                        candidate = i;
                        candidateLive = live;
                    }
                }
                if (candidate == UINT32_MAX || candidateLive >= TilesPerHeap)
                    return UINT16_MAX;

                const uint32_t margin = TilesPerHeap * GetPressurePolicy(pressure).CompactionMarginHeaps;
                if (CountRelocationTargetFreeSlots(candidate, /*includeDeferred=*/false) < candidateLive + margin)
                    return UINT16_MAX;

                Heaps[candidate].Draining = true;
                return static_cast<uint16_t>(candidate);
            }

            TileSlotRef PopFreeSlot(uint16_t heapIdx)
            {
                HeapChunk& h = Heaps[heapIdx];
                const uint16_t slotIdx = h.FreeSlots.back();
                h.FreeSlots.pop_back();
                h.EmptySince = {};
                --TotalFreeSlots;
                ++AllocatedTiles;
                return TileSlotRef{ heapIdx, slotIdx };
            }

            void ReturnSlotImmediate(TileSlotRef ref, Clock::time_point now)
            {
                if (!ref.IsValid() || ref.HeapIdx >= Heaps.size()) return;
                HeapChunk& h = Heaps[ref.HeapIdx];
                if (!h.IsActive()) return;
                h.FreeSlots.push_back(ref.SlotIdx);
                ++TotalFreeSlots;
                if (h.IsCompletelyEmpty(TilesPerHeap))
                    h.EmptySince = now;
            }

            void ReclaimDeferredSlots(Clock::time_point now)
            {
                while (!DeferredFreeSlots.empty())
                {
                    const auto [ref, fence] = DeferredFreeSlots.front();
                    if (fence != 0u && !Graphics::g_CommandManager.IsFenceComplete(fence))
                        break;
                    DeferredFreeSlots.pop_front();
                    if (ref.IsValid() && ref.HeapIdx < Heaps.size())
                    {
                        --Heaps[ref.HeapIdx].PendingDeferredCount;
                        ReturnSlotImmediate(ref, now);
                    }
                }

                ReclaimedUploadSlotsScratch.clear();
                while (!DeferredUploadSlots.empty())
                {
                    const auto [uploadSlot, fence] = DeferredUploadSlots.front();
                    if (fence != 0u && !Graphics::g_CommandManager.IsFenceComplete(fence))
                        break;
                    DeferredUploadSlots.pop_front();
                    ReclaimedUploadSlotsScratch.push_back(uploadSlot);
                }
                if (!ReclaimedUploadSlotsScratch.empty())
                {
                    std::lock_guard<std::mutex> lock(IoMutex);
                    FreeUploadSlots.insert(
                        FreeUploadSlots.end(),
                        ReclaimedUploadSlotsScratch.begin(),
                        ReclaimedUploadSlotsScratch.end());
                }
            }

            void RetireEmptyHeaps(Clock::time_point now, MemoryPressure pressure)
            {
                const PressurePolicy& policy = GetPressurePolicy(pressure);
                const uint32_t maxPerFrame = policy.MaxRetiresPerFrame;

                // Spread retired heap destruction across frames (up to maxPerFrame per frame).
                uint32_t destroyed = 0u;
                for (HeapChunk& h : Heaps)
                {
                    if (h.RetireFence != 0u && Graphics::g_CommandManager.IsFenceComplete(h.RetireFence))
                    {
                        h.RetiredAllocation.Reset();
                        h.RetireFence = 0u;
                        if (++destroyed >= maxPerFrame)
                            break;
                    }
                }

                if (ActiveHeapCount <= 1u)
                    return;

                const auto retireDelay = std::chrono::seconds(policy.EmptyHeapRetireSeconds);

                // Retire tail-most completely empty heaps first; keep at least 1 active heap.
                uint32_t retired = 0u;
                for (size_t i = Heaps.size(); i-- > 0u && ActiveHeapCount > 1u;)
                {
                    HeapChunk& h = Heaps[i];
                    if (!h.IsCompletelyEmpty(TilesPerHeap))
                        continue;
                    if (retireDelay.count() > 0 &&
                        (h.EmptySince == Clock::time_point{} || now - h.EmptySince < retireDelay))
                        continue;

                    TotalFreeSlots -= TilesPerHeap;
                    --ActiveHeapCount;
                    h.FreeSlots.clear();
                    h.SlotOwners.clear();
                    h.EmptySince = {};
                    h.Draining = false;
                    h.RetireFence = Graphics::g_CommandManager.GetGraphicsQueue().IncrementFence();
                    h.RetiredAllocation = std::move(h.Allocation);
                    if (++retired >= maxPerFrame)
                        break;
                }
            }

            void ResetScene(uint64_t nextGen)
            {
                SceneGeneration = (nextGen > SceneGeneration) ? nextGen : (SceneGeneration + 1u);
                AtomicSceneGen.store(SceneGeneration, std::memory_order_release);

                {
                    std::lock_guard<std::mutex> lock(IoMutex);
                    PendingReads.clear();
                }

                const Clock::time_point now = Clock::now();
                CommandQueue& gfxQueue = Graphics::g_CommandManager.GetGraphicsQueue();
                const bool queueReady = gfxQueue.IsReady();

                struct ResetTextureOps
                {
                    SparseTexture* Texture = nullptr;
                    std::vector<D3D12_TILED_RESOURCE_COORDINATE> MappedCoords;
                };
                std::vector<ResetTextureOps> gpuResets;
                std::vector<TileSlotRef> mappedSlots;

                for (ManagedTexture& tex : Textures)
                {
                    std::vector<D3D12_TILED_RESOURCE_COORDINATE> coords;
                    for (ManagedTile& tile : tex.Tiles)
                    {
                        if (tile.State != TileState::Mapped || !tile.Slot.IsValid())
                            continue;
                        mappedSlots.push_back(tile.Slot);
                        coords.push_back({ tile.TileX, tile.TileY, 0u, tile.MipLevel });
                    }
                    if ((!coords.empty() || tex.MinMipDirty) &&
                        tex.Texture != nullptr && tex.Texture->IsValid() && tex.Texture->IsSparse())
                    {
                        gpuResets.push_back({ tex.Texture, std::move(coords) });
                    }
                }

                uint64_t resetFence = 0u;
                if (queueReady && !gpuResets.empty())
                {
                    // Reset GPU MinMip maps back to resident tail before unmapping page tables.
                    bool hasMinMip = false;
                    for (const ResetTextureOps& op : gpuResets)
                    {
                        if (op.Texture->HasMinMip())
                        {
                            hasMinMip = true;
                            break;
                        }
                    }
                    if (hasMinMip)
                    {
                        CommandContext& ctx = CommandContext::Begin(L"Reset VT MinMip");
                        for (const ResetTextureOps& op : gpuResets)
                        {
                            if (op.Texture->HasMinMip())
                                ctx.TransitionResource(op.Texture->GetMinMipTexture(), D3D12_RESOURCE_STATE_COPY_DEST);
                        }
                        ctx.FlushResourceBarriers();
                        for (const ResetTextureOps& op : gpuResets)
                        {
                            if (!op.Texture->HasMinMip()) continue;
                            const FeedbackGridDesc& grid = op.Texture->GetFeedbackGrid();
                            const uint8_t residentMip = static_cast<uint8_t>(
                                std::min<uint32_t>(op.Texture->GetTilingLayout().GetFirstResidentMip(), 255u));
                            const std::vector<uint8_t> initMinMip(
                                static_cast<size_t>(grid.GridWidth) * grid.GridHeight, residentMip);
                            Detail::StageAndCopyTextureRegion(
                                ctx, op.Texture->GetMinMipTexture().GetResource(), 0u, 0u, 0u, DXGI_FORMAT_R8_UNORM,
                                grid.GridWidth, grid.GridHeight, initMinMip.data(), grid.GridWidth, grid.GridHeight);
                            ctx.TransitionResource(op.Texture->GetMinMipTexture(), D3D12_RESOURCE_STATE_GENERIC_READ);
                        }
                        ctx.FlushResourceBarriers();
                        ctx.Finish(false);
                    }

                    ID3D12CommandQueue* rawQueue = gfxQueue.GetCommandQueue();
                    const D3D12_TILE_RANGE_FLAGS nullFlag = D3D12_TILE_RANGE_FLAG_NULL;
                    for (const ResetTextureOps& op : gpuResets)
                    {
                        if (op.MappedCoords.empty()) continue;
                        const UINT n = static_cast<UINT>(op.MappedCoords.size());
                        std::vector<D3D12_TILE_REGION_SIZE> regions(n, { 1u, TRUE, 1u, 1u, 1u });
                        rawQueue->UpdateTileMappings(
                            op.Texture->GetResource(), n, op.MappedCoords.data(), regions.data(),
                            nullptr, 1u, &nullFlag, nullptr, &n, D3D12_TILE_MAPPING_FLAG_NONE);
                    }

                    // Signal and wait so old SparseTexture resources are safe to destroy immediately after ResetScene.
                    resetFence = gfxQueue.IncrementFence();
                    gfxQueue.WaitForFence(resetFence);
                }
                else if (queueReady && (!PendingEvictedThisFrame.empty() || !mappedSlots.empty()))
                {
                    // Fence all in-flight GraphicsQueue ops (including uncommitted UpdateTileMappings / draws).
                    resetFence = gfxQueue.IncrementFence();
                }

                const bool fencePending = (resetFence != 0u) &&
                    !Graphics::g_CommandManager.IsFenceComplete(resetFence);

                for (TileSlotRef ref : PendingEvictedThisFrame)
                {
                    if (!ref.IsValid() || ref.HeapIdx >= Heaps.size()) continue;
                    if (fencePending)
                    {
                        DeferredFreeSlots.emplace_back(ref, resetFence);
                    }
                    else
                    {
                        --Heaps[ref.HeapIdx].PendingDeferredCount;
                        ReturnSlotImmediate(ref, now);
                    }
                }
                PendingEvictedThisFrame.clear();

                for (TileSlotRef slot : mappedSlots)
                {
                    if (!slot.IsValid() || slot.HeapIdx >= Heaps.size()) continue;
                    if (fencePending)
                    {
                        ++Heaps[slot.HeapIdx].PendingDeferredCount;
                        DeferredFreeSlots.emplace_back(slot, resetFence);
                    }
                    else
                    {
                        ReturnSlotImmediate(slot, now);
                    }
                }

                for (uint32_t uploadSlot : PendingUploadSlotsThisFrame)
                {
                    if (uploadSlot == UINT32_MAX)
                        continue;
                    if (fencePending)
                        DeferredUploadSlots.emplace_back(uploadSlot, resetFence);
                    else
                        ReleaseUploadSlot(uploadSlot);
                }
                PendingUploadSlotsThisFrame.clear();

                for (ReadyTile& r : ReadyQueue)
                {
                    ReleaseUploadSlot(r.UploadSlot);
                    ReleaseStaging(std::move(r.StagingBuffer));
                }
                ReadyQueue.clear();
                StagedRelocations.clear();
                MinMipTempScratch.clear();
                TexGroupMapScratch.clear();
                ColdNodesScratch.clear();
                ColdTexGroupsScratch.clear();
                ColdTieBreakScratch.clear();
                ReadyNodesScratch.clear();
                ReadyTexGroupsScratch.clear();
                ReadyGroupOrderScratch.clear();
                ReadyHotOverflowScratch.clear();
                ReadyColdScratch.clear();
                ReadySortScratch.clear();
                ReadyOrderScratch.clear();
                for (HeapChunk& h : Heaps)
                {
                    if (h.IsActive())
                        std::fill(h.SlotOwners.begin(), h.SlotOwners.end(), ResidentRef{});
                    h.Draining = false;
                }
                Textures.clear();
                TextureLookup.clear();
                ResidentTiles.clear();
                ColdResidentTiles.clear();
                Container.reset();
                AllocatedTiles = ResidentTailTiles = 0u;
                PressureBias.Bias = 0.0f;
                Collector.Reset();
                Collector.SetMaxTexturesPerCapture(MaxFeedbackTexturesPerFrame);
                ReclaimDeferredSlots(now);
            }

            void IoWorkerMain()
            {
                // Decode into cached RAM first so LZ4 back-references avoid slow reads from write-combined upload memory.
                std::array<uint8_t, kTileStagingBufferBytes> decodeScratch;
                bool hasPendingResult = false;
                IoReadResult pendingResult;
                uint32_t heldUploadSlot = UINT32_MAX;
                StagingBufferPtr heldStaging;

                while (true)
                {
                    IoReadRequest req;
                    bool wantUploadSlot = false;
                    uint32_t uploadSlot = UINT32_MAX;
                    StagingBufferPtr fallbackStaging;
                    {
                        // Merge submitting the previous result, popping the next request, and acquiring staging into one lock.
                        std::unique_lock<std::mutex> lock(IoMutex);
                        if (hasPendingResult)
                        {
                            --ActiveWorkerReads;
                            CompletedReads.push_back(std::move(pendingResult));
                            hasPendingResult = false;
                        }

                        if (StopWorkers || PendingReads.empty())
                        {
                            if (heldUploadSlot != UINT32_MAX)
                            {
                                FreeUploadSlots.push_back(heldUploadSlot);
                                heldUploadSlot = UINT32_MAX;
                            }
                            if (heldStaging != nullptr)
                            {
                                if (StagingPool.size() < static_cast<size_t>(MaxPendingIoReads) + MaxTileUploadsPerFrame)
                                    StagingPool.push_back(std::move(heldStaging));
                                else
                                    heldStaging.reset();
                            }

                            IoCv.wait(lock, [this]() { return StopWorkers || !PendingReads.empty(); });
                            if (StopWorkers)
                                break;
                        }

                        req = std::move(PendingReads.front());
                        PendingReads.pop_front();
                        ++ActiveWorkerReads;

                        const size_t alignedBytes = static_cast<size_t>(req.DstRowPitchBytes) * req.RowCount;
                        wantUploadSlot =
                            (UploadStagingPtr != nullptr) &&
                            (req.SrcRowPitchBytes > 0u) &&
                            (req.RowCount > 0u) &&
                            (alignedBytes > 0u) &&
                            (alignedBytes <= kTileStagingBufferBytes);

                        if (wantUploadSlot)
                        {
                            if (heldUploadSlot != UINT32_MAX)
                            {
                                uploadSlot = heldUploadSlot;
                                heldUploadSlot = UINT32_MAX;
                            }
                            else if (!FreeUploadSlots.empty())
                            {
                                uploadSlot = FreeUploadSlots.back();
                                FreeUploadSlots.pop_back();
                            }
                        }
                        else if (heldUploadSlot != UINT32_MAX)
                        {
                            FreeUploadSlots.push_back(heldUploadSlot);
                            heldUploadSlot = UINT32_MAX;
                        }

                        if (uploadSlot == UINT32_MAX)
                        {
                            if (heldStaging != nullptr)
                            {
                                fallbackStaging = std::move(heldStaging);
                            }
                            else if (!StagingPool.empty())
                            {
                                fallbackStaging = std::move(StagingPool.back());
                                StagingPool.pop_back();
                            }
                        }
                        else if (heldStaging != nullptr)
                        {
                            if (StagingPool.size() < static_cast<size_t>(MaxPendingIoReads) + MaxTileUploadsPerFrame)
                                StagingPool.push_back(std::move(heldStaging));
                            else
                                heldStaging.reset();
                        }
                    }

                    IoReadResult res{ req.SceneGeneration, req.ManagedTexIdx, req.FlatTileIdx };
                    if (req.SceneGeneration == AtomicSceneGen.load(std::memory_order_acquire) &&
                        req.Container != nullptr && req.Container->IsOpen())
                    {
                        Graphics::NyxVtTileInfo info;
                        if (req.Container->GetTileInfo(req.NyxVtTexId, req.Coord.MipLevel, req.Coord.TileX, req.Coord.TileY, info) &&
                            info.UncompressedBytes > 0u && info.UncompressedBytes <= kTileStagingBufferBytes)
                        {
                            const size_t alignedBytes = static_cast<size_t>(req.DstRowPitchBytes) * req.RowCount;
                            const bool canUseUploadRing =
                                wantUploadSlot &&
                                (uploadSlot != UINT32_MAX) &&
                                (info.UncompressedBytes >= static_cast<size_t>(req.SrcRowPitchBytes) * req.RowCount);

                            if (canUseUploadRing)
                            {
                                if (req.Container->ReadTile(info, decodeScratch.data(), kTileStagingBufferBytes))
                                {
                                    uint8_t* dstBase = UploadStagingPtr + static_cast<size_t>(uploadSlot) * kTileStagingBufferBytes;
                                    if (req.SrcRowPitchBytes == req.DstRowPitchBytes)
                                    {
                                        std::memcpy(dstBase, decodeScratch.data(), alignedBytes);
                                    }
                                    else
                                    {
                                        for (uint32_t row = 0u; row < req.RowCount; ++row)
                                        {
                                            std::memcpy(
                                                dstBase + static_cast<size_t>(row) * req.DstRowPitchBytes,
                                                decodeScratch.data() + static_cast<size_t>(row) * req.SrcRowPitchBytes,
                                                req.SrcRowPitchBytes);
                                        }
                                    }
                                    res.UploadSlot = uploadSlot;
                                    uploadSlot = UINT32_MAX;
                                    res.DstRowPitchBytes = req.DstRowPitchBytes;
                                    res.BoxWidthTexels = req.BoxWidthTexels;
                                    res.BoxHeightTexels = req.BoxHeightTexels;
                                    res.ValidBytes = info.UncompressedBytes;
                                    res.Success = true;
                                }
                            }
                            else
                            {
                                if (fallbackStaging == nullptr)
                                    fallbackStaging = std::make_unique<std::array<uint8_t, kTileStagingBufferBytes>>();
                                if (req.Container->ReadTile(info, fallbackStaging->data(), kTileStagingBufferBytes))
                                {
                                    res.StagingBuffer = std::move(fallbackStaging);
                                    res.ValidBytes = info.UncompressedBytes;
                                    res.Success = true;
                                }
                            }
                        }
                    }

                    if (uploadSlot != UINT32_MAX)
                        heldUploadSlot = uploadSlot;
                    if (fallbackStaging != nullptr)
                        heldStaging = std::move(fallbackStaging);

                    pendingResult = std::move(res);
                    hasPendingResult = true;
                }
            }

            void ProcessFeedback(std::span<const FeedbackReadbackResult> results)
            {
                if (results.empty() || Textures.empty() || Container == nullptr)
                    return;

                for (auto& bucket : MipRequestBuckets)
                    bucket.clear();
                bool hasCandidates = false;

                // Only collected textures advance UnusedCollections; skip idle textures with no requests and no active tiles.
                for (const FeedbackReadbackResult& fb : results)
                {
                    auto it = TextureLookup.find(fb.Texture);
                    if (it == TextureLookup.end())
                        continue;

                    const uint32_t texIdx = it->second;
                    ManagedTexture& tex = Textures[texIdx];
                    if (fb.RequestedTiles.empty() && tex.ActiveTileIndices.empty())
                        continue;

                    const TextureTilingLayout& tiling = tex.Texture->GetTilingLayout();
                    ++TouchTick;

                    for (const VirtualTileCoord& c : fb.RequestedTiles)
                    {
                        if (c.MipLevel >= tex.MipTileOffsets.size())
                            continue;
                        const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[c.MipLevel];
                        if (c.TileX >= sub.WidthInTiles || c.TileY >= sub.HeightInTiles)
                            continue;

                        const uint32_t fi = tex.MipTileOffsets[c.MipLevel] + c.TileY * sub.WidthInTiles + c.TileX;
                        ManagedTile& tile = tex.Tiles[fi];
                        if (tile.LastTouchedTick == TouchTick)
                            continue;

                        if (tile.UnusedCollections > 0u)
                        {
                            tile.UnusedCollections = 0u;
                            RemoveColdResidentTile(texIdx, fi);
                        }
                        tile.LastUsedFrame = FrameCounter;
                        tile.LastTouchedTick = TouchTick;
                        if (tile.State == TileState::Unmapped && FrameCounter >= tile.RetryNotBeforeFrame)
                        {
                            const uint32_t bucketIdx = std::min<uint32_t>(tile.MipLevel, kMaxStreamableMips - 1u);
                            MipRequestBuckets[bucketIdx].emplace_back(texIdx, fi);
                            hasCandidates = true;
                        }
                    }

                    for (const uint32_t fi : tex.ActiveTileIndices)
                    {
                        ManagedTile& tile = tex.Tiles[fi];
                        if (tile.LastTouchedTick != TouchTick && tile.UnusedCollections < UINT32_MAX)
                        {
                            ++tile.UnusedCollections;
                            if (tile.UnusedCollections == 1u && tile.State == TileState::Mapped)
                                AddColdResidentTile(texIdx, fi);
                        }
                    }
                }

                if (!hasCandidates)
                    return;

                uint32_t enqueued = 0u;
                {
                    std::lock_guard<std::mutex> lock(IoMutex);
                    size_t inFlight = PendingReads.size() + ActiveWorkerReads + CompletedReads.size() + ReadyQueue.size();
                    for (uint32_t mip = kMaxStreamableMips; mip-- > 0u && inFlight < MaxPendingIoReads;)
                    {
                        for (const auto& [texIdx, flatIdx] : MipRequestBuckets[mip])
                        {
                            if (inFlight >= MaxPendingIoReads)
                                break;
                            ManagedTexture& tex = Textures[texIdx];
                            ManagedTile& tile = tex.Tiles[flatIdx];
                            if (tile.State != TileState::Unmapped)
                                continue;

                            const Graphics::NyxVtTextureDesc& sourceDesc = tex.Texture->GetSourceDesc();
                            const D3D12_TILE_SHAPE& shape = tex.Texture->GetTilingLayout().StandardTileShape;
                            const uint32_t mipW = Graphics::ComputeNyxVtMipExtent(sourceDesc.Width, tile.MipLevel);
                            const uint32_t mipH = Graphics::ComputeNyxVtMipExtent(sourceDesc.Height, tile.MipLevel);
                            const uint32_t originX = static_cast<uint32_t>(tile.TileX) * shape.WidthInTexels;
                            const uint32_t originY = static_cast<uint32_t>(tile.TileY) * shape.HeightInTexels;
                            const uint32_t blocksW = (originX < mipW)
                                ? Graphics::ComputeNyxVtBlockCount(std::min(shape.WidthInTexels, mipW - originX), sourceDesc.BlockWidthTexels)
                                : 0u;
                            const uint32_t blocksH = (originY < mipH)
                                ? Graphics::ComputeNyxVtBlockCount(std::min(shape.HeightInTexels, mipH - originY), sourceDesc.BlockHeightTexels)
                                : 0u;
                            const uint32_t srcRowPitch = blocksW * sourceDesc.BytesPerBlock;
                            const uint32_t dstRowPitch = static_cast<uint32_t>(
                                Math::AlignUp(static_cast<size_t>(srcRowPitch), D3D12_TEXTURE_DATA_PITCH_ALIGNMENT));

                            tile.State = TileState::QueuedOrReading;
                            PendingReads.push_back(IoReadRequest{
                                SceneGeneration,
                                Container,
                                texIdx,
                                tex.NyxVtTextureId,
                                tile.GetCoord(),
                                flatIdx,
                                srcRowPitch,
                                dstRowPitch,
                                blocksH,
                                blocksW * sourceDesc.BlockWidthTexels,
                                blocksH * sourceDesc.BlockHeightTexels
                            });
                            ++inFlight;
                            ++enqueued;
                        }
                    }
                }
                if (enqueued > 0u)
                    IoCv.notify_all();
            }

            void DrainCompletedIo()
            {
                std::deque<IoReadResult> completed;
                {
                    std::lock_guard<std::mutex> lock(IoMutex);
                    completed.swap(CompletedReads);
                }

                for (IoReadResult& res : completed)
                {
                    if (res.SceneGeneration != SceneGeneration ||
                        res.ManagedTexIdx >= Textures.size() ||
                        res.FlatTileIdx >= Textures[res.ManagedTexIdx].Tiles.size())
                    {
                        ReleaseUploadSlot(res.UploadSlot);
                        ReleaseStaging(std::move(res.StagingBuffer));
                        continue;
                    }
                    ManagedTile& tile = Textures[res.ManagedTexIdx].Tiles[res.FlatTileIdx];
                    if (tile.State != TileState::QueuedOrReading)
                    {
                        ReleaseUploadSlot(res.UploadSlot);
                        ReleaseStaging(std::move(res.StagingBuffer));
                        continue;
                    }
                    const bool hasPayload = (res.UploadSlot != UINT32_MAX) || (res.StagingBuffer != nullptr);
                    if (!res.Success || !hasPayload || res.ValidBytes == 0u)
                    {
                        tile.State = TileState::Unmapped;
                        tile.RetryNotBeforeFrame = FrameCounter + FailedTileRetryCooldownFrames;
                        ReleaseUploadSlot(res.UploadSlot);
                        ReleaseStaging(std::move(res.StagingBuffer));
                        continue;
                    }
                    tile.State = TileState::ReadyToUpload;
                    AddActiveTile(res.ManagedTexIdx, res.FlatTileIdx);
                    ReadyQueue.push_back(ReadyTile{
                        res.ManagedTexIdx,
                        res.FlatTileIdx,
                        res.UploadSlot,
                        res.DstRowPitchBytes,
                        res.BoxWidthTexels,
                        res.BoxHeightTexels,
                        std::move(res.StagingBuffer),
                        res.ValidBytes
                    });
                }
            }

            // Priority: cold before active -> higher UnusedCollections -> finer mip -> older touch.
            // Collects up to maxCount highest-priority resident tiles in descending order.
            void CollectEvictionVictims(uint32_t maxCount, std::vector<EvictionCandidate>& out) const
            {
                out.clear();
                if (maxCount == 0u || ResidentTiles.empty())
                    return;

                // Min-heap by Priority so out.front() is the weakest kept candidate.
                auto higherPriority = [](const EvictionCandidate& a, const EvictionCandidate& b)
                {
                    return a.Priority > b.Priority;
                };

                auto considerCandidate = [&](const ResidentRef ref, const ManagedTile& t, bool isCold)
                {
                    const EvictionCandidate::Key key{
                        isCold, t.UnusedCollections, ~static_cast<uint32_t>(t.MipLevel), ~t.LastTouchedTick
                    };

                    if (out.size() < maxCount)
                    {
                        out.push_back({ key, ref.TexIdx, ref.FlatIdx });
                        if (out.size() == maxCount)
                            std::make_heap(out.begin(), out.end(), higherPriority);
                    }
                    else if (key > out.front().Priority)
                    {
                        std::pop_heap(out.begin(), out.end(), higherPriority);
                        out.back() = { key, ref.TexIdx, ref.FlatIdx };
                        std::push_heap(out.begin(), out.end(), higherPriority);
                    }
                };

                out.reserve(maxCount);

                // Cold resident tiles strictly outrank hot tiles; avoid scanning ResidentTiles when cold tiles suffice.
                for (const ResidentRef ref : ColdResidentTiles)
                {
                    const ManagedTile& t = Textures[ref.TexIdx].Tiles[ref.FlatIdx];
                    considerCandidate(ref, t, true);
                }

                if (out.size() < maxCount)
                {
                    for (const ResidentRef ref : ResidentTiles)
                    {
                        const ManagedTile& t = Textures[ref.TexIdx].Tiles[ref.FlatIdx];
                        if (t.UnusedCollections > 0u)
                            continue;
                        considerCandidate(ref, t, false);
                    }
                }

                std::sort(out.begin(), out.end(), higherPriority);
            }

            bool Initialize(
                ID3D12Device* device,
                uint32_t tilesPerHeap,
                uint32_t maxUploads,
                uint32_t maxFeedbackTexturesPerFrame,
                uint32_t workerThreads = 0u)
            {
                Shutdown();
                if (device == nullptr || tilesPerHeap == 0u || tilesPerHeap > UINT16_MAX)
                    return false;

                Device = device;
                TilesPerHeap = tilesPerHeap;
                MaxTileUploadsPerFrame = std::max(1u, maxUploads);
                MaxPendingIoReads = ComputeMaxPendingIoReads(MaxTileUploadsPerFrame);
                MaxFeedbackTexturesPerFrame = maxFeedbackTexturesPerFrame;
                workerThreads = (workerThreads == 0u)
                    ? std::clamp(std::thread::hardware_concurrency() / 2u, 2u, 8u)
                    : std::clamp(workerThreads, 1u, 8u);

                Heaps.clear();
                ActiveHeapCount = TotalFreeSlots = AllocatedTiles = ResidentTailTiles = 0u;
                LastHeapAllocResult = S_OK;
                DeferredFreeSlots.clear();
                PendingEvictedThisFrame.clear();
                DeferredUploadSlots.clear();
                PendingUploadSlotsThisFrame.clear();
                FreeUploadSlots.clear();
                UploadStagingPtr = nullptr;
                StagedRelocations.clear();
                FrameCounter = TouchTick = 0u;
                Graphics::VideoMemoryInfo initMemInfo{};
                Graphics::QueryVideoMemoryInfo(initMemInfo);
                PressureBias.Reset(initMemInfo);
                Collector.Reset();
                Collector.SetMaxTexturesPerCapture(MaxFeedbackTexturesPerFrame);

                if (AllocateHeapChunk() == UINT16_MAX)
                {
                    Device = nullptr;
                    return false;
                }

                // Allocate a persistently mapped upload staging ring so IO workers stage aligned tiles off the main thread.
                {
                    const UINT64 ringBytes = static_cast<UINT64>(kUploadStagingSlotCount) * kTileStagingBufferBytes;
                    const D3D12_RESOURCE_DESC ringDesc = CD3DX12_RESOURCE_DESC::Buffer(ringBytes);
                    Microsoft::WRL::ComPtr<D3D12MA::Allocation> ringAlloc;
                    Microsoft::WRL::ComPtr<ID3D12Resource> ringBuf;
                    if (SUCCEEDED(::GpuMemory::CreateBuffer(
                        Device,
                        ringDesc,
                        D3D12_RESOURCE_STATE_GENERIC_READ,
                        D3D12_HEAP_TYPE_UPLOAD,
                        ::GpuMemoryPool::Default,
                        D3D12MA::ALLOCATION_FLAG_NONE,
                        ringAlloc.GetAddressOf(),
                        ringBuf.GetAddressOf(),
                        L"VT Tile Upload Staging Ring")))
                    {
                        const D3D12_RANGE noReadRange = { 0u, 0u };
                        void* mapped = nullptr;
                        if (SUCCEEDED(ringBuf->Map(0u, &noReadRange, &mapped)) && mapped != nullptr)
                        {
                            UploadStagingBuffer.Attach(ringBuf.Detach(), ringAlloc.Detach(), D3D12_RESOURCE_STATE_GENERIC_READ);
                            UploadStagingPtr = static_cast<uint8_t*>(mapped);
                            FreeUploadSlots.resize(kUploadStagingSlotCount);
                            for (uint32_t i = 0u; i < kUploadStagingSlotCount; ++i)
                                FreeUploadSlots[i] = kUploadStagingSlotCount - 1u - i;
                        }
                    }
                }

                {
                    std::lock_guard<std::mutex> lock(IoMutex);
                    StopWorkers = false;
                    ActiveWorkerReads = 0u;
                    PendingReads.clear();
                    CompletedReads.clear();
                    StagingPool.clear();
                }
                Workers.reserve(workerThreads);
                for (uint32_t i = 0u; i < workerThreads; ++i)
                    Workers.emplace_back(&TextureStreamer::IoWorkerMain, this);

                Initialized = true;
                return true;
            }

            void Shutdown()
            {
                if (!Initialized && Workers.empty() && Heaps.empty())
                {
                    Collector.Shutdown();
                    RelocateScratchBuffer.Destroy();
                    return;
                }

                ResetScene(SceneGeneration + 1u);
                {
                    std::lock_guard<std::mutex> lock(IoMutex);
                    StopWorkers = true;
                }
                IoCv.notify_all();
                for (std::thread& w : Workers)
                    if (w.joinable()) w.join();
                Workers.clear();

                {
                    std::lock_guard<std::mutex> lock(IoMutex);
                    CompletedReads.clear();
                    StagingPool.clear();
                    ActiveWorkerReads = 0u;
                }

                if (Graphics::g_CommandManager.GetGraphicsQueue().IsReady())
                    Graphics::g_CommandManager.GetGraphicsQueue().WaitForIdle();

                DeferredFreeSlots.clear();
                PendingEvictedThisFrame.clear();
                DeferredUploadSlots.clear();
                PendingUploadSlotsThisFrame.clear();
                FreeUploadSlots.clear();
                if (UploadStagingBuffer.GetResource() != nullptr)
                {
                    UploadStagingBuffer.GetResource()->Unmap(0u, nullptr);
                    UploadStagingBuffer.Destroy();
                }
                UploadStagingPtr = nullptr;
                StagedRelocations.clear();
                Collector.Shutdown();
                RelocateScratchBuffer.Destroy();
                Heaps.clear();
                ActiveHeapCount = TotalFreeSlots = AllocatedTiles = ResidentTailTiles = 0u;
                PressureBias.Reset();
                Device = nullptr;
                Initialized = false;
            }

            void BeginScene(
                uint64_t sceneGeneration,
                std::shared_ptr<const Graphics::NyxVtContainer> container,
                const std::vector<std::pair<uint32_t, SparseTexture*>>& sparseTextures)
            {
                if (!Initialized) return;
                ResetScene(sceneGeneration);
                Container = std::move(container);
                if (Container == nullptr || !Container->IsOpen()) return;

                Textures.reserve(sparseTextures.size());
                TextureLookup.reserve(sparseTextures.size());
                for (const auto& [texId, sparseTex] : sparseTextures)
                {
                    if (sparseTex == nullptr || !sparseTex->IsSparse() || !sparseTex->HasFeedback() || !sparseTex->HasMinMip())
                        continue;

                    const TextureTilingLayout& tiling = sparseTex->GetTilingLayout();
                    ManagedTexture m;
                    uint32_t totalTiles = 0u;
                    if (!Detail::BuildMipTileOffsets(tiling, m.MipTileOffsets, totalTiles))
                        continue;

                    m.NyxVtTextureId = texId;
                    m.Texture = sparseTex;
                    m.Tiles.resize(totalTiles);
                    for (uint32_t mip = 0u; mip < m.MipTileOffsets.size(); ++mip)
                    {
                        const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[mip];
                        ASSERT(mip < kMaxStreamableMips && sub.WidthInTiles <= UINT16_MAX && sub.HeightInTiles <= UINT16_MAX);
                        for (uint32_t ty = 0u; ty < sub.HeightInTiles; ++ty)
                        {
                            for (uint32_t tx = 0u; tx < sub.WidthInTiles; ++tx)
                            {
                                ManagedTile& tile = m.Tiles[m.MipTileOffsets[mip] + ty * sub.WidthInTiles + tx];
                                tile.MipLevel = static_cast<uint8_t>(mip);
                                tile.TileX = static_cast<uint16_t>(tx);
                                tile.TileY = static_cast<uint16_t>(ty);
                            }
                        }
                    }
                    m.TileResidentFlags.assign(totalTiles, 0u);
                    const FeedbackGridDesc& grid = sparseTex->GetFeedbackGrid();
                    m.MinMipCpuData.assign(
                        static_cast<size_t>(grid.GridWidth) * grid.GridHeight,
                        static_cast<uint8_t>(std::min<uint32_t>(tiling.GetFirstResidentMip(), 255u)));

                    ResidentTailTiles += sparseTex->GetResidentTailTileCount();
                    Collector.RegisterTexture(texId, sparseTex);
                    TextureLookup.emplace(sparseTex, static_cast<uint32_t>(Textures.size()));
                    Textures.push_back(std::move(m));
                }
            }

            void SetTuning(uint32_t maxFeedbackTexturesPerFrame, uint32_t maxUploads)
            {
                MaxFeedbackTexturesPerFrame = maxFeedbackTexturesPerFrame;
                MaxTileUploadsPerFrame = std::max(1u, maxUploads);
                MaxPendingIoReads = ComputeMaxPendingIoReads(MaxTileUploadsPerFrame);
                Collector.SetMaxTexturesPerCapture(MaxFeedbackTexturesPerFrame);
            }

            bool Update(CommandContext& ctx, ID3D12CommandQueue* commandQueue,
                bool enableAdaptiveMipBias = true, bool cullFrozen = false)
            {
                if (!Initialized || commandQueue == nullptr)
                    return false;

                ++FrameCounter;
                const Clock::time_point now = Clock::now();
                ASSERT(PendingEvictedThisFrame.empty() && PendingUploadSlotsThisFrame.empty(),
                    "TextureStreaming: CommitFrame must be called after Update");

                ReclaimDeferredSlots(now);

                Graphics::VideoMemoryInfo memInfo{};
                const MemoryPressure pressure = Graphics::QueryVideoMemoryPressure(&memInfo);
                const PressurePolicy& policy = GetPressurePolicy(pressure);
                PressureBias.Update(memInfo, pressure, enableAdaptiveMipBias, cullFrozen, kMaxAdaptiveMipBias,
                    GetPressurePolicy(MemoryPressure::Tight).BiasDeltaPerFrame,
                    GetPressurePolicy(MemoryPressure::OverBudget).BiasDeltaPerFrame,
                    -GetPressurePolicy(MemoryPressure::Ample).BiasDeltaPerFrame);

                // Drain completed IO before ProcessFeedback so newly ready tiles join ActiveTileIndices and inFlight stays accurate.
                DrainCompletedIo();

                const std::span<const FeedbackReadbackResult> polled = Collector.PollCompletedFeedback();
                if (!polled.empty())
                    ProcessFeedback(polled);

                if (Textures.empty())
                {
                    StagedRelocations.clear();
                    ClearDrainingHeaps();
                    RetireEmptyHeaps(now, pressure);
                    return false;
                }

                UnmapsScratch.clear();
                UploadsScratch.clear();
                MapsScratch.clear();
                RelocateWritesScratch.clear();
                RelocateReadsScratch.clear();
                DirtyMinMipScratch.clear();

                auto markMinMipDirty = [&](uint32_t ti)
                {
                    if (!Textures[ti].MinMipDirty)
                    {
                        Textures[ti].MinMipDirty = true;
                        DirtyMinMipScratch.push_back(ti);
                    }
                };

                auto evictTile = [&](uint32_t ti, uint32_t fi)
                {
                    auto& tex = Textures[ti];
                    auto& tile = tex.Tiles[fi];
                    const uint32_t resIdx = tile.ResidentIndex;
                    ASSERT(resIdx < ResidentTiles.size());
                    if (resIdx + 1u < ResidentTiles.size())
                    {
                        const ResidentRef moved = ResidentTiles.back();
                        ResidentTiles[resIdx] = moved;
                        Textures[moved.TexIdx].Tiles[moved.FlatIdx].ResidentIndex = resIdx;
                    }
                    ResidentTiles.pop_back();
                    tile.ResidentIndex = UINT32_MAX;
                    RemoveColdResidentTile(ti, fi);
                    RemoveActiveTile(ti, fi);
                    Heaps[tile.Slot.HeapIdx].SlotOwners[tile.Slot.SlotIdx] = {};
                    ++Heaps[tile.Slot.HeapIdx].PendingDeferredCount;
                    PendingEvictedThisFrame.push_back(tile.Slot);
                    tile.Slot = {};
                    tile.State = TileState::Unmapped;
                    tile.UnusedCollections = 0u;
                    tex.TileResidentFlags[fi] = 0u;
                    markMinMipDirty(ti);
                    --AllocatedTiles;
                    UnmapsScratch.push_back({ ti, fi });
                };

                // Select/maintain draining heap before Step A so newly draining sparse heaps evict aged cold tiles first.
                UpdateDrainingHeap(pressure);

                // A. Texture-clustered proactive cold eviction (flat linked lists; draining-heavy textures first).
                // Never evict pages still inside the active TAA/DLSS jitter + feedback rotation + readback window.
                if (!ColdResidentTiles.empty())
                {
                    const uint32_t jitterPeriod = ::TemporalEffects::GetFrameState().sequenceLength;
                    const uint32_t feedbackRotation =
                        (MaxFeedbackTexturesPerFrame == 0u || Textures.size() <= MaxFeedbackTexturesPerFrame)
                        ? 1u
                        : static_cast<uint32_t>((Textures.size() + MaxFeedbackTexturesPerFrame - 1u) / MaxFeedbackTexturesPerFrame);
                    const uint32_t minSafeAge = jitterPeriod + feedbackRotation + kFeedbackReadbackSlotCount * 2u;
                    const uint32_t coldEvictAge = std::max(policy.ColdEvictAgeFrames, minSafeAge);
                    const uint32_t proactiveBudget = std::max(MaxTileUploadsPerFrame, policy.ProactiveEvictBudget);
                    const uint32_t drainingColdAge = std::max(
                        GetPressurePolicy(MemoryPressure::Tight).ColdEvictAgeFrames, minSafeAge);

                    if (TexGroupMapScratch.size() < Textures.size())
                        TexGroupMapScratch.assign(Textures.size(), UINT32_MAX);
                    ColdNodesScratch.clear();
                    ColdTexGroupsScratch.clear();

                    for (const ResidentRef ref : ColdResidentTiles)
                    {
                        const ManagedTile& t = Textures[ref.TexIdx].Tiles[ref.FlatIdx];
                        ASSERT(t.State == TileState::Mapped && t.UnusedCollections > 0u);
                        const bool inDrainingHeap = Heaps[t.Slot.HeapIdx].Draining;
                        const uint64_t ageFrames = (FrameCounter > t.LastUsedFrame) ? (FrameCounter - t.LastUsedFrame) : 0u;
                        const bool eligible =
                            (t.UnusedCollections >= policy.MinUnusedCollections && ageFrames > coldEvictAge) ||
                            (inDrainingHeap && ageFrames > drainingColdAge);
                        if (!eligible)
                            continue;

                        uint32_t groupIdx = TexGroupMapScratch[ref.TexIdx];
                        if (groupIdx == UINT32_MAX)
                        {
                            groupIdx = static_cast<uint32_t>(ColdTexGroupsScratch.size());
                            TexGroupMapScratch[ref.TexIdx] = groupIdx;
                            ColdTexGroupsScratch.push_back(ColdTexGroup{ ref.TexIdx, UINT32_MAX, 0u, 0u, t.UnusedCollections });
                        }
                        ColdTexGroup& g = ColdTexGroupsScratch[groupIdx];
                        const uint32_t nodeIdx = static_cast<uint32_t>(ColdNodesScratch.size());
                        ColdNodesScratch.push_back(ColdNode{ ref.FlatIdx, g.HeadNode });
                        g.HeadNode = nodeIdx;
                        if (inDrainingHeap)
                            ++g.DrainingCount;
                        ++g.TotalCount;
                        g.MaxUnused = std::max(g.MaxUnused, t.UnusedCollections);
                    }

                    if (!ColdTexGroupsScratch.empty())
                    {
                        // Rank by DrainingCount first so draining heaps empty rapidly without scattering unmaps per tile,
                        // then by TotalCount to minimize UpdateTileMappings(NULL) & MinMip calls.
                        std::sort(
                            ColdTexGroupsScratch.begin(),
                            ColdTexGroupsScratch.end(),
                            [](const ColdTexGroup& a, const ColdTexGroup& b)
                            {
                                return std::tuple(a.DrainingCount, a.TotalCount, a.MaxUnused) >
                                    std::tuple(b.DrainingCount, b.TotalCount, b.MaxUnused);
                            });

                        uint32_t evictedCount = 0u;
                        for (const ColdTexGroup& g : ColdTexGroupsScratch)
                        {
                            if (evictedCount >= proactiveBudget)
                                break;
                            if (evictedCount + g.TotalCount <= proactiveBudget)
                            {
                                for (uint32_t node = g.HeadNode; node != UINT32_MAX; node = ColdNodesScratch[node].NextNode)
                                {
                                    const uint32_t fi = ColdNodesScratch[node].FlatIdx;
                                    if (Textures[g.TexIdx].Tiles[fi].State == TileState::Mapped)
                                    {
                                        evictTile(g.TexIdx, fi);
                                        ++evictedCount;
                                    }
                                }
                            }
                            else
                            {
                                ColdTieBreakScratch.clear();
                                for (uint32_t node = g.HeadNode; node != UINT32_MAX; node = ColdNodesScratch[node].NextNode)
                                    ColdTieBreakScratch.push_back(ColdNodesScratch[node].FlatIdx);
                                const uint32_t ti = g.TexIdx;
                                const uint32_t needed = proactiveBudget - evictedCount;
                                std::partial_sort(
                                    ColdTieBreakScratch.begin(),
                                    ColdTieBreakScratch.begin() + std::min<size_t>(needed, ColdTieBreakScratch.size()),
                                    ColdTieBreakScratch.end(),
                                    [this, ti](uint32_t a, uint32_t b)
                                    {
                                        const ManagedTile& ta = Textures[ti].Tiles[a];
                                        const ManagedTile& tb = Textures[ti].Tiles[b];
                                        return std::tuple(
                                            Heaps[ta.Slot.HeapIdx].Draining, ta.UnusedCollections, ~static_cast<uint32_t>(ta.MipLevel), ~ta.LastTouchedTick) >
                                            std::tuple(
                                                Heaps[tb.Slot.HeapIdx].Draining, tb.UnusedCollections, ~static_cast<uint32_t>(tb.MipLevel), ~tb.LastTouchedTick);
                                    });
                                for (const uint32_t fi : ColdTieBreakScratch)
                                {
                                    if (evictedCount >= proactiveBudget)
                                        break;
                                    if (Textures[ti].Tiles[fi].State == TileState::Mapped)
                                    {
                                        evictTile(ti, fi);
                                        ++evictedCount;
                                    }
                                }
                            }
                        }

                        for (const ColdTexGroup& g : ColdTexGroupsScratch)
                            TexGroupMapScratch[g.TexIdx] = UINT32_MAX;
                    }
                }

                // B. Flat texture-clustered upload when free capacity covers pending ready tiles (minimizes UpdateTileMappings & MinMip updates);
                //    strict global (IsHot, MipLevel) order when constrained so scarce reclaimed slots never invert priority.
                RemainingReadyScratch.clear();
                if (!ReadyQueue.empty())
                {
                    ReadyOrderScratch.clear();
                    ReadyOrderScratch.reserve(ReadyQueue.size());

                    uint32_t hotWaiting = 0u;
                    const bool canGrowHeap = (pressure == MemoryPressure::Ample) && SUCCEEDED(LastHeapAllocResult);
                    const bool useStrictDemandOrder = !canGrowHeap && (TotalFreeSlots < ReadyQueue.size());
                    if (useStrictDemandOrder)
                    {
                        ReadySortScratch.clear();
                        ReadySortScratch.reserve(ReadyQueue.size());
                        for (uint32_t i = 0u; i < static_cast<uint32_t>(ReadyQueue.size()); ++i)
                        {
                            ReadyTile& r = ReadyQueue[i];
                            const ManagedTile& tile = Textures[r.ManagedTexIdx].Tiles[r.FlatTileIdx];
                            if (tile.State != TileState::ReadyToUpload)
                            {
                                ReleaseUploadSlot(r.UploadSlot);
                                ReleaseStaging(std::move(r.StagingBuffer));
                                continue;
                            }

                            const bool isHot = (tile.UnusedCollections == 0u);
                            if (isHot)
                                ++hotWaiting;

                            ReadySortScratch.push_back(ReadySortEntry{
                                isHot,
                                tile.MipLevel,
                                r.ManagedTexIdx,
                                tile.LastTouchedTick,
                                i
                            });
                        }

                        std::sort(
                            ReadySortScratch.begin(),
                            ReadySortScratch.end(),
                            [](const ReadySortEntry& a, const ReadySortEntry& b)
                            {
                                if (a.IsHot != b.IsHot)
                                    return a.IsHot > b.IsHot;
                                if (a.MipLevel != b.MipLevel)
                                    return a.MipLevel > b.MipLevel;
                                if (a.TexIdx != b.TexIdx)
                                    return a.TexIdx < b.TexIdx;
                                return a.LastTouchedTick > b.LastTouchedTick;
                            });

                        for (const ReadySortEntry& entry : ReadySortScratch)
                            ReadyOrderScratch.push_back(entry.ReadyIdx);
                    }
                    else
                    {
                        if (TexGroupMapScratch.size() < Textures.size())
                            TexGroupMapScratch.assign(Textures.size(), UINT32_MAX);
                        ReadyNodesScratch.clear();
                        ReadyTexGroupsScratch.clear();

                        for (uint32_t i = 0u; i < static_cast<uint32_t>(ReadyQueue.size()); ++i)
                        {
                            ReadyTile& r = ReadyQueue[i];
                            const ManagedTile& tile = Textures[r.ManagedTexIdx].Tiles[r.FlatTileIdx];
                            if (tile.State != TileState::ReadyToUpload)
                            {
                                ReleaseUploadSlot(r.UploadSlot);
                                ReleaseStaging(std::move(r.StagingBuffer));
                                continue;
                            }

                            const bool isHot = (tile.UnusedCollections == 0u);
                            if (isHot)
                                ++hotWaiting;

                            uint32_t groupIdx = TexGroupMapScratch[r.ManagedTexIdx];
                            if (groupIdx == UINT32_MAX)
                            {
                                groupIdx = static_cast<uint32_t>(ReadyTexGroupsScratch.size());
                                TexGroupMapScratch[r.ManagedTexIdx] = groupIdx;
                                ReadyTexGroupsScratch.push_back(ReadyTexGroup{
                                    r.ManagedTexIdx, UINT32_MAX, 0u, 0u, 0u, 0u, tile.LastTouchedTick
                                });
                            }
                            ReadyTexGroup& g = ReadyTexGroupsScratch[groupIdx];
                            const uint32_t nodeIdx = static_cast<uint32_t>(ReadyNodesScratch.size());
                            ReadyNodesScratch.push_back(ReadyNode{ i, g.HeadNode });
                            g.HeadNode = nodeIdx;
                            ++g.TotalCount;
                            if (isHot)
                            {
                                ++g.HotCount;
                                g.MaxHotMip = std::max<uint32_t>(g.MaxHotMip, tile.MipLevel);
                            }
                            else
                            {
                                g.MaxColdMip = std::max<uint32_t>(g.MaxColdMip, tile.MipLevel);
                            }
                            g.MaxTouchTick = std::max(g.MaxTouchTick, tile.LastTouchedTick);
                        }

                        // Strict hot-before-cold and MaxHotMip (computed from hot tiles only) prevent cold-tile key pollution.
                        std::sort(
                            ReadyTexGroupsScratch.begin(),
                            ReadyTexGroupsScratch.end(),
                            [](const ReadyTexGroup& a, const ReadyTexGroup& b)
                            {
                                const bool aHot = (a.HotCount > 0u);
                                const bool bHot = (b.HotCount > 0u);
                                if (aHot != bHot)
                                    return aHot > bHot;
                                if (aHot)
                                {
                                    return std::tuple(a.MaxHotMip, a.HotCount, a.MaxTouchTick) >
                                        std::tuple(b.MaxHotMip, b.HotCount, b.MaxTouchTick);
                                }
                                return std::tuple(a.MaxColdMip, a.TotalCount, a.MaxTouchTick) >
                                    std::tuple(b.MaxColdMip, b.TotalCount, b.MaxTouchTick);
                            });

                        // Emit pass 1 hot tiles (capped per texture) -> remaining hot overflow -> all cold tiles
                        // so every hot tile strictly precedes every cold tile while preserving per-texture batching.
                        ReadyHotOverflowScratch.clear();
                        ReadyColdScratch.clear();
                        for (const ReadyTexGroup& g : ReadyTexGroupsScratch)
                        {
                            ReadyGroupOrderScratch.clear();
                            for (uint32_t node = g.HeadNode; node != UINT32_MAX; node = ReadyNodesScratch[node].NextNode)
                                ReadyGroupOrderScratch.push_back(ReadyNodesScratch[node].ReadyIdx);
                            if (ReadyGroupOrderScratch.size() > 1u)
                            {
                                std::sort(ReadyGroupOrderScratch.begin(), ReadyGroupOrderScratch.end(), [this](uint32_t ia, uint32_t ib)
                                {
                                    const ReadyTile& a = ReadyQueue[ia];
                                    const ReadyTile& b = ReadyQueue[ib];
                                    const ManagedTile& ta = Textures[a.ManagedTexIdx].Tiles[a.FlatTileIdx];
                                    const ManagedTile& tb = Textures[b.ManagedTexIdx].Tiles[b.FlatTileIdx];
                                    return std::tuple(ta.UnusedCollections == 0u, ta.MipLevel, ta.LastTouchedTick) >
                                        std::tuple(tb.UnusedCollections == 0u, tb.MipLevel, tb.LastTouchedTick);
                                });
                            }

                            const size_t hotCount = g.HotCount;
                            const size_t pass1HotCount = std::min<size_t>(hotCount, kPass1MaxTilesPerTexture);
                            for (size_t k = 0u; k < pass1HotCount; ++k)
                                ReadyOrderScratch.push_back(ReadyGroupOrderScratch[k]);
                            for (size_t k = pass1HotCount; k < hotCount; ++k)
                                ReadyHotOverflowScratch.push_back(ReadyGroupOrderScratch[k]);
                            for (size_t k = hotCount; k < ReadyGroupOrderScratch.size(); ++k)
                                ReadyColdScratch.push_back(ReadyGroupOrderScratch[k]);

                            TexGroupMapScratch[g.TexIdx] = UINT32_MAX;
                        }
                        ReadyOrderScratch.insert(
                            ReadyOrderScratch.end(), ReadyHotOverflowScratch.begin(), ReadyHotOverflowScratch.end());
                        ReadyOrderScratch.insert(
                            ReadyOrderScratch.end(), ReadyColdScratch.begin(), ReadyColdScratch.end());
                    }

                    RemainingReadyScratch.reserve(ReadyOrderScratch.size());
                    bool grewHeapThisFrame = false;
                    uint32_t demandEvictions = 0u;
                    size_t demandVictimCursor = 0u;
                    bool demandVictimsBuilt = false;

                    for (const uint32_t readyIdx : ReadyOrderScratch)
                    {
                        ReadyTile& r = ReadyQueue[readyIdx];
                        const uint32_t ti = r.ManagedTexIdx;
                        ManagedTexture& tex = Textures[ti];
                        ManagedTile& tile = tex.Tiles[r.FlatTileIdx];
                        if (tile.State != TileState::ReadyToUpload)
                        {
                            ReleaseUploadSlot(r.UploadSlot);
                            ReleaseStaging(std::move(r.StagingBuffer));
                            continue;
                        }
                        if (tile.UnusedCollections > 0u && pressure != MemoryPressure::Ample)
                        {
                            tile.State = TileState::Unmapped;
                            RemoveActiveTile(ti, r.FlatTileIdx);
                            ReleaseUploadSlot(r.UploadSlot);
                            ReleaseStaging(std::move(r.StagingBuffer));
                            continue;
                        }
                        if (UploadsScratch.size() >= MaxTileUploadsPerFrame)
                        {
                            RemainingReadyScratch.push_back(std::move(r));
                            continue;
                        }

                        if (TotalFreeSlots == 0u && pressure == MemoryPressure::Ample && !grewHeapThisFrame)
                        {
                            if (AllocateHeapChunk() != UINT16_MAX)
                                grewHeapThisFrame = true;
                        }

                        if (TotalFreeSlots > 0u)
                        {
                            uint16_t heapIdx = FindAllocationHeap(/*excludeDraining=*/true);
                            if (heapIdx == UINT16_MAX)
                            {
                                ClearDrainingHeaps();
                                heapIdx = FindAllocationHeap(/*excludeDraining=*/false);
                            }
                            const TileSlotRef slot = PopFreeSlot(heapIdx);
                            Heaps[slot.HeapIdx].SlotOwners[slot.SlotIdx] = { ti, r.FlatTileIdx };
                            tile.State = TileState::Mapped;
                            tile.Slot = slot;
                            tile.ResidentIndex = static_cast<uint32_t>(ResidentTiles.size());
                            ASSERT(tile.ColdResidentIndex == UINT32_MAX);
                            ResidentTiles.push_back({ ti, r.FlatTileIdx });
                            tex.TileResidentFlags[r.FlatTileIdx] = 1u;
                            markMinMipDirty(ti);
                            if (tile.UnusedCollections == 0u && hotWaiting > 0u)
                                --hotWaiting;
                            tile.LastUsedFrame = FrameCounter;
                            tile.UnusedCollections = 0u;
                            UploadsScratch.push_back(UploadOp{
                                ti,
                                r.FlatTileIdx,
                                slot,
                                r.UploadSlot,
                                r.DstRowPitchBytes,
                                r.BoxWidthTexels,
                                r.BoxHeightTexels,
                                r.ValidBytes,
                                std::move(r.StagingBuffer)
                            });
                            continue;
                        }

                        if (tile.UnusedCollections > 0u)
                        {
                            tile.State = TileState::Unmapped;
                            RemoveActiveTile(ti, r.FlatTileIdx);
                            ReleaseUploadSlot(r.UploadSlot);
                            ReleaseStaging(std::move(r.StagingBuffer));
                            continue;
                        }

                        if (grewHeapThisFrame)
                        {
                            RemainingReadyScratch.push_back(std::move(r));
                            continue;
                        }

                        const size_t inFlightReclaim = DeferredFreeSlots.size() + PendingEvictedThisFrame.size();
                        const bool canEvictMore = (demandEvictions < MaxTileUploadsPerFrame && inFlightReclaim < hotWaiting);
                        if (!canEvictMore && inFlightReclaim > 0u)
                        {
                            RemainingReadyScratch.push_back(std::move(r));
                            continue;
                        }

                        if (!demandVictimsBuilt)
                        {
                            const size_t maxEvictions = (hotWaiting > inFlightReclaim)
                                ? std::min<size_t>(MaxTileUploadsPerFrame - demandEvictions, hotWaiting - inFlightReclaim)
                                : 0u;
                            const uint32_t victimsToCollect = static_cast<uint32_t>(std::max<size_t>(1u, maxEvictions));
                            CollectEvictionVictims(victimsToCollect, DemandVictimsScratch);
                            demandVictimsBuilt = true;
                        }

                        bool hasVictim = false;
                        uint32_t vTex = 0u, vFlat = 0u;
                        if (demandVictimCursor < DemandVictimsScratch.size())
                        {
                            vTex = DemandVictimsScratch[demandVictimCursor].TexIdx;
                            vFlat = DemandVictimsScratch[demandVictimCursor].FlatIdx;
                            const ManagedTile& vt = Textures[vTex].Tiles[vFlat];
                            hasVictim = (vt.UnusedCollections > 0u) || (tile.MipLevel > vt.MipLevel);
                        }

                        if (hasVictim && canEvictMore)
                        {
                            evictTile(vTex, vFlat);
                            ++demandVictimCursor;
                            ++demandEvictions;
                            RemainingReadyScratch.push_back(std::move(r));
                        }
                        else if (hasVictim || inFlightReclaim > 0u)
                        {
                            RemainingReadyScratch.push_back(std::move(r));
                        }
                        else
                        {
                            tile.State = TileState::Unmapped;
                            tile.RetryNotBeforeFrame = FrameCounter + 2u;
                            RemoveActiveTile(ti, r.FlatTileIdx);
                            ReleaseUploadSlot(r.UploadSlot);
                            ReleaseStaging(std::move(r.StagingBuffer));
                            if (hotWaiting > 0u)
                                --hotWaiting;
                        }
                    }

                    ReadyQueue.swap(RemainingReadyScratch);
                    RemainingReadyScratch.clear();
                }

                // B2. Commit previous frame's staged CopyTiles relocations into non-draining heaps.
                if (!StagedRelocations.empty())
                {
                    std::vector<StagedRelocation> pending;
                    pending.swap(StagedRelocations);

                    for (const StagedRelocation& sr : pending)
                    {
                        if (sr.TexIdx >= Textures.size() || sr.FlatIdx >= Textures[sr.TexIdx].Tiles.size())
                            continue;
                        ManagedTile& tile = Textures[sr.TexIdx].Tiles[sr.FlatIdx];
                        if (tile.State != TileState::Mapped ||
                            tile.Slot.HeapIdx != sr.SrcSlot.HeapIdx ||
                            tile.Slot.SlotIdx != sr.SrcSlot.SlotIdx ||
                            !Heaps[sr.SrcSlot.HeapIdx].Draining)
                            continue;

                        const uint16_t dstHeap = FindAllocationHeap(/*excludeDraining=*/true, /*excludeEmpty=*/true);
                        if (dstHeap == UINT16_MAX)
                            continue;

                        const TileSlotRef dstSlot = PopFreeSlot(dstHeap);
                        Heaps[sr.SrcSlot.HeapIdx].SlotOwners[sr.SrcSlot.SlotIdx] = {};
                        Heaps[dstSlot.HeapIdx].SlotOwners[dstSlot.SlotIdx] = { sr.TexIdx, sr.FlatIdx };
                        ++Heaps[sr.SrcSlot.HeapIdx].PendingDeferredCount;
                        PendingEvictedThisFrame.push_back(sr.SrcSlot);
                        --AllocatedTiles;
                        tile.Slot = dstSlot;
                        RelocateWritesScratch.push_back({ sr.TexIdx, sr.FlatIdx, dstSlot, sr.ScratchSlotIdx });
                    }
                }

                // B3. Refresh draining heap after A/B/B2 and stage only hot tiles into the GPU scratch buffer.
                const uint16_t drainingHeap = UpdateDrainingHeap(pressure);
                if (drainingHeap != UINT16_MAX)
                {
                    const uint32_t targetFree = CountRelocationTargetFreeSlots(drainingHeap, /*includeDeferred=*/false);
                    const uint32_t maxStage = std::min(kMaxTileRelocationsPerFrame, targetFree);
                    const HeapChunk& dh = Heaps[drainingHeap];
                    for (uint32_t slotIdx = 0u; slotIdx < dh.SlotOwners.size() && RelocateReadsScratch.size() < maxStage; ++slotIdx)
                    {
                        const ResidentRef owner = dh.SlotOwners[slotIdx];
                        if (!owner.IsValid()) continue;
                        ManagedTile& tile = Textures[owner.TexIdx].Tiles[owner.FlatIdx];
                        if (tile.State != TileState::Mapped) continue;
                        if (tile.UnusedCollections > 0u && tile.LastUsedFrame != FrameCounter) continue;
                        if (!EnsureRelocateScratchBuffer()) break;
                        const uint32_t scratchSlot = static_cast<uint32_t>(RelocateReadsScratch.size());
                        StagedRelocations.push_back({ owner.TexIdx, owner.FlatIdx, tile.Slot, scratchSlot });
                        RelocateReadsScratch.push_back({ owner.TexIdx, owner.FlatIdx, scratchSlot });
                    }
                }

                // Give new requests first use of empty capacity before retiring surplus heaps.
                RetireEmptyHeaps(now, pressure);

                if (UnmapsScratch.empty() && UploadsScratch.empty() && RelocateWritesScratch.empty() &&
                    RelocateReadsScratch.empty() && DirtyMinMipScratch.empty())
                {
                    return false;
                }

                // C. Graphics Queue UpdateTileMappings (unmaps per texture, maps per (texture, heap)) BEFORE GPU copies.
                std::sort(UnmapsScratch.begin(), UnmapsScratch.end(),
                    [](const ResidentRef& a, const ResidentRef& b) { return a.TexIdx < b.TexIdx; });
                for (size_t i = 0u, j = 0u; i < UnmapsScratch.size(); i = j)
                {
                    const uint32_t ti = UnmapsScratch[i].TexIdx;
                    while (j < UnmapsScratch.size() && UnmapsScratch[j].TexIdx == ti)
                        ++j;
                    const UINT n = static_cast<UINT>(j - i);
                    TileCoordsScratch.resize(n);
                    TileRegionsScratch.assign(n, { 1u, TRUE, 1u, 1u, 1u });
                    for (UINT k = 0u; k < n; ++k)
                    {
                        const ManagedTile& t = Textures[ti].Tiles[UnmapsScratch[i + k].FlatIdx];
                        TileCoordsScratch[k] = { t.TileX, t.TileY, 0u, t.MipLevel };
                    }
                    const D3D12_TILE_RANGE_FLAGS nullFlag = D3D12_TILE_RANGE_FLAG_NULL;
                    commandQueue->UpdateTileMappings(
                        Textures[ti].Texture->GetResource(), n, TileCoordsScratch.data(), TileRegionsScratch.data(),
                        nullptr, 1u, &nullFlag, nullptr, &n, D3D12_TILE_MAPPING_FLAG_NONE);
                }

                MapsScratch.reserve(UploadsScratch.size() + RelocateWritesScratch.size());
                for (const UploadOp& u : UploadsScratch)
                    MapsScratch.push_back({ u.TexIdx, u.FlatIdx, u.Slot });
                for (const RelocateWriteOp& rw : RelocateWritesScratch)
                    MapsScratch.push_back({ rw.TexIdx, rw.FlatIdx, rw.DstSlot });
                std::sort(MapsScratch.begin(), MapsScratch.end(), [](const MapOp& a, const MapOp& b)
                {
                    return std::tie(a.TexIdx, a.Slot.HeapIdx) < std::tie(b.TexIdx, b.Slot.HeapIdx);
                });
                for (size_t i = 0u, j = 0u; i < MapsScratch.size(); i = j)
                {
                    const uint32_t ti = MapsScratch[i].TexIdx;
                    const uint16_t hi = MapsScratch[i].Slot.HeapIdx;
                    while (j < MapsScratch.size() && MapsScratch[j].TexIdx == ti && MapsScratch[j].Slot.HeapIdx == hi)
                        ++j;
                    const UINT n = static_cast<UINT>(j - i);
                    TileCoordsScratch.resize(n);
                    TileRegionsScratch.assign(n, { 1u, TRUE, 1u, 1u, 1u });
                    TileFlagsScratch.assign(n, D3D12_TILE_RANGE_FLAG_NONE);
                    TileOffsetsScratch.resize(n);
                    TileCountsScratch.assign(n, 1u);
                    for (UINT k = 0u; k < n; ++k)
                    {
                        const ManagedTile& t = Textures[ti].Tiles[MapsScratch[i + k].FlatIdx];
                        TileCoordsScratch[k] = { t.TileX, t.TileY, 0u, t.MipLevel };
                        TileOffsetsScratch[k] = MapsScratch[i + k].Slot.SlotIdx;
                    }
                    commandQueue->UpdateTileMappings(
                        Textures[ti].Texture->GetResource(), n, TileCoordsScratch.data(), TileRegionsScratch.data(),
                        Heaps[hi].GetHeap(), n, TileFlagsScratch.data(), TileOffsetsScratch.data(), TileCountsScratch.data(),
                        D3D12_TILE_MAPPING_FLAG_NONE);
                }

                // D. Command list copies: (1) CopyTiles write-in + tile & MinMip uploads, (2) CopyTiles read-out, (3) GENERIC_READ.
                ID3D12GraphicsCommandList* cmdList = ctx.GetCommandList();
                const D3D12_TILE_REGION_SIZE singleTileRegion = { 1u, TRUE, 1u, 1u, 1u };
                auto copyTileWithScratch = [&](uint32_t ti, uint32_t fi, uint32_t scratchSlot, D3D12_TILE_COPY_FLAGS flags)
                {
                    const ManagedTile& t = Textures[ti].Tiles[fi];
                    const D3D12_TILED_RESOURCE_COORDINATE coord = { t.TileX, t.TileY, 0u, t.MipLevel };
                    cmdList->CopyTiles(
                        Textures[ti].Texture->GetResource(), &coord, &singleTileRegion,
                        RelocateScratchBuffer.GetResource(),
                        static_cast<UINT64>(scratchSlot) * D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES,
                        flags);
                };

                // Recompute dirty MinMip maps up front and skip barriers/uploads when residency bytes did not change.
                if (!DirtyMinMipScratch.empty())
                {
                    size_t changedCount = 0u;
                    for (uint32_t ti : DirtyMinMipScratch)
                    {
                        auto& m = Textures[ti];
                        m.MinMipDirty = false;
                        const FeedbackGridDesc& grid = m.Texture->GetFeedbackGrid();
                        ComputeMinMipResidencyMap(
                            m.Texture->GetTilingLayout(),
                            grid,
                            m.TileResidentFlags.data(),
                            m.TileResidentFlags.size(),
                            MinMipTempScratch);
                        if (MinMipTempScratch != m.MinMipCpuData)
                        {
                            m.MinMipCpuData.swap(MinMipTempScratch);
                            DirtyMinMipScratch[changedCount++] = ti;
                        }
                    }
                    DirtyMinMipScratch.resize(changedCount);
                }

                if (!UploadsScratch.empty() || !RelocateWritesScratch.empty() || !DirtyMinMipScratch.empty())
                {
                    if (!RelocateWritesScratch.empty())
                        ctx.TransitionResource(RelocateScratchBuffer, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    for (const UploadOp& u : UploadsScratch)
                        ctx.TransitionResource(*Textures[u.TexIdx].Texture, D3D12_RESOURCE_STATE_COPY_DEST);
                    for (const RelocateWriteOp& rw : RelocateWritesScratch)
                        ctx.TransitionResource(*Textures[rw.TexIdx].Texture, D3D12_RESOURCE_STATE_COPY_DEST);
                    for (uint32_t ti : DirtyMinMipScratch)
                        ctx.TransitionResource(Textures[ti].Texture->GetMinMipTexture(), D3D12_RESOURCE_STATE_COPY_DEST);
                    ctx.FlushResourceBarriers();

                    for (const RelocateWriteOp& rw : RelocateWritesScratch)
                        copyTileWithScratch(rw.TexIdx, rw.FlatIdx, rw.ScratchSlotIdx, D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE);

                    for (UploadOp& u : UploadsScratch)
                    {
                        const ManagedTile& t = Textures[u.TexIdx].Tiles[u.FlatIdx];
                        if (u.UploadSlot != UINT32_MAX)
                        {
                            CopyStagedTile(
                                ctx, *Textures[u.TexIdx].Texture, t.MipLevel, t.TileX, t.TileY,
                                u.UploadSlot, u.DstRowPitchBytes, u.BoxWidthTexels, u.BoxHeightTexels);
                            PendingUploadSlotsThisFrame.push_back(u.UploadSlot);
                        }
                        else
                        {
                            UploadStandardTile(ctx, *Textures[u.TexIdx].Texture, t.MipLevel, t.TileX, t.TileY, u.Buf->data(), u.ValidBytes);
                            ReleaseStaging(std::move(u.Buf));
                        }
                    }

                    for (uint32_t ti : DirtyMinMipScratch)
                    {
                        auto& m = Textures[ti];
                        const FeedbackGridDesc& grid = m.Texture->GetFeedbackGrid();
                        Detail::StageAndCopyTextureRegion(
                            ctx, m.Texture->GetMinMipTexture().GetResource(), 0u, 0u, 0u, DXGI_FORMAT_R8_UNORM,
                            grid.GridWidth, grid.GridHeight, m.MinMipCpuData.data(), grid.GridWidth, grid.GridHeight);
                    }
                }

                if (!RelocateReadsScratch.empty())
                {
                    ctx.TransitionResource(RelocateScratchBuffer, D3D12_RESOURCE_STATE_COPY_DEST);
                    for (const RelocateReadOp& rr : RelocateReadsScratch)
                        ctx.TransitionResource(*Textures[rr.TexIdx].Texture, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    ctx.FlushResourceBarriers();

                    for (const RelocateReadOp& rr : RelocateReadsScratch)
                        copyTileWithScratch(rr.TexIdx, rr.FlatIdx, rr.ScratchSlotIdx, D3D12_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER);
                }

                for (const UploadOp& u : UploadsScratch)
                    ctx.TransitionResource(*Textures[u.TexIdx].Texture, D3D12_RESOURCE_STATE_GENERIC_READ);
                for (const RelocateWriteOp& rw : RelocateWritesScratch)
                    ctx.TransitionResource(*Textures[rw.TexIdx].Texture, D3D12_RESOURCE_STATE_GENERIC_READ);
                for (const RelocateReadOp& rr : RelocateReadsScratch)
                    ctx.TransitionResource(*Textures[rr.TexIdx].Texture, D3D12_RESOURCE_STATE_GENERIC_READ);
                for (uint32_t ti : DirtyMinMipScratch)
                    ctx.TransitionResource(Textures[ti].Texture->GetMinMipTexture(), D3D12_RESOURCE_STATE_GENERIC_READ);
                if (!RelocateReadsScratch.empty())
                    ctx.TransitionResource(RelocateScratchBuffer, D3D12_RESOURCE_STATE_COPY_SOURCE);
                ctx.FlushResourceBarriers();

                const bool hadUploads = !UploadsScratch.empty();
                UploadsScratch.clear();
                if (hadUploads)
                    UploadVersion.fetch_add(1u, std::memory_order_relaxed);
                return true;
            }

            void CommitFrame(uint64_t fenceValue)
            {
                if (!Initialized) return;
                Collector.CommitCapture(fenceValue);
                const uint64_t slotFence = (fenceValue != 0u) ? fenceValue : Graphics::g_CommandManager.GetGraphicsQueue().GetNextFenceValue();
                for (TileSlotRef ref : PendingEvictedThisFrame)
                    DeferredFreeSlots.emplace_back(ref, slotFence);
                PendingEvictedThisFrame.clear();
                for (uint32_t uploadSlot : PendingUploadSlotsThisFrame)
                    DeferredUploadSlots.emplace_back(uploadSlot, slotFence);
                PendingUploadSlotsThisFrame.clear();
            }
        };

        BoolVar s_EnableVirtualTexturing("Renderer/Virtual Texturing/Enable", true);
        BoolVar s_VtAdaptiveMipBias("Renderer/Virtual Texturing/Adaptive Mip Bias", true);
        IntVar s_VtMaxUploadsPerFrame("Renderer/Virtual Texturing/Max Uploads Per Frame",
            static_cast<int32_t>(kDefaultMaxUploadsPerFrame), 1, 256, 8);
        IntVar s_VtMaxFeedbackTexturesPerFrame("Renderer/Virtual Texturing/Max Feedback Textures Per Frame",
            static_cast<int32_t>(kDefaultMaxFeedbackTexturesPerFrame), 0, 4096, 64);

        bool s_CheckedVtCommandLine = false;
        TextureStreamer s_Streamer;
        uint64_t s_NextSceneGeneration = 1u;

        void EnsureVtCommandLineApplied()
        {
            if (s_CheckedVtCommandLine)
                return;
            s_CheckedVtCommandLine = true;

            uint32_t v = 0u;
            if (CommandLineArgs::GetInteger(L"vt", v)) s_EnableVirtualTexturing = (v != 0u);
            if (CommandLineArgs::GetInteger(L"vtUploadsPerFrame", v)) s_VtMaxUploadsPerFrame = static_cast<int32_t>(std::clamp(v, 1u, 256u));
            if (CommandLineArgs::GetInteger(L"vtFeedbackPerFrame", v)) s_VtMaxFeedbackTexturesPerFrame = static_cast<int32_t>(std::min(v, 4096u));
        }
    } // namespace

    bool IsVirtualTexturingEnabled()
    {
        EnsureVtCommandLineApplied();
        return static_cast<bool>(s_EnableVirtualTexturing);
    }

    void InitializeSceneStreaming(const Model& model)
    {
        EnsureVtCommandLineApplied();
        std::vector<std::pair<uint32_t, SparseTexture*>> sparseTextures;
        for (size_t i = 0u; i < model.m_SparseTextures.size(); ++i)
        {
            SparseTexture* t = model.m_SparseTextures[i].get();
            if (t != nullptr && t->IsSparse() && t->HasFeedback() && t->HasMinMip())
                sparseTextures.emplace_back(static_cast<uint32_t>(i), t);
        }

        if (sparseTextures.empty() || model.m_VtContainer == nullptr)
        {
            if (s_Streamer.Initialized) s_Streamer.ResetScene(s_Streamer.SceneGeneration + 1u);
            return;
        }

        const uint32_t uploads = static_cast<uint32_t>(std::max<int32_t>(1, s_VtMaxUploadsPerFrame));
        const uint32_t maxFeedback = static_cast<uint32_t>(std::max<int32_t>(0, s_VtMaxFeedbackTexturesPerFrame));
        if (!s_Streamer.Initialized)
        {
            if (!s_Streamer.Initialize(Graphics::g_Device, kDefaultTilesPerHeap, uploads, maxFeedback))
            {
                Utility::Printf("Warning: Failed to initialize VT physical page pool.\n");
                return;
            }
        }
        else
        {
            s_Streamer.SetTuning(maxFeedback, uploads);
        }

        s_Streamer.BeginScene(s_NextSceneGeneration++, model.m_VtContainer, sparseTextures);

        ::GpuMemory::MemorySnapshot memSnap = {};
        if (::GpuMemory::GetMemorySnapshot(memSnap))
        {
            Utility::Printf(
                "TextureStreaming: %zu sparse tex | VtTails=%u blk/%.1f MiB (%u allocs/%.1f MiB) | VtPool=%u blk/%.1f MiB | Vg=%u blk/%.1f MiB\n",
                sparseTextures.size(),
                memSnap.VtResidentTails.BlockCount, memSnap.VtResidentTails.BlockBytes / (1024.0 * 1024.0),
                memSnap.VtResidentTails.AllocationCount, memSnap.VtResidentTails.AllocationBytes / (1024.0 * 1024.0),
                memSnap.VtPhysicalTilePool.BlockCount, memSnap.VtPhysicalTilePool.BlockBytes / (1024.0 * 1024.0),
                memSnap.VgGeometryChunks.BlockCount, memSnap.VgGeometryChunks.BlockBytes / (1024.0 * 1024.0));
            Utility::Printf(
                "TextureStreaming: D3D12MA Static=%u blk/%.1f MiB (%u allocs/%.1f MiB) | RT=%u blk/%.1f MiB | Local Usage=%.1f / %.1f MiB\n",
                memSnap.StaticDefault.BlockCount, memSnap.StaticDefault.BlockBytes / (1024.0 * 1024.0),
                memSnap.StaticDefault.AllocationCount, memSnap.StaticDefault.AllocationBytes / (1024.0 * 1024.0),
                memSnap.RenderTargets.BlockCount, memSnap.RenderTargets.BlockBytes / (1024.0 * 1024.0),
                memSnap.Budget.LocalUsageBytes / (1024.0 * 1024.0), memSnap.Budget.LocalBudgetBytes / (1024.0 * 1024.0));
        }
    }

    void EndSceneStreaming()
    {
        if (s_Streamer.Initialized)
            s_Streamer.ResetScene(s_Streamer.SceneGeneration + 1u);
    }

    void Shutdown() { s_Streamer.Shutdown(); }

    bool UpdateSceneStreaming(CommandContext& ctx)
    {
        if (!s_Streamer.Initialized)
            return false;
        s_Streamer.SetTuning(
            static_cast<uint32_t>(std::max<int32_t>(0, s_VtMaxFeedbackTexturesPerFrame)),
            static_cast<uint32_t>(std::max<int32_t>(1, s_VtMaxUploadsPerFrame)));
        return s_Streamer.Update(ctx, Graphics::g_CommandManager.GetGraphicsQueue().GetCommandQueue(),
            static_cast<bool>(s_VtAdaptiveMipBias), Renderer::IsCullFrozen());
    }

    bool BeginSceneFeedbackCapture(CommandContext& ctx)
    {
        return s_Streamer.Initialized && s_Streamer.Collector.BeginCapture(ctx, Renderer::s_TextureHeap.GetHeapPointer());
    }

    bool ResolveSceneFeedbackCapture(CommandContext& ctx)
    {
        return s_Streamer.Initialized && s_Streamer.Collector.ResolveCapture(ctx);
    }

    void CommitSceneStreamingFrame(uint64_t fenceValue) { s_Streamer.CommitFrame(fenceValue); }
    uint32_t GetUploadVersion() { return s_Streamer.UploadVersion.load(std::memory_order_relaxed); }

    float GetAdaptiveMipBias()
    {
        return (s_VtAdaptiveMipBias && s_Streamer.Initialized) ? s_Streamer.PressureBias.Bias : 0.0f;
    }

    StreamingStats GetStats()
    {
        StreamingStats stats{};
        if (!s_Streamer.Initialized)
            return stats;
        stats.Initialized = true;
        stats.ResidentTiles = s_Streamer.AllocatedTiles;
        stats.ActiveHeaps = s_Streamer.ActiveHeapCount;
        stats.CapacityTiles = s_Streamer.ActiveHeapCount * s_Streamer.TilesPerHeap;
        stats.PoolBytes = static_cast<uint64_t>(stats.CapacityTiles) * D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
        stats.TailBytes = static_cast<uint64_t>(s_Streamer.ResidentTailTiles) * D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
        stats.FreeingTiles = static_cast<uint32_t>(s_Streamer.DeferredFreeSlots.size() + s_Streamer.PendingEvictedThisFrame.size());
        stats.AdaptiveMipBias = GetAdaptiveMipBias();
        {
            std::lock_guard<std::mutex> lock(s_Streamer.IoMutex);
            stats.PendingIoTiles = static_cast<uint32_t>(
                s_Streamer.PendingReads.size() + s_Streamer.ActiveWorkerReads + s_Streamer.CompletedReads.size());
        }
        stats.PendingIoTiles += static_cast<uint32_t>(s_Streamer.ReadyQueue.size());
        return stats;
    }
}
