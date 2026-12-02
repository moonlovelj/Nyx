//
// Copyright (c) Moon. All rights reserved.
// This code is licensed under the MIT License (MIT).
// THIS CODE IS PROVIDED *AS IS* WITHOUT WARRANTY OF
// ANY KIND, EITHER EXPRESS OR IMPLIED, INCLUDING ANY
// IMPLIED WARRANTIES OF MERCHANTABILITY, FITNESS FOR
// A PARTICULAR PURPOSE, OR NON-INFRINGEMENT.
//

#ifndef NYX_COMMON_RESOURCES_SLANG
#define NYX_COMMON_RESOURCES_SLANG

#include "BindlessIndices.h.slang"
#include "../StructsIO.h"
#include "../MeshletStructs.h"
#include "../GeometryStreamingShared.h"
#include "../MaterialBindingShared.h"

#define PSO_HAS_POSITION      0x0001
#define PSO_HAS_NORMAL        0x0002
#define PSO_HAS_TANGENT       0x0004
#define PSO_HAS_UV0           0x0008
#define PSO_HAS_UV1           0x0010
#define PSO_ALPHA_BLEND       0x0020
#define PSO_ALPHA_TEST        0x0040
#define PSO_TWO_SIDED         0x0080
#define PSO_HAS_SKIN          0x0100

#define MAT_FLAG_TWO_SIDED             0x00000020
#define MAT_FLAG_ALPHA_TEST            0x00000040
#define MAT_FLAG_ALPHA_BLEND           0x00000080

#define MAT_FLAG_ALPHA_REF_MASK        0xFFFF0000
#define MAT_FLAG_ALPHA_REF_SHIFT       16

#define PSO_IDX_SHADOW        0
#define PSO_IDX_MAIN          1
#define PSO_IDX_TRANSPARENT   2

struct CommonResourcesConstants
{
    uint BindlessResourcesBaseIndex;
    uint FrameIndexMod2;
};

ConstantBuffer<CommonResourcesConstants> g_CommonResources;

uint GetBindlessResourceIndex(uint bindlessIndex)
{
    return g_CommonResources.BindlessResourcesBaseIndex + bindlessIndex;
}

DescriptorHandle<T> GetBindlessResourceHandle<T : IOpaqueDescriptor>(uint bindlessIndex)
{
    return DescriptorHandle<T>(uint2(GetBindlessResourceIndex(bindlessIndex), 0));
}

DescriptorHandle<T> GetResourceDescriptorHandle<T : IOpaqueDescriptor>(uint descriptorIndex)
{
    return DescriptorHandle<T>(uint2(descriptorIndex, 0));
}

DescriptorHandle<T> GetNonUniformResourceDescriptorHandle<T : IOpaqueDescriptor>(uint descriptorIndex)
{
    return DescriptorHandle<T>(uint2(NonUniformResourceIndex(descriptorIndex), 0));
}

SamplerState GetSamplerDescriptor(uint descriptorIndex)
{
    return DescriptorHandle<SamplerState>(uint2(descriptorIndex, 0));
}

SamplerState GetNonUniformSamplerDescriptor(uint descriptorIndex)
{
    return DescriptorHandle<SamplerState>(uint2(NonUniformResourceIndex(descriptorIndex), 0));
}

// Mirrors C++ InstanceConstants in ConstantBuffers.h.
struct InstanceConstant
{
    float3 BBoxMin;
    float3 BBoxMax;
    uint MeshBufferIdx;
    uint JointBufferIdx;
};

// Mirrors C++ MeshConstants in ConstantBuffers.h.
struct MeshConstant
{
    float4x4 WorldMatrix;
    float4x3 WorldIT;
};

struct MaterialConstant
{
    float4 baseColorFactor;
    float3 emissiveFactor;
    float normalTextureScale;
    float2 metallicRoughnessFactor;
    uint flags;
    uint TextureBindingStartIndex;
    uint TextureBindingCount;
};

struct Joint
{
    float4x4 PosMatrix;
    float4x3 NrmMatrix;
};

