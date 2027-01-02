#include "BundleFormat.hpp"
#include "FeatherPackRuntimeModule.hpp"
#include "NativeLoader.hpp"

#include <Feather/ByteBuffer.h>
#include <Feather/Compiler.h>
#include <Feather/Config.h>
#include <Feather/Export.h>
#include <Feather/FileModulePath.hpp>
#include <Feather/NativeModule.h>
#include <Feather/Program.h>

#if FEATHER_ENABLE_INTERPRETER
namespace Feather::Codegen {
FEATHER_CODEGEN_API void EnsureCodegenRegistered() noexcept;
}
#endif

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace {

using namespace Feather;
using namespace FeatherPack;
using T = NativeValueType;

// Unique GUID for packhost native module
constexpr NativeModuleGuid kPackHostGuid{{
    0x7c, 0x3a, 0x91, 0x4e, 0x52, 0x0b, 0x4d, 0x8f,
    0xa6, 0x19, 0x2c, 0xe8, 0x45, 0x73, 0xb0, 0x11
}};

std::string ReadTextFile(const std::filesystem::path& Path) {
    std::ifstream Input(Path, std::ios::binary | std::ios::ate);
    if (!Input) throw std::runtime_error("cannot open file: " + FileModulePath::ToUtf8(Path));
    auto Size = Input.tellg();
    if (Size < 0) throw std::runtime_error("cannot read file size: " + FileModulePath::ToUtf8(Path));
    std::string Out(static_cast<std::size_t>(Size), '\0');
    Input.seekg(0);
    if (!Out.empty()) Input.read(Out.data(), Size);
    if (!Input) throw std::runtime_error("failed reading file: " + FileModulePath::ToUtf8(Path));
    return Out;
}

std::vector<std::uint8_t> ReadBinaryFile(const std::filesystem::path& Path) {
    std::ifstream Input(Path, std::ios::binary | std::ios::ate);
    if (!Input) throw std::runtime_error("cannot open file: " + FileModulePath::ToUtf8(Path));
    auto Size = Input.tellg();
    if (Size < 0) throw std::runtime_error("cannot read file size: " + FileModulePath::ToUtf8(Path));
    std::vector<std::uint8_t> Out(static_cast<std::size_t>(Size));
    Input.seekg(0);
    if (!Out.empty()) Input.read(reinterpret_cast<char*>(Out.data()), Size);
    if (!Input) throw std::runtime_error("failed reading file: " + FileModulePath::ToUtf8(Path));
    return Out;
}

bool IsBareName(std::string_view Name) {
    if (Name.empty()) return false;
    for (std::size_t I = 0; I < Name.size(); ++I) {
        char C = Name[I];
        bool Letter = (C >= 'a' && C <= 'z') || (C >= 'A' && C <= 'Z');
        bool Digit = C >= '0' && C <= '9';
        if (!Letter && C != '_' && !(I != 0 && Digit)) return false;
    }
    return true;
}

std::string LowerAscii(std::string Text) {
    for (char& C : Text) {
        if (C >= 'A' && C <= 'Z') C = static_cast<char>(C - 'A' + 'a');
    }
    return Text;
}

std::string MakeScriptBundleId(const std::filesystem::path& RootDir, const std::filesystem::path& CanonicalFile) {
    auto Id = FileModulePath::Id(RootDir, CanonicalFile);
    auto Path = FileModulePath::FromUtf8(Id);
    if (Path.extension() == ".fe") {
        Path.replace_extension(".fbc");
        auto Out = FileModulePath::ToUtf8(Path);
        std::replace(Out.begin(), Out.end(), '\\', '/');
        if (!Out.starts_with("./") && !Out.starts_with("../")) Out.insert(0, "./");
        return Out;
    }
    return Id;
}

std::filesystem::path CurrentDllDirectory() {
#ifdef _WIN32
    HMODULE Mod = nullptr;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&CurrentDllDirectory),
            &Mod)) {
        std::wstring Buf(260, L'\0');
        while (true) {
            DWORD Count = GetModuleFileNameW(Mod, Buf.data(), static_cast<DWORD>(Buf.size()));
            if (!Count) break;
            if (Count < Buf.size()) {
                Buf.resize(Count);
                return std::filesystem::path(Buf).parent_path();
            }
            Buf.resize(Buf.size() * 2);
        }
    }
