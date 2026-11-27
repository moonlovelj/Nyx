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

#include "TextureConvert.h"
#include "../Core/Utility.h"
#include "../Core/NyxVtContainer.h"
#include <d3d11.h>
#include "DirectXTex.h"
#include <algorithm>
#include <cstring>
#include <mutex>
#include <fstream>
#include <sys/stat.h>

#pragma comment(lib, "d3d11.lib")

using namespace DirectX;

#define GetFlag(f) ((Flags & f) != 0)

namespace
{
    // Format and timestamps cannot identify DDS files made by the old converter,
    // which applied an extra sRGB encoding to color PNGs without metadata.
    constexpr uint32_t kTextureCacheMagic = 0x4354584e; // NXTC
    constexpr uint32_t kTextureCacheVersion = 1;

    bool IsTextureCacheCurrent(const std::wstring& ddsFile, uint32_t flags)
    {
        uint32_t stamp[3] = {};
        std::ifstream file(ddsFile + L".nyxcache", std::ios::binary);
        return file.read(reinterpret_cast<char*>(stamp), sizeof(stamp)) &&
            stamp[0] == kTextureCacheMagic && stamp[1] == kTextureCacheVersion && stamp[2] == flags;
    }

    DXGI_FORMAT GetOutputFormat(uint32_t flags, bool isHDR, size_t width, size_t height)
    {
        const bool compressed = (flags & (kDefaultBC | kQualityBC)) != 0 &&
            width % 4 == 0 && height % 4 == 0;
        if (isHDR)
        {
            if (compressed)
                return DXGI_FORMAT_BC6H_UF16;
            return (flags & kFloat32HDR) != 0 ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
        }

        const bool srgb = (flags & kSRGB) != 0;
        if (!compressed)
            return srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
        if ((flags & kQualityBC) != 0)
            return srgb ? DXGI_FORMAT_BC7_UNORM_SRGB : DXGI_FORMAT_BC7_UNORM;
        if ((flags & kPreserveAlpha) != 0)
            return srgb ? DXGI_FORMAT_BC3_UNORM_SRGB : DXGI_FORMAT_BC3_UNORM;
        return srgb ? DXGI_FORMAT_BC1_UNORM_SRGB : DXGI_FORMAT_BC1_UNORM;
    }

    size_t GetFullMipCount(size_t width, size_t height)
    {
        size_t count = 1;
        for (size_t dim = std::max(width, height); dim > 1; dim >>= 1)
            ++count;
        return count;
    }

    HRESULT CompressTexture(const ScratchImage& source, DXGI_FORMAT format, ScratchImage& result)
    {
        if (format == DXGI_FORMAT_BC7_UNORM || format == DXGI_FORMAT_BC7_UNORM_SRGB ||
            format == DXGI_FORMAT_BC6H_UF16 || format == DXGI_FORMAT_BC6H_SF16)
        {
            struct GpuEncoder
            {
                Microsoft::WRL::ComPtr<ID3D11Device> Device;
                std::mutex Mutex;
                GpuEncoder()
                {
                    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0 };
                    const HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                        levels, _countof(levels), D3D11_SDK_VERSION, Device.GetAddressOf(), nullptr, nullptr);
                    Utility::Print(SUCCEEDED(hr) ? "Using GPU BC6H/BC7 texture compression.\n" :
                        "GPU texture encoder unavailable; using CPU compression.\n");
                }
            };
            static GpuEncoder encoder;
            // DirectXTex uses the device's immediate context, which must not be shared concurrently.
            std::lock_guard<std::mutex> lock(encoder.Mutex);
            if (encoder.Device)
            {
                const HRESULT hr = Compress(encoder.Device.Get(), source.GetImages(), source.GetImageCount(),
                    source.GetMetadata(), format, TEX_COMPRESS_DEFAULT, TEX_ALPHA_WEIGHT_DEFAULT, result);
                if (SUCCEEDED(hr))
                    return hr;
                Utility::Printf("GPU texture compression failed (%08X); falling back to CPU.\n", hr);
            }
        }
        return Compress(source.GetImages(), source.GetImageCount(), source.GetMetadata(),
            format, TEX_COMPRESS_DEFAULT, 0.5f, result);
    }
}

