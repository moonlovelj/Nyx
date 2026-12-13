#ifndef NYX_ATTRIBUTE_CODEC_H
#define NYX_ATTRIBUTE_CODEC_H

// Unified C++ / Slang compressed meshlet vertex attribute codecs.
// Single source of truth for all bit layouts, constants, and core decode/unpack math:
//   1. Normal (21-bit mixed-radix symmetric octahedral encoding on a 1447x1447 grid, center 723):
//      - 1447 * 1447 = 2,093,809 < 2^21; all 6 cardinal axes decode with zero angular error.
//      - Offline encoding uses 4-neighbor exact grid refinement (~0.11 deg max error).
//      - When PSO_HAS_TANGENT == 0, 21-bit normal indices are packed in an LSB-first bitstream
//        with 4-byte tail padding at the end of the group blob for safe GPU Load2.
//   2. Normal + Tangent (32-bit packed uint32 per vertex when PSO_HAS_TANGENT == 1):
//      - [20:0]  = 21-bit octahedral normal index
//      - [30:21] = 10-bit tangent angle around the Duff et al. (2017) orthonormal basis built
//                  from the quantized normal (0..1023 -> [0, 2*pi), step 0.352 deg)
//      - [31]    = bitangent handedness sign bit (0 => +1.0f, 1 => -1.0f)
//   3. Quantized 2D UV (8-byte header + LSB-first variable-bit delta bitstream per meshlet):
//      - word 0: [2:0]  = exp6[2:0]
//                [7:3]  = uBits in [0, 24]
//                [31:8] = signed 24-bit U anchor ([-8388608, 8388607])
//      - word 1: [2:0]  = exp6[5:3] (exp6 = exponent + 24 in [0, 63] => exponent in [-24, 39])
//                [7:3]  = vBits in [0, 24]
//                [31:8] = signed 24-bit V anchor ([-8388608, 8388607])
//      - Decoded UV: float2(anchor + int2(du, dv)) * 2^exponent (0-ULP exact CPU/GPU parity).

// -----------------------------------------------------------------------------
// Shared Wire-Format Constants (C++ & Slang)
// -----------------------------------------------------------------------------

#define ATTR_OCT21_GRID_DIM                1447u
#define ATTR_OCT21_HALF_DIM                723
#define ATTR_OCT21_MAX_INDEX               (ATTR_OCT21_GRID_DIM * ATTR_OCT21_GRID_DIM - 1u)
#define ATTR_OCT21_BIT_WIDTH               21u
#define ATTR_OCT21_INDEX_MASK              ((1u << ATTR_OCT21_BIT_WIDTH) - 1u)
#define ATTR_OCT21_STREAM_TAIL_PAD_BYTES   4u

#define ATTR_TANGENT_ANGLE_BITS            10u
#define ATTR_TANGENT_ANGLE_COUNT           (1u << ATTR_TANGENT_ANGLE_BITS)
#define ATTR_TANGENT_ANGLE_MASK            (ATTR_TANGENT_ANGLE_COUNT - 1u)
#define ATTR_TANGENT_ANGLE_SHIFT           21u
#define ATTR_TANGENT_SIGN_SHIFT            31u

#define ATTR_TWO_PI                        6.2831853071795864769f

#define ATTR_UV_HEADER_BYTES               8u
#define ATTR_UV_TAIL_PAD_BYTES             8u
#define ATTR_SECTION_TAIL_PAD_BYTES        4u
#define ATTR_UV_MIN_EXPONENT               (-24)
#define ATTR_UV_MAX_EXPONENT               39
#define ATTR_UV_EXPONENT_BIAS              24
#define ATTR_UV_FLOAT_EXP_BIAS             103u
#define ATTR_UV_DEFAULT_MIN_EXPONENT       (-16)
#define ATTR_UV_ANCHOR_MIN                 (-(1 << 23))
#define ATTR_UV_ANCHOR_MAX                 ((1 << 23) - 1)
#define ATTR_UV_ANCHOR_SHIFT               8
#define ATTR_UV_BITS_SHIFT                 3u
#define ATTR_UV_BITS_MASK                  0x1Fu
#define ATTR_UV_EXP_PART_MASK              0x7u
#define ATTR_UV_MAX_OFFSET_BITS            24u
#define ATTR_UV_MAX_OFFSET                 ((1u << ATTR_UV_MAX_OFFSET_BITS) - 1u)
#define ATTR_UV_MAX_VERTICES               256u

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

#define ATTR_INLINE                inline
#define ATTR_UINT                  uint32_t
#define ATTR_INT                   int32_t
#define ATTR_OUT(T)                T&
#define ATTR_ASINT(x)              static_cast<int32_t>(x)
#define ATTR_FLOAT(x)              static_cast<float>(x)
#define ATTR_FABS(x)               std::fabs(x)
#define ATTR_RSQRT(x)              (1.0f / std::sqrt(x))
#define ATTR_ASFLOAT_BITS(u)       AttrUintBitsToFloat(u)
#define ATTR_SINCOS(a, s, c)       do { (s) = std::sin(a); (c) = std::cos(a); } while (0)

