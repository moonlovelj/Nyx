//
// GT7 Tone Mapping operator (Polyphony Digital Inc., SIGGRAPH 2025)
// Adapted for HLSL 2021 with NaN/Inf guards, SDR gamut mapping, and exposure inversion.
//
// MIT License
// Copyright (c) 2025 Polyphony Digital Inc.
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
//

#ifndef __GT7_TONE_MAPPING_HLSLI__
#define __GT7_TONE_MAPPING_HLSLI__

#include "ColorSpaceUtility.hlsli"

static const float kGT7ReferenceLuminance = 100.0;
static const float kGT7SdrPaperWhite = 250.0;
static const float kGT7JzazbzExponentScaleFactor = 1.7;

static const uint kGT7UcsICtCp = 0;
static const uint kGT7UcsJzazbz = 1;

float GT7SmoothStep(float x, float edge0, float edge1)
{
    if (x <= edge0)
        return 0.0;
    if (x >= edge1)
        return 1.0;

    float t = (x - edge0) / (edge1 - edge0);
    return t * t * (3.0 - 2.0 * t);
}

float GT7ChromaCurve(float x, float a, float b)
{
    return 1.0 - GT7SmoothStep(x, a, b);
}

float GT7EvaluateCurveV2(
    float x,
    float peakIntensity,
    float midPoint,
    float linearSection,
    float toeStrength,
    float kA,
    float kB,
    float kC)
{
    if (x <= 0.0)
        return 0.0;

    float safeMidPoint = max(midPoint, 1e-6);
    float weightLinear = GT7SmoothStep(x, 0.0, safeMidPoint);
    float weightToe = 1.0 - weightLinear;

    if (x < linearSection * peakIntensity)
    {
        float toeMapped = safeMidPoint * pow(max(x / safeMidPoint, 0.0), toeStrength);
        return weightToe * toeMapped + weightLinear * x;
    }

    return kA + kB * exp(x * kC);
}

float GT7EotfSt2084(float n, float exponentScaleFactor = 1.0)
{
    n = saturate(n);
    if (n <= 0.0)
        return 0.0;

    const float m1  = 0.1593017578125;                // (2610 / 4096) / 4
    const float m2  = 78.84375 * exponentScaleFactor; // (2523 / 4096) * 128
    const float c1  = 0.8359375;                      // 3424 / 4096
    const float c2  = 18.8515625;                     // (2413 / 4096) * 32
    const float c3  = 18.6875;                        // (2392 / 4096) * 32
    const float pqC = 10000.0;

    float np = pow(n, 1.0 / m2);
    float l = max(np - c1, 0.0);
    if (l <= 0.0)
        return 0.0;

    l = l / max(c2 - c3 * np, 1e-6);
    l = pow(max(l, 0.0), 1.0 / m1);
    return (l * pqC) / kGT7ReferenceLuminance;
}

float GT7InverseEotfSt2084(float v, float exponentScaleFactor = 1.0)
{
    const float m1  = 0.1593017578125;
    const float m2  = 78.84375 * exponentScaleFactor;
    const float c1  = 0.8359375;
    const float c2  = 18.8515625;
    const float c3  = 18.6875;
    const float pqC = 10000.0;

    float physical = max(v, 0.0) * kGT7ReferenceLuminance;
    float y = physical / pqC;
    float ym = (y > 0.0) ? pow(y, m1) : 0.0;
    return pow((c1 + c2 * ym) / (1.0 + c3 * ym), m2);
}

// Input: linear Rec.2020 in GT7 frame-buffer units (1.0 = 100 cd/m^2)
float3 GT7RgbToICtCp(float3 rgb)
{
    rgb = max(rgb, 0.0);
    float l = (rgb.r * 1688.0 + rgb.g * 2146.0 + rgb.b * 262.0) / 4096.0;
    float m = (rgb.r * 683.0  + rgb.g * 2951.0 + rgb.b * 462.0) / 4096.0;
    float s = (rgb.r * 99.0   + rgb.g * 309.0  + rgb.b * 3688.0) / 4096.0;

    float lPQ = GT7InverseEotfSt2084(l);
    float mPQ = GT7InverseEotfSt2084(m);
    float sPQ = GT7InverseEotfSt2084(s);

    return float3(
        (2048.0 * lPQ + 2048.0 * mPQ) / 4096.0,
        (6610.0 * lPQ - 13613.0 * mPQ + 7003.0 * sPQ) / 4096.0,
        (17933.0 * lPQ - 17390.0 * mPQ - 543.0 * sPQ) / 4096.0);
}

