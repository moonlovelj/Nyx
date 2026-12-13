//
// Copyright (c) Moon. All rights reserved.
// This code is licensed under the MIT License (MIT).
// THIS CODE IS PROVIDED *AS IS* WITHOUT WARRANTY OF
// ANY KIND, EITHER EXPRESS OR IMPLIED, INCLUDING ANY
// IMPLIED WARRANTIES OF MERCHANTABILITY, FITNESS FOR
// A PARTICULAR PURPOSE, OR NON-INFRINGEMENT.
//

//#ifndef INSTANCE_CULL_PASS_INDEX
//#error INSTANCE_CULL_PASS_INDEX must be supplied through ProgramDesc::AddDefine().
//#endif

#include "../Common/CullCommon.slang"
#include "../Common/CommonResources.slang"

struct InstanceCullConstants
{
    float4x4 ViewProjMatrix;
    uint ViewportWidth;
    uint ViewportHeight;
    uint MaxCommands;

#ifndef DISABLE_HZB_CULL
    float4x4 PrevViewProjMatrix;
    uint HasHistory;
    float4 HZBSizeAndInv;
    DescriptorHandle<Texture2D<float>> PreviousHZB;
    DescriptorHandle<Texture2D<float>> CurrentHZB;
#endif
};

ConstantBuffer<InstanceCullConstants> g_InstanceCull;

#ifndef DISABLE_HZB_CULL
SamplerState g_HZBSampler;
#endif

[shader("compute")]
[numthreads(64, 1, 1)]
void computeMain(uint3 dispatchThreadID : SV_DispatchThreadID)
{
    if (dispatchThreadID.x >= g_InstanceCull.MaxCommands)
        return;

    StructuredBuffer<DrawItem> drawItems = GetPotentialDrawItemBufferSRV();

    DrawItem item = drawItems[dispatchThreadID.x];
    InstanceConstant instanceConstant = LoadInstanceConstant(item.InstanceIndex);
    MeshConstant meshConstant = LoadMeshConstant(instanceConstant.MeshBufferIdx);

#ifndef DISABLE_HZB_CULL
    CullCommonContext cullContext;
    cullContext.ViewportWidth = g_InstanceCull.ViewportWidth;
    cullContext.ViewportHeight = g_InstanceCull.ViewportHeight;
    cullContext.HZBSizeAndInv = g_InstanceCull.HZBSizeAndInv;

    cullContext.HZBSourceWidth = g_InstanceCull.ViewportWidth;
    cullContext.HZBSourceHeight = g_InstanceCull.ViewportHeight;
    cullContext.HZBUvScaleBias = float4(1.0f, 1.0f, 0.0f, 0.0f);

#if INSTANCE_CULL_PASS_INDEX == 1
    if (!g_InstanceCull.HasHistory)
        return;
    const uint passIndex = 1;
    const float4x4 viewProjMatrix = g_InstanceCull.ViewProjMatrix;
    Texture2D<float> hzbTexture = g_InstanceCull.CurrentHZB;
#else
    const uint passIndex = 0;
    const float4x4 viewProjMatrix = g_InstanceCull.PrevViewProjMatrix;
    Texture2D<float> hzbTexture = g_InstanceCull.PreviousHZB;
#endif

    bool visible = g_InstanceCull.HasHistory ? EvaluateBoundsVisibility(
        instanceConstant.BBoxMin,
        instanceConstant.BBoxMax,
        meshConstant.WorldMatrix,
        viewProjMatrix,
        hzbTexture,
        g_HZBSampler,
        cullContext) : EvaluateBoundsInFrustum(
            instanceConstant.BBoxMin, instanceConstant.BBoxMax,
            meshConstant.WorldMatrix, g_InstanceCull.ViewProjMatrix, cullContext);
#else
    CullCommonContext cullContext;
    cullContext.ViewportWidth = g_InstanceCull.ViewportWidth;
    cullContext.ViewportHeight = g_InstanceCull.ViewportHeight;
    float4x4 viewProjMatrix = g_InstanceCull.ViewProjMatrix;
    const uint passIndex = 0;
    bool visible = EvaluateBoundsInFrustum(
        instanceConstant.BBoxMin,
        instanceConstant.BBoxMax,
        meshConstant.WorldMatrix,
        viewProjMatrix,
        cullContext);
#endif

    uint waveVisibleCount = WaveActiveCountBits(visible);
    uint waveBaseIndex = 0;
    uint waveValidCount = 0;
    if (WaveIsFirstLane() && waveVisibleCount > 0)
    {
        RWStructuredBuffer<QueueState> taskState = GetTaskQueueStateBufferUAV();
        // Allocate space for the whole wave at once
        InterlockedAdd(taskState[0].PassState[passIndex].NodeWriteOffset, waveVisibleCount, waveBaseIndex);
        waveValidCount = waveBaseIndex < MAX_NODES ? min(waveVisibleCount, MAX_NODES - waveBaseIndex) : 0u;
        if (waveValidCount > 0)
            InterlockedAdd(taskState[0].PassState[passIndex].NodeCount, waveValidCount);
    }

    // Broadcast base index and compute lane offset
    waveBaseIndex = WaveReadLaneFirst(waveBaseIndex);
    waveValidCount = WaveReadLaneFirst(waveValidCount);
    uint laneOffset = WavePrefixCountBits(visible);

    // Only visible lanes perform the store
    if (visible && laneOffset < waveValidCount)
    {
        uint finalIndex = waveBaseIndex + laneOffset;

        RWByteAddressBuffer taskQueue = GetTaskQueueBufferUAV();
        uint byteOffset = finalIndex * sizeof(DrawItem);
        taskQueue.Store(byteOffset, item.InstanceIndex);
        taskQueue.Store(byteOffset + 4, item.NodeIndex);
    }
}
