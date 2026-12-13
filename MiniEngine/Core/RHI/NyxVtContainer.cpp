#include "pch.h"
#include "NyxVtContainer.h"
#include "lz4.h"
#include "xxhash.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <limits>
#include <utility>

namespace Graphics
{
    namespace
    {
        void SetError(std::string* outError, const std::string& message)
        {
            if (outError != nullptr)
                *outError = message;
        }

        bool IsKnownCompression(uint8_t value)
        {
            return value == static_cast<uint8_t>(NyxVtCompression::None) ||
                value == static_cast<uint8_t>(NyxVtCompression::LZ4);
        }

        struct ThreadLocalEvent
        {
            HANDLE Handle = nullptr;

            ThreadLocalEvent()
            {
                Handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            }

            ~ThreadLocalEvent()
            {
                if (Handle != nullptr)
                {
                    CloseHandle(Handle);
                    Handle = nullptr;
                }
            }
        };

        HANDLE GetThreadLocalIoEvent()
        {
            thread_local ThreadLocalEvent s_Event;
            return s_Event.Handle;
        }

        bool WriteAllToFile(HANDLE fileHandle, const void* data, size_t byteCount, std::string* outError)
        {
            const uint8_t* cursor = static_cast<const uint8_t*>(data);
            size_t remaining = byteCount;
            while (remaining > 0)
            {
                const DWORD chunk = static_cast<DWORD>(std::min<size_t>(remaining, 1u << 28));
                DWORD written = 0;
                if (!WriteFile(fileHandle, cursor, chunk, &written, nullptr) || written != chunk)
                {
                    SetError(outError, "WriteFile failed (" + std::to_string(GetLastError()) + ")");
                    return false;
                }
                cursor += chunk;
                remaining -= chunk;
            }
            return true;
        }

        NyxVtTextureDesc EntryToDesc(const NyxVtTextureEntry& entry)
        {
            NyxVtTextureDesc desc;
            desc.Width = entry.Width;
            desc.Height = entry.Height;
            desc.MipCount = entry.MipCount;
            desc.Format = static_cast<DXGI_FORMAT>(entry.Format);
            desc.TileWidthTexels = entry.TileWidthTexels;
            desc.TileHeightTexels = entry.TileHeightTexels;
            desc.BlockWidthTexels = entry.BlockWidthTexels;
            desc.BlockHeightTexels = entry.BlockHeightTexels;
            desc.BytesPerBlock = entry.BytesPerBlock;
            desc.FirstTailMip = entry.FirstTailMip;
            desc.ConversionFlags = entry.ConversionFlags;
            desc.SourceFileSize = entry.SourceFileSize;
            desc.SourceWriteTime = entry.SourceWriteTime;
            desc.SourcePathHash = entry.SourcePathHash;
            desc.TailStoredSize = entry.TailStoredSize;
            desc.TailUncompressedSize = entry.TailUncompressedSize;
            desc.TailCompression = static_cast<NyxVtCompression>(entry.TailCompression);
            return desc;
        }

        void EncodePayload(
            const std::vector<uint8_t>& raw,
            bool enableLz4,
            std::vector<uint8_t>& outEncoded,
            NyxVtCompression& outCompression)
        {
            constexpr size_t kMinLz4InputBytes = 256u;
            constexpr uint64_t kMaxLz4RatioNum = 9u;
            constexpr uint64_t kMaxLz4RatioDen = 10u;

            outCompression = NyxVtCompression::None;
            if (!enableLz4 || raw.size() < kMinLz4InputBytes || raw.size() > static_cast<size_t>(LZ4_MAX_INPUT_SIZE))
            {
                outEncoded = raw;
                return;
            }

            const int bound = LZ4_compressBound(static_cast<int>(raw.size()));
            if (bound <= 0)
            {
                outEncoded = raw;
                return;
            }

            std::vector<uint8_t> compressed(static_cast<size_t>(bound));
            const int compressedSize = LZ4_compress_default(
                reinterpret_cast<const char*>(raw.data()),
                reinterpret_cast<char*>(compressed.data()),
                static_cast<int>(raw.size()),
                bound);
            if (compressedSize > 0 &&
                static_cast<uint64_t>(compressedSize) * kMaxLz4RatioDen <=
                static_cast<uint64_t>(raw.size()) * kMaxLz4RatioNum)
            {
                compressed.resize(static_cast<size_t>(compressedSize));
                outEncoded = std::move(compressed);
                outCompression = NyxVtCompression::LZ4;
                return;
            }

            // Insufficient compression benefit: store raw uncompressed bytes.
            outEncoded = raw;
        }
    }

    uint32_t ComputeNyxVtFullMipCount(uint32_t width, uint32_t height)
    {
        if (width == 0 || height == 0)
            return 0;

        uint32_t count = 1;
        for (uint32_t dim = std::max(width, height); dim > 1; dim >>= 1u)
            ++count;
        return count;
    }

    uint32_t ComputeNyxVtMipExtent(uint32_t baseExtent, uint32_t mip)
    {
        if (baseExtent == 0)
            return 0;
        if (mip >= 32u)
            return 1u;
        return std::max(1u, baseExtent >> mip);
    }

    uint32_t ComputeNyxVtBlockCount(uint32_t texels, uint32_t blockDim)
    {
        if (texels == 0 || blockDim == 0)
            return 0;
        return (texels + blockDim - 1u) / blockDim;
    }

    bool ComputeNyxVtFormatLayout(
        DXGI_FORMAT format,
        uint32_t& outBlockWidthTexels,
        uint32_t& outBlockHeightTexels,
        uint32_t& outBytesPerBlock,
        uint32_t& outTileWidthTexels,
        uint32_t& outTileHeightTexels)
    {
        switch (format)
        {
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB:
        case DXGI_FORMAT_BC6H_UF16:
        case DXGI_FORMAT_BC6H_SF16:
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC5_SNORM:
            outBlockWidthTexels = 4u;
            outBlockHeightTexels = 4u;
            outBytesPerBlock = 16u;
            outTileWidthTexels = 256u;
            outTileHeightTexels = 256u;
            return true;

        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC4_SNORM:
            outBlockWidthTexels = 4u;
            outBlockHeightTexels = 4u;
            outBytesPerBlock = 8u;
            outTileWidthTexels = 512u;
            outTileHeightTexels = 256u;
            return true;

        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            outBlockWidthTexels = 1u;
            outBlockHeightTexels = 1u;
            outBytesPerBlock = 4u;
            outTileWidthTexels = 128u;
            outTileHeightTexels = 128u;
            return true;

        default:
            outBlockWidthTexels = 0;
            outBlockHeightTexels = 0;
            outBytesPerBlock = 0;
            outTileWidthTexels = 0;
            outTileHeightTexels = 0;
            return false;
        }
    }

