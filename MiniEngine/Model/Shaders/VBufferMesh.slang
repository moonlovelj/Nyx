//
// Copyright (c) Moon. All rights reserved.
// This code is licensed under the MIT License (MIT).
// THIS CODE IS PROVIDED *AS IS* WITHOUT WARRANTY OF
// ANY KIND, EITHER EXPRESS OR IMPLIED, INCLUDING ANY
// IMPLIED WARRANTIES OF MERCHANTABILITY, FITNESS FOR
// A PARTICULAR PURPOSE, OR NON-INFRINGEMENT.
//

//#ifndef VBUFFER_MESH_PASS_INDEX
//#error VBUFFER_MESH_PASS_INDEX must be supplied through ProgramDesc::AddDefine().
//#endif

#include "CommonResources.slang"
#include "DataCodec.h.slang"
#include "GeometryCommon.slang"
#include "WaveUtil.h.slang"
#include "CullCommon.slang"

#define MAX_VERTS MESHLET_MAX_VERTICES
#define MAX_PRIMS MESHLET_MAX_TRIANGLES
#define MS_GROUP_SIZE 32

struct VBufferMeshConstants
{
    float4x4 ViewProjMatrix;
    uint ViewportWidth;
    uint ViewportHeight;
    float MaterialGradientScale;
};

struct MeshVertexOutput
{
    float4 Position : SV_POSITION;
    float2 UV0 : TEXCOORD0;
    nointerpolation uint CommandIndex : TEXCOORD1;
    nointerpolation uint PackedMaterialInfo : TEXCOORD2;
};

struct PrimitiveAttributes
{
    nointerpolation uint PrimitiveIndex : TEXCOORD3;
};

ConstantBuffer<VBufferMeshConstants> g_VBufferMesh;

groupshared uint s_PrimCount;
groupshared uint s_PrimOutIndex[MAX_PRIMS];
groupshared uint3 s_PrimIndices[MAX_PRIMS];
groupshared float4 s_ClipPositions[MAX_VERTS];

float2 GetScreenPos(float4 clipPos)
{
    float2 ndc = clipPos.xy / clipPos.w;
    return (ndc * 0.5 + 0.5) * float2(float(g_VBufferMesh.ViewportWidth), float(g_VBufferMesh.ViewportHeight));
}

MeshVertexOutput BuildVertexOutput(
    ByteAddressBuffer geometryChunksBuffer,
    MeshletHeader meshletHeader,
    MaterialConstant mat,
    uint baseColorUvSet,
    float4 clipPos,
    uint attributeByteOffset,
    uint attributeStride,
    uint localVertexID,
    uint commandIndex)
{
    uint psoFlags = meshletHeader.GetPSOFlags();
    float2 uv0 = LoadVertexBaseColorUv(
        geometryChunksBuffer,
        attributeByteOffset,
        attributeStride,
        localVertexID,
        psoFlags,
        baseColorUvSet);

    uint packedMaterialInfo = (meshletHeader.GetMaterialBufferIndex() & 0xFFFF)
        | ((mat.flags & 0xFF) << 16);

    MeshVertexOutput output;
    output.Position = clipPos;
    output.CommandIndex = commandIndex;
    output.PackedMaterialInfo = packedMaterialInfo;
    output.UV0 = uv0;
    return output;
}

