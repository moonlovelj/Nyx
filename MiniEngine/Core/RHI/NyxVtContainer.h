#pragma once

#include <cstddef>
#include <cstdint>
#include <dxgiformat.h>
#include <string>
#include <vector>

namespace Graphics
{
    inline constexpr char kNyxVtMagic[8] = { 'N', 'Y', 'X', 'V', 'T', '\0', '\0', '\0' };
    inline constexpr uint32_t kNyxVtVersion = 1u;

    enum class NyxVtCompression : uint8_t
    {
        None = 0,
        LZ4 = 1,
        // Reserved for future codecs (e.g., Zstd, GDeflate).
    };

    enum class NyxVtOpenStatus : uint32_t
    {
        Ok = 0,
        FileNotFound,
        InvalidMagic,
        VersionMismatch,
        CorruptData,
        IoError,
    };

    struct NyxVtFileHeader
    {
        char Magic[8];
        uint32_t Version;
        uint32_t HeaderSize;
        uint32_t Flags;
        uint32_t TextureCount;
        uint32_t MipRecordCount;
        uint32_t TileRecordCount;
        uint64_t SourceManifestHash;
        uint64_t TailRegionOffset;
        uint64_t TailRegionSize;
        uint64_t TileRegionOffset;
        uint64_t TileRegionSize;
        uint64_t Reserved;
    };
    static_assert(sizeof(NyxVtFileHeader) == 80, "Unexpected NyxVtFileHeader size");
    static_assert(offsetof(NyxVtFileHeader, Version) == 8, "Unexpected Version offset");
    static_assert(offsetof(NyxVtFileHeader, SourceManifestHash) == 32, "Unexpected SourceManifestHash offset");

    struct NyxVtTextureEntry
    {
        uint32_t Width;
        uint32_t Height;
        uint32_t MipCount;
        uint32_t Format; // DXGI_FORMAT
        uint16_t TileWidthTexels;
        uint16_t TileHeightTexels;
        uint8_t BlockWidthTexels;
        uint8_t BlockHeightTexels;
        uint8_t BytesPerBlock;
        uint8_t FirstTailMip; // First mip stored in tail region (= number of fine tiled mips on disk)
        uint32_t ConversionFlags;
        uint32_t FirstMipRecord;
        uint64_t SourceFileSize;
        int64_t SourceWriteTime;
        uint64_t SourcePathHash;
        uint64_t TailDataOffset;
        uint32_t TailStoredSize;
        uint32_t TailUncompressedSize;
        uint8_t TailCompression; // NyxVtCompression
        uint8_t Reserved[7];
    };
    static_assert(sizeof(NyxVtTextureEntry) == 80, "Unexpected NyxVtTextureEntry size");

    struct NyxVtMipEntry
    {
        uint32_t Width;
        uint32_t Height;
        uint32_t TilesX;
        uint32_t TilesY;
        uint32_t FirstTileRecord;
        uint32_t Reserved;
    };
    static_assert(sizeof(NyxVtMipEntry) == 24, "Unexpected NyxVtMipEntry size");

    struct NyxVtTileEntry
    {
        uint64_t DataOffset;
        uint32_t StoredSize;
        uint32_t UncompressedSize;
        uint8_t Compression; // NyxVtCompression
        uint8_t Reserved[7];
    };
    static_assert(sizeof(NyxVtTileEntry) == 24, "Unexpected NyxVtTileEntry size");

    struct NyxVtTextureDesc
    {
        uint32_t Width = 0;
        uint32_t Height = 0;
        uint32_t MipCount = 0;
        DXGI_FORMAT Format = DXGI_FORMAT_UNKNOWN;
        uint32_t TileWidthTexels = 0;
        uint32_t TileHeightTexels = 0;
        uint32_t BlockWidthTexels = 0;
        uint32_t BlockHeightTexels = 0;
        uint32_t BytesPerBlock = 0;
        uint32_t FirstTailMip = 0;
        uint32_t ConversionFlags = 0;
        uint64_t SourceFileSize = 0;
        int64_t SourceWriteTime = 0;
        uint64_t SourcePathHash = 0;
        uint32_t TailStoredSize = 0;
        uint32_t TailUncompressedSize = 0;
        NyxVtCompression TailCompression = NyxVtCompression::None;

