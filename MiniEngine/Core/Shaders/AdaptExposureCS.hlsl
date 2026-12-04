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
// The group size is 16x16, but one group iterates over an entire 16-wide column of pixels (384 pixels tall)
// Assuming the total workspace is 640x384, there will be 40 thread groups computing the histogram in parallel.
// The histogram measures logarithmic luminance ranging from 2^-12 up to 2^4.  This should provide a nice window
// where the exposure would range from 2^-4 up to 2^4.

#include "PostEffectsRS.hlsli"
#include "ShaderUtility.hlsli"
#include "PBRNeutralToneMapping.hlsli"
#include "GT7ToneMapping.hlsli"

ByteAddressBuffer Histogram : register(t0);
RWStructuredBuffer<float> Exposure : register(u0);

cbuffer cb0 : register(b1)
{
    float TargetLuminance;
    float AdaptAlphaUp;
    float AdaptAlphaDown;
    float MinExposure;

    float MaxExposure;
    float ExposureCompensationEV;
    float HistogramRecenterAlpha;
    float ToneMapPeakBrightnessRatio;

    uint ToneMapperMode;
    float HistogramLowPercent;
    float HistogramHighPercent;
    uint EnableDualAdaptation;

    float LongTermAlpha;
    float DualAdaptDarkWindowEV;
    float DualAdaptLightWindowEV;
    float GT7InputScale;

    float GT7OutputScale;
    float GT7PeakIntensity;
    float GT7MidPoint;
    float GT7LinearSection;

    float GT7ToeStrength;
    float GT7CurveKA;
    float GT7CurveKB;
    float GT7CurveKC;
}

groupshared uint gs_Prefix[256];
groupshared float gs_WeightedSum[256];
groupshared float gs_WeightSum[256];

