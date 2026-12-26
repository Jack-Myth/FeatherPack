#include "BundleFormat.hpp"

#include <zstd.h>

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

constexpr char kMagicV1[4] = {'F', 'P', 'K', '1'};
constexpr char kMagicV2[4] = {'F', 'P', 'K', '2'};
constexpr std::uint32_t kFormatVersionV1 = 1;
constexpr std::uint32_t kFormatVersionV2 = 2;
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
        throw std::runtime_error("unexpected end of FPK bundle");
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

std::vector<std::uint8_t> SerializeBundle(const std::vector<BundleInputEntry>& Entries, int CompressionLevel) {
    struct PreparedEntry {
        EntryKind Kind;
        CompressionKind Compression;
        std::string_view Path;
        std::uint64_t RawSize;
        std::vector<std::uint8_t> Compressed;
        const std::vector<std::uint8_t>* StoredPtr;
    };

    std::vector<PreparedEntry> Prepared;
    Prepared.reserve(Entries.size());

    // Header: 4 (magic) + 4 (version) + 8 (hash) + 4 (count) = 20 bytes
    std::size_t HeaderAndTableSize = 20;
    std::size_t TotalPayloadSize = 0;

    for (const auto& Entry : Entries) {
        if (Entry.Path.size() > std::numeric_limits<std::uint32_t>::max()) {
            throw std::runtime_error("bundle entry path too long");
        }
        PreparedEntry P{
            Entry.Kind,
            CompressionKind::None,
            Entry.Path,
            static_cast<std::uint64_t>(Entry.Data.size()),
            {},
            &Entry.Data,
        };

        if (CompressionLevel > 0 && Entry.Data.size() >= 64) {
            std::size_t Bound = ZSTD_compressBound(Entry.Data.size());
            std::vector<std::uint8_t> Buf(Bound);
            std::size_t Written = ZSTD_compress(
                Buf.data(), Bound, Entry.Data.data(), Entry.Data.size(), CompressionLevel);
            if (!ZSTD_isError(Written) && Written < Entry.Data.size()) {
                Buf.resize(Written);
                P.Compression = CompressionKind::Zstd;
                P.Compressed = std::move(Buf);
                P.StoredPtr = nullptr; // Points to P.Compressed after vector growth
            }
        }

        // FPK2 entry: kind(1) + compression(1) + pathLen(4) + path + offset(8) + storedSize(8) + rawSize(8)
        HeaderAndTableSize += 1 + 1 + 4 + Entry.Path.size() + 8 + 8 + 8;
        TotalPayloadSize += (P.Compression == CompressionKind::Zstd) ? P.Compressed.size() : Entry.Data.size();
        Prepared.push_back(std::move(P));
    }

    std::vector<std::uint8_t> Out;
    Out.reserve(HeaderAndTableSize + TotalPayloadSize);

    Out.insert(Out.end(), std::begin(kMagicV2), std::end(kMagicV2));
    AppendLe<std::uint32_t>(Out, kFormatVersionV2);
    AppendLe<std::uint64_t>(Out, ComputeBundleHash(Entries));
    AppendLe<std::uint32_t>(Out, static_cast<std::uint32_t>(Prepared.size()));

    std::uint64_t CurrentOffset = static_cast<std::uint64_t>(HeaderAndTableSize);
    for (const auto& P : Prepared) {
        const auto& Stored = (P.Compression == CompressionKind::Zstd) ? P.Compressed : *P.StoredPtr;
        Out.push_back(static_cast<std::uint8_t>(P.Kind));
        Out.push_back(static_cast<std::uint8_t>(P.Compression));
        AppendLe<std::uint32_t>(Out, static_cast<std::uint32_t>(P.Path.size()));
        Out.insert(Out.end(), P.Path.begin(), P.Path.end());
        AppendLe<std::uint64_t>(Out, CurrentOffset);
        AppendLe<std::uint64_t>(Out, static_cast<std::uint64_t>(Stored.size()));
        AppendLe<std::uint64_t>(Out, P.RawSize);
        CurrentOffset += Stored.size();
    }

    for (const auto& P : Prepared) {
        const auto& Stored = (P.Compression == CompressionKind::Zstd) ? P.Compressed : *P.StoredPtr;
        Out.insert(Out.end(), Stored.begin(), Stored.end());
    }
    return Out;
}