struct IndirectCommand
{
    uint InstanceIndex;
    uint MeshletIndex;
};

struct DispatchMeshCommand
{
    uint ThreadGroupCountX;
    uint ThreadGroupCountY;
    uint ThreadGroupCountZ;
};

struct LightData
{
    float3 pos;
    float radiusSq;

    float3 color;
    uint type;

    float3 coneDir;
    float2 coneAngles;

    float4x4 shadowTextureMatrix;
};

TextureCube<float3> GetIBLCubeMapSRV()
{
    return GetBindlessResourceHandle<TextureCube<float3>>(SRV_IBL_CUBE_MAP);
}

Texture2D<uint2> GetVBufferSRV()
{
    return GetBindlessResourceHandle<Texture2D<uint2>>(SRV_VBUFFER);
}

Texture2D<float4> GetGBufferASRV()
{
    return GetBindlessResourceHandle<Texture2D<float4>>(SRV_GBUFFER_A);
}

Texture2D<float4> GetGBufferBSRV()
{
    return GetBindlessResourceHandle<Texture2D<float4>>(SRV_GBUFFER_B);
}

Texture2D<float4> GetGBufferCSRV()
{
    return GetBindlessResourceHandle<Texture2D<float4>>(SRV_GBUFFER_C);
}

Texture2D<float4> GetGBufferDSRV()
{
    return GetBindlessResourceHandle<Texture2D<float4>>(SRV_GBUFFER_D);
}

Texture2D<float> GetSceneDepthSRV()
{
    return GetBindlessResourceHandle<Texture2D<float>>(SRV_SCENE_DEPTH);
}

Texture2D<float> GetPrevSceneHZBSRV()
{
    return GetBindlessResourceHandle<Texture2D<float>>(
        SRV_SCENE_HZB0 + 1 - g_CommonResources.FrameIndexMod2);
}

Texture2D<float> GetCurrentSceneHZBSRV()
{
    return GetBindlessResourceHandle<Texture2D<float>>(
        SRV_SCENE_HZB0 + g_CommonResources.FrameIndexMod2);
}

TextureCube<float3> GetIBLDiffuseLDSRV()
{
    return GetBindlessResourceHandle<TextureCube<float3>>(SRV_IBL_DIFFUSE_LD);
}

TextureCube<float3> GetIBLSpecularLDSRV()
{
    return GetBindlessResourceHandle<TextureCube<float3>>(SRV_IBL_SPECULAR_LD);
}

Texture2D<float4> GetIBLLutSRV()
{
    return GetBindlessResourceHandle<Texture2D<float4>>(SRV_IBL_LUT);
}

Texture2D<float> GetSSAOSRV()
{
    return GetBindlessResourceHandle<Texture2D<float>>(SRV_SSAO);
}

Texture2D<float> GetVsmPhysicalPagePoolSRV()
{
    return GetBindlessResourceHandle<Texture2D<float>>(SRV_VSM_PHYSICAL_PAGE_POOL);
}

Texture2DArray<float> GetLightShadowArraySRV()
{
    return GetBindlessResourceHandle<Texture2DArray<float>>(SRV_LIGHT_SHADOW_ARRAY);
}

ByteAddressBuffer GetLightGridSRV()
{
    return GetBindlessResourceHandle<ByteAddressBuffer>(SRV_LIGHT_GRID);
}

StructuredBuffer<LightData> GetLightBufferSRV()
{
    return GetBindlessResourceHandle<StructuredBuffer<LightData>>(SRV_LIGHT_BUFFER);
}

StructuredBuffer<DrawItem> GetPotentialDrawItemBufferSRV()
{
    return GetBindlessResourceHandle<StructuredBuffer<DrawItem>>(SRV_POTENTIAL_DRAW_ITEM_BUFFER);
}

StructuredBuffer<HierarchyNode> GetHierarchyNodesBufferSRV()
{
    return GetBindlessResourceHandle<StructuredBuffer<HierarchyNode>>(SRV_HIERARCHY_NODES_BUFFER);
}