        bool IsValid() const { return Width > 0 && Height > 0 && MipCount > 0 && Format != DXGI_FORMAT_UNKNOWN; }
        bool HasFineTiles() const { return IsValid() && FirstTailMip > 0; }
        bool HasTail() const { return IsValid() && FirstTailMip < MipCount; }
    };

    struct NyxVtMipDesc
    {
        uint32_t Width = 0;
        uint32_t Height = 0;
        uint32_t TilesX = 0;
        uint32_t TilesY = 0;
    };

    struct NyxVtTileInfo
    {
        uint32_t OriginX = 0;
        uint32_t OriginY = 0;
        uint32_t TexelWidth = 0;
        uint32_t TexelHeight = 0;
        uint32_t BlockCountX = 0;
        uint32_t BlockCountY = 0;
        uint32_t RowPitchBytes = 0;
        uint32_t UncompressedBytes = 0;
        uint32_t StoredBytes = 0;
        uint64_t DataOffset = 0;
        NyxVtCompression Compression = NyxVtCompression::None;
    };

    struct NyxVtMipSliceInput
    {
        const uint8_t* Data = nullptr;
        uint32_t RowPitch = 0;
        uint32_t SlicePitch = 0;
    };

    struct NyxVtTextureInput
    {
        uint32_t Width = 0;
        uint32_t Height = 0;
        DXGI_FORMAT Format = DXGI_FORMAT_UNKNOWN;
        uint32_t ConversionFlags = 0;
        uint64_t SourceFileSize = 0;
        int64_t SourceWriteTime = 0;
        uint64_t SourcePathHash = 0;
        bool EnableLZ4 = true;
        std::vector<NyxVtMipSliceInput> Mips;
    };

    // Format and geometry helpers shared by writer, reader, loader, and streaming.
    uint32_t ComputeNyxVtFullMipCount(uint32_t width, uint32_t height);
    uint32_t ComputeNyxVtMipExtent(uint32_t baseExtent, uint32_t mip);
    uint32_t ComputeNyxVtBlockCount(uint32_t texels, uint32_t blockDim);
    bool ComputeNyxVtFormatLayout(
        DXGI_FORMAT format,
        uint32_t& outBlockWidthTexels,
        uint32_t& outBlockHeightTexels,
        uint32_t& outBytesPerBlock,
        uint32_t& outTileWidthTexels,
        uint32_t& outTileHeightTexels);
    uint32_t ComputeNyxVtFirstTailMip(
        uint32_t width,
        uint32_t height,
        uint32_t mipCount,
        uint32_t tileWidthTexels,
        uint32_t tileHeightTexels);
    uint32_t ComputeNyxVtMipRowPitch(uint32_t mipWidth, uint32_t blockWidth, uint32_t bytesPerBlock);
    uint64_t ComputeNyxVtMipByteSize(
        uint32_t mipWidth,
        uint32_t mipHeight,
        uint32_t blockWidth,
        uint32_t blockHeight,
        uint32_t bytesPerBlock);
    bool ComputeNyxVtTailMipLayout(
        const NyxVtTextureDesc& desc,
        uint32_t mip,
        uint64_t& outOffsetInTail,
        uint32_t& outRowPitch,
        uint32_t& outRowCount,
        uint32_t& outByteSize);
    uint64_t ComputeNyxVtTailTotalBytes(const NyxVtTextureDesc& desc);
    bool IsNyxVtBlockCompressedFormat(DXGI_FORMAT format);
    bool IsNyxVtSrgbFormat(DXGI_FORMAT format);
    DXGI_FORMAT MakeNyxVtSrgbFormat(DXGI_FORMAT format);
    DXGI_FORMAT MakeNyxVtLinearFormat(DXGI_FORMAT format);
    uint64_t HashNyxVtSourcePath(const std::wstring& path);
    uint64_t HashNyxVtBytes(const void* data, size_t size, uint64_t seed = 0ull);

    class NyxVtContainer
    {
    public:
        NyxVtContainer() = default;
        ~NyxVtContainer();

