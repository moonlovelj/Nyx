#pragma once

#include "SparseTexture.h"
#include "TextureFeedback.h"

#include <cstdint>

class CommandContext;
class Model;

namespace TextureStreaming
{
    bool IsVirtualTexturingEnabled();

    void InitializeSceneStreaming(const Model& model);
    void EndSceneStreaming();
    void Shutdown();
    bool UpdateSceneStreaming(CommandContext& ctx);
    bool BeginSceneFeedbackCapture(CommandContext& ctx);
    bool ResolveSceneFeedbackCapture(CommandContext& ctx);
    void CommitSceneStreamingFrame(uint64_t fenceValue);
    uint32_t GetUploadVersion();
}