ByteAddressBuffer GetGeometryChunksBufferSRV(uint chunkOffset)
{
    return GetResourceDescriptorHandle<ByteAddressBuffer>(chunkOffset);
}

StructuredBuffer<GroupDataLocation> GetGroupDataLocationBufferSRV()
{
    return GetBindlessResourceHandle<StructuredBuffer<GroupDataLocation>>(SRV_GROUP_DATA_LOCATION_BUFFER);
}

StructuredBuffer<uint> GetGroupNodeIndicesBufferSRV()
{
    return GetBindlessResourceHandle<StructuredBuffer<uint>>(SRV_GROUP_NODE_INDICES_BUFFER);
}

StructuredBuffer<VisibleMeshletPayload> GetVisibleMeshletBufferSRV()
{
    return GetBindlessResourceHandle<StructuredBuffer<VisibleMeshletPayload>>(SRV_VISIBLE_MESHLET_BUFFER);
}

VisibleMeshletPayload GetVisibleMeshletPayload(uint index)
{
    return GetVisibleMeshletBufferSRV()[index];
}

StructuredBuffer<QueueState> GetTaskQueueStateBufferSRV()
{
    return GetBindlessResourceHandle<StructuredBuffer<QueueState>>(SRV_TASK_QUEUE_STATE_BUFFER);
}

ByteAddressBuffer GetInstanceConstantBufferSRV()
{
    return GetBindlessResourceHandle<ByteAddressBuffer>(SRV_INSTANCE_CONSTANTS_BUFFER);
}

ByteAddressBuffer GetMeshConstantBufferSRV()
{
    return GetBindlessResourceHandle<ByteAddressBuffer>(SRV_MESH_CONSTANTS_BUFFER);
}

ByteAddressBuffer GetMaterialConstantBufferSRV()
{
    return GetBindlessResourceHandle<ByteAddressBuffer>(SRV_MATERIAL_CONSTANTS_BUFFER);
}

StructuredBuffer<MaterialTextureBinding> GetMaterialTextureBindingBufferSRV()
{
    return GetBindlessResourceHandle<StructuredBuffer<MaterialTextureBinding>>(SRV_MATERIAL_TEXTURE_BINDINGS_BUFFER);
}

ByteAddressBuffer GetJointBufferSRV()
{
    return GetBindlessResourceHandle<ByteAddressBuffer>(SRV_JOINTS_BUFFER);
}

RWStructuredBuffer<QueueState> GetTaskQueueStateBufferUAV()
{
    return GetBindlessResourceHandle<RWStructuredBuffer<QueueState>>(UAV_TASK_QUEUE_STATE_BUFFER);
}

RWByteAddressBuffer GetTaskQueueBufferUAV()
{
    return GetBindlessResourceHandle<RWByteAddressBuffer>(UAV_TASK_QUEUE_BUFFER);
}

RWStructuredBuffer<VisibleMeshletPayload> GetVisibleMeshletBufferUAV()
{
    return GetBindlessResourceHandle<RWStructuredBuffer<VisibleMeshletPayload>>(UAV_VISIBLE_MESHLET_BUFFER);
}

RWStructuredBuffer<DispatchMeshCommand> GetDispatchMeshBufferUAV()
{
    return GetBindlessResourceHandle<RWStructuredBuffer<DispatchMeshCommand>>(UAV_INDIRECT_DISPATCH_MESHES_BASE);
}

RWByteAddressBuffer GetLightGridUAV()
{
    return GetBindlessResourceHandle<RWByteAddressBuffer>(UAV_LIGHT_GRID);
}

RWByteAddressBuffer GetLightGridBitMaskUAV()
{
    return GetBindlessResourceHandle<RWByteAddressBuffer>(UAV_LIGHT_GRID_MASK);
}

RWTexture2D<float4> GetSceneColorUAV()
{
    return GetBindlessResourceHandle<RWTexture2D<float4>>(UAV_SCENE_COLOR);
}