namespace Renderer
{
    inline float AttrUintBitsToFloat(uint32_t bits)
    {
        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(float));
        return value;
    }
#else
#define ATTR_INLINE
#define ATTR_UINT                  uint
#define ATTR_INT                   int
#define ATTR_OUT(T)                out T
#define ATTR_ASINT(x)              asint(x)
#define ATTR_FLOAT(x)              float(x)
#define ATTR_FABS(x)               abs(x)
#define ATTR_RSQRT(x)              rsqrt(x)
#define ATTR_ASFLOAT_BITS(u)       asfloat(u)
#define ATTR_SINCOS(a, s, c)       sincos(a, s, c)
#endif

// -----------------------------------------------------------------------------
// Shared Core Decode & Bit-Unpacking Functions (Single Source of Truth)
// -----------------------------------------------------------------------------

ATTR_INLINE void DecodeOct21NormalCore(
    ATTR_UINT normIndex,
    ATTR_OUT(float) outNx,
    ATTR_OUT(float) outNy,
    ATTR_OUT(float) outNz)
{
    ATTR_UINT clamped = (normIndex <= ATTR_OCT21_MAX_INDEX) ? normIndex : ATTR_OCT21_MAX_INDEX;
    ATTR_UINT iy = clamped / ATTR_OCT21_GRID_DIM;
    ATTR_UINT ix = clamped - iy * ATTR_OCT21_GRID_DIM;

    float invHalf = 1.0f / ATTR_FLOAT(ATTR_OCT21_HALF_DIM);
    float ox = (ATTR_FLOAT(ix) - ATTR_FLOAT(ATTR_OCT21_HALF_DIM)) * invHalf;
    float oy = (ATTR_FLOAT(iy) - ATTR_FLOAT(ATTR_OCT21_HALF_DIM)) * invHalf;

    float nx = ox;
    float ny = oy;
    float nz = 1.0f - ATTR_FABS(ox) - ATTR_FABS(oy);
    float t = (nz < 0.0f) ? (-nz) : 0.0f;
    nx += (nx >= 0.0f) ? -t : t;
    ny += (ny >= 0.0f) ? -t : t;

    float lenSq = nx * nx + ny * ny + nz * nz;
    float invLen = (lenSq > 0.0f) ? ATTR_RSQRT(lenSq) : 1.0f;
    outNx = nx * invLen;
    outNy = ny * invLen;
    outNz = nz * invLen;
}

ATTR_INLINE ATTR_UINT UnpackOct21NormalIndexFromWords(
    ATTR_UINT w0,
    ATTR_UINT w1,
    ATTR_UINT bitShift)
{
    ATTR_UINT raw = (bitShift == 0u) ? w0 : ((w0 >> bitShift) | (w1 << (32u - bitShift)));
    return raw & ATTR_OCT21_INDEX_MASK;
}

// Singularity-free orthonormal basis from unit normal N (Duff et al., 2017).
// Uses (nz >= 0.0f) rather than copysign so +0.0f and -0.0f behave identically on CPU and GPU.
ATTR_INLINE void BuildOrthonormalBasisDuffCore(
    float nx, float ny, float nz,
    ATTR_OUT(float) outB1x, ATTR_OUT(float) outB1y, ATTR_OUT(float) outB1z,
    ATTR_OUT(float) outB2x, ATTR_OUT(float) outB2y, ATTR_OUT(float) outB2z)
{
    float s = (nz >= 0.0f) ? 1.0f : -1.0f;
    float a = -1.0f / (s + nz);
    float b = nx * ny * a;
    outB1x = 1.0f + s * nx * nx * a;
    outB1y = s * b;
    outB1z = -s * nx;
    outB2x = b;
    outB2y = s + ny * ny * a;
    outB2z = -ny;
}

ATTR_INLINE void DecodeNormalTangent32Core(
    ATTR_UINT packed,
    ATTR_OUT(float) outNx, ATTR_OUT(float) outNy, ATTR_OUT(float) outNz,
    ATTR_OUT(float) outTx, ATTR_OUT(float) outTy, ATTR_OUT(float) outTz, ATTR_OUT(float) outTw)
{
    ATTR_UINT normIndex = packed & ATTR_OCT21_INDEX_MASK;
    ATTR_UINT angleBits = (packed >> ATTR_TANGENT_ANGLE_SHIFT) & ATTR_TANGENT_ANGLE_MASK;
    float signVal = ((packed & (1u << ATTR_TANGENT_SIGN_SHIFT)) != 0u) ? -1.0f : 1.0f;

    DecodeOct21NormalCore(normIndex, outNx, outNy, outNz);

    float b1x, b1y, b1z;
    float b2x, b2y, b2z;
    BuildOrthonormalBasisDuffCore(outNx, outNy, outNz, b1x, b1y, b1z, b2x, b2y, b2z);

    float angle = ATTR_FLOAT(angleBits) * (ATTR_TWO_PI / ATTR_FLOAT(ATTR_TANGENT_ANGLE_COUNT));
    float s;
    float c;
    ATTR_SINCOS(angle, s, c);

    outTx = b1x * c + b2x * s;
    outTy = b1y * c + b2y * s;
    outTz = b1z * c + b2z * s;
    outTw = signVal;
}

