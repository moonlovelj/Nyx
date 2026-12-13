#include "MeshletBuilder.h"
#include "pch.h"
#include <array>
#include <unordered_map>
#include <numeric>
#include <cassert>
#include <cfloat>
#include <execution> 
#include "../Core/Utility.h"
#include "Model.h"
#include "AttributeCodec.h"
#include "Compressed1Codec.h"
#include "meshoptimizer.h"

using namespace Renderer;

static constexpr float kInfinity = std::numeric_limits<float>::infinity();
static constexpr float kValidateEpsilon = 1e-4f;

struct OfflineVertexLayout
{
	uint32_t NormalOffset = 12u;
	uint32_t TangentOffset = 0u;
	uint32_t Uv0Offset = 0u;
	uint32_t Uv1Offset = 0u;
	uint32_t ExpectedMinStride = 24u;
	bool HasTangent = false;
	bool HasUv0 = false;
	bool HasUv1 = false;
};

static OfflineVertexLayout GetOfflineVertexLayout(uint16_t psoFlags)
{
	OfflineVertexLayout layout;
	uint32_t offset = 12u; // float3 POSITION
	layout.NormalOffset = offset;
	offset += 12u; // float3 NORMAL (always present)

	if ((psoFlags & PSOFlags::kHasTangent) != 0u)
	{
		layout.HasTangent = true;
		layout.TangentOffset = offset;
		offset += 16u; // float4 TANGENT
	}
	if ((psoFlags & PSOFlags::kHasUV0) != 0u)
	{
		layout.HasUv0 = true;
		layout.Uv0Offset = offset;
		offset += 8u; // float2 TEXCOORD0
	}
	if ((psoFlags & PSOFlags::kHasUV1) != 0u)
	{
		layout.HasUv1 = true;
		layout.Uv1Offset = offset;
		offset += 8u; // float2 TEXCOORD1
	}

	layout.ExpectedMinStride = offset;
	return layout;
}

static bool FloatTupleDiffers(const float* a, const float* b, int count, float eps)
{
	for (int i = 0; i < count; ++i)
	{
		if (std::fabs(a[i] - b[i]) > eps)
			return true;
	}
	return false;
}

struct LocalIndexCache {
	short cache[1024]; // 2KB, fits perfectly in L1 cache
	LocalIndexCache() { memset(cache, -1, sizeof(cache)); }

	uint32_t Get(uint32_t globalIdx, const std::vector<uint32_t>& usedIndices) {
		// Modulo (since 1024, the compiler optimizes to bitwise & 1023)
		uint32_t h = globalIdx & 1023;
		short slot = cache[h];

		// Check cache hit: slot stores the index into usedIndices
		if (slot >= 0 && usedIndices[slot] == globalIdx) {
			return (uint32_t)slot;
		}

		// Cache miss (hash collision or first access): do a linear search
		// Tip: a group's vertices are usually only a few hundred to a few thousand,
		// and on modern CPUs, linear search (sequential access) is often much faster than binary search (random access).
		for (size_t i = 0; i < usedIndices.size(); ++i) {
			if (usedIndices[i] == globalIdx) {
				cache[h] = (short)i; // Update cache
				return (uint32_t)i;
			}
		}
		return 0xFFFFFFFF;
	}
};

static bool VertexAttributesDiffer(const MeshletBuildArgs& buildArgs, uint32_t a, uint32_t b)
{
	const OfflineVertexLayout layout = GetOfflineVertexLayout(buildArgs.psoFlags);
	const unsigned char* va = buildArgs.VBData + size_t(a) * buildArgs.vertexStride;
	const unsigned char* vb = buildArgs.VBData + size_t(b) * buildArgs.vertexStride;

	// Normal (float3)
	if (FloatTupleDiffers(
		reinterpret_cast<const float*>(va + layout.NormalOffset),
		reinterpret_cast<const float*>(vb + layout.NormalOffset),
		3, 1e-5f))
		return true;

	if (layout.HasTangent)
	{
		if (FloatTupleDiffers(
			reinterpret_cast<const float*>(va + layout.TangentOffset),
			reinterpret_cast<const float*>(vb + layout.TangentOffset),
			4, 1e-5f))
			return true;
	}

	if (layout.HasUv0)
	{
		if (FloatTupleDiffers(
			reinterpret_cast<const float*>(va + layout.Uv0Offset),
			reinterpret_cast<const float*>(vb + layout.Uv0Offset),
			2, 1e-6f))
			return true;
	}

	if (layout.HasUv1)
	{
		if (FloatTupleDiffers(
			reinterpret_cast<const float*>(va + layout.Uv1Offset),
			reinterpret_cast<const float*>(vb + layout.Uv1Offset),
			2, 1e-6f))
			return true;
	}

	return false;
}

static void BuildAttributeProtectLocks(const MeshletBuildArgs& buildArgs, std::span<const uint32_t> posRemap, std::vector<unsigned char>& outVertexLock)
{
	if (!buildArgs.settings.bUseSimplifyPermissive)
		return;

	const size_t vertexCount = posRemap.size();
	for (size_t i = 0; i < vertexCount; ++i)
	{
		uint32_t r = posRemap[i];
		if (r == i)
			continue;

		if (VertexAttributesDiffer(buildArgs, static_cast<uint32_t>(i), r))
		{
			outVertexLock[i] |= meshopt_SimplifyVertex_Protect;
			outVertexLock[r] |= meshopt_SimplifyVertex_Protect;
		}
	}
}

MeshletBuildProducts MeshletBuilder::Build(
	const MeshletBuildArgs& buildArgs)
{
	IntermediateBuild intermediate = BuildGeometry(buildArgs);
	if (intermediate.Empty())
		return {};
	return FinalizeBuild(buildArgs, intermediate, intermediate.RequiredPositionExponent);
}