    uint32_t ComputeNyxVtFirstTailMip(
        uint32_t width,
        uint32_t height,
        uint32_t mipCount,
        uint32_t tileWidthTexels,
        uint32_t tileHeightTexels)
    {
        if (width == 0 || height == 0 || mipCount == 0 || tileWidthTexels == 0 || tileHeightTexels == 0)
            return 0;

        for (uint32_t mip = 0; mip < mipCount; ++mip)
        {
            const uint32_t mipW = ComputeNyxVtMipExtent(width, mip);
            const uint32_t mipH = ComputeNyxVtMipExtent(height, mip);
            if (mipW < tileWidthTexels || mipH < tileHeightTexels)
                return mip;
        }
        return mipCount;
    }

    uint32_t ComputeNyxVtMipRowPitch(uint32_t mipWidth, uint32_t blockWidth, uint32_t bytesPerBlock)
    {
        return ComputeNyxVtBlockCount(mipWidth, blockWidth) * bytesPerBlock;
    }

    uint64_t ComputeNyxVtMipByteSize(
        uint32_t mipWidth,
        uint32_t mipHeight,
        uint32_t blockWidth,
        uint32_t blockHeight,
        uint32_t bytesPerBlock)
    {
        const uint64_t blocksW = ComputeNyxVtBlockCount(mipWidth, blockWidth);
        const uint64_t blocksH = ComputeNyxVtBlockCount(mipHeight, blockHeight);
        return blocksW * blocksH * bytesPerBlock;
    }

    bool ComputeNyxVtTailMipLayout(
        const NyxVtTextureDesc& desc,
        uint32_t mip,
        uint64_t& outOffsetInTail,
        uint32_t& outRowPitch,
        uint32_t& outRowCount,
        uint32_t& outByteSize)
    {
        if (!desc.IsValid() || mip < desc.FirstTailMip || mip >= desc.MipCount)
            return false;

        uint64_t offset = 0;
        for (uint32_t m = desc.FirstTailMip; m < desc.MipCount; ++m)
        {
            const uint32_t mipW = ComputeNyxVtMipExtent(desc.Width, m);
            const uint32_t mipH = ComputeNyxVtMipExtent(desc.Height, m);
            const uint32_t rowPitch = ComputeNyxVtMipRowPitch(mipW, desc.BlockWidthTexels, desc.BytesPerBlock);
            const uint32_t rowCount = ComputeNyxVtBlockCount(mipH, desc.BlockHeightTexels);
            const uint64_t bytes = static_cast<uint64_t>(rowPitch) * rowCount;
            if (bytes > std::numeric_limits<uint32_t>::max())
                return false;

            if (m == mip)
            {
                outOffsetInTail = offset;
                outRowPitch = rowPitch;
                outRowCount = rowCount;
                outByteSize = static_cast<uint32_t>(bytes);
                return true;
            }
            offset += bytes;
        }
        return false;
    }

    uint64_t ComputeNyxVtTailTotalBytes(const NyxVtTextureDesc& desc)
    {
        if (!desc.HasTail())
            return 0;

        uint64_t total = 0;
        for (uint32_t m = desc.FirstTailMip; m < desc.MipCount; ++m)
        {
            const uint32_t mipW = ComputeNyxVtMipExtent(desc.Width, m);
            const uint32_t mipH = ComputeNyxVtMipExtent(desc.Height, m);
            total += ComputeNyxVtMipByteSize(mipW, mipH, desc.BlockWidthTexels, desc.BlockHeightTexels, desc.BytesPerBlock);
        }
        return total;
    }

    bool IsNyxVtBlockCompressedFormat(DXGI_FORMAT format)
    {
        switch (format)
        {
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC2_TYPELESS:
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC4_TYPELESS:
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC4_SNORM:
        case DXGI_FORMAT_BC5_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC5_SNORM:
        case DXGI_FORMAT_BC6H_TYPELESS:
        case DXGI_FORMAT_BC6H_UF16:
        case DXGI_FORMAT_BC6H_SF16:
        case DXGI_FORMAT_BC7_TYPELESS:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB:
            return true;
        default:
            return false;
        }
    }

    bool IsNyxVtSrgbFormat(DXGI_FORMAT format)
    {
        switch (format)
        {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC7_UNORM_SRGB:
            return true;
        default:
            return false;
        }
    }

    DXGI_FORMAT MakeNyxVtSrgbFormat(DXGI_FORMAT format)
    {
        switch (format)
        {
        case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case DXGI_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        case DXGI_FORMAT_B8G8R8X8_UNORM: return DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
        case DXGI_FORMAT_BC1_UNORM: return DXGI_FORMAT_BC1_UNORM_SRGB;
        case DXGI_FORMAT_BC2_UNORM: return DXGI_FORMAT_BC2_UNORM_SRGB;
        case DXGI_FORMAT_BC3_UNORM: return DXGI_FORMAT_BC3_UNORM_SRGB;
        case DXGI_FORMAT_BC7_UNORM: return DXGI_FORMAT_BC7_UNORM_SRGB;
        default: return format;
        }
    }

    DXGI_FORMAT MakeNyxVtLinearFormat(DXGI_FORMAT format)
    {
        switch (format)
        {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_BC1_UNORM_SRGB: return DXGI_FORMAT_BC1_UNORM;
        case DXGI_FORMAT_BC2_UNORM_SRGB: return DXGI_FORMAT_BC2_UNORM;
        case DXGI_FORMAT_BC3_UNORM_SRGB: return DXGI_FORMAT_BC3_UNORM;
        case DXGI_FORMAT_BC7_UNORM_SRGB: return DXGI_FORMAT_BC7_UNORM;
        default: return format;
        }
    }

    uint64_t HashNyxVtBytes(const void* data, size_t size, uint64_t seed)
    {
        if (size == 0)
            return static_cast<uint64_t>(XXH64("", 0, seed));
        if (data == nullptr)
            return static_cast<uint64_t>(XXH64("", 0, seed));
        return static_cast<uint64_t>(XXH64(data, size, seed));
    }