ATTR_INLINE ATTR_UINT GetCompressedUvBlockAlignedBytes(
    ATTR_UINT vertexCount,
    ATTR_UINT strideBits)
{
    ATTR_UINT bitstreamBytes = (vertexCount * strideBits + 7u) >> 3u;
    return ATTR_UV_HEADER_BYTES + ((bitstreamBytes + 3u) & ~3u);
}

ATTR_INLINE void DecodeCompressedUvHeaderWords(
    ATTR_UINT h0,
    ATTR_UINT h1,
    ATTR_OUT(ATTR_INT) outAnchorU,
    ATTR_OUT(ATTR_INT) outAnchorV,
    ATTR_OUT(ATTR_UINT) outBitsU,
    ATTR_OUT(ATTR_UINT) outBitsV,
    ATTR_OUT(ATTR_UINT) outStrideBits,
    ATTR_OUT(float) outScale)
{
    ATTR_UINT exp6 = (h0 & ATTR_UV_EXP_PART_MASK) | ((h1 & ATTR_UV_EXP_PART_MASK) << 3u);
    outScale      = ATTR_ASFLOAT_BITS((exp6 + ATTR_UV_FLOAT_EXP_BIAS) << 23u);
    outAnchorU    = ATTR_ASINT(h0) >> ATTR_UV_ANCHOR_SHIFT;
    outAnchorV    = ATTR_ASINT(h1) >> ATTR_UV_ANCHOR_SHIFT;
    outBitsU      = (h0 >> ATTR_UV_BITS_SHIFT) & ATTR_UV_BITS_MASK;
    outBitsV      = (h1 >> ATTR_UV_BITS_SHIFT) & ATTR_UV_BITS_MASK;
    outStrideBits = outBitsU + outBitsV;
}

ATTR_INLINE void UnpackCompressedUvDeltasFromWords(
    ATTR_UINT w0,
    ATTR_UINT w1,
    ATTR_UINT w2,
    ATTR_UINT bitShift,
    ATTR_UINT bitsU,
    ATTR_UINT bitsV,
    ATTR_OUT(ATTR_UINT) outDu,
    ATTR_OUT(ATTR_UINT) outDv)
{
    ATTR_UINT lo = (bitShift == 0u) ? w0 : ((w0 >> bitShift) | (w1 << (32u - bitShift)));
    ATTR_UINT hi = (bitShift == 0u) ? w1 : ((w1 >> bitShift) | (w2 << (32u - bitShift)));

    outDu = lo & ((1u << bitsU) - 1u);
    ATTR_UINT vMask = (1u << bitsV) - 1u;
    outDv = (bitsU == 0u)
        ? (lo & vMask)
        : (((lo >> bitsU) | (hi << (32u - bitsU))) & vMask);
}

