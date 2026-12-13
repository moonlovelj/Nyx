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

#include <cstdint>
#include <string>
#include <vector>

enum TexConversionFlags
{
    kSRGB = 1,          // Texture contains sRGB colors
    kPreserveAlpha = 2, // Keep four channels
    kNormalMap = 4,     // Texture contains normals
    kBumpToNormal = 8,  // Generate a normal map from a bump map
    kDefaultBC = 16,    // Apply standard block compression (BC1-5)
    kQualityBC = 32,    // Apply quality block compression (BC6H/7)
    kFlipVertical = 64,
    kFloat32HDR = 128,
};

inline uint8_t TextureOptions(bool sRGB, bool hasAlpha=false, bool invertY=false)
{
    return kDefaultBC | kQualityBC | (sRGB ? kSRGB : 0) |
        (hasAlpha ? kPreserveAlpha : 0) | (invertY ? kFlipVertical : 0);
}

// Rebuild source-derived DDS caches when stale or incompatible with the converter
// version/flags (.dds.nyxcache), requested format, or full mip chain.
// Existing DDS source files and DDS-only packages are kept as authored.
bool CompileTextureOnDemand(const std::wstring& originalFile, uint32_t flags);

// Loads a non-DDS texture such as TGA, PNG, or JPG, then converts it to a more optimal
// DDS format with a full mip chain.  Resultant file has the same path with the file extension
// changed to "DDS".
bool ConvertToDDS(
    const std::wstring& filePath,	// UTF8-encoded path to source file
    uint32_t Flags                  // flags ORed together
);

// Build or validate a single-texture .nyxvt container (textureId = 0) with a full BC7 mip chain
// at the source image's original logical dimensions (including non-multiple-of-4 sizes).
bool CompileTextureToNyxVt(
    const std::wstring& originalFile,
    const std::wstring& nyxvtFile,
    uint32_t flags,
    bool forceRebuild = false,
    bool enableLz4 = true);

// Build or validate a scene-wide .nyxvt container (one .nyxvt per .mini scene) containing all
// referenced material textures at their original logical dimensions as BC7 mip chains.
// Automatically rebuilds when missing, version-mismatched, or when any source file/flags changed.
bool CompileSceneTexturesToNyxVt(
    const std::wstring& nyxvtFile,
    const std::wstring& basePath,
    const std::vector<std::wstring>& textureNames,
    const std::vector<uint8_t>& textureOptions,
    bool forceRebuild = false,
    bool enableLz4 = true);
