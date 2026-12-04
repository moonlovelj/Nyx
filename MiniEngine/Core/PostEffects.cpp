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

#include "PostEffects.h"
#include "GameCore.h"
#include "CommandContext.h"
#include "RootSignature.h"
#include "PipelineState.h"
#include "Display.h"
#include "BufferManager.h"
#include "MotionBlur.h"
#include "DepthOfField.h"
#include "Math/Random.h"
#include <algorithm>
#include <cmath>

#include "CompiledShaders/ToneMapCS.h"
#include "CompiledShaders/ToneMap2CS.h"
#include "CompiledShaders/ToneMapHDRCS.h"
#include "CompiledShaders/ToneMapHDR2CS.h"
#include "CompiledShaders/ApplyBloomCS.h"
#include "CompiledShaders/ApplyBloom2CS.h"
#include "CompiledShaders/GenerateHistogramCS.h"
#include "CompiledShaders/DebugDrawHistogramCS.h"
#include "CompiledShaders/AdaptExposureCS.h"
#include "CompiledShaders/DownsampleBloomCS.h"
#include "CompiledShaders/DownsampleBloomAllCS.h"
#include "CompiledShaders/UpsampleAndBlurCS.h"
#include "CompiledShaders/BlurCS.h"
#include "CompiledShaders/BloomExtractAndDownsampleHdrCS.h"
#include "CompiledShaders/BloomExtractAndDownsampleLdrCS.h"
#include "CompiledShaders/ExtractLumaCS.h"
#include "CompiledShaders/AverageLumaCS.h"
#include "CompiledShaders/CopyBackPostBufferCS.h"
#include "CompiledShaders/PrepareExposureCS.h"
#include "TemporalEffects.h"

using namespace Graphics;

namespace SSAO
{
    extern BoolVar DebugDraw;
}

namespace DepthOfField
{
    extern BoolVar Enable;
    extern EnumVar DebugMode;
}

namespace Graphics
{
    extern NumVar g_HDRPaperWhite;
    extern NumVar g_MaxDisplayLuminance;
    extern EnumVar HDRDebugMode;
}

namespace PostEffects
{
    const float kInitialMinLog = -12.0f;
    const float kInitialMaxLog = 14.0f;
    constexpr float kGT7ReferenceLuminance = 100.0f;
    constexpr float kGT7SdrPaperWhite = 250.0f;
    constexpr uint32_t kToneMapperPBRNeutral = 0u;
    constexpr uint32_t kToneMapperGT7 = 1u;

    const char* ToneMapperLabels[] = { "PBR Neutral", "GT7" };
    const char* GT7UcsLabels[] = { "ICtCp", "Jzazbz" };

    EnumVar ToneMapper("Graphics/HDR/Tone Mapper", kToneMapperGT7, 2, ToneMapperLabels);
    EnumVar GT7UcsSpace("Graphics/HDR/GT7/UCS Space", 0, 2, GT7UcsLabels);
    NumVar GT7BlendRatio("Graphics/HDR/GT7/Blend Ratio", 0.60f, 0.0f, 1.0f, 0.05f);
    NumVar GT7FadeStart("Graphics/HDR/GT7/Fade Start", 0.98f, 0.5f, 1.5f, 0.02f);
    NumVar GT7FadeEnd("Graphics/HDR/GT7/Fade End", 1.16f, 0.6f, 2.0f, 0.02f);
    BoolVar GT7EnableSdrGamutMap("Graphics/HDR/GT7/SDR Gamut Mapping", true);
    NumVar GT7CurveAlpha("Graphics/HDR/GT7/Curve Alpha", 0.25f, 0.05f, 0.95f, 0.01f);
    NumVar GT7CurveMidPoint("Graphics/HDR/GT7/Curve MidPoint", 0.538f, 0.1f, 1.0f, 0.01f);
    NumVar GT7CurveLinearSection("Graphics/HDR/GT7/Curve Linear Section", 0.444f, 0.1f, 0.95f, 0.01f);
    NumVar GT7CurveToeStrength("Graphics/HDR/GT7/Curve Toe Strength", 1.280f, 1.0f, 2.5f, 0.02f);
    BoolVar EnableAdaptation("Graphics/HDR/Adaptive Exposure", true);
    ExpVar MinExposure("Graphics/HDR/Min Exposure", 1.0f / 64.0f, -8.0f, 0.0f, 0.25f);
    ExpVar MaxExposure("Graphics/HDR/Max Exposure", 64.0f, 0.0f, 8.0f, 0.25f);
    // Display-linear gray after tone mapping.
    NumVar TargetLuminance("Graphics/HDR/Key", 0.18f, 0.01f, 0.99f, 0.01f);
    NumVar AdaptationSpeedUp("Graphics/HDR/Adaptation Speed Up", 3.0f, 0.1f, 20.0f, 0.1f);
    NumVar AdaptationSpeedDown("Graphics/HDR/Adaptation Speed Down", 1.0f, 0.1f, 20.0f, 0.1f);
    NumVar HistogramLowPercent("Graphics/HDR/Histogram Low Percent", 0.05f, 0.0f, 0.90f, 0.01f);
    NumVar HistogramHighPercent("Graphics/HDR/Histogram High Percent", 0.95f, 0.10f, 1.0f, 0.01f);
    BoolVar EnableDualAdaptation("Graphics/HDR/Dual Adaptation", true);
    NumVar LongTermAdaptationSpeed("Graphics/HDR/Long-Term Speed", 0.02f, 0.005f, 2.0f, 0.005f);
    NumVar DualAdaptationDarkWindowEV("Graphics/HDR/Dual Adapt Dark Window (EV)", 2.5f, 0.5f, 8.0f, 0.25f);
    NumVar DualAdaptationLightWindowEV("Graphics/HDR/Dual Adapt Light Window (EV)", 2.5f, 0.5f, 8.0f, 0.25f);
    ExpVar Exposure("Graphics/HDR/Exposure", 1.0f, -8.0f, 8.0f, 0.25f);
    NumVar ExposureCompensationEV("Graphics/HDR/Exposure Compensation (EV)", 0.0f, -8.0f, 8.0f, 0.25f);
    BoolVar DrawHistogram("Graphics/HDR/Draw Histogram", false);

