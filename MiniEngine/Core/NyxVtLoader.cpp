#include "pch.h"
#include "NyxVtLoader.h"
#include "CommandContext.h"
#include "GpuMemory.h"
#include "GpuResource.h"
#include "GraphicsCore.h"
#include "DirectXTex.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace Graphics
{
    namespace
    {
        bool IsHdrBlockCompressedFormat(DXGI_FORMAT format)
        {
            return format == DXGI_FORMAT_BC6H_TYPELESS ||
                format == DXGI_FORMAT_BC6H_UF16 ||
                format == DXGI_FORMAT_BC6H_SF16;
        }

        DXGI_FORMAT GetUnalignedBlockFallbackFormat(DXGI_FORMAT sourceFormat)
        {
            if (IsHdrBlockCompressedFormat(sourceFormat))
                return DXGI_FORMAT_R16G16B16A16_FLOAT;
            return IsNyxVtSrgbFormat(sourceFormat)
                ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
                : DXGI_FORMAT_R8G8B8A8_UNORM;
        }

        void SetError(std::string* outError, const std::string& message)
        {
            if (outError != nullptr)
                *outError = message;
        }

        void StageAndCopyRegion(
            CommandContext& ctx,
            ID3D12Resource* dstTexture,
            UINT dstSubresource,
            UINT dstX,
            UINT dstY,
            DXGI_FORMAT format,
            UINT boxWidthTexels,
            UINT boxHeightTexels,
            const uint8_t* srcData,
            UINT srcRowPitchBytes,
            UINT rowCount)
        {
            const UINT dstRowPitch = static_cast<UINT>(
                Math::AlignUp(static_cast<size_t>(srcRowPitchBytes), D3D12_TEXTURE_DATA_PITCH_ALIGNMENT));
            const size_t copyBytes = static_cast<size_t>(dstRowPitch) * rowCount;

            DynAlloc alloc = ctx.ReserveUploadMemory(copyBytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            const size_t alignedOffset = Math::AlignUp(alloc.Offset, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            const size_t offsetDelta = alignedOffset - alloc.Offset;
            uint8_t* dstBase = static_cast<uint8_t*>(alloc.DataPtr) + offsetDelta;

            for (UINT row = 0; row < rowCount; ++row)
            {
                std::memcpy(
                    dstBase + static_cast<size_t>(row) * dstRowPitch,
                    srcData + static_cast<size_t>(row) * srcRowPitchBytes,
                    srcRowPitchBytes);
            }

            D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
            srcLoc.pResource = alloc.Buffer.GetResource();
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            srcLoc.PlacedFootprint.Offset = alignedOffset;
            srcLoc.PlacedFootprint.Footprint.Format = format;
            srcLoc.PlacedFootprint.Footprint.Width = boxWidthTexels;
            srcLoc.PlacedFootprint.Footprint.Height = boxHeightTexels;
            srcLoc.PlacedFootprint.Footprint.Depth = 1;
            srcLoc.PlacedFootprint.Footprint.RowPitch = dstRowPitch;

            D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
            dstLoc.pResource = dstTexture;
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dstLoc.SubresourceIndex = dstSubresource;

            D3D12_BOX srcBox = {};
            srcBox.left = 0;
            srcBox.top = 0;
            srcBox.front = 0;
            srcBox.right = boxWidthTexels;
            srcBox.bottom = boxHeightTexels;
            srcBox.back = 1;

            ctx.GetCommandList()->CopyTextureRegion(&dstLoc, dstX, dstY, 0, &srcLoc, &srcBox);
        }

        bool ReassembleFineMipBlocks(
            const NyxVtContainer& container,
            uint32_t textureId,
            const NyxVtTextureDesc& desc,
            uint32_t diskMip,
            std::vector<uint8_t>& outMipBlocks,
            uint32_t& outMipRowPitch,
            std::string* outError)
        {
            NyxVtMipDesc mipDesc;
            if (!container.GetMipDesc(textureId, diskMip, mipDesc))
            {
                SetError(outError, "Failed to query mip metadata");
                return false;
            }

            const uint32_t mipBlocksW = ComputeNyxVtBlockCount(mipDesc.Width, desc.BlockWidthTexels);
            const uint32_t mipBlocksH = ComputeNyxVtBlockCount(mipDesc.Height, desc.BlockHeightTexels);
            outMipRowPitch = mipBlocksW * desc.BytesPerBlock;
            outMipBlocks.assign(static_cast<size_t>(outMipRowPitch) * mipBlocksH, 0);

            std::vector<uint8_t> tileBuffer;
            for (uint32_t ty = 0; ty < mipDesc.TilesY; ++ty)
            {
                for (uint32_t tx = 0; tx < mipDesc.TilesX; ++tx)
                {
                    NyxVtTileInfo tileInfo;
                    if (!container.GetTileInfo(textureId, diskMip, tx, ty, tileInfo))
                    {
                        SetError(outError, "Failed to query tile metadata");
                        return false;
                    }
                    if (!container.ReadTile(textureId, diskMip, tx, ty, tileBuffer, outError))
                        return false;

                    const uint32_t dstBlockX = tileInfo.OriginX / desc.BlockWidthTexels;
                    const uint32_t dstBlockY = tileInfo.OriginY / desc.BlockHeightTexels;
                    for (uint32_t by = 0; by < tileInfo.BlockCountY; ++by)
                    {
                        uint8_t* dstRow = outMipBlocks.data() +
                            static_cast<size_t>(dstBlockY + by) * outMipRowPitch +
                            static_cast<size_t>(dstBlockX) * desc.BytesPerBlock;
                        const uint8_t* srcRow = tileBuffer.data() +
                            static_cast<size_t>(by) * tileInfo.RowPitchBytes;
                        std::memcpy(dstRow, srcRow, tileInfo.RowPitchBytes);
                    }
                }
            }
            return true;
        }
    }

    uint32_t ComputeNyxVtStartMip(const NyxVtTextureDesc& desc, size_t maxSize)
    {
        if (!desc.IsValid() || maxSize == 0 || desc.MipCount <= 1u)
            return 0u;

        uint32_t startMip = 0u;
        while (startMip + 1u < desc.MipCount &&
            (ComputeNyxVtMipExtent(desc.Width, startMip) > maxSize ||
             ComputeNyxVtMipExtent(desc.Height, startMip) > maxSize))
        {
            ++startMip;
        }
        return startMip;
    }

    HRESULT CreateResidentTextureFromNyxVt(
        ID3D12Device* device,
        const NyxVtContainer& container,
        uint32_t textureId,
        const NyxVtLoadOptions& options,
        ID3D12Resource** outTexture,
        D3D12MA::Allocation** outAllocation,
        D3D12_CPU_DESCRIPTOR_HANDLE srvHandle,
        NyxVtLoadResult* outResult,
        std::string* outError)
    {
        ASSERT(outTexture != nullptr && outAllocation != nullptr);
        if (outTexture != nullptr)
            *outTexture = nullptr;
        if (outAllocation != nullptr)
            *outAllocation = nullptr;
        if (outResult != nullptr)
            *outResult = {};

        if (device == nullptr || outTexture == nullptr || outAllocation == nullptr || !container.IsOpen())
        {
            SetError(outError, "Invalid device, null outputs, or closed .nyxvt container");
            return E_INVALIDARG;
        }

        NyxVtTextureDesc desc;
        if (!container.GetTextureDesc(textureId, desc) || !desc.IsValid())
        {
            SetError(outError, "Invalid or unused textureId in .nyxvt container");
            return E_INVALIDARG;
        }

        const uint32_t startMip = ComputeNyxVtStartMip(desc, options.MaxSize);
        const uint32_t gpuMipCount = desc.MipCount - startMip;
        const uint32_t gpuWidth = ComputeNyxVtMipExtent(desc.Width, startMip);
        const uint32_t gpuHeight = ComputeNyxVtMipExtent(desc.Height, startMip);

        const DXGI_FORMAT sourceFormat = options.ForceSRGB ? MakeNyxVtSrgbFormat(desc.Format) : desc.Format;
        const bool isBlockCompressed = IsNyxVtBlockCompressedFormat(sourceFormat);
        const bool topMipAligned4 = (gpuWidth % 4u == 0u) && (gpuHeight % 4u == 0u);
        const bool supportsUnalignedBC = options.UnalignedBlockTexturesOverride.has_value()
            ? options.UnalignedBlockTexturesOverride.value()
            : QueryUnalignedBlockTexturesSupported(device);

        const bool decodeUnalignedFallback = isBlockCompressed && !topMipAligned4 && !supportsUnalignedBC;
        const DXGI_FORMAT gpuFormat = decodeUnalignedFallback
            ? GetUnalignedBlockFallbackFormat(sourceFormat)
            : sourceFormat;

        D3D12_RESOURCE_DESC texDesc = {};
        texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texDesc.Alignment = 0;
        texDesc.Width = gpuWidth;
        texDesc.Height = gpuHeight;
        texDesc.DepthOrArraySize = 1;
        texDesc.MipLevels = static_cast<UINT16>(gpuMipCount);
        texDesc.Format = gpuFormat;
        texDesc.SampleDesc.Count = 1;
        texDesc.SampleDesc.Quality = 0;
        texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        texDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

        const std::wstring debugName = container.GetFilePath() + L"#tex" + std::to_wstring(textureId);

        // Declare allocation before resource so early error returns destroy resource before allocation.
        Microsoft::WRL::ComPtr<D3D12MA::Allocation> allocation;
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        HRESULT hr = GpuMemory::CreateTexture(
            device,
            texDesc,
            D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr,
            GpuMemoryPool::Default,
            D3D12MA::ALLOCATION_FLAG_NONE,
            allocation.GetAddressOf(),
            resource.GetAddressOf(),
            debugName.c_str());
        if (FAILED(hr))
        {
            SetError(outError, "GpuMemory::CreateTexture failed for .nyxvt resident texture");
            return hr;
        }

        std::vector<uint8_t> tailBuffer;
        const bool needTail = (desc.FirstTailMip < desc.MipCount);
        if (needTail && !container.ReadTail(textureId, tailBuffer, outError))
            return E_FAIL;

        if (!decodeUnalignedFallback)
        {
            // Direct compressed/native upload using ReadTile + ReadTail + CopyTextureRegion.
            GpuResource wrapped(resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
            CommandContext& ctx = CommandContext::Begin(L"Upload NyxVt Resident Texture");

            std::vector<uint8_t> tileBuffer;
            for (uint32_t diskMip = startMip; diskMip < desc.MipCount; ++diskMip)
            {
                const UINT gpuMip = static_cast<UINT>(diskMip - startMip);
                if (diskMip < desc.FirstTailMip)
                {
                    NyxVtMipDesc mipDesc;
                    if (!container.GetMipDesc(textureId, diskMip, mipDesc))
                    {
                        ctx.Finish(true);
                        SetError(outError, "Failed to query fine mip metadata");
                        return E_FAIL;
                    }

                    for (uint32_t ty = 0; ty < mipDesc.TilesY; ++ty)
                    {
                        for (uint32_t tx = 0; tx < mipDesc.TilesX; ++tx)
                        {
                            NyxVtTileInfo tileInfo;
                            if (!container.GetTileInfo(textureId, diskMip, tx, ty, tileInfo) ||
                                !container.ReadTile(textureId, diskMip, tx, ty, tileBuffer, outError))
                            {
                                ctx.Finish(true);
                                return E_FAIL;
                            }

                            const UINT boxW = tileInfo.BlockCountX * desc.BlockWidthTexels;
                            const UINT boxH = tileInfo.BlockCountY * desc.BlockHeightTexels;
                            StageAndCopyRegion(
                                ctx,
                                resource.Get(),
                                gpuMip,
                                tileInfo.OriginX,
                                tileInfo.OriginY,
                                gpuFormat,
                                boxW,
                                boxH,
                                tileBuffer.data(),
                                tileInfo.RowPitchBytes,
                                tileInfo.BlockCountY);
                        }
                    }
                }
                else
                {
                    uint64_t offsetInTail = 0;
                    uint32_t srcRowPitch = 0;
                    uint32_t rowCount = 0;
                    uint32_t mipBytes = 0;
                    if (!ComputeNyxVtTailMipLayout(desc, diskMip, offsetInTail, srcRowPitch, rowCount, mipBytes) ||
                        offsetInTail + mipBytes > tailBuffer.size())
                    {
                        ctx.Finish(true);
                        SetError(outError, "Tail mip layout out of range");
                        return E_FAIL;
                    }

                    const uint32_t mipW = ComputeNyxVtMipExtent(desc.Width, diskMip);
                    const uint32_t mipH = ComputeNyxVtMipExtent(desc.Height, diskMip);
                    const UINT boxW = ComputeNyxVtBlockCount(mipW, desc.BlockWidthTexels) * desc.BlockWidthTexels;
                    const UINT boxH = ComputeNyxVtBlockCount(mipH, desc.BlockHeightTexels) * desc.BlockHeightTexels;

                    StageAndCopyRegion(
                        ctx,
                        resource.Get(),
                        gpuMip,
                        0,
                        0,
                        gpuFormat,
                        boxW,
                        boxH,
                        tailBuffer.data() + offsetInTail,
                        srcRowPitch,
                        rowCount);
                }
            }

            ctx.TransitionResource(wrapped, D3D12_RESOURCE_STATE_GENERIC_READ);
            ctx.Finish(true);
        }
        else
        {
            // Unaligned BC fallback: decode BC7 mips startMip..MipCount-1 to RGBA8 at original dimensions.
            std::vector<DirectX::ScratchImage> decodedMips(gpuMipCount);
            std::vector<D3D12_SUBRESOURCE_DATA> subresources(gpuMipCount);

            std::vector<uint8_t> assembledBlocks;
            for (uint32_t diskMip = startMip; diskMip < desc.MipCount; ++diskMip)
            {
                const uint32_t gpuMip = diskMip - startMip;
                const uint32_t mipW = ComputeNyxVtMipExtent(desc.Width, diskMip);
                const uint32_t mipH = ComputeNyxVtMipExtent(desc.Height, diskMip);

                const uint8_t* mipPtr = nullptr;
                uint32_t mipRowPitch = 0;
                size_t mipSlicePitch = 0;

                if (diskMip < desc.FirstTailMip)
                {
                    if (!ReassembleFineMipBlocks(container, textureId, desc, diskMip, assembledBlocks, mipRowPitch, outError))
                        return E_FAIL;
                    mipPtr = assembledBlocks.data();
                    mipSlicePitch = assembledBlocks.size();
                }
                else
                {
                    uint64_t offsetInTail = 0;
                    uint32_t rowCount = 0;
                    uint32_t mipBytes = 0;
                    if (!ComputeNyxVtTailMipLayout(desc, diskMip, offsetInTail, mipRowPitch, rowCount, mipBytes) ||
                        offsetInTail + mipBytes > tailBuffer.size())
                    {
                        SetError(outError, "Tail mip layout out of range during RGBA8 fallback");
                        return E_FAIL;
                    }
                    mipPtr = tailBuffer.data() + offsetInTail;
                    mipSlicePitch = mipBytes;
                }

                DirectX::Image bcImage = {};
                bcImage.width = mipW;
                bcImage.height = mipH;
                bcImage.format = sourceFormat;
                bcImage.rowPitch = mipRowPitch;
                bcImage.slicePitch = mipSlicePitch;
                bcImage.pixels = const_cast<uint8_t*>(mipPtr);

                hr = DirectX::Decompress(bcImage, gpuFormat, decodedMips[gpuMip]);
                if (FAILED(hr))
                {
                    SetError(outError, "DirectX::Decompress failed during unaligned block texture fallback");
                    return hr;
                }

                const DirectX::Image* decodedImg = decodedMips[gpuMip].GetImage(0, 0, 0);
                if (decodedImg == nullptr || decodedImg->width != mipW || decodedImg->height != mipH)
                {
                    SetError(outError, "Unexpected decoded fallback texture dimensions");
                    return E_FAIL;
                }

                subresources[gpuMip].pData = decodedImg->pixels;
                subresources[gpuMip].RowPitch = static_cast<LONG_PTR>(decodedImg->rowPitch);
                subresources[gpuMip].SlicePitch = static_cast<LONG_PTR>(decodedImg->slicePitch);
            }

            GpuResource wrapped(resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
            CommandContext::InitializeTexture(wrapped, static_cast<UINT>(subresources.size()), subresources.data());
        }

        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
        srvDesc.Format = gpuFormat;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MipLevels = gpuMipCount;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.PlaneSlice = 0;
        srvDesc.Texture2D.ResourceMinLODClamp = 0.0f;
        device->CreateShaderResourceView(resource.Get(), &srvDesc, srvHandle);

        if (outResult != nullptr)
        {
            outResult->StartMip = startMip;
            outResult->GpuWidth = gpuWidth;
            outResult->GpuHeight = gpuHeight;
            outResult->GpuMipCount = gpuMipCount;
            outResult->GpuFormat = gpuFormat;
            outResult->UsedUnalignedBlockFallback = decodeUnalignedFallback;
        }

        *outTexture = resource.Detach();
        *outAllocation = allocation.Detach();

        return S_OK;
    }
}
