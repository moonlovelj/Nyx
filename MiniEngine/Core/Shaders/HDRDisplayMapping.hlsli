#ifndef __HDR_DISPLAY_MAPPING_HLSLI__
#define __HDR_DISPLAY_MAPPING_HLSLI__

#include "ColorSpaceUtility.hlsli"

// Tone-mapped scene color is linear relative to paper white (1 = paper white),
// in either Rec.709 (inputIsRec2020 == 0) or Rec.2020 (inputIsRec2020 != 0).
// The tone mapper has already compressed highlights to peak brightness. Only convert
// gamut when needed, scale to absolute luminance, and PQ-encode here; do not tone map a second time.
float3 MapSceneToHDR10(
    float3 sceneColor,
    float paperWhiteRatio,
    float maxBrightness,
    uint inputIsRec2020 = 0)
{
    float3 clamped = max(sceneColor, 0.0);
    float3 rec2020 = (inputIsRec2020 != 0) ? clamped : REC709toREC2020(clamped);
    float3 luminance = rec2020 * paperWhiteRatio;
    float maxLuminance = maxBrightness / 10000.0;
    return ApplyREC2084Curve(clamp(luminance, 0.0, maxLuminance));
}

#endif // __HDR_DISPLAY_MAPPING_HLSLI__
