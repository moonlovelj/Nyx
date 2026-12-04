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

#include "ToneMappingUtility.hlsli"
#include "PBRNeutralToneMapping.hlsli"
#include "GT7ToneMapping.hlsli"
#include "PostEffectsRS.hlsli"
#include "PixelPacking.hlsli"


Texture2D<float> Exposure : register( t0 );
Texture2D<float3> Bloom : register( t1 );
#if SUPPORT_TYPED_UAV_LOADS
RWTexture2D<float3> ColorRW : register( u0 );
#else
RWTexture2D<uint> DstColor : register( u0 );
Texture2D<float3> SrcColor : register( t2 );
#endif
RWTexture2D<float> OutLuma : register( u1 );
SamplerState LinearSampler : register( s0 );

cbuffer CB0 : register(b0)
{
    float2 g_RcpBufferDim;
    float g_BloomStrength;
    float ToneMapPeakBrightnessRatio; // HDR: peak nits / paper-white nits; SDR: 1
    float MaxBrightness;
};

cbuffer ToneMapConstants : register(b1)
{
    uint g_ToneMapperMode;          // 0 = PBR Neutral, 1 = GT7
    uint g_GT7UcsMode;              // 0 = ICtCp, 1 = Jzazbz
    uint g_GT7EnableSdrGamutMap;    // 1 = luminance-preserving Rec.2020 -> Rec.709 gamut map
    uint g_HdrDebugMode;            // 0 = HDR, 1 = SDR, 2 = Side-by-Side (active in HDR output)

    float g_GT7InputScale;          // exposedColor -> GT7 FB units (PaperWhite / 100.0)
    float g_GT7OutputScale;         // GT7 FB units -> frameColor units (100.0 / PaperWhite)
    float g_GT7PeakIntensity;       // P = peakNits / 100.0
    float g_GT7TargetUcsLuma;       // Precomputed rgbToUcs(P, P, P).x

    float g_GT7MidPoint;            // 0.538 * (PaperWhite / 250.0)
    float g_GT7LinearSection;       // Default 0.444
    float g_GT7ToeStrength;         // Default 1.280
    float g_GT7BlendRatio;          // Default 0.60

    float g_GT7CurveKA;
    float g_GT7CurveKB;
    float g_GT7CurveKC;
    float g_GT7FadeStart;           // Default 0.98

    float g_GT7FadeEnd;             // Default 1.16
    float g_SplitScreenX;           // Default 0.5
    float g_GT7SdrPeakIntensity;    // 250.0 / 100.0 = 2.5
    float g_GT7SdrTargetUcsLuma;    // Precomputed rgbToUcs(2.5, 2.5, 2.5).x

    float g_GT7SdrMidPoint;         // Default 0.538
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
#if SUPPORT_TYPED_UAV_LOADS
    float3 hdrColor = ColorRW[DTid.xy];
#else
    float3 hdrColor = SrcColor[DTid.xy];
#endif

    hdrColor = max(hdrColor + g_BloomStrength * Bloom.SampleLevel(LinearSampler, TexCoord, 0), 0.0);
    hdrColor *= Exposure[uint2(0, 0)];

    float3 mappedColor;
    float outLuma;

#if ENABLE_HDR_DISPLAY_MAPPING
    bool useSdrCurve = (g_HdrDebugMode == 1) || (g_HdrDebugMode == 2 && TexCoord.x >= g_SplitScreenX);
#else
    bool useSdrCurve = true;
#endif

    if (g_ToneMapperMode == 1)
    {
        float3 baseRec2020 = max(REC709toREC2020(hdrColor), 0.0);
        float ucsLumaNorm = 0.0;

#if ENABLE_HDR_DISPLAY_MAPPING
        if (useSdrCurve)
        {
            // Run the true 250-nit SDR GT7 curve and Rec.709 gamut map, then convert back to
            // linear Rec.2020 so HDR and SDR pixels share the same color space into PQ encoding.
            float3 rgb2020Sdr = baseRec2020 * g_GT7SdrPeakIntensity;
            float3 mapped2020Sdr = GT7ApplyToneMapping(
                rgb2020Sdr,
                g_GT7UcsMode,
                g_GT7SdrPeakIntensity,
                g_GT7SdrTargetUcsLuma,
                g_GT7SdrMidPoint,
                g_GT7LinearSection,
                g_GT7ToeStrength,
                g_GT7BlendRatio,
                g_GT7SdrCurveKA,
                g_GT7SdrCurveKB,
                g_GT7SdrCurveKC,
                g_GT7FadeStart,
                g_GT7FadeEnd,
                1.0 / g_GT7SdrPeakIntensity,
                ucsLumaNorm);
            float3 mapped709Sdr = (g_GT7EnableSdrGamutMap != 0)
                ? GT7GamutMapRec2020ToRec709(mapped2020Sdr)
                : saturate(REC2020toREC709(mapped2020Sdr));
            mappedColor = REC709toREC2020(mapped709Sdr);
        }
        else
        {
            // Keep linear Rec.2020 relative to paper white for direct HDR10 presentation.
            float3 rgb2020 = baseRec2020 * g_GT7InputScale;
            mappedColor = GT7ApplyToneMapping(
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
        }
#else
        float3 rgb2020 = baseRec2020 * g_GT7InputScale;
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
        mappedColor = (g_GT7EnableSdrGamutMap != 0)
            ? GT7GamutMapRec2020ToRec709(mapped2020)
            : saturate(REC2020toREC709(mapped2020));
#endif
        outLuma = ucsLumaNorm;
    }
    else
    {
        if (useSdrCurve)
        {
            mappedColor = PBRNeutralToneMapping(hdrColor);
            outLuma = RGBToLogLuminance(mappedColor);
        }
        else
        {
            // Preserve highlight headroom above paper white. Display encoding happens at present.
            mappedColor = PBRNeutralToneMapping(hdrColor, ToneMapPeakBrightnessRatio);
            // The luminance buffer is UNORM; normalize HDR highlights to avoid clipping it.
            outLuma = RGBToLogLuminance(mappedColor / ToneMapPeakBrightnessRatio);
        }
    }

#if SUPPORT_TYPED_UAV_LOADS
    ColorRW[DTid.xy] = mappedColor;
#else
    DstColor[DTid.xy] = Pack_R11G11B10_FLOAT(mappedColor);
#endif
    OutLuma[DTid.xy] = outLuma;
}
