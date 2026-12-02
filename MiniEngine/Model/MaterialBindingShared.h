#pragma once

#ifdef __cplusplus
#include <cstdint>
#endif

// Shared C++/Slang material texture binding table contract.
#define MATERIAL_INVALID_DESCRIPTOR_INDEX 0xFFFFFFFFu
#define MATERIAL_INVALID_TEXTURE_ID       0xFFFFFFFFu

// Material texture usage identifiers.
// Core five slots match glTF::Material::eMaterialTexture order [0..4].
#define MATERIAL_TEXTURE_USAGE_BASE_COLOR          0u
#define MATERIAL_TEXTURE_USAGE_METALLIC_ROUGHNESS  1u
#define MATERIAL_TEXTURE_USAGE_OCCLUSION           2u
#define MATERIAL_TEXTURE_USAGE_EMISSIVE            3u
#define MATERIAL_TEXTURE_USAGE_NORMAL              4u
#define MATERIAL_TEXTURE_USAGE_SPECULAR            5u
#define MATERIAL_TEXTURE_USAGE_SPECULAR_COLOR      6u
#define MATERIAL_TEXTURE_USAGE_CLEARCOAT           7u
#define MATERIAL_TEXTURE_USAGE_CLEARCOAT_ROUGHNESS 8u
#define MATERIAL_TEXTURE_USAGE_CLEARCOAT_NORMAL    9u
#define MATERIAL_TEXTURE_USAGE_TRANSMISSION        10u
#define MATERIAL_TEXTURE_USAGE_CORE_COUNT          5u

// Per-binding flags.
#define MATERIAL_BINDING_FLAG_NONE                 0u
#define MATERIAL_BINDING_FLAG_HAS_UV_TRANSFORM     0x1u
#define MATERIAL_BINDING_FLAG_VIRTUAL_TEXTURE      0x2u
#define MATERIAL_BINDING_FLAG_DEFAULT_TEXTURE      0x4u
#define MATERIAL_BINDING_FLAG_CLAMP_U              0x8u
#define MATERIAL_BINDING_FLAG_CLAMP_V              0x10u

// Packed log2(FeedbackMipRegion) stored in MaterialTextureBinding::Flags for VT MinMip lookup.
#define MATERIAL_BINDING_REGION_W_LOG2_SHIFT       8u
#define MATERIAL_BINDING_REGION_H_LOG2_SHIFT       13u
#define MATERIAL_BINDING_REGION_LOG2_MASK          0x1Fu

#ifdef __cplusplus
namespace Renderer
{
#endif

// Fixed 64-byte record stored in the global MaterialTextureBinding StructuredBuffer.
// Each MaterialConstants entry references a contiguous slice [TextureBindingStartIndex, +TextureBindingCount).
struct MaterialTextureBinding
{
#ifdef __cplusplus
    uint32_t Usage;
    uint32_t TextureDescriptorIndex;
    uint32_t SamplerDescriptorIndex;
    uint32_t FeedbackDescriptorIndex; // Reserved UAV descriptor index for sampler feedback (INVALID for non-VT)
    uint32_t MinMipDescriptorIndex;   // Reserved SRV descriptor index for MinMip residency map (INVALID for non-VT)
    uint32_t UvSet;                   // UV channel index (0 = UV0, 1 = UV1, ...)
    uint32_t Flags;                   // MATERIAL_BINDING_FLAG_*
    uint32_t TextureId;               // Scene texture / .nyxvt textureId (INVALID for default textures)
    float UvTransform0[4];            // xy = row0 (m00, m01), zw = row1 (m10, m11); identity = (1, 0, 0, 1)
    float UvOffsetAndReserved[4];     // xy = offset (tx, ty), z = resident mip fallback (VT), w = reserved (0)
#else
    uint Usage;
    uint TextureDescriptorIndex;
    uint SamplerDescriptorIndex;
    uint FeedbackDescriptorIndex;
    uint MinMipDescriptorIndex;
    uint UvSet;
    uint Flags;
    uint TextureId;
    float4 UvTransform0;
    float4 UvOffsetAndReserved;
#endif
};

#ifdef __cplusplus
static_assert(sizeof(MaterialTextureBinding) == 64, "MaterialTextureBinding must be 64 bytes for GPU StructuredBuffer layout");
} // namespace Renderer
#endif