RWTexture2D<float4> GetGBufferAUAV()
{
    return GetBindlessResourceHandle<RWTexture2D<float4>>(UAV_GBUFFER_A);
}

RWTexture2D<float4> GetGBufferBUAV()
{
    return GetBindlessResourceHandle<RWTexture2D<float4>>(UAV_GBUFFER_B);
}

RWTexture2D<float4> GetGBufferCUAV()
{
    return GetBindlessResourceHandle<RWTexture2D<float4>>(UAV_GBUFFER_C);
}

RWTexture2D<float4> GetGBufferDUAV()
{
    return GetBindlessResourceHandle<RWTexture2D<float4>>(UAV_GBUFFER_D);
}

RWTexture2D<uint64_t> GetVBufferUAV()
{
    return GetBindlessResourceHandle<RWTexture2D<uint64_t>>(UAV_VBUFFER);
}

RWByteAddressBuffer GetGeometryStreamingRequestMaskBufferUAV()
{
    return GetBindlessResourceHandle<RWByteAddressBuffer>(UAV_GEOMETRY_STREAMING_REQUEST_MASK_BUFFER);
}

void RequestGeometryGroup(uint groupID, uint source)
{
    uint address = (groupID / GEOMETRY_REQUEST_GROUPS_PER_WORD) * sizeof(uint);
    uint shift = (groupID % GEOMETRY_REQUEST_GROUPS_PER_WORD) * 2u;
    uint original;
    RWByteAddressBuffer requests = GetGeometryStreamingRequestMaskBufferUAV();
    requests.InterlockedOr(address, source << shift, original);
}

InstanceConstant LoadInstanceConstant(ByteAddressBuffer instanceConstantBuffer, uint index)
{
    return instanceConstantBuffer.Load<InstanceConstant>(index * sizeof(InstanceConstant));
}

InstanceConstant LoadInstanceConstant(uint index)
{
    return LoadInstanceConstant(GetInstanceConstantBufferSRV(), index);
}

MeshConstant LoadMeshConstant(ByteAddressBuffer meshConstantBuffer, uint index)
{
    return meshConstantBuffer.Load<MeshConstant>(index * sizeof(MeshConstant));
}

MeshConstant LoadMeshConstant(uint index)
{
    return LoadMeshConstant(GetMeshConstantBufferSRV(), index);
}

MaterialConstant LoadMaterialConstant(ByteAddressBuffer materialConstantBuffer, uint index)
{
    return materialConstantBuffer.Load<MaterialConstant>(index * sizeof(MaterialConstant));
}

MaterialConstant LoadMaterialConstant(uint index)
{
    return LoadMaterialConstant(GetMaterialConstantBufferSRV(), index);
}

bool TryFindMaterialTextureBinding(
    StructuredBuffer<MaterialTextureBinding> bindingTable,
    uint bindingStartIndex,
    uint bindingCount,
    uint usage,
    out MaterialTextureBinding outBinding)
{
    if (usage < bindingCount)
    {
        MaterialTextureBinding candidate = bindingTable[bindingStartIndex + usage];
        if (candidate.Usage == usage)
        {
            outBinding = candidate;
            return true;
        }
    }

    for (uint i = 0u; i < bindingCount; ++i)
    {
        MaterialTextureBinding candidate = bindingTable[bindingStartIndex + i];
        if (candidate.Usage == usage)
        {
            outBinding = candidate;
            return true;
        }
    }

    outBinding = (MaterialTextureBinding)0;
    outBinding.TextureDescriptorIndex = MATERIAL_INVALID_DESCRIPTOR_INDEX;
    outBinding.SamplerDescriptorIndex = MATERIAL_INVALID_DESCRIPTOR_INDEX;
    outBinding.FeedbackDescriptorIndex = MATERIAL_INVALID_DESCRIPTOR_INDEX;
    outBinding.MinMipDescriptorIndex = MATERIAL_INVALID_DESCRIPTOR_INDEX;
    outBinding.TextureId = MATERIAL_INVALID_TEXTURE_ID;
    return false;
}