MeshletBuilder::IntermediateBuild MeshletBuilder::BuildGeometry(
	const MeshletBuildArgs& buildArgs)
{
	IntermediateBuild intermediate;
	if (buildArgs.IBData == nullptr || buildArgs.VBData == nullptr || 
		buildArgs.indexCount == 0 || buildArgs.vertexCount == 0)
		return intermediate;

	if (buildArgs.settings.bOutputDebugInfo)
		Utility::Printf(L"[MeshletBuilder] Start building meshlets for meshBufferIndex=%u, materialBufferIndex=%u\n",
			buildArgs.meshBufferIndex, buildArgs.materialBufferIndex);

	// Generate position-only remap (for later boundary locking)
	std::vector<uint32_t> posRemap(buildArgs.vertexCount);
	GeneratePositionRemap(buildArgs, posRemap);

	// LOD0: full mesh -> meshlets
	std::vector<Meshlet> current = BuildLOD0Meshlets(buildArgs);

	// LOD0: initialize simplification queue
	std::vector<uint32_t> activeIds(current.size());
	std::iota(activeIds.begin(), activeIds.end(), 0u);

	uint32_t lastTriCount = 0;
	for (const auto& m : current) lastTriCount += static_cast<uint32_t>(m.Triangles.size() / 3);

	// Print LOD0 stats
	if (buildArgs.settings.bOutputDebugInfo)
		Utility::Printf(L"[MeshletBuilder] LOD %u: meshlets=%u, triangles=%u\n",
			0u, static_cast<uint32_t>(current.size()), lastTriCount);

	std::vector<Group> currentGroups;
	std::vector<unsigned char> baseVertexLocks(buildArgs.vertexCount, 0);
	BuildAttributeProtectLocks(buildArgs, posRemap, baseVertexLocks);

	// Iterative simplification
	uint32_t lodLevel = 1;
	while (true)
	{
		// Group by shared vertices / spatial proximity
		auto groupIds= GroupMeshlets(buildArgs, current, activeIds, posRemap, lodLevel-1, currentGroups);
		if (groupIds.empty())
			break;

		for (auto gid : groupIds)
		{
			for (auto mid : currentGroups[gid].MeshletIDs)
			{
				// Set meshlet GroupID
				current[mid].GroupID = gid;
				current[mid].GroupChildIndex = mid;
			}
		}

		// Build vertex locks (lock all position-only vertices shared across groups)
		std::vector<unsigned char> vertexLock = baseVertexLocks;
		BuildVertexLocksByGroups(currentGroups, groupIds, current, posRemap, buildArgs.vertexCount, vertexLock);

		// Try simplifying each group -> generate next-level meshlets
		struct GroupResult
		{
			bool simplified = false;
			float err = 0.0f;                     // Error returned by SimplifyGroup
			float groupSphere[4]{};
			std::vector<Meshlet> generated;   // New meshlets generated for this group
			std::vector<uint32_t> originalIds;    // Original meshlet IDs for this group (for ParentError/Bounds writeback)
			uint32_t groupID = 0;				  // Original group id
		};

		std::vector<GroupResult> results(groupIds.size());
		std::vector<size_t> gi(groupIds.size());
		std::iota(gi.begin(), gi.end(), size_t(0));

		// Run simplification attempts per group in parallel (local results only, no shared writes)
		std::for_each(std::execution::seq, gi.begin(), gi.end(),
			[&](size_t idx)
			{
				const Group& g = currentGroups[groupIds[idx]];
				GroupResult r;
				r.groupID = g.GroupID;
				std::copy(g.GroupSphere, g.GroupSphere + 4, r.groupSphere);
				r.originalIds = g.MeshletIDs;

				// Single-meshlet group needs no simplification
				if (g.MeshletIDs.size() <= 1)
				{
					r.simplified = false;
					results[idx] = std::move(r);
					return;
				}

				float err = 0.0f;
				std::vector<Meshlet> generated;
				if (SimplifyGroup(buildArgs, g, current, vertexLock, generated, err))
				{
					r.simplified = true;
					r.err = err;
					r.generated = std::move(generated);
				}
				else
				{
					r.simplified = false;
				}

				results[idx] = std::move(r);
			});

		std::vector<Meshlet> newMeshlets;
		std::vector<uint32_t> nextActive;
		nextActive.reserve(activeIds.size());

		// Serial: set error, bounds, LODLevel, update parent error, build nextActive
		for (const auto& r : results)
		{
			if (!r.simplified)
			{
				// Simplification failed, keep original meshlet
				currentGroups[r.groupID].ParrentError = kInfinity;
				continue;
			}

			const size_t baseOffset = newMeshlets.size();
			// Write bounding sphere
			for (auto& nm : const_cast<std::vector<Meshlet>&>(r.generated))
			{
				Meshlet out = std::move(nm);
                std::memcpy(out.BoundSphere, r.groupSphere, sizeof(float) * 4);
				newMeshlets.emplace_back(std::move(out));
			}

			// Global indices for new meshlets: current.size() + baseOffset + j
			for (size_t j = 0; j < r.generated.size(); ++j)
				nextActive.push_back(static_cast<uint32_t>(current.size() + baseOffset + j));

			// Write back parent error/bounds (only when simplification succeeds)
			float parrentErr = r.err;
			for (uint32_t id : r.originalIds)
			{
				if (current[id].RefineGroupID != 0xFFFFFFFF)
				{
					parrentErr = std::max(parrentErr, currentGroups[current[id].RefineGroupID].ParrentError * buildArgs.settings.LODErrorMergePrevious);
					
				}
			}
			currentGroups[r.groupID].ParrentError = parrentErr;
		}

		if (newMeshlets.empty())
			break;

		// Print stats for this level
		{
			uint32_t triCount = 0;
			for (const auto& m : newMeshlets) triCount += static_cast<uint32_t>(m.Triangles.size() / 3);
			float reduction = 1.0f - float(triCount) / float(lastTriCount);
			if (buildArgs.settings.bOutputDebugInfo)
				Utility::Printf(L"[MeshletBuilder] LOD %u: meshlets=%u, triangles=%u\n",
					lodLevel, static_cast<uint32_t>(newMeshlets.size()), triCount);
			lastTriCount = triCount;
			if (reduction < buildArgs.settings.minReductionRatio)
			{
				if (buildArgs.settings.bOutputDebugInfo)
					Utility::Printf(L"[MeshletBuilder]  Simplification reduction %.2f%% below threshold %.2f%%, stopping.\n",
						reduction * 100.0f, buildArgs.settings.minReductionRatio * 100.0f);
				break;
			}
		}

		// Append to current, record LOD level and meshlets visible at this level
		current.insert(current.end(),
			std::make_move_iterator(newMeshlets.begin()),
			std::make_move_iterator(newMeshlets.end()));

		++lodLevel;
		activeIds.swap(nextActive);
	}

	if (buildArgs.settings.bValidateBuild)
	{
		const bool ok = ValidateBuild(buildArgs, currentGroups, current);
		if (!ok)
		{
			Utility::Printf(L"[MeshletBuilder] Validation failed for meshBufferIndex=%u, materialBufferIndex=%u\n",
				buildArgs.meshBufferIndex, buildArgs.materialBufferIndex);
		}
	}

	if (current.empty() || currentGroups.empty())
		return intermediate;

	std::vector<size_t> groupOrder(currentGroups.size());
	std::iota(groupOrder.begin(), groupOrder.end(), size_t(0));
	std::sort(groupOrder.begin(), groupOrder.end(),
		[&](size_t a, size_t b)
		{
			if (currentGroups[a].LODLevel != currentGroups[b].LODLevel)
				return currentGroups[a].LODLevel > currentGroups[b].LODLevel;
			return a < b;
		});

	intermediate.RequiredPositionExponent = ComputeSharedPositionExponent(
		buildArgs, currentGroups, groupOrder, current);
	intermediate.Groups = std::move(currentGroups);
	intermediate.Meshlets = std::move(current);
	intermediate.GroupOrder = std::move(groupOrder);
	return intermediate;
}

MeshletBuildProducts MeshletBuilder::FinalizeBuild(
	const MeshletBuildArgs& buildArgs,
	const IntermediateBuild& intermediate,
	int32_t sharedPositionExponent)
{
	if (intermediate.Empty())
		return {};

	const int32_t finalExponent = std::clamp(
		std::max(sharedPositionExponent, intermediate.RequiredPositionExponent),
		kCompressed1MinExponent,
		kCompressed1MaxExponent);
	return BuildStreamingData(
		buildArgs,
		intermediate.Groups,
		intermediate.GroupOrder,
		intermediate.Meshlets,
		finalExponent);
}

std::vector<MeshletBuilder::Meshlet>
MeshletBuilder::BuildLOD0Meshlets(
	const MeshletBuildArgs& buildArgs)
{
	std::vector<Meshlet> out;
	BuildMeshletsFromIndices(buildArgs, reinterpret_cast<uint32_t*>(buildArgs.IBData), buildArgs.indexCount, out);

	std::for_each(std::execution::seq, out.begin(), out.end(),
		[&buildArgs](Meshlet& m)
		{
			ComputeMeshletSphere(buildArgs, m, m.BoundSphere);
		});

	return out;
}

void MeshletBuilder::BuildMeshletsFromIndices(
	const MeshletBuildArgs& buildArgs,
	const uint32_t* indices, size_t indexCount,
	std::vector<Meshlet>& out)
{
	const float* pos = reinterpret_cast<const float*>(buildArgs.VBData);
	const size_t stride = buildArgs.vertexStride;

	size_t maxMeshlets = meshopt_buildMeshletsBound(indexCount, MESHLET_MAX_VERTICES, buildArgs.settings.MinMeshletTriangles);
	std::vector<meshopt_Meshlet> mlets(maxMeshlets);
	std::vector<uint32_t> mlVertices(indexCount); 
	std::vector<unsigned char> mlTriangles(indexCount);

	size_t mlCount = meshopt_buildMeshletsFlex(
		mlets.data(), mlVertices.data(), mlTriangles.data(),
		indices, indexCount,
		pos, buildArgs.vertexCount, stride,
		MESHLET_MAX_VERTICES, buildArgs.settings.MinMeshletTriangles, MESHLET_MAX_TRIANGLES, 0.0f,
		buildArgs.settings.ClusterSplitFactor);

	// Convert to TempMeshlet
	out.reserve(out.size() + mlCount);
	for (size_t i = 0; i < mlCount; ++i)
	{
		const auto& ml = mlets[i];

		Meshlet tm;

		tm.Vertices.resize(ml.vertex_count);
		std::copy_n(mlVertices.data() + ml.vertex_offset, ml.vertex_count, tm.Vertices.begin());

		tm.Triangles.resize(ml.triangle_count * 3);
		std::copy_n(mlTriangles.data() + ml.triangle_offset, ml.triangle_count * 3, tm.Triangles.begin());

		// Optimize locality
		meshopt_optimizeMeshlet(
			tm.Vertices.data(), tm.Triangles.data(),
			ml.triangle_count, ml.vertex_count);

		ComputeMeshletAABB(buildArgs, tm, tm.BBoxMin, tm.BBoxMax);

		out.emplace_back(std::move(tm));
	}
}

void MeshletBuilder::ComputeMeshletSphere(
	const MeshletBuildArgs& buildArgs,
	const Meshlet& m,
	float outSphere[4])
{
	const float* pos = reinterpret_cast<const float*>(buildArgs.VBData);

	meshopt_Bounds b = meshopt_computeMeshletBounds(
		m.Vertices.data(), m.Triangles.data(),
		m.Triangles.size() / 3,
		pos, buildArgs.vertexCount, buildArgs.vertexStride);

	outSphere[0] = b.center[0];
	outSphere[1] = b.center[1];
	outSphere[2] = b.center[2];
	outSphere[3] = b.radius;
}

void MeshletBuilder::ComputeMeshletAABB(
	const MeshletBuildArgs& buildArgs,
    const Meshlet& m,
	float outMin[3],
	float outMax[3])
{
	if (m.Vertices.empty())
	{
		outMin[0] = outMin[1] = outMin[2] = 0.0f;
		outMax[0] = outMax[1] = outMax[2] = 0.0f;
		return;
	}

	float minX = kInfinity, minY = kInfinity, minZ = kInfinity;
	float maxX = -kInfinity, maxY = -kInfinity, maxZ = -kInfinity;

	for (uint32_t idx : m.Vertices)
	{
		const unsigned char* vPtr = buildArgs.VBData + size_t(idx) * buildArgs.vertexStride;
		const float* pos = reinterpret_cast<const float*>(vPtr);

		minX = std::min(minX, pos[0]); maxX = std::max(maxX, pos[0]);
		minY = std::min(minY, pos[1]); maxY = std::max(maxY, pos[1]);
		minZ = std::min(minZ, pos[2]); maxZ = std::max(maxZ, pos[2]);
	}

	outMin[0] = minX; outMin[1] = minY; outMin[2] = minZ;
	outMax[0] = maxX; outMax[1] = maxY; outMax[2] = maxZ;
}