    uint64_t HashNyxVtSourcePath(const std::wstring& path)
    {
        std::wstring normalized = std::filesystem::path(path).lexically_normal().generic_wstring();
        for (wchar_t& ch : normalized)
        {
            if (ch >= L'A' && ch <= L'Z')
                ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
        const std::string utf8 = Utility::WideStringToUTF8(normalized);
        return HashNyxVtBytes(utf8.data(), utf8.size());
    }

    NyxVtContainer::~NyxVtContainer()
    {
        Close();
    }

    NyxVtContainer::NyxVtContainer(NyxVtContainer&& other) noexcept
        : m_FilePath(std::move(other.m_FilePath))
        , m_FileHandle(other.m_FileHandle)
        , m_FileSize(other.m_FileSize)
        , m_Header(other.m_Header)
        , m_Textures(std::move(other.m_Textures))
        , m_Mips(std::move(other.m_Mips))
        , m_Tiles(std::move(other.m_Tiles))
    {
        other.m_FileHandle = nullptr;
        other.m_FileSize = 0;
        other.m_Header = {};
    }

    NyxVtContainer& NyxVtContainer::operator=(NyxVtContainer&& other) noexcept
    {
        if (this != &other)
        {
            Close();
            m_FilePath = std::move(other.m_FilePath);
            m_FileHandle = other.m_FileHandle;
            m_FileSize = other.m_FileSize;
            m_Header = other.m_Header;
            m_Textures = std::move(other.m_Textures);
            m_Mips = std::move(other.m_Mips);
            m_Tiles = std::move(other.m_Tiles);
            other.m_FileHandle = nullptr;
            other.m_FileSize = 0;
            other.m_Header = {};
        }
        return *this;
    }

    void NyxVtContainer::Close()
    {
        if (m_FileHandle != nullptr)
        {
            CloseHandle(static_cast<HANDLE>(m_FileHandle));
            m_FileHandle = nullptr;
        }
        m_FilePath.clear();
        m_FileSize = 0;
        m_Header = {};
        m_Textures.clear();
        m_Mips.clear();
        m_Tiles.clear();
    }

    bool NyxVtContainer::IsOpen() const
    {
        return m_FileHandle != nullptr;
    }

    bool NyxVtContainer::ReadBytesAt(uint64_t offset, void* outBuffer, size_t byteCount, std::string* outError) const
    {
        if (m_FileHandle == nullptr)
        {
            SetError(outError, "Container is not open");
            return false;
        }
        if (byteCount == 0)
            return true;
        if (outBuffer == nullptr)
        {
            SetError(outError, "Null output buffer");
            return false;
        }
        if (offset > m_FileSize || byteCount > m_FileSize - offset)
        {
            SetError(outError, "Read range exceeds file size");
            return false;
        }

        HANDLE eventHandle = GetThreadLocalIoEvent();
        if (eventHandle == nullptr)
        {
            SetError(outError, "Failed to create Win32 I/O event");
            return false;
        }

        uint8_t* cursor = static_cast<uint8_t*>(outBuffer);
        uint64_t curOffset = offset;
        size_t remaining = byteCount;

        while (remaining > 0)
        {
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(remaining, 1u << 28));
            if (!ResetEvent(eventHandle))
            {
                SetError(outError, "ResetEvent failed (" + std::to_string(GetLastError()) + ")");
                return false;
            }

            OVERLAPPED ov = {};
            ov.Offset = static_cast<DWORD>(curOffset & 0xFFFFFFFFull);
            ov.OffsetHigh = static_cast<DWORD>(curOffset >> 32u);
            ov.hEvent = eventHandle;

            DWORD bytesRead = 0;
            BOOL ok = ReadFile(static_cast<HANDLE>(m_FileHandle), cursor, chunk, &bytesRead, &ov);
            if (!ok)
            {
                const DWORD err = GetLastError();
                if (err != ERROR_IO_PENDING)
                {
                    SetError(outError, "ReadFile failed (" + std::to_string(err) + ")");
                    return false;
                }
                if (!GetOverlappedResult(static_cast<HANDLE>(m_FileHandle), &ov, &bytesRead, TRUE))
                {
                    SetError(outError, "GetOverlappedResult failed (" + std::to_string(GetLastError()) + ")");
                    return false;
                }
            }

            if (bytesRead == 0 || bytesRead > chunk)
            {
                SetError(outError, "Unexpected short read");
                return false;
            }

            cursor += bytesRead;
            curOffset += bytesRead;
            remaining -= bytesRead;
        }

        return true;
    }