BundleView ParseBundle(std::span<const std::uint8_t> Bytes) {
    if (Bytes.size() < 20) {
        throw std::runtime_error("invalid FPK bundle header");
    }
    bool IsV1 = std::memcmp(Bytes.data(), kMagicV1, 4) == 0;
    bool IsV2 = std::memcmp(Bytes.data(), kMagicV2, 4) == 0;
    if (!IsV1 && !IsV2) {
        throw std::runtime_error("invalid FPK bundle magic");
    }

    std::size_t Cursor = 4;
    std::uint32_t Version = ReadLe<std::uint32_t>(Bytes, Cursor);
    if ((IsV1 && Version != kFormatVersionV1) || (IsV2 && Version != kFormatVersionV2)) {
        throw std::runtime_error("unsupported FPK bundle version: " + std::to_string(Version));
    }

    BundleView View;
    View.ContentHash = ReadLe<std::uint64_t>(Bytes, Cursor);
    std::uint32_t Count = ReadLe<std::uint32_t>(Bytes, Cursor);
    View.Entries.reserve(Count);

    for (std::uint32_t I = 0; I < Count; ++I) {
        if (Cursor >= Bytes.size()) {
            throw std::runtime_error("truncated FPK entry table");
        }
        std::uint8_t RawKind = Bytes[Cursor++];
        if (RawKind > static_cast<std::uint8_t>(EntryKind::LazyAsset)) {
            throw std::runtime_error("unknown FPK entry kind");
        }

        CompressionKind Comp = CompressionKind::None;
        if (IsV2) {
            if (Cursor >= Bytes.size()) throw std::runtime_error("truncated FPK2 compression flag");
            std::uint8_t RawComp = Bytes[Cursor++];
            if (RawComp > static_cast<std::uint8_t>(CompressionKind::Zstd)) {
                throw std::runtime_error("unknown FPK2 compression kind");
            }
            Comp = static_cast<CompressionKind>(RawComp);
        }

        std::uint32_t PathLen = ReadLe<std::uint32_t>(Bytes, Cursor);
        if (Cursor + PathLen > Bytes.size()) {
            throw std::runtime_error("truncated FPK entry path");
        }
        std::string Path(reinterpret_cast<const char*>(Bytes.data() + Cursor), PathLen);
        Cursor += PathLen;

        std::uint64_t DataOffset = ReadLe<std::uint64_t>(Bytes, Cursor);
        std::uint64_t StoredSize = ReadLe<std::uint64_t>(Bytes, Cursor);
        std::uint64_t RawSize = IsV2 ? ReadLe<std::uint64_t>(Bytes, Cursor) : StoredSize;

        if (DataOffset > Bytes.size() || StoredSize > Bytes.size() - DataOffset) {
            throw std::runtime_error("FPK entry data out of range: " + Path);
        }
        View.Entries.push_back(BundleViewEntry{
            static_cast<EntryKind>(RawKind),
            Comp,
            std::move(Path),
            Bytes.subspan(static_cast<std::size_t>(DataOffset), static_cast<std::size_t>(StoredSize)),
            RawSize,
        });
    }
    return View;
}

std::vector<std::uint8_t> DecompressEntry(const BundleViewEntry& Entry) {
    if (Entry.Compression == CompressionKind::None) {
        return {Entry.Data.begin(), Entry.Data.end()};
    }
    if (Entry.Compression == CompressionKind::Zstd) {
        std::vector<std::uint8_t> Out(static_cast<std::size_t>(Entry.RawSize));
        std::size_t Result = ZSTD_decompress(Out.data(), Out.size(), Entry.Data.data(), Entry.Data.size());
        if (ZSTD_isError(Result)) {
            throw std::runtime_error("zstd decompression failed for " + Entry.Path + ": " + ZSTD_getErrorName(Result));
        }
        if (Result != Out.size()) {
            throw std::runtime_error("zstd decompressed size mismatch for " + Entry.Path);
        }
        return Out;
    }
    throw std::runtime_error("unsupported compression kind for " + Entry.Path);
}

StreamEntryExtractor::StreamEntryExtractor(const BundleViewEntry& Entry, const std::filesystem::path& DestPath)
    : Compression(Entry.Compression),
      Source(Entry.Data),
      RawSize(Entry.RawSize),
      Dest(DestPath) {
    if (Dest.has_parent_path()) {
        std::filesystem::create_directories(Dest.parent_path());
    }
    auto* Out = new std::ofstream(Dest, std::ios::binary | std::ios::trunc);
    if (!(*Out)) {
        delete Out;
        throw std::runtime_error("cannot open destination file for extraction: " + Dest.string());
    }
    FileHandle = Out;

    if (Compression == CompressionKind::Zstd) {
        ZSTD_DStream* Ds = ZSTD_createDStream();
        if (!Ds) {
            Close();
            throw std::runtime_error("ZSTD_createDStream failed");
        }
        std::size_t InitRes = ZSTD_initDStream(Ds);
        if (ZSTD_isError(InitRes)) {
            ZSTD_freeDStream(Ds);
            Close();
            throw std::runtime_error(std::string("ZSTD_initDStream failed: ") + ZSTD_getErrorName(InitRes));
        }
        DStream = Ds;
    } else if (Compression != CompressionKind::None) {
        Close();
        throw std::runtime_error("unsupported compression kind for " + Entry.Path);
    }

    if (RawSize == 0) {
        Close();
        Done = true;
    }
}