void MeshletBuilder::MergeSphere(const float a[4], const float b[4], float out[4])
{
	Math::Vector3 ca(a[0], a[1], a[2]);
	Math::Vector3 cb(b[0], b[1], b[2]);
	float ra = a[3], rb = b[3];

	Math::Vector3 diff = cb - ca;
	float dist = Length(diff);

	if (ra >= dist + rb) { out[0] = a[0]; out[1] = a[1]; out[2] = a[2]; out[3] = ra; return; }
	if (rb >= dist + ra) { out[0] = b[0]; out[1] = b[1]; out[2] = b[2]; out[3] = rb; return; }

	Math::Vector3 dir = dist > 1e-6f ? diff / dist : Math::Vector3(0.0f);
	float newR = 0.5f * (ra + rb + dist);
	Math::Vector3 newC = ca + dir * (newR - ra);
	out[0] = newC.GetX(); out[1] = newC.GetY(); out[2] = newC.GetZ(); out[3] = newR;
}

static void MergeAABB(
	const float aMin[3], const float aMax[3],
	const float bMin[3], const float bMax[3],
	float outMin[3], float outMax[3])
{
	outMin[0] = std::min(aMin[0], bMin[0]);
	outMin[1] = std::min(aMin[1], bMin[1]);
	outMin[2] = std::min(aMin[2], bMin[2]);

	outMax[0] = std::max(aMax[0], bMax[0]);
	outMax[1] = std::max(aMax[1], bMax[1]);
	outMax[2] = std::max(aMax[2], bMax[2]);
}

static bool SphereContains(const float outer[4], const float inner[4], float eps)
{
	const float dx = inner[0] - outer[0];
	const float dy = inner[1] - outer[1];
	const float dz = inner[2] - outer[2];
	const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
	return dist + inner[3] <= outer[3] + eps;
}

void MeshletBuilder::GeneratePositionRemap(
	const MeshletBuildArgs& buildArgs,
	std::vector<uint32_t>& outPosRemap)
{
	meshopt_generatePositionRemap(outPosRemap.data(), reinterpret_cast<const float*>(buildArgs.VBData), buildArgs.vertexCount, buildArgs.vertexStride);
}

std::vector<uint32_t> MeshletBuilder::GroupMeshlets(
	const MeshletBuildArgs& buildArgs,
	const std::vector<Meshlet>& current,
	std::span<const uint32_t> subsetIds,
	std::span<const uint32_t> posRemap,
	uint32_t LODLevel,
	std::vector<Group>& groups)
{
	const size_t clusterCount = subsetIds.size();
	if (clusterCount == 0) return {};

	// Prepare input for partitionClusters
	// Concatenate unique vertex lists of each meshlet
	// Count total indices after expansion
	size_t totalIndexCount = 0;
	for (uint32_t id : subsetIds)
		totalIndexCount += current[id].Triangles.size();

	std::vector<uint32_t> clusterIndices;
	clusterIndices.reserve(totalIndexCount);
	std::vector<unsigned int> clusterCounts(clusterCount);

	// Expand each meshlet's micro-triangles into original vertex indices
	for (size_t i = 0; i < clusterCount; ++i)
	{
		const auto& m = current[subsetIds[i]];
		const size_t triIdxCount = m.Triangles.size(); // 3 * triangle_count
		clusterCounts[i] = static_cast<unsigned int>(triIdxCount);

		for (size_t t = 0; t < triIdxCount; ++t)
		{
			uint8_t local = m.Triangles[t];           // Local 0..N-1
			uint32_t original = m.Vertices[local];    // Original vertex index
			clusterIndices.push_back(posRemap[original]);
		}
	}

	std::vector<unsigned int> partition(clusterCount);
	const float* pos = reinterpret_cast<const float*>(buildArgs.VBData);

	size_t partCount = meshopt_partitionClusters(
		partition.data(),
		clusterIndices.data(), clusterIndices.size(),
		clusterCounts.data(), clusterCount,
		pos, buildArgs.vertexCount, buildArgs.vertexStride,
		buildArgs.settings.TargetMeshletsPerGroup);

	// Aggregate into groups
	std::vector<Group> newGroups(partCount);
	for (size_t i = 0; i < clusterCount; ++i)
		newGroups[partition[i]].MeshletIDs.push_back(subsetIds[i]);

	std::vector<uint32_t> groupIds(partCount);
	// Compute group sphere (merge meshlet spheres)
	for (size_t groupIndex = 0; groupIndex < newGroups.size(); groupIndex++)
	{
		auto& g = newGroups[groupIndex];
		bool first = true;
		float acc[4]{};
		float bboxMin[3]{};
		float bboxMax[3]{};
		for (uint32_t mid : g.MeshletIDs)
		{
			if (first)
			{
				std::memcpy(acc, current[mid].BoundSphere, sizeof(float) * 4);
				std::memcpy(bboxMin, current[mid].BBoxMin, sizeof(float) * 3);
				std::memcpy(bboxMax, current[mid].BBoxMax, sizeof(float) * 3);
				first = false;
			}
			else
			{
				MergeSphere(acc, current[mid].BoundSphere, acc);
				MergeAABB(bboxMin, bboxMax, current[mid].BBoxMin, current[mid].BBoxMax, bboxMin, bboxMax);
			}
		}
		std::copy(acc, acc + 4, g.GroupSphere);
		std::copy(bboxMin, bboxMin + 3, g.GroupBBoxMin);
		std::copy(bboxMax, bboxMax + 3, g.GroupBBoxMax);

		g.GroupID = static_cast<uint32_t>(groupIndex + groups.size());
		g.LODLevel = static_cast<uint8_t>(LODLevel);
		groupIds[groupIndex] = static_cast<uint32_t>(groupIndex + groups.size());
	}

	groups.insert(groups.end(),
		std::make_move_iterator(newGroups.begin()),
		std::make_move_iterator(newGroups.end()));

	return groupIds;
}

void MeshletBuilder::BuildVertexLocksByGroups(
	const std::vector<Group>& groups,
	const std::vector<uint32_t>& groupIds,
	const std::vector<Meshlet>& current,
	const std::vector<uint32_t>& posRemap,
	size_t vertexCount,
	std::vector<unsigned char>& outVertexLock)
{
	// Mark which group first owns each position-only vertex
	// If the same position vertex is owned by different groups, lock that position
	// Finally set all original vertices with that position id to lock=1
	uint32_t maxPosId = 0;
	for (size_t v = 0; v < vertexCount; ++v) maxPosId = std::max(maxPosId, posRemap[v]);
	std::vector<int32_t> owner(maxPosId + 1, -1);
	std::vector<uint8_t> lockedPos(maxPosId + 1, 0);

	for (size_t gi = 0; gi < groupIds.size(); ++gi)
	{
		uint32_t gid = static_cast<uint32_t>(groupIds[gi]);
		for (uint32_t mid : groups[gid].MeshletIDs)
		{
			const auto& m = current[mid];
			for (uint32_t v : m.Vertices)
			{
				uint32_t pid = posRemap[v];
				if (owner[pid] == -1) owner[pid] = gid;
				else if (owner[pid] != static_cast<int32_t>(gid)) lockedPos[pid] = 1;
			}
		}
	}

	// Write back to original vertex locks
	for (size_t v = 0; v < vertexCount; ++v)
	{
		if (lockedPos[posRemap[v]])
			outVertexLock[v] |= meshopt_SimplifyVertex_Lock;
	}
}

