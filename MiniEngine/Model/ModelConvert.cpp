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
#include "GeometryPageLayout.h"
#include "Renderer.h"
#include "glTFLoader.h"
#include "TextureConvert.h"
#include "MeshConvert.h"
#include "TextureManager.h"
#include "GraphicsCommon.h"
#include "../Core/Utility.h"
#include "../Core/Math/Common.h"
#include "../Core/Math/Quaternion.h"
#include "lz4.h"

#include <fstream>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <filesystem>
#include <omp.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <string_view>
#include <thread>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

using namespace DirectX;
using namespace Math;
using namespace Renderer;
using namespace Graphics;

#include "MeshletBuilder.h"
#include "MeshletStructs.h"

// Compiled primitive metadata (no vertex data, references only)
struct CompiledPrimitive
{
	uint32_t rootNodeIndex;         // Start index in the global BVH node array
	uint32_t indexCount;            // Index count (for stats or debugging)
	//Math::BoundingSphere boundsLS;  // Local-space bounding sphere (Local Space)
    AxisAlignedBox bboxLS;          // Local-space bounding box (Local Space)
	uint16_t materialIdx;
	uint16_t psoFlags;
	uint16_t vertexStride;
};

// Compiled mesh metadata
struct CompiledMeshData
{
	std::vector<CompiledPrimitive> primitives;
	Math::BoundingSphere boundsLS;  // Local-space bounding sphere for the whole mesh
	Math::AxisAlignedBox bboxLS;    // Local-space bounding box for the whole mesh
};

// Intermediate build results (for parallel -> serial transfer)
struct MeshBuildResult
{
	const cgltf_mesh* sourceMesh;
	CompiledMeshData meshData;
	// Logical build results not yet serialized to disk, using local zero-based indices
	std::vector<MeshletBuildProducts> logicProducts;
	std::wstring tempFilePath;
};

// Collected requests
struct MeshInstanceRequest
{
	const cgltf_mesh* mesh;
	uint32_t nodeIndex;
	Matrix4 worldXform;
};

// Geometry cache: avoid parsing/building the same glTF mesh repeatedly
using MeshCache = std::unordered_map<const cgltf_mesh*, CompiledMeshData>;
// Node map: for animation and skinning association
using NodeMap = std::unordered_map<const cgltf_node*, uint32_t>;

namespace
{
	int GetPhysicalCoreCount()
	{
		DWORD len = 0;
		GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
		if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || len == 0)
			return std::max(1, omp_get_max_threads() / 2);

		std::vector<uint8_t> buf(len);
		if (!GetLogicalProcessorInformationEx(
				RelationProcessorCore,
				reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()),
				&len))
		{
			return std::max(1, omp_get_max_threads() / 2);
		}

		int cores = 0;
		size_t offset = 0;
		while (offset < len)
		{
			const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data() + offset);
			if (info->Size == 0) break;
			if (info->Relationship == RelationProcessorCore)
				++cores;
			offset += info->Size;
		}
		return std::max(1, cores);
	}

	int GetBuildWorkerCount(int defaultCap = 0)
	{
		int count = GetPhysicalCoreCount();
		if (defaultCap > 0)
			count = std::min(count, defaultCap);
		return std::max(1, count);
	}

	std::wstring CreateBuildTempDirectory()
	{
		wchar_t tempPath[MAX_PATH] = {};
		const DWORD tempLen = GetTempPathW(_countof(tempPath), tempPath);
		if (tempLen == 0 || tempLen >= _countof(tempPath))
			return L"";

		static std::atomic<uint64_t> s_BuildDirSeq{ 0 };
		const DWORD pid = GetCurrentProcessId();
		const uint64_t seq = ++s_BuildDirSeq;

		const std::filesystem::path dirPath = std::filesystem::path(std::wstring(tempPath, tempLen)) /
			(L"NyxBuild_" + std::to_wstring(pid) + L"_" + std::to_wstring(seq));

		std::error_code ec;
		std::filesystem::create_directories(dirPath, ec);
		if (ec)
		{
			Utility::Printf(L"Error: Failed to create build temp directory %ls\n", dirPath.c_str());
			return L"";
		}
		return dirPath.wstring();
	}

	bool WriteAllBytes(HANDLE hFile, const void* src, size_t size)
	{
		const auto* ptr = static_cast<const uint8_t*>(src);
		size_t remaining = size;
		while (remaining > 0)
		{
			constexpr size_t kMaxChunk = 256u * 1024u * 1024u;
			const DWORD toWrite = static_cast<DWORD>(std::min(remaining, kMaxChunk));
			DWORD written = 0;
			if (!WriteFile(hFile, ptr, toWrite, &written, nullptr) || written == 0)
				return false;
			ptr += written;
			remaining -= written;
		}
		return true;
	}

	bool WriteAllBytesAt(HANDLE hFile, uint64_t offset, const void* src, size_t size)
	{
		if (offset > static_cast<uint64_t>(INT64_MAX))
			return false;
		LARGE_INTEGER li{};
		li.QuadPart = static_cast<LONGLONG>(offset);
		if (!SetFilePointerEx(hFile, li, nullptr, FILE_BEGIN))
			return false;
		return WriteAllBytes(hFile, src, size);
	}

	bool ReadExactBytesAt(HANDLE hFile, uint64_t offset, void* dst, uint64_t sizeBytes)
	{
		if (offset > static_cast<uint64_t>(INT64_MAX))
			return false;
		LARGE_INTEGER li{};
		li.QuadPart = static_cast<LONGLONG>(offset);
		if (!SetFilePointerEx(hFile, li, nullptr, FILE_BEGIN))
			return false;

		auto* ptr = static_cast<uint8_t*>(dst);
		uint64_t remaining = sizeBytes;
		while (remaining > 0)
		{
			constexpr uint64_t kMaxChunk = 256ull * 1024ull * 1024ull;
			const DWORD toRead = static_cast<DWORD>(std::min(remaining, kMaxChunk));
			DWORD bytesRead = 0;
			if (!ReadFile(hFile, ptr, toRead, &bytesRead, nullptr) || bytesRead == 0)
				return false;
			ptr += bytesRead;
			remaining -= bytesRead;
		}
		return true;
	}

	class BufferedFileWriter
	{
	public:
		BufferedFileWriter(HANDLE hFile, size_t bufferBytes)
			: m_File(hFile)
			, m_Buffer(bufferBytes)
		{
		}

		bool Write(const void* src, size_t size)
		{
			if (size == 0)
				return true;

			if (size >= m_Buffer.size())
			{
				if (!Flush())
					return false;
				if (!WriteAllBytes(m_File, src, size))
					return false;
				m_TotalWritten += size;
				return true;
			}

			if (m_Used + size > m_Buffer.size())
			{
				if (!Flush())
					return false;
			}

			std::memcpy(m_Buffer.data() + m_Used, src, size);
			m_Used += size;
			m_TotalWritten += size;
			return true;
		}

		bool WriteZeros(uint64_t size)
		{
			constexpr size_t kZeroChunk = 64 * 1024;
			static const std::vector<uint8_t> kZeros(kZeroChunk, 0);
			while (size > 0)
			{
				const size_t chunk = static_cast<size_t>(std::min<uint64_t>(size, kZeros.size()));
				if (!Write(kZeros.data(), chunk))
					return false;
				size -= chunk;
			}
			return true;
		}

		bool Flush()
		{
			if (m_Used == 0)
				return true;
			if (!WriteAllBytes(m_File, m_Buffer.data(), m_Used))
				return false;
			m_Used = 0;
			return true;
		}

		uint64_t TotalWritten() const { return m_TotalWritten; }

	private:
		HANDLE m_File = INVALID_HANDLE_VALUE;
		std::vector<uint8_t> m_Buffer;
		size_t m_Used = 0;
		uint64_t m_TotalWritten = 0;
	};
}

/**
 * Compile mesh geometry in parallel.
 * Build meshlets in parallel in memory.
 * Serially patch indices and write to disk.
 */
