#include "TextureStreaming.h"

#include "Model.h"
#include "Renderer.h"
#include "../Core/CommandContext.h"
#include "../Core/CommandListManager.h"
#include "../Core/EngineTuning.h"
#include "../Core/GraphicsCore.h"
#include "../Core/TemporalEffects.h"
#include "../Core/Util/CommandLineArg.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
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
        constexpr uint32_t kDefaultTilesPerHeap = 128u;               // 8 MiB per heap chunk (128 * 64 KiB)
        constexpr uint32_t kDefaultMaxUploadsPerFrame = 128u;         // 8 MiB/frame (matches 1-heap/frame growth cap)
        constexpr uint32_t kDefaultMaxFeedbackTexturesPerFrame = 1024u;
        constexpr uint32_t kMaxTileRelocationsPerFrame = 64u;         // 4 MiB GPU scratch buffer (64 * 64 KiB)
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
            /* Ample      */ {     60u,    2u,       256u,          4u,        3u,         1u,   -0.005f },
            /* Tight      */ {     16u,    1u,       256u,          1u,        1u,         1u,    0.040f },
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
                VirtualTileCoord Coord = {};
                TileState State = TileState::Unmapped;
                TileSlotRef Slot = {};
                uint32_t ResidentIndex = UINT32_MAX;
                uint32_t UnusedCollections = 0u;
                uint64_t LastUsedFrame = 0u;
                uint64_t LastTouchedTick = 0u;
                uint64_t RetryNotBeforeFrame = 0u;
            };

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
            };

            struct IoReadResult
            {
                uint64_t SceneGeneration = 0u;
                uint32_t ManagedTexIdx = 0u;
                uint32_t FlatTileIdx = 0u;
                StagingBufferPtr StagingBuffer;
                uint32_t ValidBytes = 0u;
                bool Success = false;
            };

            struct ReadyTile
            {
                uint32_t ManagedTexIdx = 0u;
                uint32_t FlatTileIdx = 0u;
                StagingBufferPtr StagingBuffer;
                uint32_t ValidBytes = 0u;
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

            GpuResource RelocateScratchBuffer;
            std::vector<StagedRelocation> StagedRelocations;

            std::shared_ptr<const Graphics::NyxVtContainer> Container;
            std::vector<ManagedTexture> Textures;
            std::unordered_map<const SparseTexture*, uint32_t> TextureLookup;
            std::vector<ResidentRef> ResidentTiles;
            FeedbackCollector Collector;
            std::vector<ReadyTile> ReadyQueue;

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

            StagingBufferPtr AcquireStaging()
            {
                std::lock_guard<std::mutex> lock(IoMutex);
                if (!StagingPool.empty())
                {
                    StagingBufferPtr b = std::move(StagingPool.back());
                    StagingPool.pop_back();
                    return b;
                }
                return std::make_unique<std::array<uint8_t, kTileStagingBufferBytes>>();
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

                // Select the sparsest non-full active heap (tail-most on tie) when other non-empty heaps have >= 4 heaps of spare headroom.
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
                        if (tile.State != TileState::Mapped || !tile.Slot.IsValid()) continue;
                        mappedSlots.push_back(tile.Slot);
                        coords.push_back({ tile.Coord.TileX, tile.Coord.TileY, 0u, tile.Coord.MipLevel });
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

                for (ReadyTile& r : ReadyQueue) ReleaseStaging(std::move(r.StagingBuffer));
                ReadyQueue.clear();
                StagedRelocations.clear();
                for (HeapChunk& h : Heaps)
                {
                    if (h.IsActive())
                        std::fill(h.SlotOwners.begin(), h.SlotOwners.end(), ResidentRef{});
                    h.Draining = false;
                }
                Textures.clear();
                TextureLookup.clear();
                ResidentTiles.clear();
                Container.reset();
                AllocatedTiles = ResidentTailTiles = 0u;
                PressureBias.Bias = 0.0f;
                Collector.Reset();
                Collector.SetMaxTexturesPerCapture(MaxFeedbackTexturesPerFrame);
                ReclaimDeferredSlots(now);
            }

            void IoWorkerMain()
            {
                while (true)
                {
                    IoReadRequest req;
                    {
                        std::unique_lock<std::mutex> lock(IoMutex);
                        IoCv.wait(lock, [this]() { return StopWorkers || !PendingReads.empty(); });
                        if (StopWorkers) break;
                        req = std::move(PendingReads.front());
                        PendingReads.pop_front();
                        ++ActiveWorkerReads;
                    }

                    IoReadResult res{ req.SceneGeneration, req.ManagedTexIdx, req.FlatTileIdx };
                    if (req.SceneGeneration == AtomicSceneGen.load(std::memory_order_acquire) &&
                        req.Container != nullptr && req.Container->IsOpen())
                    {
                        Graphics::NyxVtTileInfo info;
                        if (req.Container->GetTileInfo(req.NyxVtTexId, req.Coord.MipLevel, req.Coord.TileX, req.Coord.TileY, info) &&
                            info.UncompressedBytes > 0u && info.UncompressedBytes <= kTileStagingBufferBytes)
                        {
                            StagingBufferPtr buf = AcquireStaging();
                            if (req.Container->ReadTile(req.NyxVtTexId, req.Coord.MipLevel, req.Coord.TileX, req.Coord.TileY,
                                    buf->data(), kTileStagingBufferBytes))
                            {
                                res.StagingBuffer = std::move(buf);
                                res.ValidBytes = info.UncompressedBytes;
                                res.Success = true;
                            }
                            else
                            {
                                ReleaseStaging(std::move(buf));
                            }
                        }
                    }

                    {
                        std::lock_guard<std::mutex> lock(IoMutex);
                        --ActiveWorkerReads;
                        CompletedReads.push_back(std::move(res));
                    }
                }
            }

            void ProcessFeedback(const std::vector<FeedbackReadbackResult>& results)
            {
                if (results.empty() || Textures.empty() || Container == nullptr)
                    return;

                std::vector<std::tuple<uint32_t, uint32_t, uint32_t>> candidates; // (mip, texIdx, flatIdx)

                // Only collected textures advance UnusedCollections; skipped textures do not age.
                for (const FeedbackReadbackResult& fb : results)
                {
                    auto it = TextureLookup.find(fb.Texture);
                    if (it == TextureLookup.end()) continue;

                    ManagedTexture& tex = Textures[it->second];
                    const TextureTilingLayout& tiling = tex.Texture->GetTilingLayout();
                    ++TouchTick;

                    std::vector<uint8_t> reqMask(tex.Tiles.size(), 0u);
                    for (const VirtualTileCoord& c : fb.RequestedTiles)
                    {
                        if (c.MipLevel >= tex.MipTileOffsets.size()) continue;
                        const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[c.MipLevel];
                        if (c.TileX < sub.WidthInTiles && c.TileY < sub.HeightInTiles)
                            reqMask[tex.MipTileOffsets[c.MipLevel] + c.TileY * sub.WidthInTiles + c.TileX] = 1u;
                    }

                    for (uint32_t fi = 0u; fi < tex.Tiles.size(); ++fi)
                    {
                        ManagedTile& tile = tex.Tiles[fi];
                        if (reqMask[fi] != 0u)
                        {
                            tile.UnusedCollections = 0u;
                            tile.LastUsedFrame = FrameCounter;
                            tile.LastTouchedTick = TouchTick;
                            if (tile.State == TileState::Unmapped && FrameCounter >= tile.RetryNotBeforeFrame)
                                candidates.emplace_back(tile.Coord.MipLevel, it->second, fi);
                        }
                        else if ((tile.State == TileState::Mapped || tile.State == TileState::ReadyToUpload) &&
                            tile.UnusedCollections < UINT32_MAX)
                        {
                            ++tile.UnusedCollections;
                        }
                    }
                }

                if (candidates.empty()) return;
                std::stable_sort(candidates.begin(), candidates.end(),
                    [](const auto& a, const auto& b) { return std::get<0>(a) > std::get<0>(b); });

                uint32_t enqueued = 0u;
                {
                    std::lock_guard<std::mutex> lock(IoMutex);
                    size_t inFlight = PendingReads.size() + ActiveWorkerReads + ReadyQueue.size();
                    for (const auto& [mip, texIdx, flatIdx] : candidates)
                    {
                        if (inFlight >= MaxPendingIoReads) break;
                        ManagedTile& tile = Textures[texIdx].Tiles[flatIdx];
                        if (tile.State != TileState::Unmapped) continue;
                        tile.State = TileState::QueuedOrReading;
                        PendingReads.push_back(IoReadRequest{
                            SceneGeneration, Container, texIdx, Textures[texIdx].NyxVtTextureId, tile.Coord, flatIdx });
                        ++inFlight;
                        ++enqueued;
                    }
                }
                if (enqueued > 0u) IoCv.notify_all();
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
                        ReleaseStaging(std::move(res.StagingBuffer));
                        continue;
                    }
                    ManagedTile& tile = Textures[res.ManagedTexIdx].Tiles[res.FlatTileIdx];
                    if (tile.State != TileState::QueuedOrReading)
                    {
                        ReleaseStaging(std::move(res.StagingBuffer));
                        continue;
                    }
                    if (!res.Success || res.StagingBuffer == nullptr || res.ValidBytes == 0u)
                    {
                        tile.State = TileState::Unmapped;
                        tile.RetryNotBeforeFrame = FrameCounter + FailedTileRetryCooldownFrames;
                        ReleaseStaging(std::move(res.StagingBuffer));
                        continue;
                    }
                    tile.State = TileState::ReadyToUpload;
                    ReadyQueue.push_back(ReadyTile{ res.ManagedTexIdx, res.FlatTileIdx, std::move(res.StagingBuffer), res.ValidBytes });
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

                out.reserve(maxCount);
                for (const ResidentRef ref : ResidentTiles)
                {
                    const ManagedTile& t = Textures[ref.TexIdx].Tiles[ref.FlatIdx];
                    const bool isCold = (t.UnusedCollections > 0u);
                    const EvictionCandidate::Key key{ isCold, t.UnusedCollections, ~t.Coord.MipLevel, ~t.LastTouchedTick };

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
                        for (uint32_t ty = 0u; ty < sub.HeightInTiles; ++ty)
                            for (uint32_t tx = 0u; tx < sub.WidthInTiles; ++tx)
                                m.Tiles[m.MipTileOffsets[mip] + ty * sub.WidthInTiles + tx].Coord = { mip, tx, ty };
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
                ASSERT(PendingEvictedThisFrame.empty(), "TextureStreaming: CommitFrame must be called after Update");

                ReclaimDeferredSlots(now);

                Graphics::VideoMemoryInfo memInfo{};
                const MemoryPressure pressure = Graphics::QueryVideoMemoryPressure(&memInfo);
                const PressurePolicy& policy = GetPressurePolicy(pressure);
                PressureBias.Update(memInfo, pressure, enableAdaptiveMipBias, cullFrozen, kMaxAdaptiveMipBias,
                    GetPressurePolicy(MemoryPressure::Tight).BiasDeltaPerFrame,
                    GetPressurePolicy(MemoryPressure::OverBudget).BiasDeltaPerFrame,
                    -GetPressurePolicy(MemoryPressure::Ample).BiasDeltaPerFrame);

                std::vector<FeedbackReadbackResult> polled;
                if (Collector.PollCompletedFeedback(polled))
                    ProcessFeedback(polled);

                DrainCompletedIo();
                if (Textures.empty())
                {
                    StagedRelocations.clear();
                    ClearDrainingHeaps();
                    RetireEmptyHeaps(now, pressure);
                    return false;
                }

                struct MapOp { uint32_t TexIdx, FlatIdx; TileSlotRef Slot; };
                struct UploadOp { uint32_t TexIdx, FlatIdx; TileSlotRef Slot; uint32_t ValidBytes; StagingBufferPtr Buf; };
                struct RelocateWriteOp { uint32_t TexIdx, FlatIdx; TileSlotRef DstSlot; uint32_t ScratchSlotIdx; };
                struct RelocateReadOp { uint32_t TexIdx, FlatIdx; uint32_t ScratchSlotIdx; };
                std::vector<ResidentRef> unmaps;
                std::vector<UploadOp> uploads;
                std::vector<RelocateWriteOp> relocateWrites;
                std::vector<RelocateReadOp> relocateReads;
                std::vector<uint32_t> dirtyMinMipTextures;

                auto markMinMipDirty = [&](uint32_t ti)
                {
                    if (!Textures[ti].MinMipDirty)
                    {
                        Textures[ti].MinMipDirty = true;
                        dirtyMinMipTextures.push_back(ti);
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
                    Heaps[tile.Slot.HeapIdx].SlotOwners[tile.Slot.SlotIdx] = {};
                    ++Heaps[tile.Slot.HeapIdx].PendingDeferredCount;
                    PendingEvictedThisFrame.push_back(tile.Slot);
                    tile.Slot = {};
                    tile.State = TileState::Unmapped;
                    tile.UnusedCollections = 0u;
                    tex.TileResidentFlags[fi] = 0u;
                    markMinMipDirty(ti);
                    --AllocatedTiles;
                    unmaps.push_back({ ti, fi });
                };

                // Select/maintain draining heap before Step A so newly draining sparse heaps evict aged cold tiles first.
                UpdateDrainingHeap(pressure);

                // A. Every frame (regardless of uploads), proactively evict cold pages according to VRAM watermark.
                // Never evict pages still inside the active TAA/DLSS jitter + feedback rotation + readback window (even under OverBudget).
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
                    using ColdKey = std::tuple<bool, uint32_t, uint32_t, uint64_t, uint32_t, uint32_t>;
                    std::vector<ColdKey> coldCandidates;

                    for (const ResidentRef ref : ResidentTiles)
                    {
                        const ManagedTile& t = Textures[ref.TexIdx].Tiles[ref.FlatIdx];
                        if (t.UnusedCollections == 0u)
                            continue;
                        const bool inDrainingHeap = Heaps[t.Slot.HeapIdx].Draining;
                        const uint64_t ageFrames = (FrameCounter > t.LastUsedFrame) ? (FrameCounter - t.LastUsedFrame) : 0u;
                        const bool eligible =
                            (t.UnusedCollections >= policy.MinUnusedCollections && ageFrames > coldEvictAge) ||
                            (inDrainingHeap && ageFrames > drainingColdAge);
                        if (eligible)
                            coldCandidates.emplace_back(inDrainingHeap, t.UnusedCollections, ~t.Coord.MipLevel, ~t.LastTouchedTick, ref.TexIdx, ref.FlatIdx);
                    }

                    if (!coldCandidates.empty())
                    {
                        const size_t evictCount = std::min<size_t>(coldCandidates.size(), proactiveBudget);
                        std::partial_sort(coldCandidates.begin(), coldCandidates.begin() + evictCount, coldCandidates.end(),
                            [](const ColdKey& a, const ColdKey& b) { return a > b; });
                        for (size_t i = 0u; i < evictCount; ++i)
                            evictTile(std::get<4>(coldCandidates[i]), std::get<5>(coldCandidates[i]));
                    }
                }

                // B. Allocate slots for ready tiles; grow at most 1 heap per frame when Ample, else evict on demand.
                std::stable_sort(ReadyQueue.begin(), ReadyQueue.end(), [this](const ReadyTile& a, const ReadyTile& b)
                {
                    const auto& ta = Textures[a.ManagedTexIdx].Tiles[a.FlatTileIdx];
                    const auto& tb = Textures[b.ManagedTexIdx].Tiles[b.FlatTileIdx];
                    return std::tuple(ta.UnusedCollections == 0u, ta.Coord.MipLevel, ta.LastTouchedTick) >
                        std::tuple(tb.UnusedCollections == 0u, tb.Coord.MipLevel, tb.LastTouchedTick);
                });

                std::vector<ReadyTile> remaining;
                remaining.reserve(ReadyQueue.size());
                uint32_t hotWaiting = 0u;
                for (const ReadyTile& r : ReadyQueue)
                    if (Textures[r.ManagedTexIdx].Tiles[r.FlatTileIdx].State == TileState::ReadyToUpload &&
                        Textures[r.ManagedTexIdx].Tiles[r.FlatTileIdx].UnusedCollections == 0u)
                        ++hotWaiting;

                bool grewHeapThisFrame = false;
                uint32_t demandEvictions = 0u;
                std::vector<EvictionCandidate> demandVictims;
                size_t demandVictimCursor = 0u;
                bool demandVictimsBuilt = false;
                for (ReadyTile& r : ReadyQueue)
                {
                    auto& tex = Textures[r.ManagedTexIdx];
                    auto& tile = tex.Tiles[r.FlatTileIdx];
                    if (tile.State != TileState::ReadyToUpload) { ReleaseStaging(std::move(r.StagingBuffer)); continue; }
                    if (uploads.size() >= MaxTileUploadsPerFrame) { remaining.push_back(std::move(r)); continue; }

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
                        Heaps[slot.HeapIdx].SlotOwners[slot.SlotIdx] = { r.ManagedTexIdx, r.FlatTileIdx };
                        tile.State = TileState::Mapped;
                        tile.Slot = slot;
                        tile.ResidentIndex = static_cast<uint32_t>(ResidentTiles.size());
                        ResidentTiles.push_back({ r.ManagedTexIdx, r.FlatTileIdx });
                        tex.TileResidentFlags[r.FlatTileIdx] = 1u;
                        markMinMipDirty(r.ManagedTexIdx);
                        if (tile.UnusedCollections == 0u && hotWaiting > 0u) --hotWaiting;
                        tile.LastUsedFrame = FrameCounter;
                        tile.UnusedCollections = 0u;
                        uploads.push_back({ r.ManagedTexIdx, r.FlatTileIdx, slot, r.ValidBytes, std::move(r.StagingBuffer) });
                        continue;
                    }

                    if (tile.UnusedCollections > 0u)
                    {
                        tile.State = TileState::Unmapped;
                        ReleaseStaging(std::move(r.StagingBuffer));
                        continue;
                    }

                    if (grewHeapThisFrame)
                    {
                        remaining.push_back(std::move(r));
                        continue;
                    }

                    const size_t inFlightReclaim = DeferredFreeSlots.size() + PendingEvictedThisFrame.size();
                    const bool canEvictMore = (demandEvictions < MaxTileUploadsPerFrame && inFlightReclaim < hotWaiting);
                    if (!canEvictMore && inFlightReclaim > 0u)
                    {
                        remaining.push_back(std::move(r));
                        continue;
                    }

                    if (!demandVictimsBuilt)
                    {
                        CollectEvictionVictims(MaxTileUploadsPerFrame, demandVictims);
                        demandVictimsBuilt = true;
                    }

                    bool hasVictim = false;
                    uint32_t vTex = 0u, vFlat = 0u;
                    if (demandVictimCursor < demandVictims.size())
                    {
                        vTex = demandVictims[demandVictimCursor].TexIdx;
                        vFlat = demandVictims[demandVictimCursor].FlatIdx;
                        const ManagedTile& vt = Textures[vTex].Tiles[vFlat];
                        hasVictim = (vt.UnusedCollections > 0u) || (tile.Coord.MipLevel > vt.Coord.MipLevel);
                    }

                    if (hasVictim && canEvictMore)
                    {
                        evictTile(vTex, vFlat);
                        ++demandVictimCursor;
                        ++demandEvictions;
                        remaining.push_back(std::move(r));
                    }
                    else if (hasVictim || inFlightReclaim > 0u)
                    {
                        remaining.push_back(std::move(r));
                    }
                    else
                    {
                        tile.State = TileState::Unmapped;
                        tile.RetryNotBeforeFrame = FrameCounter + 2u;
                        ReleaseStaging(std::move(r.StagingBuffer));
                        if (hotWaiting > 0u) --hotWaiting;
                    }
                }
                ReadyQueue = std::move(remaining);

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
                        relocateWrites.push_back({ sr.TexIdx, sr.FlatIdx, dstSlot, sr.ScratchSlotIdx });
                    }
                }

                // B3. Refresh draining heap after A/B/B2 and stage only hot tiles into the GPU scratch buffer.
                const uint16_t drainingHeap = UpdateDrainingHeap(pressure);
                if (drainingHeap != UINT16_MAX)
                {
                    const uint32_t targetFree = CountRelocationTargetFreeSlots(drainingHeap, /*includeDeferred=*/false);
                    const uint32_t maxStage = std::min(kMaxTileRelocationsPerFrame, targetFree);
                    const HeapChunk& dh = Heaps[drainingHeap];
                    for (uint32_t slotIdx = 0u; slotIdx < dh.SlotOwners.size() && relocateReads.size() < maxStage; ++slotIdx)
                    {
                        const ResidentRef owner = dh.SlotOwners[slotIdx];
                        if (!owner.IsValid()) continue;
                        ManagedTile& tile = Textures[owner.TexIdx].Tiles[owner.FlatIdx];
                        if (tile.State != TileState::Mapped) continue;
                        if (tile.UnusedCollections > 0u && tile.LastUsedFrame != FrameCounter) continue;
                        if (!EnsureRelocateScratchBuffer()) break;
                        const uint32_t scratchSlot = static_cast<uint32_t>(relocateReads.size());
                        StagedRelocations.push_back({ owner.TexIdx, owner.FlatIdx, tile.Slot, scratchSlot });
                        relocateReads.push_back({ owner.TexIdx, owner.FlatIdx, scratchSlot });
                    }
                }

                // Give new requests first use of empty capacity before retiring surplus heaps.
                RetireEmptyHeaps(now, pressure);

                if (unmaps.empty() && uploads.empty() && relocateWrites.empty() && relocateReads.empty() && dirtyMinMipTextures.empty())
                    return false;

                // C. Graphics Queue UpdateTileMappings (unmaps per texture, maps per (texture, heap)) BEFORE GPU copies.
                std::sort(unmaps.begin(), unmaps.end(), [](const ResidentRef& a, const ResidentRef& b) { return a.TexIdx < b.TexIdx; });
                for (size_t i = 0u, j = 0u; i < unmaps.size(); i = j)
                {
                    const uint32_t ti = unmaps[i].TexIdx;
                    while (j < unmaps.size() && unmaps[j].TexIdx == ti) ++j;
                    const UINT n = static_cast<UINT>(j - i);
                    std::vector<D3D12_TILED_RESOURCE_COORDINATE> coords(n);
                    std::vector<D3D12_TILE_REGION_SIZE> regions(n, { 1u, TRUE, 1u, 1u, 1u });
                    for (UINT k = 0u; k < n; ++k)
                    {
                        const VirtualTileCoord& c = Textures[ti].Tiles[unmaps[i + k].FlatIdx].Coord;
                        coords[k] = { c.TileX, c.TileY, 0u, c.MipLevel };
                    }
                    const D3D12_TILE_RANGE_FLAGS nullFlag = D3D12_TILE_RANGE_FLAG_NULL;
                    commandQueue->UpdateTileMappings(
                        Textures[ti].Texture->GetResource(), n, coords.data(), regions.data(),
                        nullptr, 1u, &nullFlag, nullptr, &n, D3D12_TILE_MAPPING_FLAG_NONE);
                }

                std::vector<MapOp> maps;
                maps.reserve(uploads.size() + relocateWrites.size());
                for (const UploadOp& u : uploads)
                    maps.push_back({ u.TexIdx, u.FlatIdx, u.Slot });
                for (const RelocateWriteOp& rw : relocateWrites)
                    maps.push_back({ rw.TexIdx, rw.FlatIdx, rw.DstSlot });
                std::sort(maps.begin(), maps.end(), [](const MapOp& a, const MapOp& b)
                {
                    return std::tie(a.TexIdx, a.Slot.HeapIdx) < std::tie(b.TexIdx, b.Slot.HeapIdx);
                });
                for (size_t i = 0u, j = 0u; i < maps.size(); i = j)
                {
                    const uint32_t ti = maps[i].TexIdx;
                    const uint16_t hi = maps[i].Slot.HeapIdx;
                    while (j < maps.size() && maps[j].TexIdx == ti && maps[j].Slot.HeapIdx == hi) ++j;
                    const UINT n = static_cast<UINT>(j - i);
                    std::vector<D3D12_TILED_RESOURCE_COORDINATE> coords(n);
                    std::vector<D3D12_TILE_REGION_SIZE> regions(n, { 1u, TRUE, 1u, 1u, 1u });
                    std::vector<D3D12_TILE_RANGE_FLAGS> flags(n, D3D12_TILE_RANGE_FLAG_NONE);
                    std::vector<UINT> offsets(n), counts(n, 1u);
                    for (UINT k = 0u; k < n; ++k)
                    {
                        const VirtualTileCoord& c = Textures[ti].Tiles[maps[i + k].FlatIdx].Coord;
                        coords[k] = { c.TileX, c.TileY, 0u, c.MipLevel };
                        offsets[k] = maps[i + k].Slot.SlotIdx;
                    }
                    commandQueue->UpdateTileMappings(
                        Textures[ti].Texture->GetResource(), n, coords.data(), regions.data(),
                        Heaps[hi].GetHeap(), n, flags.data(), offsets.data(), counts.data(), D3D12_TILE_MAPPING_FLAG_NONE);
                }

                // D. Command list copies: (1) CopyTiles write-in + tile & MinMip uploads, (2) CopyTiles read-out, (3) GENERIC_READ.
                ID3D12GraphicsCommandList* cmdList = ctx.GetCommandList();
                const D3D12_TILE_REGION_SIZE singleTileRegion = { 1u, TRUE, 1u, 1u, 1u };
                auto copyTileWithScratch = [&](uint32_t ti, uint32_t fi, uint32_t scratchSlot, D3D12_TILE_COPY_FLAGS flags)
                {
                    const VirtualTileCoord& c = Textures[ti].Tiles[fi].Coord;
                    const D3D12_TILED_RESOURCE_COORDINATE coord = { c.TileX, c.TileY, 0u, c.MipLevel };
                    cmdList->CopyTiles(
                        Textures[ti].Texture->GetResource(), &coord, &singleTileRegion,
                        RelocateScratchBuffer.GetResource(),
                        static_cast<UINT64>(scratchSlot) * D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES,
                        flags);
                };

                if (!uploads.empty() || !relocateWrites.empty() || !dirtyMinMipTextures.empty())
                {
                    if (!relocateWrites.empty())
                        ctx.TransitionResource(RelocateScratchBuffer, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    for (const UploadOp& u : uploads)
                        ctx.TransitionResource(*Textures[u.TexIdx].Texture, D3D12_RESOURCE_STATE_COPY_DEST);
                    for (const RelocateWriteOp& rw : relocateWrites)
                        ctx.TransitionResource(*Textures[rw.TexIdx].Texture, D3D12_RESOURCE_STATE_COPY_DEST);
                    for (uint32_t ti : dirtyMinMipTextures)
                        ctx.TransitionResource(Textures[ti].Texture->GetMinMipTexture(), D3D12_RESOURCE_STATE_COPY_DEST);
                    ctx.FlushResourceBarriers();

                    for (const RelocateWriteOp& rw : relocateWrites)
                        copyTileWithScratch(rw.TexIdx, rw.FlatIdx, rw.ScratchSlotIdx, D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE);

                    for (UploadOp& u : uploads)
                    {
                        const VirtualTileCoord& c = Textures[u.TexIdx].Tiles[u.FlatIdx].Coord;
                        UploadStandardTile(ctx, *Textures[u.TexIdx].Texture, c.MipLevel, c.TileX, c.TileY, u.Buf->data(), u.ValidBytes);
                        ReleaseStaging(std::move(u.Buf));
                    }

                    for (uint32_t ti : dirtyMinMipTextures)
                    {
                        auto& m = Textures[ti];
                        const FeedbackGridDesc& grid = m.Texture->GetFeedbackGrid();
                        ComputeMinMipResidencyMap(m.Texture->GetTilingLayout(), grid, m.TileResidentFlags.data(), m.TileResidentFlags.size(), m.MinMipCpuData);
                        Detail::StageAndCopyTextureRegion(
                            ctx, m.Texture->GetMinMipTexture().GetResource(), 0u, 0u, 0u, DXGI_FORMAT_R8_UNORM,
                            grid.GridWidth, grid.GridHeight, m.MinMipCpuData.data(), grid.GridWidth, grid.GridHeight);
                        m.MinMipDirty = false;
                        ctx.TransitionResource(m.Texture->GetMinMipTexture(), D3D12_RESOURCE_STATE_GENERIC_READ);
                    }
                }

                if (!relocateReads.empty())
                {
                    ctx.TransitionResource(RelocateScratchBuffer, D3D12_RESOURCE_STATE_COPY_DEST);
                    for (const RelocateReadOp& rr : relocateReads)
                        ctx.TransitionResource(*Textures[rr.TexIdx].Texture, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    ctx.FlushResourceBarriers();

                    for (const RelocateReadOp& rr : relocateReads)
                        copyTileWithScratch(rr.TexIdx, rr.FlatIdx, rr.ScratchSlotIdx, D3D12_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER);
                }

                for (const UploadOp& u : uploads)
                    ctx.TransitionResource(*Textures[u.TexIdx].Texture, D3D12_RESOURCE_STATE_GENERIC_READ);
                for (const RelocateWriteOp& rw : relocateWrites)
                    ctx.TransitionResource(*Textures[rw.TexIdx].Texture, D3D12_RESOURCE_STATE_GENERIC_READ);
                for (const RelocateReadOp& rr : relocateReads)
                    ctx.TransitionResource(*Textures[rr.TexIdx].Texture, D3D12_RESOURCE_STATE_GENERIC_READ);
                if (!relocateReads.empty())
                    ctx.TransitionResource(RelocateScratchBuffer, D3D12_RESOURCE_STATE_COPY_SOURCE);
                ctx.FlushResourceBarriers();

                if (!uploads.empty())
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
