#ifndef NYX_COMPRESSED1_CODEC_H
#define NYX_COMPRESSED1_CODEC_H

// Unified C++ / Slang D3D12_VERTEX_FORMAT_COMPRESSED1 position codec.
// Follows the DirectX Raytracing Functional Spec Part 2 ("COMPRESSED1 Position Encoding"):
//   - 12-byte 4-byte-aligned header (3 x uint32, little-endian):
//       word 0: [7:0]  = biased exponent (exponent + 127, range [1, 232] => exponent in [-126, 105])
//               [31:8] = signed 24-bit X anchor (two's complement, [-8388608, 8388607])
//       word 1: [3:0]  = x_bits - 1 (x_bits in [1, 16])
//               [7:4]  = y_bits - 1 (y_bits in [1, 16])
//               [31:8] = signed 24-bit Y anchor
//       word 2: [3:0]  = z_bits - 1 (z_bits in [1, 16])
//               [7:4]  = 0 (reserved)
//               [31:8] = signed 24-bit Z anchor
//   - Tightly packed LSB-first vertex offset bitstream immediately following the header:
//       For each vertex j in [0, vertexCount): unsigned dx (x_bits), dy (y_bits), dz (z_bits).
//   - Decoded object-space position:
//       pos[k] = float(anchor[k] + int32(offset[k])) * ldexpf(1.0f, exponent)

// -----------------------------------------------------------------------------
// Shared Wire-Format Constants (C++ & Slang)
// -----------------------------------------------------------------------------

#define COMPRESSED1_HEADER_BYTES        12u
#define COMPRESSED1_TAIL_PAD_BYTES      8u
#define COMPRESSED1_MIN_EXPONENT        (-126)
#define COMPRESSED1_MAX_EXPONENT        105
#define COMPRESSED1_EXPONENT_BIAS       127
#define COMPRESSED1_ANCHOR_MIN          (-(1 << 23))
#define COMPRESSED1_ANCHOR_MAX          ((1 << 23) - 1)
#define COMPRESSED1_ANCHOR_SHIFT        8
#define COMPRESSED1_MAX_OFFSET_BITS     16u
#define COMPRESSED1_MAX_OFFSET          ((1u << COMPRESSED1_MAX_OFFSET_BITS) - 1u)
#define COMPRESSED1_MAX_VERTICES        256u

// -----------------------------------------------------------------------------
// Local C++ / Slang Portability Macros (undefined at end of file)
// -----------------------------------------------------------------------------

#ifdef __cplusplus
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

#define C1_INLINE               inline
#define C1_UINT                 uint32_t
#define C1_INT                  int32_t
#define C1_OUT(T)               T&
#define C1_ASINT(x)             static_cast<int32_t>(x)
#define C1_ASFLOAT_BITS(u)      Compressed1UintBitsToFloat(u)

namespace Renderer
{
    inline float Compressed1UintBitsToFloat(uint32_t bits)
    {
        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(float));
        return value;
    }
#else
#define C1_INLINE
#define C1_UINT                 uint
#define C1_INT                  int
#define C1_OUT(T)               out T
#define C1_ASINT(x)             asint(x)
#define C1_ASFLOAT_BITS(u)      asfloat(u)
#endif

// -----------------------------------------------------------------------------
// Shared Core Decode & Bit-Unpacking Functions (Single Source of Truth)
// -----------------------------------------------------------------------------

C1_INLINE void DecodeCompressed1HeaderWords(
    C1_UINT h0,
    C1_UINT h1,
    C1_UINT h2,
    C1_OUT(C1_INT) outAnchorX,
    C1_OUT(C1_INT) outAnchorY,
    C1_OUT(C1_INT) outAnchorZ,
    C1_OUT(C1_UINT) outBitsX,
    C1_OUT(C1_UINT) outBitsY,
    C1_OUT(C1_UINT) outBitsZ,
    C1_OUT(C1_UINT) outStrideBits,
    C1_OUT(float) outScale)
{
    // Biased exponent in [1, 232] forms exact normal IEEE-754 float32 power-of-two 2^exponent.
    outScale      = C1_ASFLOAT_BITS((h0 & 0xFFu) << 23u);
    // Arithmetic right shift sign-extends the 24-bit two's-complement anchors in bits [31:8].
    outAnchorX    = C1_ASINT(h0) >> COMPRESSED1_ANCHOR_SHIFT;
    outAnchorY    = C1_ASINT(h1) >> COMPRESSED1_ANCHOR_SHIFT;
    outAnchorZ    = C1_ASINT(h2) >> COMPRESSED1_ANCHOR_SHIFT;
    outBitsX      = (h1 & 0xFu) + 1u;
    outBitsY      = ((h1 >> 4u) & 0xFu) + 1u;
    outBitsZ      = (h2 & 0xFu) + 1u;
    outStrideBits = outBitsX + outBitsY + outBitsZ;
}

