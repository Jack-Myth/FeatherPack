#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace FeatherPack {

enum class EntryKind : std::uint8_t {
    EntryScript = 0,
    ScriptModule = 1,
    NativeModule = 2,
    SharedBinary = 3,
    Asset = 4,
    EntryAot = 5,
    ScriptAot = 6,
};

enum class CompressionKind : std::uint8_t {
    None = 0,
    Zstd = 1,
};

struct BundleInputEntry {
    EntryKind Kind = EntryKind::Asset;
    std::string Path;
    std::vector<std::uint8_t> Data;
};

struct BundleViewEntry {
    EntryKind Kind = EntryKind::Asset;
    CompressionKind Compression = CompressionKind::None;
    std::string Path;
    std::span<const std::uint8_t> Data;
    std::uint64_t RawSize = 0;
};

struct BundleView {
    std::uint64_t ContentHash = 0;
    std::vector<BundleViewEntry> Entries;
};

// Serialize entries into an FPK2 binary archive.
// CompressionLevel == 0 disables compression; > 0 uses Zstd (e.g. 3=fast, 9=default, 19=best).
std::vector<std::uint8_t> SerializeBundle(const std::vector<BundleInputEntry>& Entries, int CompressionLevel = 0);

// Parse an FPK1 or FPK2 binary archive without copying payload bytes.
BundleView ParseBundle(std::span<const std::uint8_t> Bytes);

// Decompress (or copy) a bundle entry into raw bytes.
std::vector<std::uint8_t> DecompressEntry(const BundleViewEntry& Entry);

// Format a 64-bit hash as 16 lowercase hex characters.
std::string HexHash64(std::uint64_t Value);

// Windows PE Resource (RT_RCDATA / "FEATHER_BUNDLE") helpers.
void ValidateIcon(std::span<const std::uint8_t> Icon);
void WriteBundleResource(const std::filesystem::path& ExePath, std::span<const std::uint8_t> BundleBytes,
                         std::span<const std::uint8_t> Icon, std::string_view ManifestXml = {});
std::span<const std::uint8_t> ReadSelfBundleResource();

// Parse PE import table (PE32 / PE32+) to list imported DLL names.
std::vector<std::string> ListPeImports(const std::filesystem::path& BinaryPath);

} // namespace FeatherPack