StreamEntryExtractor::~StreamEntryExtractor() {
    ReleaseStream();
}

void StreamEntryExtractor::ReleaseStream() noexcept {
    if (DStream) {
        ZSTD_freeDStream(static_cast<ZSTD_DStream*>(DStream));
        DStream = nullptr;
    }
    if (FileHandle) {
        auto* Out = static_cast<std::ofstream*>(FileHandle);
        Out->close();
        delete Out;
        FileHandle = nullptr;
    }
}

void StreamEntryExtractor::Close() {
    if (FileHandle) {
        auto* Out = static_cast<std::ofstream*>(FileHandle);
        Out->flush();
        bool Ok = static_cast<bool>(*Out);
        ReleaseStream();
        if (!Ok) {
            throw std::runtime_error("failed flushing extracted file: " + Dest.string());
        }
    } else {
        ReleaseStream();
    }
}

void StreamEntryExtractor::Abort() {
    ReleaseStream();
    Done = true;
    std::error_code Ec;
    std::filesystem::remove(Dest, Ec);
}

std::uint64_t StreamEntryExtractor::Step(std::uint64_t MaxBytes) {
    if (Done || !FileHandle) return 0;
    if (MaxBytes == 0) MaxBytes = 1048576;

    auto* Out = static_cast<std::ofstream*>(FileHandle);
    std::uint64_t StepWritten = 0;

    if (Compression == CompressionKind::None) {
        std::size_t Remaining = Source.size() - SourcePos;
        std::size_t ToWrite = static_cast<std::size_t>(std::min<std::uint64_t>(Remaining, MaxBytes));
        if (ToWrite > 0) {
            Out->write(reinterpret_cast<const char*>(Source.data() + SourcePos), static_cast<std::streamsize>(ToWrite));
            if (!(*Out)) {
                Abort();
                throw std::runtime_error("failed writing extracted file: " + Dest.string());
            }
            SourcePos += ToWrite;
            WrittenBytes += ToWrite;
            StepWritten = ToWrite;
        }
        if (SourcePos >= Source.size()) {
            Close();
            Done = true;
        }
        return StepWritten;
    }

    // Zstd streaming decompression into 64 KB stack buffer until MaxBytes reached or frame ends.
    auto* Ds = static_cast<ZSTD_DStream*>(DStream);
    std::uint8_t OutBuf[65536];
    ZSTD_inBuffer InBuf{Source.data(), Source.size(), SourcePos};

    while (StepWritten < MaxBytes) {
        std::size_t OutCap = static_cast<std::size_t>(std::min<std::uint64_t>(sizeof(OutBuf), MaxBytes - StepWritten));
        ZSTD_outBuffer ZOut{OutBuf, OutCap, 0};
        std::size_t Ret = ZSTD_decompressStream(Ds, &ZOut, &InBuf);
        if (ZSTD_isError(Ret)) {
            Abort();
            throw std::runtime_error(std::string("zstd stream decompression failed: ") + ZSTD_getErrorName(Ret));
        }
        if (ZOut.pos > 0) {
            Out->write(reinterpret_cast<const char*>(OutBuf), static_cast<std::streamsize>(ZOut.pos));
            if (!(*Out)) {
                Abort();
                throw std::runtime_error("failed writing extracted file: " + Dest.string());
            }
            WrittenBytes += ZOut.pos;
            StepWritten += ZOut.pos;
        }
        if (Ret == 0) {
            SourcePos = InBuf.pos;
            Close();
            Done = true;
            break;
        }
        if (ZOut.pos == 0 && InBuf.pos == SourcePos) {
            Abort();
            throw std::runtime_error("zstd stream stalled before completion");
        }
        SourcePos = InBuf.pos;
    }

    return StepWritten;
}

std::uint64_t ExtractEntryToFile(const BundleViewEntry& Entry, const std::filesystem::path& DestPath) {
    StreamEntryExtractor Extractor(Entry, DestPath);
    while (!Extractor.IsDone()) {
        Extractor.Step(1048576);
    }
    return Extractor.Written();
}

