//
// Copyright (c) Microsoft. All rights reserved.
// This code is licensed under the MIT License (MIT).
// THIS CODE IS PROVIDED *AS IS* WITHOUT WARRANTY OF
// ANY KIND, EITHER EXPRESS OR IMPLIED, INCLUDING ANY
// IMPLIED WARRANTIES OF FITNESS FOR A PARTICULAR
// PURPOSE, MERCHANTABILITY, OR NON-INFRINGEMENT.
//
// Developed by Minigraph
//
// Author(s):  James Stanard
//             Chuck Walbourn (ATG)
//
// This code depends on DirectXTex
//

#include "ModelLoader.h"
#include "MaterialBindingTable.h"
#include "TextureStreaming.h"
#include "GeometryPageLayout.h"
#include "Renderer.h"
#include "Model.h"
#include "glTFLoader.h"
#include "TextureManager.h"
#include "TextureConvert.h"
#include "GraphicsCommon.h"
#include "Util/CommandLineArg.h"
#include "lz4.h"

#include <filesystem>
#include <fstream>
#include <limits>
#include <unordered_map>

using namespace Renderer;
using namespace Graphics;

namespace
{
    std::unordered_map<uint32_t, uint32_t> s_SamplerDescriptorCache;
    std::unordered_map<uint32_t, uint32_t> s_MinMipSamplerDescriptorCache;
    std::unordered_map<uint32_t, uint32_t> s_DefaultTextureDescriptorCache;