    NyxVtOpenStatus NyxVtContainer::Open(const std::wstring& filePath, std::string* outError)
    {
        Close();

        HANDLE hFile = CreateFileW(
            filePath.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS | FILE_FLAG_OVERLAPPED,
            nullptr);
        if (hFile == INVALID_HANDLE_VALUE)
        {
            const DWORD err = GetLastError();
            if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
            {
                SetError(outError, "File not found");
                return NyxVtOpenStatus::FileNotFound;
            }
            SetError(outError, "Failed to open file (" + std::to_string(err) + ")");
            return NyxVtOpenStatus::IoError;
        }

        LARGE_INTEGER sizeLi = {};
        if (!GetFileSizeEx(hFile, &sizeLi) || sizeLi.QuadPart < 0)
        {
            CloseHandle(hFile);
            SetError(outError, "Failed to query file size");
            return NyxVtOpenStatus::IoError;
        }

        m_FileHandle = hFile;
        m_FilePath = filePath;
        m_FileSize = static_cast<uint64_t>(sizeLi.QuadPart);

        if (m_FileSize < sizeof(NyxVtFileHeader))
        {
            Close();
            SetError(outError, "File smaller than header");
            return NyxVtOpenStatus::CorruptData;
        }

        if (!ReadBytesAt(0, &m_Header, sizeof(NyxVtFileHeader), outError))
        {
            Close();
            return NyxVtOpenStatus::IoError;
        }

        if (std::memcmp(m_Header.Magic, kNyxVtMagic, sizeof(kNyxVtMagic)) != 0)
        {
            Close();
            SetError(outError, "Invalid .nyxvt magic");
            return NyxVtOpenStatus::InvalidMagic;
        }

        if (m_Header.Version != kNyxVtVersion)
        {
            const uint32_t foundVersion = m_Header.Version;
            Close();
            SetError(outError, "Unsupported .nyxvt version " + std::to_string(foundVersion));
            return NyxVtOpenStatus::VersionMismatch;
        }

        if (m_Header.HeaderSize != sizeof(NyxVtFileHeader))
        {
            Close();
            SetError(outError, "Invalid .nyxvt header size");
            return NyxVtOpenStatus::CorruptData;
        }

        const uint64_t textureTableBytes = static_cast<uint64_t>(m_Header.TextureCount) * sizeof(NyxVtTextureEntry);
        const uint64_t mipTableBytes = static_cast<uint64_t>(m_Header.MipRecordCount) * sizeof(NyxVtMipEntry);
        const uint64_t tileTableBytes = static_cast<uint64_t>(m_Header.TileRecordCount) * sizeof(NyxVtTileEntry);

        uint64_t indexEnd = sizeof(NyxVtFileHeader);
        if (textureTableBytes > m_FileSize - indexEnd) { Close(); SetError(outError, "Texture table exceeds file size"); return NyxVtOpenStatus::CorruptData; }
        const uint64_t textureTableOffset = indexEnd;
        indexEnd += textureTableBytes;

        if (mipTableBytes > m_FileSize - indexEnd) { Close(); SetError(outError, "Mip table exceeds file size"); return NyxVtOpenStatus::CorruptData; }
        const uint64_t mipTableOffset = indexEnd;
        indexEnd += mipTableBytes;

        if (tileTableBytes > m_FileSize - indexEnd) { Close(); SetError(outError, "Tile table exceeds file size"); return NyxVtOpenStatus::CorruptData; }
        const uint64_t tileTableOffset = indexEnd;
        indexEnd += tileTableBytes;

        if (m_Header.TailRegionOffset < indexEnd ||
            m_Header.TailRegionOffset > m_FileSize ||
            m_Header.TailRegionSize > m_FileSize - m_Header.TailRegionOffset)
        {
            Close();
            SetError(outError, "Tail region bounds invalid");
            return NyxVtOpenStatus::CorruptData;
        }

        const uint64_t tailRegionEnd = m_Header.TailRegionOffset + m_Header.TailRegionSize;
        if (m_Header.TileRegionOffset < tailRegionEnd ||
            m_Header.TileRegionOffset > m_FileSize ||
            m_Header.TileRegionSize > m_FileSize - m_Header.TileRegionOffset)
        {
            Close();
            SetError(outError, "Tile region bounds invalid");
            return NyxVtOpenStatus::CorruptData;
        }

        m_Textures.resize(m_Header.TextureCount);
        m_Mips.resize(m_Header.MipRecordCount);
        m_Tiles.resize(m_Header.TileRecordCount);

        if (textureTableBytes > 0 && !ReadBytesAt(textureTableOffset, m_Textures.data(), static_cast<size_t>(textureTableBytes), outError))
        {
            Close();
            return NyxVtOpenStatus::IoError;
        }
        if (mipTableBytes > 0 && !ReadBytesAt(mipTableOffset, m_Mips.data(), static_cast<size_t>(mipTableBytes), outError))
        {
            Close();
            return NyxVtOpenStatus::IoError;
        }
        if (tileTableBytes > 0 && !ReadBytesAt(tileTableOffset, m_Tiles.data(), static_cast<size_t>(tileTableBytes), outError))
        {
            Close();
            return NyxVtOpenStatus::IoError;
        }

        // Validate every texture, mip, and tile entry up front so ReadTail/ReadTile are bounds-safe.
        for (uint32_t texIdx = 0; texIdx < m_Header.TextureCount; ++texIdx)
        {
            const NyxVtTextureEntry& tex = m_Textures[texIdx];
            if (tex.Width == 0 && tex.Height == 0 && tex.MipCount == 0)
                continue; // Unused texture slot.

            if (tex.Width == 0 || tex.Height == 0 || tex.MipCount == 0 || tex.MipCount > 32u ||
                tex.TileWidthTexels == 0 || tex.TileHeightTexels == 0 ||
                tex.BlockWidthTexels == 0 || tex.BlockHeightTexels == 0 || tex.BytesPerBlock == 0 ||
                tex.FirstTailMip > tex.MipCount)
            {
                Close();
                SetError(outError, "Invalid texture metadata at index " + std::to_string(texIdx));
                return NyxVtOpenStatus::CorruptData;
            }

            if (static_cast<uint64_t>(tex.FirstMipRecord) + tex.FirstTailMip > m_Header.MipRecordCount)
            {
                Close();
                SetError(outError, "Texture mip record range out of bounds");
                return NyxVtOpenStatus::CorruptData;
            }

            const NyxVtTextureDesc desc = EntryToDesc(tex);
            const uint64_t expectedTailBytes = ComputeNyxVtTailTotalBytes(desc);
            if (expectedTailBytes != tex.TailUncompressedSize)
            {
                Close();
                SetError(outError, "Texture tail size mismatch");
                return NyxVtOpenStatus::CorruptData;
            }

            if (tex.TailUncompressedSize > 0)
            {
                if (!IsKnownCompression(tex.TailCompression) ||
                    tex.TailStoredSize == 0 ||
                    tex.TailDataOffset < m_Header.TailRegionOffset ||
                    tex.TailDataOffset >= tailRegionEnd ||
                    tex.TailStoredSize > tailRegionEnd - tex.TailDataOffset ||
                    (tex.TailCompression == static_cast<uint8_t>(NyxVtCompression::None) &&
                        tex.TailStoredSize != tex.TailUncompressedSize))
                {
                    Close();
                    SetError(outError, "Texture tail region entry out of bounds");
                    return NyxVtOpenStatus::CorruptData;
                }
            }

            const uint64_t tileRegionEnd = m_Header.TileRegionOffset + m_Header.TileRegionSize;
            for (uint32_t mip = 0; mip < tex.FirstTailMip; ++mip)
            {
                const NyxVtMipEntry& mipEntry = m_Mips[tex.FirstMipRecord + mip];
                const uint32_t expectedW = ComputeNyxVtMipExtent(tex.Width, mip);
                const uint32_t expectedH = ComputeNyxVtMipExtent(tex.Height, mip);
                const uint32_t expectedTilesX = (expectedW + tex.TileWidthTexels - 1u) / tex.TileWidthTexels;
                const uint32_t expectedTilesY = (expectedH + tex.TileHeightTexels - 1u) / tex.TileHeightTexels;

                if (mipEntry.Width != expectedW || mipEntry.Height != expectedH ||
                    mipEntry.TilesX != expectedTilesX || mipEntry.TilesY != expectedTilesY)
                {
                    Close();
                    SetError(outError, "Mip dimensions or tile counts inconsistent");
                    return NyxVtOpenStatus::CorruptData;
                }

                const uint64_t tileCount = static_cast<uint64_t>(mipEntry.TilesX) * mipEntry.TilesY;
                if (static_cast<uint64_t>(mipEntry.FirstTileRecord) + tileCount > m_Header.TileRecordCount)
                {
                    Close();
                    SetError(outError, "Mip tile record range out of bounds");
                    return NyxVtOpenStatus::CorruptData;
                }

                for (uint32_t ty = 0; ty < mipEntry.TilesY; ++ty)
                {
                    for (uint32_t tx = 0; tx < mipEntry.TilesX; ++tx)
                    {
                        const NyxVtTileEntry& tile = m_Tiles[mipEntry.FirstTileRecord + ty * mipEntry.TilesX + tx];
                        const uint32_t originX = tx * tex.TileWidthTexels;
                        const uint32_t originY = ty * tex.TileHeightTexels;
                        const uint32_t validW = std::min<uint32_t>(tex.TileWidthTexels, mipEntry.Width - originX);
                        const uint32_t validH = std::min<uint32_t>(tex.TileHeightTexels, mipEntry.Height - originY);
                        const uint64_t expectedTileBytes = ComputeNyxVtMipByteSize(
                            validW, validH, tex.BlockWidthTexels, tex.BlockHeightTexels, tex.BytesPerBlock);

                        if (tile.UncompressedSize != expectedTileBytes ||
                            tile.StoredSize == 0 ||
                            !IsKnownCompression(tile.Compression) ||
                            tile.DataOffset < m_Header.TileRegionOffset ||
                            tile.DataOffset >= tileRegionEnd ||
                            tile.StoredSize > tileRegionEnd - tile.DataOffset ||
                            (tile.Compression == static_cast<uint8_t>(NyxVtCompression::None) &&
                                tile.StoredSize != tile.UncompressedSize))
                        {
                            Close();
                            SetError(outError, "Tile entry invalid or out of bounds");
                            return NyxVtOpenStatus::CorruptData;
                        }
                    }
                }
            }
        }

        return NyxVtOpenStatus::Ok;
    }