    BoolVar BloomEnable("Graphics/Bloom/Enable", true);
    NumVar BloomThreshold("Graphics/Bloom/Threshold", 1.1f, 0.0f, 8.0f, 0.05f);         // Exposed threshold aligned near GT7 shoulder
    NumVar BloomSoftKnee("Graphics/Bloom/Soft Knee", 0.5f, 0.0f, 1.0f, 0.05f);          // Quadratic soft-knee transition width
    NumVar BloomStrength("Graphics/Bloom/Strength", 0.06f, 0.0f, 2.0f, 0.01f);          // Modulator controlling bloom energy added back
    NumVar BloomUpsampleFactor("Graphics/Bloom/Scatter", 0.65f, 0.0f, 1.0f, 0.05f);     // Controls the "focus" of the blur. High values spread out more.
    NumVar BloomHdrAttenuation("Graphics/Bloom/HDR Peak Attenuation", 0.5f, 0.0f, 1.0f, 0.05f); // Tightens glare on high-peak HDR displays
    BoolVar HighQualityBloom("Graphics/Bloom/High Quality", true);                      // High quality blurs 5 octaves of bloom; low quality only blurs 3.

    RootSignature PostEffectsRS;
    ComputePSO ToneMapCS(L"Post Effects: Tone Map  CS");
    ComputePSO ToneMapHDRCS(L"Post Effects: Tone Map HDR CS");
    ComputePSO ApplyBloomCS(L"Post Effects: Apply Bloom CS");
    ComputePSO GenerateHistogramCS(L"Post Effects: Generate Histogram CS");
    ComputePSO DrawHistogramCS(L"Post Effects: Draw Histogram CS");
    ComputePSO AdaptExposureCS(L"Post Effects: Adapt Exposure CS");
    ComputePSO DownsampleBloom2CS(L"Post Effects: Downsample Bloom 2 CS");
    ComputePSO DownsampleBloom4CS(L"Post Effects: Downsample Bloom 4 CS");
    ComputePSO UpsampleAndBlurCS(L"Post Effects: Upsample and Blur CS");
    ComputePSO BlurCS(L"Post Effects: Blur CS");
    ComputePSO BloomExtractAndDownsampleHdrCS(L"Post Effects: Bloom Extract and Downsample HDR CS");
    ComputePSO BloomExtractAndDownsampleLdrCS(L"Post Effects: Bloom Extract and Downsample LDR CS");
    ComputePSO ExtractLumaCS(L"Post Effects: Extract Luma CS");
    ComputePSO AverageLumaCS(L"Post Effects: Average Luma CS");
    ComputePSO CopyBackPostBufferCS(L"Post Effects: Copy Back Post Buffer CS");

    StructuredBuffer g_Exposure;
    ColorBuffer s_ExposureTexture;
    ComputePSO s_PrepareExposureCS(L"Post Effects: Prepare Exposure");
    uint64_t s_ExposureFrame = UINT64_MAX;
    bool s_FrameColorIsRec2020 = false;
    bool s_ResetExposureAdaptation = false;

    __declspec(align(16)) struct ToneMapConstants
    {
        uint32_t ToneMapperMode;
        uint32_t GT7UcsMode;
        uint32_t GT7EnableSdrGamutMap;
        uint32_t HdrDebugMode;

        float GT7InputScale;
        float GT7OutputScale;
        float GT7PeakIntensity;
        float GT7TargetUcsLuma;

        float GT7MidPoint;
        float GT7LinearSection;
        float GT7ToeStrength;
        float GT7BlendRatio;

        float GT7CurveKA;
        float GT7CurveKB;
        float GT7CurveKC;
        float GT7FadeStart;

        float GT7FadeEnd;
        float SplitScreenX;
        float GT7SdrPeakIntensity;
        float GT7SdrTargetUcsLuma;

        float GT7SdrMidPoint;
        float GT7SdrCurveKA;
        float GT7SdrCurveKB;
        float GT7SdrCurveKC;
    };
    static_assert(sizeof(ToneMapConstants) == 96, "ToneMapConstants must match ToneMapCS cbuffer layout.");

    float ComputeGT7InverseEotfSt2084(float v, float exponentScaleFactor = 1.0f)
    {
        constexpr float m1 = 0.1593017578125f;
        const float m2 = 78.84375f * exponentScaleFactor;
        constexpr float c1 = 0.8359375f;
        constexpr float c2 = 18.8515625f;
        constexpr float c3 = 18.6875f;
        constexpr float pqC = 10000.0f;

        const float physical = std::max(v, 0.0f) * kGT7ReferenceLuminance;
        const float y = physical / pqC;
        const float ym = (y > 0.0f) ? std::pow(y, m1) : 0.0f;
        return std::exp2(m2 * (std::log2(c1 + c2 * ym) - std::log2(1.0f + c3 * ym)));
    }

