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

#include "pch.h"
#include "EngineTuning.h"

class ComputeContext;
class CommandContext;
class ColorBuffer;

namespace PostEffects
{
    // Tone mapping parameters
    extern EnumVar ToneMapper;          // 0 = PBR Neutral, 1 = GT7
    extern EnumVar GT7UcsSpace;         // 0 = ICtCp, 1 = Jzazbz
    extern NumVar GT7BlendRatio;
    extern NumVar GT7FadeStart;
    extern NumVar GT7FadeEnd;
    extern BoolVar GT7EnableSdrGamutMap;
    extern ExpVar Exposure;				// Brightness scaler when adapative exposure is disabled
    extern NumVar ExposureCompensationEV; // Exposure offset in stops for auto and manual modes
    extern BoolVar EnableAdaptation;	// Automatically adjust brightness based on perceived luminance

    // Adaptation parameters
    extern ExpVar MinExposure;
    extern ExpVar MaxExposure;
    extern NumVar TargetLuminance;            // Target display-linear gray after tone mapping
    extern NumVar AdaptationSpeedUp;          // Bright adaptation speed (1/s) in EV space
    extern NumVar AdaptationSpeedDown;        // Dark adaptation speed (1/s) in EV space
    extern NumVar HistogramLowPercent;        // Lower percentile trimmed from histogram [0, 1]
    extern NumVar HistogramHighPercent;       // Upper percentile trimmed from histogram [0, 1]
    extern BoolVar EnableDualAdaptation;      // GT7 dual-stage short/long-term eye adaptation
    extern NumVar LongTermAdaptationSpeed;    // Long-term adaptation speed (1/s)
    extern NumVar DualAdaptationDarkWindowEV; // Max +EV boost above long-term in dark scenes
    extern NumVar DualAdaptationLightWindowEV;// Max -EV drop below long-term in bright scenes

    // Bloom parameters
    extern BoolVar BloomEnable;
    extern NumVar BloomThreshold;
    extern NumVar BloomSoftKnee;
    extern NumVar BloomStrength;
    extern NumVar BloomUpsampleFactor;
    extern NumVar BloomHdrAttenuation;

    void Initialize( void );
    void Shutdown( void );
    void Render(ColorBuffer& frameColor);
    void ResetExposureAdaptation();
    bool IsFrameColorRec2020();

    // Snapshot Exposure[0] before reconstruction. Tone mapping reads this same texture.
    void PrepareExposure(CommandContext& context);
    ColorBuffer& GetExposureTexture();
    constexpr float ReconstructionPreExposure = 1.0f;
    constexpr bool ReconstructionAutoExposure = false;

    // Copy the packed fallback result into this frame's color buffer.
    void CopyBackPostBuffer( ComputeContext& Context, ColorBuffer& frameColor );
}