// Output: linear Rec.2020 in GT7 frame-buffer units
float3 GT7ICtCpToRgb(float3 ictCp)
{
    float l = ictCp.x + 0.00860904 * ictCp.y + 0.11103 * ictCp.z;
    float m = ictCp.x - 0.00860904 * ictCp.y - 0.11103 * ictCp.z;
    float s = ictCp.x + 0.560031 * ictCp.y - 0.320627 * ictCp.z;

    float lLin = GT7EotfSt2084(l);
    float mLin = GT7EotfSt2084(m);
    float sLin = GT7EotfSt2084(s);

    return max(float3(
        3.43661 * lLin - 2.50645 * mLin + 0.0698454 * sLin,
        -0.79133 * lLin + 1.9836 * mLin - 0.192271 * sLin,
        -0.0259499 * lLin - 0.0989137 * mLin + 1.12486 * sLin), 0.0);
}

// Input: linear Rec.2020 in GT7 frame-buffer units (1.0 = 100 cd/m^2)
float3 GT7RgbToJzazbz(float3 rgb)
{
    rgb = max(rgb, 0.0);
    float l = rgb.r * 0.530004 + rgb.g * 0.355704 + rgb.b * 0.086090;
    float m = rgb.r * 0.289388 + rgb.g * 0.525395 + rgb.b * 0.157481;
    float s = rgb.r * 0.091098 + rgb.g * 0.147588 + rgb.b * 0.734234;

    float lPQ = GT7InverseEotfSt2084(l, kGT7JzazbzExponentScaleFactor);
    float mPQ = GT7InverseEotfSt2084(m, kGT7JzazbzExponentScaleFactor);
    float sPQ = GT7InverseEotfSt2084(s, kGT7JzazbzExponentScaleFactor);

    float iz = 0.5 * lPQ + 0.5 * mPQ;
    return float3(
        (0.44 * iz) / max(1.0 - 0.56 * iz, 1e-6) - 1.6295499532821566e-11,
        3.524000 * lPQ - 4.066708 * mPQ + 0.542708 * sPQ,
        0.199076 * lPQ + 1.096799 * mPQ - 1.295875 * sPQ);
}

// Output: linear Rec.2020 in GT7 frame-buffer units
float3 GT7JzazbzToRgb(float3 jab)
{
    float jz = jab.x + 1.6295499532821566e-11;
    float iz = jz / (0.44 + 0.56 * jz);
    float a = jab.y;
    float b = jab.z;

    float l = iz + a * 1.386050432715393e-1 + b * 5.804731615611869e-2;
    float m = iz + a * -1.386050432715393e-1 + b * -5.804731615611869e-2;
    float s = iz + a * -9.601924202631895e-2 + b * -8.118918960560390e-1;

    float lLin = GT7EotfSt2084(l, kGT7JzazbzExponentScaleFactor);
    float mLin = GT7EotfSt2084(m, kGT7JzazbzExponentScaleFactor);
    float sLin = GT7EotfSt2084(s, kGT7JzazbzExponentScaleFactor);

    return max(float3(
        lLin * 2.990669 + mLin * -2.049742 + sLin * 0.088977,
        lLin * -1.634525 + mLin * 3.145627 + sLin * -0.483037,
        lLin * -0.042505 + mLin * -0.377983 + sLin * 1.448019), 0.0);
}

float3 GT7RgbToUcs(float3 rgb, uint ucsMode)
{
    return (ucsMode == kGT7UcsJzazbz) ? GT7RgbToJzazbz(rgb) : GT7RgbToICtCp(rgb);
}

float3 GT7UcsToRgb(float3 ucs, uint ucsMode)
{
    return (ucsMode == kGT7UcsJzazbz) ? GT7JzazbzToRgb(ucs) : GT7ICtCpToRgb(ucs);
}