static bool ParallelCompileMeshes(
	ModelData& modelData,
	MeshCache& meshCache,
	const cgltf_data* data,
	const std::vector<MeshInstanceRequest>& requests,
	uint16_t defaultMaterialIdx,
	GlobalStreamingContext& streamCtx
)
{
	// Collect unique mesh tasks
	std::vector<const cgltf_mesh*> uniqueMeshes;
	{
		std::unordered_set<const cgltf_mesh*> seen;
		for (const auto& req : requests)
		{
			if (seen.insert(req.mesh).second)
				uniqueMeshes.push_back(req.mesh);
		}
	}

	if (uniqueMeshes.empty())
		return true;

	if (streamCtx.TempDirectory.empty())
	{
		streamCtx.TempDirectory = CreateBuildTempDirectory();
		if (streamCtx.TempDirectory.empty())
			return false;
	}

	std::vector<MeshBuildResult> buildResults(uniqueMeshes.size());

	// LPT (Longest Processing Time first) scheduling order: compile largest meshes first
	// while still writing each result into buildResults[taskIndex] to keep deterministic commit order.
	std::vector<size_t> taskIndices(uniqueMeshes.size());
	std::vector<uint64_t> meshWorkWeights(uniqueMeshes.size(), 0);
	for (size_t i = 0; i < uniqueMeshes.size(); ++i)
	{
		taskIndices[i] = i;
		const cgltf_mesh* srcMesh = uniqueMeshes[i];
		uint64_t weight = 0;
		for (size_t p = 0; p < srcMesh->primitives_count; ++p)
		{
			const cgltf_primitive& prim = srcMesh->primitives[p];
			if (prim.indices)
			{
				weight += prim.indices->count;
			}
			else
			{
				for (size_t a = 0; a < prim.attributes_count; ++a)
				{
					if (prim.attributes[a].type == cgltf_attribute_type_position && prim.attributes[a].data)
					{
						weight += prim.attributes[a].data->count;
						break;
					}
				}
			}
		}
		meshWorkWeights[i] = weight;
	}
	std::stable_sort(taskIndices.begin(), taskIndices.end(), [&](size_t a, size_t b) {
		return meshWorkWeights[a] > meshWorkWeights[b];
	});

	const int workerCount = GetBuildWorkerCount();
	Utility::Printf("Compiling %zu unique meshes in parallel (%d workers, LPT order)...\n",
		uniqueMeshes.size(), workerCount);

	// Atomic counter for parallel progress
	std::atomic<uint32_t> processedCount = 0;
	std::atomic<bool> hadWriteError = false;
	const uint32_t totalMeshes = (uint32_t)uniqueMeshes.size();
	const std::filesystem::path tempDirPath(streamCtx.TempDirectory);

	#pragma omp parallel num_threads(workerCount)
	{
		// Thread-local write buffer reused across all meshes processed by this worker.
		constexpr size_t kTempWriteBufferSize = 2u * 1024u * 1024u;
		std::vector<char> threadStreamBuffer(kTempWriteBufferSize);

		#pragma omp for schedule(dynamic, 1)
		for (int orderIdx = 0; orderIdx < (int)taskIndices.size(); orderIdx++)
		{
			if (hadWriteError.load(std::memory_order_relaxed))
				continue;

			const size_t taskIndex = taskIndices[orderIdx];
			const cgltf_mesh* srcMesh = uniqueMeshes[taskIndex];
			MeshBuildResult& result = buildResults[taskIndex];
			result.sourceMesh = srcMesh;

			// Create a unique temp file inside this build's isolated temp directory.
			result.tempFilePath = (tempDirPath / (L"NYX_TASK_" + std::to_wstring(taskIndex) + L".tmp")).wstring();

			// Open the task's temp file stream with the thread-local 2 MB buffer.
			std::ofstream localTempFile;
			localTempFile.rdbuf()->pubsetbuf(threadStreamBuffer.data(), static_cast<std::streamsize>(threadStreamBuffer.size()));
			localTempFile.open(result.tempFilePath, std::ios::out | std::ios::binary | std::ios::trunc);
			if (!localTempFile)
			{
				Utility::Printf("Error: Failed to create temp file %s\n", Utility::WideStringToUTF8(result.tempFilePath).c_str());
				hadWriteError.store(true, std::memory_order_relaxed);
				continue;
			}
			uint64_t localFileCursor = 0;

			// Initialize
			result.meshData.boundsLS = BoundingSphere(kZero);
			result.meshData.bboxLS = AxisAlignedBox(kZero);

			Matrix4 identityXform(kIdentity);
			std::vector<Primitive> primitives(srcMesh->primitives_count);
			BoundingSphere sphereAccum(kZero);
			AxisAlignedBox bboxAccum(kZero);

			// Optimization and bounds calculation
			for (uint32_t p = 0; p < primitives.size(); ++p)
			{
				OptimizeMesh(primitives[p], data, srcMesh->primitives[p], identityXform, defaultMaterialIdx);
				sphereAccum = sphereAccum.Union(primitives[p].m_BoundsOS);
				bboxAccum.AddBoundingBox(primitives[p].m_BBoxOS);
			}
			result.meshData.boundsLS = sphereAccum;
			result.meshData.bboxLS = bboxAccum;

			// Grouping
			std::map<uint32_t, std::vector<Primitive*>> renderGroups;
			for (auto& prim : primitives)
				renderGroups[prim.hash].push_back(&prim);

			// Meshlet build
			auto writeCompiledPrimitive = [&](Primitive* draw, MeshletBuildProducts&& products)
			{
				for (auto& group : products.Groups)
				{
					if (!group.Blob.empty())
					{
						group.TempFileOffset = localFileCursor;
						localTempFile.write(reinterpret_cast<const char*>(group.Blob.data()), group.Blob.size());
						localFileCursor += group.Blob.size();
						// Free memory
						std::vector<uint8_t>().swap(group.Blob);
					}
				}

				CompiledPrimitive finalPrim = {};
				finalPrim.rootNodeIndex = 0; // Patch later
				finalPrim.materialIdx = draw->materialIdx;
				finalPrim.psoFlags = draw->psoFlags;
				finalPrim.vertexStride = draw->vertexStride;
				finalPrim.indexCount = draw->primCount;
				finalPrim.bboxLS = draw->m_BBoxLS;

				result.meshData.primitives.push_back(finalPrim);
				result.logicProducts.push_back(std::move(products));
			};

			if (primitives.size() <= 1u)
			{
				// Single-primitive mesh: single-pass build and serialize.
				for (auto& iter : renderGroups)
				{
					const auto& groupPrims = iter.second;
					if (groupPrims.empty()) continue;

					MeshletBuildArgs buildArgs = {};
					buildArgs.meshBufferIndex = 0;
					buildArgs.materialBufferIndex = groupPrims[0]->materialIdx;
					buildArgs.psoFlags = groupPrims[0]->psoFlags;
					// Global offsets are unknown in parallel; set to 0 and patch later
					buildArgs.baseGroupIndex = 0;
					buildArgs.baseNodeIndex = 0;

					for (Primitive* draw : groupPrims)
					{
						buildArgs.vertexStride = draw->vertexStride;
						buildArgs.vertexCount = static_cast<uint32_t>(draw->VB->size() / draw->vertexStride);
						buildArgs.VBData = draw->VB->data();
						buildArgs.IBData = draw->IB->data();
						buildArgs.indexCount = draw->primCount;

						writeCompiledPrimitive(draw, MeshletBuilder::Build(buildArgs));
					}
				}
			}
			else
			{
				// Multi-primitive cgltf_mesh: two-stage build so all primitives share one exact
				// per-meshlet COMPRESSED1 exponent across material seams (watertight quantization).
				struct PendingPrimitiveBuild
				{
					Primitive* draw = nullptr;
					MeshletBuildArgs buildArgs = {};
					MeshletBuilder::IntermediateBuild intermediate;
				};

				std::vector<PendingPrimitiveBuild> pendingBuilds;
				pendingBuilds.reserve(primitives.size());
				int32_t meshSharedExponent = kCompressed1MinExponent;

				// Stage 1: build meshlets/LODs per primitive and take the exact max required exponent.
				for (auto& iter : renderGroups)
				{
					const auto& groupPrims = iter.second;
					if (groupPrims.empty()) continue;

					for (Primitive* draw : groupPrims)
					{
						PendingPrimitiveBuild entry;
						entry.draw = draw;
						entry.buildArgs.meshBufferIndex = 0;
						entry.buildArgs.materialBufferIndex = groupPrims[0]->materialIdx;
						entry.buildArgs.psoFlags = groupPrims[0]->psoFlags;
						// Global offsets are unknown in parallel; set to 0 and patch later
						entry.buildArgs.baseGroupIndex = 0;
						entry.buildArgs.baseNodeIndex = 0;
						entry.buildArgs.vertexStride = draw->vertexStride;
						entry.buildArgs.vertexCount = static_cast<uint32_t>(draw->VB->size() / draw->vertexStride);
						entry.buildArgs.VBData = draw->VB->data();
						entry.buildArgs.IBData = draw->IB->data();
						entry.buildArgs.indexCount = draw->primCount;

						entry.intermediate = MeshletBuilder::BuildGeometry(entry.buildArgs);
						if (!entry.intermediate.Empty() && entry.intermediate.RequiredPositionExponent > meshSharedExponent)
							meshSharedExponent = entry.intermediate.RequiredPositionExponent;

						pendingBuilds.push_back(std::move(entry));
					}
				}

				// Stage 2: serialize each primitive with the shared mesh exponent and stream out immediately.
				for (auto& entry : pendingBuilds)
				{
					auto products = MeshletBuilder::FinalizeBuild(
						entry.buildArgs, entry.intermediate, meshSharedExponent);
					entry.intermediate.Clear();
					writeCompiledPrimitive(entry.draw, std::move(products));
				}
			}

			localTempFile.close();
			if (!localTempFile)
			{
				Utility::Printf("Error: Failed while writing temp file %s (disk full or I/O error).\n",
					Utility::WideStringToUTF8(result.tempFilePath).c_str());
				hadWriteError.store(true, std::memory_order_relaxed);
				continue;
			}

			// Update and print progress
			uint32_t current = ++processedCount;
			uint32_t step = std::max(1u, totalMeshes / 20);
			if (current % step == 0 || current == totalMeshes)
			{
				float percent = (float)current / totalMeshes * 100.0f;
				Utility::Printf("Compiling Meshes: %u/%u (%.1f%%)\n", current, totalMeshes, percent);
			}
		}
	}

	if (hadWriteError.load(std::memory_order_relaxed))
	{
		streamCtx.CleanupTempFiles();
		return false;
	}

	// Serial commit and patch (strictly original 0..N-1 order for deterministic output)
	for (auto& result : buildResults)
	{
		streamCtx.TempFilesToClean.push_back(result.tempFilePath);

		size_t primIndex = 0;
		for (auto& products : result.logicProducts)
		{
			CompiledPrimitive& finalPrim = result.meshData.primitives[primIndex++];

			// Get current global base offsets
			const uint32_t baseGroupIndex = static_cast<uint32_t>(modelData.m_GroupInfos.size());
			const uint32_t baseNodeIndex = static_cast<uint32_t>(modelData.m_Nodes.size());

			finalPrim.rootNodeIndex = baseNodeIndex;

			// Process binary blob (geometry groups)
			for (auto& group : products.Groups)
			{
				const uint32_t groupSize = group.Metadata.SizeBytes;

				GroupMetadata metadata = group.Metadata;
				metadata.PageIndex = UINT32_MAX;
				metadata.OffsetInPage = 0;
				modelData.m_GroupInfos.push_back(metadata);

				// Record the actual write to perform later
				PendingGroupWrite job{};
				job.GroupId = static_cast<uint32_t>(modelData.m_GroupInfos.size() - 1);
				job.TempSourcePath = result.tempFilePath; // Which file holds the data
				job.SourceOffset = group.TempFileOffset;  // Offset within the file
				job.SizeBytes = groupSize;                // Size
				job.BaseGroupIndexPatchValue = baseGroupIndex; // Patch value
				streamCtx.PendingWrites.push_back(job);
			}

			// Process and patch BVH nodes
			for (auto& node : products.Hierarchy)
			{
				if (node.Internal.IsGroup == 0) // Internal Node
				{
					// Patch child node indices in the global node array
					node.Internal.ChildStartIndex += baseNodeIndex;
				}
				else // Leaf Node
				{
					// Patch cluster group indices in the global group array
					node.Leaf.GroupIndex += baseGroupIndex;
				}
			}
			modelData.m_Nodes.insert(modelData.m_Nodes.end(), products.Hierarchy.begin(), products.Hierarchy.end());
			modelData.m_TriangleCount += finalPrim.indexCount / 3;
		}

		// Release intermediate build products immediately to reduce peak RAM during commit.
		std::vector<MeshletBuildProducts>().swap(result.logicProducts);

		// Store in cache
		meshCache[result.sourceMesh] = std::move(result.meshData);
	}

	return true;
}

/**
 * Instantiate a mesh.
 * Create a Renderer::Mesh tied to a specific scene graph node (matrixIdx) and reuse compiled geometry.
 */