#endif
    return std::filesystem::current_path();
}

void CollectLocalPeDependencies(
    const std::filesystem::path& BinaryPath,
    const std::filesystem::path& SearchDir,
    std::map<std::string, std::filesystem::path>& SharedBinaries,
    std::set<std::string>& VisitedLower) {
    auto Imports = ListPeImports(BinaryPath);
    for (const auto& DllName : Imports) {
        auto Key = LowerAscii(DllName);
        if (!VisitedLower.insert(Key).second) continue;
        auto Candidate = SearchDir / FileModulePath::FromUtf8(DllName);
        if (!std::filesystem::is_regular_file(Candidate) && SearchDir.has_parent_path()) {
            auto ParentCandidate = SearchDir.parent_path() / FileModulePath::FromUtf8(DllName);
            if (std::filesystem::is_regular_file(ParentCandidate)) {
                Candidate = std::move(ParentCandidate);
            }
        }
        if (std::filesystem::is_regular_file(Candidate)) {
            auto Canonical = std::filesystem::canonical(Candidate);
            SharedBinaries.try_emplace(DllName, Canonical);
            CollectLocalPeDependencies(Canonical, Canonical.parent_path(), SharedBinaries, VisitedLower);
        }
    }
}

struct AnalysisResult {
    std::string EntryId;
    std::vector<std::uint8_t> EntryBytecode;
    struct ScriptItem {
        std::string Id;
        std::string SourcePath;
        std::vector<std::uint8_t> Bytecode;
    };
    std::vector<ScriptItem> Scripts;
    std::map<std::string, std::filesystem::path> NativeModules;
    std::map<std::string, std::filesystem::path> SharedBinaries;
};

std::vector<std::filesystem::path> SplitSearchDirs(std::string_view Spec) {
    std::vector<std::filesystem::path> Dirs;
    std::size_t Start = 0;
    while (Start <= Spec.size()) {
        std::size_t Pos = Spec.find(';', Start);
        auto Part = Pos == std::string_view::npos ? Spec.substr(Start) : Spec.substr(Start, Pos - Start);
        if (!Part.empty()) {
            Dirs.push_back(FileModulePath::FromUtf8(Part));
        }
        if (Pos == std::string_view::npos) break;
        Start = Pos + 1;
    }
    return Dirs;
}