bool TryFindMaterialTextureBinding(
    MaterialConstant materialConstant,
    uint usage,
    out MaterialTextureBinding outBinding)
{
    return TryFindMaterialTextureBinding(
        GetMaterialTextureBindingBufferSRV(),
        materialConstant.TextureBindingStartIndex,
        materialConstant.TextureBindingCount,
        usage,
        outBinding);
}

float2 ApplyMaterialUvTransform(MaterialTextureBinding binding, float2 uv)
{
    if ((binding.Flags & MATERIAL_BINDING_FLAG_HAS_UV_TRANSFORM) != 0u)
    {
        return float2(
            dot(binding.UvTransform0.xy, uv) + binding.UvOffsetAndReserved.x,
            dot(binding.UvTransform0.zw, uv) + binding.UvOffsetAndReserved.y);
    }
    return uv;
}

void ApplyMaterialUvTransformWithDerivs(
    MaterialTextureBinding binding,
    inout float2 uv,
    inout float2 uv_dx,
    inout float2 uv_dy)
{
    if ((binding.Flags & MATERIAL_BINDING_FLAG_HAS_UV_TRANSFORM) != 0u)
    {
        float2 inUv = uv;
        float2 inDx = uv_dx;
        float2 inDy = uv_dy;
        uv = float2(
            dot(binding.UvTransform0.xy, inUv) + binding.UvOffsetAndReserved.x,
            dot(binding.UvTransform0.zw, inUv) + binding.UvOffsetAndReserved.y);
        uv_dx = float2(
            dot(binding.UvTransform0.xy, inDx),
            dot(binding.UvTransform0.zw, inDx));
        uv_dy = float2(
            dot(binding.UvTransform0.xy, inDy),
            dot(binding.UvTransform0.zw, inDy));
    }
}

int2 ComputeMinMipCellCoord(float2 texelPos, float2 texSize, float2 regionSize, int2 gridSize, bool2 clampAxis)
{
    float2 clamped = clamp(texelPos, 0.0f, max(texSize - 1.0f, 0.0f));
    float2 wrapped = texelPos - floor(texelPos / texSize) * texSize;
    float2 t = float2(clampAxis.x ? clamped.x : wrapped.x, clampAxis.y ? clamped.y : wrapped.y);
    return clamp(int2(floor(t / regionSize)), int2(0, 0), gridSize - 1);
}

float LookupVirtualTextureMinMip(
    MaterialTextureBinding binding,
    Texture2D<float4> tex,
    float2 uv,
    float2 uvDx,
    float2 uvDy)
{
    if (binding.MinMipDescriptorIndex == MATERIAL_INVALID_DESCRIPTOR_INDEX)
        return binding.UvOffsetAndReserved.z;

    Texture2D<uint> minMipTex =
        GetNonUniformResourceDescriptorHandle<Texture2D<uint>>(binding.MinMipDescriptorIndex);
    uint texW = 0u, texH = 0u, gridW = 0u, gridH = 0u;
    tex.GetDimensions(texW, texH);
    minMipTex.GetDimensions(gridW, gridH);
    if (texW == 0u || texH == 0u || gridW == 0u || gridH == 0u)
        return binding.UvOffsetAndReserved.z;

    const uint2 regLog2 = uint2(
        (binding.Flags >> MATERIAL_BINDING_REGION_W_LOG2_SHIFT) & MATERIAL_BINDING_REGION_LOG2_MASK,
        (binding.Flags >> MATERIAL_BINDING_REGION_H_LOG2_SHIFT) & MATERIAL_BINDING_REGION_LOG2_MASK);
    const float2 regionSize = float2(1u << max(regLog2, uint2(2u, 2u)));
    const bool2 clampAxis = bool2(
        (binding.Flags & MATERIAL_BINDING_FLAG_CLAMP_U) != 0u,
        (binding.Flags & MATERIAL_BINDING_FLAG_CLAMP_V) != 0u);
    const float2 texSize = float2(float(texW), float(texH));
    const int2 gridSize = int2(int(gridW), int(gridH));

    // Conservative footprint half-extent in mip-0 texels so cross-region bilinear/aniso
    // taps take the coarsest resident mip across touched regions without boundary flicker.
    const float2 halfFootprint = 0.5f * (abs(uvDx) + abs(uvDy)) * texSize + 0.5f;
    const float2 centerTexel = float2(
        clampAxis.x ? saturate(uv.x) : frac(uv.x),
        clampAxis.y ? saturate(uv.y) : frac(uv.y)) * texSize;

    const int2 minCell = ComputeMinMipCellCoord(centerTexel - halfFootprint, texSize, regionSize, gridSize, clampAxis);
    const int2 maxCell = ComputeMinMipCellCoord(centerTexel + halfFootprint, texSize, regionSize, gridSize, clampAxis);

    uint minMip = minMipTex.Load(int3(minCell.x, minCell.y, 0));
    if (any(minCell != maxCell))
    {
        minMip = max(minMip, minMipTex.Load(int3(maxCell.x, minCell.y, 0)));
        minMip = max(minMip, minMipTex.Load(int3(minCell.x, maxCell.y, 0)));
        minMip = max(minMip, minMipTex.Load(int3(maxCell.x, maxCell.y, 0)));
    }
    return min(float(minMip), binding.UvOffsetAndReserved.z);
}

