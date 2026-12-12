#ifndef __COMPRESSED1_H_SLANG__
#define __COMPRESSED1_H_SLANG__

// D3D12_VERTEX_FORMAT_COMPRESSED1 position decoder.
// Matches the DirectX Raytracing Functional Spec Part 2 ("COMPRESSED1 Position Encoding")
// and MiniEngine/Model/Compressed1Codec.h bit-for-bit.
struct Compressed1Header
{
    int3  anchor;      // Signed 24-bit integer anchor per axis [-8388608, 8388607]
    uint3 bits;        // Unsigned offset bit width per axis [1, 16]
    uint  strideBits;  // bits.x + bits.y + bits.z in [3, 48]
    float scale;       // Exact power-of-two scale (2^exponent)
};

// Load a 12-byte 4-byte-aligned D3D12_VERTEX_FORMAT_COMPRESSED1 cluster header.
Compressed1Header LoadCompressed1Header(ByteAddressBuffer buf, uint posByteOffset)
{
    uint3 h = buf.Load3(posByteOffset);

    Compressed1Header hdr;
    // Biased exponent in [1, 232] forms exact normal IEEE-754 float32 power-of-two 2^exponent.
    hdr.scale      = asfloat((h.x & 0xFFu) << 23u);
    // Arithmetic right shift sign-extends the 24-bit two's-complement anchors in bits [31:8].
    hdr.anchor     = int3(asint(h.x) >> 8, asint(h.y) >> 8, asint(h.z) >> 8);
    hdr.bits.x     = (h.y & 0xFu) + 1u;
    hdr.bits.y     = ((h.y >> 4u) & 0xFu) + 1u;
    hdr.bits.z     = (h.z & 0xFu) + 1u;
    hdr.strideBits = hdr.bits.x + hdr.bits.y + hdr.bits.z;
    return hdr;
}

// Decode a single vertex position from a D3D12_VERTEX_FORMAT_COMPRESSED1 block.
// Requires >= 8 bytes of tail padding after the last cluster's bitstream for safe Load3.
float3 DecodeCompressed1Position(
    ByteAddressBuffer buf,
    uint posByteOffset,
    Compressed1Header hdr,
    uint localVertexID)
{
    uint bitOffset = localVertexID * hdr.strideBits;
    uint wordByte  = posByteOffset + 12u + ((bitOffset >> 5u) << 2u);
    uint s         = bitOffset & 31u;

    // Worst case (s = 31, strideBits = 48) spans 79 bits across 3 uint32 words.
    uint3 w = buf.Load3(wordByte);

    // Assemble 64 contiguous bits starting at bitOffset using pure 32-bit shifts.
    uint lo = (s == 0u) ? w.x : ((w.x >> s) | (w.y << (32u - s)));
    uint hi = (s == 0u) ? w.y : ((w.y >> s) | (w.z << (32u - s)));

    uint bx = hdr.bits.x;
    uint by = hdr.bits.y;
    uint bz = hdr.bits.z;

    // bx, by <= 16 implies bx + by <= 32, so dx and dy always lie wholly inside lo.
    uint dx = lo & ((1u << bx) - 1u);
    uint dy = (lo >> bx) & ((1u << by) - 1u);

    // dz starts at zs = bx + by in [2, 32] and may straddle lo/hi (or lie wholly in hi when zs == 32).
    uint zs    = bx + by;
    uint zMask = (1u << bz) - 1u;
    uint dz    = (zs == 32u)
        ? (hi & zMask)
        : (((lo >> zs) | (hi << (32u - zs))) & zMask);

    // anchor + offset is strictly within [-2^23, 2^23 + 2^16 - 2] < 2^24 (exact in float32).
    // Multiplying by exact 2^exponent adjusts only the exponent, matching hardware CLAS bit-for-bit.
    return float3(hdr.anchor + int3(dx, dy, dz)) * hdr.scale;
}

#endif