AnalysisResult AnalyzeGraph(const std::filesystem::path& EntryPath, const std::vector<std::filesystem::path>& ModuleDirs) {
    auto CanonicalEntry = std::filesystem::canonical(EntryPath);
    auto RootDir = CanonicalEntry.parent_path();

    std::map<std::filesystem::path, CompiledProgram> CompiledByPath;
    std::map<std::filesystem::path, std::string> IdByPath;
    std::set<std::filesystem::path> Active;
    std::map<std::string, std::filesystem::path> NativeMods;
    std::map<std::string, std::filesystem::path> BareScripts;

    auto CompileUnit = [&](auto&& Self, const std::filesystem::path& Path, std::optional<std::string> ExplicitId) -> CompiledProgram {
        auto Canonical = std::filesystem::canonical(Path);
        if (auto It = CompiledByPath.find(Canonical); It != CompiledByPath.end()) {
            return It->second;
        }
        if (Active.size() >= 256) {
            throw std::runtime_error("module dependency nesting limit exceeded");
        }
        Active.insert(Canonical);

        CompiledProgram Program;
        if (Canonical.extension() == ".fbc") {
            Program = DeserializeProgram(ReadBinaryFile(Canonical));
        } else {
            auto Source = ReadTextFile(Canonical);
            Program = Compile(Source, [&](std::string_view Spec) -> std::optional<CompiledProgram> {
                if (Spec == "vm" || Spec == "type") return std::nullopt;
                if (Spec == "featherpack") {
                    return CompileNativeDeclarations(RuntimeModuleDeclarationText());
                }

                if (!Spec.starts_with("./") && !Spec.starts_with("../")) {
                    if (!IsBareName(Spec)) return std::nullopt;
                    std::string Name(Spec);

                    // 1. Check Native module across all ModuleDirs
                    for (const auto& ModulesDir : ModuleDirs) {
                        auto LibPath = NativeLoader::LibraryPath(ModulesDir, Name);
                        if (std::filesystem::is_regular_file(LibPath)) {
                            auto CanonicalLib = std::filesystem::canonical(LibPath);
                            NativeMods.try_emplace(Name, CanonicalLib);
                            auto DeclPath = ModulesDir / (Name + ".fdecl");
                            if (std::filesystem::is_regular_file(DeclPath)) {
                                return CompileNativeDeclarations(ReadTextFile(DeclPath));
                            }
                            if (auto Exported = NativeLoader::ExportDeclarations(Name, CanonicalLib)) {
                                return CompileNativeDeclarations(*Exported);
                            }
                            return std::nullopt;
                        }
                    }

                    // 2. Check bare-name script module across all ModuleDirs (e.g. delegate.fe / delegate.fbc)
                    for (const auto& ModulesDir : ModuleDirs) {
                        auto ScriptFe = ModulesDir / (Name + ".fe");
                        auto ScriptFbc = ModulesDir / (Name + ".fbc");
                        if (std::filesystem::is_regular_file(ScriptFe)) {
                            auto Canon = std::filesystem::canonical(ScriptFe);
                            BareScripts.try_emplace(Name, Canon);
                            if (Active.contains(Canon)) return std::nullopt;
                            return Self(Self, Canon, Name);
                        }
                        if (std::filesystem::is_regular_file(ScriptFbc)) {
                            auto Canon = std::filesystem::canonical(ScriptFbc);
                            BareScripts.try_emplace(Name, Canon);
                            if (Active.contains(Canon)) return std::nullopt;
                            return Self(Self, Canon, Name);
                        }
                    }
                    return std::nullopt;
                }

                // Relative script import
                auto Candidate = Canonical.parent_path() / FileModulePath::FromUtf8(Spec);
                if (Candidate.extension().empty()) Candidate += ".fe";
                if (!std::filesystem::is_regular_file(Candidate)) {
                    if (Candidate.extension() == ".fe") {
                        auto Alt = Candidate;
                        Alt.replace_extension(".fbc");
                        if (std::filesystem::is_regular_file(Alt)) Candidate = Alt;
                    }
                }
                if (!std::filesystem::is_regular_file(Candidate)) return std::nullopt;
                auto Canon = std::filesystem::canonical(Candidate);
                if (Active.contains(Canon)) return std::nullopt;
                return Self(Self, Canon, std::nullopt);
            });
        }

        Active.erase(Canonical);
        std::string LogicalId = ExplicitId ? *ExplicitId : MakeScriptBundleId(RootDir, Canonical);
        IdByPath.try_emplace(Canonical, LogicalId);
        CompiledByPath.emplace(Canonical, Program);
        return Program;
    };

    auto EntryProgram = CompileUnit(CompileUnit, CanonicalEntry, std::nullopt);

    AnalysisResult Result;
    Result.EntryId = IdByPath.at(CanonicalEntry);
    Result.EntryBytecode = SerializeProgram(EntryProgram);

    for (const auto& [Path, Program] : CompiledByPath) {
        if (Path == CanonicalEntry) continue;
        Result.Scripts.push_back(AnalysisResult::ScriptItem{
            IdByPath.at(Path),
            FileModulePath::ToUtf8(Path),
            SerializeProgram(Program),
        });
    }

    Result.NativeModules = std::move(NativeMods);
    std::set<std::string> VisitedDlls;
    for (const auto& [Name, Path] : Result.NativeModules) {
        VisitedDlls.insert(LowerAscii(FileModulePath::ToUtf8(Path.filename())));
    }
    for (const auto& [Name, Path] : Result.NativeModules) {
        CollectLocalPeDependencies(Path, Path.parent_path(), Result.SharedBinaries, VisitedDlls);
    }
    return Result;
}