static void InstantiateMesh(
	ModelData& modelData,
	const CompiledMeshData& cachedData,
	uint32_t matrixIdx
)
{
	size_t numDraws = cachedData.primitives.size();
	if (numDraws == 0) return;

	// Allocate compact Mesh struct memory
	// Using malloc here matches modelData's pointer storage design. In very large scenes, if instances are numerous (millions),
	// this heap allocation can cause fragmentation. But to stay compatible with the existing Model structure, this is a necessary compromise.
	// In extreme cases, consider storing meshes in ModelData using a LinearAllocator or std::deque<Mesh>.
	size_t meshStructSize = sizeof(Mesh) + sizeof(Mesh::Draw) * (numDraws - 1);
	Mesh* mesh = (Mesh*)malloc(meshStructSize);

	mesh->numDraws = (uint32_t)numDraws;
	mesh->matrixIdx = static_cast<uint16_t>(matrixIdx);
	mesh->padding = 0;

	for (size_t i = 0; i < numDraws; ++i)
	{
		const auto& prim = cachedData.primitives[i];
		mesh->draw[i].rootNodeIndex = prim.rootNodeIndex;

		//mesh->draw[i].boundingSphere[0] = prim.boundsLS.GetCenter().GetX();
		//mesh->draw[i].boundingSphere[1] = prim.boundsLS.GetCenter().GetY();
		//mesh->draw[i].boundingSphere[2] = prim.boundsLS.GetCenter().GetZ();
		//mesh->draw[i].boundingSphere[3] = prim.boundsLS.GetRadius();
        mesh->draw[i].boundingBoxMin[0] = prim.bboxLS.GetMin().GetX();
        mesh->draw[i].boundingBoxMin[1] = prim.bboxLS.GetMin().GetY();
        mesh->draw[i].boundingBoxMin[2] = prim.bboxLS.GetMin().GetZ();
        mesh->draw[i].boundingBoxMax[0] = prim.bboxLS.GetMax().GetX();
        mesh->draw[i].boundingBoxMax[1] = prim.bboxLS.GetMax().GetY();
        mesh->draw[i].boundingBoxMax[2] = prim.bboxLS.GetMax().GetZ();
	}

	modelData.m_Meshes.push_back(mesh);
}

static bool IsAccessorRangeReadable(const cgltf_buffer_view& view, size_t offset, size_t count,
    size_t stride, size_t elementSize)
{
    if (!view.data && (!view.buffer || !view.buffer->data || view.offset > view.buffer->size ||
        view.size > view.buffer->size - view.offset))
        return false;

    return count && elementSize && stride >= elementSize && offset <= view.size &&
        elementSize <= view.size - offset && count - 1 <= (view.size - offset - elementSize) / stride;
}

static bool IsInstanceAccessorReadable(const cgltf_accessor& accessor)
{
    const size_t elementSize = cgltf_calc_size(accessor.type, accessor.component_type);
    if (accessor.buffer_view && !IsAccessorRangeReadable(*accessor.buffer_view, accessor.offset,
        accessor.count, accessor.stride, elementSize))
        return false;

    if (!accessor.is_sparse)
        return true;

    const auto& sparse = accessor.sparse;
    const auto indexType = sparse.indices_component_type;
    if (indexType != cgltf_component_type_r_8u && indexType != cgltf_component_type_r_16u &&
        indexType != cgltf_component_type_r_32u)
        return false;

    const size_t indexSize = cgltf_component_size(indexType);
    return sparse.count <= accessor.count && sparse.indices_buffer_view && sparse.values_buffer_view &&
        IsAccessorRangeReadable(*sparse.indices_buffer_view, sparse.indices_byte_offset, sparse.count, indexSize, indexSize) &&
        IsAccessorRangeReadable(*sparse.values_buffer_view, sparse.values_byte_offset, sparse.count, elementSize, elementSize);
}

static bool AppendMeshInstances(const cgltf_node& source, const Matrix4& worldXform,
    std::vector<GraphNode>& graph, std::vector<MeshInstanceRequest>& requests)
{
    const auto& instancing = source.mesh_gpu_instancing;
    if (!source.mesh || !instancing.attributes_count || !instancing.attributes[0].data)
        return false;
    const size_t count = instancing.attributes[0].data->count;
    // Mesh::matrixIdx is a 16-bit index into the flattened scene graph.
    if (!count || graph.size() > UINT16_MAX || count - 1 > UINT16_MAX - graph.size())
        return false;

    const cgltf_accessor* translation = nullptr;
    const cgltf_accessor* rotation = nullptr;
    const cgltf_accessor* scale = nullptr;
    for (size_t i = 0; i < instancing.attributes_count; ++i)
    {
        const auto& attribute = instancing.attributes[i];
        const auto* accessor = attribute.data;
        if (!accessor || accessor->count != count)
            return false;
        const std::string_view semantic(attribute.name);
        if (semantic == "ROTATION")
        {
            const bool packed = accessor->normalized && (accessor->component_type == cgltf_component_type_r_8 ||
                accessor->component_type == cgltf_component_type_r_16);
            if (accessor->type != cgltf_type_vec4 || (!packed && accessor->component_type != cgltf_component_type_r_32f))
                return false;
            rotation = accessor;
        }
        else if (semantic == "TRANSLATION" || semantic == "SCALE")
        {
            if (accessor->type != cgltf_type_vec3 || accessor->component_type != cgltf_component_type_r_32f)
                return false;
            if (semantic == "TRANSLATION")
                translation = accessor;
            else
                scale = accessor;
        }
    }

    if ((translation && !IsInstanceAccessorReadable(*translation)) ||
        (rotation && !IsInstanceAccessorReadable(*rotation)) ||
        (scale && !IsInstanceAccessorReadable(*scale)))
        return false;

    for (size_t i = 0; i < count; ++i)
    {
        float t[3]{}, r[4]{0, 0, 0, 1}, s[3]{1, 1, 1};
        if ((translation && !cgltf_accessor_read_float(translation, i, t, 3)) ||
            (rotation && !cgltf_accessor_read_float(rotation, i, r, 4)) ||
            (scale && !cgltf_accessor_read_float(scale, i, s, 3)))
            return false;
        const auto index = static_cast<uint32_t>(graph.size());
        GraphNode& child = graph.emplace_back();
        child.matrixIdx = index;
        child.hasSibling = i + 1 < count || source.children_count != 0;
        child.rotation = Quaternion(XMQuaternionNormalize(XMVectorSet(r[0], r[1], r[2], r[3])));
        child.scale = XMFLOAT3(s[0], s[1], s[2]);
        child.xform = Matrix4(Matrix3(child.rotation) * Matrix3::MakeScale(child.scale), Vector3(t[0], t[1], t[2]));
        requests.push_back({ source.mesh, index, worldXform * child.xform });
    }
    return true;
}

static bool WalkGraph(ModelData& modelData, const cgltf_node* curNode, const Matrix4& xform,
    bool hasSibling, NodeMap& nodeMap, std::vector<MeshInstanceRequest>& meshRequests)
{
    auto& sceneGraph = modelData.m_SceneGraph;
    constexpr uint32_t kMaxGraphMatrixIndex = (1u << 28) - 1;
    if (sceneGraph.size() > kMaxGraphMatrixIndex)
    {
        Utility::Printf("Scene graph exceeds the 28-bit matrix index range\n");
        return false;
    }
    const auto curPos = static_cast<uint32_t>(sceneGraph.size());
    nodeMap[curNode] = curPos;
    GraphNode& node = sceneGraph.emplace_back();
    node.hasSibling = hasSibling;
    node.hasChildren = curNode->children_count > 0 || curNode->has_mesh_gpu_instancing;
	node.matrixIdx = curPos;

	if (curNode->has_matrix) {
		memcpy(&node.xform, curNode->matrix, sizeof(float) * 16);
	}
	else {
		Vector3 translation = curNode->has_translation ? Vector3(curNode->translation[0], curNode->translation[1], curNode->translation[2]) : Vector3(kOrigin);
		Vector3 scale = curNode->has_scale ? Vector3(curNode->scale[0], curNode->scale[1], curNode->scale[2]) : Vector3(kOne);
		Quaternion rotation = curNode->has_rotation ?
			Quaternion(DirectX::XMVectorSet(curNode->rotation[0], curNode->rotation[1], curNode->rotation[2], curNode->rotation[3])) :
			Quaternion(kIdentity);
		node.xform = Matrix4(Matrix3(rotation) * Matrix3::MakeScale(scale), translation);
		node.rotation = rotation;
		node.scale = XMFLOAT3(curNode->scale[0], curNode->scale[1], curNode->scale[2]);
	}

    const Matrix4 worldXform = xform * node.xform;
    if (curNode->has_mesh_gpu_instancing)
    {
        if (!AppendMeshInstances(*curNode, worldXform, sceneGraph, meshRequests))
        {
            Utility::Printf("Invalid or oversized EXT_mesh_gpu_instancing batch on node %s\n", curNode->name ? curNode->name : "(unnamed)");
            return false;
        }
    }
	else if (curNode->mesh)
	{
        if (curPos > UINT16_MAX)
        {
            Utility::Printf("Mesh node exceeds the 16-bit matrix index range\n");
            return false;
        }
        meshRequests.push_back({curNode->mesh, curPos, worldXform});
	}

	if (curNode->camera) {
		CameraData cam;
		if (curNode->camera->type == cgltf_camera_type_perspective) {
			cam.type = CameraData::kPerspective;
			cam.yfov = curNode->camera->data.perspective.yfov;
			cam.aspectRatio = curNode->camera->data.perspective.aspect_ratio;
			cam.znear = curNode->camera->data.perspective.znear;
			cam.zfar = curNode->camera->data.perspective.zfar;
		}
		cam.matrixIdx = curPos;
		modelData.m_Cameras.push_back(cam);
	}

	for (size_t i = 0; i < curNode->children_count; ++i) {
        if (!WalkGraph(modelData, curNode->children[i], worldXform, i + 1 < curNode->children_count, nodeMap, meshRequests))
            return false;
	}

	return true;
}

inline void CompileTexture(const std::wstring& basePath, const std::string& fileName, uint8_t flags)
{
    CompileTextureOnDemand(basePath + Utility::UTF8ToWideString(fileName), flags);
}