bool MeshletBuilder::SimplifyGroup(
	const MeshletBuildArgs& buildArgs,
	const Group& g,
	const std::vector<Meshlet>& current,
	const std::vector<unsigned char>& vertexLock,
	std::vector<Meshlet>& outNewMeshlets,
	float& outError)
{
	// Collect all unique vertex indices used by the group and build a Global->Local mapping
	// Estimated max vertex count = meshlet count * MaxVerts
	// Using vector + sort + unique is faster and more memory-efficient than unordered_map
	std::vector<uint32_t> usedGlobalIndices;
	usedGlobalIndices.reserve(g.MeshletIDs.size() * MESHLET_MAX_VERTICES);

	for (uint32_t mid : g.MeshletIDs)
	{
		const auto& m = current[mid];
		usedGlobalIndices.insert(usedGlobalIndices.end(), m.Vertices.begin(), m.Vertices.end());
	}
	std::sort(usedGlobalIndices.begin(), usedGlobalIndices.end());
	auto last = std::unique(usedGlobalIndices.begin(), usedGlobalIndices.end());
	usedGlobalIndices.erase(last, usedGlobalIndices.end());

	if (usedGlobalIndices.empty())
		return false;

	// Build local vertex/index data
	// Concatenate group triangles (using local indices)
	std::vector<uint32_t> localIndices;
	localIndices.reserve(g.MeshletIDs.size() * MESHLET_MAX_TRIANGLES * 3);

	LocalIndexCache fastCache;

	for (uint32_t mid : g.MeshletIDs)
	{
		const auto& m = current[mid];
		for (size_t t = 0; t < m.Triangles.size(); t += 3)
		{
			uint32_t g0 = m.Vertices[m.Triangles[t + 0]];
			uint32_t g1 = m.Vertices[m.Triangles[t + 1]];
			uint32_t g2 = m.Vertices[m.Triangles[t + 2]];
			localIndices.push_back(fastCache.Get(g0, usedGlobalIndices));
			localIndices.push_back(fastCache.Get(g1, usedGlobalIndices));
			localIndices.push_back(fastCache.Get(g2, usedGlobalIndices));
		}
	}

	if (localIndices.empty())
		return false;

	std::vector<float> localPositions;
	std::vector<float> localAttrs;

	// Prepare local attribute buffers (position + attributes)
	size_t localVertexCount = usedGlobalIndices.size();
	localPositions.resize(localVertexCount * 3);

	const OfflineVertexLayout layout = GetOfflineVertexLayout(buildArgs.psoFlags);
	ASSERT(buildArgs.vertexStride >= layout.ExpectedMinStride, "Vertex stride smaller than offline vertex layout");

	uint32_t attributeValueCount = 3; // Normal
	if (layout.HasTangent) attributeValueCount += 4;
	if (layout.HasUv0) attributeValueCount += 2;
	if (layout.HasUv1) attributeValueCount += 2;

	localAttrs.resize(localVertexCount * attributeValueCount);

	for (size_t i = 0; i < localVertexCount; ++i)
	{
		uint32_t globalIdx = usedGlobalIndices[i];
		const unsigned char* vPtr = buildArgs.VBData + ((size_t)globalIdx) * buildArgs.vertexStride;

		// Position
		std::memcpy(&localPositions[i * 3], vPtr, 12);

		// Attributes (full-precision floats)
		size_t attrBase = i * attributeValueCount;
		size_t attrOffset = 0;

		float norm[3];
		std::memcpy(norm, vPtr + layout.NormalOffset, 12);
		const float normLenSq = norm[0] * norm[0] + norm[1] * norm[1] + norm[2] * norm[2];
		if (normLenSq > 1e-20f)
		{
			const float invLen = 1.0f / std::sqrt(normLenSq);
			norm[0] *= invLen;
			norm[1] *= invLen;
			norm[2] *= invLen;
		}
		localAttrs[attrBase + attrOffset++] = norm[0];
		localAttrs[attrBase + attrOffset++] = norm[1];
		localAttrs[attrBase + attrOffset++] = norm[2];

		if (layout.HasTangent)
		{
			std::memcpy(&localAttrs[attrBase + attrOffset], vPtr + layout.TangentOffset, 16);
			attrOffset += 4;
		}
		if (layout.HasUv0)
		{
			std::memcpy(&localAttrs[attrBase + attrOffset], vPtr + layout.Uv0Offset, 8);
			attrOffset += 2;
		}
		if (layout.HasUv1)
		{
			std::memcpy(&localAttrs[attrBase + attrOffset], vPtr + layout.Uv1Offset, 8);
			attrOffset += 2;
		}
	}

    std::vector<float> attributeWeights(attributeValueCount, 0.5f);
    size_t attributeOffset = 3;
    if (layout.HasTangent)
    {
         attributeWeights[attributeOffset++] = 0.1f;
         attributeWeights[attributeOffset++] = 0.1f;
         attributeWeights[attributeOffset++] = 0.1f;
         attributeWeights[attributeOffset++] = 0.5f;
    }
    if (layout.HasUv0)
    {
        attributeWeights[attributeOffset++] = 0.1f;
        attributeWeights[attributeOffset++] = 0.1f;
    }
    if (layout.HasUv1)
    {
        attributeWeights[attributeOffset++] = 0.1f;
        attributeWeights[attributeOffset++] = 0.1f;
    }

	// Process lock array (localize)
	std::vector<unsigned char> localLocks;
	if (!vertexLock.empty())
	{
		localLocks.resize(localVertexCount);
		for (size_t i = 0; i < localVertexCount; ++i)
		{
			localLocks[i] = vertexLock[usedGlobalIndices[i]];
		}
	}

	// Run simplification (using local data)
	const size_t targetIndexCount = size_t(localIndices.size() * buildArgs.settings.TargetSimplifyRatio);
	std::vector<uint32_t> simplifiedLocal(localIndices.size());
	float resultError = 0.0f;

	unsigned int options =
		meshopt_SimplifySparse |
		meshopt_SimplifyErrorAbsolute |
		(buildArgs.settings.bUseSimplifyPermissive ? meshopt_SimplifyPermissive : 0);

	size_t newCount = meshopt_simplifyWithAttributes(
		simplifiedLocal.data(),
		localIndices.data(), localIndices.size(),
		localPositions.data(), localVertexCount, sizeof(float) * 3, // pos stride = 12
		localAttrs.data(), sizeof(float) * attributeValueCount,
		attributeWeights.data(), attributeValueCount,
		localLocks.empty() ? nullptr : localLocks.data(),
		targetIndexCount,
		FLT_MAX,
		options,
		&resultError);

	float ratio = float(newCount) / float(localIndices.size());
	if (ratio > buildArgs.settings.SimplificationFailurePercentage)
	{
		if (buildArgs.settings.bSimplifyFallbackSloppy)
		{
			float sloppyError = 0.0f;
			size_t sloppyCount = meshopt_simplifySloppy(
				simplifiedLocal.data(),
				localIndices.data(), localIndices.size(),
				localPositions.data(), localVertexCount, sizeof(float) * 3,
				localLocks.empty() ? nullptr : localLocks.data(),
				targetIndexCount,
				FLT_MAX,
				&sloppyError);
			ratio = float(sloppyCount) / float(localIndices.size());
			if (ratio <= buildArgs.settings.SimplificationSloppyFailurePercentage)
			{
				float errorScale = meshopt_simplifyScale(localPositions.data(), localVertexCount, sizeof(float) * 3);
				newCount = sloppyCount;
				resultError = sloppyError * errorScale * buildArgs.settings.SimplifySloppyErrorFactor;
			}
			else
			{
				return false;
			}
		}
		else
		{
			return false;
		}
	}

	simplifiedLocal.resize(newCount);

	outError = resultError;

	// Remap simplified local indices back to global indices
	// BuildMeshletsFromIndices needs the original vertex stream, so we must provide global indices
	// Converted via usedGlobalIndices[localIdx]
	std::vector<uint32_t> simplifiedGlobal(newCount);
	for (size_t i = 0; i < newCount; ++i)
	{
		uint32_t localIdx = simplifiedLocal[i];
		// Ensure safe access
		if (localIdx < usedGlobalIndices.size())
			simplifiedGlobal[i] = usedGlobalIndices[localIdx];
		else
			ASSERT(false, "Local index out of bounds in SimplifyGroup");
	}

	// Rebuild meshlets using global indices
	BuildMeshletsFromIndices(buildArgs, simplifiedGlobal.data(), simplifiedGlobal.size(), outNewMeshlets);
	for (auto& ml : outNewMeshlets)
	{
		ml.RefineGroupID = g.GroupID;
	}

	return !outNewMeshlets.empty();
}