    bool IsValidTextureAddressMode(uint16_t addressMode)
    {
        return addressMode >= static_cast<uint16_t>(D3D12_TEXTURE_ADDRESS_MODE_WRAP) &&
            addressMode <= static_cast<uint16_t>(D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE GetSampler(uint16_t addressU, uint16_t addressV, D3D12_FILTER filter = D3D12_FILTER_ANISOTROPIC)
    {
        SamplerDesc samplerDesc;
        samplerDesc.Filter = filter;
        samplerDesc.AddressU = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(addressU);
        samplerDesc.AddressV = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(addressV);
        return samplerDesc.CreateDescriptor();
    }

    uint32_t GetOrAllocSamplerDescriptor(uint16_t addressU, uint16_t addressV)
    {
        const uint32_t key = static_cast<uint32_t>(addressU) | (static_cast<uint32_t>(addressV) << 16u);
        auto it = s_SamplerDescriptorCache.find(key);
        if (it != s_SamplerDescriptorCache.end())
            return it->second;

        DescriptorHandle samplerHandle = Renderer::s_SamplerHeap.Alloc(1);
        const uint32_t descriptorIndex = Renderer::s_SamplerHeap.GetOffsetOfHandle(samplerHandle);
        const D3D12_CPU_DESCRIPTOR_HANDLE srcSampler = GetSampler(addressU, addressV);
        g_Device->CopyDescriptorsSimple(1, samplerHandle, srcSampler, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        s_SamplerDescriptorCache.emplace(key, descriptorIndex);
        return descriptorIndex;
    }

    uint32_t GetOrAllocMinMipSamplerDescriptor(uint16_t addressU, uint16_t addressV)
    {
        const uint32_t key = static_cast<uint32_t>(addressU) | (static_cast<uint32_t>(addressV) << 16u);
        auto it = s_MinMipSamplerDescriptorCache.find(key);
        if (it != s_MinMipSamplerDescriptorCache.end())
            return it->second;

        DescriptorHandle samplerHandle = Renderer::s_SamplerHeap.Alloc(1);
        const uint32_t descriptorIndex = Renderer::s_SamplerHeap.GetOffsetOfHandle(samplerHandle);
        const D3D12_CPU_DESCRIPTOR_HANDLE srcSampler = GetSampler(addressU, addressV, D3D12_FILTER_MAXIMUM_ANISOTROPIC);
        g_Device->CopyDescriptorsSimple(1, samplerHandle, srcSampler, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        s_MinMipSamplerDescriptorCache.emplace(key, descriptorIndex);
        return descriptorIndex;
    }

    Graphics::eDefaultTexture GetDefaultTextureForUsage(uint32_t usage)
    {
        switch (usage)
        {
        case MATERIAL_TEXTURE_USAGE_EMISSIVE:
            return kBlackTransparent2D;
        case MATERIAL_TEXTURE_USAGE_NORMAL:
            return kDefaultNormalMap;
        default:
            return kWhiteOpaque2D;
        }
    }

    uint32_t GetOrAllocDefaultTextureDescriptor(uint32_t usage)
    {
        const Graphics::eDefaultTexture defaultTex = GetDefaultTextureForUsage(usage);
        const uint32_t key = static_cast<uint32_t>(defaultTex);
        auto it = s_DefaultTextureDescriptorCache.find(key);
        if (it != s_DefaultTextureDescriptorCache.end())
            return it->second;

        DescriptorHandle srvHandle = Renderer::s_TextureHeap.Alloc(1);
        const uint32_t descriptorIndex = Renderer::s_TextureHeap.GetOffsetOfHandle(srvHandle);
        g_Device->CopyDescriptorsSimple(1, srvHandle, GetDefaultTexture(defaultTex), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        s_DefaultTextureDescriptorCache.emplace(key, descriptorIndex);
        return descriptorIndex;
    }
} // namespace

void Renderer::ResetMaterialBindingDescriptorCaches()
{
    s_SamplerDescriptorCache.clear();
    s_MinMipSamplerDescriptorCache.clear();
    s_DefaultTextureDescriptorCache.clear();
}

static bool LoadMaterialsInternal(Model& model,
    const std::vector<MaterialConstants>& materialConstants,
    const std::vector<MaterialTextureBindingData>& materialBindings,
    const std::vector<std::wstring>& textureNames,
    const std::vector<uint8_t>& textureOptions,
    const std::wstring& basePath,
    const std::wstring& nyxvtFilePath,
    bool forceRebuildTextures)
{
    // Load textures
    uint32_t maxTextureSize = 0;
    CommandLineArgs::GetInteger(L"textureMaxSize", maxTextureSize);
    if (maxTextureSize > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
    {
        Utility::Printf("Invalid textureMaxSize; using %d.\n", D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION);
        maxTextureSize = D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
    }
    Utility::Printf("Model texture maximum dimension: %u (0 = original).\n", maxTextureSize);
    const uint32_t numTextures = (uint32_t)textureNames.size();
    for (const MaterialTextureBindingData& binding : materialBindings)
    {
        if (!IsValidTextureAddressMode(binding.AddressU) || !IsValidTextureAddressMode(binding.AddressV))
        {
            Utility::Printf("Error: Invalid material texture address mode (U=%u, V=%u).\n", binding.AddressU, binding.AddressV);
            return false;
        }
        if (binding.TextureId != MATERIAL_INVALID_TEXTURE_ID && binding.TextureId >= numTextures)
        {
            Utility::Printf("Error: Material textureId %u out of range (numTextures=%u).\n", binding.TextureId, numTextures);
            return false;
        }
    }

    const bool vtEnabled =
        TextureStreaming::IsVirtualTexturingEnabled() &&
        Graphics::g_bVirtualTexturingSupported;
    if (vtEnabled && maxTextureSize != 0u)
    {
        Utility::Printf(
            "Virtual Texturing enabled: ignoring -textureMaxSize (%u) for sparse VT textures (resident fallbacks still honor it).\n",
            maxTextureSize);
    }

    std::vector<bool> textureSamplerCompatible(numTextures, true);
    for (const MaterialTextureBindingData& binding : materialBindings)
    {
        if (binding.TextureId == MATERIAL_INVALID_TEXTURE_ID || binding.TextureId >= numTextures)
            continue;
        const auto addrU = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(binding.AddressU);
        const auto addrV = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(binding.AddressV);
        if (!TextureStreaming::IsSamplerAddressModeAllowedForFeedback(
                Graphics::g_SamplerFeedbackTier, addrU, addrV))
        {
            textureSamplerCompatible[binding.TextureId] = false;
        }
    }

    model.textures.resize(numTextures);
    model.m_SparseTextures.clear();
    model.m_SparseTextures.resize(numTextures);
    model.m_VtContainer.reset();

    if (!nyxvtFilePath.empty() && numTextures > 0)
    {
        if (CompileSceneTexturesToNyxVt(nyxvtFilePath, basePath, textureNames, textureOptions, forceRebuildTextures))
        {
            auto vtContainer = std::make_shared<Graphics::NyxVtContainer>();
            std::string openError;
            if (vtContainer->Open(nyxvtFilePath, &openError) == Graphics::NyxVtOpenStatus::Ok)
            {
                model.m_VtContainer = std::move(vtContainer);
            }
            else
            {
                Utility::Printf("Warning: Failed to open scene .nyxvt %ws (%s); falling back to DDS.\n",
                    nyxvtFilePath.c_str(), openError.c_str());
            }
        }
    }

    for (size_t ti = 0; ti < numTextures; ++ti)
    {
        if (textureOptions[ti] == 0xFF)
            continue; // Image is not referenced by any material.

        if (model.m_VtContainer != nullptr)
        {
            Graphics::NyxVtTextureDesc vtDesc;
            if (model.m_VtContainer->GetTextureDesc(static_cast<uint32_t>(ti), vtDesc) && vtDesc.IsValid())
            {
                if (vtEnabled)
                {
                    auto sparseTex = std::make_unique<TextureStreaming::SparseTexture>();
                    TextureStreaming::SparseTextureCreateOptions vtOpts;
                    vtOpts.FallbackMaxSize = maxTextureSize;
                    vtOpts.ForceSRGB = false;
                    vtOpts.EnableVirtualTexturing = true;
                    vtOpts.SamplerAddressingCompatible = textureSamplerCompatible[ti];

                    const D3D12_CPU_DESCRIPTOR_HANDLE srvHandle =
                        Graphics::AllocateDescriptor(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    std::string vtError;
                    if (SUCCEEDED(TextureStreaming::CreateSparseTextureFromNyxVt(
                        g_Device,
                        g_CommandManager.GetGraphicsQueue().GetCommandQueue(),
                        *model.m_VtContainer,
                        static_cast<uint32_t>(ti),
                        vtOpts,
                        srvHandle,
                        *sparseTex,
                        &vtError)))
                    {
                        if (sparseTex->HasFeedback())
                        {
                            DescriptorHandle feedbackUav = Renderer::s_TextureHeap.Alloc(1);
                            const uint32_t feedbackIndex = Renderer::s_TextureHeap.GetOffsetOfHandle(feedbackUav);
                            if (!sparseTex->BindFeedbackDescriptor(g_Device, feedbackUav, feedbackIndex))
                            {
                                Utility::Printf("Warning: Failed to bind sampler feedback UAV for texture %zu.\n", ti);
                            }

                            if (sparseTex->HasMinMip())
                            {
                                DescriptorHandle minMipSrv = Renderer::s_TextureHeap.Alloc(1);
                                const uint32_t minMipIndex = Renderer::s_TextureHeap.GetOffsetOfHandle(minMipSrv);
                                if (!sparseTex->BindMinMipDescriptor(g_Device, minMipSrv, minMipIndex))
                                {
                                    Utility::Printf("Warning: Failed to bind MinMip residency SRV for texture %zu.\n", ti);
                                }
                            }
                        }
                        model.m_SparseTextures[ti] = std::move(sparseTex);
                        continue;
                    }
                    else if (!vtError.empty())
                    {
                        Utility::Printf("Warning: Sparse VT load failed for texture %zu (%s); falling back to resident.\n",
                            ti, vtError.c_str());
                    }
                }

                model.textures[ti] = TextureManager::LoadNyxVtTexture(
                    model.m_VtContainer, static_cast<uint32_t>(ti), kMagenta2D, false, maxTextureSize);
                continue;
            }
        }

        std::wstring originalFile = basePath + textureNames[ti];
        // Older .mini caches predate BC7 defaults; upgrade without rebuilding geometry.
        const uint32_t conversionFlags = textureOptions[ti] | kDefaultBC | kQualityBC;
        CompileTextureOnDemand(originalFile, conversionFlags);

        std::wstring ddsFile = Utility::RemoveExtension(originalFile) + L".dds";
        model.textures[ti] = TextureManager::LoadDDSFromFile(ddsFile, kMagenta2D, false, maxTextureSize);
    }

    model.m_MaterialTextureBindingsCPU.clear();

    if (!materialBindings.empty())
    {
        // Allocate one shader-visible SRV per referenced scene texture and resolve the binding table.
        std::vector<uint32_t> textureDescriptorIndices(numTextures, MATERIAL_INVALID_DESCRIPTOR_INDEX);
        MaterialDescriptorLookup lookup;
        lookup.ResolveTextureDescriptor = [&](uint32_t textureId) -> uint32_t
        {
            ASSERT(textureId < numTextures, "Material textureId out of range");
            uint32_t& cachedIdx = textureDescriptorIndices[textureId];
            if (cachedIdx == MATERIAL_INVALID_DESCRIPTOR_INDEX)
            {
                DescriptorHandle srvHandle = Renderer::s_TextureHeap.Alloc(1);
                cachedIdx = Renderer::s_TextureHeap.GetOffsetOfHandle(srvHandle);
                const D3D12_CPU_DESCRIPTOR_HANDLE srcSrv =
                    (model.m_SparseTextures[textureId] != nullptr && model.m_SparseTextures[textureId]->IsValid())
                        ? model.m_SparseTextures[textureId]->GetSRV()
                        : model.textures[textureId].GetSRV();
                g_Device->CopyDescriptorsSimple(
                    1,
                    srvHandle,
                    srcSrv,
                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
            return cachedIdx;
        };
        lookup.ResolveDefaultTextureDescriptor = [](uint32_t usage) -> uint32_t
        {
            return GetOrAllocDefaultTextureDescriptor(usage);
        };
        lookup.ResolveSamplerDescriptor = [](uint16_t addressU, uint16_t addressV) -> uint32_t
        {
            return GetOrAllocSamplerDescriptor(addressU, addressV);
        };

        std::string resolveError;
        if (!ResolveMaterialTextureBindings(materialBindings, lookup, model.m_MaterialTextureBindingsCPU, &resolveError))
        {
            Utility::Printf("Error: Failed to resolve material texture binding table: %s\n", resolveError.c_str());
            return false;
        }

        for (size_t i = 0; i < model.m_MaterialTextureBindingsCPU.size(); ++i)
        {
            MaterialTextureBinding& binding = model.m_MaterialTextureBindingsCPU[i];
            if (binding.TextureId == MATERIAL_INVALID_TEXTURE_ID || binding.TextureId >= numTextures)
                continue;
            const TextureStreaming::SparseTexture* sparseTex = model.m_SparseTextures[binding.TextureId].get();
            if (sparseTex != nullptr &&
                sparseTex->HasFeedback() &&
                sparseTex->GetFeedbackDescriptorIndex() != MATERIAL_INVALID_DESCRIPTOR_INDEX)
            {
                const uint32_t minMipSamplerIdx = GetOrAllocMinMipSamplerDescriptor(
                    materialBindings[i].AddressU, materialBindings[i].AddressV);
                TextureStreaming::PopulateMaterialBindingVirtualTexture(binding, *sparseTex, minMipSamplerIdx);
            }
        }
    }

    if (!materialConstants.empty())
    {
        model.m_MaterialConstants.Create(
            L"Material Constants",
            static_cast<uint32_t>(materialConstants.size()),
            sizeof(MaterialConstants),
            materialConstants.data());
    }
    else
    {
        MaterialConstants fallbackMaterial = {};
        fallbackMaterial.baseColorFactor[0] = 1.0f;
        fallbackMaterial.baseColorFactor[1] = 1.0f;
        fallbackMaterial.baseColorFactor[2] = 1.0f;
        fallbackMaterial.baseColorFactor[3] = 1.0f;
        fallbackMaterial.normalTextureScale = 1.0f;
        fallbackMaterial.metallicFactor = 1.0f;
        fallbackMaterial.roughnessFactor = 1.0f;
        fallbackMaterial.TextureBindingStartIndex = 0u;
        fallbackMaterial.TextureBindingCount = 0u;
        model.m_MaterialConstants.Create(
            L"Material Constants (Fallback)",
            1u,
            sizeof(MaterialConstants),
            &fallbackMaterial);
    }

    if (!model.m_MaterialTextureBindingsCPU.empty())
    {
        model.m_MaterialTextureBindings.Create(
            L"Material Texture Bindings",
            static_cast<uint32_t>(model.m_MaterialTextureBindingsCPU.size()),
            sizeof(MaterialTextureBinding),
            model.m_MaterialTextureBindingsCPU.data());
    }
    else
    {
        const MaterialTextureBinding fallbackBinding = MakeMaterialTextureBinding(
            MATERIAL_TEXTURE_USAGE_BASE_COLOR,
            MATERIAL_INVALID_DESCRIPTOR_INDEX,
            MATERIAL_INVALID_DESCRIPTOR_INDEX);
        model.m_MaterialTextureBindings.Create(
            L"Material Texture Bindings (Fallback)",
            1u,
            sizeof(MaterialTextureBinding),
            &fallbackBinding);
    }

    return true;
}

bool LoadMaterials(Model& model,
    const std::vector<MaterialConstants>& materialConstants,
    const std::vector<MaterialTextureBindingData>& materialBindings,
    const std::vector<std::wstring>& textureNames,
    const std::vector<uint8_t>& textureOptions,
    const std::wstring& basePath)
{
    return LoadMaterialsInternal(model, materialConstants, materialBindings, textureNames, textureOptions, basePath, L"", false);
}

std::shared_ptr<Model> Renderer::LoadModel(const std::wstring& filePath, bool forceRebuild)
{
    // Validate the requested format before looking up a same-name cache.
    const std::wstring fileExt = Utility::ToLower(Utility::GetFileExtension(filePath));
    if (fileExt != L"gltf" && fileExt != L"glb" && fileExt != L"mini")
    {
        Utility::Printf(L"Unsupported model file extension: %ws\n", fileExt.c_str());
        return nullptr;
    }

    const std::wstring miniFileName = Utility::RemoveExtension(filePath) + L".mini";
    const std::wstring fileName = Utility::RemoveBasePath(filePath);

    std::error_code sourceError;
    std::error_code cacheError;
    const auto sourceTime = std::filesystem::last_write_time(filePath, sourceError);
    const auto cacheTime = std::filesystem::last_write_time(miniFileName, cacheError);
    std::ifstream inFile;
    FileHeader header{};

    const bool sourceFileMissing = bool(sourceError);
    const bool miniFileMissing = bool(cacheError);

    if (sourceFileMissing)
        forceRebuild = false;

    if (sourceFileMissing && miniFileMissing)
    {
        Utility::Printf("Error: Could not find %ws\n", fileName.c_str());
        return nullptr;
    }

    bool needBuild = forceRebuild;

    // Check if .mini file exists and it is newer than source file
    if (miniFileMissing || (!sourceFileMissing && sourceTime > cacheTime))
        needBuild = true;

    // Check if it's an older version of .mini
    if (!needBuild)
    {
        inFile = std::ifstream(miniFileName, std::ios::in | std::ios::binary);
        inFile.read((char*)&header, 8);
        if (inFile && !std::memcmp(header.id, "MINI", 4) && header.version == CURRENT_MINI_FILE_VERSION)
            inFile.read((char*)&header + 8, sizeof(FileHeader) - 8);
        if (!inFile || header.pageSizeInBytes != kPageSizeInBytes || strncmp(header.id, "MINI", 4) != 0 || header.version != CURRENT_MINI_FILE_VERSION)
        {
            Utility::Printf("Model version deprecated.  Rebuilding %ws...\n", fileName.c_str());
            needBuild = true;
            inFile.close();
        }
    }

    if (needBuild)
    {
        if (sourceFileMissing)
        {
            Utility::Printf("Error: Could not find %ws\n", fileName.c_str());
            return nullptr;
        }

        ModelData modelData;
        GlobalStreamingContext streamCtx;

        if (fileExt == L"gltf" || fileExt == L"glb")
        {
            glTF::GltfAsset asset(filePath);
            if (!BuildModel(modelData, asset, streamCtx))
                return nullptr;
        }
        else
        {
            Utility::Printf(L"Unsupported model file extension: %ws\n", fileExt.c_str());
            return nullptr;
        }

        if (!FinalizeGeometryPacking(modelData, streamCtx) || !SaveModel(miniFileName, modelData, streamCtx))
            return nullptr;

        inFile = std::ifstream(miniFileName, std::ios::in | std::ios::binary);
        inFile.read((char*)&header, sizeof(FileHeader));
    }

    if (!inFile)
        return nullptr;

    auto invalid = [&](const char* reason) -> std::shared_ptr<Model> {
        Utility::Printf(L"Invalid model cache %ls: %hs\n", miniFileName.c_str(), reason);
        return nullptr;
    };
    if (std::memcmp(header.id, "MINI", 4) || header.version != CURRENT_MINI_FILE_VERSION ||
        header.pageSizeInBytes != kPageSizeInBytes ||
        (header.geometryCompressionType != kGeometryCompressionNone && header.geometryCompressionType != kGeometryCompressionLZ4))
        return invalid("invalid header");
    inFile.seekg(0, std::ios::end);
    const auto endPosition = inFile.tellg();
    if (endPosition < 0) return invalid("cannot determine file length");
    const uint64_t fileSize = static_cast<uint64_t>(endPosition);
    if (header.geometryBlobOffset > fileSize || header.geometryBlobSize > fileSize - header.geometryBlobOffset)
        return invalid("geometry blob exceeds actual file length");
    uint64_t minimumMetadata = sizeof(FileHeader) + uint64_t(header.numNodes) * sizeof(GraphNode) +
        uint64_t(header.numMeshes) * sizeof(Mesh) + uint64_t(header.numMaterials) * sizeof(MaterialConstants) +
        uint64_t(header.numMaterialBindings) * sizeof(MaterialTextureBindingData) +
        header.stringTableSize + uint64_t(header.numTextures) + uint64_t(header.numJoints) * (sizeof(uint16_t) + sizeof(Matrix4)) +
        uint64_t(header.numCameras) * sizeof(CameraData) + uint64_t(header.groupCount) * (sizeof(GroupMetadata) + sizeof(uint32_t)) +
        uint64_t(header.hierarchyNodeCount) * sizeof(HierarchyNode) + uint64_t(header.pageCount) * sizeof(PageMetadata);
    if (header.numAnimations)
        minimumMetadata += header.keyFrameDataSize + uint64_t(header.numAnimationCurves) * sizeof(AnimationCurve) + uint64_t(header.numAnimations) * sizeof(AnimationSet);
    if (header.geometryCompressionType != kGeometryCompressionNone)
        minimumMetadata += uint64_t(header.pageCount) * sizeof(PageCompressionInfo);
    if (minimumMetadata > header.geometryBlobOffset || header.numTextures > header.stringTableSize)
        return invalid("directory counts exceed actual metadata region");
    inFile.seekg(sizeof(FileHeader));

    std::wstring basePath = Utility::GetBasePath(filePath);

    std::shared_ptr<Model> model(new Model);

	model->m_StreamingFilePath = miniFileName;
	model->m_NyxVtFilePath = Utility::RemoveExtension(miniFileName) + L".nyxvt";
    model->m_RootPageCount = header.rootPageCount;
	model->m_GeometryBlobOffsetInFile = header.geometryBlobOffset;
	model->m_GeometryUncompressedSize = header.geometryUncompressedSize;
	model->m_GeometryCompressionType = header.geometryCompressionType;

    model->m_NumNodes = header.numNodes;
    model->m_SceneGraph.reset(new GraphNode[header.numNodes]);
    model->m_NumMeshes = header.numMeshes;


    inFile.read((char*)model->m_SceneGraph.get(), header.numNodes * sizeof(GraphNode));

	for (uint32_t i = 0; i < header.numMeshes; ++i)
	{
		// Read the fixed header first to get numDraws
		Mesh tempHead{};
		inFile.read(reinterpret_cast<char*>(&tempHead), sizeof(Mesh));
		if (!inFile || !tempHead.numDraws || uint64_t(inFile.tellg()) > header.geometryBlobOffset ||
            uint64_t(tempHead.numDraws - 1) * sizeof(Mesh::Draw) > header.geometryBlobOffset - uint64_t(inFile.tellg()))
            return invalid("invalid mesh draw range");

        // Compute actual byte size and allocate
		const size_t meshSize = sizeof(Mesh) + sizeof(Mesh::Draw) * (tempHead.numDraws - 1);
		Mesh* mesh = static_cast<Mesh*>(std::malloc(meshSize));
		if (!mesh) return nullptr;

		// Copy the read header into destination memory
		std::memcpy(mesh, &tempHead, sizeof(Mesh));

		// Read remaining Draw array data (if any)
		const size_t remaining = meshSize - sizeof(Mesh);
		if (remaining > 0)
		{
			inFile.read(reinterpret_cast<char*>(mesh) + sizeof(Mesh), remaining);
			if (!inFile) { std::free(mesh); return nullptr; }
		}

		model->m_Meshes.push_back(mesh);
	}

    std::vector<MaterialConstants> materialConstants(header.numMaterials);
    if (header.numMaterials > 0)
    {
        inFile.read(reinterpret_cast<char*>(materialConstants.data()), header.numMaterials * sizeof(MaterialConstants));
    }

    // Read serialized material texture binding table
    std::vector<MaterialTextureBindingData> materialBindings(header.numMaterialBindings);
    if (header.numMaterialBindings > 0)
    {
        inFile.read(reinterpret_cast<char*>(materialBindings.data()), header.numMaterialBindings * sizeof(MaterialTextureBindingData));
    }

    std::vector<std::wstring> textureNames(header.numTextures);
    std::vector<char> strings(header.stringTableSize);
    inFile.read(strings.data(), strings.size());
    if (!inFile) return invalid("truncated texture string table");
    size_t stringOffset = 0;
    for (uint32_t i = 0; i < header.numTextures; ++i)
    {
        if (stringOffset >= strings.size()) return invalid("missing texture name");
        const char* begin = strings.data() + stringOffset;
        const char* end = static_cast<const char*>(std::memchr(begin, 0, strings.size() - stringOffset));
        if (!end) return invalid("unterminated texture name");
        textureNames[i] = Utility::UTF8ToWideString(std::string(begin, end));
        stringOffset += size_t(end - begin) + 1;
    }

    if (stringOffset != strings.size())
        return invalid("invalid texture string table");
    std::vector<uint8_t> textureOptions(header.numTextures);
    inFile.read((char*)textureOptions.data(), header.numTextures * sizeof(uint8_t));

    model->m_BoundingSphere = BoundingSphere(*(XMFLOAT4*)header.boundingSphere);
    model->m_BoundingBox = AxisAlignedBox(Vector3(*(XMFLOAT3*)header.minPos), Vector3(*(XMFLOAT3*)header.maxPos));

    // Load animation data
    model->m_NumAnimations = header.numAnimations;

    if (header.numAnimations > 0)
    {
        if (!header.keyFrameDataSize || !header.numAnimationCurves) return invalid("invalid animation counts");
        model->m_KeyFrameData.reset(new uint8_t[header.keyFrameDataSize]);
        inFile.read((char*)model->m_KeyFrameData.get(), header.keyFrameDataSize);
        model->m_CurveData.reset(new AnimationCurve[header.numAnimationCurves]);
        inFile.read((char*)model->m_CurveData.get(), header.numAnimationCurves * sizeof(AnimationCurve));
        model->m_Animations.reset(new AnimationSet[header.numAnimations]);
        inFile.read((char*)model->m_Animations.get(), header.numAnimations * sizeof(AnimationSet));
    }

    model->m_NumJoints = header.numJoints;

    if (header.numJoints > 0)
    {
        model->m_JointIndices.reset(new uint16_t[header.numJoints]);
        inFile.read((char*)model->m_JointIndices.get(), header.numJoints * sizeof(uint16_t));
        model->m_JointIBMs.reset(new Matrix4[header.numJoints]);
        inFile.read((char*)model->m_JointIBMs.get(), header.numJoints * sizeof(Matrix4));
    }

    model->m_NumCameras = header.numCameras;
    if (header.numCameras > 0)
    {
        model->m_Cameras.reset(new CameraData[header.numCameras]);
        inFile.read((char*)model->m_Cameras.get(), header.numCameras * sizeof(CameraData));
    }

	// --- Read Cluster LOD Data ---
	// Group Infos (directory table)
	if (header.groupCount > 0)
	{
		model->m_GroupMetadatas.resize(header.groupCount);
		inFile.read((char*)model->m_GroupMetadatas.data(), header.groupCount * sizeof(GroupMetadata));
	}

	// BVH Nodes
	if (header.hierarchyNodeCount > 0)
	{
		model->m_Nodes.resize(header.hierarchyNodeCount);
		inFile.read((char*)model->m_Nodes.data(), header.hierarchyNodeCount * sizeof(HierarchyNode));
	}

	// Page Metadatas
    if (header.pageCount > 0)
    {
        model->m_PageMetadatas.resize(header.pageCount);
        inFile.read((char*)model->m_PageMetadatas.data(), header.pageCount * sizeof(PageMetadata));

    }
    model->m_PageGroupIndices.resize(header.groupCount);
    inFile.read((char*)model->m_PageGroupIndices.data(), uint64_t(header.groupCount) * sizeof(uint32_t));
    if (header.pageCount > 0)
    {
        if (header.geometryCompressionType != kGeometryCompressionNone)
		{
			model->m_PageCompressionInfos.resize(header.pageCount);
			inFile.read((char*)model->m_PageCompressionInfos.data(), header.pageCount * sizeof(PageCompressionInfo));
		}
	}

    if (!inFile || uint64_t(inFile.tellg()) != header.geometryBlobOffset)
        return invalid("truncated or inconsistent directory");
    std::vector<uint8_t> roots;
    std::string layoutError;
    if (!BuildRootGroupMask(model->m_Nodes, header.groupCount, roots, layoutError) ||
        (header.groupCount && !header.rootPageCount) ||
        !ValidateGeometryPageLayout(model->m_GroupMetadatas, model->m_PageMetadatas,
            model->m_PageGroupIndices, roots, header.rootPageCount, header.pageSizeInBytes,
            header.geometryUncompressedSize, layoutError))
        return invalid(layoutError.empty() ? "nonempty geometry has no roots" : layoutError.c_str());
    if (header.geometryCompressionType == kGeometryCompressionNone)
    {
        if (header.geometryBlobSize != header.geometryUncompressedSize) return invalid("invalid uncompressed blob size");
    }
    else for (uint32_t page = 0; page < header.pageCount; ++page)
    {
        const auto& info = model->m_PageCompressionInfos[page];
        if (!info.CompressedSize || info.CompressedSize > uint32_t(LZ4_compressBound(kPageSizeInBytes)) ||
            info.CompressedOffset > header.geometryBlobSize || info.CompressedSize > header.geometryBlobSize - info.CompressedOffset)
        {
            Utility::Printf("Invalid compression range for page %u\n", page);
            return invalid("compressed page exceeds blob");
        }
    }
    for (const MaterialConstants& material : materialConstants)
    {
        if (material.TextureBindingStartIndex > header.numMaterialBindings ||
            material.TextureBindingCount > header.numMaterialBindings - material.TextureBindingStartIndex)
            return invalid("invalid material texture binding range");
    }
    for (const MaterialTextureBindingData& binding : materialBindings)
    {
        if (binding.TextureId != MATERIAL_INVALID_TEXTURE_ID && binding.TextureId >= header.numTextures)
            return invalid("invalid material texture reference");
        if (!IsValidTextureAddressMode(binding.AddressU) || !IsValidTextureAddressMode(binding.AddressV))
            return invalid("invalid material texture address mode");
    }
    if (!LoadMaterialsInternal(
            *model, materialConstants, materialBindings, textureNames, textureOptions, basePath, model->m_NyxVtFilePath, forceRebuild))
        return invalid("failed to build material binding table");

    return model;
}
