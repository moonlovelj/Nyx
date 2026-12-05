#ifndef __IBL_HLSLI__
#define __IBL_HLSLI__

#include "Math.hlsli"

float3 ConvertCubePixelToDir(uint X, uint Y, uint Face, uint TextureSize)
{
    // Input: x,y pixel coordinates, width/height per face, face index [0..5]
    // Output: direction vector dir (float3)

    float U = ((float)X + 0.5) / TextureSize; // 0~1
    float V = ((float)Y + 0.5) / TextureSize; // 0~1

    // Map to [-1,1] coordinates, center-aligned
    float FX = 2.0 * U - 1.0;
    float FY = 2.0 * V - 1.0;

    float3 Dir;
    switch (Face)
    {
    case 0:
        Dir = float3(1, -FY, -FX);
        break; // +X
    case 1:
        Dir = float3(-1, -FY, FX);
        break; // -X
    case 2:
        Dir = float3(FX, 1, FY);
        break; // +Y
    case 3:
        Dir = float3(FX, -1, -FY);
        break; // -Y
    case 4:
        Dir = float3(FX, -FY, 1);
        break; // +Z
    case 5:
        Dir = float3(-FX, -FY, -1);
        break; // -Z
    }

    Dir = normalize(Dir);

    return Dir;
}

float ComputeMipLevel(float SampleCount, float PDF, float TextureSize, float3 Dir)
{
    // Exact differential solid angle of a cubemap texel in direction Dir:
    //   dOmega = (du * dv) / (1 + u^2 + v^2)^(3/2) = (4 / N^2) * max(|Lx|, |Ly|, |Lz|)^3
    // Replaces the uniform-average approximation 4*PI / (6*N^2) which over-blurs face
    // centers (~+0.47 mip) and under-filters cube corners (~-0.72 mip).
    float3 absDir = abs(normalize(Dir));
    float maxAxis = max(absDir.x, max(absDir.y, absDir.z));
    float omegaP = (4.0f * maxAxis * maxAxis * maxAxis) / (TextureSize * TextureSize);
    float denom = max(SampleCount * PDF * omegaP, FLT_MIN);
    return 0.5f * log2(1.0f / denom);
}

float3 GetOffSpecularPeakReflectionDir(float3 Normal, float3 ReflectionVector, float Roughness)
{
    float a = Roughness * Roughness;
    return lerp(Normal, ReflectionVector, (1 - a) * (sqrt(1 - a) + a));
}

float ComputeIBLMipFromRoughness(float Roughness, float CubemapMaxMip)
{
    // Resolution-independent quadratic mapping across [0, CubemapMaxMip]:
    // Mip(0) = 0 (mirror copy), Mip(1) = CubemapMaxMip (coarsest valid mip, e.g. 8x8),
    // giving fine granularity for glossy surfaces while keeping high resolution and
    // smooth transitions across medium/high roughness [0.3..1.0].
    float r = saturate(Roughness);
    return CubemapMaxMip * r * (1.5f - 0.5f * r);
}

float ComputeIBLRoughnessFromMip(float Mip, float CubemapMaxMip)
{
    // Exact analytical inverse of ComputeIBLMipFromRoughness.
    float t = saturate(Mip / max(CubemapMaxMip, 1.0f));
    return 1.5f - sqrt(max(2.25f - 2.0f * t, 0.0f));
}

#endif
