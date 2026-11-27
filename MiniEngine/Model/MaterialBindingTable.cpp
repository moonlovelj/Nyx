#include "MaterialBindingTable.h"

#include <cmath>
#include <cstring>

namespace Renderer
{
    namespace
    {
        bool IsIdentityUvMatrix(float m00, float m01, float m10, float m11, float offsetX, float offsetY)
        {
            return m00 == 1.0f && m01 == 0.0f &&
                m10 == 0.0f && m11 == 1.0f &&
                offsetX == 0.0f && offsetY == 0.0f;
        }
    } // namespace

    MaterialTextureBindingData MakeMaterialTextureBindingData(
        uint32_t usage,
        uint32_t textureId,
        uint16_t addressU,
        uint16_t addressV,
        uint32_t uvSet,
        uint32_t flags)
    {
        MaterialTextureBindingData binding = {};
        binding.Usage = usage;
        binding.TextureId = textureId;
        binding.AddressU = addressU;
        binding.AddressV = addressV;
        binding.UvSet = uvSet;
        binding.Flags = flags & ~MATERIAL_BINDING_FLAG_HAS_UV_TRANSFORM;
        binding.UvTransform0[0] = 1.0f;
        binding.UvTransform0[1] = 0.0f;
        binding.UvTransform0[2] = 0.0f;
        binding.UvTransform0[3] = 1.0f;
        binding.UvOffsetAndReserved[0] = 0.0f;
        binding.UvOffsetAndReserved[1] = 0.0f;
        binding.UvOffsetAndReserved[2] = 0.0f;
        binding.UvOffsetAndReserved[3] = 0.0f;
        return binding;
    }

    MaterialTextureBinding MakeMaterialTextureBinding(
        uint32_t usage,
        uint32_t textureDescriptorIndex,
        uint32_t samplerDescriptorIndex,
        uint32_t uvSet,
        uint32_t textureId,
        uint32_t flags)
    {
        MaterialTextureBinding binding = {};
        binding.Usage = usage;
        binding.TextureDescriptorIndex = textureDescriptorIndex;
        binding.SamplerDescriptorIndex = samplerDescriptorIndex;
        binding.FeedbackDescriptorIndex = MATERIAL_INVALID_DESCRIPTOR_INDEX;
        binding.MinMipDescriptorIndex = MATERIAL_INVALID_DESCRIPTOR_INDEX;
        binding.UvSet = uvSet;
        binding.Flags = flags & ~MATERIAL_BINDING_FLAG_HAS_UV_TRANSFORM;
        binding.TextureId = textureId;
        binding.UvTransform0[0] = 1.0f;
        binding.UvTransform0[1] = 0.0f;
        binding.UvTransform0[2] = 0.0f;
        binding.UvTransform0[3] = 1.0f;
        binding.UvOffsetAndReserved[0] = 0.0f;
        binding.UvOffsetAndReserved[1] = 0.0f;
        binding.UvOffsetAndReserved[2] = 0.0f;
        binding.UvOffsetAndReserved[3] = 0.0f;
        return binding;
    }

    void SetMaterialBindingUvTransform(
        MaterialTextureBindingData& binding,
        float offsetX,
        float offsetY,
        float scaleX,
        float scaleY,
        float rotationRadians)
    {
        const float c = std::cos(rotationRadians);
        const float s = std::sin(rotationRadians);
        // glTF KHR_texture_transform: T * R * S in UV space (+V down).
        const float m00 = c * scaleX;
        const float m01 = s * scaleY;
        const float m10 = -s * scaleX;
        const float m11 = c * scaleY;

        binding.UvTransform0[0] = m00;
        binding.UvTransform0[1] = m01;
        binding.UvTransform0[2] = m10;
        binding.UvTransform0[3] = m11;
        binding.UvOffsetAndReserved[0] = offsetX;
        binding.UvOffsetAndReserved[1] = offsetY;
        binding.UvOffsetAndReserved[2] = 0.0f;
        binding.UvOffsetAndReserved[3] = 0.0f;

        if (IsIdentityUvMatrix(m00, m01, m10, m11, offsetX, offsetY))
            binding.Flags &= ~MATERIAL_BINDING_FLAG_HAS_UV_TRANSFORM;
        else
            binding.Flags |= MATERIAL_BINDING_FLAG_HAS_UV_TRANSFORM;
    }

    bool ResolveMaterialTextureBindings(
        std::span<const MaterialTextureBindingData> srcBindings,
        const MaterialDescriptorLookup& lookup,
        std::vector<MaterialTextureBinding>& outBindings,
        std::string* outError)
    {
        if (!lookup.ResolveTextureDescriptor || !lookup.ResolveDefaultTextureDescriptor || !lookup.ResolveSamplerDescriptor)
        {
            if (outError != nullptr)
                *outError = "MaterialDescriptorLookup callbacks must all be provided.";
            return false;
        }

        outBindings.clear();
        outBindings.reserve(srcBindings.size());

        for (const MaterialTextureBindingData& src : srcBindings)
        {
            const bool hasBoundTexture = (src.TextureId != MATERIAL_INVALID_TEXTURE_ID);
            const uint32_t textureDescriptorIndex = hasBoundTexture
                ? lookup.ResolveTextureDescriptor(src.TextureId)
                : lookup.ResolveDefaultTextureDescriptor(src.Usage);
            const uint32_t samplerDescriptorIndex = lookup.ResolveSamplerDescriptor(src.AddressU, src.AddressV);

            MaterialTextureBinding dst = {};
            dst.Usage = src.Usage;
            dst.TextureDescriptorIndex = textureDescriptorIndex;
            dst.SamplerDescriptorIndex = samplerDescriptorIndex;
            dst.FeedbackDescriptorIndex = MATERIAL_INVALID_DESCRIPTOR_INDEX;
            dst.MinMipDescriptorIndex = MATERIAL_INVALID_DESCRIPTOR_INDEX;
            dst.UvSet = src.UvSet;
            dst.Flags = src.Flags;
            dst.TextureId = src.TextureId;
            std::memcpy(dst.UvTransform0, src.UvTransform0, sizeof(dst.UvTransform0));
            std::memcpy(dst.UvOffsetAndReserved, src.UvOffsetAndReserved, sizeof(dst.UvOffsetAndReserved));
            outBindings.push_back(dst);
        }

        return true;
    }
} // namespace Renderer
