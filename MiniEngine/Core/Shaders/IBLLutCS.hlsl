#include "CommonRS.hlsli"
#include "IBL.hlsli"
#include "BSDF.hlsli"
#include "MonteCarlo.hlsli"

// outdated warning about for-loop variable scope
#pragma warning (disable: 3078)

cbuffer CSConstants : register(b0)
{
    uint LutSize;
};

RWTexture2D<float4> IBLLutTexture : register(u0);

static const uint kSampleCount = 1024;

float4 IntegrateDFGOnly(in float3 V, in float3 N, in float Roughness)
{
    float NdotV = saturate(dot(N, V));
    float4 Acc = 0;

    // Compute pre-integration
    //Referential referential = createReferential(N);
    for (uint i = 0; i < kSampleCount; ++i)
    {
        float2 u = Hammersley(i, kSampleCount);
        float3 L = 0;
        float3 H = 0;

        // See [Karis13] for implementation
        ImportanceSampleGGX(u, Roughness, V, N, H, L);
        float NdotH = saturate(dot(N, H));
        float LdotH = saturate(dot(H, L));
        float NdotL = saturate(dot(N, L));

        // Specular GGX DFG preIntegration
        if (NdotL > 0.0f && NdotH > 0.0f)
        {
            // G = 4 * NdotV * NdotL * V -> cancels NdotV in denominator of (G * LdotH) / (NdotH * NdotV)
            float VTerm = V_SmithGGXCorrelated(Pow4(Roughness), NdotV, NdotL);
            float GVis = (4.0f * VTerm * NdotL * LdotH) / NdotH;
            float Fc = Pow5(1.0f - LdotH);
            Acc.x += (1.0f - Fc) * GVis;
            Acc.y += Fc * GVis;
        }

        // Diffuse Disney preIntegration
        u = frac(u + 0.5);
        float PDF;
        // The pdf is not used because it cancels with other terms
        // (The 1/PI from diffuse BRDF and the NdotL from Lambert’s law).
        ImportanceSampleCosDir(u, N, L, NdotL, PDF);
        if (NdotL > 0)
        {
            float LdotH = saturate(dot(L, normalize(V + L)));
            float NdotV = saturate(dot(N, V));
            
            Acc.z += PI * Diffuse_Burley(Roughness, NdotV, NdotL, LdotH);
        }
    }

    return Acc * (1.0f / kSampleCount);
}

[RootSignature(Common_RootSig)]
[numthreads(8, 8, 1)]
void main(
    uint2 Gid : SV_GroupID,
    uint2 GTid : SV_GroupThreadID,
    uint GI : SV_GroupIndex)
{
    uint2 Pixel = Gid.xy * uint2(8, 8) + GTid;
    if (Pixel.x < LutSize && Pixel.y < LutSize)
    {
        float NdotV = (Pixel.x + 0.5f) / (float)LutSize;
        float Roughness = (Pixel.y + 0.5f) / (float)LutSize;

        float3 N = float3(0, 0, 1);
        float3 V = float3(sqrt(1.0f - NdotV * NdotV), 0.0f, NdotV);
        float4 Acc = IntegrateDFGOnly(V, N, Roughness);
        IBLLutTexture[Pixel] = Acc;
    }
}