[RootSignature(PostEffects_RootSig)]
[numthreads( 256, 1, 1 )]
void main( uint GI : SV_GroupIndex )
{
    // Exclude bin 0 (pure black pixels with undefined log luminance).
    const uint binCount = (GI == 0) ? 0u : Histogram.Load(GI * 4);

    // Inclusive prefix sum over non-black bins [1..255] for percentile outlier rejection.
    gs_Prefix[GI] = binCount;
    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for (uint offset = 1; offset < 256; offset <<= 1)
    {
        uint val = (GI >= offset) ? gs_Prefix[GI - offset] : 0u;
        GroupMemoryBarrierWithGroupSync();
        gs_Prefix[GI] += val;
        GroupMemoryBarrierWithGroupSync();
    }

    const uint totalNonBlack = gs_Prefix[255];
    if (totalNonBlack == 0u)
        return;

    // Trim bottom [0, LowPercent] and top [HighPercent, 1] percentiles to reject extreme
    // highlights (sun, emissive lamps) and near-black background outliers.
    const float totalNonBlackF = (float)totalNonBlack;
    const float lowCount = HistogramLowPercent * totalNonBlackF;
    const float highCount = HistogramHighPercent * totalNonBlackF;

    const float binEnd = (float)gs_Prefix[GI];
    const float binStart = binEnd - (float)binCount;
    const float clippedCount = (GI > 0)
        ? max(0.0, min(binEnd, highCount) - max(binStart, lowCount))
        : 0.0;

    gs_WeightedSum[GI] = (GI > 0) ? ((float)(GI - 1) * clippedCount) : 0.0;
    gs_WeightSum[GI] = clippedCount;
    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for (uint stride = 128; stride > 0; stride >>= 1)
    {
        if (GI < stride)
        {
            gs_WeightedSum[GI] += gs_WeightedSum[GI + stride];
            gs_WeightSum[GI] += gs_WeightSum[GI + stride];
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if (GI != 0)
        return;

    const float totalWeight = gs_WeightSum[0];
    if (totalWeight <= 1e-5)
        return;

    float MinLog = Exposure[4];
    float MaxLog = Exposure[5];
    float LogRange = Exposure[6];
    float RcpLogRange = Exposure[7];

    // Trimmed log-average histogram bin in [0, 254].
    float weightedHistAvg = gs_WeightedSum[0] / totalWeight;
    float logAvgLuminance = exp2(weightedHistAvg / 254.0 * LogRange + MinLog);

    // Key specifies the gray after tone mapping, not the exposed HDR input.
    float targetGray = (ToneMapperMode == 1)
        ? InverseGT7Gray(
            TargetLuminance,
            GT7InputScale,
            GT7OutputScale,
            GT7PeakIntensity,
            GT7MidPoint,
            GT7LinearSection,
            GT7ToeStrength,
            GT7CurveKA,
            GT7CurveKB,
            GT7CurveKC)
        : InversePBRNeutralGray(TargetLuminance, ToneMapPeakBrightnessRatio);
    float rawTargetExposure = targetGray * exp2(ExposureCompensationEV) / max(logAvgLuminance, 1e-6);

    float minLogExp = log2(max(MinExposure, 1e-6));
    float maxLogExp = log2(max(MaxExposure, 1e-6));
    float curLogExp = log2(max(Exposure[0], 1e-6));
    float rawTargetLogExp = clamp(log2(max(rawTargetExposure, 1e-6)), minLogExp, maxLogExp);

    const bool isFirstFrame = (Exposure[9] < 0.5);
    float longTermLogExp = Exposure[8];
    float targetLogExp = rawTargetLogExp;
    float newLogExp = curLogExp;

    if (isFirstFrame)
    {
        // Initialize both short-term and long-term adaptation directly to the first valid scene
        // luminance to avoid cold-start overexposure/underexposure lag on startup or scene switches.
        longTermLogExp = rawTargetLogExp;
        newLogExp = rawTargetLogExp;
    }
    else
    {
        if (EnableDualAdaptation != 0u)
        {
            longTermLogExp = clamp(lerp(longTermLogExp, rawTargetLogExp, LongTermAlpha), minLogExp, maxLogExp);
            targetLogExp = clamp(
                rawTargetLogExp,
                longTermLogExp - DualAdaptLightWindowEV,
                longTermLogExp + DualAdaptDarkWindowEV);
            targetLogExp = clamp(targetLogExp, minLogExp, maxLogExp);
        }

        // Smooth exposure in EV (log2) space with asymmetric bright/dark adaptation speeds.
        // Brighter scene -> lower target exposure -> faster bright adaptation (AdaptAlphaUp).
        // Darker scene   -> higher target exposure -> slower dark adaptation (AdaptAlphaDown).
        float adaptAlpha = (targetLogExp < curLogExp) ? AdaptAlphaUp : AdaptAlphaDown;
        newLogExp = clamp(lerp(curLogExp, targetLogExp, adaptAlpha), minLogExp, maxLogExp);
        if (EnableDualAdaptation == 0u)
        {
            longTermLogExp = newLogExp;
        }
    }

    float exposure = exp2(newLogExp);

    Exposure[0] = exposure;
    Exposure[1] = 1.0 / exposure;
    Exposure[2] = exposure;
    Exposure[3] = weightedHistAvg;

    // Frame-rate-independent histogram window recentering with physical bounds clamping.
    static const float kMinLogLowerBound = -16.0;
    static const float kMinLogUpperBound = 4.0;
    float biasToCenter = (floor(weightedHistAvg) - 128.0) / 255.0;
    if (abs(biasToCenter) > 0.1)
    {
        float logAvg = weightedHistAvg / 254.0 * LogRange + MinLog;
        float targetMinLog = clamp(logAvg - 0.5 * LogRange, kMinLogLowerBound, kMinLogUpperBound);
        MinLog = lerp(MinLog, targetMinLog, HistogramRecenterAlpha);
    }
    MinLog = clamp(MinLog, kMinLogLowerBound, kMinLogUpperBound);
    MaxLog = MinLog + LogRange;

    Exposure[4] = MinLog;
    Exposure[5] = MaxLog;
    Exposure[6] = LogRange;
    Exposure[7] = 1.0 / LogRange;
    Exposure[8] = longTermLogExp;
    Exposure[9] = 1.0;
}
