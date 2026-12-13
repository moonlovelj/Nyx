#pragma once

#include "SparseTexture.h"
#include "TextureFeedback.h"

#include <cstdint>

class CommandContext;
class Model;

namespace TextureStreaming
{
    struct StreamingStats
    {
        bool Initialized = false;
        uint32_t ResidentTiles = 0;
        uint32_t CapacityTiles = 0;
        uint32_t ActiveHeaps = 0;
        uint64_t PoolBytes = 0;
        uint64_t TailBytes = 0;
        uint32_t FreeingTiles = 0;
        uint32_t PendingIoTiles = 0;
        float AdaptiveMipBias = 0.0f;
    };

    bool IsVirtualTexturingEnabled();

    void InitializeSceneStreaming(const Model& model);
    void EndSceneStreaming();
    void Shutdown();
    bool UpdateSceneStreaming(CommandContext& ctx);
    bool BeginSceneFeedbackCapture(CommandContext& ctx);
    bool ResolveSceneFeedbackCapture(CommandContext& ctx);
    void CommitSceneStreamingFrame(uint64_t fenceValue);
    uint32_t GetUploadVersion();
    float GetAdaptiveMipBias();
    StreamingStats GetStats();
}