float4 SampleMaterialBindingWithResidency(
    MaterialTextureBinding binding,
    float2 uv,
    float4 fallbackValue,
    out bool outClampedToCoarserMip)
{
    outClampedToCoarserMip = false;
    if (binding.TextureDescriptorIndex == MATERIAL_INVALID_DESCRIPTOR_INDEX ||
        binding.SamplerDescriptorIndex == MATERIAL_INVALID_DESCRIPTOR_INDEX)
    {
        return fallbackValue;
    }

    float2 transformedUv = ApplyMaterialUvTransform(binding, uv);
    Texture2D<float4> tex = GetNonUniformResourceDescriptorHandle<Texture2D<float4>>(binding.TextureDescriptorIndex);
    SamplerState samp = GetNonUniformSamplerDescriptor(binding.SamplerDescriptorIndex);

    if ((binding.Flags & MATERIAL_BINDING_FLAG_VIRTUAL_TEXTURE) != 0u &&
        binding.FeedbackDescriptorIndex != MATERIAL_INVALID_DESCRIPTOR_INDEX)
    {
        FeedbackTexture2D<SAMPLER_FEEDBACK_MIN_MIP> feedbackTex =
            GetNonUniformResourceDescriptorHandle<FeedbackTexture2D<SAMPLER_FEEDBACK_MIN_MIP>>(
                binding.FeedbackDescriptorIndex);
        feedbackTex.WriteSamplerFeedback(tex, samp, transformedUv);

        const float2 uvDx = ddx(transformedUv);
        const float2 uvDy = ddy(transformedUv);
        const float minLodClamp = LookupVirtualTextureMinMip(binding, tex, transformedUv, uvDx, uvDy);
        const float requestedLod = tex.CalculateLevelOfDetail(samp, transformedUv);
        outClampedToCoarserMip = (minLodClamp > requestedLod);
        return tex.Sample(samp, transformedUv, int2(0, 0), minLodClamp);
    }

    return tex.Sample(samp, transformedUv);
}

float4 SampleMaterialBinding(MaterialTextureBinding binding, float2 uv, float4 fallbackValue)
{
    bool unusedClamped = false;
    return SampleMaterialBindingWithResidency(binding, uv, fallbackValue, unusedClamped);
}

Joint LoadJoint(ByteAddressBuffer jointBuffer, uint index)
{
    return jointBuffer.Load<Joint>(index * sizeof(Joint));
}

Joint LoadJoint(uint index)
{
    return LoadJoint(GetJointBufferSRV(), index);
}

#endif