C1_INLINE void UnpackCompressed1OffsetsFromWords(
    C1_UINT w0,
    C1_UINT w1,
    C1_UINT w2,
    C1_UINT bitShift,
    C1_UINT bitsX,
    C1_UINT bitsY,
    C1_UINT bitsZ,
    C1_OUT(C1_UINT) outDx,
    C1_OUT(C1_UINT) outDy,
    C1_OUT(C1_UINT) outDz)
{
    // Assemble 64 contiguous bits starting at bitOffset using pure 32-bit shifts.
    C1_UINT lo = (bitShift == 0u) ? w0 : ((w0 >> bitShift) | (w1 << (32u - bitShift)));
    C1_UINT hi = (bitShift == 0u) ? w1 : ((w1 >> bitShift) | (w2 << (32u - bitShift)));

    // bitsX, bitsY <= 16 implies bitsX + bitsY <= 32, so dx and dy always lie wholly inside lo.
    outDx = lo & ((1u << bitsX) - 1u);
    outDy = (lo >> bitsX) & ((1u << bitsY) - 1u);

    // dz starts at zs = bitsX + bitsY in [2, 32] and may straddle lo/hi (or lie wholly in hi when zs == 32).
    C1_UINT zs    = bitsX + bitsY;
    C1_UINT zMask = (1u << bitsZ) - 1u;
    outDz = (zs == 32u)
        ? (hi & zMask)
        : (((lo >> zs) | (hi << (32u - zs))) & zMask);
}