    float ComputeGT7TargetUcsLuma(float peakIntensity, uint32_t ucsMode)
    {
        if (ucsMode == 1u)
        {
            const float l = peakIntensity * (0.530004f + 0.355704f + 0.086090f);
            const float m = peakIntensity * (0.289388f + 0.525395f + 0.157481f);
            const float lPQ = ComputeGT7InverseEotfSt2084(l, 1.7f);
            const float mPQ = ComputeGT7InverseEotfSt2084(m, 1.7f);
            const float iz = 0.5f * lPQ + 0.5f * mPQ;
            return (0.44f * iz) / (1.0f - 0.56f * iz) - 1.6295499532821566e-11f;
        }

        const float l = peakIntensity * (1688.0f + 2146.0f + 262.0f) / 4096.0f;
        const float m = peakIntensity * (683.0f + 2951.0f + 462.0f) / 4096.0f;
        const float lPQ = ComputeGT7InverseEotfSt2084(l, 1.0f);
        const float mPQ = ComputeGT7InverseEotfSt2084(m, 1.0f);
        return (2048.0f * lPQ + 2048.0f * mPQ) / 4096.0f;
    }

    ToneMapConstants BuildToneMapConstants(bool isHdrOutput)
    {
        const float paperWhite = isHdrOutput
            ? std::max(static_cast<float>(g_HDRPaperWhite), 100.0f)
            : kGT7SdrPaperWhite;
        const float peakNits = isHdrOutput
            ? std::max(static_cast<float>(g_MaxDisplayLuminance), paperWhite)
            : kGT7SdrPaperWhite;

        const float peakIntensity = peakNits / kGT7ReferenceLuminance;
        const float alpha = std::clamp(static_cast<float>(GT7CurveAlpha), 0.01f, 0.99f);
        const float linearSection = std::clamp(static_cast<float>(GT7CurveLinearSection), 0.05f, 0.99f);
        const float scaledMidPoint = static_cast<float>(GT7CurveMidPoint) * (paperWhite / kGT7SdrPaperWhite);
        const float midPoint = std::clamp(scaledMidPoint, 0.01f, std::max(0.01f, linearSection * peakIntensity * 0.99f));
        const float toeStrength = std::max(static_cast<float>(GT7CurveToeStrength), 1.0f);

        const float k = (linearSection - 1.0f) / (alpha - 1.0f);
        const float kA = peakIntensity * linearSection + peakIntensity * k;
        const float kB = -peakIntensity * k * std::exp(linearSection / k);
        const float kC = -1.0f / (k * peakIntensity);

        // Precompute true 250-nit SDR curve parameters for HDRDebugMode SDR / Side-by-Side comparison.
        const float sdrPeakIntensity = kGT7SdrPaperWhite / kGT7ReferenceLuminance;
        const float sdrMidPoint = std::clamp(
            static_cast<float>(GT7CurveMidPoint), 0.01f, std::max(0.01f, linearSection * sdrPeakIntensity * 0.99f));
        const float sdrKA = sdrPeakIntensity * linearSection + sdrPeakIntensity * k;
        const float sdrKB = -sdrPeakIntensity * k * std::exp(linearSection / k);
        const float sdrKC = -1.0f / (k * sdrPeakIntensity);

        const uint32_t ucsMode = static_cast<uint32_t>(static_cast<int>(GT7UcsSpace));
        const float fadeStart = static_cast<float>(GT7FadeStart);
        const float fadeEnd = std::max(static_cast<float>(GT7FadeEnd), fadeStart + 1e-4f);

        ToneMapConstants constants = {};
        constants.ToneMapperMode = static_cast<uint32_t>(static_cast<int>(ToneMapper));
        constants.GT7UcsMode = ucsMode;
        constants.GT7EnableSdrGamutMap = GT7EnableSdrGamutMap ? 1u : 0u;
        constants.HdrDebugMode = isHdrOutput ? static_cast<uint32_t>(static_cast<int>(HDRDebugMode)) : 0u;

        constants.GT7InputScale = paperWhite / kGT7ReferenceLuminance;
        constants.GT7OutputScale = kGT7ReferenceLuminance / paperWhite;
        constants.GT7PeakIntensity = peakIntensity;
        constants.GT7TargetUcsLuma = ComputeGT7TargetUcsLuma(peakIntensity, ucsMode);

        constants.GT7MidPoint = midPoint;
        constants.GT7LinearSection = linearSection;
        constants.GT7ToeStrength = toeStrength;
        constants.GT7BlendRatio = std::clamp(static_cast<float>(GT7BlendRatio), 0.0f, 1.0f);

        constants.GT7CurveKA = kA;
        constants.GT7CurveKB = kB;
        constants.GT7CurveKC = kC;
        constants.GT7FadeStart = fadeStart;

        constants.GT7FadeEnd = fadeEnd;
        constants.SplitScreenX = 0.5f;
        constants.GT7SdrPeakIntensity = sdrPeakIntensity;
        constants.GT7SdrTargetUcsLuma = ComputeGT7TargetUcsLuma(sdrPeakIntensity, ucsMode);

        constants.GT7SdrMidPoint = sdrMidPoint;
        constants.GT7SdrCurveKA = sdrKA;
        constants.GT7SdrCurveKB = sdrKB;
        constants.GT7SdrCurveKC = sdrKC;
        return constants;
    }

    float GetToneMapPeakBrightnessRatio()
    {
        return g_bEnableHDROutput
            ? std::max(1.0f, static_cast<float>(g_MaxDisplayLuminance) / std::max(static_cast<float>(g_HDRPaperWhite), 1.0f))
            : 1.0f;
    }