namespace
{
    uint16_t ConvertAddressMode(cgltf_wrap_mode mode)
    {
        switch (mode)
        {
        case cgltf_wrap_mode_clamp_to_edge: return static_cast<uint16_t>(D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
        case cgltf_wrap_mode_mirrored_repeat: return static_cast<uint16_t>(D3D12_TEXTURE_ADDRESS_MODE_MIRROR);
        default: return static_cast<uint16_t>(D3D12_TEXTURE_ADDRESS_MODE_WRAP);
        }
    }

    void GetTextureAddressModes(const cgltf_texture* texture, uint16_t& outAddressU, uint16_t& outAddressV)
    {
        const cgltf_sampler* sampler = texture ? texture->sampler : nullptr;
        outAddressU = ConvertAddressMode(sampler ? sampler->wrap_s : cgltf_wrap_mode_repeat);
        outAddressV = ConvertAddressMode(sampler ? sampler->wrap_t : cgltf_wrap_mode_repeat);
    }

    MaterialConstants MakeDefaultGltfMaterialConstants()
    {
        MaterialConstants matConst = {};
        matConst.baseColorFactor[0] = 1.0f;
        matConst.baseColorFactor[1] = 1.0f;
        matConst.baseColorFactor[2] = 1.0f;
        matConst.baseColorFactor[3] = 1.0f;
        matConst.emissiveFactor[0] = 0.0f;
        matConst.emissiveFactor[1] = 0.0f;
        matConst.emissiveFactor[2] = 0.0f;
        matConst.normalTextureScale = 1.0f;
        matConst.metallicFactor = 1.0f;
        matConst.roughnessFactor = 1.0f;
        matConst.flags = 0;
        matConst.TextureBindingStartIndex = 0;
        matConst.TextureBindingCount = 0;
        return matConst;
    }
}

void BuildMaterials(ModelData& model, const glTF::GltfAsset& asset)
{
	cgltf_data* data = asset.m_Data;

	model.m_TextureNames.resize(data->images_count);

	for (size_t i = 0; i < data->images_count; ++i)
	{
		if (data->images[i].uri)
			model.m_TextureNames[i] = data->images[i].uri;
		else
			model.m_TextureNames[i] = "";
	}

	std::map<std::string, uint8_t> textureOptions;
	model.m_MaterialConstants.resize(data->materials_count);
	model.m_MaterialTextureBindings.clear();
	model.m_MaterialTextureBindings.reserve(data->materials_count * MATERIAL_TEXTURE_USAGE_CORE_COUNT);

	for (size_t i = 0; i < data->materials_count; ++i)
	{
		const cgltf_material& srcMat = data->materials[i];
		MaterialConstants& matConst = model.m_MaterialConstants[i];
		matConst = MakeDefaultGltfMaterialConstants();
		const float emissiveStrength = srcMat.has_emissive_strength
			? std::max(srcMat.emissive_strength.emissive_strength, 0.0f)
			: 1.0f;
		for (int c = 0; c < 3; ++c)
			matConst.emissiveFactor[c] = std::max(srcMat.emissive_factor[c], 0.0f) * emissiveStrength;
		matConst.normalTextureScale = srcMat.normal_texture.texture ? srcMat.normal_texture.scale : 1.0f;

		// PBR parameter mapping
		const auto& pbr = srcMat.pbr_metallic_roughness;
		if (srcMat.has_pbr_metallic_roughness)
		{
			memcpy(matConst.baseColorFactor, pbr.base_color_factor, sizeof(float) * 4);
			matConst.metallicFactor = pbr.metallic_factor;
			matConst.roughnessFactor = pbr.roughness_factor;
		}

		matConst.twoSided = srcMat.double_sided;
		matConst.alphaBlend = srcMat.alpha_mode == cgltf_alpha_mode_blend;
		matConst.alphaTest = srcMat.alpha_mode == cgltf_alpha_mode_mask;
		if (matConst.alphaTest)
			matConst.alphaRef = F32ToF16(srcMat.alpha_cutoff);

		struct GltfTextureBindingSource
		{
			uint32_t Usage;
			const cgltf_texture_view* View;
			bool AlwaysEmit;
			bool IsSrgb;
		};

		const GltfTextureBindingSource sources[] = {
			{ MATERIAL_TEXTURE_USAGE_BASE_COLOR,         &pbr.base_color_texture,               true,  true  },
			{ MATERIAL_TEXTURE_USAGE_METALLIC_ROUGHNESS, &pbr.metallic_roughness_texture,       true,  false },
			{ MATERIAL_TEXTURE_USAGE_OCCLUSION,          &srcMat.occlusion_texture,             true,  false },
			{ MATERIAL_TEXTURE_USAGE_EMISSIVE,           &srcMat.emissive_texture,              true,  true  },
			{ MATERIAL_TEXTURE_USAGE_NORMAL,             &srcMat.normal_texture,                true,  false },
			{ MATERIAL_TEXTURE_USAGE_SPECULAR,           &srcMat.specular.specular_texture,     false, false },
			{ MATERIAL_TEXTURE_USAGE_SPECULAR_COLOR,     &srcMat.specular.specular_color_texture, false, true },
		};

		const uint32_t bindingStartIndex = static_cast<uint32_t>(model.m_MaterialTextureBindings.size());
		for (const GltfTextureBindingSource& src : sources)
		{
			const cgltf_texture_view& textureView = *src.View;
			const cgltf_texture* texture = textureView.texture;
			const bool hasTexture = (texture != nullptr && texture->image != nullptr);
			if (!src.AlwaysEmit && !hasTexture)
				continue;

			uint16_t addressU = static_cast<uint16_t>(D3D12_TEXTURE_ADDRESS_MODE_WRAP);
			uint16_t addressV = static_cast<uint16_t>(D3D12_TEXTURE_ADDRESS_MODE_WRAP);
			GetTextureAddressModes(texture, addressU, addressV);

			cgltf_int uvCoord = textureView.texcoord;
			if (textureView.has_transform && textureView.transform.has_texcoord)
				uvCoord = textureView.transform.texcoord;

			uint32_t textureId = MATERIAL_INVALID_TEXTURE_ID;
			uint32_t bindingFlags = MATERIAL_BINDING_FLAG_DEFAULT_TEXTURE;
			if (hasTexture)
			{
				ASSERT(uvCoord >= 0 && uvCoord <= 1,
					"Material %zu, texture usage %u: only TEXCOORD_0 and TEXCOORD_1 are supported (got %d).",
					i, src.Usage, uvCoord);

				textureId = static_cast<uint32_t>(cgltf_image_index(data, texture->image));
				bindingFlags = MATERIAL_BINDING_FLAG_NONE;
				textureOptions[model.m_TextureNames[textureId]] =
					TextureOptions(src.IsSrgb, srcMat.alpha_mode != cgltf_alpha_mode_opaque);
			}

			MaterialTextureBindingData binding = MakeMaterialTextureBindingData(
				src.Usage,
				textureId,
				addressU,
				addressV,
				uvCoord > 0 ? static_cast<uint32_t>(uvCoord) : 0u,
				bindingFlags);

			if (textureView.has_transform)
			{
				SetMaterialBindingUvTransform(
					binding,
					textureView.transform.offset[0],
					textureView.transform.offset[1],
					textureView.transform.scale[0],
					textureView.transform.scale[1],
					textureView.transform.rotation);
			}

			model.m_MaterialTextureBindings.push_back(binding);
		}

		matConst.TextureBindingStartIndex = bindingStartIndex;
		matConst.TextureBindingCount = static_cast<uint32_t>(model.m_MaterialTextureBindings.size()) - bindingStartIndex;
	}

	for (size_t i = 0; i < model.m_TextureNames.size(); ++i)
	{
		auto it = textureOptions.find(model.m_TextureNames[i]);
		if (it != textureOptions.end())
		{
			model.m_TextureOptions.push_back(it->second);
		}
		else
		{
			model.m_TextureOptions.push_back(0xFF);
		}
	}
}

void BuildAnimations(ModelData& model, const glTF::GltfAsset& asset, const NodeMap& nodeMap)
{
	cgltf_data* data = asset.m_Data;
	if (data->animations_count == 0) return;

    model.m_Animations.resize(data->animations_count);

    for (size_t i = 0; i < data->animations_count; ++i)
    {
		const cgltf_animation& srcAnim = data->animations[i];
		AnimationSet& animSet = model.m_Animations[i];
		animSet.duration = 0.0f;
		animSet.firstCurve = (uint32_t)model.m_AnimationCurves.size();
		animSet.numCurves = 0;

        for (size_t j = 0; j < srcAnim.channels_count; ++j)
        {
			const cgltf_animation_channel& channel = srcAnim.channels[j];
			const cgltf_animation_sampler& sampler = *channel.sampler;

			AnimationCurve curve{};
			auto it = nodeMap.find(channel.target_node);
			if (it != nodeMap.end())
			{
				curve.targetNode = it->second;
			}
			else
			{
				continue;
			}

			switch (channel.target_path) 
            {
			case cgltf_animation_path_type_translation: curve.targetPath = AnimationCurve::kTranslation; break;
			case cgltf_animation_path_type_rotation:    curve.targetPath = AnimationCurve::kRotation; break;
			case cgltf_animation_path_type_scale:       curve.targetPath = AnimationCurve::kScale; break;
			case cgltf_animation_path_type_weights:     curve.targetPath = AnimationCurve::kWeights; break;
			default: continue;
			}

			// Interpolation mapping
			switch (sampler.interpolation) 
            {
			case cgltf_interpolation_type_linear:       curve.interpolation = AnimationCurve::kLinear; break;
			case cgltf_interpolation_type_step:         curve.interpolation = AnimationCurve::kStep; break;
			case cgltf_interpolation_type_cubic_spline: curve.interpolation = AnimationCurve::kCubicSpline; break;
			default: curve.interpolation = AnimationCurve::kLinear; break;
			}

			// Keyframe data offset and format
			curve.keyFrameOffset = (uint32_t)model.m_AnimationKeyFrameData.size();
			curve.keyFrameFormat = AnimationCurve::kFloat;
			curve.numSegments = (float)(sampler.input->count - 1);

			// Runtime keyframes are tightly packed floats, regardless of the source format.
			const uint32_t numComps = static_cast<uint32_t>(cgltf_num_components(sampler.output->type));
			curve.keyFrameStride = numComps;

			// Extract timestamps to compute duration
			std::vector<float> times(sampler.input->count);
			cgltf_accessor_unpack_floats(sampler.input, times.data(), times.size());
			curve.startTime = times.front();
			float endTime = times.back();
			if (endTime - curve.startTime < 1e-6f)
				curve.rangeScale = 0.0f;
			else
				curve.rangeScale = curve.numSegments / (endTime - curve.startTime);
			animSet.duration = std::max(animSet.duration, endTime);

			std::vector<float> keyFrames(sampler.output->count * numComps);
			const size_t decodedCount =
				cgltf_accessor_unpack_floats(sampler.output, keyFrames.data(), keyFrames.size());
			ASSERT(decodedCount == keyFrames.size(), "Failed to decode animation keyframes.");

			const size_t dataSize = keyFrames.size() * sizeof(float);
			const size_t currentByteSize = model.m_AnimationKeyFrameData.size();
			model.m_AnimationKeyFrameData.resize(currentByteSize + dataSize);
			memcpy(model.m_AnimationKeyFrameData.data() + currentByteSize, keyFrames.data(), dataSize);

			model.m_AnimationCurves.push_back(curve);
			animSet.numCurves++;
        }
    }
}

static bool BuildSkins(ModelData& model, const glTF::GltfAsset& asset, const NodeMap& nodeMap)
{
	cgltf_data* data = asset.m_Data;

	for (size_t i = 0; i < data->skins_count; ++i)
	{
		const cgltf_skin& skin = data->skins[i];

        // Append remapped joint indices
		for (size_t j = 0; j < skin.joints_count; ++j)
		{
			cgltf_node* joint = skin.joints[j];
			auto it = nodeMap.find(joint);
			if (it != nodeMap.end())
			{
				if (it->second > UINT16_MAX)
				{
					Utility::Printf("Skin joint exceeds the 16-bit matrix index range\n");
					return false;
				}
				model.m_JointIndices.push_back(static_cast<uint16_t>(it->second));
			}
			else
			{
				model.m_JointIndices.push_back(0);
				Utility::Printf("Error: Skin joint not found in scene graph.\n");
			}
		}

		if (skin.inverse_bind_matrices) 
		{
			size_t count = skin.inverse_bind_matrices->count;
			std::vector<float> buffer(count * 16);
			cgltf_accessor_unpack_floats(skin.inverse_bind_matrices, buffer.data(), buffer.size());

			Matrix4* matBuffer = (Matrix4*)buffer.data();
			for (size_t k = 0; k < skin.joints_count; ++k)
			{
				if (k < count)
					model.m_JointIBMs.push_back(matBuffer[k]);
				else
					model.m_JointIBMs.push_back(Matrix4(kIdentity));
			}
		}
		else 
		{
			model.m_JointIBMs.insert(model.m_JointIBMs.end(), skin.joints_count, Matrix4(kIdentity));
		}
    }

    return true;
}

bool Renderer::BuildModel(ModelData& model, const glTF::GltfAsset& asset, GlobalStreamingContext& streamCtx, int sceneIdx)
{
	cgltf_data* data = asset.m_Data;
    if (!data)
        return false;

    BuildMaterials(model, asset);

    // Generate scene graph and meshes
	model.m_SceneGraph.reserve(data->nodes_count);

	NodeMap nodeMap;
	MeshCache meshCache;

	const cgltf_scene* scene = sceneIdx < 0 ? data->scene : &data->scenes[sceneIdx];
	if (scene == nullptr)
		return false;

    std::vector<unsigned char> bufferMemory;

    model.m_BoundingSphere = BoundingSphere(kZero);
    model.m_BoundingBox = AxisAlignedBox(kZero);

	std::vector<MeshInstanceRequest> meshRequests;
	meshRequests.reserve(data->nodes_count); // Reserve capacity estimate

	// Traverse scene root nodes
	for (size_t i = 0; i < scene->nodes_count; ++i)
	{
        if (!WalkGraph(model, scene->nodes[i], Matrix4(kIdentity), i + 1 < scene->nodes_count, nodeMap, meshRequests))
            return false;
	}
    if (!BuildSkins(model, asset, nodeMap))
        return false;

	uint16_t defaultMaterialIdx = 0;
	bool hasPrimitiveWithoutMaterial = false;
	for (const auto& req : meshRequests)
	{
		if (!req.mesh)
			continue;
		for (size_t p = 0; p < req.mesh->primitives_count; ++p)
		{
			if (req.mesh->primitives[p].material == nullptr)
			{
				hasPrimitiveWithoutMaterial = true;
				break;
			}
		}
		if (hasPrimitiveWithoutMaterial)
			break;
	}

	if (hasPrimitiveWithoutMaterial)
	{
		if (model.m_MaterialConstants.size() >= 0x8000)
		{
			Utility::Printf("Error: Cannot append default glTF material; material count exceeds 15-bit index limit.\n");
			return false;
		}
		defaultMaterialIdx = static_cast<uint16_t>(model.m_MaterialConstants.size());
		model.m_MaterialConstants.push_back(MakeDefaultGltfMaterialConstants());
	}

	// Compile geometry in parallel (heavy lifting)
	if (!meshRequests.empty())
	{
		if (!ParallelCompileMeshes(model, meshCache, data, meshRequests, defaultMaterialIdx, streamCtx))
			return false;
	}
	Utility::Printf("Total triangles built: %llu\n", model.m_TriangleCount);

	// Instantiate and compute bounds
	if (!meshRequests.empty())
	{
		BoundingSphere modelBSphere(kZero);
		AxisAlignedBox modelBBox(kZero);

		for (const auto& req : meshRequests)
		{
			auto it = meshCache.find(req.mesh);
			if (it == meshCache.end()) continue; // Should not happen

			const CompiledMeshData& cachedMesh = it->second;

			InstantiateMesh(model, cachedMesh, req.nodeIndex);

			BoundingSphere lsSphere = cachedMesh.boundsLS;
			Vector3 worldCenter = Vector3(req.worldXform * lsSphere.GetCenter());

			Vector3 xAxis = Vector3(req.worldXform.GetX().GetX(), req.worldXform.GetX().GetY(), req.worldXform.GetX().GetZ());
			Vector3 yAxis = Vector3(req.worldXform.GetY().GetX(), req.worldXform.GetY().GetY(), req.worldXform.GetY().GetZ());
			Vector3 zAxis = Vector3(req.worldXform.GetZ().GetX(), req.worldXform.GetZ().GetY(), req.worldXform.GetZ().GetZ());
			float maxScale = std::max(std::max((float)Length(xAxis), (float)Length(yAxis)), (float)Length(zAxis));

			BoundingSphere worldSphere(worldCenter, lsSphere.GetRadius() * maxScale);
			modelBSphere = modelBSphere.Union(worldSphere);

			AxisAlignedBox lsBox = cachedMesh.bboxLS;
			Vector3 minP = lsBox.GetMin();
			Vector3 maxP = lsBox.GetMax();
			Vector3 corners[8] = {
				{minP.GetX(), minP.GetY(), minP.GetZ()}, {minP.GetX(), minP.GetY(), maxP.GetZ()},
				{minP.GetX(), maxP.GetY(), minP.GetZ()}, {minP.GetX(), maxP.GetY(), maxP.GetZ()},
				{maxP.GetX(), minP.GetY(), minP.GetZ()}, {maxP.GetX(), minP.GetY(), maxP.GetZ()},
				{maxP.GetX(), maxP.GetY(), minP.GetZ()}, {maxP.GetX(), maxP.GetY(), maxP.GetZ()}
			};
			for (int k = 0; k < 8; ++k) modelBBox.AddPoint(Vector3(req.worldXform * corners[k]));
		}

		model.m_BoundingSphere = modelBSphere;
		model.m_BoundingBox = modelBBox;
	}
    BuildAnimations(model, asset, nodeMap);

    return true;
}

bool Renderer::FinalizeGeometryPacking(ModelData& data, GlobalStreamingContext& streamCtx)
{
    std::string error;
    std::vector<uint8_t> roots;
    auto fail = [&](const std::string& message) {
        Utility::Printf("Geometry packing failed: %s\n", message.c_str());
        return false;
    };
    // The existing hierarchy POD encodes GroupId in 24 bits and child indices in 27 bits.
    if (data.m_GroupInfos.size() > (1u << 24) || data.m_Nodes.size() > (1u << 27))
        return fail("Geometry exceeds the existing hierarchy index limits");
    if (!BuildRootGroupMask(data.m_Nodes, static_cast<uint32_t>(data.m_GroupInfos.size()), roots, error))
        return fail(error);
    if (streamCtx.PendingWrites.size() != data.m_GroupInfos.size())
        return fail("Source job count differs from group count");
    std::vector<GeometryPackingGroup> groups;
    groups.reserve(streamCtx.PendingWrites.size());
    uint64_t rootPayload = 0, ordinaryPayload = 0;
    uint32_t rootGroups = 0;
    for (const auto& job : streamCtx.PendingWrites)
    {
        if (job.GroupId >= roots.size() || job.TempSourcePath.empty() ||
            job.SizeBytes != data.m_GroupInfos[job.GroupId].SizeBytes ||
            job.SourceOffset > uint64_t(INT64_MAX) - job.SizeBytes)
            return fail("Invalid source job for GroupId " + std::to_string(job.GroupId));
        const bool root = roots[job.GroupId] != 0;
        groups.push_back({job.GroupId, job.SizeBytes, root});
        if (root) { rootPayload += job.SizeBytes; ++rootGroups; }
        else ordinaryPayload += job.SizeBytes;
    }
    if (!groups.empty() && !rootGroups)
        return fail("Nonempty geometry has no root groups");
    GeometryPageLayout layout;
    if (!BuildGeometryPageLayout(groups, kPageSizeInBytes, layout, error)) return fail(error);
    for (size_t id = 0; id < layout.Groups.size(); ++id)
    {
        data.m_GroupInfos[id].PageIndex = layout.Groups[id].PageIndex;
        data.m_GroupInfos[id].OffsetInPage = layout.Groups[id].OffsetInPage;
    }
    data.m_Pages = std::move(layout.Pages);
    data.m_PageGroupIndices = std::move(layout.PageGroupIndices);
    data.m_RootPageCount = layout.RootPageCount;
    const uint64_t rootAllocated = uint64_t(data.m_RootPageCount) * kPageSizeInBytes;
    const size_t ordinaryPages = data.m_Pages.size() - data.m_RootPageCount;
    Utility::Printf("Geometry packing: groups=%zu rootGroups=%u rootPages=%u rootPayloadBytes=%llu "
        "rootAllocatedPageBytes=%llu rootPaddingBytes=%llu rootCollateralBytes=0 ordinaryPages=%zu ordinaryFill=%.2f%%\n",
        groups.size(), rootGroups, data.m_RootPageCount, rootPayload, rootAllocated,
        rootAllocated - rootPayload, ordinaryPages,
        ordinaryPages ? 100.0 * ordinaryPayload / (uint64_t(ordinaryPages) * kPageSizeInBytes) : 0.0);
    return true;
}

bool Renderer::SaveModel(const std::wstring& filePath, const ModelData& data, GlobalStreamingContext& streamCtx)
{
    // The directory is produced by FinalizeGeometryPacking before saving.
    FileHeader header{};
    if (data.m_TextureOptions.size() != data.m_TextureNames.size() ||
        data.m_JointIBMs.size() != data.m_JointIndices.size())
    {
        Utility::Printf("Invalid model metadata array lengths\n");
        return false;
    }
    for (const MaterialConstants& matConst : data.m_MaterialConstants)
    {
        if (matConst.TextureBindingStartIndex > data.m_MaterialTextureBindings.size() ||
            matConst.TextureBindingCount > data.m_MaterialTextureBindings.size() - matConst.TextureBindingStartIndex)
        {
            Utility::Printf("Invalid material binding range\n");
            return false;
        }
    }
    std::memcpy(header.id, "MINI", 4);
    header.version = CURRENT_MINI_FILE_VERSION;
    header.pageSizeInBytes = kPageSizeInBytes;
    header.rootPageCount = data.m_RootPageCount;
	auto CleanupTempFiles = [&]()
		{
			if (streamCtx.TempFilesToClean.empty() && streamCtx.TempDirectory.empty()) return;
			Utility::Printf("Cleaning up remaining temp files...\n");
			streamCtx.CleanupTempFiles();
		};

	auto CheckedU32 = [&](size_t value, const char* label, uint32_t& out) -> bool
		{
			if (value > std::numeric_limits<uint32_t>::max())
			{
				Utility::Printf("Error: %s count overflow.\n", label);
				return false;
			}
			out = static_cast<uint32_t>(value);
			return true;
		};

	if (!CheckedU32(data.m_SceneGraph.size(), "Scene graph node", header.numNodes)) { CleanupTempFiles(); return false; }
	if (!CheckedU32(data.m_Meshes.size(), "Mesh", header.numMeshes)) { CleanupTempFiles(); return false; }
	if (!CheckedU32(data.m_MaterialConstants.size(), "Material", header.numMaterials)) { CleanupTempFiles(); return false; }
	if (!CheckedU32(data.m_MaterialTextureBindings.size(), "Material texture binding", header.numMaterialBindings)) { CleanupTempFiles(); return false; }
	if (!CheckedU32(data.m_TextureNames.size(), "Texture", header.numTextures)) { CleanupTempFiles(); return false; }

	// Cluster data
	if (!CheckedU32(data.m_GroupInfos.size(), "Group", header.groupCount)) { CleanupTempFiles(); return false; }
	if (!CheckedU32(data.m_Nodes.size(), "Hierarchy node", header.hierarchyNodeCount)) { CleanupTempFiles(); return false; }
	if (!CheckedU32(data.m_Pages.size(), "Page", header.pageCount)) { CleanupTempFiles(); return false; }

	uint64_t stringTableSize = 0;
	for (const std::string& str : data.m_TextureNames)
	{
		const uint64_t add = static_cast<uint64_t>(str.size()) + 1u;
		if (add > UINT32_MAX || stringTableSize > UINT32_MAX - add)
		{
			Utility::Printf("Error: Texture string table size overflow.\n");
			CleanupTempFiles();
			return false;
		}
		stringTableSize += add;
	}
	header.stringTableSize = static_cast<uint32_t>(stringTableSize);

	if (!CheckedU32(data.m_AnimationCurves.size(), "Animation curve", header.numAnimationCurves)) { CleanupTempFiles(); return false; }
	if (!CheckedU32(data.m_Animations.size(), "Animation", header.numAnimations)) { CleanupTempFiles(); return false; }
	if (!CheckedU32(data.m_JointIndices.size(), "Joint", header.numJoints)) { CleanupTempFiles(); return false; }
	if (!CheckedU32(data.m_Cameras.size(), "Camera", header.numCameras)) { CleanupTempFiles(); return false; }
	if (!CheckedU32(data.m_AnimationKeyFrameData.size(), "Animation key frame data", header.keyFrameDataSize)) { CleanupTempFiles(); return false; }

    header.boundingSphere[0] = data.m_BoundingSphere.GetCenter().GetX();
    header.boundingSphere[1] = data.m_BoundingSphere.GetCenter().GetY();
    header.boundingSphere[2] = data.m_BoundingSphere.GetCenter().GetZ();
    header.boundingSphere[3] = data.m_BoundingSphere.GetRadius();
    header.minPos[0] = data.m_BoundingBox.GetMin().GetX();
    header.minPos[1] = data.m_BoundingBox.GetMin().GetY();
    header.minPos[2] = data.m_BoundingBox.GetMin().GetZ();
    header.maxPos[0] = data.m_BoundingBox.GetMax().GetX();
    header.maxPos[1] = data.m_BoundingBox.GetMax().GetY();
    header.maxPos[2] = data.m_BoundingBox.GetMax().GetZ();

	// -------------------------------------------------------------
	// Compute total size of header and metadata
	// -------------------------------------------------------------
	uint64_t metadataSize = sizeof(FileHeader);
	auto AddSize = [&](uint64_t add, const char* label) -> bool
		{
			if (add > std::numeric_limits<uint64_t>::max() - metadataSize)
			{
				Utility::Printf("Error: %s size overflow.\n", label);
				return false;
			}
			metadataSize += add;
			return true;
		};

	if (!AddSize(static_cast<uint64_t>(header.numNodes) * sizeof(GraphNode), "Scene graph")) { CleanupTempFiles(); return false; }
	for (const Mesh* mesh : data.m_Meshes)
	{
		if (!mesh || mesh->numDraws == 0)
		{
			Utility::Printf("Error: Mesh with zero draws encountered during save.\n");
			CleanupTempFiles();
			return false;
		}
		const uint64_t meshSize = sizeof(Mesh) + static_cast<uint64_t>(mesh->numDraws - 1) * sizeof(Mesh::Draw);
		if (!AddSize(meshSize, "Mesh data")) { CleanupTempFiles(); return false; }
	}
	if (!AddSize(static_cast<uint64_t>(header.numMaterials) * sizeof(MaterialConstants), "Material constants")) { CleanupTempFiles(); return false; }
	if (!AddSize(static_cast<uint64_t>(header.numMaterialBindings) * sizeof(MaterialTextureBindingData), "Material texture bindings")) { CleanupTempFiles(); return false; }
	if (!AddSize(header.stringTableSize, "Texture names")) { CleanupTempFiles(); return false; }
	if (!AddSize(static_cast<uint64_t>(header.numTextures) * sizeof(uint8_t), "Texture options")) { CleanupTempFiles(); return false; }
	if (header.numAnimations > 0) {
		if (!AddSize(header.keyFrameDataSize, "Animation keyframes")) { CleanupTempFiles(); return false; }
		if (!AddSize(static_cast<uint64_t>(header.numAnimationCurves) * sizeof(AnimationCurve), "Animation curves")) { CleanupTempFiles(); return false; }
		if (!AddSize(static_cast<uint64_t>(header.numAnimations) * sizeof(AnimationSet), "Animation sets")) { CleanupTempFiles(); return false; }
	}
	if (header.numJoints) {
		if (!AddSize(static_cast<uint64_t>(header.numJoints) * sizeof(uint16_t), "Joint indices")) { CleanupTempFiles(); return false; }
		if (!AddSize(static_cast<uint64_t>(header.numJoints) * sizeof(Matrix4), "Joint matrices")) { CleanupTempFiles(); return false; }
	}
	if (header.numCameras) {
		if (!AddSize(static_cast<uint64_t>(header.numCameras) * sizeof(CameraData), "Cameras")) { CleanupTempFiles(); return false; }
	}
	if (header.groupCount > 0 && !AddSize(static_cast<uint64_t>(header.groupCount) * sizeof(GroupMetadata), "Group metadata")) { CleanupTempFiles(); return false; }
	if (header.hierarchyNodeCount > 0 && !AddSize(static_cast<uint64_t>(header.hierarchyNodeCount) * sizeof(HierarchyNode), "Hierarchy nodes")) { CleanupTempFiles(); return false; }
	if (header.pageCount > 0 && !AddSize(static_cast<uint64_t>(header.pageCount) * sizeof(PageMetadata), "Page metadata")) { CleanupTempFiles(); return false; }
	if (!AddSize(uint64_t(header.groupCount) * sizeof(uint32_t), "Page group references")) { CleanupTempFiles(); return false; }
	if (header.pageCount > 0 && !AddSize(static_cast<uint64_t>(header.pageCount) * sizeof(PageCompressionInfo), "Page compression info")) { CleanupTempFiles(); return false; }

	// Compute geometry blob offset
	const uint32_t pageSize = Renderer::kPageSizeInBytes;
	const uint64_t geometryBlobOffset = metadataSize;
	const uint64_t uncompressedSize = uint64_t(header.pageCount) * pageSize;

	header.geometryBlobOffset = geometryBlobOffset;
	header.geometryBlobSize = 0;
	header.geometryUncompressedSize = uncompressedSize;
	header.geometryCompressionType = Renderer::kGeometryCompressionLZ4;

	std::vector<PageCompressionInfo> pageCompressionInfos;
	if (header.pageCount > 0)
		pageCompressionInfos.resize(header.pageCount);

	// -------------------------------------------------------------
	// Stream header + metadata + compressed pages to a staging file via WriteFile
	// (no MapViewOfFile, no worst-case pre-allocation, bounded in-flight memory)
	// -------------------------------------------------------------
	uint64_t maxPerPage = 0;
	if (header.pageCount > 0)
	{
		maxPerPage = static_cast<uint64_t>(LZ4_compressBound((int)pageSize));
		if (maxPerPage == 0)
		{
			Utility::Printf("Error: Invalid LZ4 page compression bound.\n");
			CleanupTempFiles();
			return false;
		}
	}

	const std::wstring stagingPath = filePath + L".building";
	HANDLE hFile = INVALID_HANDLE_VALUE;

	auto CleanupFileHandles = [&]()
		{
			if (hFile != INVALID_HANDLE_VALUE)
			{
				CloseHandle(hFile);
				hFile = INVALID_HANDLE_VALUE;
			}
			DeleteFileW(stagingPath.c_str());
		};

	hFile = CreateFileW(
		stagingPath.c_str(),
		GENERIC_READ | GENERIC_WRITE,
		0,
		nullptr,
		CREATE_ALWAYS,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
		nullptr);
	if (hFile == INVALID_HANDLE_VALUE)
	{
		Utility::Printf("Error: Failed to create output staging file (Win32 error %lu).\n", GetLastError());
		CleanupTempFiles();
		return false;
	}

	constexpr size_t kWriteBufferBytes = 8u * 1024u * 1024u; // 8 MB sequential write buffer
	BufferedFileWriter writer(hFile, kWriteBufferBytes);

	// Write header with zeroed magic first; real header is written back after all data flushes.
	FileHeader placeholderHeader = header;
	std::memset(placeholderHeader.id, 0, sizeof(placeholderHeader.id));

	bool metadataOk = true;
	auto WriteMeta = [&](const void* src, size_t size)
		{
			if (metadataOk && size > 0)
				metadataOk = writer.Write(src, size);
		};

	WriteMeta(&placeholderHeader, sizeof(FileHeader));
	WriteMeta(data.m_SceneGraph.data(), header.numNodes * sizeof(GraphNode));
	for (const Mesh* mesh : data.m_Meshes)
	{
		const size_t meshSize = sizeof(Mesh) + sizeof(Mesh::Draw) * (mesh->numDraws - 1);
		WriteMeta(mesh, meshSize);
	}
	WriteMeta(data.m_MaterialConstants.data(), header.numMaterials * sizeof(MaterialConstants));
	WriteMeta(data.m_MaterialTextureBindings.data(), header.numMaterialBindings * sizeof(MaterialTextureBindingData));
	for (uint32_t i = 0; i < header.numTextures; ++i)
	{
		const std::string& str = data.m_TextureNames[i];
		WriteMeta(str.c_str(), str.size() + 1);
	}
	WriteMeta(data.m_TextureOptions.data(), header.numTextures * sizeof(uint8_t));

	if (header.numAnimations > 0)
	{
		WriteMeta(data.m_AnimationKeyFrameData.data(), header.keyFrameDataSize);
		WriteMeta(data.m_AnimationCurves.data(), header.numAnimationCurves * sizeof(AnimationCurve));
		WriteMeta(data.m_Animations.data(), header.numAnimations * sizeof(AnimationSet));
	}
	if (header.numJoints)
	{
		WriteMeta(data.m_JointIndices.data(), header.numJoints * sizeof(uint16_t));
		WriteMeta(data.m_JointIBMs.data(), header.numJoints * sizeof(Matrix4));
	}
	if (header.numCameras)
	{
		WriteMeta(data.m_Cameras.data(), header.numCameras * sizeof(CameraData));
	}
	if (header.groupCount > 0) WriteMeta(data.m_GroupInfos.data(), header.groupCount * sizeof(GroupMetadata));
	if (header.hierarchyNodeCount > 0) WriteMeta(data.m_Nodes.data(), header.hierarchyNodeCount * sizeof(HierarchyNode));
	if (header.pageCount > 0) WriteMeta(data.m_Pages.data(), header.pageCount * sizeof(PageMetadata));

	WriteMeta(data.m_PageGroupIndices.data(), uint64_t(header.groupCount) * sizeof(uint32_t));

	uint64_t pageCompressionInfoOffset = 0;
	if (header.pageCount > 0)
	{
		pageCompressionInfoOffset = writer.TotalWritten();
		if (metadataOk)
			metadataOk = writer.WriteZeros(static_cast<uint64_t>(header.pageCount) * sizeof(PageCompressionInfo));
	}

	if (!metadataOk || !writer.Flush())
	{
		Utility::Printf("Error: Failed to write model metadata (Win32 error %lu).\n", GetLastError());
		CleanupFileHandles();
		CleanupTempFiles();
		return false;
	}

	if (writer.TotalWritten() != geometryBlobOffset)
	{
		Utility::Printf("Error: Metadata size mismatch.\n");
		CleanupFileHandles();
		CleanupTempFiles();
		return false;
	}

	// -------------------------------------------------------------
	// Compress geometry pages in parallel with bounded recycled buffers,
	// stream sequentially to disk on this thread, and delete temp files
	// as soon as their last referencing page finishes reading.
	// -------------------------------------------------------------
	uint64_t compressedWriteOffset = 0;
	if (header.pageCount > 0)
	{
		const uint32_t pageCount = header.pageCount;

		// FinalizeGeometryPacking guarantees one source job per GroupId.
		std::vector<uint32_t> jobIndices(header.groupCount, UINT32_MAX);
		for (uint32_t index = 0; index < streamCtx.PendingWrites.size(); ++index)
		{
			const auto& job = streamCtx.PendingWrites[index];
			if (job.GroupId >= header.groupCount)
			{
				Utility::Printf("Error: Invalid GroupId %u in PendingWrites.\n", job.GroupId);
				CleanupFileHandles();
				CleanupTempFiles();
				return false;
			}
			jobIndices[job.GroupId] = index;
		}

		// Map cleanable temp files to indices and count group references so each
		// NYX_TASK_*.tmp file can be deleted immediately once all its pages are read.
		std::vector<std::wstring> cleanFilePaths;
		cleanFilePaths.reserve(streamCtx.TempFilesToClean.size());
		std::unordered_map<std::wstring, int32_t> cleanPathToIndex;
		cleanPathToIndex.reserve(streamCtx.TempFilesToClean.size());
		for (const auto& path : streamCtx.TempFilesToClean)
		{
			if (path.empty()) continue;
			const int32_t nextIdx = static_cast<int32_t>(cleanFilePaths.size());
			if (cleanPathToIndex.emplace(path, nextIdx).second)
				cleanFilePaths.push_back(path);
		}

		std::vector<int32_t> jobCleanIdx(streamCtx.PendingWrites.size(), -1);
		for (size_t i = 0; i < streamCtx.PendingWrites.size(); ++i)
		{
			auto it = cleanPathToIndex.find(streamCtx.PendingWrites[i].TempSourcePath);
			if (it != cleanPathToIndex.end())
				jobCleanIdx[i] = it->second;
		}

		std::unique_ptr<std::atomic<uint32_t>[]> remainingGroupRefs;
		if (!cleanFilePaths.empty())
		{
			remainingGroupRefs = std::make_unique<std::atomic<uint32_t>[]>(cleanFilePaths.size());
			for (size_t i = 0; i < cleanFilePaths.size(); ++i)
				remainingGroupRefs[i].store(0, std::memory_order_relaxed);

			for (uint32_t p = 0; p < pageCount; ++p)
			{
				const uint32_t firstRef = data.m_Pages[p].FirstGroupRef;
				const uint32_t endRef = firstRef + data.m_Pages[p].GroupCount;
				for (uint32_t ref = firstRef; ref < endRef; ++ref)
				{
					const uint32_t groupId = data.m_PageGroupIndices[ref];
					const uint32_t jobIdx = jobIndices[groupId];
					if (jobIdx == UINT32_MAX)
					{
						Utility::Printf("Error: Missing PendingGroupWrite for GroupId %u.\n", groupId);
						CleanupFileHandles();
						CleanupTempFiles();
						return false;
					}
					const int32_t cleanIdx = jobCleanIdx[jobIdx];
					if (cleanIdx >= 0)
						remainingGroupRefs[cleanIdx].fetch_add(1, std::memory_order_relaxed);
				}
			}

			// Delete any empty/unreferenced temp files right away.
			for (size_t i = 0; i < cleanFilePaths.size(); ++i)
			{
				if (remainingGroupRefs[i].load(std::memory_order_relaxed) == 0)
					DeleteFileW(cleanFilePaths[i].c_str());
			}
		}

		struct CompressedPageSlot
		{
			uint32_t PageIndex = 0;
			uint32_t CompressedSize = 0;
			std::vector<char> Buffer;
		};

		const uint32_t workerCount = std::max(1u, std::min<uint32_t>(pageCount, static_cast<uint32_t>(GetBuildWorkerCount(16))));
		const size_t queueCapacity = std::max<size_t>(static_cast<size_t>(workerCount) * 4u, 64u);

		std::deque<CompressedPageSlot> freeSlots;
		std::deque<CompressedPageSlot> readySlots;
		for (size_t i = 0; i < queueCapacity; ++i)
		{
			CompressedPageSlot slot;
			slot.Buffer.resize(static_cast<size_t>(maxPerPage));
			freeSlots.push_back(std::move(slot));
		}

		std::mutex queueMutex;
		std::condition_variable cvFree;
		std::condition_variable cvReady;
		std::atomic<uint32_t> nextPageIdx{ 0 };
		std::atomic<bool> hadError{ false };
		uint32_t activeWorkers = workerCount;

		auto SignalError = [&]()
			{
				hadError.store(true, std::memory_order_release);
				{
					std::lock_guard<std::mutex> lock(queueMutex);
				}
				cvFree.notify_all();
				cvReady.notify_all();
			};

		Utility::Printf("Compressing & streaming geometry pages (Total: %llu MB, %u workers, %zu-slot queue)...\n",
			uncompressedSize / (1024 * 1024), workerCount, queueCapacity);

		std::vector<std::thread> workers;
		workers.reserve(workerCount);
		for (uint32_t w = 0; w < workerCount; ++w)
		{
			workers.emplace_back([&]()
				{
					// Thread-local reusable buffers: allocated once per worker thread.
					std::vector<uint8_t> pageBuffer(pageSize, 0);
					std::vector<std::pair<int32_t, uint32_t>> pageFileUses;
					pageFileUses.reserve(16);

					HANDLE hSource = INVALID_HANDLE_VALUE;
					int32_t cachedCleanIdx = -1;
					const std::wstring* currentSource = nullptr;

					auto CloseCachedSource = [&]()
						{
							if (hSource != INVALID_HANDLE_VALUE)
							{
								CloseHandle(hSource);
								hSource = INVALID_HANDLE_VALUE;
							}
							cachedCleanIdx = -1;
							currentSource = nullptr;
						};

					while (!hadError.load(std::memory_order_acquire))
					{
						const uint32_t pageIdx = nextPageIdx.fetch_add(1, std::memory_order_relaxed);
						if (pageIdx >= pageCount)
							break;

						bool pageError = false;
						uint32_t initializedEnd = 0;
						pageFileUses.clear();

						const uint32_t firstRef = data.m_Pages[pageIdx].FirstGroupRef;
						const uint32_t endRef = firstRef + data.m_Pages[pageIdx].GroupCount;
						for (uint32_t ref = firstRef; ref < endRef; ++ref)
						{
							const uint32_t groupId = data.m_PageGroupIndices[ref];
							const uint32_t jobIdx = jobIndices[groupId];
							if (jobIdx == UINT32_MAX)
							{
								pageError = true;
								break;
							}
							const auto& job = streamCtx.PendingWrites[jobIdx];
							const uint32_t offsetInPage = data.m_GroupInfos[groupId].OffsetInPage;
							if (offsetInPage > pageSize || job.SizeBytes > pageSize - offsetInPage)
							{
								pageError = true;
								break;
							}

							if (offsetInPage > initializedEnd)
								std::memset(pageBuffer.data() + initializedEnd, 0, offsetInPage - initializedEnd);

							uint8_t* pDest = pageBuffer.data() + offsetInPage;

							// Adjacent groups usually share a source file. Open with FILE_SHARE_DELETE
							// so incremental deletion never fails with sharing violations.
							if (!currentSource || *currentSource != job.TempSourcePath)
							{
								CloseCachedSource();
								hSource = CreateFileW(
									job.TempSourcePath.c_str(),
									GENERIC_READ,
									FILE_SHARE_READ | FILE_SHARE_DELETE,
									nullptr,
									OPEN_EXISTING,
									FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
									nullptr);
								if (hSource == INVALID_HANDLE_VALUE)
								{
									Utility::Printf("Error: Failed to open temp file %s for reading (Win32 error %lu).\n",
										Utility::WideStringToUTF8(job.TempSourcePath).c_str(), GetLastError());
									pageError = true;
									break;
								}
								currentSource = &job.TempSourcePath;
								cachedCleanIdx = jobCleanIdx[jobIdx];
							}

							if (!ReadExactBytesAt(hSource, job.SourceOffset, pDest, job.SizeBytes))
							{
								Utility::Printf("Error: Failed to read data from temp file %s (Win32 error %lu).\n",
									Utility::WideStringToUTF8(job.TempSourcePath).c_str(), GetLastError());
								pageError = true;
								break;
							}

							initializedEnd = std::max(initializedEnd, offsetInPage + static_cast<uint32_t>(job.SizeBytes));

							const int32_t cleanIdx = jobCleanIdx[jobIdx];
							if (cleanIdx >= 0)
							{
								if (!pageFileUses.empty() && pageFileUses.back().first == cleanIdx)
								{
									++pageFileUses.back().second;
								}
								else
								{
									bool found = false;
									for (auto& entry : pageFileUses)
									{
										if (entry.first == cleanIdx)
										{
											++entry.second;
											found = true;
											break;
										}
									}
									if (!found)
										pageFileUses.emplace_back(cleanIdx, 1u);
								}
							}

							if (job.SizeBytes >= sizeof(GroupHeader))
							{
								auto* gHeader = reinterpret_cast<GroupHeader*>(pDest);
								if (uint64_t(gHeader->MeshletCount) * sizeof(MeshletHeader) > job.SizeBytes - sizeof(GroupHeader))
								{
									pageError = true;
									break;
								}
								auto* mHeaders = reinterpret_cast<MeshletHeader*>(pDest + sizeof(GroupHeader));
								for (uint32_t m = 0; m < gHeader->MeshletCount; ++m)
								{
									if (mHeaders[m].RefineGroupIndex != 0xFFFFFFFF)
									{
										const uint64_t patched = uint64_t(mHeaders[m].RefineGroupIndex) + job.BaseGroupIndexPatchValue;
										if (patched >= header.groupCount)
										{
											pageError = true;
											break;
										}
										mHeaders[m].RefineGroupIndex = static_cast<uint32_t>(patched);
									}
								}
								if (pageError)
									break;
							}
							else
							{
								pageError = true;
								break;
							}
						}

						if (pageError)
						{
							Utility::Printf("Error: Invalid source data or refinement reference on page %u\n", pageIdx);
							SignalError();
							break;
						}

						// Zero only the trailing padding bytes not overwritten by groups.
						if (initializedEnd < pageSize)
							std::memset(pageBuffer.data() + initializedEnd, 0, pageSize - initializedEnd);

						// Release source file refcounts and delete completed temp files immediately
						// to cut peak disk usage during large scene builds.
						if (remainingGroupRefs)
						{
							for (const auto& [cleanIdx, usedCount] : pageFileUses)
							{
								const uint32_t prev = remainingGroupRefs[cleanIdx].fetch_sub(usedCount, std::memory_order_acq_rel);
								if (prev == usedCount)
								{
									if (cachedCleanIdx == cleanIdx)
										CloseCachedSource();
									DeleteFileW(cleanFilePaths[cleanIdx].c_str());
								}
							}
							if (cachedCleanIdx >= 0 &&
								remainingGroupRefs[cachedCleanIdx].load(std::memory_order_acquire) == 0)
							{
								CloseCachedSource();
							}
						}

						// Acquire a recycled compressed buffer slot (backpressure when writer is busy).
						CompressedPageSlot slot;
						{
							std::unique_lock<std::mutex> lock(queueMutex);
							cvFree.wait(lock, [&]() {
								return !freeSlots.empty() || hadError.load(std::memory_order_acquire);
							});
							if (hadError.load(std::memory_order_acquire))
								break;
							slot = std::move(freeSlots.front());
							freeSlots.pop_front();
						}

						const int compressedSize = LZ4_compress_default(
							reinterpret_cast<const char*>(pageBuffer.data()),
							slot.Buffer.data(),
							static_cast<int>(pageSize),
							static_cast<int>(slot.Buffer.size()));
						if (compressedSize <= 0 || static_cast<uint64_t>(compressedSize) > maxPerPage)
						{
							Utility::Printf("Error: LZ4 compression failed on page %u.\n", pageIdx);
							{
								std::lock_guard<std::mutex> lock(queueMutex);
								freeSlots.push_back(std::move(slot));
							}
							SignalError();
							break;
						}

						slot.PageIndex = pageIdx;
						slot.CompressedSize = static_cast<uint32_t>(compressedSize);

						{
							std::lock_guard<std::mutex> lock(queueMutex);
							readySlots.push_back(std::move(slot));
						}
						cvReady.notify_one();
					}

					CloseCachedSource();

					{
						std::lock_guard<std::mutex> lock(queueMutex);
						--activeWorkers;
					}
					cvReady.notify_all();
				});
		}

		// Dedicated sequential writer loop on the calling thread.
		uint32_t completedPages = 0;
		const uint32_t reportStep = std::max(1u, pageCount / 20);
		while (true)
		{
			CompressedPageSlot slot;
			{
				std::unique_lock<std::mutex> lock(queueMutex);
				cvReady.wait(lock, [&]() {
					return !readySlots.empty() || activeWorkers == 0 || hadError.load(std::memory_order_acquire);
				});
				if (hadError.load(std::memory_order_acquire))
					break;
				if (readySlots.empty())
				{
					if (activeWorkers == 0)
						break;
					continue;
				}
				slot = std::move(readySlots.front());
				readySlots.pop_front();
			}

			if (compressedWriteOffset > static_cast<uint64_t>(INT64_MAX) - geometryBlobOffset - slot.CompressedSize)
			{
				Utility::Printf("Error: Output file size overflow while writing page %u.\n", slot.PageIndex);
				{
					std::lock_guard<std::mutex> lock(queueMutex);
					freeSlots.push_back(std::move(slot));
				}
				SignalError();
				break;
			}

			pageCompressionInfos[slot.PageIndex].CompressedOffset = compressedWriteOffset;
			pageCompressionInfos[slot.PageIndex].CompressedSize = slot.CompressedSize;

			if (!writer.Write(slot.Buffer.data(), slot.CompressedSize))
			{
				Utility::Printf("Error: WriteFile failed on page %u (Win32 error %lu).\n",
					slot.PageIndex, GetLastError());
				{
					std::lock_guard<std::mutex> lock(queueMutex);
					freeSlots.push_back(std::move(slot));
				}
				SignalError();
				break;
			}

			compressedWriteOffset += slot.CompressedSize;

			{
				std::lock_guard<std::mutex> lock(queueMutex);
				freeSlots.push_back(std::move(slot));
			}
			cvFree.notify_one();

			++completedPages;
			if ((completedPages % reportStep) == 0 || completedPages == pageCount)
			{
				const float percent = (float)completedPages / (float)pageCount * 100.0f;
				Utility::Printf("Compressing & Writing Pages: %u/%u (%.1f%%)\n", completedPages, pageCount, percent);
			}
		}

		for (auto& worker : workers)
		{
			if (worker.joinable())
				worker.join();
		}

		if (hadError.load(std::memory_order_acquire) || completedPages != pageCount)
		{
			Utility::Printf("Error: Geometry compression/streaming failed. Aborting save.\n");
			CleanupFileHandles();
			CleanupTempFiles();
			return false;
		}

		if (!writer.Flush())
		{
			Utility::Printf("Error: Failed to flush compressed geometry data (Win32 error %lu).\n", GetLastError());
			CleanupFileHandles();
			CleanupTempFiles();
			return false;
		}
	}

	header.geometryBlobSize = compressedWriteOffset;

	Utility::Printf("Total compressed geometry size: %llu MB\n", compressedWriteOffset / (1024 * 1024));

	// Backfill real header (including "MINI" magic and final blob size) and compression table.
	if (!WriteAllBytesAt(hFile, 0, &header, sizeof(FileHeader)))
	{
		Utility::Printf("Error: Failed to write back FileHeader (Win32 error %lu).\n", GetLastError());
		CleanupFileHandles();
		CleanupTempFiles();
		return false;
	}
	if (header.pageCount > 0)
	{
		if (!WriteAllBytesAt(
				hFile,
				pageCompressionInfoOffset,
				pageCompressionInfos.data(),
				static_cast<size_t>(header.pageCount) * sizeof(PageCompressionInfo)))
		{
			Utility::Printf("Error: Failed to write back PageCompressionInfo table (Win32 error %lu).\n", GetLastError());
			CleanupFileHandles();
			CleanupTempFiles();
			return false;
		}
	}

	if (!FlushFileBuffers(hFile))
	{
		Utility::Printf("Error: FlushFileBuffers failed (Win32 error %lu).\n", GetLastError());
		CleanupFileHandles();
		CleanupTempFiles();
		return false;
	}

	CloseHandle(hFile);
	hFile = INVALID_HANDLE_VALUE;

	if (!MoveFileExW(stagingPath.c_str(), filePath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
	{
		if (!MoveFileExW(stagingPath.c_str(), filePath.c_str(), MOVEFILE_REPLACE_EXISTING))
		{
			Utility::Printf("Error: Failed to finalize %s (Win32 error %lu).\n",
				Utility::WideStringToUTF8(filePath).c_str(), GetLastError());
			CleanupFileHandles();
			CleanupTempFiles();
			return false;
		}
	}

	// Clean up any remaining temporary files and remove the isolated build temp directory.
	CleanupTempFiles();

	Utility::Printf("Build geometry result:\n");
	Utility::Printf("Group count: %d\n", header.groupCount);
	Utility::Printf("BVH node count: %d\n", header.hierarchyNodeCount);
	Utility::Printf("Page count: %d\n", header.pageCount);

	return true;
}
