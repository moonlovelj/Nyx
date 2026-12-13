#ifndef __GBUFFER_COMMON_H_SLANG__
#define __GBUFFER_COMMON_H_SLANG__

// Exact IEC 61966-2-1 piecewise linear-to-sRGB transfer function,
// matching MiniEngine/Core/Shaders/ColorSpaceUtility.hlsli::ApplySRGBCurve.
float3 ApplySRGBCurve(float3 x)
{
    x = saturate(x);
    return select(x < 0.0031308f, 12.92f * x, 1.055f * pow(max(x, 0.0031308f), 1.0f / 2.4f) - 0.055f);
}

// Encodes a unit world-space normal onto [0, 1]^2 via octahedral projection for UNORM storage.
float2 EncodeOctahedralNormal(float3 normal)
{
    float absSum = abs(normal.x) + abs(normal.y) + abs(normal.z);
    if (absSum <= 1e-8f)
        return float2(0.5f, 0.5f);

    float2 projected = normal.xy * rcp(absSum);
    if (normal.z < 0.0f)
    {
        float2 signNotZero = select(projected >= 0.0f, float2(1.0f, 1.0f), float2(-1.0f, -1.0f));
        projected = (1.0f - abs(projected.yx)) * signNotZero;
    }

    return saturate(projected * 0.5f + 0.5f);
}

// Decodes an octahedral normal from [0, 1]^2 UNORM coordinates back to a unit 3D vector.
float3 DecodeOctahedralNormal(float2 encoded)
{
    float2 oct = encoded * 2.0f - 1.0f;
    float z = 1.0f - abs(oct.x) - abs(oct.y);
    float fold = max(-z, 0.0f);
    oct += select(oct >= 0.0f, float2(-fold, -fold), float2(fold, fold));
    return normalize(float3(oct, z));
}

#endif // __GBUFFER_COMMON_H_SLANG__