    struct EffectiveBloomParams
    {
        float Strength;
        float Scatter;
    };

    EffectiveBloomParams ComputeEffectiveBloomParams(bool useHdrBloom)
    {
        float strength = static_cast<float>(BloomStrength);
        float scatter = static_cast<float>(BloomUpsampleFactor);
        if (useHdrBloom && g_bEnableHDROutput && static_cast<int>(HDRDebugMode) != 1)
        {
            const float peakRatio = GetToneMapPeakBrightnessRatio();
            const float hdrHeadroomStops = std::log2(std::max(peakRatio, 1.0f));
            const float headroomT = std::clamp(hdrHeadroomStops / 4.0f, 0.0f, 1.0f);
            const float attenuation = std::clamp(static_cast<float>(BloomHdrAttenuation), 0.0f, 1.0f);
            strength *= (1.0f - 0.55f * attenuation * headroomT);
            scatter *= (1.0f - 0.40f * attenuation * headroomT);
        }
        return { strength, scatter };
    }

    void UpdateExposure(ComputeContext&, const ToneMapConstants& toneMapConstants);
    void BlurBuffer(ComputeContext&, ColorBuffer buffer[2], const ColorBuffer& lowerResBuf, float upsampleBlendFactor );
    void GenerateBloom(ComputeContext&, ColorBuffer& frameColor, bool useHdrBloom);
    void ExtractLuma(ComputeContext&, ColorBuffer& frameColor);
    void ProcessHDR(ComputeContext&, ColorBuffer& frameColor);
    void ProcessLDR(CommandContext&, ColorBuffer& frameColor);
}

void PostEffects::Initialize( void )
{
    PostEffectsRS.Reset(4, 2);
    PostEffectsRS.InitStaticSampler(0, SamplerLinearClampDesc);
    PostEffectsRS.InitStaticSampler(1, SamplerLinearBorderDesc);
    PostEffectsRS[0].InitAsConstants(0, 5);
    PostEffectsRS[1].InitAsDescriptorRange(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 0, 4);
    PostEffectsRS[2].InitAsDescriptorRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0, 4);
    PostEffectsRS[3].InitAsConstantBuffer(1);
    PostEffectsRS.Finalize(L"Post Effects");

#define CreatePSO( ObjName, ShaderByteCode ) \
    ObjName.SetRootSignature(PostEffectsRS); \
    ObjName.SetComputeShader(ShaderByteCode, sizeof(ShaderByteCode) ); \
    ObjName.Finalize();

    if (g_bTypedUAVLoadSupport_R16G16B16A16_FLOAT)
    {
        CreatePSO(ToneMapCS, g_pToneMap2CS);
        CreatePSO(ToneMapHDRCS, g_pToneMapHDR2CS);
        CreatePSO(ApplyBloomCS, g_pApplyBloom2CS);
    }
    else
    {
        CreatePSO(ToneMapCS, g_pToneMapCS);
        CreatePSO(ToneMapHDRCS, g_pToneMapHDRCS);
        CreatePSO(ApplyBloomCS, g_pApplyBloomCS);
    }
    CreatePSO( GenerateHistogramCS, g_pGenerateHistogramCS );
    CreatePSO( DrawHistogramCS, g_pDebugDrawHistogramCS );
    CreatePSO( AdaptExposureCS, g_pAdaptExposureCS );
    CreatePSO( DownsampleBloom2CS, g_pDownsampleBloomCS );
    CreatePSO( DownsampleBloom4CS, g_pDownsampleBloomAllCS );
    CreatePSO( UpsampleAndBlurCS, g_pUpsampleAndBlurCS );
    CreatePSO( BlurCS, g_pBlurCS );
    CreatePSO( BloomExtractAndDownsampleHdrCS, g_pBloomExtractAndDownsampleHdrCS );
    CreatePSO( BloomExtractAndDownsampleLdrCS, g_pBloomExtractAndDownsampleLdrCS );
    CreatePSO( ExtractLumaCS, g_pExtractLumaCS );
    CreatePSO( AverageLumaCS, g_pAverageLumaCS );
    CreatePSO( CopyBackPostBufferCS, g_pCopyBackPostBufferCS );
    CreatePSO(s_PrepareExposureCS, g_pPrepareExposureCS);


#undef CreatePSO

    const float initialExposure = std::max(Exposure * std::exp2(static_cast<float>(ExposureCompensationEV)), 1e-6f);
    const float initialLogExposure = std::log2(initialExposure);
    __declspec(align(16)) float initExposure[12] =
    {
        initialExposure, 1.0f / initialExposure, initialExposure, 0.0f,
        kInitialMinLog, kInitialMaxLog, kInitialMaxLog - kInitialMinLog, 1.0f / (kInitialMaxLog - kInitialMinLog),
        initialLogExposure, 0.0f, 0.0f, 0.0f
    };
    g_Exposure.Create(L"Exposure", 12, 4, initExposure);
    s_ExposureTexture.Create(L"Frame Exposure", 1, 1, 1, DXGI_FORMAT_R32_FLOAT);
    s_ExposureFrame = UINT64_MAX;
    s_FrameColorIsRec2020 = false;
    s_ResetExposureAdaptation = false;

    MotionBlur::Initialize();
    DepthOfField::Initialize();
}

void PostEffects::Shutdown( void )
{
    g_Exposure.Destroy();
    s_ExposureTexture.Destroy();
    s_ExposureFrame = UINT64_MAX;
    s_FrameColorIsRec2020 = false;
    s_ResetExposureAdaptation = false;

    MotionBlur::Shutdown();
    DepthOfField::Shutdown();
}

