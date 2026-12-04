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

#include "ShaderUtility.hlsli"
#include "PBRNeutralToneMapping.hlsli"
#include "GT7ToneMapping.hlsli"
#include "PostEffectsRS.hlsli"
#include "PixelPacking.hlsli"

Texture2D<float> Exposure : register(t0);
Texture2D<float3> Bloom : register(t1);
#if SUPPORT_TYPED_UAV_LOADS
RWTexture2D<float3> SrcColor : register(u0);
#else
RWTexture2D<uint> DstColor : register(u0);
Texture2D<float3> SrcColor : register(t2);
#endif
RWTexture2D<float> OutLuma : register(u1);
SamplerState LinearSampler : register( s0 );

cbuffer CB0 : register(b0)
{
    float2 g_RcpBufferDim;
    float g_BloomStrength;
    float ToneMapPeakBrightnessRatio;
};

cbuffer ToneMapConstants : register(b1)
{
    uint g_ToneMapperMode;
    uint g_GT7UcsMode;
    uint g_GT7EnableSdrGamutMap;
    uint g_HdrDebugMode;

    float g_GT7InputScale;
    float g_GT7OutputScale;
    float g_GT7PeakIntensity;
    float g_GT7TargetUcsLuma;

    float g_GT7MidPoint;
    float g_GT7LinearSection;
    float g_GT7ToeStrength;
    float g_GT7BlendRatio;

    float g_GT7CurveKA;
    float g_GT7CurveKB;
    float g_GT7CurveKC;
    float g_GT7FadeStart;

    float g_GT7FadeEnd;
    float g_SplitScreenX;
    float g_GT7SdrPeakIntensity;
    float g_GT7SdrTargetUcsLuma;

    float g_GT7SdrMidPoint;
    float g_GT7SdrCurveKA;
    float g_GT7SdrCurveKB;
    float g_GT7SdrCurveKC;
};

[RootSignature(PostEffects_RootSig)]
[numthreads( 8, 8, 1 )]
void main( uint3 DTid : SV_DispatchThreadID )
{
    float2 TexCoord = (DTid.xy + 0.5) * g_RcpBufferDim;

    // Load HDR and bloom
    float3 hdrColor = max(SrcColor[DTid.xy] + g_BloomStrength * Bloom.SampleLevel(LinearSampler, TexCoord, 0), 0.0);
    hdrColor *= Exposure[uint2(0, 0)];

    float luma;
    float logLuma;
    if (g_ToneMapperMode == 1)
    {
        float3 rgb2020 = max(REC709toREC2020(hdrColor), 0.0) * g_GT7InputScale;
        float ucsLumaNorm = 0.0;
        float3 mapped2020 = GT7ApplyToneMapping(
            rgb2020,
            g_GT7UcsMode,
            g_GT7PeakIntensity,
            g_GT7TargetUcsLuma,
            g_GT7MidPoint,
            g_GT7LinearSection,
            g_GT7ToeStrength,
            g_GT7BlendRatio,
            g_GT7CurveKA,
            g_GT7CurveKB,
            g_GT7CurveKC,
            g_GT7FadeStart,
            g_GT7FadeEnd,
            g_GT7OutputScale,
            ucsLumaNorm);
        luma = dot(mapped2020, float3(0.2627, 0.6780, 0.0593));
        logLuma = ucsLumaNorm;
    }
    else
    {
        // Tone map to LDR and convert to greyscale
        luma = RGBToLuminance(PBRNeutralToneMapping(hdrColor, ToneMapPeakBrightnessRatio));
        logLuma = LinearToLogLuminance(luma / ToneMapPeakBrightnessRatio);
    }

#if SUPPORT_TYPED_UAV_LOADS
    SrcColor[DTid.xy] = luma.xxx;
#else
    DstColor[DTid.xy] = Pack_R11G11B10_FLOAT(luma.xxx);
#endif
    OutLuma[DTid.xy] = logLuma;
}