bool CompileTextureOnDemand(const std::wstring& originalFile, uint32_t flags)
{
    if (Utility::ToLower(Utility::GetFileExtension(originalFile)) == L"dds")
    {
        struct _stat64 sourceStat;
        return _wstat64(originalFile.c_str(), &sourceStat) == 0;
    }
    std::wstring ddsFile = Utility::RemoveExtension(originalFile) + L".dds";

    struct _stat64 ddsFileStat, srcFileStat;

    bool srcFileMissing = _wstat64(originalFile.c_str(), &srcFileStat) == -1;
    bool ddsFileMissing = _wstat64(ddsFile.c_str(), &ddsFileStat) == -1;

    if (srcFileMissing && ddsFileMissing)
    {
        Utility::Printf("Texture %ws is missing.\n", Utility::RemoveBasePath(originalFile).c_str());
        return false;
    }

    if (srcFileMissing)
        return !ddsFileMissing; // Packaged content may contain only the precompiled DDS.

    bool incompatible = false;
    if (!ddsFileMissing)
    {
        TexMetadata cachedMetadata = {};
        const std::wstring ext = Utility::ToLower(Utility::GetFileExtension(originalFile));
        const bool isHDR = ext == L"hdr" || ext == L"exr";
        incompatible = !IsTextureCacheCurrent(ddsFile, flags) ||
            FAILED(GetMetadataFromDDSFile(ddsFile.c_str(), DDS_FLAGS_NONE, cachedMetadata)) ||
            cachedMetadata.format != GetOutputFormat(flags, isHDR, cachedMetadata.width, cachedMetadata.height) ||
            cachedMetadata.mipLevels != GetFullMipCount(cachedMetadata.width, cachedMetadata.height);
    }
    if (ddsFileMissing || ddsFileStat.st_mtime < srcFileStat.st_mtime || incompatible)
    {
        Utility::Printf("DDS texture %ws missing, stale, or conversion policy changed. Rebuilding.\n", Utility::RemoveBasePath(originalFile).c_str());
        return ConvertToDDS(originalFile, flags);
    }
    return true;
}