    bool NyxVtContainer::GetTextureDesc(uint32_t textureId, NyxVtTextureDesc& outDesc) const
    {
        if (!IsOpen() || textureId >= m_Textures.size())
            return false;
        outDesc = EntryToDesc(m_Textures[textureId]);
        return true;
    }

    bool NyxVtContainer::GetMipDesc(uint32_t textureId, uint32_t mip, NyxVtMipDesc& outDesc) const
    {
        if (!IsOpen() || textureId >= m_Textures.size())
            return false;
        const NyxVtTextureEntry& tex = m_Textures[textureId];
        if (tex.Width == 0 || mip >= tex.MipCount)
            return false;

        if (mip < tex.FirstTailMip)
        {
            const NyxVtMipEntry& entry = m_Mips[tex.FirstMipRecord + mip];
            outDesc.Width = entry.Width;
            outDesc.Height = entry.Height;
            outDesc.TilesX = entry.TilesX;
            outDesc.TilesY = entry.TilesY;
            return true;
        }

        outDesc.Width = ComputeNyxVtMipExtent(tex.Width, mip);
        outDesc.Height = ComputeNyxVtMipExtent(tex.Height, mip);
        outDesc.TilesX = 0;
        outDesc.TilesY = 0;
        return true;
    }

    bool NyxVtContainer::GetTileInfo(
        uint32_t textureId,
        uint32_t mip,
        uint32_t tileX,
        uint32_t tileY,
        NyxVtTileInfo& outInfo) const
    {
        if (!IsOpen() || textureId >= m_Textures.size())
            return false;
        const NyxVtTextureEntry& tex = m_Textures[textureId];
        if (tex.Width == 0 || mip >= tex.FirstTailMip)
            return false;

        const NyxVtMipEntry& mipEntry = m_Mips[tex.FirstMipRecord + mip];
        if (tileX >= mipEntry.TilesX || tileY >= mipEntry.TilesY)
            return false;

        const NyxVtTileEntry& tile = m_Tiles[mipEntry.FirstTileRecord + tileY * mipEntry.TilesX + tileX];
        const uint32_t originX = tileX * tex.TileWidthTexels;
        const uint32_t originY = tileY * tex.TileHeightTexels;
        const uint32_t validW = std::min<uint32_t>(tex.TileWidthTexels, mipEntry.Width - originX);
        const uint32_t validH = std::min<uint32_t>(tex.TileHeightTexels, mipEntry.Height - originY);
        const uint32_t blocksW = ComputeNyxVtBlockCount(validW, tex.BlockWidthTexels);
        const uint32_t blocksH = ComputeNyxVtBlockCount(validH, tex.BlockHeightTexels);

        outInfo.OriginX = originX;
        outInfo.OriginY = originY;
        outInfo.TexelWidth = validW;
        outInfo.TexelHeight = validH;
        outInfo.BlockCountX = blocksW;
        outInfo.BlockCountY = blocksH;
        outInfo.RowPitchBytes = blocksW * tex.BytesPerBlock;
        outInfo.UncompressedBytes = tile.UncompressedSize;
        outInfo.StoredBytes = tile.StoredSize;
        outInfo.DataOffset = tile.DataOffset;
        outInfo.Compression = static_cast<NyxVtCompression>(tile.Compression);
        return true;
    }

    bool NyxVtContainer::ReadAndDecodeRegion(
        uint64_t dataOffset,
        uint32_t storedSize,
        uint32_t uncompressedSize,
        NyxVtCompression compression,
        void* outBuffer,
        size_t outBufferSize,
        std::string* outError) const
    {
        if (outBufferSize < uncompressedSize)
        {
            SetError(outError, "Output buffer too small");
            return false;
        }
        if (uncompressedSize == 0)
            return true;

        if (compression == NyxVtCompression::None)
        {
            if (storedSize != uncompressedSize)
            {
                SetError(outError, "Uncompressed entry size mismatch");
                return false;
            }
            return ReadBytesAt(dataOffset, outBuffer, uncompressedSize, outError);
        }

        if (compression == NyxVtCompression::LZ4)
        {
            if (storedSize == 0 || storedSize > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
                uncompressedSize > static_cast<uint32_t>(std::numeric_limits<int>::max()))
            {
                SetError(outError, "Invalid LZ4 payload size");
                return false;
            }

            // Standard tiles compress below 64 KiB; use a stack buffer to avoid per-tile heap lock contention and zero-fill.
            constexpr uint32_t kStackCompressedBytes = 65536u;
            uint8_t stackCompressed[kStackCompressedBytes];
            std::vector<uint8_t> heapCompressed;
            uint8_t* compressedData = stackCompressed;
            if (storedSize > kStackCompressedBytes)
            {
                heapCompressed.resize(storedSize);
                compressedData = heapCompressed.data();
            }

            if (!ReadBytesAt(dataOffset, compressedData, storedSize, outError))
                return false;

            const int decoded = LZ4_decompress_safe(
                reinterpret_cast<const char*>(compressedData),
                static_cast<char*>(outBuffer),
                static_cast<int>(storedSize),
                static_cast<int>(uncompressedSize));
            if (decoded != static_cast<int>(uncompressedSize))
            {
                SetError(outError, "LZ4 decompression failed");
                return false;
            }
            return true;
        }

        SetError(outError, "Unsupported compression codec");
        return false;
    }