#ifdef __cplusplus
// -----------------------------------------------------------------------------
// C++ Public Constants, Offline Encoders & Buffer-Backed Decoders
// -----------------------------------------------------------------------------

    constexpr uint32_t kOct21GridDim = ATTR_OCT21_GRID_DIM;
    constexpr int32_t  kOct21HalfDim = ATTR_OCT21_HALF_DIM;
    constexpr uint32_t kOct21MaxIndex = ATTR_OCT21_MAX_INDEX;
    constexpr uint32_t kOct21BitWidth = ATTR_OCT21_BIT_WIDTH;
    constexpr uint32_t kOct21IndexMask = ATTR_OCT21_INDEX_MASK;
    constexpr uint32_t kOct21StreamTailPaddingBytes = ATTR_OCT21_STREAM_TAIL_PAD_BYTES;

    constexpr uint32_t kTangentAngleBits = ATTR_TANGENT_ANGLE_BITS;
    constexpr uint32_t kTangentAngleCount = ATTR_TANGENT_ANGLE_COUNT;
    constexpr uint32_t kTangentAngleMask = ATTR_TANGENT_ANGLE_MASK;
    constexpr uint32_t kTangentAngleShift = ATTR_TANGENT_ANGLE_SHIFT;
    constexpr uint32_t kTangentSignShift = ATTR_TANGENT_SIGN_SHIFT;

    constexpr float    kAttributeTwoPi = ATTR_TWO_PI;

    constexpr uint32_t kCompressedUvHeaderBytes = ATTR_UV_HEADER_BYTES;
    constexpr uint32_t kCompressedUvTailPaddingBytes = ATTR_UV_TAIL_PAD_BYTES;
    constexpr uint32_t kAttributeSectionTailPaddingBytes = ATTR_SECTION_TAIL_PAD_BYTES;
    constexpr int32_t  kCompressedUvMinExponent = ATTR_UV_MIN_EXPONENT;
    constexpr int32_t  kCompressedUvMaxExponent = ATTR_UV_MAX_EXPONENT;
    constexpr int32_t  kCompressedUvExponentBias = ATTR_UV_EXPONENT_BIAS;
    constexpr int32_t  kCompressedUvDefaultMinExponent = ATTR_UV_DEFAULT_MIN_EXPONENT;
    constexpr int32_t  kCompressedUvAnchorMin = ATTR_UV_ANCHOR_MIN;
    constexpr int32_t  kCompressedUvAnchorMax = ATTR_UV_ANCHOR_MAX;
    constexpr uint32_t kCompressedUvMaxOffsetBits = ATTR_UV_MAX_OFFSET_BITS;
    constexpr uint32_t kCompressedUvMaxOffset = ATTR_UV_MAX_OFFSET;
    constexpr uint32_t kCompressedUvMaxVertices = ATTR_UV_MAX_VERTICES;

    inline void DecodeOct21Normal(uint32_t normIndex, float outNormal[3])
    {
        DecodeOct21NormalCore(normIndex, outNormal[0], outNormal[1], outNormal[2]);
    }

    inline uint32_t EncodeOct21Normal(const float normal[3])
    {
        float nx = std::isfinite(normal[0]) ? normal[0] : 0.0f;
        float ny = std::isfinite(normal[1]) ? normal[1] : 0.0f;
        float nz = std::isfinite(normal[2]) ? normal[2] : 0.0f;

        const float lenSq = nx * nx + ny * ny + nz * nz;
        if (lenSq <= 1e-20f)
        {
            nx = 0.0f;
            ny = 0.0f;
            nz = 1.0f;
        }
        else
        {
            const float invLen = 1.0f / std::sqrt(lenSq);
            nx *= invLen;
            ny *= invLen;
            nz *= invLen;
        }

        const float l1 = std::fabs(nx) + std::fabs(ny) + std::fabs(nz);
        float ox = nx / l1;
        float oy = ny / l1;
        if (nz < 0.0f)
        {
            const float foldedX = (1.0f - std::fabs(oy)) * (ox >= 0.0f ? 1.0f : -1.0f);
            const float foldedY = (1.0f - std::fabs(ox)) * (oy >= 0.0f ? 1.0f : -1.0f);
            ox = foldedX;
            oy = foldedY;
        }

        const float maxCoord = static_cast<float>(kOct21GridDim - 1u);
        const float fx = (ox * 0.5f + 0.5f) * maxCoord;
        const float fy = (oy * 0.5f + 0.5f) * maxCoord;

        int32_t bx = static_cast<int32_t>(std::floor(fx));
        int32_t by = static_cast<int32_t>(std::floor(fy));
        const int32_t maxBase = static_cast<int32_t>(kOct21GridDim) - 2;
        if (bx < 0) bx = 0;
        if (bx > maxBase) bx = maxBase;
        if (by < 0) by = 0;
        if (by > maxBase) by = maxBase;

        // Evaluate the 4 enclosing octahedral grid corners and select the highest dot product.
        float bestDot = -2.0f;
        uint32_t bestIndex = static_cast<uint32_t>(kOct21HalfDim) * kOct21GridDim
            + static_cast<uint32_t>(kOct21HalfDim);

        for (int32_t dy = 0; dy <= 1; ++dy)
        {
            for (int32_t dx = 0; dx <= 1; ++dx)
            {
                const uint32_t candidate =
                    static_cast<uint32_t>(by + dy) * kOct21GridDim + static_cast<uint32_t>(bx + dx);
                float decoded[3];
                DecodeOct21Normal(candidate, decoded);
                const float d = decoded[0] * nx + decoded[1] * ny + decoded[2] * nz;
                if (d > bestDot)
                {
                    bestDot = d;
                    bestIndex = candidate;
                }
            }
        }

        return bestIndex;
    }

    inline size_t GetOct21NormalStreamByteSize(uint32_t vertexCount)
    {
        return (static_cast<size_t>(vertexCount) * static_cast<size_t>(kOct21BitWidth) + 7u) / 8u;
    }

    inline uint32_t GetOct21NormalStreamAlignedBytes(uint32_t vertexCount)
    {
        const uint32_t rawBytes = static_cast<uint32_t>(GetOct21NormalStreamByteSize(vertexCount));
        return (rawBytes + 3u) & ~3u;
    }

    inline bool EncodeOct21NormalStream(
        const float* const* vertexNormals,
        uint32_t vertexCount,
        std::vector<uint8_t>& outStream)
    {
        if (vertexCount == 0u || vertexCount > kCompressedUvMaxVertices)
            return false;

        const size_t expectedBytes = GetOct21NormalStreamByteSize(vertexCount);
        outStream.clear();
        outStream.reserve(expectedBytes);

        uint64_t acc = 0ull;
        int accBits = 0;
        for (uint32_t j = 0; j < vertexCount; ++j)
        {
            const uint32_t normIndex = EncodeOct21Normal(vertexNormals[j]);
            acc |= static_cast<uint64_t>(normIndex) << accBits;
            accBits += static_cast<int>(kOct21BitWidth);

            while (accBits >= 8)
            {
                outStream.push_back(static_cast<uint8_t>(acc & 0xFFu));
                acc >>= 8u;
                accBits -= 8;
            }
        }

        if (accBits > 0)
            outStream.push_back(static_cast<uint8_t>(acc & 0xFFu));

        assert(outStream.size() == expectedBytes);
        return true;
    }

    inline uint32_t UnpackOct21NormalIndexFromStream(
        const uint8_t* stream,
        size_t streamByteSize,
        uint32_t localVertexID)
    {
        const uint32_t bitOffset = localVertexID * kOct21BitWidth;
        const size_t wordByte = (static_cast<size_t>(bitOffset) >> 5u) << 2u;
        const uint32_t s = bitOffset & 31u;

        uint32_t w[2] = { 0u, 0u };
        if (wordByte < streamByteSize)
            std::memcpy(w, stream + wordByte, (std::min)(static_cast<size_t>(8u), streamByteSize - wordByte));

        return UnpackOct21NormalIndexFromWords(w[0], w[1], s);
    }

    inline void DecodeOct21NormalFromStream(
        const uint8_t* stream,
        size_t streamByteSize,
        uint32_t localVertexID,
        float outNormal[3])
    {
        const uint32_t normIndex = UnpackOct21NormalIndexFromStream(stream, streamByteSize, localVertexID);
        DecodeOct21Normal(normIndex, outNormal);
    }

    inline void BuildOrthonormalBasisDuff(const float n[3], float outB1[3], float outB2[3])
    {
        BuildOrthonormalBasisDuffCore(
            n[0], n[1], n[2],
            outB1[0], outB1[1], outB1[2],
            outB2[0], outB2[1], outB2[2]);
    }

    inline uint32_t EncodeNormalTangent32(const float normal[3], const float tangent[4])
    {
        const uint32_t normIndex = EncodeOct21Normal(normal);

        // Always construct the reference basis from the decoded quantized normal so decoder
        // reconstruction aligns with the exact tangent plane used during encoding.
        float nq[3];
        DecodeOct21Normal(normIndex, nq);

        float b1[3], b2[3];
        BuildOrthonormalBasisDuff(nq, b1, b2);

        const float tx = std::isfinite(tangent[0]) ? tangent[0] : 0.0f;
        const float ty = std::isfinite(tangent[1]) ? tangent[1] : 0.0f;
        const float tz = std::isfinite(tangent[2]) ? tangent[2] : 0.0f;

        const float x = tx * b1[0] + ty * b1[1] + tz * b1[2];
        const float y = tx * b2[0] + ty * b2[1] + tz * b2[2];

        uint32_t angleBits = 0u;
        if (x * x + y * y > 1e-12f)
        {
            float angle = std::atan2(y, x);
            if (angle < 0.0f)
                angle += kAttributeTwoPi;
            const float scaled = angle * (static_cast<float>(kTangentAngleCount) / kAttributeTwoPi);
            angleBits = static_cast<uint32_t>(std::floor(scaled + 0.5f)) & kTangentAngleMask;
        }

        const uint32_t signBit = (std::isfinite(tangent[3]) && tangent[3] < 0.0f) ? 1u : 0u;
        return normIndex | (angleBits << kTangentAngleShift) | (signBit << kTangentSignShift);
    }

    inline void DecodeNormalTangent32(uint32_t packed, float outNormal[3], float outTangent[4])
    {
        DecodeNormalTangent32Core(
            packed,
            outNormal[0], outNormal[1], outNormal[2],
            outTangent[0], outTangent[1], outTangent[2], outTangent[3]);
    }

    struct CompressedUvHeaderCPU
    {
        int32_t  anchor[2] = { 0, 0 };
        uint32_t bits[2] = { 0u, 0u };
        int32_t  exponent = 0;
        uint32_t strideBits = 0u;
        float    scale = 1.0f;
    };

    inline size_t GetCompressedUvBitstreamByteSize(uint32_t vertexCount, uint32_t strideBits)
    {
        return (static_cast<size_t>(vertexCount) * static_cast<size_t>(strideBits) + 7u) / 8u;
    }

    inline size_t GetCompressedUvBlockByteSize(uint32_t vertexCount, uint32_t strideBits)
    {
        return kCompressedUvHeaderBytes + GetCompressedUvBitstreamByteSize(vertexCount, strideBits);
    }

    inline CompressedUvHeaderCPU ParseCompressedUvHeader(const uint8_t* block)
    {
        uint32_t h[2] = { 0u, 0u };
        std::memcpy(h, block, kCompressedUvHeaderBytes);

        CompressedUvHeaderCPU hdr;
        DecodeCompressedUvHeaderWords(
            h[0], h[1],
            hdr.anchor[0], hdr.anchor[1],
            hdr.bits[0], hdr.bits[1],
            hdr.strideBits, hdr.scale);
        const uint32_t exp6 = (h[0] & ATTR_UV_EXP_PART_MASK) | ((h[1] & ATTR_UV_EXP_PART_MASK) << 3u);
        hdr.exponent = static_cast<int32_t>(exp6) - kCompressedUvExponentBias;
        return hdr;
    }

    inline bool ValidateCompressedUvHeader(const uint8_t* block)
    {
        uint32_t h[2] = { 0u, 0u };
        std::memcpy(h, block, kCompressedUvHeaderBytes);

        const uint32_t uBits = (h[0] >> ATTR_UV_BITS_SHIFT) & ATTR_UV_BITS_MASK;
        const uint32_t vBits = (h[1] >> ATTR_UV_BITS_SHIFT) & ATTR_UV_BITS_MASK;
        return uBits <= kCompressedUvMaxOffsetBits && vBits <= kCompressedUvMaxOffsetBits;
    }

    inline int32_t ComputeUvClusterExponent(
        const float* const* vertexUvs,
        uint32_t vertexCount,
        int32_t minExponent = kCompressedUvDefaultMinExponent)
    {
        int32_t exponent = minExponent;
        if (exponent < kCompressedUvMinExponent) exponent = kCompressedUvMinExponent;
        if (exponent > kCompressedUvMaxExponent) exponent = kCompressedUvMaxExponent;

        while (exponent < kCompressedUvMaxExponent)
        {
            const double scale = std::ldexp(1.0, exponent);
            const double maxAbsVal = static_cast<double>(kCompressedUvAnchorMax) * scale;
            bool allFit = true;

            for (uint32_t j = 0; j < vertexCount; ++j)
            {
                const float* uv = vertexUvs[j];
                for (int k = 0; k < 2; ++k)
                {
                    const double v = std::isfinite(uv[k]) ? static_cast<double>(uv[k]) : 0.0;
                    if (std::fabs(v) > maxAbsVal + 0.5 * scale)
                    {
                        allFit = false;
                        break;
                    }
                    const long long q = std::llround(v / scale);
                    if (q < kCompressedUvAnchorMin || q > kCompressedUvAnchorMax)
                    {
                        allFit = false;
                        break;
                    }
                }
                if (!allFit)
                    break;
            }

            if (allFit)
                break;

            ++exponent;
        }

        return exponent;
    }

    inline bool EncodeCompressedUv(
        const float* const* vertexUvs,
        uint32_t vertexCount,
        int32_t exponent,
        std::vector<uint8_t>& outBlock,
        CompressedUvHeaderCPU* outHeader = nullptr)
    {
        if (vertexCount == 0u || vertexCount > kCompressedUvMaxVertices)
            return false;
        if (exponent < kCompressedUvMinExponent || exponent > kCompressedUvMaxExponent)
            return false;

        const double scaleD = std::ldexp(1.0, exponent);
        const float scale = static_cast<float>(scaleD);
        const double maxAbsVal = static_cast<double>(kCompressedUvAnchorMax) * scaleD;

        int32_t quantized[kCompressedUvMaxVertices][2];
        int32_t anchor[2] = {
            (std::numeric_limits<int32_t>::max)(),
            (std::numeric_limits<int32_t>::max)()
        };

        for (uint32_t j = 0; j < vertexCount; ++j)
        {
            const float* uv = vertexUvs[j];
            for (int k = 0; k < 2; ++k)
            {
                const double v = std::isfinite(uv[k]) ? static_cast<double>(uv[k]) : 0.0;
                if (std::fabs(v) > maxAbsVal + 0.5 * scaleD)
                    return false;

                const long long q = std::llround(v / scaleD);
                if (q < kCompressedUvAnchorMin || q > kCompressedUvAnchorMax)
                    return false;

                quantized[j][k] = static_cast<int32_t>(q);
                if (quantized[j][k] < anchor[k])
                    anchor[k] = quantized[j][k];
            }
        }

        uint32_t maxDelta[2] = { 0u, 0u };
        for (uint32_t j = 0; j < vertexCount; ++j)
        {
            for (int k = 0; k < 2; ++k)
            {
                const int64_t diff = static_cast<int64_t>(quantized[j][k]) - static_cast<int64_t>(anchor[k]);
                if (diff < 0 || diff > static_cast<int64_t>(kCompressedUvMaxOffset))
                    return false;

                const uint32_t delta = static_cast<uint32_t>(diff);
                if (delta > maxDelta[k])
                    maxDelta[k] = delta;
            }
        }

        uint32_t bits[2] = { 0u, 0u };
        for (int k = 0; k < 2; ++k)
        {
            uint32_t d = maxDelta[k];
            while (d > 0u)
            {
                d >>= 1u;
                ++bits[k];
            }
        }

        const uint32_t strideBits = bits[0] + bits[1];
        const size_t expectedBytes = GetCompressedUvBlockByteSize(vertexCount, strideBits);

        outBlock.clear();
        outBlock.reserve(expectedBytes);

        const uint32_t exp6 = static_cast<uint32_t>(exponent + kCompressedUvExponentBias);
        const uint32_t headerWords[2] = {
            (static_cast<uint32_t>(anchor[0]) << ATTR_UV_ANCHOR_SHIFT)
                | (bits[0] << ATTR_UV_BITS_SHIFT)
                | (exp6 & ATTR_UV_EXP_PART_MASK),
            (static_cast<uint32_t>(anchor[1]) << ATTR_UV_ANCHOR_SHIFT)
                | (bits[1] << ATTR_UV_BITS_SHIFT)
                | ((exp6 >> 3u) & ATTR_UV_EXP_PART_MASK),
        };

        for (uint32_t word : headerWords)
        {
            outBlock.push_back(static_cast<uint8_t>((word >> 0u) & 0xFFu));
            outBlock.push_back(static_cast<uint8_t>((word >> 8u) & 0xFFu));
            outBlock.push_back(static_cast<uint8_t>((word >> 16u) & 0xFFu));
            outBlock.push_back(static_cast<uint8_t>((word >> 24u) & 0xFFu));
        }

        if (strideBits > 0u)
        {
            uint64_t acc = 0ull;
            int accBits = 0;
            for (uint32_t j = 0; j < vertexCount; ++j)
            {
                for (int k = 0; k < 2; ++k)
                {
                    if (bits[k] == 0u)
                        continue;
                    const uint32_t delta = static_cast<uint32_t>(quantized[j][k] - anchor[k]);
                    acc |= static_cast<uint64_t>(delta) << accBits;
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
        }

        assert(outBlock.size() == expectedBytes);

        if (outHeader != nullptr)
        {
            outHeader->anchor[0] = anchor[0];
            outHeader->anchor[1] = anchor[1];
            outHeader->bits[0] = bits[0];
            outHeader->bits[1] = bits[1];
            outHeader->exponent = exponent;
            outHeader->strideBits = strideBits;
            outHeader->scale = scale;
        }

        return true;
    }

    inline bool EncodeCompressedUv(
        const float* uvs,
        size_t uvStrideBytes,
        uint32_t vertexCount,
        int32_t exponent,
        std::vector<uint8_t>& outBlock,
        CompressedUvHeaderCPU* outHeader = nullptr)
    {
        if (vertexCount == 0u || vertexCount > kCompressedUvMaxVertices)
            return false;

        const float* ptrs[kCompressedUvMaxVertices];
        const uint8_t* base = reinterpret_cast<const uint8_t*>(uvs);
        for (uint32_t j = 0; j < vertexCount; ++j)
            ptrs[j] = reinterpret_cast<const float*>(base + static_cast<size_t>(j) * uvStrideBytes);

        return EncodeCompressedUv(ptrs, vertexCount, exponent, outBlock, outHeader);
    }

    inline void DecodeCompressedUv(
        const uint8_t* block,
        size_t blockByteSize,
        const CompressedUvHeaderCPU& hdr,
        uint32_t localVertexID,
        float outUv[2])
    {
        if (hdr.strideBits == 0u)
        {
            outUv[0] = static_cast<float>(hdr.anchor[0]) * hdr.scale;
            outUv[1] = static_cast<float>(hdr.anchor[1]) * hdr.scale;
            return;
        }

        const uint32_t bitOffset = localVertexID * hdr.strideBits;
        const size_t wordByte = kCompressedUvHeaderBytes + ((static_cast<size_t>(bitOffset) >> 5u) << 2u);
        const uint32_t s = bitOffset & 31u;

        uint32_t w[3] = { 0u, 0u, 0u };
        if (wordByte < blockByteSize)
            std::memcpy(w, block + wordByte, (std::min)(static_cast<size_t>(12u), blockByteSize - wordByte));

        uint32_t du = 0u;
        uint32_t dv = 0u;
        UnpackCompressedUvDeltasFromWords(w[0], w[1], w[2], s, hdr.bits[0], hdr.bits[1], du, dv);

        outUv[0] = static_cast<float>(hdr.anchor[0] + static_cast<int32_t>(du)) * hdr.scale;
        outUv[1] = static_cast<float>(hdr.anchor[1] + static_cast<int32_t>(dv)) * hdr.scale;
    }
} // namespace Renderer
#else
// -----------------------------------------------------------------------------
// Slang GPU ByteAddressBuffer Wrappers (delegating to shared core functions)
// -----------------------------------------------------------------------------

float3 DecodeOct21Normal(uint normIndex)
{
    float nx, ny, nz;
    DecodeOct21NormalCore(normIndex, nx, ny, nz);
    return float3(nx, ny, nz);
}

// Requires >= 4 bytes of tail padding after the last cluster's normal stream for safe Load2.
uint UnpackOct21NormalIndexFromStream(
    ByteAddressBuffer buf,
    uint streamByteOffset,
    uint localVertexID)
{
    uint bitOffset = localVertexID * ATTR_OCT21_BIT_WIDTH;
    uint wordByte  = streamByteOffset + ((bitOffset >> 5u) << 2u);
    uint s         = bitOffset & 31u;

    uint2 w = buf.Load2(wordByte);
    return UnpackOct21NormalIndexFromWords(w.x, w.y, s);
}

float3 DecodeOct21NormalFromStream(
    ByteAddressBuffer buf,
    uint streamByteOffset,
    uint localVertexID)
{
    uint normIndex = UnpackOct21NormalIndexFromStream(buf, streamByteOffset, localVertexID);
    return DecodeOct21Normal(normIndex);
}

void BuildOrthonormalBasisDuff(float3 n, out float3 b1, out float3 b2)
{
    float b1x, b1y, b1z;
    float b2x, b2y, b2z;
    BuildOrthonormalBasisDuffCore(n.x, n.y, n.z, b1x, b1y, b1z, b2x, b2y, b2z);
    b1 = float3(b1x, b1y, b1z);
    b2 = float3(b2x, b2y, b2z);
}

void DecodeNormalTangent32(uint packed, out float3 outNormal, out float4 outTangent)
{
    float nx, ny, nz;
    float tx, ty, tz, tw;
    DecodeNormalTangent32Core(packed, nx, ny, nz, tx, ty, tz, tw);
    outNormal  = float3(nx, ny, nz);
    outTangent = float4(tx, ty, tz, tw);
}

struct CompressedUvHeader
{
    int2  anchor;      // Signed 24-bit integer anchor per axis [-8388608, 8388607]
    uint2 bits;        // Unsigned offset bit width per axis [0, 24]
    uint  strideBits;  // bits.x + bits.y in [0, 48]
    float scale;       // Exact power-of-two scale (2^exponent)
};

CompressedUvHeader MakeEmptyCompressedUvHeader()
{
    CompressedUvHeader hdr;
    hdr.anchor     = int2(0, 0);
    hdr.bits       = uint2(0u, 0u);
    hdr.strideBits = 0u;
    hdr.scale      = 1.0f;
    return hdr;
}

// Load an 8-byte 4-byte-aligned compressed UV header.
CompressedUvHeader LoadCompressedUvHeader(ByteAddressBuffer buf, uint uvByteOffset)
{
    uint2 h = buf.Load2(uvByteOffset);

    CompressedUvHeader hdr;
    int anchorU, anchorV;
    uint bitsU, bitsV;
    DecodeCompressedUvHeaderWords(
        h.x, h.y,
        anchorU, anchorV,
        bitsU, bitsV,
        hdr.strideBits, hdr.scale);
    hdr.anchor = int2(anchorU, anchorV);
    hdr.bits   = uint2(bitsU, bitsV);
    return hdr;
}

// Decode a single vertex UV from a compressed UV block.
// Requires >= 8 bytes of readable memory following the UV block when strideBits > 0.
float2 DecodeCompressedUv(
    ByteAddressBuffer buf,
    uint uvByteOffset,
    CompressedUvHeader hdr,
    uint localVertexID)
{
    if (hdr.strideBits == 0u)
        return float2(hdr.anchor) * hdr.scale;

    uint bitOffset = localVertexID * hdr.strideBits;
    uint wordByte  = uvByteOffset + ATTR_UV_HEADER_BYTES + ((bitOffset >> 5u) << 2u);
    uint s         = bitOffset & 31u;

    // Worst case (s = 31, strideBits = 48) spans 79 bits across 3 uint32 words.
    uint3 w = buf.Load3(wordByte);
    uint du, dv;
    UnpackCompressedUvDeltasFromWords(w.x, w.y, w.z, s, hdr.bits.x, hdr.bits.y, du, dv);

    return float2(hdr.anchor + int2(du, dv)) * hdr.scale;
}
#endif

// Clean up local portability macros.
#undef ATTR_INLINE
#undef ATTR_UINT
#undef ATTR_INT
#undef ATTR_OUT
#undef ATTR_ASINT
#undef ATTR_FLOAT
#undef ATTR_FABS
#undef ATTR_RSQRT
#undef ATTR_ASFLOAT_BITS
#undef ATTR_SINCOS

#endif // NYX_ATTRIBUTE_CODEC_H