#ifdef __cplusplus
// -----------------------------------------------------------------------------
// C++ Public Constants, Offline Encoders & Buffer-Backed Decoders
// -----------------------------------------------------------------------------

    constexpr uint32_t kCompressed1HeaderBytes = COMPRESSED1_HEADER_BYTES;
    constexpr uint32_t kCompressed1TailPaddingBytes = COMPRESSED1_TAIL_PAD_BYTES;
    constexpr int32_t  kCompressed1MinExponent = COMPRESSED1_MIN_EXPONENT;
    constexpr int32_t  kCompressed1MaxExponent = COMPRESSED1_MAX_EXPONENT;
    constexpr int32_t  kCompressed1ExponentBias = COMPRESSED1_EXPONENT_BIAS;
    constexpr int32_t  kCompressed1AnchorMin = COMPRESSED1_ANCHOR_MIN;
    constexpr int32_t  kCompressed1AnchorMax = COMPRESSED1_ANCHOR_MAX;
    constexpr uint32_t kCompressed1MaxOffsetBits = COMPRESSED1_MAX_OFFSET_BITS;
    constexpr uint32_t kCompressed1MaxOffset = COMPRESSED1_MAX_OFFSET;
    constexpr uint32_t kCompressed1MaxVertices = COMPRESSED1_MAX_VERTICES;

    struct Compressed1HeaderCPU
    {
        int32_t  anchor[3] = { 0, 0, 0 };
        uint32_t bits[3] = { 1u, 1u, 1u };
        int32_t  exponent = 0;
        uint32_t strideBits = 3u;
        float    scale = 1.0f;
    };

    inline size_t GetCompressed1BitstreamByteSize(uint32_t vertexCount, uint32_t strideBits)
    {
        return (static_cast<size_t>(vertexCount) * static_cast<size_t>(strideBits) + 7u) / 8u;
    }

    inline size_t GetCompressed1BlockByteSize(uint32_t vertexCount, uint32_t strideBits)
    {
        return kCompressed1HeaderBytes + GetCompressed1BitstreamByteSize(vertexCount, strideBits);
    }

    inline Compressed1HeaderCPU ParseCompressed1Header(const uint8_t* block)
    {
        uint32_t h[3] = { 0u, 0u, 0u };
        std::memcpy(h, block, kCompressed1HeaderBytes);

        Compressed1HeaderCPU hdr;
        DecodeCompressed1HeaderWords(
            h[0], h[1], h[2],
            hdr.anchor[0], hdr.anchor[1], hdr.anchor[2],
            hdr.bits[0], hdr.bits[1], hdr.bits[2],
            hdr.strideBits, hdr.scale);
        hdr.exponent = static_cast<int32_t>(h[0] & 0xFFu) - kCompressed1ExponentBias;
        return hdr;
    }

    inline bool ValidateCompressed1Header(const uint8_t* block)
    {
        uint32_t h[3] = { 0u, 0u, 0u };
        std::memcpy(h, block, kCompressed1HeaderBytes);

        const uint32_t biasedExp = h[0] & 0xFFu;
        if (biasedExp < static_cast<uint32_t>(kCompressed1MinExponent + kCompressed1ExponentBias) ||
            biasedExp > static_cast<uint32_t>(kCompressed1MaxExponent + kCompressed1ExponentBias))
        {
            return false;
        }

        // Bits [7:4] of word 2 are reserved and must be zero per spec.
        if ((h[2] & 0xF0u) != 0u)
            return false;

        return true;
    }

    // Encode a single cluster's float3 positions into D3D12_VERTEX_FORMAT_COMPRESSED1.
    // The caller must supply a shared exponent such that all quantized coordinates fit in
    // signed 24-bit integers and per-cluster deltas fit in unsigned 16-bit integers.
    inline bool EncodeCompressed1Positions(
        const float* const* vertexPositions,
        uint32_t vertexCount,
        int32_t exponent,
        std::vector<uint8_t>& outBlock,
        Compressed1HeaderCPU* outHeader = nullptr,
        uint32_t outMaxOffset[3] = nullptr)
    {
        if (vertexCount == 0u || vertexCount > kCompressed1MaxVertices)
            return false;
        if (exponent < kCompressed1MinExponent || exponent > kCompressed1MaxExponent)
            return false;

        const float scale = std::ldexp(1.0f, exponent);

        int32_t quantized[kCompressed1MaxVertices][3];
        int32_t anchor[3] = {
            (std::numeric_limits<int32_t>::max)(),
            (std::numeric_limits<int32_t>::max)(),
            (std::numeric_limits<int32_t>::max)()
        };

        for (uint32_t j = 0; j < vertexCount; ++j)
        {
            const float* p = vertexPositions[j];
            for (int k = 0; k < 3; ++k)
            {
                const float v = std::isfinite(p[k]) ? p[k] : 0.0f;
                const long long q = std::llround(static_cast<double>(v / scale));
                if (q < kCompressed1AnchorMin || q > kCompressed1AnchorMax)
                    return false;

                quantized[j][k] = static_cast<int32_t>(q);
                if (quantized[j][k] < anchor[k])
                    anchor[k] = quantized[j][k];
            }
        }

        uint32_t bits[3] = { 1u, 1u, 1u };
        uint32_t maxDelta[3] = { 0u, 0u, 0u };
        for (uint32_t j = 0; j < vertexCount; ++j)
        {
            for (int k = 0; k < 3; ++k)
            {
                const int64_t diff = static_cast<int64_t>(quantized[j][k]) - static_cast<int64_t>(anchor[k]);
                if (diff < 0 || diff > static_cast<int64_t>(kCompressed1MaxOffset))
                    return false;

                const uint32_t delta = static_cast<uint32_t>(diff);
                if (delta > maxDelta[k])
                    maxDelta[k] = delta;

                while (delta >= (1u << bits[k]))
                    bits[k]++;
            }
        }

        const uint32_t strideBits = bits[0] + bits[1] + bits[2];
        const size_t expectedBytes = GetCompressed1BlockByteSize(vertexCount, strideBits);

        outBlock.clear();
        outBlock.reserve(expectedBytes);

        const uint32_t headerWords[3] = {
            (static_cast<uint32_t>(anchor[0]) << COMPRESSED1_ANCHOR_SHIFT)
                | static_cast<uint32_t>(exponent + kCompressed1ExponentBias),
            (static_cast<uint32_t>(anchor[1]) << COMPRESSED1_ANCHOR_SHIFT)
                | ((bits[1] - 1u) << 4u)
                | (bits[0] - 1u),
            (static_cast<uint32_t>(anchor[2]) << COMPRESSED1_ANCHOR_SHIFT)
                | (bits[2] - 1u),
        };

        for (uint32_t word : headerWords)
        {
            outBlock.push_back(static_cast<uint8_t>((word >> 0u) & 0xFFu));
            outBlock.push_back(static_cast<uint8_t>((word >> 8u) & 0xFFu));
            outBlock.push_back(static_cast<uint8_t>((word >> 16u) & 0xFFu));
            outBlock.push_back(static_cast<uint8_t>((word >> 24u) & 0xFFu));
        }

        uint32_t acc = 0u;
        int accBits = 0;
        for (uint32_t j = 0; j < vertexCount; ++j)
        {
            for (int k = 0; k < 3; ++k)
            {
                const uint32_t delta = static_cast<uint32_t>(quantized[j][k] - anchor[k]);
                acc |= delta << accBits;
                accBits += static_cast<int>(bits[k]);

                while (accBits >= 8)
                {
                    outBlock.push_back(static_cast<uint8_t>(acc & 0xFFu));
                    acc >>= 8u;
                    accBits -= 8;
                }
            }
        }

        if (accBits > 0)
            outBlock.push_back(static_cast<uint8_t>(acc & 0xFFu));

        assert(outBlock.size() == expectedBytes);

        if (outHeader != nullptr)
        {
            outHeader->anchor[0] = anchor[0];
            outHeader->anchor[1] = anchor[1];
            outHeader->anchor[2] = anchor[2];
            outHeader->bits[0] = bits[0];
            outHeader->bits[1] = bits[1];
            outHeader->bits[2] = bits[2];
            outHeader->exponent = exponent;
            outHeader->strideBits = strideBits;
            outHeader->scale = scale;
        }

        if (outMaxOffset != nullptr)
        {
            outMaxOffset[0] = maxDelta[0];
            outMaxOffset[1] = maxDelta[1];
            outMaxOffset[2] = maxDelta[2];
        }

        return true;
    }

    // Convenience overload for contiguous float3 position arrays.
    inline bool EncodeCompressed1Positions(
        const float* positions,
        size_t positionStrideBytes,
        uint32_t vertexCount,
        int32_t exponent,
        std::vector<uint8_t>& outBlock,
        Compressed1HeaderCPU* outHeader = nullptr,
        uint32_t outMaxOffset[3] = nullptr)
    {
        if (vertexCount == 0u || vertexCount > kCompressed1MaxVertices)
            return false;

        const float* ptrs[kCompressed1MaxVertices];
        const uint8_t* base = reinterpret_cast<const uint8_t*>(positions);
        for (uint32_t j = 0; j < vertexCount; ++j)
            ptrs[j] = reinterpret_cast<const float*>(base + static_cast<size_t>(j) * positionStrideBytes);

        return EncodeCompressed1Positions(ptrs, vertexCount, exponent, outBlock, outHeader, outMaxOffset);
    }

    // Decode a single vertex position from a D3D12_VERTEX_FORMAT_COMPRESSED1 block.
    inline void DecodeCompressed1Position(
        const uint8_t* block,
        size_t blockByteSize,
        const Compressed1HeaderCPU& hdr,
        uint32_t localVertexID,
        float outPos[3])
    {
        const uint32_t bitOffset = localVertexID * hdr.strideBits;
        const size_t wordByte = kCompressed1HeaderBytes + ((static_cast<size_t>(bitOffset) >> 5u) << 2u);
        const uint32_t s = bitOffset & 31u;

        uint32_t w[3] = { 0u, 0u, 0u };
        if (wordByte < blockByteSize)
            std::memcpy(w, block + wordByte, (std::min)(static_cast<size_t>(12u), blockByteSize - wordByte));

        uint32_t dx = 0u, dy = 0u, dz = 0u;
        UnpackCompressed1OffsetsFromWords(
            w[0], w[1], w[2], s,
            hdr.bits[0], hdr.bits[1], hdr.bits[2],
            dx, dy, dz);

        outPos[0] = static_cast<float>(hdr.anchor[0] + static_cast<int32_t>(dx)) * hdr.scale;
        outPos[1] = static_cast<float>(hdr.anchor[1] + static_cast<int32_t>(dy)) * hdr.scale;
        outPos[2] = static_cast<float>(hdr.anchor[2] + static_cast<int32_t>(dz)) * hdr.scale;
    }
} // namespace Renderer
#else
// -----------------------------------------------------------------------------
// Slang GPU ByteAddressBuffer Wrappers (delegating to shared core functions)
// -----------------------------------------------------------------------------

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
    int ax, ay, az;
    uint bx, by, bz;
    DecodeCompressed1HeaderWords(
        h.x, h.y, h.z,
        ax, ay, az,
        bx, by, bz,
        hdr.strideBits, hdr.scale);
    hdr.anchor = int3(ax, ay, az);
    hdr.bits   = uint3(bx, by, bz);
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
    uint wordByte  = posByteOffset + COMPRESSED1_HEADER_BYTES + ((bitOffset >> 5u) << 2u);
    uint s         = bitOffset & 31u;

    // Worst case (s = 31, strideBits = 48) spans 79 bits across 3 uint32 words.
    uint3 w = buf.Load3(wordByte);

    uint dx, dy, dz;
    UnpackCompressed1OffsetsFromWords(
        w.x, w.y, w.z, s,
        hdr.bits.x, hdr.bits.y, hdr.bits.z,
        dx, dy, dz);

    // anchor + offset is strictly within [-2^23, 2^23 + 2^16 - 2] < 2^24 (exact in float32).
    // Multiplying by exact 2^exponent adjusts only the exponent, matching hardware CLAS bit-for-bit.
    return float3(hdr.anchor + int3(dx, dy, dz)) * hdr.scale;
}
#endif

// Clean up local portability macros.
#undef C1_INLINE
#undef C1_UINT
#undef C1_INT
#undef C1_OUT
#undef C1_ASINT
#undef C1_ASFLOAT_BITS

#endif // NYX_COMPRESSED1_CODEC_H