        NyxVtContainer(const NyxVtContainer&) = delete;
        NyxVtContainer& operator=(const NyxVtContainer&) = delete;
        NyxVtContainer(NyxVtContainer&& other) noexcept;
        NyxVtContainer& operator=(NyxVtContainer&& other) noexcept;

        NyxVtOpenStatus Open(const std::wstring& filePath, std::string* outError = nullptr);
        void Close();

        bool IsOpen() const;
        const std::wstring& GetFilePath() const { return m_FilePath; }
        const NyxVtFileHeader& GetHeader() const { return m_Header; }
        uint32_t GetTextureCount() const { return m_Header.TextureCount; }

        bool GetTextureDesc(uint32_t textureId, NyxVtTextureDesc& outDesc) const;
        bool GetMipDesc(uint32_t textureId, uint32_t mip, NyxVtMipDesc& outDesc) const;
        bool GetTileInfo(uint32_t textureId, uint32_t mip, uint32_t tileX, uint32_t tileY, NyxVtTileInfo& outInfo) const;

        bool ReadTail(uint32_t textureId, std::vector<uint8_t>& outBuffer, std::string* outError = nullptr) const;
        bool ReadTail(uint32_t textureId, void* outBuffer, size_t outBufferSize, std::string* outError = nullptr) const;

        bool ReadTile(
            uint32_t textureId,
            uint32_t mip,
            uint32_t tileX,
            uint32_t tileY,
            std::vector<uint8_t>& outBuffer,
            std::string* outError = nullptr) const;
        bool ReadTile(
            uint32_t textureId,
            uint32_t mip,
            uint32_t tileX,
            uint32_t tileY,
            void* outBuffer,
            size_t outBufferSize,
            std::string* outError = nullptr) const;
        bool ReadTile(
            const NyxVtTileInfo& tileInfo,
            void* outBuffer,
            size_t outBufferSize,
            std::string* outError = nullptr) const;

    private:
        bool ReadBytesAt(uint64_t offset, void* outBuffer, size_t byteCount, std::string* outError) const;
        bool ReadAndDecodeRegion(
            uint64_t dataOffset,
            uint32_t storedSize,
            uint32_t uncompressedSize,
            NyxVtCompression compression,
            void* outBuffer,
            size_t outBufferSize,
            std::string* outError) const;

        std::wstring m_FilePath;
        void* m_FileHandle = nullptr; // HANDLE (INVALID_HANDLE_VALUE stored as nullptr)
        uint64_t m_FileSize = 0;
        NyxVtFileHeader m_Header = {};
        std::vector<NyxVtTextureEntry> m_Textures;
        std::vector<NyxVtMipEntry> m_Mips;
        std::vector<NyxVtTileEntry> m_Tiles;
    };

    // Streaming writer that encodes one texture at a time and spools tile payloads
    // to a temporary file so large scenes (e.g., Bistro) do not hold all BC7 mips in RAM.
    class NyxVtStreamWriter
    {
    public:
        NyxVtStreamWriter() = default;
        ~NyxVtStreamWriter();

        NyxVtStreamWriter(const NyxVtStreamWriter&) = delete;
        NyxVtStreamWriter& operator=(const NyxVtStreamWriter&) = delete;

        bool Begin(
            const std::wstring& filePath,
            uint32_t textureCount,
            uint64_t sourceManifestHash = 0,
            uint32_t flags = 0,
            std::string* outError = nullptr);

        bool SetTexture(uint32_t textureId, const NyxVtTextureInput& input, std::string* outError = nullptr);
        bool Finalize(std::string* outError = nullptr);
        void Abort();

    private:
        std::wstring m_FinalPath;
        std::wstring m_TileTempPath;
        void* m_TileTempHandle = nullptr;
        uint64_t m_SourceManifestHash = 0;
        uint32_t m_Flags = 0;
        uint64_t m_TilePayloadBytes = 0;
        bool m_Active = false;

        std::vector<NyxVtTextureEntry> m_TextureEntries;
        std::vector<uint8_t> m_TextureSet;
        std::vector<NyxVtMipEntry> m_MipEntries;
        std::vector<NyxVtTileEntry> m_TileEntries;
        std::vector<std::vector<uint8_t>> m_TailBlobs;
    };
}
