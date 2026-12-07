#include "BundleFormat.hpp"

#include <cstring>
#include <fstream>
#include <limits>
#include <stdexcept>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace FeatherPack {
namespace {

constexpr char kMagic[4] = {'F', 'P', 'K', '1'};
constexpr std::uint32_t kFormatVersion = 1;
constexpr const wchar_t* kResourceName = L"FEATHER_BUNDLE";

template<class T>
void AppendLe(std::vector<std::uint8_t>& Out, T Value) {
    for (std::size_t I = 0; I < sizeof(T); ++I) {
        Out.push_back(static_cast<std::uint8_t>((Value >> (I * 8)) & 0xFF));
    }
}

template<class T>
T ReadLe(std::span<const std::uint8_t> Bytes, std::size_t& Cursor) {
    if (Cursor + sizeof(T) > Bytes.size()) {
        throw std::runtime_error("unexpected end of FPK1 bundle");
    }
    T Value = 0;
    for (std::size_t I = 0; I < sizeof(T); ++I) {
        Value |= static_cast<T>(Bytes[Cursor + I]) << (I * 8);
    }
    Cursor += sizeof(T);
    return Value;
}

std::uint64_t Fnv1a64Update(std::uint64_t Hash, std::span<const std::uint8_t> Data) {
    for (std::uint8_t Byte : Data) {
        Hash ^= Byte;
        Hash *= 1099511628211ULL;
    }
    return Hash;
}

std::uint64_t ComputeBundleHash(const std::vector<BundleInputEntry>& Entries) {
    std::uint64_t Hash = 14695981039346656037ULL;
    for (const auto& Entry : Entries) {
        std::uint8_t KindByte = static_cast<std::uint8_t>(Entry.Kind);
        Hash = Fnv1a64Update(Hash, {&KindByte, 1});
        Hash = Fnv1a64Update(Hash, {reinterpret_cast<const std::uint8_t*>(Entry.Path.data()), Entry.Path.size()});
        std::uint8_t Sep = 0;
        Hash = Fnv1a64Update(Hash, {&Sep, 1});
        Hash = Fnv1a64Update(Hash, Entry.Data);
    }
    return Hash;
}

} // namespace

std::string HexHash64(std::uint64_t Value) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string Out(16, '0');
    for (int I = 15; I >= 0; --I) {
        Out[static_cast<std::size_t>(I)] = kHex[Value & 0xF];
        Value >>= 4;
    }
    return Out;
}

std::vector<std::uint8_t> SerializeBundle(const std::vector<BundleInputEntry>& Entries) {
    // Header: 4 (magic) + 4 (version) + 8 (hash) + 4 (count) = 20 bytes
    std::size_t HeaderAndTableSize = 20;
    std::size_t TotalPayloadSize = 0;
    for (const auto& Entry : Entries) {
        if (Entry.Path.size() > std::numeric_limits<std::uint32_t>::max()) {
            throw std::runtime_error("bundle entry path too long");
        }
        // kind(1) + pathLen(4) + path + offset(8) + size(8)
        HeaderAndTableSize += 1 + 4 + Entry.Path.size() + 8 + 8;
        TotalPayloadSize += Entry.Data.size();
    }

    std::vector<std::uint8_t> Out;
    Out.reserve(HeaderAndTableSize + TotalPayloadSize);

    Out.insert(Out.end(), std::begin(kMagic), std::end(kMagic));
    AppendLe<std::uint32_t>(Out, kFormatVersion);
    AppendLe<std::uint64_t>(Out, ComputeBundleHash(Entries));
    AppendLe<std::uint32_t>(Out, static_cast<std::uint32_t>(Entries.size()));

    std::uint64_t CurrentOffset = static_cast<std::uint64_t>(HeaderAndTableSize);
    for (const auto& Entry : Entries) {
        Out.push_back(static_cast<std::uint8_t>(Entry.Kind));
        AppendLe<std::uint32_t>(Out, static_cast<std::uint32_t>(Entry.Path.size()));
        Out.insert(Out.end(), Entry.Path.begin(), Entry.Path.end());
        AppendLe<std::uint64_t>(Out, CurrentOffset);
        AppendLe<std::uint64_t>(Out, static_cast<std::uint64_t>(Entry.Data.size()));
        CurrentOffset += Entry.Data.size();
    }

    for (const auto& Entry : Entries) {
        Out.insert(Out.end(), Entry.Data.begin(), Entry.Data.end());
    }
    return Out;
}

