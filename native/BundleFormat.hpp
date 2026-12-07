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

struct BundleInputEntry {
    EntryKind Kind = EntryKind::Asset;
    std::string Path;
    std::vector<std::uint8_t> Data;
};

struct BundleViewEntry {
    EntryKind Kind = EntryKind::Asset;
    std::string Path;
    std::span<const std::uint8_t> Data;
};

struct BundleView {
    std::uint64_t ContentHash = 0;
    std::vector<BundleViewEntry> Entries;
};

// Serialize entries into an FPK1 binary archive.
std::vector<std::uint8_t> SerializeBundle(const std::vector<BundleInputEntry>& Entries);

// Parse an FPK1 binary archive without copying payload bytes.
BundleView ParseBundle(std::span<const std::uint8_t> Bytes);

// Format a 64-bit hash as 16 lowercase hex characters.
std::string HexHash64(std::uint64_t Value);

// Windows PE Resource (RT_RCDATA / "FEATHER_BUNDLE") helpers.
void WriteBundleResource(const std::filesystem::path& ExePath, std::span<const std::uint8_t> BundleBytes);
std::span<const std::uint8_t> ReadSelfBundleResource();

// Parse PE import table (PE32 / PE32+) to list imported DLL names.
std::vector<std::string> ListPeImports(const std::filesystem::path& BinaryPath);

} // namespace FeatherPack