[shader("mesh")]
[numthreads(MS_GROUP_SIZE, 1, 1)]
[outputtopology("triangle")]
void meshMain(
    uint gtid : SV_GroupThreadID,
    uint gid : SV_GroupID,
    OutputVertices<MeshVertexOutput, MAX_VERTS> verts,
    OutputIndices<uint3, MAX_PRIMS> outIndices,
    OutputPrimitives<PrimitiveAttributes, MAX_PRIMS> sharedPrimitives)
{
    float4x4 viewProjMatrix = g_VBufferMesh.ViewProjMatrix;

#ifndef DISABLE_HZB_CULL
#if VBUFFER_MESH_PASS_INDEX == 1
    StructuredBuffer<QueueState> taskStateSRV = GetTaskQueueStateBufferSRV();
    const uint commandStart = taskStateSRV[0].PassState[0].VisibleMeshletCount;
#else
    const uint commandStart = 0;
#endif
#else
    const uint commandStart = 0;
#endif

    uint commandIndex = gid + commandStart;
    VisibleMeshletPayload payload = GetVisibleMeshletPayload(commandIndex);
    InstanceConstant inst = LoadInstanceConstant(payload.InstanceIndex);
    MeshConstant meshInstance = LoadMeshConstant(inst.MeshBufferIdx);

    StructuredBuffer<GroupDataLocation> groupDataLocationSRV = GetGroupDataLocationBufferSRV();
    GroupDataLocation groupDataLocation = groupDataLocationSRV[payload.GetGroupIndex()];
    uint groupByteOffset = groupDataLocation.ByteOffset;
    ByteAddressBuffer geometryChunksBuffer = GetGeometryChunksBufferSRV(groupDataLocation.ChunkIndex);
    MeshletHeader meshletHeader = geometryChunksBuffer.Load<MeshletHeader>(
        groupByteOffset + sizeof(GroupHeader) + payload.GetMeshletIndex() * sizeof(MeshletHeader));

    MaterialConstant mat = LoadMaterialConstant(meshletHeader.GetMaterialBufferIndex());
    uint baseColorUvSet = 0u;
    if ((meshletHeader.GetPSOFlags() & PSO_ALPHA_TEST) != 0u)
    {
        MaterialTextureBinding baseColorBinding;
        if (TryFindMaterialTextureBinding(mat, MATERIAL_TEXTURE_USAGE_BASE_COLOR, baseColorBinding))
            baseColorUvSet = baseColorBinding.UvSet;
    }

    uint vertexCount = meshletHeader.GetVertexCount();
    uint primitiveCount = meshletHeader.GetTriangleCount();

    uint positionByteOffset = groupByteOffset + meshletHeader.PositionOffset;
    uint attributeByteOffset = groupByteOffset + meshletHeader.AttributeOffset;
    uint indexByteOffset = groupByteOffset + meshletHeader.TriangleOffset;
    uint attributeStride = meshletHeader.GetAttributeStride();
    Compressed1Header positionHeader = LoadCompressed1Header(geometryChunksBuffer, positionByteOffset);

    float3x3 worldRotationScale = (float3x3)meshInstance.WorldMatrix;
    float detWorld = determinant(worldRotationScale);
    bool isWorldFlipped = detWorld < 0.0;
    bool twoSided = (meshletHeader.GetPSOFlags() & PSO_TWO_SIDED) > 0;

    if (gtid == 0)
    {
        s_PrimCount = 0;
    }

    // Decode and transform each vertex position once into shared memory for culling and emit.
    [unroll]
    for (uint i = 0; i < MAX_VERTS; i += MS_GROUP_SIZE)
    {
        const uint vertexID = i + gtid;
        if (vertexID < vertexCount)
        {
            float3 localPos = DecodeCompressed1Position(
                geometryChunksBuffer, positionByteOffset, positionHeader, vertexID);
            float3 worldPos = mul(meshInstance.WorldMatrix, float4(localPos, 1.0f)).xyz;
            s_ClipPositions[vertexID] = mul(viewProjMatrix, float4(worldPos, 1.0f));
        }
    }
    GroupMemoryBarrierWithGroupSync();

    // --------------------------------------------------------
    // Primitive culling + wave compaction
    // --------------------------------------------------------
    [unroll]
    for (uint j = 0; j < MAX_PRIMS; j += MS_GROUP_SIZE)
    {
        const uint primitiveID = j + gtid;
        bool inRange = primitiveID < primitiveCount;
        bool isVisible = false;
        uint3 triIndices = uint3(0, 0, 0);

        if (inRange)
        {
            triIndices = LoadAndUnpackTriangle(geometryChunksBuffer, indexByteOffset, primitiveID);

            float4 h0 = s_ClipPositions[triIndices.x];
            float4 h1 = s_ClipPositions[triIndices.y];
            float4 h2 = s_ClipPositions[triIndices.z];

            bool logicalFrontFacing = IsFrontFacing(h0, h1, h2) != isWorldFlipped;
            isVisible = twoSided || logicalFrontFacing;

            if (isVisible)
            {
                isVisible = !IsTriangleOutsideFrustum(h0, h1, h2);
            }

            //if (isVisible)
            //{
            //    float minW = min(h0.w, min(h1.w, h2.w));
            //    if (minW > 0.0f)
            //    {
            //        isVisible = !IsTinyTriangle(h0, h1, h2);
            //    }
            //}
        }

        uint outIndex = 0;
        WaveInterlockedAddScalar(s_PrimCount, isVisible, 1, outIndex);

        if (inRange)
        {
            s_PrimOutIndex[primitiveID] = isVisible ? outIndex : 0xFFFFFFFFu;
            s_PrimIndices[primitiveID] = triIndices;
        }
    }

    GroupMemoryBarrierWithGroupSync();

    uint finalPrimCount = s_PrimCount;
    SetMeshOutputCounts(vertexCount, finalPrimCount);

    // --------------------------------------------------------
    // Vertex processing
    // --------------------------------------------------------

    [unroll]
    for (uint i = 0; i < MAX_VERTS; i += MS_GROUP_SIZE)
    {
        const uint vertexID = i + gtid;
        if (vertexID < vertexCount)
        {
            MeshVertexOutput vertexOutput = BuildVertexOutput(
                geometryChunksBuffer,
                meshletHeader,
                mat,
                baseColorUvSet,
                s_ClipPositions[vertexID],
                attributeByteOffset,
                attributeStride,
                vertexID,
                commandIndex);
            verts[vertexID] = vertexOutput;
        }
    }

    // --------------------------------------------------------
    // Primitive emit
    // --------------------------------------------------------
    [unroll]
    for (uint j = 0; j < MAX_PRIMS; j += MS_GROUP_SIZE)
    {
        const uint primitiveID = j + gtid;
        if (primitiveID < primitiveCount)
        {
            uint outIndex = s_PrimOutIndex[primitiveID];
            if (outIndex != 0xFFFFFFFFu)
            {
                outIndices[outIndex] = s_PrimIndices[primitiveID];
                sharedPrimitives[outIndex].PrimitiveIndex = primitiveID;
            }
        }
    }
}