Value BytesToBuffer(Vm& Machine, std::span<const std::uint8_t> Bytes) {
    ByteBufferLibrary Lib(Machine);
    return Lib.Create(std::string(reinterpret_cast<const char*>(Bytes.data()), Bytes.size()));
}

EntryKind ParseKind(std::string_view Name) {
    if (Name == "entry") return EntryKind::EntryScript;
    if (Name == "script") return EntryKind::ScriptModule;
    if (Name == "entry-aot") return EntryKind::EntryAot;
    if (Name == "script-aot") return EntryKind::ScriptAot;
    if (Name == "native") return EntryKind::NativeModule;
    if (Name == "binary") return EntryKind::SharedBinary;
    if (Name == "asset") return EntryKind::Asset;
    if (Name == "lazy-asset") return EntryKind::LazyAsset;
    if (Name == "metadata") return EntryKind::Metadata;
    throw std::invalid_argument("unknown bundle entry kind: " + std::string(Name));
}

void Export(NativeRegistry& Module) {
    Module.Function("DefaultModulesDir", {T::String, {}}, [](NativeCallFrame&) {
#ifdef FEATHERPACK_DEFAULT_MODULES_DIR
        return Value::String(FEATHERPACK_DEFAULT_MODULES_DIR);
#else
        return Value::String(FileModulePath::ToUtf8(CurrentDllDirectory() / "modules"));
#endif
    });

    Module.Function("DefaultFeathercPath", {T::String, {}}, [](NativeCallFrame&) {
#ifdef FEATHERPACK_DEFAULT_FEATHERC
        return Value::String(FEATHERPACK_DEFAULT_FEATHERC);
#else
        return Value::String(FileModulePath::ToUtf8(CurrentDllDirectory() / "featherc.exe"));
#endif
    });

    Module.Function("DefaultStubPath",
                    {T::String, {{"gui", T::Bool, Value::Bool(false)}, {"aot", T::Bool, Value::Bool(false)}}},
                    [](NativeCallFrame& Frame) {
        bool Gui = Frame.ArgumentOrDefault(0).AsBool();
        bool Aot = Frame.ArgumentOrDefault(1).AsBool();
        const char* Name = Aot ? (Gui ? "featherpack-stub-aot-gui.exe" : "featherpack-stub-aot.exe")
                               : (Gui ? "featherpack-stub-gui.exe" : "featherpack-stub.exe");
        auto Path = CurrentDllDirectory() / Name;
        return Value::String(FileModulePath::ToUtf8(Path));
    });

    Module.Function("DefaultStaticStubLibPath", {T::String, {{"gui", T::Bool, Value::Bool(false)}}},
                    [](NativeCallFrame& Frame) {
        bool Gui = Frame.ArgumentOrDefault(0).AsBool();
        auto Path = CurrentDllDirectory() /
                    (Gui ? "libfeatherpack_stub_static_gui.a" : "libfeatherpack_stub_static.a");
        return Value::String(FileModulePath::ToUtf8(Path));
    });

    Module.Function("DefaultRuntimeDir", {T::String, {}}, [](NativeCallFrame&) {
#ifdef FEATHERPACK_DEFAULT_RUNTIME_DIR
        return Value::String(FEATHERPACK_DEFAULT_RUNTIME_DIR);
#else
        return Value::String(FileModulePath::ToUtf8(CurrentDllDirectory()));
#endif
    });

    Module.Function("DefaultZstdLibPath", {T::String, {}}, [](NativeCallFrame&) {
#ifdef FEATHERPACK_DEFAULT_ZSTD_LIB
        return Value::String(FEATHERPACK_DEFAULT_ZSTD_LIB);
#else
        return Value::String(FileModulePath::ToUtf8(CurrentDllDirectory() / "libzstd.a"));
#endif
    });

    Module.Function("AnalyzeAndCompile",
                    {T::Generic(Module.Declaration().Id, "object"), {{"entryPath", T::String}, {"modulesDir", T::String}}},
                    [](NativeCallFrame& Frame) -> Value {
        try {
            auto EntryPath = FileModulePath::FromUtf8(Frame.Argument(0).AsString());
            auto ModuleDirs = SplitSearchDirs(Frame.Argument(1).AsString());
            auto Analysis = AnalyzeGraph(EntryPath, ModuleDirs);

            auto& Machine = Frame.Machine();
            auto* Root = Machine.CreateScriptObject();
            auto RootGuard = Machine.AddToRoot(Value::FromScript(Root));

            Root->SetRaw(Value::String("EntryId"), Value::String(Analysis.EntryId));
            Root->SetRaw(Value::String("EntryBytecode"), BytesToBuffer(Machine, Analysis.EntryBytecode));

            auto* ScriptsArr = Machine.CreateArray();
            Root->SetRaw(Value::String("Scripts"), Value::FromScript(ScriptsArr));
            for (const auto& Item : Analysis.Scripts) {
                auto* Obj = Machine.CreateScriptObject();
                ScriptsArr->AppendArray(Value::FromScript(Obj));
                Obj->SetRaw(Value::String("Id"), Value::String(Item.Id));
                Obj->SetRaw(Value::String("SourcePath"), Value::String(Item.SourcePath));
                Obj->SetRaw(Value::String("Bytecode"), BytesToBuffer(Machine, Item.Bytecode));
            }

            auto* NativeArr = Machine.CreateArray();
            Root->SetRaw(Value::String("NativeModules"), Value::FromScript(NativeArr));
            for (const auto& [Name, Path] : Analysis.NativeModules) {
                auto* Obj = Machine.CreateScriptObject();
                NativeArr->AppendArray(Value::FromScript(Obj));
                Obj->SetRaw(Value::String("Name"), Value::String(Name));
                Obj->SetRaw(Value::String("Path"), Value::String(FileModulePath::ToUtf8(Path)));
            }

            auto* BinArr = Machine.CreateArray();
            Root->SetRaw(Value::String("SharedBinaries"), Value::FromScript(BinArr));
            for (const auto& [Name, Path] : Analysis.SharedBinaries) {
                auto* Obj = Machine.CreateScriptObject();
                BinArr->AppendArray(Value::FromScript(Obj));
                Obj->SetRaw(Value::String("Name"), Value::String(Name));
                Obj->SetRaw(Value::String("Path"), Value::String(FileModulePath::ToUtf8(Path)));
            }

            return Value::FromScript(Root);
        } catch (const std::exception& Err) {
            return Value::Error(Err.what());
        }
    });

    Module.Function("ListPeImports",
                    {T::Generic(Module.Declaration().Id, "Array<string>"), {{"binaryPath", T::String}}},
                    [](NativeCallFrame& Frame) -> Value {
        try {
            auto Path = FileModulePath::FromUtf8(Frame.Argument(0).AsString());
            auto Imports = ListPeImports(Path);
            auto* Arr = Frame.Machine().CreateArray(Frame.Machine().PrimitiveDescriptor(ValueType::String));
            for (const auto& Name : Imports) Arr->AppendArray(Value::String(Name));
            return Value::FromScript(Arr);
        } catch (const std::exception& Err) {
            return Value::Error(Err.what());
        }
    });

    Module.Function("BuildBundle",
                    {T::Buffer, {{"entries", T::Array}, {"compressionLevel", T::Number, Value::Number(0)}}},
                    [](NativeCallFrame& Frame) -> Value {
        try {
            const auto& Arg = Frame.Argument(0);
            if (!Arg.IsScriptObject() || !Arg.AsScriptObject()->IsArray()) {
                return Value::Error("BuildBundle expects an array of entry objects");
            }
            int Level = static_cast<int>(Frame.ArgumentOrDefault(1).AsNumber());
            if (Level < 0 || Level > 22) {
                return Value::Error("compressionLevel must be between 0 and 22");
            }
            auto* Arr = Arg.AsScriptObject();
            std::vector<BundleInputEntry> Entries;
            Entries.reserve(Arr->GetArrayLength());

            for (std::size_t I = 0; I < Arr->GetArrayLength(); ++I) {
                auto Elem = Arr->GetArrayElement(I);
                if (!Elem.IsScriptObject()) return Value::Error("bundle entry must be an object");
                auto* Obj = Elem.AsScriptObject();
                auto KindOpt = Obj->GetRaw(Value::String("Kind"));
                auto PathOpt = Obj->GetRaw(Value::String("Path"));
                auto DataOpt = Obj->GetRaw(Value::String("Data"));
                if (!KindOpt || !PathOpt || !DataOpt ||
                    KindOpt->GetType() != ValueType::String || PathOpt->GetType() != ValueType::String) {
                    return Value::Error("bundle entry requires string Kind and Path");
                }
                const auto* DataStr = ByteBufferData(*DataOpt);
                if (!DataStr) {
                    return Value::Error("bundle entry Data must be a ByteBuffer");
                }
                BundleInputEntry Entry;
                Entry.Kind = ParseKind(KindOpt->AsString());
                Entry.Path = PathOpt->AsString();
                Entry.Data.assign(reinterpret_cast<const std::uint8_t*>(DataStr->data()),
                                  reinterpret_cast<const std::uint8_t*>(DataStr->data()) + DataStr->size());
                Entries.push_back(std::move(Entry));
            }

            auto Serialized = SerializeBundle(Entries, Level);
            return BytesToBuffer(Frame.Machine(), Serialized);
        } catch (const std::exception& Err) {
            return Value::Error(Err.what());
        }
    });

    Module.Function("EmbedBundle",
                    {T::Bool, {
                        {"stubPath", T::String},
                        {"outputPath", T::String},
                        {"bundle", T::Buffer},
                        {"icon", T::String},
                        {"manifestXml", T::String, Value::String("")},
                    }},
                    [](NativeCallFrame& Frame) -> Value {
        try {
            auto StubPath = FileModulePath::FromUtf8(Frame.Argument(0).AsString());
            auto OutputPath = FileModulePath::FromUtf8(Frame.Argument(1).AsString());
            const auto* BundleStr = ByteBufferData(Frame.Argument(2));
            if (!BundleStr) return Value::Error("bundle must be a ByteBuffer");

            if (!std::filesystem::is_regular_file(StubPath)) {
                return Value::Error("stub executable not found: " + FileModulePath::ToUtf8(StubPath));
            }
            auto IconPath = FileModulePath::FromUtf8(Frame.Argument(3).AsString());
            auto ManifestXml = Frame.ArgumentOrDefault(4).AsString();
            std::vector<std::uint8_t> Icon;
            if (!IconPath.empty()) {
                Icon = ReadBinaryFile(IconPath);
                ValidateIcon(Icon);
            }
            if (OutputPath.has_parent_path()) {
                std::filesystem::create_directories(OutputPath.parent_path());
            }
            std::filesystem::copy_file(StubPath, OutputPath, std::filesystem::copy_options::overwrite_existing);
            WriteBundleResource(
                OutputPath,
                {reinterpret_cast<const std::uint8_t*>(BundleStr->data()), BundleStr->size()},
                Icon,
                ManifestXml);
            return Value::Bool(true);
        } catch (const std::exception& Err) {
            return Value::Error(Err.what());
        }
    });
}

} // namespace

extern "C" FEATHER_NATIVE_EXPORT const Feather::NativeModuleDescriptor* FeatherNativeModule() {
#if FEATHER_ENABLE_INTERPRETER
    Feather::Codegen::EnsureCodegenRegistered();
#endif
    static const Feather::NativeModuleDescriptor Descriptor{
        kPackHostGuid,
        "packhost",
        nullptr
    };
    return &Descriptor;
}

extern "C" FEATHER_NATIVE_EXPORT void FeatherExportTypes(Feather::NativeRegistry& Registry) {
    Export(Registry);
}
