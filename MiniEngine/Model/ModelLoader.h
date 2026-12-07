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
// Author:  James Stanard
//

#pragma once

#include "Model.h"
#include "Animation.h"
#include "ConstantBuffers.h"
#include "MaterialBindingShared.h"
#include "../Core/Math/BoundingSphere.h"
#include "../Core/Math/BoundingBox.h"
#include "glTFLoader.h"

#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <vector>

namespace glTF { class Asset; struct Mesh; }

#define CURRENT_MINI_FILE_VERSION 35

namespace Renderer
{
    using namespace Math;

	struct PendingGroupWrite
	{
		std::wstring TempSourcePath;
		uint64_t SourceOffset;
		uint64_t SizeBytes;

		uint32_t BaseGroupIndexPatchValue; // Value to add to RefineGroupIndex
		uint32_t GroupId;
	};

	struct GlobalStreamingContext {
		GlobalStreamingContext() = default;
		GlobalStreamingContext(const GlobalStreamingContext&) = delete;
		GlobalStreamingContext& operator=(const GlobalStreamingContext&) = delete;

		// Deferred write queue
		std::vector<PendingGroupWrite> PendingWrites;
		// Temporary files to keep alive (for final cleanup)
		std::vector<std::wstring> TempFilesToClean;
		// Isolated per-build temporary directory (removed on cleanup/destruction)
		std::wstring TempDirectory;

		void CleanupTempFiles() noexcept {
			std::error_code ec;
			for (const auto& f : TempFilesToClean) {
				if (!f.empty())
					std::filesystem::remove(f, ec);
			}
			TempFilesToClean.clear();
			if (!TempDirectory.empty()) {
				std::filesystem::remove_all(TempDirectory, ec);
				TempDirectory.clear();
			}
		}

		~GlobalStreamingContext() {
			CleanupTempFiles();
		}
	};

    // Serialized per-binding record stored in .mini.
    // Runtime descriptor indices (SRV, Sampler, Feedback, MinMip) are resolved at load time.
    struct MaterialTextureBindingData
    {
        uint32_t Usage;                    // MATERIAL_TEXTURE_USAGE_*
        uint32_t TextureId;                // Scene texture index or MATERIAL_INVALID_TEXTURE_ID
        uint16_t AddressU;                 // D3D12_TEXTURE_ADDRESS_MODE
        uint16_t AddressV;                 // D3D12_TEXTURE_ADDRESS_MODE
        uint32_t UvSet;                    // UV channel index (0 = UV0, 1 = UV1, ...)
        uint32_t Flags;                    // MATERIAL_BINDING_FLAG_*
        float UvTransform0[4];             // xy = row0 (m00, m01), zw = row1 (m10, m11); identity = (1, 0, 0, 1)
        float UvOffsetAndReserved[4];      // xy = offset (tx, ty), zw = reserved (0, 0)
    };
    static_assert(sizeof(MaterialTextureBindingData) == 52);

    // All of the information that needs to be written to a .mini data file
    struct ModelData
    {
        ModelData() = default;
        ModelData(const ModelData&) = delete;
        ModelData& operator=(const ModelData&) = delete;
        ~ModelData() { for (Mesh* mesh : m_Meshes) std::free(mesh); }
        BoundingSphere m_BoundingSphere;
        AxisAlignedBox m_BoundingBox;

		std::vector<GroupMetadata> m_GroupInfos;
		std::vector<HierarchyNode> m_Nodes;
		std::vector<PageMetadata> m_Pages;
		std::vector<uint32_t> m_PageGroupIndices;
		uint32_t m_RootPageCount = 0;

        std::vector<unsigned char> m_AnimationKeyFrameData;
        std::vector<AnimationCurve> m_AnimationCurves;
        std::vector<AnimationSet> m_Animations;
        std::vector<uint16_t> m_JointIndices;
        std::vector<Matrix4> m_JointIBMs;
        std::vector<MaterialConstants> m_MaterialConstants;
        std::vector<MaterialTextureBindingData> m_MaterialTextureBindings;
        std::vector<Mesh*> m_Meshes;
        std::vector<GraphNode> m_SceneGraph;
        std::vector<std::string> m_TextureNames;
        std::vector<uint8_t> m_TextureOptions;
        std::vector<CameraData> m_Cameras;

		uint64_t m_TriangleCount = 0;
    };

    struct FileHeader
    {
        char     id[4];   // "MINI"
        uint32_t version; // CURRENT_MINI_FILE_VERSION
        uint32_t numNodes;
        uint32_t numMeshes;
        uint32_t numMaterials;
        uint32_t numTextures;

		uint64_t geometryBlobOffset;
		uint64_t geometryBlobSize;          // Compressed size on disk
		uint64_t geometryUncompressedSize;  // Aligned uncompressed size
		uint32_t geometryCompressionType;
		uint32_t groupCount;
		uint32_t hierarchyNodeCount;
        uint32_t pageCount;
        uint32_t pageSizeInBytes;
        uint32_t rootPageCount;

        uint32_t numMaterialBindings;
        uint32_t stringTableSize;
        uint32_t keyFrameDataSize;      // Animation data
        uint32_t numAnimationCurves;
        uint32_t numAnimations;
        uint32_t numJoints;     // All joints for all skins
        uint32_t numCameras;
        float    boundingSphere[4];
        float    minPos[3];
        float    maxPos[3];
        uint32_t reserved;
    };

    static_assert(sizeof(FileHeader) == 144);
    static_assert(offsetof(FileHeader, pageSizeInBytes) == 64);
    static_assert(offsetof(FileHeader, rootPageCount) == 68);
    static_assert(offsetof(FileHeader, numMaterialBindings) == 72);
    static_assert(offsetof(FileHeader, stringTableSize) == 76);

    bool FinalizeGeometryPacking(ModelData& data, GlobalStreamingContext& streamCtx);

    void CompileMesh(
		ModelData& modelData,
        const cgltf_data* data,
        const cgltf_mesh& srcMesh,
		uint32_t matrixIdx,
		const Matrix4& localToObject,
		Math::BoundingSphere& boundingSphere,
		Math::AxisAlignedBox& boundingBox,
        GlobalStreamingContext& streamCtx
    );

    bool BuildModel( ModelData& model, const glTF::GltfAsset& asset, GlobalStreamingContext& streamCtx, int sceneIdx = -1 );
    bool SaveModel( const std::wstring& filePath, const ModelData& model, GlobalStreamingContext& streamCtx);
    
    std::shared_ptr<Model> LoadModel( const std::wstring& filePath, bool forceRebuild = false );
    void ResetMaterialBindingDescriptorCaches();
}
