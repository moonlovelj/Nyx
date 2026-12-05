#include "CommonRS.hlsli"

cbuffer CB0 : register(b0)
{
    uint DstSize;
    uint SrcSize;
};

TextureCube<float4> SrcMip : register(t0);
RWTexture2DArray<float4> OutMip : register(u0);
SamplerState BilinearClamp : register(s0);

void GetCubeFaceBasis(uint face, out float3 origin, out float3 axisU, out float3 axisV)
{
    // Matches D3D12 TextureCube face layout and IBL.hlsli ConvertCubePixelToDir.
    switch (face)
    {
    case 0: // +X
        origin = float3(1.0f, 0.0f, 0.0f);
        axisU  = float3(0.0f, 0.0f, -1.0f);
        axisV  = float3(0.0f, -1.0f, 0.0f);
        break;
    case 1: // -X
        origin = float3(-1.0f, 0.0f, 0.0f);
        axisU  = float3(0.0f, 0.0f, 1.0f);
        axisV  = float3(0.0f, -1.0f, 0.0f);
        break;
    case 2: // +Y
        origin = float3(0.0f, 1.0f, 0.0f);
        axisU  = float3(1.0f, 0.0f, 0.0f);
        axisV  = float3(0.0f, 0.0f, 1.0f);
        break;
    case 3: // -Y
        origin = float3(0.0f, -1.0f, 0.0f);
        axisU  = float3(1.0f, 0.0f, 0.0f);
        axisV  = float3(0.0f, 0.0f, -1.0f);
        break;
    case 4: // +Z
        origin = float3(0.0f, 0.0f, 1.0f);
        axisU  = float3(1.0f, 0.0f, 0.0f);
        axisV  = float3(0.0f, -1.0f, 0.0f);
        break;
    default: // -Z
        origin = float3(0.0f, 0.0f, -1.0f);
        axisU  = float3(-1.0f, 0.0f, 0.0f);
        axisV  = float3(0.0f, -1.0f, 0.0f);
        break;
    }
}

float CubeTexelSolidAngleArea(float x, float y)
{
    return atan2(x * y, sqrt(x * x + y * y + 1.0f));
}

float CubeTexelSolidAngle(float u0, float v0, float u1, float v1)
{
    return CubeTexelSolidAngleArea(u1, v1)
         - CubeTexelSolidAngleArea(u0, v1)
         - CubeTexelSolidAngleArea(u1, v0)
         + CubeTexelSolidAngleArea(u0, v0);
}

[RootSignature(Common_RootSig)]
[numthreads(8, 8, 1)]
void main(uint3 DTid : SV_DispatchThreadID)
{
    const uint face = DTid.z;
    if (DTid.x >= DstSize || DTid.y >= DstSize || face >= 6u)
        return;

    float3 origin, axisU, axisV;
    GetCubeFaceBasis(face, origin, axisU, axisV);

    const float centerFX = 2.0f * ((float)DTid.x + 0.5f) / (float)DstSize - 1.0f;
    const float centerFY = 2.0f * ((float)DTid.y + 0.5f) / (float)DstSize - 1.0f;
    const float srcStep = 2.0f / (float)SrcSize;

    float3 colorSum = 0.0f;
    float weightSum = 0.0f;

    if (DstSize <= 8u)
    {
        // For coarse mips (8x8 -> 1x1), use an exact 2x2 child-texel partition weighted by
        // each child texel's exact spherical solid angle so total spherical flux is strictly
        // conserved across cube corners and face centers (avoiding wide-4x4 energy drift).
        const float halfStep = 0.5f * srcStep;
        static const float kChildOffsets[2] = { -0.5f, 0.5f };

        [unroll]
        for (uint j = 0; j < 2; ++j)
        {
            const float fy = centerFY + kChildOffsets[j] * srcStep;
            const float v0 = fy - halfStep;
            const float v1 = fy + halfStep;
            [unroll]
            for (uint i = 0; i < 2; ++i)
            {
                const float fx = centerFX + kChildOffsets[i] * srcStep;
                const float u0 = fx - halfStep;
                const float u1 = fx + halfStep;
                const float3 dir = normalize(origin + fx * axisU + fy * axisV);
                const float w = CubeTexelSolidAngle(u0, v0, u1, v1);

                colorSum += SrcMip.SampleLevel(BilinearClamp, dir, 0.0f).rgb * w;
                weightSum += w;
            }
        }
    }
    else
    {
        // For fine/mid mips (512x512 -> 16x16), use a 4x4 separable binomial filter [1,3,3,1]/8
        // on the extended cube-face plane for seamless cross-face filtering, weighted by exact
        // differential solid angle dOmega ~ max(|d.x|,|d.y|,|d.z|)^3.
        static const float kOffsets[4] = { -1.5f, -0.5f, 0.5f, 1.5f };
        static const float kWeights[4] = { 0.125f, 0.375f, 0.375f, 0.125f };

        [unroll]
        for (uint j = 0; j < 4; ++j)
        {
            const float fy = centerFY + kOffsets[j] * srcStep;
            const float wy = kWeights[j];
            [unroll]
            for (uint i = 0; i < 4; ++i)
            {
                const float fx = centerFX + kOffsets[i] * srcStep;
                const float3 p = origin + fx * axisU + fy * axisV;
                const float3 dir = normalize(p);
                const float3 absDir = abs(dir);
                const float maxAxis = max(absDir.x, max(absDir.y, absDir.z));
                const float solidAngleWeight = maxAxis * maxAxis * maxAxis;
                const float w = (kWeights[i] * wy) * solidAngleWeight;

                colorSum += SrcMip.SampleLevel(BilinearClamp, dir, 0.0f).rgb * w;
                weightSum += w;
            }
        }
    }

    OutMip[uint3(DTid.xy, face)] = float4(colorSum / max(weightSum, 1e-8f), 1.0f);
}