BundleView ParseBundle(std::span<const std::uint8_t> Bytes) {
    if (Bytes.size() < 20 || std::memcmp(Bytes.data(), kMagic, 4) != 0) {
        throw std::runtime_error("invalid FPK1 bundle header");
    }
    std::size_t Cursor = 4;
    std::uint32_t Version = ReadLe<std::uint32_t>(Bytes, Cursor);
    if (Version != kFormatVersion) {
        throw std::runtime_error("unsupported FPK1 bundle version: " + std::to_string(Version));
    }
    BundleView View;
    View.ContentHash = ReadLe<std::uint64_t>(Bytes, Cursor);
    std::uint32_t Count = ReadLe<std::uint32_t>(Bytes, Cursor);
    View.Entries.reserve(Count);

    for (std::uint32_t I = 0; I < Count; ++I) {
        if (Cursor >= Bytes.size()) {
            throw std::runtime_error("truncated FPK1 entry table");
        }
        std::uint8_t RawKind = Bytes[Cursor++];
        if (RawKind > static_cast<std::uint8_t>(EntryKind::ScriptAot)) {
            throw std::runtime_error("unknown FPK1 entry kind");
        }
        std::uint32_t PathLen = ReadLe<std::uint32_t>(Bytes, Cursor);
        if (Cursor + PathLen > Bytes.size()) {
            throw std::runtime_error("truncated FPK1 entry path");
        }
        std::string Path(reinterpret_cast<const char*>(Bytes.data() + Cursor), PathLen);
        Cursor += PathLen;

        std::uint64_t DataOffset = ReadLe<std::uint64_t>(Bytes, Cursor);
        std::uint64_t DataSize = ReadLe<std::uint64_t>(Bytes, Cursor);
        if (DataOffset > Bytes.size() || DataSize > Bytes.size() - DataOffset) {
            throw std::runtime_error("FPK1 entry data out of range: " + Path);
        }
        View.Entries.push_back(BundleViewEntry{
            static_cast<EntryKind>(RawKind),
            std::move(Path),
            Bytes.subspan(static_cast<std::size_t>(DataOffset), static_cast<std::size_t>(DataSize)),
        });
    }
    return View;
}

void WriteBundleResource(const std::filesystem::path& ExePath, std::span<const std::uint8_t> BundleBytes) {
#ifdef _WIN32
    if (BundleBytes.size() > std::numeric_limits<DWORD>::max()) {
        throw std::runtime_error("bundle exceeds Windows PE resource size limit");
    }
    HANDLE Update = BeginUpdateResourceW(ExePath.c_str(), FALSE);
    if (!Update) {
        throw std::runtime_error("BeginUpdateResourceW failed (Windows error " +
                                 std::to_string(GetLastError()) + ")");
    }
    BOOL Ok = UpdateResourceW(
        Update,
        MAKEINTRESOURCEW(10), // RT_RCDATA
        kResourceName,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL),
        const_cast<std::uint8_t*>(BundleBytes.data()),
        static_cast<DWORD>(BundleBytes.size()));
    if (!Ok) {
        DWORD Err = GetLastError();
        EndUpdateResourceW(Update, TRUE);
        throw std::runtime_error("UpdateResourceW failed (Windows error " + std::to_string(Err) + ")");
    }
    if (!EndUpdateResourceW(Update, FALSE)) {
        throw std::runtime_error("EndUpdateResourceW failed (Windows error " +
                                 std::to_string(GetLastError()) + ")");
    }
#else
    (void)ExePath;
    (void)BundleBytes;
    throw std::runtime_error("PE resource embedding is only supported on Windows");
#endif
}

std::span<const std::uint8_t> ReadSelfBundleResource() {
#ifdef _WIN32
    HMODULE Self = GetModuleHandleW(nullptr);
    HRSRC Res = FindResourceW(Self, kResourceName, MAKEINTRESOURCEW(10));
    if (!Res) {
        throw std::runtime_error("embedded FEATHER_BUNDLE PE resource not found");
    }
    DWORD Size = SizeofResource(Self, Res);
    HGLOBAL Loaded = LoadResource(Self, Res);
    if (!Loaded || Size == 0) {
        throw std::runtime_error("failed to load embedded FEATHER_BUNDLE PE resource");
    }
    const auto* Ptr = static_cast<const std::uint8_t*>(LockResource(Loaded));
    if (!Ptr) {
        throw std::runtime_error("failed to lock embedded FEATHER_BUNDLE PE resource");
    }
    return {Ptr, static_cast<std::size_t>(Size)};
#else
    throw std::runtime_error("PE resource reading is only supported on Windows");
#endif
}