int32_t MeshletBuilder::ComputeSharedPositionExponent(
	const MeshletBuildArgs& buildArgs,
	const std::vector<Group>& groups,
	const std::vector<size_t>& groupOrder,
	const std::vector<Meshlet>& meshlets)
{
	int32_t exponent = std::clamp(
		buildArgs.settings.PositionMinExponent,
		kCompressed1MinExponent,
		kCompressed1MaxExponent);

	for (size_t idx : groupOrder)
	{
		for (uint32_t mid : groups[idx].MeshletIDs)
		{
			const Meshlet& m = meshlets[mid];
			const int cexp = meshopt_computePositionExponent(
				m.BBoxMin,
				m.BBoxMax,
				exponent,
				static_cast<int>(kCompressed1MaxOffsetBits));
			if (cexp > exponent)
				exponent = cexp;
		}
	}

	exponent = std::clamp(exponent, kCompressed1MinExponent, kCompressed1MaxExponent);

	// Defensive verification against rounding edge cases: ensure every quantized vertex across
	// all meshlets fits signed 24-bit anchors and unsigned 16-bit per-cluster offsets.
	while (exponent < kCompressed1MaxExponent)
	{
		const float scale = std::ldexp(1.0f, exponent);
		bool allFit = true;

		for (size_t idx : groupOrder)
		{
			for (uint32_t mid : groups[idx].MeshletIDs)
			{
				const Meshlet& m = meshlets[mid];
				int64_t minQ[3] = { INT64_MAX, INT64_MAX, INT64_MAX };
				int64_t maxQ[3] = { INT64_MIN, INT64_MIN, INT64_MIN };

				for (uint32_t vid : m.Vertices)
				{
					const float* p = reinterpret_cast<const float*>(
						buildArgs.VBData + static_cast<size_t>(vid) * buildArgs.vertexStride);
					for (int k = 0; k < 3; ++k)
					{
						const float v = std::isfinite(p[k]) ? p[k] : 0.0f;
						const int64_t q = static_cast<int64_t>(std::llround(static_cast<double>(v / scale)));
						if (q < minQ[k]) minQ[k] = q;
						if (q > maxQ[k]) maxQ[k] = q;
					}
				}

				for (int k = 0; k < 3; ++k)
				{
					if (minQ[k] < kCompressed1AnchorMin ||
						maxQ[k] > kCompressed1AnchorMax ||
						(maxQ[k] - minQ[k]) > static_cast<int64_t>(kCompressed1MaxOffset))
					{
						allFit = false;
						break;
					}
				}

				if (!allFit)
					break;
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

// Group blob layout (all sub-buffers 4-byte aligned):
// [GroupHeader] -- [MeshletHeaders] -- [Triangle Indices (uint8 x 3)]
// -- [COMPRESSED1 Position Blocks + 8B tail padding]
// -- [Compressed Attribute Blocks ([UV0?] [UV1?] [Normal(+Tangent)]) + 4B tail padding]
GroupPackage MeshletBuilder::SerializeGroup(
	const MeshletBuildArgs& buildArgs,
	const Group& group,
	const std::vector<Meshlet>& meshlets,
	const std::unordered_map<uint32_t, uint32_t>& groupIdToOrder,
	int32_t positionExponent)
{
	GroupPackage package;
	if (meshlets.empty())
		return package;

	const OfflineVertexLayout layout = GetOfflineVertexLayout(buildArgs.psoFlags);
	ASSERT((buildArgs.psoFlags & PSOFlags::kHasNormal) != 0u, "Meshlet must include normals");
	ASSERT(buildArgs.vertexStride >= layout.ExpectedMinStride, "Vertex stride smaller than offline vertex layout");

	const uint32_t count = static_cast<uint32_t>(group.MeshletIDs.size());

	std::vector<std::vector<uint8_t>> encodedPositions(count);
	std::vector<Compressed1HeaderCPU> encodedHeaders(count);
	std::vector<std::array<uint32_t, 3>> encodedMaxOffsets(count);
	std::vector<std::vector<uint8_t>> encodedUv0(count);
	std::vector<std::vector<uint8_t>> encodedUv1(count);
	std::vector<std::vector<uint8_t>> encodedNormals(count);

	uint32_t indicesTotalBytes = 0;
	uint32_t positionsTotalBytes = 0;
	uint32_t attributesTotalBytes = 0;

	const double kMaxSafeUvCoord = static_cast<double>(kCompressedUvAnchorMax) * std::ldexp(1.0, kCompressedUvMaxExponent);

	auto encodeUvChannel = [&](uint32_t uvOffset, const Meshlet& m, std::vector<uint8_t>& outBlock)
	{
		const uint32_t vCount = static_cast<uint32_t>(m.Vertices.size());
		float sanitizedUvs[kCompressedUvMaxVertices][2];
		const float* uvPtrs[kCompressedUvMaxVertices];

		for (uint32_t mvIdx = 0; mvIdx < vCount; ++mvIdx)
		{
			const float* srcUv = reinterpret_cast<const float*>(
				buildArgs.VBData + static_cast<size_t>(m.Vertices[mvIdx]) * buildArgs.vertexStride + uvOffset);
			for (int k = 0; k < 2; ++k)
			{
				const float v = srcUv[k];
				if (!std::isfinite(v))
					sanitizedUvs[mvIdx][k] = 0.0f;
				else if (static_cast<double>(v) > kMaxSafeUvCoord)
					sanitizedUvs[mvIdx][k] = static_cast<float>(kMaxSafeUvCoord);
				else if (static_cast<double>(v) < -kMaxSafeUvCoord)
					sanitizedUvs[mvIdx][k] = static_cast<float>(-kMaxSafeUvCoord);
				else
					sanitizedUvs[mvIdx][k] = v;
			}
			uvPtrs[mvIdx] = sanitizedUvs[mvIdx];
		}

		const int32_t uvExp = ComputeUvClusterExponent(uvPtrs, vCount, buildArgs.settings.UvMinExponent);
		const bool uvOk = EncodeCompressedUv(uvPtrs, vCount, uvExp, outBlock);
		ASSERT(uvOk, "Failed to encode compressed UV block");
		ASSERT(ValidateCompressedUvHeader(outBlock.data()), "Invalid compressed UV header generated");
	};

	for (uint32_t i = 0; i < count; ++i)
	{
		const Meshlet& m = meshlets[group.MeshletIDs[i]];
		const uint32_t vCount = static_cast<uint32_t>(m.Vertices.size());
		ASSERT(vCount > 0u && vCount <= kCompressed1MaxVertices, "Meshlet vertex count out of COMPRESSED1 range");

		const float* posPtrs[kCompressed1MaxVertices];
		const float* normPtrs[kCompressed1MaxVertices];
		for (uint32_t mvIdx = 0; mvIdx < vCount; ++mvIdx)
		{
			const unsigned char* vBase =
				buildArgs.VBData + static_cast<size_t>(m.Vertices[mvIdx]) * buildArgs.vertexStride;
			posPtrs[mvIdx] = reinterpret_cast<const float*>(vBase);
			normPtrs[mvIdx] = reinterpret_cast<const float*>(vBase + layout.NormalOffset);
		}

		const bool encodedOk = EncodeCompressed1Positions(
			posPtrs,
			vCount,
			positionExponent,
			encodedPositions[i],
			&encodedHeaders[i],
			encodedMaxOffsets[i].data());
		ASSERT(encodedOk, "Failed to encode meshlet positions in D3D12_VERTEX_FORMAT_COMPRESSED1");
		ASSERT(ValidateCompressed1Header(encodedPositions[i].data()), "Invalid COMPRESSED1 header generated");

		uint32_t meshletAttrBytes = 0u;
		if (layout.HasUv0)
		{
			encodeUvChannel(layout.Uv0Offset, m, encodedUv0[i]);
			meshletAttrBytes += Math::AlignUp(static_cast<uint32_t>(encodedUv0[i].size()), 4u);
		}
		if (layout.HasUv1)
		{
			encodeUvChannel(layout.Uv1Offset, m, encodedUv1[i]);
			meshletAttrBytes += Math::AlignUp(static_cast<uint32_t>(encodedUv1[i].size()), 4u);
		}

		if (layout.HasTangent)
		{
			encodedNormals[i].resize(static_cast<size_t>(vCount) * sizeof(uint32_t));
			uint32_t* dstPacked = reinterpret_cast<uint32_t*>(encodedNormals[i].data());
			for (uint32_t mvIdx = 0; mvIdx < vCount; ++mvIdx)
			{
				const unsigned char* vBase =
					buildArgs.VBData + static_cast<size_t>(m.Vertices[mvIdx]) * buildArgs.vertexStride;
				const float* tPtr = reinterpret_cast<const float*>(vBase + layout.TangentOffset);
				dstPacked[mvIdx] = EncodeNormalTangent32(normPtrs[mvIdx], tPtr);
			}
		}
		else
		{
			const bool normOk = EncodeOct21NormalStream(normPtrs, vCount, encodedNormals[i]);
			ASSERT(normOk, "Failed to encode 21-bit octahedral normal stream");
		}

		const uint32_t normalAlignedBytes = Math::AlignUp(static_cast<uint32_t>(encodedNormals[i].size()), 4u);
		ASSERT(normalAlignedBytes >= 4u, "Normal block must be at least 4 bytes for UV Load3 tail safety");
		meshletAttrBytes += normalAlignedBytes;

		indicesTotalBytes += Math::AlignUp(static_cast<uint32_t>(m.Triangles.size()), 4u);
		positionsTotalBytes += Math::AlignUp(static_cast<uint32_t>(encodedPositions[i].size()), 4u);
		attributesTotalBytes += meshletAttrBytes;
	}

	const uint32_t headerSize = sizeof(GroupHeader);
	const uint32_t meshletHeadsSize = count * sizeof(MeshletHeader);
	const uint32_t positionSectionSize = positionsTotalBytes + kCompressed1TailPaddingBytes;
	// Normal block (>= 4B) + 4B tail padding guarantees >= 8B readable after any UV block (Load3)
	// and >= 4B readable after the last 21-bit normal block (Load2).
	const uint32_t attributeSectionSize = attributesTotalBytes + kAttributeSectionTailPaddingBytes;
	const uint32_t totalSize = headerSize + meshletHeadsSize + indicesTotalBytes + positionSectionSize + attributeSectionSize;

	package.Blob.assign(totalSize, 0u);
	uint8_t* pBase = package.Blob.data();

	// Group header
	GroupHeader header;
	header.MeshletCount = count;
	header.ParrentError = group.ParrentError;
	std::memcpy(header.BoundSphere, group.GroupSphere, sizeof(float) * 4);
	std::memcpy(header.BBoxMin, group.GroupBBoxMin, sizeof(float) * 3);
	std::memcpy(header.BBoxMax, group.GroupBBoxMax, sizeof(float) * 3);
	std::memcpy(pBase, &header, sizeof(GroupHeader));

	// Section cursors
	auto* pHeaders = reinterpret_cast<MeshletHeader*>(pBase + headerSize);
	uint8_t* pIndicesCursor = pBase + headerSize + meshletHeadsSize;
	uint8_t* pPositionsCursor = pIndicesCursor + indicesTotalBytes;
	uint8_t* pAttributesCursor = pPositionsCursor + positionSectionSize;

	for (uint32_t i = 0; i < count; ++i)
	{
		const Meshlet& m = meshlets[group.MeshletIDs[i]];
		const Compressed1HeaderCPU& posHdr = encodedHeaders[i];
		const auto& maxOffset = encodedMaxOffsets[i];

		MeshletHeader& mh = pHeaders[i];
		mh.TriangleCountMinusOne = static_cast<uint8_t>(m.Triangles.size() / 3 - 1);
		mh.VertexCountMinusOne = static_cast<uint8_t>(m.Vertices.size() - 1);
		mh.LODLevel = static_cast<uint8_t>(group.LODLevel);
		mh.GroupChildIndex = static_cast<uint8_t>(i);
		mh.MeshBufferIndex = buildArgs.meshBufferIndex;
		mh.MaterialBufferIndex = buildArgs.materialBufferIndex;
		mh.PSOFlags = buildArgs.psoFlags;
		mh.Reserved = 0u;
		mh.RefineGroupIndex = (m.RefineGroupID != 0xFFFFFFFF) ?
			(groupIdToOrder.at(m.RefineGroupID) + buildArgs.baseGroupIndex) : 0xFFFFFFFF;
		mh.PositionOffset = static_cast<uint32_t>(pPositionsCursor - pBase);
		mh.AttributeOffset = static_cast<uint32_t>(pAttributesCursor - pBase);
		mh.TriangleOffset = static_cast<uint32_t>(pIndicesCursor - pBase);

		// Conservatively enclose both original and quantized meshlet vertex bounds.
		for (int k = 0; k < 3; ++k)
		{
			const float qMin = static_cast<float>(posHdr.anchor[k]) * posHdr.scale;
			const float qMax = static_cast<float>(posHdr.anchor[k] + static_cast<int32_t>(maxOffset[k])) * posHdr.scale;
			mh.BBoxMin[k] = std::min(m.BBoxMin[k], qMin);
			mh.BBoxMax[k] = std::max(m.BBoxMax[k], qMax);
		}

		// Copy triangle index data (uint8 x 3)
		const size_t triBytes = m.Triangles.size();
		std::memcpy(pIndicesCursor, m.Triangles.data(), triBytes);
		pIndicesCursor += Math::AlignUp(static_cast<uint32_t>(triBytes), 4u);

		// Copy COMPRESSED1 position block (header + LSB-packed offsets)
		const size_t posBytes = encodedPositions[i].size();
		std::memcpy(pPositionsCursor, encodedPositions[i].data(), posBytes);
		pPositionsCursor += Math::AlignUp(static_cast<uint32_t>(posBytes), 4u);

		// Copy compressed attribute blocks in order: [UV0?] [UV1?] [Normal(+Tangent)]
		if (layout.HasUv0)
		{
			std::memcpy(pAttributesCursor, encodedUv0[i].data(), encodedUv0[i].size());
			pAttributesCursor += Math::AlignUp(static_cast<uint32_t>(encodedUv0[i].size()), 4u);
		}
		if (layout.HasUv1)
		{
			std::memcpy(pAttributesCursor, encodedUv1[i].data(), encodedUv1[i].size());
			pAttributesCursor += Math::AlignUp(static_cast<uint32_t>(encodedUv1[i].size()), 4u);
		}

		std::memcpy(pAttributesCursor, encodedNormals[i].data(), encodedNormals[i].size());
		pAttributesCursor += Math::AlignUp(static_cast<uint32_t>(encodedNormals[i].size()), 4u);
	}

	ASSERT(pIndicesCursor == pBase + headerSize + meshletHeadsSize + indicesTotalBytes, "Index section cursor mismatch");
	ASSERT(pPositionsCursor == pBase + headerSize + meshletHeadsSize + indicesTotalBytes + positionsTotalBytes, "Position section cursor mismatch");
	ASSERT(pAttributesCursor == pBase + totalSize - kAttributeSectionTailPaddingBytes, "Attribute section cursor mismatch");

	package.Metadata.SizeBytes = static_cast<uint32_t>(package.Blob.size());
	package.Metadata.UncompressedSize = package.Metadata.SizeBytes; // Not compressed yet

	ASSERT((package.Metadata.UncompressedSize % 4u) == 0u, "Group package size must be 4-byte aligned");

	return package;
}

MeshletBuildProducts MeshletBuilder::BuildStreamingData(
	const MeshletBuildArgs& buildArgs,
	const std::vector<Group>& groups,
	const std::vector<size_t>& groupOrder,
	const std::vector<Meshlet>& meshlets,
	int32_t sharedPositionExponent)
{
	MeshletBuildProducts products;

	if (meshlets.empty())
		return products;

	uint32_t maxLodLevel = 0;
    std::unordered_map<uint32_t, uint32_t> groupIdToOrder; // Map build group id -> serialized group index
	std::unordered_map<uint32_t, std::vector<uint32_t>> lodGroups; // LODLevel -> build group id
	for (size_t i = 0; i < groupOrder.size(); ++i)
	{
		uint32_t buildGroupId = static_cast<uint32_t>(groupOrder[i]);
		groupIdToOrder[buildGroupId] = static_cast<uint32_t>(i);
		lodGroups[groups[buildGroupId].LODLevel].push_back(buildGroupId);
		if (groups[buildGroupId].LODLevel > maxLodLevel)
			maxLodLevel = groups[buildGroupId].LODLevel;
	}

    // Serialize groups using the shared COMPRESSED1 exponent
	for (auto idx : groupOrder)
	{
		products.Groups.push_back(SerializeGroup(
			buildArgs, groups[idx], meshlets, groupIdToOrder, sharedPositionExponent));
	}

    // ========== Build BVH by levels ==========
    // Use nodes with metadata and compute offsets later
	struct PendingNode
	{
		Renderer::HierarchyNode node;
		int32_t lodLevel;           // LOD level (-1 means the level connecting all LOD BVHs)
		uint32_t localChildStart;   // Child start within this level
		uint32_t childCount;        // Child count
	};

    // Store nodes by LOD level: lodBVHs[lod] = { node array }
	std::vector<std::vector<PendingNode>> lodBVHs(maxLodLevel + 1);
	std::vector<Renderer::HierarchyNode> lodRoots;

	for (int32_t lod = static_cast<int32_t>(maxLodLevel); lod >= 0; --lod)
	{
		// Build leaf nodes
		std::vector<Renderer::HierarchyNode> leafNodes;
		for (uint32_t gid : lodGroups[lod])
		{
			Renderer::HierarchyNode node{};
			std::memcpy(node.BoundSphere, groups[gid].GroupSphere, sizeof(float) * 4);
			std::memcpy(node.BBoxMin, groups[gid].GroupBBoxMin, sizeof(float) * 3);
			std::memcpy(node.BBoxMax, groups[gid].GroupBBoxMax, sizeof(float) * 3);
			node.MaxParrentError = groups[gid].ParrentError;
			node.Leaf.IsGroup = 1;
			node.Leaf.GroupIndex = groupIdToOrder[gid] + buildArgs.baseGroupIndex;
			node.Leaf.MeshletCountMinusOne = static_cast<uint8_t>(
				std::min<size_t>(groups[gid].MeshletIDs.size()-1, 127));
			leafNodes.push_back(node);
		}

		// Build BVH for this level (local offsets baseNodeIndex=0)
		std::vector<uint32_t> reorderedLeafNodesIndices(leafNodes.size());
		auto bvhNodes = BuildHierarchy(leafNodes, buildArgs.settings.MaxBVHNodeChildren, reorderedLeafNodesIndices);
		ASSERT(bvhNodes.size() > 0);

		// Convert to PendingNode
		lodBVHs[lod].reserve(bvhNodes.size());
		for (size_t i = 0; i < bvhNodes.size(); ++i)
		{
			PendingNode pn;
			pn.node = bvhNodes[i];
			pn.lodLevel = lod;
			// Extract local childStart (internal nodes only)
			if (pn.node.Internal.IsGroup == 0)
			{
				pn.localChildStart = pn.node.Internal.ChildStartIndex;
				pn.childCount = pn.node.Internal.ChildCount;
			}
			else
			{
				pn.localChildStart = 0;
				pn.childCount = 0;
			}
			lodBVHs[lod].push_back(pn);
		}

		// Save root node for top-level build
		if (!bvhNodes.empty())
			lodRoots.push_back(bvhNodes[0]);
	}


    // Build top-level BVH (connect LOD roots)
	std::vector<uint32_t> reorderedRootNodesIndices(lodRoots.size());
	auto topBVH = BuildHierarchy(lodRoots, buildArgs.settings.MaxBVHNodeChildren, reorderedRootNodesIndices);

	std::vector<PendingNode> topPending;
	for (size_t i = 0; i < topBVH.size(); ++i)
	{
		PendingNode pn;
		pn.node = topBVH[i];
		pn.lodLevel = -1; // Top-level marker
		if (pn.node.Internal.IsGroup == 0)
		{
			pn.localChildStart = pn.node.Internal.ChildStartIndex;
			pn.childCount = pn.node.Internal.ChildCount;
		}
		else
		{
			pn.localChildStart = 0;
			pn.childCount = 0;
		}
		topPending.push_back(pn);
	}

    // ========== Compute global offsets ==========
    // Layout: [top-level BVH] [LOD_max (skip root)] [LOD_max-1 (skip root)] ... [LOD_0 (skip root)]

	const uint32_t topSize = static_cast<uint32_t>(topPending.size());
	std::vector<uint32_t> lodOffsets(maxLodLevel + 1);
	uint32_t cursor = topSize;

	for (int32_t lod = static_cast<int32_t>(maxLodLevel); lod >= 0; --lod)
	{
		lodOffsets[lod] = cursor;
		// Skip root node (already in top level)
		cursor += static_cast<uint32_t>(lodBVHs[lod].size() - 1);
	}

	products.Hierarchy.resize(cursor);

    // ========== Write top-level BVH ==========
    // Top-level leaf nodes (original LOD roots) need ChildStart patched
	for (uint32_t i = 0; i < topSize; ++i)
	{
		auto& pn = topPending[i];
		Renderer::HierarchyNode node = pn.node;

		// Top-level leaf nodes are original LOD roots and must become internal nodes pointing to that LOD's children
		if (i >= topSize - lodRoots.size())
		{
			int32_t lod = static_cast<int32_t>(maxLodLevel) -
				static_cast<int32_t>(reorderedRootNodesIndices[i - (topSize - lodRoots.size())]);
			if (lod >= 0 && lodBVHs[lod].size() > 1)
			{
				// Child info for that LOD root
				const auto& lodRoot = lodBVHs[lod][0];
				node.Internal.IsGroup = 0;
				node.Internal.ChildCount = lodRoot.childCount;
				node.Internal.ChildStartIndex = lodOffsets[lod] + buildArgs.baseNodeIndex;
			}
			else
			{
				ASSERT(false, "Invalid LOD root in top-level BVH");
			}
		}
		else if (pn.childCount > 0)
		{
			// Top-level internal node, patch offset
			node.Internal.ChildStartIndex = pn.localChildStart + buildArgs.baseNodeIndex;
		}

		products.Hierarchy[i] = node;
	}

    // ========== Write each LOD level (skip root) ==========
	for (int32_t lod = static_cast<int32_t>(maxLodLevel); lod >= 0; --lod)
	{
		const auto& bvh = lodBVHs[lod];
		if (bvh.size() <= 1)
			continue;

		const uint32_t baseOffset = lodOffsets[lod];

		for (size_t i = 1; i < bvh.size(); ++i) // Start from 1, skip root
		{
			const auto& pn = bvh[i];
			Renderer::HierarchyNode node = pn.node;
			if (pn.childCount > 0 && node.Internal.IsGroup == 0)
			{
				// Patch internal node offset: local offset - 1 (skip root) + level base
				node.Internal.ChildStartIndex = baseOffset + (pn.localChildStart - 1) + buildArgs.baseNodeIndex;
			}
			products.Hierarchy[baseOffset + (i - 1)] = node;
		}
	}

	if (buildArgs.settings.bOutputDebugInfo)
	{
		// ========== Print stats ==========
		Utility::Printf(L"[BuildStreamingData] Summary:\n");
		Utility::Printf(L"Total Groups: %u\n", static_cast<uint32_t>(products.Groups.size()));
		Utility::Printf(L"Total BVH Nodes: %u\n", static_cast<uint32_t>(products.Hierarchy.size()));
		Utility::Printf(L"Top-level BVH Nodes: %u\n", topSize);
		Utility::Printf(L"LOD Levels: %u\n", maxLodLevel + 1);
	}

	if (buildArgs.settings.bOutputDebugInfo)
	{
		// Stats by LOD level
		for (uint32_t lod = 0; lod <= maxLodLevel; ++lod)
		{
			uint32_t groupCount = static_cast<uint32_t>(lodGroups[lod].size());
			uint32_t bvhCount = static_cast<uint32_t>(lodBVHs[lod].size());
			Utility::Printf(L"  LOD %u: %u groups, %u BVH nodes\n", lod, groupCount, bvhCount);
		}
	}

	if (buildArgs.settings.bOutputDebugInfo)
	{
		// -------------------------------------------------------
		// Dump BVH node contents
		// -------------------------------------------------------
		Utility::Printf(L"--- BVH Nodes Dump (%u nodes) ---\n", static_cast<uint32_t>(products.Hierarchy.size()));
		for (size_t i = 0; i < products.Hierarchy.size(); ++i)
		{
			const auto& node = products.Hierarchy[i];

			// Check IsGroup flag (bitfield shared in union; access Internal.IsGroup)
			if (node.Internal.IsGroup)
			{
				// Is Group node (Leaf)
				// ChildStartIndex/ChildCount are invalid here; print GroupIndex, etc.
				Utility::Printf(L"Node[%u]: IsGroup=YES (Leaf), GroupIndex=%u, MeshletCount=%u, Bounds=(%.3f, %.3f, %.3f, %.3f), Error=%.5f\n",
					static_cast<uint32_t>(i),
					node.Leaf.GroupIndex,
					node.Leaf.MeshletCountMinusOne + 1,
					node.BoundSphere[0], node.BoundSphere[1], node.BoundSphere[2], node.BoundSphere[3],
					node.MaxParrentError);
			}
			else
			{
				// Is internal node
				Utility::Printf(L"Node[%u]: IsGroup=NO,  ChildCount=%u, ChildStartIndex=%u, Bounds=(%.3f, %.3f, %.3f, %.3f), Error=%.5f\n",
					static_cast<uint32_t>(i),
					node.Internal.ChildCount,
					node.Internal.ChildStartIndex,
					node.BoundSphere[0], node.BoundSphere[1], node.BoundSphere[2], node.BoundSphere[3],
					node.MaxParrentError);
			}
		}
		Utility::Printf(L"-----------------------------------\n");
	}

	return products;
}

bool MeshletBuilder::ValidateBuild(
	const MeshletBuildArgs& buildArgs,
	const std::vector<Group>& groups,
	const std::vector<Meshlet>& meshlets)
{
	const uint32_t invalidId = 0xFFFFFFFFu;
	const size_t groupCount = groups.size();
	bool ok = true;
	uint32_t errorCount = 0;

	auto Report = [&](const wchar_t* fmt, auto... args)
	{
		if (errorCount < 64)
			Utility::Printf(fmt, args...);
		errorCount++;
		ok = false;
	};

	if (groupCount == 0 || meshlets.empty())
	{
		Report(L"[MeshletBuilder][Validate] Empty groups or meshlets (groups=%u, meshlets=%u)\n",
			static_cast<uint32_t>(groupCount), static_cast<uint32_t>(meshlets.size()));
		return false;
	}

	std::vector<uint32_t> refineRef(groupCount, 0);

	// Meshlet -> group/refine validation
	for (size_t mi = 0; mi < meshlets.size(); ++mi)
	{
		const Meshlet& m = meshlets[mi];
		if (m.GroupID >= groupCount)
		{
			Report(L"[MeshletBuilder][Validate] Meshlet %u has invalid GroupID=%u (groups=%u)\n",
				static_cast<uint32_t>(mi), m.GroupID, static_cast<uint32_t>(groupCount));
			continue;
		}

		if (m.RefineGroupID != invalidId)
		{
			if (m.RefineGroupID >= groupCount)
			{
				Report(L"[MeshletBuilder][Validate] Meshlet %u has invalid RefineGroupID=%u (groups=%u)\n",
					static_cast<uint32_t>(mi), m.RefineGroupID, static_cast<uint32_t>(groupCount));
			}
			else
			{
				refineRef[m.RefineGroupID]++;
			}
		}
	}

	// Group -> meshlet ownership and basic invariants
	for (size_t gi = 0; gi < groupCount; ++gi)
	{
		const Group& g = groups[gi];
		if (g.MeshletIDs.empty())
		{
			Report(L"[MeshletBuilder][Validate] Group %u has no meshlets\n", static_cast<uint32_t>(gi));
			continue;
		}

		for (uint32_t mid : g.MeshletIDs)
		{
			if (mid >= meshlets.size())
			{
				Report(L"[MeshletBuilder][Validate] Group %u references out-of-range meshlet %u (meshlets=%u)\n",
					static_cast<uint32_t>(gi), mid, static_cast<uint32_t>(meshlets.size()));
				continue;
			}
			if (meshlets[mid].GroupID != gi)
			{
				Report(L"[MeshletBuilder][Validate] Meshlet %u GroupID mismatch (meshlet.GroupID=%u, expected=%u)\n",
					mid, meshlets[mid].GroupID, static_cast<uint32_t>(gi));
			}
		}

		if (std::isinf(g.ParrentError) && refineRef[gi] > 0)
		{
			Report(L"[MeshletBuilder][Validate] Group %u has infinite error but is referenced by %u coarse meshlets\n",
				static_cast<uint32_t>(gi), refineRef[gi]);
		}
	}

	// LOD monotonic + continuity checks
	for (size_t mi = 0; mi < meshlets.size(); ++mi)
	{
		const Meshlet& m = meshlets[mi];
		if (m.RefineGroupID == invalidId || m.RefineGroupID >= groupCount || m.GroupID >= groupCount)
			continue;

		const Group& coarse = groups[m.GroupID];
		const Group& fine = groups[m.RefineGroupID];

		if (coarse.LODLevel <= fine.LODLevel)
		{
			Report(L"[MeshletBuilder][Validate] LOD order invalid: meshlet %u coarse LOD=%u, refine LOD=%u\n",
				static_cast<uint32_t>(mi), coarse.LODLevel, fine.LODLevel);
		}

		if (!std::isfinite(fine.ParrentError))
		{
			Report(L"[MeshletBuilder][Validate] Meshlet %u references refine group %u with non-finite error\n",
				static_cast<uint32_t>(mi), m.RefineGroupID);
		}

		if (coarse.ParrentError + kValidateEpsilon < fine.ParrentError)
		{
			Report(L"[MeshletBuilder][Validate] Error not monotonic: meshlet %u coarseErr=%.6f < refineErr=%.6f\n",
				static_cast<uint32_t>(mi), coarse.ParrentError, fine.ParrentError);
		}

		// Ensure culling bounds are conservative vs refine group bounds
		if (!SphereContains(m.BoundSphere, fine.GroupSphere, kValidateEpsilon))
		{
			Report(L"[MeshletBuilder][Validate] Bounds not conservative: meshlet %u bound does not enclose refine group %u\n",
				static_cast<uint32_t>(mi), m.RefineGroupID);
		}
	}

	if (buildArgs.settings.bOutputDebugInfo)
	{
		Utility::Printf(L"[MeshletBuilder][Validate] Done. groups=%u meshlets=%u errors=%u\n",
			static_cast<uint32_t>(groupCount), static_cast<uint32_t>(meshlets.size()), errorCount);
	}

	return ok;
}

std::vector<Renderer::HierarchyNode> MeshletBuilder::BuildHierarchy(
	const std::vector<Renderer::HierarchyNode>& initNodes,
	uint32_t maxBVHNodeChildren,
	std::vector<uint32_t>& outInitNodesReorderMap)
{
	if (initNodes.empty())
		return {};

    // Handle single-node case: if it's a group node, create a parent
	if (initNodes.size() == 1)
	{
		outInitNodesReorderMap[0] = 0;
		if (initNodes[0].Internal.IsGroup == 1)
		{
			// Create a parent for a single group node
			HierarchyNode parent{};
			parent.Internal.IsGroup = 0;
			parent.Internal.ChildCount = 1;
			parent.Internal.ChildStartIndex = 1; // Child node at index 1
			std::copy(initNodes[0].BoundSphere, initNodes[0].BoundSphere + 4, parent.BoundSphere);
			std::copy(initNodes[0].BBoxMin, initNodes[0].BBoxMin + 3, parent.BBoxMin);
			std::copy(initNodes[0].BBoxMax, initNodes[0].BBoxMax + 3, parent.BBoxMax);
			parent.MaxParrentError = initNodes[0].MaxParrentError;

			// Return [parent, child]
			std::vector<HierarchyNode> result(2);
			result[0] = parent;
			result[1] = initNodes[0];
			return result;
		}
		return initNodes;
	}

	const uint32_t maxChildren = maxBVHNodeChildren;

    // levels[0] = leaf level, levels[N] = root level
	std::vector<std::vector<HierarchyNode>> levels(1);

    // Initialize leaf level
	levels[0] = initNodes;//std::move(initNodes);

    // Build bottom-up
	while (levels.back().size() > 1)
	{
		const auto& currentLevel = levels.back();
		const size_t nodeCount = currentLevel.size();

		// Extract sphere centers for spatial clustering
		std::vector<float> centers(nodeCount * 3);
		for (size_t i = 0; i < nodeCount; ++i)
		{
			centers[i * 3 + 0] = currentLevel[i].BoundSphere[0];
			centers[i * 3 + 1] = currentLevel[i].BoundSphere[1];
			centers[i * 3 + 2] = currentLevel[i].BoundSphere[2];
		}

		// Spatial clustering
		std::vector<unsigned int> clusterIndices(nodeCount);
		meshopt_spatialClusterPoints(
			clusterIndices.data(),
			centers.data(),
			nodeCount,
			sizeof(float) * 3,
			maxChildren);

		if (levels.size() == 1)
		{
			// Output leaf-level reorder mapping
			for (size_t i = 0; i < nodeCount; ++i)
			{
				outInitNodesReorderMap[i] = clusterIndices[i];
			}
		}

		uint32_t clusterCount = (static_cast<uint32_t>(nodeCount) + maxChildren - 1) / maxChildren;


		// Count nodes per cluster
		std::vector<uint32_t> clusterSizes(clusterCount, maxChildren);
		if (nodeCount % maxChildren != 0)
			clusterSizes.back() = nodeCount % maxChildren;

		// Compute start offset of each cluster in reorder array
		std::vector<uint32_t> clusterStarts(clusterCount + 1, 0);
		for (size_t i = 0; i < clusterCount; ++i)
			clusterStarts[i + 1] = clusterStarts[i] + clusterSizes[i];

		// Reorder current level nodes by cluster (in-place to temp array)
		std::vector<HierarchyNode> sortedLevel(nodeCount);
		for (size_t i = 0; i < nodeCount; ++i)
		{
			sortedLevel[i] = currentLevel[clusterIndices[i]];
		}

		// Replace current level with sorted version
		levels.back() = std::move(sortedLevel);

		// Build parent level
		std::vector<HierarchyNode> parentLevel;
		parentLevel.reserve(clusterCount);

		for (size_t c = 0; c < clusterCount; ++c)
		{
			if (clusterSizes[c] == 0)
				continue;

			HierarchyNode parent{};
			parent.Internal.IsGroup = 0;
			parent.Internal.ChildCount = clusterSizes[c];
			parent.Internal.ChildStartIndex = clusterStarts[c];

			// Merge bounding spheres and error
			const auto& sortedCurrent = levels.back();
			float mergedSphere[4];
			std::copy(sortedCurrent[clusterStarts[c]].BoundSphere,
				sortedCurrent[clusterStarts[c]].BoundSphere + 4,
				mergedSphere);
			float mergedMin[3];
			float mergedMax[3];
			std::copy(sortedCurrent[clusterStarts[c]].BBoxMin,
				sortedCurrent[clusterStarts[c]].BBoxMin + 3,
				mergedMin);
			std::copy(sortedCurrent[clusterStarts[c]].BBoxMax,
				sortedCurrent[clusterStarts[c]].BBoxMax + 3,
				mergedMax);
			float maxError = sortedCurrent[clusterStarts[c]].MaxParrentError;

			for (uint32_t j = 1; j < clusterSizes[c]; ++j)
			{
				const auto& child = sortedCurrent[clusterStarts[c] + j];
				MergeSphere(mergedSphere, child.BoundSphere, mergedSphere);
				MergeAABB(mergedMin, mergedMax, child.BBoxMin, child.BBoxMax, mergedMin, mergedMax);
				maxError = std::max(maxError, child.MaxParrentError);
			}

			std::copy(mergedSphere, mergedSphere + 4, parent.BoundSphere);
			std::copy(mergedMin, mergedMin + 3, parent.BBoxMin);
			std::copy(mergedMax, mergedMax + 3, parent.BBoxMax);
			parent.MaxParrentError = maxError;

			parentLevel.push_back(std::move(parent));
		}

		levels.push_back(std::move(parentLevel));
	}

    // Flatten: order from root to leaf
	std::vector<size_t> levelOffsets(levels.size());
	size_t totalNodes = 0;
	for (int32_t lvl = static_cast<int32_t>(levels.size()) - 1; lvl >= 0; --lvl)
	{
		levelOffsets[lvl] = totalNodes;
		totalNodes += levels[lvl].size();
	}

	std::vector<Renderer::HierarchyNode> result(totalNodes);

	for (int32_t lvl = static_cast<int32_t>(levels.size()) - 1; lvl >= 0; --lvl)
	{
		const size_t baseOffset = levelOffsets[lvl];
		const size_t childLevelOffset = (lvl > 0) ? levelOffsets[lvl - 1] : 0;

		for (size_t i = 0; i < levels[lvl].size(); ++i)
		{
			auto& nwc = levels[lvl][i];
			Renderer::HierarchyNode node = nwc;
			// Set ChildStartIndex (internal nodes only)
			if (nwc.Internal.ChildCount > 0 && node.Internal.IsGroup == 0)
			{
				node.Internal.ChildStartIndex = static_cast<uint32_t>(
					childLevelOffset + nwc.Internal.ChildStartIndex);
			}

			result[baseOffset + i] = node;
		}
	}

	return result;
}