// ICO directory entries use file offsets. PE group entries instead refer
// to individual RT_ICON resources by 16-bit ID.
void ValidateIcon(std::span<const std::uint8_t> Icon) {
    std::size_t Pos = 0;
    if (Icon.size() < 6 || ReadLe<std::uint16_t>(Icon, Pos) != 0 || ReadLe<std::uint16_t>(Icon, Pos) != 1)
        throw std::runtime_error("invalid --icon: expected Windows ICO file");
    const auto Count = ReadLe<std::uint16_t>(Icon, Pos);
    const auto End = 6u + Count * 16u;
    if (!Count || End > Icon.size()) throw std::runtime_error("invalid ICO directory");
    for (unsigned I = 0; I < Count; ++I) {
        Pos += 8;
        const auto Size = ReadLe<std::uint32_t>(Icon, Pos);
        const auto Offset = ReadLe<std::uint32_t>(Icon, Pos);
        if (Offset < End || Offset > Icon.size() || Size > Icon.size() - Offset || Size < 12)
            throw std::runtime_error("invalid ICO image extent");
        std::size_t Start = Offset;
        auto Header = ReadLe<std::uint32_t>(Icon, Start);
        if (std::memcmp(Icon.data() + Offset, "\x89PNG\r\n\x1a\n", 8) == 0) {
            if (Size < 33 || std::memcmp(Icon.data() + Offset + 12, "IHDR", 4) != 0)
                throw std::runtime_error("invalid ICO PNG header");
        } else if (Header >= Size || (Header != 12 && Header != 40 && Header != 108 && Header != 124)) {
            throw std::runtime_error("invalid ICO bitmap header");
        }
    }
}

#ifdef _WIN32
static BOOL CALLBACK CollectManifestLangsProc(HMODULE, LPCWSTR, LPCWSTR, WORD LangId, LONG_PTR Param) {
    auto* Langs = reinterpret_cast<std::vector<WORD>*>(Param);
    Langs->push_back(LangId);
    return TRUE;
}
#endif

void WriteBundleResource(const std::filesystem::path& ExePath, std::span<const std::uint8_t> BundleBytes,
                         std::span<const std::uint8_t> Icon, std::string_view ManifestXml) {
#ifdef _WIN32
    if (BundleBytes.size() > std::numeric_limits<DWORD>::max()) {
        throw std::runtime_error("bundle exceeds Windows PE resource size limit");
    }
    std::vector<WORD> ExistingManifestLangs;
    if (!ManifestXml.empty()) {
        HMODULE Mod = LoadLibraryExW(ExePath.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
        if (Mod) {
            EnumResourceLanguagesW(Mod, MAKEINTRESOURCEW(24), MAKEINTRESOURCEW(1),
                                   CollectManifestLangsProc, reinterpret_cast<LONG_PTR>(&ExistingManifestLangs));
            FreeLibrary(Mod);
        }
    }
    std::vector<std::uint8_t> Group;
    if (!Icon.empty()) {
        Group.assign(Icon.begin(), Icon.begin() + 6);
        std::size_t Pos = 4;
        auto Count = ReadLe<std::uint16_t>(Icon, Pos);
        Group.reserve(6 + Count * 14);
        for (unsigned I = 0; I < Count; ++I, Pos += 16) {
            Group.insert(Group.end(), Icon.begin() + Pos, Icon.begin() + Pos + 12);
            AppendLe<std::uint16_t>(Group, static_cast<std::uint16_t>(I + 1));
        }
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
    if (Ok && !Group.empty()) {
        std::size_t Pos = 4;
        const auto Count = ReadLe<std::uint16_t>(Icon, Pos);
        for (unsigned I = 0; Ok && I < Count; ++I) {
            Pos += 8;
            auto Size = ReadLe<std::uint32_t>(Icon, Pos);
            auto Offset = ReadLe<std::uint32_t>(Icon, Pos);
            Ok = UpdateResourceW(Update, MAKEINTRESOURCEW(3), MAKEINTRESOURCEW(I + 1), 0,
                                 const_cast<std::uint8_t*>(Icon.data() + Offset), Size);
        }
        if (Ok) Ok = UpdateResourceW(Update, MAKEINTRESOURCEW(14), MAKEINTRESOURCEW(1), 0,
                                     Group.data(), static_cast<DWORD>(Group.size()));
    }
    if (Ok && !ManifestXml.empty()) {
        for (WORD Lang : ExistingManifestLangs) {
            if (!Ok) break;
            Ok = UpdateResourceW(Update, MAKEINTRESOURCEW(24), MAKEINTRESOURCEW(1), Lang, nullptr, 0);
        }
        if (Ok) {
            Ok = UpdateResourceW(
                Update,
                MAKEINTRESOURCEW(24), // RT_MANIFEST
                MAKEINTRESOURCEW(1),
                MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US),
                const_cast<char*>(ManifestXml.data()),
                static_cast<DWORD>(ManifestXml.size()));
        }
    }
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
    (void)Icon;
    (void)ManifestXml;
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