std::vector<std::string> ListPeImports(const std::filesystem::path& BinaryPath) {
    std::vector<std::string> Result;
#ifdef _WIN32
    std::ifstream Input(BinaryPath, std::ios::binary | std::ios::ate);
    if (!Input) return Result;
    auto FileSize = Input.tellg();
    if (FileSize < static_cast<std::streamoff>(sizeof(IMAGE_DOS_HEADER))) return Result;
    std::vector<std::uint8_t> Bytes(static_cast<std::size_t>(FileSize));
    Input.seekg(0);
    Input.read(reinterpret_cast<char*>(Bytes.data()), FileSize);
    if (!Input) return Result;

    auto ReadAt = [&](std::size_t Offset, void* Dest, std::size_t Len) -> bool {
        if (Offset > Bytes.size() || Len > Bytes.size() - Offset) return false;
        std::memcpy(Dest, Bytes.data() + Offset, Len);
        return true;
    };

    IMAGE_DOS_HEADER Dos{};
    if (!ReadAt(0, &Dos, sizeof(Dos)) || Dos.e_magic != IMAGE_DOS_SIGNATURE) return Result;
    if (Dos.e_lfanew < 0) return Result;
    std::size_t NtOffset = static_cast<std::size_t>(Dos.e_lfanew);

    DWORD Signature = 0;
    IMAGE_FILE_HEADER FileHdr{};
    if (!ReadAt(NtOffset, &Signature, sizeof(Signature)) || Signature != IMAGE_NT_SIGNATURE) return Result;
    if (!ReadAt(NtOffset + 4, &FileHdr, sizeof(FileHdr))) return Result;

    std::size_t OptOffset = NtOffset + 4 + sizeof(IMAGE_FILE_HEADER);
    WORD OptMagic = 0;
    if (!ReadAt(OptOffset, &OptMagic, sizeof(OptMagic))) return Result;

    DWORD ImportRva = 0;
    DWORD ImportSize = 0;
    if (OptMagic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        IMAGE_OPTIONAL_HEADER64 Opt{};
        if (!ReadAt(OptOffset, &Opt, sizeof(Opt))) return Result;
        if (Opt.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_IMPORT) {
            ImportRva = Opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
            ImportSize = Opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].Size;
        }
    } else if (OptMagic == IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
        IMAGE_OPTIONAL_HEADER32 Opt{};
        if (!ReadAt(OptOffset, &Opt, sizeof(Opt))) return Result;
        if (Opt.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_IMPORT) {
            ImportRva = Opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
            ImportSize = Opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].Size;
        }
    } else {
        return Result;
    }

    if (ImportRva == 0 || ImportSize == 0) return Result;

    std::size_t SecTableOffset = OptOffset + FileHdr.SizeOfOptionalHeader;
    std::vector<IMAGE_SECTION_HEADER> Sections(FileHdr.NumberOfSections);
    for (WORD I = 0; I < FileHdr.NumberOfSections; ++I) {
        if (!ReadAt(SecTableOffset + I * sizeof(IMAGE_SECTION_HEADER), &Sections[I], sizeof(IMAGE_SECTION_HEADER))) {
            return Result;
        }
    }

    auto RvaToOffset = [&](DWORD Rva) -> std::size_t {
        for (const auto& Sec : Sections) {
            DWORD Span = Sec.Misc.VirtualSize > Sec.SizeOfRawData ? Sec.Misc.VirtualSize : Sec.SizeOfRawData;
            if (Rva >= Sec.VirtualAddress && Rva < Sec.VirtualAddress + Span) {
                DWORD Delta = Rva - Sec.VirtualAddress;
                if (Delta < Sec.SizeOfRawData) {
                    return static_cast<std::size_t>(Sec.PointerToRawData) + Delta;
                }
            }
        }
        return std::numeric_limits<std::size_t>::max();
    };

    std::size_t DescOffset = RvaToOffset(ImportRva);
    if (DescOffset == std::numeric_limits<std::size_t>::max()) return Result;

    for (std::size_t I = 0; ; ++I) {
        IMAGE_IMPORT_DESCRIPTOR Desc{};
        if (!ReadAt(DescOffset + I * sizeof(Desc), &Desc, sizeof(Desc))) break;
        if (Desc.Name == 0 && Desc.FirstThunk == 0) break;
        if (Desc.Name == 0) continue;
        std::size_t NameOff = RvaToOffset(Desc.Name);
        if (NameOff >= Bytes.size()) continue;
        std::size_t End = NameOff;
        while (End < Bytes.size() && Bytes[End] != 0) ++End;
        if (End > NameOff) {
            Result.emplace_back(reinterpret_cast<const char*>(Bytes.data() + NameOff), End - NameOff);
        }
    }
#else
    (void)BinaryPath;
#endif
    return Result;
}

} // namespace FeatherPack