// Input: linear Rec.2020 in GT7 frame-buffer units (1.0 = 100 cd/m^2).
// Output: linear Rec.2020 scaled by outputScale (100 / paperWhite for Nyx frameColor, or 1.0 for raw GT7 HDR FB units).
float3 GT7ApplyToneMapping(
    float3 rgb2020,
    uint ucsMode,
    float peakIntensity,
    float targetUcsLuma,
    float midPoint,
    float linearSection,
    float toeStrength,
    float blendRatio,
    float kA,
    float kB,
    float kC,
    float fadeStart,
    float fadeEnd,
    float outputScale,
    out float outUcsLumaNorm)
{
    rgb2020 = max(rgb2020, 0.0);

    float3 ucs = GT7RgbToUcs(rgb2020, ucsMode);

    float3 skewedRgb = float3(
        GT7EvaluateCurveV2(rgb2020.r, peakIntensity, midPoint, linearSection, toeStrength, kA, kB, kC),
        GT7EvaluateCurveV2(rgb2020.g, peakIntensity, midPoint, linearSection, toeStrength, kA, kB, kC),
        GT7EvaluateCurveV2(rgb2020.b, peakIntensity, midPoint, linearSection, toeStrength, kA, kB, kC));

    float3 skewedUcs = GT7RgbToUcs(skewedRgb, ucsMode);

    float safeTargetUcs = max(targetUcsLuma, 1e-6);
    float chromaScale = GT7ChromaCurve(ucs.x / safeTargetUcs, fadeStart, fadeEnd);

    float3 scaledUcs = float3(
        skewedUcs.x,
        ucs.y * chromaScale,
        ucs.z * chromaScale);

    float3 scaledRgb = GT7UcsToRgb(scaledUcs, ucsMode);

    float3 blended = lerp(skewedRgb, scaledRgb, blendRatio);
    float3 clamped = min(max(blended, 0.0), peakIntensity);

    outUcsLumaNorm = saturate(skewedUcs.x / safeTargetUcs);
    return outputScale * clamped;
}

// Luminance-preserving Rec.2020 -> Rec.709 gamut compression for SDR output in [0, 1].
float3 GT7GamutMapRec2020ToRec709(float3 rgb2020)
{
    float3 clamped2020 = max(rgb2020, 0.0);
    float Y = saturate(dot(clamped2020, float3(0.2627, 0.6780, 0.0593)));
    float3 c709 = REC2020toREC709(clamped2020);

    float minC = min(c709.r, min(c709.g, c709.b));
    float maxC = max(c709.r, max(c709.g, c709.b));

    float s = 1.0;
    if (minC < 0.0)
        s = min(s, Y / max(Y - minC, 1e-6));
    if (maxC > 1.0)
        s = min(s, (1.0 - Y) / max(maxC - Y, 1e-6));

    return saturate(lerp(Y.xxx, c709, saturate(s)));
}

// Inverse for an achromatic display-linear gray value (paper-white relative), used by AdaptExposureCS.
float InverseGT7Gray(
    float displayGray,
    float inputScale,
    float outputScale,
    float peakIntensity,
    float midPoint,
    float linearSection,
    float toeStrength,
    float kA,
    float kB,
    float kC)
{
    float safeOutputScale = max(outputScale, 1e-6);
    float safeInputScale = max(inputScale, 1e-6);
    float y = clamp(displayGray / safeOutputScale, 0.0, 0.999 * peakIntensity);
    if (y <= 0.0)
        return 0.0;

    float linearEnd = linearSection * peakIntensity;
    float x = y;
    if (y >= linearEnd)
    {
        float ratio = max((y - kA) / min(kB, -1e-6), 1e-7);
        x = log(ratio) / min(kC, -1e-6);
    }
    else if (y < midPoint)
    {
        float lo = 0.0;
        float hi = min(midPoint, linearEnd);
        [unroll]
        for (int i = 0; i < 16; ++i)
        {
            float mid = 0.5 * (lo + hi);
            float eval = GT7EvaluateCurveV2(
                mid, peakIntensity, midPoint, linearSection, toeStrength, kA, kB, kC);
            if (eval < y)
                lo = mid;
            else
                hi = mid;
        }
        x = 0.5 * (lo + hi);
    }

    return x / safeInputScale;
}

#endif // __GT7_TONE_MAPPING_HLSLI__
