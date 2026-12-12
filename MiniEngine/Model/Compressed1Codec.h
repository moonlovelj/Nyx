#pragma once

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

// D3D12_VERTEX_FORMAT_COMPRESSED1 position codec.
// Follows the DirectX Raytracing Functional Spec Part 2 ("COMPRESSED1 Position Encoding"):
//   - 12-byte 4-byte-aligned header (3 x uint32_t, little-endian):
//       word 0: [7:0] = biased exponent (exponent + 127, range [1, 232] => exponent in [-126, 105])
//               [31:8] = signed 24-bit X anchor (two's complement, [-8388608, 8388607])
//       word 1: [3:0] = x_bits - 1 (x_bits in [1, 16])
//               [7:4] = y_bits - 1 (y_bits in [1, 16])
//               [31:8] = signed 24-bit Y anchor
//       word 2: [3:0] = z_bits - 1 (z_bits in [1, 16])
//               [7:4] = 0 (reserved)
//               [31:8] = signed 24-bit Z anchor
//   - Tightly packed LSB-first vertex offset bitstream immediately following the header:
//       For each vertex j in [0, vertexCount): unsigned dx (x_bits), dy (y_bits), dz (z_bits).
//   - Decoded object-space position:
//       pos[k] = float(anchor[k] + int32_t(offset[k])) * ldexpf(1.0f, exponent)
namespace Renderer
{
    constexpr uint32_t kCompressed1HeaderBytes = 12u;
    constexpr uint32_t kCompressed1TailPaddingBytes = 8u; // Guarantees safe Load3 on the last vertex
    constexpr int32_t  kCompressed1MinExponent = -126;
    constexpr int32_t  kCompressed1MaxExponent = 105;
    constexpr int32_t  kCompressed1ExponentBias = 127;
    constexpr int32_t  kCompressed1AnchorMin = -(1 << 23);
    constexpr int32_t  kCompressed1AnchorMax = (1 << 23) - 1;
    constexpr uint32_t kCompressed1MaxOffsetBits = 16u;
    constexpr uint32_t kCompressed1MaxOffset = (1u << kCompressed1MaxOffsetBits) - 1u;
    constexpr uint32_t kCompressed1MaxVertices = 256u;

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
        const uint32_t biasedExp = h[0] & 0xFFu;
        hdr.exponent = static_cast<int32_t>(biasedExp) - kCompressed1ExponentBias;
        // Construct exact 2^exponent via IEEE-754 float32 bits (matches shader asfloat((h.x & 0xFFu) << 23u)).
        const uint32_t scaleBits = biasedExp << 23u;
        std::memcpy(&hdr.scale, &scaleBits, sizeof(float));

        // Arithmetic right shift sign-extends the 24-bit two's-complement anchors in bits [31:8].
        hdr.anchor[0] = static_cast<int32_t>(h[0]) >> 8;
        hdr.anchor[1] = static_cast<int32_t>(h[1]) >> 8;
        hdr.anchor[2] = static_cast<int32_t>(h[2]) >> 8;

        hdr.bits[0] = (h[1] & 0xFu) + 1u;
        hdr.bits[1] = ((h[1] >> 4u) & 0xFu) + 1u;
        hdr.bits[2] = (h[2] & 0xFu) + 1u;
        hdr.strideBits = hdr.bits[0] + hdr.bits[1] + hdr.bits[2];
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
            (static_cast<uint32_t>(anchor[0]) << 8u) | static_cast<uint32_t>(exponent + kCompressed1ExponentBias),
            (static_cast<uint32_t>(anchor[1]) << 8u) | ((bits[1] - 1u) << 4u) | (bits[0] - 1u),
            (static_cast<uint32_t>(anchor[2]) << 8u) | (bits[2] - 1u),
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
    // Uses the exact same 32-bit bit-extraction arithmetic as GeometryCommon.slang.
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

        const uint32_t lo = (s == 0u) ? w[0] : ((w[0] >> s) | (w[1] << (32u - s)));
        const uint32_t hi = (s == 0u) ? w[1] : ((w[1] >> s) | (w[2] << (32u - s)));

        const uint32_t bx = hdr.bits[0];
        const uint32_t by = hdr.bits[1];
        const uint32_t bz = hdr.bits[2];

        const uint32_t dx = lo & ((1u << bx) - 1u);
        const uint32_t dy = (lo >> bx) & ((1u << by) - 1u);

        const uint32_t zs = bx + by;
        const uint32_t zMask = (1u << bz) - 1u;
        const uint32_t dz = (zs == 32u)
            ? (hi & zMask)
            : (((lo >> zs) | (hi << (32u - zs))) & zMask);

        outPos[0] = static_cast<float>(hdr.anchor[0] + static_cast<int32_t>(dx)) * hdr.scale;
        outPos[1] = static_cast<float>(hdr.anchor[1] + static_cast<int32_t>(dy)) * hdr.scale;
        outPos[2] = static_cast<float>(hdr.anchor[2] + static_cast<int32_t>(dz)) * hdr.scale;
    }
}
