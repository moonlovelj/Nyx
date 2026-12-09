#pragma once
#include "../Core/GpuBuffer.h"
#include "Renderer.h"
#include "Model.h"
#include "MeshletStructs.h"

namespace GeometryStreaming
{
	extern StructuredBuffer m_HierarchyNodesGPU;
    extern StructuredBuffer m_GroupNodeIndicesGPU;
	// Stable CPU chunk slots; released/retiring entries have no resource.
	extern std::vector<ByteAddressBuffer> m_GeometryChunksGPU;
	extern StructuredBuffer m_GroupDataLocationGPU;
	extern std::vector<Renderer::GroupDataLocation> m_GroupDataLocations;
	extern ByteAddressBuffer m_GeometryStreamingRequestMaskGPU;

	bool Initialize(const Model& model);
	bool PinRootPages(Model* model);
	void Shutdown();

	void Update(uint32_t frameIndex); 
	// Called when the main view records a fresh visibility cull.
	void NotifyCullFrame();
	struct StreamingStats
	{
		uint32_t ResidentSlots = 0;
		uint32_t CapacitySlots = 0;
		uint32_t ActiveChunks = 0;
		uint64_t AllocatedBytes = 0;
		uint32_t FreeingChunks = 0;
		uint32_t PendingIoPages = 0;
		float AdaptiveLodScale = 1.0f;
	};

	uint32_t GetUploadVersion();
	float GetAdaptiveLodScale();
	StreamingStats GetStats();
}
