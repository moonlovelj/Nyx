#ifndef __GEOMETRY_COMMON_SLANG__
#define __GEOMETRY_COMMON_SLANG__

#include "../../Shared/AttributeCodec.h"
#include "../../Shared/Compressed1Codec.h"

// Return the triangle's meshlet-local indices
uint3 LoadAndUnpackTriangle(ByteAddressBuffer geometryChunksBuffer, uint indexByteOffset, uint localTriID)
{
    uint byteOffset = indexByteOffset + localTriID * 3;

    // Align down to a 4-byte boundary
    uint alignedOffset = byteOffset & ~3u;

    // Compute bit shift
    // This is the bit distance from alignedOffset to the desired data
    uint bitShift = (byteOffset & 3u) * 8;

    // Read two uints at once (8 bytes)
    // This ensures that even if 3 bytes cross a uint boundary, they are in these 64 bits
    uint2 raw = geometryChunksBuffer.Load2(alignedOffset);

    uint64_t data64 = (uint64_t(raw.y) << 32) | uint64_t(raw.x);

    // Shift the desired data down to the lowest bits
    data64 >>= bitShift;

    // Unpack (3 x 8 bits)
    uint i0 = uint(data64 & 0xFF);
    uint i1 = uint((data64 >> 8) & 0xFF);
    uint i2 = uint((data64 >> 16) & 0xFF);

    return uint3(i0, i1, i2);
}

struct BaseColorUvBlock
{
    uint byteOffset;
    CompressedUvHeader header;
    bool valid;
};

BaseColorUvBlock LoadBaseColorUvBlock(
    ByteAddressBuffer geometryChunksBuffer,
    uint attributeByteOffset,
    uint vertexCount,
    uint psoFlags,
    uint baseColorUvSet)
{
    BaseColorUvBlock block;
    block.byteOffset = 0u;
    block.header = MakeEmptyCompressedUvHeader();
    block.valid = false;

    if ((psoFlags & PSO_ALPHA_TEST) == 0u)
        return block;

    bool hasUv0 = (psoFlags & PSO_HAS_UV0) != 0u;
    bool hasUv1 = (psoFlags & PSO_HAS_UV1) != 0u;
    bool useUv1 = (baseColorUvSet == 1u) && hasUv1;

    if (!useUv1 && !hasUv0)
        return block;

    uint uvOffset = attributeByteOffset;
    if (useUv1 && hasUv0)
    {
        CompressedUvHeader uv0Hdr = LoadCompressedUvHeader(geometryChunksBuffer, uvOffset);
        uvOffset += GetCompressedUvBlockAlignedBytes(vertexCount, uv0Hdr.strideBits);
    }

    block.byteOffset = uvOffset;
    block.header = LoadCompressedUvHeader(geometryChunksBuffer, uvOffset);
    block.valid = true;
    return block;
}

float2 DecodeBaseColorUv(
    ByteAddressBuffer geometryChunksBuffer,
    BaseColorUvBlock block,
    uint localVertexID)
{
    if (!block.valid)
        return float2(0.0f, 0.0f);
    return DecodeCompressedUv(geometryChunksBuffer, block.byteOffset, block.header, localVertexID);
}

struct MeshletAttributeLayout
{
    uint uv0ByteOffset;
    uint uv1ByteOffset;
    uint normalByteOffset;
    CompressedUvHeader uv0Header;
    CompressedUvHeader uv1Header;
};

MeshletAttributeLayout LoadMeshletAttributeLayout(
    ByteAddressBuffer geometryChunksBuffer,
    uint attributeByteOffset,
    uint vertexCount,
    uint psoFlags)
{
    MeshletAttributeLayout layout;
    layout.uv0ByteOffset = 0u;
    layout.uv1ByteOffset = 0u;
    layout.normalByteOffset = 0u;
    layout.uv0Header = MakeEmptyCompressedUvHeader();
    layout.uv1Header = MakeEmptyCompressedUvHeader();

    uint cursor = attributeByteOffset;
    if ((psoFlags & PSO_HAS_UV0) != 0u)
    {
        layout.uv0ByteOffset = cursor;
        layout.uv0Header = LoadCompressedUvHeader(geometryChunksBuffer, cursor);
        cursor += GetCompressedUvBlockAlignedBytes(vertexCount, layout.uv0Header.strideBits);
    }

    if ((psoFlags & PSO_HAS_UV1) != 0u)
    {
        layout.uv1ByteOffset = cursor;
        layout.uv1Header = LoadCompressedUvHeader(geometryChunksBuffer, cursor);
        cursor += GetCompressedUvBlockAlignedBytes(vertexCount, layout.uv1Header.strideBits);
    }

    layout.normalByteOffset = cursor;
    return layout;
}

struct VertexAttributes
{
    float3 position;
    float3 normal;
    float4 tangent;
    float2 uv0;
    float2 uv1;
};

VertexAttributes LoadVertexAttributes(
    ByteAddressBuffer geometryChunksBuffer,
    uint positionByteOffset,
    Compressed1Header positionHeader,
    MeshletAttributeLayout attrLayout,
    uint localVertexID,
    uint psoFlags)
{
    VertexAttributes attrs;
    attrs.position = DecodeCompressed1Position(
        geometryChunksBuffer, positionByteOffset, positionHeader, localVertexID);

    if ((psoFlags & PSO_HAS_TANGENT) != 0u)
    {
        uint packedNormalTangent = geometryChunksBuffer.Load(attrLayout.normalByteOffset + localVertexID * 4u);
        DecodeNormalTangent32(packedNormalTangent, attrs.normal, attrs.tangent);
    }
    else
    {
        attrs.normal = DecodeOct21NormalFromStream(
            geometryChunksBuffer, attrLayout.normalByteOffset, localVertexID);
        attrs.tangent = float4(0.0f, 0.0f, 1.0f, 1.0f);
    }

    if ((psoFlags & PSO_HAS_UV0) != 0u)
    {
        attrs.uv0 = DecodeCompressedUv(
            geometryChunksBuffer, attrLayout.uv0ByteOffset, attrLayout.uv0Header, localVertexID);
    }
    else
    {
        attrs.uv0 = float2(0.0f, 0.0f);
    }

    if ((psoFlags & PSO_HAS_UV1) != 0u)
    {
        attrs.uv1 = DecodeCompressedUv(
            geometryChunksBuffer, attrLayout.uv1ByteOffset, attrLayout.uv1Header, localVertexID);
    }
    else
    {
        attrs.uv1 = attrs.uv0;
    }

    // TODO: skinning normal and tangent
    return attrs;
}

bool IsFrontFacing(float4 h0, float4 h1, float4 h2)
{
    return determinant(float3x3(h0.xyw, h1.xyw, h2.xyw)) >= 0;
}

#endif