    bool NyxVtContainer::ReadTail(uint32_t textureId, std::vector<uint8_t>& outBuffer, std::string* outError) const
    {
        if (!IsOpen() || textureId >= m_Textures.size())
        {
            SetError(outError, "Invalid textureId");
            return false;
        }
        const NyxVtTextureEntry& tex = m_Textures[textureId];
        if (tex.Width == 0 || tex.MipCount == 0)
        {
            SetError(outError, "Unused texture slot");
            return false;
        }

        outBuffer.resize(tex.TailUncompressedSize);
        if (tex.TailUncompressedSize == 0)
            return true;

        return ReadAndDecodeRegion(
            tex.TailDataOffset,
            tex.TailStoredSize,
            tex.TailUncompressedSize,
            static_cast<NyxVtCompression>(tex.TailCompression),
            outBuffer.data(),
            outBuffer.size(),
            outError);
    }

    bool NyxVtContainer::ReadTail(uint32_t textureId, void* outBuffer, size_t outBufferSize, std::string* outError) const
    {
        if (!IsOpen() || textureId >= m_Textures.size())
        {
            SetError(outError, "Invalid textureId");
            return false;
        }
        const NyxVtTextureEntry& tex = m_Textures[textureId];
        if (tex.Width == 0 || tex.MipCount == 0)
        {
            SetError(outError, "Unused texture slot");
            return false;
        }

        return ReadAndDecodeRegion(
            tex.TailDataOffset,
            tex.TailStoredSize,
            tex.TailUncompressedSize,
            static_cast<NyxVtCompression>(tex.TailCompression),
            outBuffer,
            outBufferSize,
            outError);
    }

    bool NyxVtContainer::ReadTile(
        uint32_t textureId,
        uint32_t mip,
        uint32_t tileX,
        uint32_t tileY,
        std::vector<uint8_t>& outBuffer,
        std::string* outError) const
    {
        NyxVtTileInfo info;
        if (!GetTileInfo(textureId, mip, tileX, tileY, info))
        {
            SetError(outError, "Tile coordinates out of range or mip is in tail region");
            return false;
        }

        outBuffer.resize(info.UncompressedBytes);
        return ReadAndDecodeRegion(
            info.DataOffset,
            info.StoredBytes,
            info.UncompressedBytes,
            info.Compression,
            outBuffer.data(),
            outBuffer.size(),
            outError);
    }

    bool NyxVtContainer::ReadTile(
        uint32_t textureId,
        uint32_t mip,
        uint32_t tileX,
        uint32_t tileY,
        void* outBuffer,
        size_t outBufferSize,
        std::string* outError) const
    {
        NyxVtTileInfo info;
        if (!GetTileInfo(textureId, mip, tileX, tileY, info))
        {
            SetError(outError, "Tile coordinates out of range or mip is in tail region");
            return false;
        }

        return ReadAndDecodeRegion(
            info.DataOffset,
            info.StoredBytes,
            info.UncompressedBytes,
            info.Compression,
            outBuffer,
            outBufferSize,
            outError);
    }

    bool NyxVtContainer::ReadTile(
        const NyxVtTileInfo& tileInfo,
        void* outBuffer,
        size_t outBufferSize,
        std::string* outError) const
    {
        if (!IsOpen())
        {
            SetError(outError, "Container is not open");
            return false;
        }

        return ReadAndDecodeRegion(
            tileInfo.DataOffset,
            tileInfo.StoredBytes,
            tileInfo.UncompressedBytes,
            tileInfo.Compression,
            outBuffer,
            outBufferSize,
            outError);
    }

    NyxVtStreamWriter::~NyxVtStreamWriter()
    {
        Abort();
    }

    void NyxVtStreamWriter::Abort()
    {
        if (m_TileTempHandle != nullptr)
        {
            CloseHandle(static_cast<HANDLE>(m_TileTempHandle));
            m_TileTempHandle = nullptr;
        }
        if (!m_TileTempPath.empty())
        {
            DeleteFileW(m_TileTempPath.c_str());
            m_TileTempPath.clear();
        }
        m_FinalPath.clear();
        m_TextureEntries.clear();
        m_TextureSet.clear();
        m_MipEntries.clear();
        m_TileEntries.clear();
        m_TailBlobs.clear();
        m_TilePayloadBytes = 0;
        m_Active = false;
    }

    bool NyxVtStreamWriter::Begin(
        const std::wstring& filePath,
        uint32_t textureCount,
        uint64_t sourceManifestHash,
        uint32_t flags,
        std::string* outError)
    {
        Abort();

        m_FinalPath = filePath;
        m_TileTempPath = filePath + L".tiles.tmp." + std::to_wstring(GetCurrentProcessId()) +
            L"." + std::to_wstring(GetCurrentThreadId());

        HANDLE hTemp = CreateFileW(
            m_TileTempPath.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_TEMPORARY,
            nullptr);
        if (hTemp == INVALID_HANDLE_VALUE)
        {
            SetError(outError, "Failed to create temporary tile spool (" + std::to_string(GetLastError()) + ")");
            m_TileTempPath.clear();
            m_FinalPath.clear();
            return false;
        }

        m_TileTempHandle = hTemp;
        m_SourceManifestHash = sourceManifestHash;
        m_Flags = flags;
        m_TilePayloadBytes = 0;
        m_TextureEntries.assign(textureCount, NyxVtTextureEntry{});
        m_TextureSet.assign(textureCount, 0u);
        m_TailBlobs.resize(textureCount);
        m_MipEntries.clear();
        m_TileEntries.clear();
        m_Active = true;
        return true;
    }

