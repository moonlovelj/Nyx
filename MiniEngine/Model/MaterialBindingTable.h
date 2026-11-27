#pragma once

#include "ModelLoader.h"
#include "ConstantBuffers.h"
#include "MaterialBindingShared.h"

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace Renderer
{
    struct MaterialDescriptorLookup
    {
        std::function<uint32_t(uint32_t textureId)> ResolveTextureDescriptor;
        std::function<uint32_t(uint32_t usage)> ResolveDefaultTextureDescriptor;
        std::function<uint32_t(uint16_t addressU, uint16_t addressV)> ResolveSamplerDescriptor;
    };

    // Initializes a serialized MaterialTextureBindingData with identity UV transform.
    MaterialTextureBindingData MakeMaterialTextureBindingData(
        uint32_t usage,
        uint32_t textureId,
        uint16_t addressU,
        uint16_t addressV,
        uint32_t uvSet = 0u,
        uint32_t flags = MATERIAL_BINDING_FLAG_NONE);

    // Initializes a runtime MaterialTextureBinding with identity UV transform and invalid VT indices.
    MaterialTextureBinding MakeMaterialTextureBinding(
        uint32_t usage,
        uint32_t textureDescriptorIndex,
        uint32_t samplerDescriptorIndex,
        uint32_t uvSet = 0u,
        uint32_t textureId = MATERIAL_INVALID_TEXTURE_ID,
        uint32_t flags = MATERIAL_BINDING_FLAG_NONE);

    // Sets a glTF KHR_texture_transform (offset, scale, rotation in radians) on a serialized binding.
    void SetMaterialBindingUvTransform(
        MaterialTextureBindingData& binding,
        float offsetX,
        float offsetY,
        float scaleX,
        float scaleY,
        float rotationRadians = 0.0f);

    // Resolves serialized .mini MaterialTextureBindingData records into runtime GPU MaterialTextureBinding entries.
    // Initializes FeedbackDescriptorIndex and MinMipDescriptorIndex to MATERIAL_INVALID_DESCRIPTOR_INDEX.
    bool ResolveMaterialTextureBindings(
        std::span<const MaterialTextureBindingData> srcBindings,
        const MaterialDescriptorLookup& lookup,
        std::vector<MaterialTextureBinding>& outBindings,
        std::string* outError = nullptr);
} // namespace Renderer