bool ConvertToDDS( const std::wstring& filePath, uint32_t Flags )
{
    bool bInterpretAsSRGB =	GetFlag(kSRGB);
    bool bPreserveAlpha =	GetFlag(kPreserveAlpha);
    bool bContainsNormals = GetFlag(kNormalMap);
    bool bBumpMap =			GetFlag(kBumpToNormal);
    bool bBlockCompress = GetFlag(kDefaultBC) || GetFlag(kQualityBC);
    bool bFlipImage =       GetFlag(kFlipVertical);
    bool bFloat32HDR = GetFlag(kFloat32HDR);

    // Can't be both
	ASSERT(!bInterpretAsSRGB || !bContainsNormals, "Texture cannot be both sRGB and NormalMap: %ws\n", filePath.c_str());
	ASSERT(!bPreserveAlpha || !bContainsNormals, "Texture cannot be both Alpha and NormalMap: %ws\n", filePath.c_str());

    Utility::Printf( "Converting file \"%ws\" to DDS.\n", filePath.c_str() );

    // Get extension as utf8 (ascii)
    std::wstring ext = Utility::ToLower(Utility::GetFileExtension(filePath));

    // Load texture image
    TexMetadata info;
    std::unique_ptr<ScratchImage> image(new ScratchImage);

    bool isHDR = false;
    if ( ext == L"dds" )
    {
        // TODO:  It might be desired to compress or recompress existing DDS files
        //Utility::Printf("Ignoring existing DDS \"%ws\".\n", filePath.c_str());
        //return false;

        HRESULT hr = LoadFromDDSFile( filePath.c_str(), DDS_FLAGS_NONE, &info, *image );
        if (FAILED(hr))
        {
            Utility::Printf( "Could not load texture \"%ws\" (DDS: %08X).\n", filePath.c_str(), hr );
            return false;
        }
    }
    else if ( ext == L"tga" )
    {
        HRESULT hr = LoadFromTGAFile( filePath.c_str(), &info, *image );
        if (FAILED(hr))
        {
            Utility::Printf( "Could not load texture \"%ws\" (TGA: %08X).\n", filePath.c_str(), hr );
            return false;
        }
    }
    else if ( ext == L"hdr" )
    {
        isHDR = true;
        HRESULT hr = LoadFromHDRFile( filePath.c_str(), &info, *image );
        if (FAILED(hr))
        {
            Utility::Printf( "Could not load texture \"%ws\" (HDR: %08X).\n", filePath.c_str(), hr );
            return false;
        }
    }
    else if ( ext == L"exr" )
    {
#ifdef USE_OPENEXR
        isHDR = true;
        HRESULT hr = LoadFromEXRFile(filePath.c_str(), &info, *image);
        if (FAILED(hr))
        {
            Utility::Printf("Could not load texture \"%ws\" (EXR: %08X).\n", filePath.c_str(), hr);
            return false;
        }
#else
        Utility::Printf("OpenEXR not supported for this build of the content exporter\n");
        return false;
#endif
    }
    else
    {
        // The material slot determines color space, regardless of PNG metadata.
        // FORCE_SRGB is a WIC *save* flag, not a load-time interpretation flag.
        // Ignore embedded metadata and apply the material slot's interpretation below.
        const WIC_FLAGS wicFlags = WIC_FLAGS_IGNORE_SRGB;

        HRESULT hr = LoadFromWICFile( filePath.c_str(), wicFlags, &info, *image );
        if (FAILED(hr))
        {
            Utility::Printf( "Could not load texture \"%ws\" (WIC: %08X).\n", filePath.c_str(), hr );
            return false;
        }
    }

    if (!isHDR && ext != L"dds")
    {
        // These are already encoded color samples (or raw data samples). Retag
        // without changing the bytes before Convert/GenerateMipMaps; converting
        // UNORM -> UNORM_SRGB directly would encode the color a second time.
        const DXGI_FORMAT interpretedFormat = bInterpretAsSRGB ? MakeSRGB(info.format) : MakeLinear(info.format);
        if (interpretedFormat != info.format && !image->OverrideFormat(interpretedFormat))
        {
            Utility::Printf("Could not interpret texture color space: %ws\n", filePath.c_str());
            return false;
        }
        info.format = image->GetMetadata().format;
    }

    if ( info.width > 16384 || info.height > 16384 )
    {
        Utility::Printf("Texture size (%Iu,%Iu) too large for feature level 11.0 or later (16384) \"%ws\".\n",
            info.width, info.height, filePath.c_str());
        return false;
    }

    if (bFlipImage)
    {
        std::unique_ptr<ScratchImage> timage(new ScratchImage);

        HRESULT hr = FlipRotate( image->GetImages()[0], TEX_FR_FLIP_VERTICAL, *timage );

        if (FAILED(hr))
        {
            Utility::Printf( "Could not flip image \"%ws\" (%08X).\n", filePath.c_str(), hr );
            return false;
        }
        else
        {
            image.swap(timage);
        }
       
    }

    DXGI_FORMAT tformat;
    const DXGI_FORMAT cformat = GetOutputFormat(Flags, isHDR, info.width, info.height);

    if (isHDR)
    {
        tformat = bFloat32HDR ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    }
    else
    {
        tformat = bInterpretAsSRGB ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    }

    if (bBumpMap)
    {
        std::unique_ptr<ScratchImage> timage(new ScratchImage);

        HRESULT hr = ComputeNormalMap(image->GetImages(), image->GetImageCount(), image->GetMetadata(),
            CNMAP_CHANNEL_LUMINANCE, 10.0f, tformat, *timage);

        if (FAILED(hr))
        {
            Utility::Printf( "Could not compute normal map for \"%ws\" (%08X).\n", filePath.c_str(), hr );
            return false;
        }
        else
        {
            image.swap(timage);
            info.format = tformat;
        }
    }
    else if ( info.format != tformat )
    {
        std::unique_ptr<ScratchImage> timage(new ScratchImage);

        // 16-bit PNG and other formats without an sRGB DXGI variant cannot be
        // retagged above. Explicitly interpret both sides as sRGB so reducing
        // their bit depth preserves encoded RGB samples (alpha stays linear).
        const TEX_FILTER_FLAGS conversionFilter = bInterpretAsSRGB && !isHDR && ext != L"dds" ?
            TEX_FILTER_SRGB : TEX_FILTER_DEFAULT;
        HRESULT hr = Convert( image->GetImages(), image->GetImageCount(), image->GetMetadata(),
            tformat, conversionFilter, 0.5f, *timage );

        if (FAILED(hr))
        {
            Utility::Printf( "Could not convert \"%ws\" (%08X).\n", filePath.c_str(), hr );
            return false;
        }
        else
        {
            image.swap(timage);
            info.format = tformat;
        }
    }

    // Handle mipmaps
    if (info.mipLevels == 1)
    {
        std::unique_ptr<ScratchImage> timage(new ScratchImage);

        HRESULT hr = GenerateMipMaps( image->GetImages(), image->GetImageCount(), image->GetMetadata(), TEX_FILTER_DEFAULT, 0, *timage );

        if (FAILED(hr))
        {
            Utility::Printf( "Failing generating mimaps for \"%ws\" (WIC: %08X).\n", filePath.c_str(), hr );
            return false;
        }
        else
        {
            image.swap(timage);
        }
    }

    // Handle compression
    if (bBlockCompress)
    {
        if (info.width % 4 || info.height % 4)
        {
            Utility::Printf( "Texture size (%Iux%Iu) not a multiple of 4 \"%ws\", so skipping compress\n", info.width, info.height, filePath.c_str() );
        }
        else
        {
            std::unique_ptr<ScratchImage> timage(new ScratchImage);

            HRESULT hr = CompressTexture(*image, cformat, *timage);
            if (FAILED(hr))
            {
                Utility::Printf( "Failing compressing \"%ws\" (WIC: %08X).\n", filePath.c_str(), hr );
                return false;
            }
            else
            {
                image.swap(timage);
            }
        }
    }

    // Rename file extension to DDS
    const std::wstring wDest = Utility::RemoveExtension(filePath) + L".dds";
    const std::wstring temporaryFile = wDest + L".tmp." + std::to_wstring(GetCurrentProcessId()) +
        L"." + std::to_wstring(GetCurrentThreadId());
    
    // Save DDS
    HRESULT hr = SaveToDDSFile(image->GetImages(), image->GetImageCount(), image->GetMetadata(), DDS_FLAGS_NONE, temporaryFile.c_str());
    if( FAILED( hr ) )
    {
        Utility::Printf( "Could not write texture to file \"%ws\" (%08X).\n", wDest.c_str(), hr );
        DeleteFileW(temporaryFile.c_str());
        return false;
    }
    // Do not let an old stamp certify new bytes if publication is interrupted,
    // especially for flags (e.g. vertical flip) which do not change the format.
    const std::wstring stampFile = wDest + L".nyxcache";
    if (!DeleteFileW(stampFile.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND)
    {
        Utility::Printf("Could not invalidate texture cache version: %ws\n", stampFile.c_str());
        DeleteFileW(temporaryFile.c_str());
        return false;
    }
    // Publish only complete output; a failed conversion leaves the previous DDS intact.
    if (!MoveFileExW(temporaryFile.c_str(), wDest.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        Utility::Printf("Could not replace DDS cache \"%ws\" (%u).\n", wDest.c_str(), GetLastError());
        DeleteFileW(temporaryFile.c_str());
        return false;
    }

    // Publish the stamp only after the complete DDS. Missing/old stamps trigger
    // conversion again; DDS-only packages and authored DDS bypass this check.
    const uint32_t stamp[] = {kTextureCacheMagic, kTextureCacheVersion, Flags};
    const std::wstring temporaryStamp = temporaryFile + L".nyxcache";
    std::ofstream cache(temporaryStamp, std::ios::binary);
    cache.write(reinterpret_cast<const char*>(stamp), sizeof(stamp));
    cache.close();
    if (!cache || !MoveFileExW(temporaryStamp.c_str(), stampFile.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        Utility::Printf("Could not publish texture cache version: %ws\n", stampFile.c_str());
        DeleteFileW(temporaryStamp.c_str());
        return false;
    }

    return true;
}

namespace
{
    constexpr uint32_t kNyxVtConverterPolicyVersion = 1u;
    // Internal flag stored in NyxVtTextureEntry::ConversionFlags when an active slot
    // was intentionally left empty (unsupported/missing source) so cache validation
    // does not rebuild the entire .nyxvt on every launch unless the source changes.
    constexpr uint32_t kNyxVtSkippedSlotFlag = 1u << 31;

    struct SourceFileStamp
    {
        bool Exists = false;
        uint64_t FileSize = 0;
        int64_t WriteTime = 0;
    };

    SourceFileStamp QuerySourceFileStamp(const std::wstring& path)
    {
        SourceFileStamp stamp;
        struct _stat64 st = {};
        if (_wstat64(path.c_str(), &st) == 0)
        {
            stamp.Exists = true;
            stamp.FileSize = static_cast<uint64_t>(st.st_size);
            stamp.WriteTime = static_cast<int64_t>(st.st_mtime);
        }
        return stamp;
    }

    uint64_t ComputeSceneManifestHash(
        const std::vector<std::wstring>& textureNames,
        const std::vector<uint32_t>& conversionFlags)
    {
        uint64_t hash = Graphics::HashNyxVtBytes(&kNyxVtConverterPolicyVersion, sizeof(kNyxVtConverterPolicyVersion));
        const uint32_t count = static_cast<uint32_t>(textureNames.size());
        hash = Graphics::HashNyxVtBytes(&count, sizeof(count), hash);
        for (size_t i = 0; i < textureNames.size(); ++i)
        {
            const uint64_t pathHash = Graphics::HashNyxVtSourcePath(textureNames[i]);
            hash = Graphics::HashNyxVtBytes(&pathHash, sizeof(pathHash), hash);
            const uint32_t flags = conversionFlags[i];
            hash = Graphics::HashNyxVtBytes(&flags, sizeof(flags), hash);
        }
        return hash;
    }

    bool IsHdrDxgiFormat(DXGI_FORMAT format)
    {
        switch (format)
        {
        case DXGI_FORMAT_BC6H_TYPELESS:
        case DXGI_FORMAT_BC6H_UF16:
        case DXGI_FORMAT_BC6H_SF16:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R16_FLOAT:
            return true;
        default:
            return false;
        }
    }

    struct BuiltVtTexture
    {
        uint32_t Width = 0;
        uint32_t Height = 0;
        DXGI_FORMAT Format = DXGI_FORMAT_UNKNOWN;
        std::vector<ScratchImage> OwnedImages;
        std::vector<Graphics::NyxVtMipSliceInput> MipSlices;
    };

    bool BuildVtMipChainFromSource(
        const std::wstring& filePath,
        uint32_t flags,
        BuiltVtTexture& outTexture)
    {
        outTexture = {};

        const bool bInterpretAsSRGB = (flags & kSRGB) != 0;
        const bool bContainsNormals = (flags & kNormalMap) != 0;
        const bool bBumpMap = (flags & kBumpToNormal) != 0;
        const bool bFlipImage = (flags & kFlipVertical) != 0;

        ASSERT(!bInterpretAsSRGB || !bContainsNormals, "Texture cannot be both sRGB and NormalMap: %ws\n", filePath.c_str());

        const std::wstring ext = Utility::ToLower(Utility::GetFileExtension(filePath));
        bool isHdr = false;

        TexMetadata info = {};
        std::unique_ptr<ScratchImage> image(new ScratchImage);
        HRESULT hr = E_FAIL;

        if (ext == L"dds")
        {
            hr = LoadFromDDSFile(filePath.c_str(), DDS_FLAGS_NONE, &info, *image);
            if (SUCCEEDED(hr))
                isHdr = IsHdrDxgiFormat(info.format);
        }
        else if (ext == L"hdr")
        {
            isHdr = true;
            hr = LoadFromHDRFile(filePath.c_str(), &info, *image);
        }
        else if (ext == L"exr")
        {
#ifdef USE_OPENEXR
            isHdr = true;
            hr = LoadFromEXRFile(filePath.c_str(), &info, *image);
#else
            Utility::Printf("OpenEXR not supported for .nyxvt build: \"%ws\".\n", filePath.c_str());
            return false;
#endif
        }
        else if (ext == L"tga")
        {
            hr = LoadFromTGAFile(filePath.c_str(), &info, *image);
        }
        else
        {
            hr = LoadFromWICFile(filePath.c_str(), WIC_FLAGS_IGNORE_SRGB, &info, *image);
        }

        if (FAILED(hr))
        {
            Utility::Printf("Could not load texture \"%ws\" for .nyxvt (%08X).\n", filePath.c_str(), hr);
            return false;
        }

        if (info.dimension != TEX_DIMENSION_TEXTURE2D || info.arraySize != 1)
        {
            Utility::Printf("Unsupported non-2D/array texture \"%ws\" for .nyxvt.\n", filePath.c_str());
            return false;
        }

        if (info.width == 0 || info.height == 0 || info.width > 16384 || info.height > 16384)
        {
            Utility::Printf("Texture size (%Iu,%Iu) out of supported range for \"%ws\".\n",
                info.width, info.height, filePath.c_str());
            return false;
        }

        const DXGI_FORMAT targetBcFormat = isHdr
            ? (info.format == DXGI_FORMAT_BC6H_SF16 ? DXGI_FORMAT_BC6H_SF16 : DXGI_FORMAT_BC6H_UF16)
            : (bInterpretAsSRGB ? DXGI_FORMAT_BC7_UNORM_SRGB : DXGI_FORMAT_BC7_UNORM);
        const size_t fullMipCount = GetFullMipCount(info.width, info.height);

        // Fast lossless repack if the source DDS is already BC6H (HDR) or BC7 (LDR) with a complete mip chain.
        const bool isFastRepackCandidate = ext == L"dds" && !bFlipImage && !bBumpMap && info.mipLevels == fullMipCount &&
            (isHdr
                ? (info.format == DXGI_FORMAT_BC6H_UF16 || info.format == DXGI_FORMAT_BC6H_SF16)
                : (info.format == DXGI_FORMAT_BC7_UNORM || info.format == DXGI_FORMAT_BC7_UNORM_SRGB));
        if (isFastRepackCandidate)
        {
            if (info.format != targetBcFormat)
                image->OverrideFormat(targetBcFormat);

            outTexture.Width = static_cast<uint32_t>(info.width);
            outTexture.Height = static_cast<uint32_t>(info.height);
            outTexture.Format = targetBcFormat;
            outTexture.OwnedImages.push_back(std::move(*image));
            const ScratchImage& stored = outTexture.OwnedImages.back();
            outTexture.MipSlices.resize(fullMipCount);
            for (size_t mip = 0; mip < fullMipCount; ++mip)
            {
                const Image* img = stored.GetImage(mip, 0, 0);
                if (img == nullptr)
                    return false;
                outTexture.MipSlices[mip].Data = img->pixels;
                outTexture.MipSlices[mip].RowPitch = static_cast<uint32_t>(img->rowPitch);
                outTexture.MipSlices[mip].SlicePitch = static_cast<uint32_t>(img->slicePitch);
            }
            return true;
        }

        if (!isHdr && ext != L"dds")
        {
            const DXGI_FORMAT interpretedFormat = bInterpretAsSRGB ? MakeSRGB(info.format) : MakeLinear(info.format);
            if (interpretedFormat != info.format && !image->OverrideFormat(interpretedFormat))
            {
                Utility::Printf("Could not interpret texture color space for .nyxvt: %ws\n", filePath.c_str());
                return false;
            }
            info.format = image->GetMetadata().format;
        }

        const DXGI_FORMAT workFormat = isHdr
            ? DXGI_FORMAT_R32G32B32A32_FLOAT
            : (bInterpretAsSRGB ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM);
        const size_t workPixelBytes = isHdr ? 16u : 4u;

        if (IsCompressed(info.format))
        {
            std::unique_ptr<ScratchImage> decompressed(new ScratchImage);
            hr = Decompress(image->GetImages(), image->GetImageCount(), image->GetMetadata(), workFormat, *decompressed);
            if (FAILED(hr))
            {
                Utility::Printf("Failed decompressing \"%ws\" for .nyxvt (%08X).\n", filePath.c_str(), hr);
                return false;
            }
            image.swap(decompressed);
            info = image->GetMetadata();
        }

        if (bFlipImage)
        {
            std::unique_ptr<ScratchImage> flipped(new ScratchImage);
            hr = FlipRotate(image->GetImages(), image->GetImageCount(), image->GetMetadata(), TEX_FR_FLIP_VERTICAL, *flipped);
            if (FAILED(hr))
            {
                Utility::Printf("Could not flip image \"%ws\" (%08X).\n", filePath.c_str(), hr);
                return false;
            }
            image.swap(flipped);
            info = image->GetMetadata();
        }

        if (bBumpMap)
        {
            std::unique_ptr<ScratchImage> normalImg(new ScratchImage);
            hr = ComputeNormalMap(image->GetImages(), image->GetImageCount(), image->GetMetadata(),
                CNMAP_CHANNEL_LUMINANCE, 10.0f, workFormat, *normalImg);
            if (FAILED(hr))
            {
                Utility::Printf("Could not compute normal map for \"%ws\" (%08X).\n", filePath.c_str(), hr);
                return false;
            }
            image.swap(normalImg);
            info = image->GetMetadata();
        }
        else if (info.format != workFormat)
        {
            std::unique_ptr<ScratchImage> converted(new ScratchImage);
            const TEX_FILTER_FLAGS conversionFilter = (!isHdr && bInterpretAsSRGB && ext != L"dds")
                ? TEX_FILTER_SRGB
                : TEX_FILTER_DEFAULT;
            hr = Convert(image->GetImages(), image->GetImageCount(), image->GetMetadata(),
                workFormat, conversionFilter, 0.5f, *converted);
            if (FAILED(hr))
            {
                Utility::Printf("Could not convert \"%ws\" to working format for .nyxvt (%08X).\n", filePath.c_str(), hr);
                return false;
            }
            image.swap(converted);
            info = image->GetMetadata();
        }

        if (info.mipLevels != fullMipCount)
        {
            const Image* baseImg = image->GetImage(0, 0, 0);
            if (baseImg == nullptr)
                return false;

            std::unique_ptr<ScratchImage> mipChain(new ScratchImage);
            hr = GenerateMipMaps(*baseImg, TEX_FILTER_DEFAULT, 0, *mipChain);
            if (FAILED(hr))
            {
                Utility::Printf("Failed generating mipmaps for \"%ws\" (%08X).\n", filePath.c_str(), hr);
                return false;
            }
            image.swap(mipChain);
            info = image->GetMetadata();
        }

        if (info.mipLevels != fullMipCount)
            return false;

        outTexture.Width = static_cast<uint32_t>(info.width);
        outTexture.Height = static_cast<uint32_t>(info.height);
        outTexture.Format = targetBcFormat;
        outTexture.MipSlices.resize(fullMipCount);

        if ((info.width % 4u) == 0u && (info.height % 4u) == 0u)
        {
            ScratchImage compressed;
            hr = CompressTexture(*image, targetBcFormat, compressed);
            if (FAILED(hr))
            {
                Utility::Printf("Failed compressing \"%ws\" to %s (%08X).\n",
                    filePath.c_str(), isHdr ? "BC6H" : "BC7", hr);
                return false;
            }
            outTexture.OwnedImages.push_back(std::move(compressed));
            const ScratchImage& stored = outTexture.OwnedImages.back();
            for (size_t mip = 0; mip < fullMipCount; ++mip)
            {
                const Image* img = stored.GetImage(mip, 0, 0);
                if (img == nullptr)
                    return false;
                outTexture.MipSlices[mip].Data = img->pixels;
                outTexture.MipSlices[mip].RowPitch = static_cast<uint32_t>(img->rowPitch);
                outTexture.MipSlices[mip].SlicePitch = static_cast<uint32_t>(img->slicePitch);
            }
            return true;
        }

        // Unaligned dimensions (e.g., 1025x769): each mip was already downsampled from the exact
        // logical size (1025x769 -> 512x384 -> ...). Pad each unaligned mip by clamping edge pixels
        // to the next 4x4 block boundary so GPU/CPU BC6H/BC7 encoders produce the exact ceil(w/4) x ceil(h/4)
        // block grid without edge darkening.
        outTexture.OwnedImages.resize(fullMipCount);
        for (size_t mip = 0; mip < fullMipCount; ++mip)
        {
            const Image* srcMip = image->GetImage(mip, 0, 0);
            if (srcMip == nullptr)
                return false;

            const size_t mipW = srcMip->width;
            const size_t mipH = srcMip->height;
            const size_t paddedW = (mipW + 3u) & ~size_t(3u);
            const size_t paddedH = (mipH + 3u) & ~size_t(3u);

            ScratchImage singleMip;
            hr = singleMip.Initialize2D(workFormat, paddedW, paddedH, 1, 1);
            if (FAILED(hr))
                return false;

            const Image* dstMip = singleMip.GetImage(0, 0, 0);
            if (dstMip == nullptr)
                return false;

            for (size_t y = 0; y < paddedH; ++y)
            {
                const size_t srcY = std::min(y, mipH - 1u);
                const uint8_t* srcRow = srcMip->pixels + srcY * srcMip->rowPitch;
                uint8_t* dstRow = dstMip->pixels + y * dstMip->rowPitch;
                std::memcpy(dstRow, srcRow, mipW * workPixelBytes);
                if (paddedW > mipW)
                {
                    const uint8_t* edgePixel = srcRow + (mipW - 1u) * workPixelBytes;
                    for (size_t x = mipW; x < paddedW; ++x)
                        std::memcpy(dstRow + x * workPixelBytes, edgePixel, workPixelBytes);
                }
            }

            hr = CompressTexture(singleMip, targetBcFormat, outTexture.OwnedImages[mip]);
            if (FAILED(hr))
            {
                Utility::Printf("Failed compressing unaligned mip %zu of \"%ws\" to %s (%08X).\n",
                    mip, filePath.c_str(), isHdr ? "BC6H" : "BC7", hr);
                return false;
            }

            const Image* bcImg = outTexture.OwnedImages[mip].GetImage(0, 0, 0);
            if (bcImg == nullptr)
                return false;

            outTexture.MipSlices[mip].Data = bcImg->pixels;
            outTexture.MipSlices[mip].RowPitch = static_cast<uint32_t>(bcImg->rowPitch);
            outTexture.MipSlices[mip].SlicePitch = static_cast<uint32_t>(bcImg->slicePitch);
        }

        return true;
    }

    bool CompileTexturesToNyxVtInternal(
        const std::wstring& nyxvtFile,
        const std::wstring& basePath,
        const std::vector<std::wstring>& textureNames,
        const std::vector<uint32_t>& textureFlags,
        const std::vector<uint8_t>& activeMask,
        bool forceRebuild,
        bool enableLz4)
    {
        if (textureNames.size() != textureFlags.size() || textureNames.size() != activeMask.size())
            return false;

        const size_t textureCount = textureNames.size();
        const uint64_t manifestHash = ComputeSceneManifestHash(textureNames, textureFlags);

        std::vector<SourceFileStamp> sourceStamps(textureCount);
        std::vector<std::wstring> resolvedPaths(textureCount);
        std::vector<uint64_t> pathHashes(textureCount);
        bool anySourceAvailable = false;

        for (size_t i = 0; i < textureCount; ++i)
        {
            if (!activeMask[i])
                continue;

            pathHashes[i] = Graphics::HashNyxVtSourcePath(textureNames[i]);
            const std::wstring originalPath = basePath + textureNames[i];
            sourceStamps[i] = QuerySourceFileStamp(originalPath);
            if (sourceStamps[i].Exists)
            {
                resolvedPaths[i] = originalPath;
                anySourceAvailable = true;
            }
            else
            {
                // Packaged scenes may ship only precompiled .dds files alongside .mini.
                const std::wstring ddsFallback = Utility::RemoveExtension(originalPath) + L".dds";
                const SourceFileStamp ddsStamp = QuerySourceFileStamp(ddsFallback);
                if (ddsStamp.Exists)
                {
                    sourceStamps[i] = ddsStamp;
                    resolvedPaths[i] = ddsFallback;
                    anySourceAvailable = true;
                }
            }
        }

        bool needRebuild = forceRebuild;
        if (!needRebuild)
        {
            Graphics::NyxVtContainer existing;
            std::string openError;
            const Graphics::NyxVtOpenStatus status = existing.Open(nyxvtFile, &openError);
            if (status != Graphics::NyxVtOpenStatus::Ok)
            {
                if (status != Graphics::NyxVtOpenStatus::FileNotFound)
                {
                    Utility::Printf(".nyxvt cache %ws invalid (%s). Rebuilding.\n",
                        Utility::RemoveBasePath(nyxvtFile).c_str(), openError.c_str());
                }
                needRebuild = true;
            }
            else if (existing.GetTextureCount() != textureCount ||
                existing.GetHeader().SourceManifestHash != manifestHash)
            {
                Utility::Printf(".nyxvt cache %ws manifest changed. Rebuilding.\n",
                    Utility::RemoveBasePath(nyxvtFile).c_str());
                needRebuild = true;
            }
            else
            {
                for (size_t i = 0; i < textureCount; ++i)
                {
                    Graphics::NyxVtTextureDesc desc;
                    if (!existing.GetTextureDesc(static_cast<uint32_t>(i), desc))
                    {
                        needRebuild = true;
                        break;
                    }

                    if (!activeMask[i])
                    {
                        if (desc.IsValid())
                        {
                            needRebuild = true;
                            break;
                        }
                        continue;
                    }

                    if (!desc.IsValid())
                    {
                        const bool skippedExplicitly =
                            (desc.ConversionFlags & kNyxVtSkippedSlotFlag) != 0 &&
                            (desc.ConversionFlags & ~kNyxVtSkippedSlotFlag) == textureFlags[i] &&
                            desc.SourcePathHash == pathHashes[i];
                        const bool wasSourcePresent = (desc.SourceFileSize != 0 || desc.SourceWriteTime != 0);
                        const bool sameSourceState =
                            (sourceStamps[i].Exists == wasSourcePresent) &&
                            (!sourceStamps[i].Exists ||
                             (desc.SourceFileSize == sourceStamps[i].FileSize &&
                              desc.SourceWriteTime == sourceStamps[i].WriteTime));
                        if (!skippedExplicitly || !sameSourceState)
                        {
                            needRebuild = true;
                            break;
                        }
                        continue;
                    }

                    const DXGI_FORMAT expectedBc7Format = (textureFlags[i] & kSRGB) != 0
                        ? DXGI_FORMAT_BC7_UNORM_SRGB
                        : DXGI_FORMAT_BC7_UNORM;
                    const std::wstring sourceExt = Utility::ToLower(Utility::GetFileExtension(
                        sourceStamps[i].Exists ? resolvedPaths[i] : textureNames[i]));
                    const bool isBc6hDesc = desc.Format == DXGI_FORMAT_BC6H_UF16 || desc.Format == DXGI_FORMAT_BC6H_SF16;
                    bool formatMatches = false;
                    if (sourceExt == L"hdr" || sourceExt == L"exr")
                        formatMatches = isBc6hDesc;
                    else if (sourceExt == L"dds" || !sourceStamps[i].Exists)
                        formatMatches = (desc.Format == expectedBc7Format) || isBc6hDesc;
                    else
                        formatMatches = (desc.Format == expectedBc7Format);

                    if (!formatMatches ||
                        desc.ConversionFlags != textureFlags[i] ||
                        desc.SourcePathHash != pathHashes[i] ||
                        desc.MipCount != Graphics::ComputeNyxVtFullMipCount(desc.Width, desc.Height))
                    {
                        needRebuild = true;
                        break;
                    }

                    if (sourceStamps[i].Exists &&
                        (desc.SourceFileSize != sourceStamps[i].FileSize ||
                         desc.SourceWriteTime != sourceStamps[i].WriteTime))
                    {
                        Utility::Printf(".nyxvt source changed for texture %ws. Rebuilding %ws.\n",
                            textureNames[i].c_str(), Utility::RemoveBasePath(nyxvtFile).c_str());
                        needRebuild = true;
                        break;
                    }
                }
            }

            if (!needRebuild)
                return true;
        }

        if (textureCount > 0 && !anySourceAvailable)
        {
            // Check if any texture was actually active.
            bool anyActive = false;
            for (uint8_t active : activeMask)
                anyActive |= (active != 0);
            if (anyActive)
            {
                Utility::Printf("Cannot rebuild .nyxvt %ws: no source textures found.\n", nyxvtFile.c_str());
                return false;
            }
        }

        Utility::Printf("Building .nyxvt cache \"%ws\" (%zu texture slots)...\n",
            Utility::RemoveBasePath(nyxvtFile).c_str(), textureCount);

        Graphics::NyxVtStreamWriter writer;
        std::string writeError;
        if (!writer.Begin(nyxvtFile, static_cast<uint32_t>(textureCount), manifestHash, kNyxVtConverterPolicyVersion, &writeError))
        {
            Utility::Printf("Failed to begin .nyxvt writer for \"%ws\": %s\n", nyxvtFile.c_str(), writeError.c_str());
            return false;
        }

        size_t activeBuilt = 0;
        for (size_t i = 0; i < textureCount; ++i)
        {
            Graphics::NyxVtTextureInput input;
            input.ConversionFlags = textureFlags[i];
            input.SourcePathHash = pathHashes[i];
            input.SourceFileSize = sourceStamps[i].FileSize;
            input.SourceWriteTime = sourceStamps[i].WriteTime;
            input.EnableLZ4 = enableLz4;

            BuiltVtTexture built;
            bool encoded = false;
            if (activeMask[i] && sourceStamps[i].Exists)
            {
                if (BuildVtMipChainFromSource(resolvedPaths[i], textureFlags[i], built))
                {
                    input.Width = built.Width;
                    input.Height = built.Height;
                    input.Format = built.Format;
                    input.Mips = built.MipSlices;
                    encoded = true;
                    ++activeBuilt;
                    if (activeBuilt % 50 == 0)
                        Utility::Printf("  Encoded %zu textures into .nyxvt...\n", activeBuilt);
                }
            }

            if (activeMask[i] && !encoded)
                input.ConversionFlags |= kNyxVtSkippedSlotFlag;

            if (!writer.SetTexture(static_cast<uint32_t>(i), input, &writeError))
            {
                Utility::Printf("Failed writing texture %zu into .nyxvt: %s\n", i, writeError.c_str());
                writer.Abort();
                return false;
            }
        }

        if (!writer.Finalize(&writeError))
        {
            Utility::Printf("Failed finalizing .nyxvt \"%ws\": %s\n", nyxvtFile.c_str(), writeError.c_str());
            return false;
        }

        Utility::Printf("Finished building .nyxvt cache \"%ws\" (%zu active textures).\n",
            Utility::RemoveBasePath(nyxvtFile).c_str(), activeBuilt);
        return true;
    }
}

bool CompileTextureToNyxVt(
    const std::wstring& originalFile,
    const std::wstring& nyxvtFile,
    uint32_t flags,
    bool forceRebuild,
    bool enableLz4)
{
    const uint32_t normalizedFlags = flags | kDefaultBC | kQualityBC;
    return CompileTexturesToNyxVtInternal(
        nyxvtFile,
        L"",
        { originalFile },
        { normalizedFlags },
        { 1u },
        forceRebuild,
        enableLz4);
}

bool CompileSceneTexturesToNyxVt(
    const std::wstring& nyxvtFile,
    const std::wstring& basePath,
    const std::vector<std::wstring>& textureNames,
    const std::vector<uint8_t>& textureOptions,
    bool forceRebuild,
    bool enableLz4)
{
    if (textureNames.size() != textureOptions.size())
        return false;

    std::vector<uint32_t> flags(textureOptions.size(), 0u);
    std::vector<uint8_t> active(textureOptions.size(), 0u);
    for (size_t i = 0; i < textureOptions.size(); ++i)
    {
        if (textureOptions[i] != 0xFF)
        {
            active[i] = 1u;
            flags[i] = static_cast<uint32_t>(textureOptions[i]) | kDefaultBC | kQualityBC;
        }
    }

    return CompileTexturesToNyxVtInternal(
        nyxvtFile,
        basePath,
        textureNames,
        flags,
        active,
        forceRebuild,
        enableLz4);
}