[shader("fragment")]
void pixelMain(MeshVertexOutput input, nointerpolation uint primID: TEXCOORD3)
{
    uint matFlags = (input.PackedMaterialInfo >> 16) & 0xFF;

    // processed in dag cull
    //if (matFlags & MAT_FLAG_ALPHA_BLEND)
    //{
    //    discard;
    //}

    if ((matFlags & MAT_FLAG_ALPHA_TEST) != 0)
    {
        const uint materialIndex = input.PackedMaterialInfo & 0xFFFF;
        MaterialConstant materialConstant = LoadMaterialConstant(materialIndex);

        float4 baseColorFactor = materialConstant.baseColorFactor;
        MaterialTextureBinding baseColorBinding;
        float sampledAlpha = 1.0f;
        if (TryFindMaterialTextureBinding(materialConstant, MATERIAL_TEXTURE_USAGE_BASE_COLOR, baseColorBinding))
        {
            sampledAlpha = SampleMaterialBinding(
                baseColorBinding, input.UV0, float4(1.0f, 1.0f, 1.0f, 1.0f), g_VBufferMesh.MaterialGradientScale).a;
        }
        float alpha = baseColorFactor.a * sampledAlpha;
        float cutoff = f16tof32(materialConstant.flags >> MAT_FLAG_ALPHA_REF_SHIFT);
        if (alpha < cutoff)
            discard;
    }
#ifndef DEPTH_ONLY
    uint64_t packed = (((uint64_t)asuint(input.Position.z)) << 32) |
        ((input.CommandIndex & 0x01FFFFFF) << 7) | (primID & 0x7F);

    RWTexture2D<uint64_t> vbufferUAV = GetVBufferUAV();
    InterlockedMax(vbufferUAV[uint2(input.Position.xy)], packed);
#endif
}
