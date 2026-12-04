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
// The CS for extracting bright pixels and downsampling them to an unblurred bloom buffer.

#include "ShaderUtility.hlsli"
#include "PostEffectsRS.hlsli"

SamplerState BiLinearClamp : register( s0 );
Texture2D<float3> SourceTex : register( t0 );
StructuredBuffer<float> Exposure : register( t1 );
Texture2D<float> FrameExposure : register( t2 );
RWTexture2D<float3> BloomResult : register( u0 );
RWTexture2D<uint> LumaResult : register( u1 );

cbuffer cb0 : register( b0 )
{
    float2 g_inverseOutputSize;
    float g_bloomThreshold;
    float g_bloomSoftKnee;
}

float ComputeSoftKneeScale(float exposedLuma, float threshold, float softKnee)
{
    float knee = threshold * softKnee;
    float soft = clamp(exposedLuma - threshold + knee, 0.0, 2.0 * knee);
    soft = (knee > 1e-5) ? (soft * soft / (4.0 * knee)) : 0.0;
    float contribution = max(soft, exposedLuma - threshold);
    return (exposedLuma > 1e-5) ? (contribution / exposedLuma) : 0.0;
}

[RootSignature(PostEffects_RootSig)]
[numthreads( 8, 8, 1 )]
void main( uint3 DTid : SV_DispatchThreadID )
{
    // We need the scale factor and the size of one pixel so that our four samples are right in the middle
    // of the quadrant they are covering.
    float2 uv = (DTid.xy + 0.5) * g_inverseOutputSize;
    float2 offset = g_inverseOutputSize * 0.25;

    // Use 4 bilinear samples to guarantee we don't undersample when downsizing by more than 2x
    float3 color1 = max(SourceTex.SampleLevel( BiLinearClamp, uv + float2(-offset.x, -offset.y), 0 ), 0.0);
    float3 color2 = max(SourceTex.SampleLevel( BiLinearClamp, uv + float2( offset.x, -offset.y), 0 ), 0.0);
    float3 color3 = max(SourceTex.SampleLevel( BiLinearClamp, uv + float2(-offset.x,  offset.y), 0 ), 0.0);
    float3 color4 = max(SourceTex.SampleLevel( BiLinearClamp, uv + float2( offset.x,  offset.y), 0 ), 0.0);

    float luma1 = RGBToLuminance(color1);
    float luma2 = RGBToLuminance(color2);
    float luma3 = RGBToLuminance(color3);
    float luma4 = RGBToLuminance(color4);

    // Use the exact frame exposure snapshot shared with ToneMapCS for exposure-invariant extraction and Karis weights.
    const float exposure = max(FrameExposure[uint2(0, 0)], 1e-6);
    const float exposedLuma1 = luma1 * exposure;
    const float exposedLuma2 = luma2 * exposure;
    const float exposedLuma3 = luma3 * exposure;
    const float exposedLuma4 = luma4 * exposure;

    const float threshold = max(g_bloomThreshold, 0.0);
    const float softKnee = saturate(g_bloomSoftKnee);

    // Quadratic soft-knee brightness extraction aligned with GT7 shoulder compression.
    color1 *= ComputeSoftKneeScale(exposedLuma1, threshold, softKnee);
    color2 *= ComputeSoftKneeScale(exposedLuma2, threshold, softKnee);
    color3 *= ComputeSoftKneeScale(exposedLuma3, threshold, softKnee);
    color4 *= ComputeSoftKneeScale(exposedLuma4, threshold, softKnee);

    // Exposure-invariant Karis shimmer suppression weighted by post-exposure luminance.
    const float kShimmerFilterInverseStrength = 1.0f;
    float weight1 = 1.0f / (exposedLuma1 + kShimmerFilterInverseStrength);
    float weight2 = 1.0f / (exposedLuma2 + kShimmerFilterInverseStrength);
    float weight3 = 1.0f / (exposedLuma3 + kShimmerFilterInverseStrength);
    float weight4 = 1.0f / (exposedLuma4 + kShimmerFilterInverseStrength);
    float weightSum = weight1 + weight2 + weight3 + weight4;

    BloomResult[DTid.xy] = (color1 * weight1 + color2 * weight2 + color3 * weight3 + color4 * weight4) / weightSum;

    float luma = (luma1 + luma2 + luma3 + luma4) * 0.25;

    // Prevent log(0) / NaN and put pure black or non-positive pixels in Histogram[0]
    if (luma <= 0.0)
    {
        LumaResult[DTid.xy] = 0;
    }
    else
    {
        const float MinLog = Exposure[4];
        const float RcpLogRange = Exposure[7];
        float logLuma = saturate((log2(luma) - MinLog) * RcpLogRange);    // Rescale to [0.0, 1.0]
        LumaResult[DTid.xy] = logLuma * 254.0 + 1.0;                    // Rescale to [1, 255]
    }
}
