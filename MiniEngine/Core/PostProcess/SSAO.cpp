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

#include "pch.h"
#include "SSAO.h"
#include "BufferManager.h"
#include "GraphicsCore.h"
#include "CommandContext.h"
#include "Camera.h"

#include "CompiledShaders/LinearizeDepthCS.h"

using namespace Graphics;
using namespace Math;

namespace
{
    RootSignature s_RootSignature;
    ComputePSO s_LinearizeDepthCS(L"SSAO: Linearize Depth CS");

    void LinearizeZ(ComputeContext& Context, DepthBuffer& Depth, ColorBuffer& LinearDepth, float zMagic)
    {
        Context.SetRootSignature(s_RootSignature);
        Context.TransitionResource(Depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Context.SetConstants(0, zMagic);
        Context.SetDynamicDescriptor(3, 0, Depth.GetDepthSRV());
        Context.TransitionResource(LinearDepth, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Context.SetDynamicDescriptors(2, 0, 1, &LinearDepth.GetUAV());
        Context.SetPipelineState(s_LinearizeDepthCS);
        Context.Dispatch2D(LinearDepth.GetWidth(), LinearDepth.GetHeight(), 16, 16);
    }
}

void SSAO::Initialize( void )
{
    s_RootSignature.Reset(5, 2);
    s_RootSignature.InitStaticSampler(0, SamplerLinearClampDesc);
    s_RootSignature.InitStaticSampler(1, SamplerLinearBorderDesc);
    s_RootSignature[0].InitAsConstants(0, 4);
    s_RootSignature[1].InitAsConstantBuffer(1);
    s_RootSignature[2].InitAsDescriptorRange(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 0, 5);
    s_RootSignature[3].InitAsDescriptorRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0, 5);
    s_RootSignature[4].InitAsBufferSRV(5);
    s_RootSignature.Finalize(L"SSAO");

    s_LinearizeDepthCS.SetRootSignature(s_RootSignature);
    s_LinearizeDepthCS.SetComputeShader(g_pLinearizeDepthCS, sizeof(g_pLinearizeDepthCS));
    s_LinearizeDepthCS.Finalize();
}

void SSAO::Shutdown( void )
{
}

void SSAO::LinearizeZ(ComputeContext& Context, const Camera& camera, uint32_t FrameIndex)
{
    DepthBuffer& Depth = g_SceneDepthBuffer;
    ColorBuffer& LinearDepth = g_LinearDepth[FrameIndex];
    const float NearClipDist = camera.GetNearClip();
    const float FarClipDist = camera.GetFarClip();
    const float zMagic = (FarClipDist - NearClipDist) / NearClipDist;

    ::LinearizeZ(Context, Depth, LinearDepth, zMagic);
}
