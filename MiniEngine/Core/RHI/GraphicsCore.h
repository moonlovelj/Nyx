//
// Copyright (c) Microsoft. All rights reserved.
// This code is licensed under the MIT License (MIT).
// THIS CODE IS PROVIDED *AS IS* WITHOUT WARRANTY OF
// ANY KIND, EITHER EXPRESS OR IMPLIED, INCLUDING ANY
// IMPLIED WARRANTIES OF FITNESS FOR A PARTICULAR
// PURPOSE, MERCHANTABILITY, OR NON-INFRINGEMENT.
//
// Developed by Minigraph
//
// Author:  James Stanard 
//

#pragma once

#include <cstdint>
#include "PipelineState.h"
#include "DescriptorHeap.h"
#include "RootSignature.h"
#include "GraphicsCommon.h"

class CommandListManager;
class ContextManager;

namespace Graphics
{
#ifndef RELEASE
    extern const GUID WKPDID_D3DDebugObjectName;
#endif

    using namespace Microsoft::WRL;

    void Initialize(bool RequireDXRSupport=false);
    void Shutdown(void);

    struct VideoMemoryInfo
    {
        uint64_t DedicatedVideoMemory = 0; // Adapter capacity; may be zero on UMA.
        uint64_t Budget = 0;               // OS budget for this process, local segment.
        uint64_t CurrentUsage = 0;         // Process usage in the same segment.
    };
    enum class VideoMemoryPressure : uint8_t
    {
        Ample,      // CurrentUsage + headroom <= Budget
        Tight,      // Within headroom of Budget
        OverBudget, // CurrentUsage > Budget
    };
    // All values are bytes. Returns false and clears info when unavailable.
    bool QueryVideoMemoryInfo(VideoMemoryInfo& info);
    VideoMemoryPressure EvaluateVideoMemoryPressure(const VideoMemoryInfo& info);
    VideoMemoryPressure QueryVideoMemoryPressure(VideoMemoryInfo* outInfo = nullptr);

    // Shared EMA VRAM load tracker + [70%, 85%] hysteresis bias controller for VG LOD and VT Mip Bias.
    struct VideoMemoryPressureBias
    {
        float SmoothedLoad = 0.0f;
        float Bias = 0.0f;

        void Reset(const VideoMemoryInfo& info = {});
        float Update(const VideoMemoryInfo& info, VideoMemoryPressure pressure,
            bool enabled, bool frozen, float maxBias,
            float tightStep = 0.02f, float overBudgetStep = 0.05f, float relaxStep = 0.005f);
    };

    bool IsDeviceNvidia(ID3D12Device* pDevice);
    bool IsDeviceAMD(ID3D12Device* pDevice);
    bool IsDeviceIntel(ID3D12Device* pDevice);
	bool IsShaderModelSupported(ID3D12Device* pDevice, D3D_SHADER_MODEL ShaderModel);
	bool IsRootSignatureVersionSupported(ID3D12Device* pDevice, D3D_ROOT_SIGNATURE_VERSION Version);
    bool QueryUnalignedBlockTexturesSupported(ID3D12Device* pDevice);

    extern ID3D12Device2* g_Device;
    extern CommandListManager g_CommandManager;
    extern ContextManager g_ContextManager;

    extern D3D_FEATURE_LEVEL g_D3DFeatureLevel;
    extern bool g_bTypedUAVLoadSupport_R11G11B10_FLOAT;
    extern bool g_bTypedUAVLoadSupport_R16G16B16A16_FLOAT;
    extern bool g_bUnalignedBlockTexturesSupported;
    extern D3D12_TILED_RESOURCES_TIER g_TiledResourcesTier;
    extern D3D12_SAMPLER_FEEDBACK_TIER g_SamplerFeedbackTier;
    extern bool g_bVirtualTexturingSupported;

    extern DescriptorAllocator g_DescriptorAllocator[];
    inline D3D12_CPU_DESCRIPTOR_HANDLE AllocateDescriptor( D3D12_DESCRIPTOR_HEAP_TYPE Type, UINT Count = 1 )
    {
        return g_DescriptorAllocator[Type].Allocate(Count);
    }
}