    bool NyxVtStreamWriter::SetTexture(uint32_t textureId, const NyxVtTextureInput& src, std::string* outError)
    {
        if (!m_Active || textureId >= m_TextureEntries.size())
        {
            SetError(outError, "Invalid stream writer state or textureId");
            return false;
        }
        if (m_TextureSet[textureId] != 0)
        {
            SetError(outError, "Texture already written to stream writer");
            return false;
        }

        NyxVtTextureEntry& entry = m_TextureEntries[textureId];
        entry = {};
        entry.ConversionFlags = src.ConversionFlags;
        entry.SourceFileSize = src.SourceFileSize;
        entry.SourceWriteTime = src.SourceWriteTime;
        entry.SourcePathHash = src.SourcePathHash;
        m_TextureSet[textureId] = 1u;

        if (src.Width == 0 || src.Height == 0 || src.Mips.empty())
            return true;

        uint32_t blockW = 0, blockH = 0, bytesPerBlock = 0, tileW = 0, tileH = 0;
        if (!ComputeNyxVtFormatLayout(src.Format, blockW, blockH, bytesPerBlock, tileW, tileH))
        {
            SetError(outError, "Unsupported DXGI format for .nyxvt texture " + std::to_string(textureId));
            return false;
        }

        const uint32_t mipCount = static_cast<uint32_t>(src.Mips.size());
        if (mipCount > 32u)
        {
            SetError(outError, "Too many mip levels");
            return false;
        }

        const uint32_t firstTailMip = ComputeNyxVtFirstTailMip(src.Width, src.Height, mipCount, tileW, tileH);

        entry.Width = src.Width;
        entry.Height = src.Height;
        entry.MipCount = mipCount;
        entry.Format = static_cast<uint32_t>(src.Format);
        entry.TileWidthTexels = static_cast<uint16_t>(tileW);
        entry.TileHeightTexels = static_cast<uint16_t>(tileH);
        entry.BlockWidthTexels = static_cast<uint8_t>(blockW);
        entry.BlockHeightTexels = static_cast<uint8_t>(blockH);
        entry.BytesPerBlock = static_cast<uint8_t>(bytesPerBlock);
        entry.FirstTailMip = static_cast<uint8_t>(firstTailMip);
        entry.FirstMipRecord = static_cast<uint32_t>(m_MipEntries.size());

        std::vector<uint8_t> rawTile;
        std::vector<uint8_t> encodedTile;

        for (uint32_t mip = 0; mip < firstTailMip; ++mip)
        {
            const NyxVtMipSliceInput& slice = src.Mips[mip];
            const uint32_t mipW = ComputeNyxVtMipExtent(src.Width, mip);
            const uint32_t mipH = ComputeNyxVtMipExtent(src.Height, mip);
            const uint32_t mipBlocksW = ComputeNyxVtBlockCount(mipW, blockW);
            const uint32_t mipBlocksH = ComputeNyxVtBlockCount(mipH, blockH);
            const uint32_t minRowPitch = mipBlocksW * bytesPerBlock;
            if (slice.Data == nullptr || slice.RowPitch < minRowPitch ||
                static_cast<uint64_t>(slice.RowPitch) * mipBlocksH > slice.SlicePitch)
            {
                SetError(outError, "Invalid fine mip slice input");
                return false;
            }

            const uint32_t tilesX = (mipW + tileW - 1u) / tileW;
            const uint32_t tilesY = (mipH + tileH - 1u) / tileH;

            NyxVtMipEntry mipEntry = {};
            mipEntry.Width = mipW;
            mipEntry.Height = mipH;
            mipEntry.TilesX = tilesX;
            mipEntry.TilesY = tilesY;
            mipEntry.FirstTileRecord = static_cast<uint32_t>(m_TileEntries.size());
            m_MipEntries.push_back(mipEntry);

            for (uint32_t ty = 0; ty < tilesY; ++ty)
            {
                const uint32_t originY = ty * tileH;
                const uint32_t validH = std::min<uint32_t>(tileH, mipH - originY);
                const uint32_t startBlockY = originY / blockH;
                const uint32_t validBlocksH = ComputeNyxVtBlockCount(validH, blockH);

                for (uint32_t tx = 0; tx < tilesX; ++tx)
                {
                    const uint32_t originX = tx * tileW;
                    const uint32_t validW = std::min<uint32_t>(tileW, mipW - originX);
                    const uint32_t startBlockX = originX / blockW;
                    const uint32_t validBlocksW = ComputeNyxVtBlockCount(validW, blockW);
                    const uint32_t tileRowBytes = validBlocksW * bytesPerBlock;
                    const uint32_t uncompressedBytes = tileRowBytes * validBlocksH;

                    rawTile.resize(uncompressedBytes);
                    for (uint32_t by = 0; by < validBlocksH; ++by)
                    {
                        const uint8_t* srcRow = slice.Data +
                            static_cast<size_t>(startBlockY + by) * slice.RowPitch +
                            static_cast<size_t>(startBlockX) * bytesPerBlock;
                        std::memcpy(rawTile.data() + static_cast<size_t>(by) * tileRowBytes, srcRow, tileRowBytes);
                    }

                    NyxVtCompression compression = NyxVtCompression::None;
                    EncodePayload(rawTile, src.EnableLZ4, encodedTile, compression);

                    if (!encodedTile.empty() &&
                        !WriteAllToFile(static_cast<HANDLE>(m_TileTempHandle), encodedTile.data(), encodedTile.size(), outError))
                    {
                        return false;
                    }

                    NyxVtTileEntry tileEntry = {};
                    tileEntry.DataOffset = m_TilePayloadBytes; // Relative offset inside tile region; patched in Finalize.
                    tileEntry.StoredSize = static_cast<uint32_t>(encodedTile.size());
                    tileEntry.UncompressedSize = uncompressedBytes;
                    tileEntry.Compression = static_cast<uint8_t>(compression);
                    m_TileEntries.push_back(tileEntry);

                    m_TilePayloadBytes += encodedTile.size();
                }
            }
        }

        std::vector<uint8_t> rawTail;
        for (uint32_t mip = firstTailMip; mip < mipCount; ++mip)
        {
            const NyxVtMipSliceInput& slice = src.Mips[mip];
            const uint32_t mipW = ComputeNyxVtMipExtent(src.Width, mip);
            const uint32_t mipH = ComputeNyxVtMipExtent(src.Height, mip);
            const uint32_t mipBlocksW = ComputeNyxVtBlockCount(mipW, blockW);
            const uint32_t mipBlocksH = ComputeNyxVtBlockCount(mipH, blockH);
            const uint32_t rowBytes = mipBlocksW * bytesPerBlock;
            if (slice.Data == nullptr || slice.RowPitch < rowBytes ||
                static_cast<uint64_t>(slice.RowPitch) * mipBlocksH > slice.SlicePitch)
            {
                SetError(outError, "Invalid tail mip slice input");
                return false;
            }

            const size_t baseOffset = rawTail.size();
            rawTail.resize(baseOffset + static_cast<size_t>(rowBytes) * mipBlocksH);
            for (uint32_t by = 0; by < mipBlocksH; ++by)
            {
                const uint8_t* srcRow = slice.Data + static_cast<size_t>(by) * slice.RowPitch;
                std::memcpy(rawTail.data() + baseOffset + static_cast<size_t>(by) * rowBytes, srcRow, rowBytes);
            }
        }

        if (rawTail.size() > std::numeric_limits<uint32_t>::max())
        {
            SetError(outError, "Tail payload exceeds 4 GiB limit");
            return false;
        }

        std::vector<uint8_t> encodedTail;
        NyxVtCompression tailCompression = NyxVtCompression::None;
        EncodePayload(rawTail, src.EnableLZ4, encodedTail, tailCompression);

        entry.TailUncompressedSize = static_cast<uint32_t>(rawTail.size());
        entry.TailStoredSize = static_cast<uint32_t>(encodedTail.size());
        entry.TailCompression = static_cast<uint8_t>(tailCompression);
        m_TailBlobs[textureId] = std::move(encodedTail);
        return true;
    }