bool PostEffects::IsFrameColorRec2020()
{
    return s_FrameColorIsRec2020;
}

void PostEffects::ResetExposureAdaptation()
{
    s_ResetExposureAdaptation = true;
}

ColorBuffer& PostEffects::GetExposureTexture()
{
    return s_ExposureTexture;
}

void PostEffects::PrepareExposure(CommandContext& baseContext)
{
    const uint64_t frame = Graphics::GetFrameCount();
    if (s_ExposureFrame == frame)
        return;

    ComputeContext& context = baseContext.GetComputeContext();
    ScopedTimer timer(L"Prepare Frame Exposure", context);
    context.SetRootSignature(PostEffectsRS);
    context.SetPipelineState(s_PrepareExposureCS);
    context.TransitionResource(g_Exposure, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    context.TransitionResource(s_ExposureTexture, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    context.SetDynamicDescriptor(2, 0, g_Exposure.GetSRV());
    context.SetDynamicDescriptor(1, 0, s_ExposureTexture.GetUAV());
    context.Dispatch(1, 1, 1);
    context.TransitionResource(s_ExposureTexture, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    s_ExposureFrame = frame;
}

void PostEffects::BlurBuffer( ComputeContext& Context, ColorBuffer buffer[2], const ColorBuffer& lowerResBuf, float upsampleBlendFactor )
{
    // Set the shader constants
    uint32_t bufferWidth = buffer[0].GetWidth();
    uint32_t bufferHeight = buffer[0].GetHeight();
    Context.SetConstants(0, 1.0f / bufferWidth, 1.0f / bufferHeight, upsampleBlendFactor);

    // Set the input textures and output UAV
    Context.TransitionResource( buffer[1], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Context.SetDynamicDescriptor(1, 0, buffer[1].GetUAV());
    D3D12_CPU_DESCRIPTOR_HANDLE SRVs[2] = { buffer[0].GetSRV(), lowerResBuf.GetSRV() };
    Context.SetDynamicDescriptors(2, 0, 2, SRVs);

    // Set the shader:  upsample and blur or just blur
    Context.SetPipelineState(&buffer[0] == &lowerResBuf ? BlurCS : UpsampleAndBlurCS);

    // Dispatch the compute shader with default 8x8 thread groups
    Context.Dispatch2D(bufferWidth, bufferHeight);

    Context.TransitionResource( buffer[1], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

//--------------------------------------------------------------------------------------
// Bloom effect in CS path
//--------------------------------------------------------------------------------------
void PostEffects::GenerateBloom( ComputeContext& Context, ColorBuffer& frameColor, bool useHdrBloom )
{
    ScopedTimer _prof(L"Generate Bloom", Context);

    // We can generate a bloom buffer up to 1/4 smaller in each dimension without undersampling.  If only downsizing by 1/2 or less, a faster
    // shader can be used which only does one bilinear sample.

    uint32_t kBloomWidth = g_LumaLR.GetWidth();
    uint32_t kBloomHeight = g_LumaLR.GetHeight();

    // These bloom buffer dimensions were chosen for their impressive divisibility by 128 and because they are roughly 16:9.
    // The blurring algorithm is exactly 9 pixels by 9 pixels, so if the aspect ratio of each pixel is not square, the blur
    // will be oval in appearance rather than circular.  Coincidentally, they are close to 1/2 of a 720p buffer and 1/3 of
    // 1080p.  This is a common size for a bloom buffer on consoles.
    ASSERT(kBloomWidth % 16 == 0 && kBloomHeight % 16 == 0, "Bloom buffer dimensions must be multiples of 16");


    const EffectiveBloomParams bloomParams = ComputeEffectiveBloomParams(useHdrBloom);

    Context.SetConstants(0, 1.0f / kBloomWidth, 1.0f / kBloomHeight,
        static_cast<float>(BloomThreshold), static_cast<float>(BloomSoftKnee));
    Context.TransitionResource(g_aBloomUAV1[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Context.TransitionResource(g_LumaLR, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Context.TransitionResource(frameColor, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Context.TransitionResource(g_Exposure, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (useHdrBloom)
        Context.TransitionResource(s_ExposureTexture, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    {

        Context.SetDynamicDescriptor(1, 0, g_aBloomUAV1[0].GetUAV());
        Context.SetDynamicDescriptor(1, 1, g_LumaLR.GetUAV());
        Context.SetDynamicDescriptor(2, 0, frameColor.GetSRV());
        Context.SetDynamicDescriptor(2, 1, g_Exposure.GetSRV());
        if (useHdrBloom)
            Context.SetDynamicDescriptor(2, 2, s_ExposureTexture.GetSRV());

        Context.SetPipelineState(useHdrBloom ? BloomExtractAndDownsampleHdrCS : BloomExtractAndDownsampleLdrCS);
        Context.Dispatch2D(kBloomWidth, kBloomHeight);
    }

    Context.TransitionResource(g_aBloomUAV1[0], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Context.SetDynamicDescriptor(2, 0, g_aBloomUAV1[0].GetSRV());

    // The difference between high and low quality bloom is that high quality sums 5 octaves with a 2x frequency scale, and the low quality
    // sums 3 octaves with a 4x frequency scale.
    if (HighQualityBloom)
    {
        Context.TransitionResource(g_aBloomUAV2[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Context.TransitionResource(g_aBloomUAV3[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Context.TransitionResource(g_aBloomUAV4[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Context.TransitionResource(g_aBloomUAV5[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        // Set the UAVs
        D3D12_CPU_DESCRIPTOR_HANDLE UAVs[4] = {
            g_aBloomUAV2[0].GetUAV(), g_aBloomUAV3[0].GetUAV(), g_aBloomUAV4[0].GetUAV(), g_aBloomUAV5[0].GetUAV() };
        Context.SetDynamicDescriptors(1, 0, 4, UAVs);

        // Each dispatch group is 8x8 threads, but each thread reads in 2x2 source texels (bilinear filter).
        Context.SetPipelineState(DownsampleBloom4CS);
        Context.Dispatch2D(kBloomWidth / 2, kBloomHeight / 2);

        Context.TransitionResource(g_aBloomUAV2[0], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Context.TransitionResource(g_aBloomUAV3[0], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Context.TransitionResource(g_aBloomUAV4[0], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Context.TransitionResource(g_aBloomUAV5[0], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        float upsampleBlendFactor = bloomParams.Scatter;

        // Blur then upsample and blur four times
        BlurBuffer( Context, g_aBloomUAV5, g_aBloomUAV5[0], 1.0f );
        BlurBuffer( Context, g_aBloomUAV4, g_aBloomUAV5[1], upsampleBlendFactor  );
        BlurBuffer( Context, g_aBloomUAV3, g_aBloomUAV4[1], upsampleBlendFactor  );
        BlurBuffer( Context, g_aBloomUAV2, g_aBloomUAV3[1], upsampleBlendFactor  );
        BlurBuffer( Context, g_aBloomUAV1, g_aBloomUAV2[1], upsampleBlendFactor  );
    }
    else
    {
        // Set the UAVs
        D3D12_CPU_DESCRIPTOR_HANDLE UAVs[2] = { g_aBloomUAV3[0].GetUAV(), g_aBloomUAV5[0].GetUAV() };
        Context.SetDynamicDescriptors(1, 0, 2, UAVs);

        Context.TransitionResource(g_aBloomUAV3[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Context.TransitionResource(g_aBloomUAV5[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        // Each dispatch group is 8x8 threads, but each thread reads in 2x2 source texels (bilinear filter).
        Context.SetPipelineState(DownsampleBloom2CS);
        Context.Dispatch2D(kBloomWidth / 2, kBloomHeight / 2);

        Context.TransitionResource(g_aBloomUAV3[0], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Context.TransitionResource(g_aBloomUAV5[0], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        float upsampleBlendFactor = bloomParams.Scatter * 2.0f / 3.0f;

        // Blur then upsample and blur two times
        BlurBuffer( Context, g_aBloomUAV5, g_aBloomUAV5[0], 1.0f );
        BlurBuffer( Context, g_aBloomUAV3, g_aBloomUAV5[1], upsampleBlendFactor );
        BlurBuffer( Context, g_aBloomUAV1, g_aBloomUAV3[1], upsampleBlendFactor );
    }
}

void PostEffects::ExtractLuma( ComputeContext& Context, ColorBuffer& frameColor )
{
    ScopedTimer _prof(L"Extract Luma", Context);

    Context.TransitionResource(g_LumaLR, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Context.TransitionResource(g_Exposure, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Context.SetConstants(0, 1.0f / g_LumaLR.GetWidth(), 1.0f / g_LumaLR.GetHeight());
    Context.SetDynamicDescriptor(1, 0, g_LumaLR.GetUAV());
    Context.SetDynamicDescriptor(2, 0, frameColor.GetSRV());
    Context.SetDynamicDescriptor(2, 1, g_Exposure.GetSRV());
    Context.SetPipelineState(ExtractLumaCS);
    Context.Dispatch2D(g_LumaLR.GetWidth(), g_LumaLR.GetHeight());
}

void PostEffects::UpdateExposure( ComputeContext& Context, const ToneMapConstants& toneMapConstants )
{
    ScopedTimer _prof(L"Update Exposure", Context);

    if (!EnableAdaptation)
    {
        const float manualExposure = std::max(Exposure * std::exp2(static_cast<float>(ExposureCompensationEV)), 1e-6f);
        const float manualLogExposure = std::log2(manualExposure);
        __declspec(align(16)) float initExposure[12] =
        {
            manualExposure, 1.0f / manualExposure, manualExposure, 0.0f,
            kInitialMinLog, kInitialMaxLog, kInitialMaxLog - kInitialMinLog, 1.0f / (kInitialMaxLog - kInitialMinLog),
            manualLogExposure, 1.0f, 0.0f, 0.0f
        };
        Context.WriteBuffer(g_Exposure, 0, initExposure, sizeof(initExposure));
        Context.TransitionResource(g_Exposure, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        s_ResetExposureAdaptation = false;

        return;
    }

    if (s_ResetExposureAdaptation)
    {
        __declspec(align(16)) float resetState[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        Context.WriteBuffer(g_Exposure, 8 * sizeof(float), resetState, sizeof(resetState));
        s_ResetExposureAdaptation = false;
    }
    
    // Generate an HDR histogram
    Context.TransitionResource(g_Histogram, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
    Context.ClearUAV(g_Histogram);
    Context.TransitionResource(g_LumaLR, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Context.SetDynamicDescriptor(1, 0, g_Histogram.GetUAV() );
    Context.SetDynamicDescriptor(2, 0, g_LumaLR.GetSRV() );
    Context.SetPipelineState(GenerateHistogramCS);
    Context.SetConstants(0, g_LumaLR.GetHeight());
    Context.Dispatch2D(g_LumaLR.GetWidth(), g_LumaLR.GetHeight(), 16, g_LumaLR.GetHeight());

    const float deltaTime = std::clamp(Graphics::GetFrameTime(), 0.0f, 1.0f);
    const float speedUp = std::max(static_cast<float>(AdaptationSpeedUp), 0.0f);
    const float speedDown = std::max(static_cast<float>(AdaptationSpeedDown), 0.0f);
    const float longTermSpeed = std::max(static_cast<float>(LongTermAdaptationSpeed), 0.0f);
    const float adaptAlphaUp = 1.0f - std::exp(-deltaTime * speedUp);
    const float adaptAlphaDown = 1.0f - std::exp(-deltaTime * speedDown);
    const float longTermAlpha = 1.0f - std::exp(-deltaTime * longTermSpeed);
    const float histogramRecenterAlpha = 1.0f - std::exp(-deltaTime * 0.25f);
    const float lowPercent = std::clamp(static_cast<float>(HistogramLowPercent), 0.0f, 0.98f);
    const float highPercent = std::clamp(static_cast<float>(HistogramHighPercent), lowPercent + 0.01f, 1.0f);

    // Match ToneMapCS when HDRDebugMode == 1 (full-screen SDR preview on an HDR display).
    const bool useSdrExposureCurve = !g_bEnableHDROutput || (static_cast<int>(HDRDebugMode) == 1);
    const ToneMapConstants exposureToneMapConstants = useSdrExposureCurve
        ? BuildToneMapConstants(false)
        : toneMapConstants;
    const float exposurePeakBrightnessRatio = useSdrExposureCurve
        ? 1.0f
        : GetToneMapPeakBrightnessRatio();

    __declspec(align(16)) struct
    {
        float TargetLuminance;
        float AdaptAlphaUp;
        float AdaptAlphaDown;
        float MinExposure;

        float MaxExposure;
        float ExposureCompensationEV;
        float HistogramRecenterAlpha;
        float ToneMapPeakBrightnessRatio;

        uint32_t ToneMapperMode;
        float HistogramLowPercent;
        float HistogramHighPercent;
        uint32_t EnableDualAdaptation;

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
    } constants =
    {
        TargetLuminance,
        adaptAlphaUp,
        adaptAlphaDown,
        MinExposure,

        MaxExposure,
        ExposureCompensationEV,
        histogramRecenterAlpha,
        exposurePeakBrightnessRatio,

        exposureToneMapConstants.ToneMapperMode,
        lowPercent,
        highPercent,
        EnableDualAdaptation ? 1u : 0u,

        longTermAlpha,
        std::max(static_cast<float>(DualAdaptationDarkWindowEV), 0.0f),
        std::max(static_cast<float>(DualAdaptationLightWindowEV), 0.0f),
        exposureToneMapConstants.GT7InputScale,

        exposureToneMapConstants.GT7OutputScale,
        exposureToneMapConstants.GT7PeakIntensity,
        exposureToneMapConstants.GT7MidPoint,
        exposureToneMapConstants.GT7LinearSection,

        exposureToneMapConstants.GT7ToeStrength,
        exposureToneMapConstants.GT7CurveKA,
        exposureToneMapConstants.GT7CurveKB,
        exposureToneMapConstants.GT7CurveKC
    };
    static_assert(sizeof(constants) == 96, "Exposure constants must match the shader cbuffer layout.");
    Context.TransitionResource(g_Histogram, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Context.TransitionResource(g_Exposure, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Context.SetDynamicDescriptor(1, 0, g_Exposure.GetUAV());
    Context.SetDynamicDescriptor(2, 0, g_Histogram.GetSRV());
    Context.SetDynamicConstantBufferView(3, sizeof(constants), &constants);
    Context.SetPipelineState(AdaptExposureCS);
    Context.Dispatch();
    Context.TransitionResource(g_Exposure, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

void PostEffects::ProcessHDR( ComputeContext& Context, ColorBuffer& frameColor )
{
    ScopedTimer _prof(L"HDR Tone Mapping", Context);

    if (BloomEnable)
    {
        GenerateBloom(Context, frameColor, true);
        Context.TransitionResource(g_aBloomUAV1[1], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    else if (EnableAdaptation)
        ExtractLuma(Context, frameColor);

    if (g_bTypedUAVLoadSupport_R16G16B16A16_FLOAT)
        Context.TransitionResource(frameColor, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    else
        Context.TransitionResource(g_PostEffectsBuffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    Context.TransitionResource(g_LumaBuffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Context.TransitionResource(s_ExposureTexture, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    const ToneMapConstants toneMapConstants = BuildToneMapConstants(g_bEnableHDROutput);
    const EffectiveBloomParams bloomParams = ComputeEffectiveBloomParams(true);

    Context.SetPipelineState(g_bEnableHDROutput ? ToneMapHDRCS : ToneMapCS);

    // Set constants
    Context.SetConstants(0, 1.0f / frameColor.GetWidth(), 1.0f / frameColor.GetHeight(),
        bloomParams.Strength);
    Context.SetConstant(0, 3, GetToneMapPeakBrightnessRatio());
    Context.SetConstant(0, 4, (float)g_MaxDisplayLuminance);
    Context.SetDynamicConstantBufferView(3, sizeof(toneMapConstants), &toneMapConstants);

    // Separate out SDR result from its perceived luminance
    if (g_bTypedUAVLoadSupport_R16G16B16A16_FLOAT)
        Context.SetDynamicDescriptor(1, 0, frameColor.GetUAV());
    else
    {
        Context.SetDynamicDescriptor(1, 0, g_PostEffectsBuffer.GetUAV());
        Context.SetDynamicDescriptor(2, 2, frameColor.GetSRV());
    }
    Context.SetDynamicDescriptor(1, 1, g_LumaBuffer.GetUAV());

    // Read in original HDR value and blurred bloom buffer
    Context.SetDynamicDescriptor(2, 0, s_ExposureTexture.GetSRV());
    Context.SetDynamicDescriptor(2, 1, BloomEnable ? g_aBloomUAV1[1].GetSRV() : GetDefaultTexture(kBlackOpaque2D));
    
    Context.Dispatch2D(frameColor.GetWidth(), frameColor.GetHeight());

    s_FrameColorIsRec2020 = g_bEnableHDROutput && (toneMapConstants.ToneMapperMode == kToneMapperGT7);

    // Do this last so that the bright pass uses the same exposure as tone mapping
    UpdateExposure(Context, toneMapConstants);
}

void PostEffects::ProcessLDR(CommandContext& BaseContext, ColorBuffer& frameColor)
{
    ScopedTimer _prof(L"SDR Processing", BaseContext);

    ComputeContext& Context = BaseContext.GetComputeContext();

    bool bGenerateBloom = BloomEnable;
    if (bGenerateBloom)
        GenerateBloom(Context, frameColor, false);

    if (bGenerateBloom || !g_bTypedUAVLoadSupport_R16G16B16A16_FLOAT)
    {
        if (g_bTypedUAVLoadSupport_R16G16B16A16_FLOAT)
            Context.TransitionResource(frameColor, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        else
            Context.TransitionResource(g_PostEffectsBuffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        Context.TransitionResource(g_aBloomUAV1[1], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Context.TransitionResource(g_LumaBuffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        // Set constants
        Context.SetConstants(0, 1.0f / frameColor.GetWidth(), 1.0f / frameColor.GetHeight(),
            (float)BloomStrength);

        // Separate out SDR result from its perceived luminance
        if (g_bTypedUAVLoadSupport_R16G16B16A16_FLOAT)
            Context.SetDynamicDescriptor(1, 0, frameColor.GetUAV());
        else
        {
            Context.SetDynamicDescriptor(1, 0, g_PostEffectsBuffer.GetUAV());
            Context.SetDynamicDescriptor(2, 2, frameColor.GetSRV());
        }
        Context.SetDynamicDescriptor(1, 1, g_LumaBuffer.GetUAV());

        // Read in original SDR value and blurred bloom buffer
        Context.SetDynamicDescriptor(2, 0, bGenerateBloom ? g_aBloomUAV1[1].GetSRV() : GetDefaultTexture(kBlackOpaque2D));

        Context.SetPipelineState(ApplyBloomCS);
        Context.Dispatch2D(frameColor.GetWidth(), frameColor.GetHeight());

        Context.TransitionResource(g_LumaBuffer, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    s_FrameColorIsRec2020 = false;
}

void PostEffects::CopyBackPostBuffer( ComputeContext& Context, ColorBuffer& frameColor )
{
    ScopedTimer _prof(L"Copy Post back to Scene", Context);
    Context.SetRootSignature(PostEffectsRS);
    Context.SetPipelineState(CopyBackPostBufferCS);
    Context.TransitionResource(frameColor, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Context.TransitionResource(g_PostEffectsBuffer, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Context.SetDynamicDescriptor(1, 0, frameColor.GetUAV());
    Context.SetDynamicDescriptor(2, 0, g_PostEffectsBuffer.GetSRV());
    Context.Dispatch2D(frameColor.GetWidth(), frameColor.GetHeight());
}

void PostEffects::Render(ColorBuffer& frameColor)
{
    ASSERT(frameColor.GetWidth() == g_LumaBuffer.GetWidth() && frameColor.GetHeight() == g_LumaBuffer.GetHeight());
    ComputeContext& Context = ComputeContext::Begin(L"Post Effects");
    PrepareExposure(Context);

    Context.SetRootSignature(PostEffectsRS);

    Context.TransitionResource(frameColor, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    s_FrameColorIsRec2020 = false;
    if (!(DepthOfField::Enable && DepthOfField::DebugMode >= 3))
        ProcessHDR(Context, frameColor);
    else
        ProcessLDR(Context, frameColor);

    // In the case where we've been doing post processing in a separate buffer, we need to copy it
    // back to the original buffer.  It is possible to skip this step if the next shader knows to
    // do the manual format decode from UINT, but there are several code paths that need to be
    // changed, and some of them rely on texture filtering, which won't work with UINT.  Since this
    // is only to support legacy hardware and a single buffer copy isn't that big of a deal, this
    // is the most economical solution.
    if (!g_bTypedUAVLoadSupport_R16G16B16A16_FLOAT)
        CopyBackPostBuffer(Context, frameColor);

    if (DrawHistogram)
    {
        ScopedTimer _prof(L"Draw Debug Histogram", Context);
        Context.SetRootSignature(PostEffectsRS);
        Context.SetPipelineState(DrawHistogramCS);
        Context.InsertUAVBarrier(frameColor);
        Context.TransitionResource(g_Histogram, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Context.TransitionResource(g_Exposure, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Context.SetDynamicDescriptor(1, 0, frameColor.GetUAV());
        D3D12_CPU_DESCRIPTOR_HANDLE SRVs[2] = { g_Histogram.GetSRV(), g_Exposure.GetSRV() };
        Context.SetDynamicDescriptors(2, 0, 2, SRVs);
        Context.Dispatch(1, 32);
        Context.TransitionResource(frameColor, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    Context.Finish();
}
