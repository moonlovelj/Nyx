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
// Author:   James Stanard
//

#pragma once

#include "../Core/Math/Matrix3.h"
#include "../Core/Math/Matrix4.h"
#include "glTFLoader.h"
#include <cstdint>

struct InstanceConstants
{
    float BBoxMin[3];
    float BBoxMax[3];
    uint32_t MeshBufferIdx;
    uint32_t JointBufferIdx;
};

// Per-instance
struct MeshConstants
{
    Math::Matrix4 World;         // Local to world
    Math::Matrix3 WorldIT;       // Local normal to world normal
};

// Per-model (shared between .mini on disk and GPU MaterialConstants buffer)
struct MaterialConstants
{
    float baseColorFactor[4]; // default=[1,1,1,1]
    float emissiveFactor[3]; // default=[0,0,0]
    float normalTextureScale; // default=1
    float metallicFactor; // default=1
    float roughnessFactor; // default=1
    union
    {
        uint32_t flags;
        struct
        {
            uint32_t _reservedUvBits : 5; 

            // Three special modes
            uint32_t twoSided : 1;
            uint32_t alphaTest : 1;
            uint32_t alphaBlend : 1;

            uint32_t _pad : 8;

            uint32_t alphaRef : 16; // half float
        };
    };

    uint32_t TextureBindingStartIndex;
    uint32_t TextureBindingCount;
};
static_assert(sizeof(MaterialConstants) == 52, "MaterialConstants must match MaterialConstant in CommonResources.slang");