    bool NyxVtStreamWriter::Finalize(std::string* outError)
    {
        if (!m_Active)
        {
            SetError(outError, "Stream writer is not active");
            return false;
        }

        NyxVtFileHeader header = {};
        std::memcpy(header.Magic, kNyxVtMagic, sizeof(kNyxVtMagic));
        header.Version = kNyxVtVersion;
        header.HeaderSize = sizeof(NyxVtFileHeader);
        header.Flags = m_Flags;
        header.TextureCount = static_cast<uint32_t>(m_TextureEntries.size());
        header.MipRecordCount = static_cast<uint32_t>(m_MipEntries.size());
        header.TileRecordCount = static_cast<uint32_t>(m_TileEntries.size());
        header.SourceManifestHash = m_SourceManifestHash;

        uint64_t cursor = sizeof(NyxVtFileHeader);
        cursor += static_cast<uint64_t>(m_TextureEntries.size()) * sizeof(NyxVtTextureEntry);
        cursor += static_cast<uint64_t>(m_MipEntries.size()) * sizeof(NyxVtMipEntry);
        cursor += static_cast<uint64_t>(m_TileEntries.size()) * sizeof(NyxVtTileEntry);

        header.TailRegionOffset = cursor;
        uint64_t tailCursor = header.TailRegionOffset;
        for (size_t i = 0; i < m_TextureEntries.size(); ++i)
        {
            if (m_TailBlobs[i].empty())
                continue;
            m_TextureEntries[i].TailDataOffset = tailCursor;
            tailCursor += m_TailBlobs[i].size();
        }
        header.TailRegionSize = tailCursor - header.TailRegionOffset;

        header.TileRegionOffset = tailCursor;
        header.TileRegionSize = m_TilePayloadBytes;
        for (NyxVtTileEntry& tile : m_TileEntries)
            tile.DataOffset += header.TileRegionOffset;

        const std::wstring tempPath = m_FinalPath + L".tmp." + std::to_wstring(GetCurrentProcessId()) +
            L"." + std::to_wstring(GetCurrentThreadId());

        HANDLE hOut = CreateFileW(
            tempPath.c_str(),
            GENERIC_WRITE,
            0,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (hOut == INVALID_HANDLE_VALUE)
        {
            SetError(outError, "Failed to create temporary .nyxvt file (" + std::to_string(GetLastError()) + ")");
            Abort();
            return false;
        }

        bool ok = WriteAllToFile(hOut, &header, sizeof(header), outError);
        if (ok && !m_TextureEntries.empty())
            ok = WriteAllToFile(hOut, m_TextureEntries.data(), m_TextureEntries.size() * sizeof(NyxVtTextureEntry), outError);
        if (ok && !m_MipEntries.empty())
            ok = WriteAllToFile(hOut, m_MipEntries.data(), m_MipEntries.size() * sizeof(NyxVtMipEntry), outError);
        if (ok && !m_TileEntries.empty())
            ok = WriteAllToFile(hOut, m_TileEntries.data(), m_TileEntries.size() * sizeof(NyxVtTileEntry), outError);

        for (size_t i = 0; ok && i < m_TailBlobs.size(); ++i)
        {
            if (!m_TailBlobs[i].empty())
                ok = WriteAllToFile(hOut, m_TailBlobs[i].data(), m_TailBlobs[i].size(), outError);
        }

        if (ok && m_TilePayloadBytes > 0)
        {
            LARGE_INTEGER zero = {};
            if (!SetFilePointerEx(static_cast<HANDLE>(m_TileTempHandle), zero, nullptr, FILE_BEGIN))
            {
                SetError(outError, "SetFilePointerEx on tile spool failed (" + std::to_string(GetLastError()) + ")");
                ok = false;
            }
            else
            {
                std::vector<uint8_t> copyBuffer(4u * 1024u * 1024u);
                uint64_t remaining = m_TilePayloadBytes;
                while (ok && remaining > 0)
                {
                    const DWORD chunk = static_cast<DWORD>(std::min<uint64_t>(remaining, copyBuffer.size()));
                    DWORD bytesRead = 0;
                    if (!ReadFile(static_cast<HANDLE>(m_TileTempHandle), copyBuffer.data(), chunk, &bytesRead, nullptr) ||
                        bytesRead != chunk)
                    {
                        SetError(outError, "ReadFile on tile spool failed (" + std::to_string(GetLastError()) + ")");
                        ok = false;
                        break;
                    }
                    ok = WriteAllToFile(hOut, copyBuffer.data(), chunk, outError);
                    remaining -= chunk;
                }
            }
        }

        if (ok && !FlushFileBuffers(hOut))
        {
            SetError(outError, "FlushFileBuffers failed (" + std::to_string(GetLastError()) + ")");
            ok = false;
        }
        CloseHandle(hOut);

        const std::wstring finalPath = m_FinalPath;
        Abort();

        if (!ok)
        {
            DeleteFileW(tempPath.c_str());
            return false;
        }

        if (!MoveFileExW(tempPath.c_str(), finalPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        {
            SetError(outError, "MoveFileExW failed (" + std::to_string(GetLastError()) + ")");
            DeleteFileW(tempPath.c_str());
            return false;
        }

        return true;
    }
}
