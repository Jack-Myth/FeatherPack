#include "BundleFormat.hpp"
#include "NativeLoader.hpp"

#include <Feather/Config.h>
#if FEATHER_ENABLE_AOT
#include <Feather/Aot.h>
#endif
#include <Feather/FileModulePath.hpp>
#include <Feather/Import.h>
#include <Feather/Program.h>
#include <Feather/Runtime.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#undef GetMessage
#endif

namespace {

using namespace Feather;
using namespace FeatherPack;

constexpr std::size_t kMaxScriptObjects = 200'000;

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

std::string NormalizeRelativeId(std::string_view CallerId, std::string_view Specifier) {
    // CallerId is empty for entry (treated as "./main.fbc"), or "./sub/foo.fbc".
    std::filesystem::path BaseDir;
    if (!CallerId.empty()) {
        BaseDir = FileModulePath::FromUtf8(CallerId).parent_path();
    }
    auto Rel = FileModulePath::FromUtf8(Specifier);
    if (Rel.extension().empty()) Rel += ".fbc";
    else if (Rel.extension() == ".fe") Rel.replace_extension(".fbc");

    auto Combined = (BaseDir / Rel).lexically_normal();
    auto Text = FileModulePath::ToUtf8(Combined);
    std::replace(Text.begin(), Text.end(), '\\', '/');
    if (Text.starts_with("./") || Text.starts_with("../")) return Text;
    return "./" + Text;
}

struct BundleData {
    std::uint64_t ContentHash = 0;
    std::string EntryId;
    bool EntryIsAot = false;
    std::span<const std::uint8_t> EntryBytecode;
    std::filesystem::path EntryAotPath;
    std::map<std::string, std::span<const std::uint8_t>> ScriptModules;
    std::map<std::string, std::filesystem::path> ScriptAotPaths;
    std::vector<std::unique_ptr<std::vector<std::uint8_t>>> OwnedBuffers;
    std::filesystem::path CacheRoot;
    std::filesystem::path ModulesDir;
    std::filesystem::path AotDir;
};

void WriteBytesFile(const std::filesystem::path& Path, std::span<const std::uint8_t> Data) {
    std::filesystem::create_directories(Path.parent_path());
    std::ofstream Out(Path, std::ios::binary | std::ios::trunc);
    if (!Out) {
        throw std::runtime_error("cannot write extracted file: " + FileModulePath::ToUtf8(Path));
    }
    if (!Data.empty()) {
        Out.write(reinterpret_cast<const char*>(Data.data()), static_cast<std::streamsize>(Data.size()));
    }
    Out.close();
    if (!Out) {
        throw std::runtime_error("failed writing extracted file: " + FileModulePath::ToUtf8(Path));
    }
}

std::filesystem::path ResolveCacheBaseDir() {
#ifdef _WIN32
    wchar_t Buffer[32768];
    DWORD Len = GetEnvironmentVariableW(L"LOCALAPPDATA", Buffer, 32768);
    if (Len > 0 && Len < 32768) {
        return std::filesystem::path(Buffer) / "FeatherPack" / "cache";
    }
#endif
    return std::filesystem::temp_directory_path() / "FeatherPack" / "cache";
}

BundleData PrepareBundle(const BundleView& View) {
    BundleData Data;
    Data.ContentHash = View.ContentHash;

    auto MaterializeSpan = [&](const BundleViewEntry& Entry) -> std::span<const std::uint8_t> {
        if (Entry.Compression == CompressionKind::None) {
            return Entry.Data;
        }
        auto Dec = std::make_unique<std::vector<std::uint8_t>>(DecompressEntry(Entry));
        std::span<const std::uint8_t> ViewSpan(Dec->data(), Dec->size());
        Data.OwnedBuffers.push_back(std::move(Dec));
        return ViewSpan;
    };

    auto WriteEntryFile = [](const std::filesystem::path& Target, const BundleViewEntry& Entry) {
        if (Entry.Compression == CompressionKind::None) {
            WriteBytesFile(Target, Entry.Data);
        } else {
            auto Dec = DecompressEntry(Entry);
            WriteBytesFile(Target, Dec);
        }
    };

    bool NeedsDiskExtract = false;
    bool HasEntry = false;
    for (const auto& Entry : View.Entries) {
        switch (Entry.Kind) {
        case EntryKind::EntryScript:
            Data.EntryId = Entry.Path;
            Data.EntryIsAot = false;
            Data.EntryBytecode = MaterializeSpan(Entry);
            HasEntry = true;
            break;
        case EntryKind::EntryAot:
            Data.EntryId = Entry.Path;
            Data.EntryIsAot = true;
            HasEntry = true;
            NeedsDiskExtract = true;
            break;
        case EntryKind::ScriptModule:
            Data.ScriptModules.emplace(Entry.Path, MaterializeSpan(Entry));
            break;
        case EntryKind::ScriptAot:
        case EntryKind::NativeModule:
        case EntryKind::SharedBinary:
        case EntryKind::Asset:
            NeedsDiskExtract = true;
            break;
        }
    }

    if (!HasEntry) {
        throw std::runtime_error("bundle contains no entry script");
    }

    if (NeedsDiskExtract) {
        Data.CacheRoot = ResolveCacheBaseDir() / HexHash64(View.ContentHash);
        Data.ModulesDir = Data.CacheRoot / "modules";
        Data.AotDir = Data.CacheRoot / "aot";
        auto ReadyMarker = Data.CacheRoot / ".ready";
        bool NeedExtract = !std::filesystem::is_regular_file(ReadyMarker);

        if (NeedExtract) {
            std::filesystem::create_directories(Data.ModulesDir);
        }

        std::size_t AotModuleIndex = 0;
        for (const auto& Entry : View.Entries) {
            if (Entry.Kind == EntryKind::EntryAot) {
                auto Target = Data.AotDir / "entry.fnc";
                Data.EntryAotPath = Target;
                if (NeedExtract) WriteEntryFile(Target, Entry);
            } else if (Entry.Kind == EntryKind::ScriptAot) {
                auto Target = Data.AotDir / ("mod_" + std::to_string(AotModuleIndex++) + ".fnc");
                Data.ScriptAotPaths.emplace(Entry.Path, Target);
                if (NeedExtract) WriteEntryFile(Target, Entry);
            } else if (NeedExtract && (Entry.Kind == EntryKind::NativeModule || Entry.Kind == EntryKind::SharedBinary)) {
                WriteEntryFile(Data.ModulesDir / FileModulePath::FromUtf8(Entry.Path), Entry);
            } else if (NeedExtract && Entry.Kind == EntryKind::Asset) {
                WriteEntryFile(Data.CacheRoot / FileModulePath::FromUtf8(Entry.Path), Entry);
            }
        }

        if (NeedExtract) {
            WriteBytesFile(ReadyMarker, {});
        }

#ifdef _WIN32
        SetEnvironmentVariableW(L"FEATHER_BUNDLE_DIR", Data.CacheRoot.c_str());
#endif
    }

    return Data;
}

class BundleModuleLoader final : public NativeModuleHost,
                                 public std::enable_shared_from_this<BundleModuleLoader> {
public:
    BundleModuleLoader(Vm& Machine, const BundleData& Bundle, NativeLoader& Native,
                       const CompiledProgram* EntryProgram)
        : Machine(Machine), Bundle(Bundle), Native(Native), EntryProgram(EntryProgram),
          WorkerJitMode(Machine.GetJitMode()) {
        std::vector<std::string> Paths;
        if (!Bundle.ModulesDir.empty()) {
            Paths.push_back(FileModulePath::ToUtf8(Bundle.ModulesDir));
        }
        Machine.SetModulePaths(std::move(Paths));
    }

    void InstallImport() {
        auto Self = shared_from_this();
        RegisterModuleImport(Machine, [Self](std::string_view Caller, std::string_view Specifier) {
            return Self->Resolve(Caller, Specifier);
        });
    }

#if FEATHER_ENABLE_AOT
    void SetEntryImage(std::shared_ptr<const Aot::NativeImage> Image) {
        EntryImage = std::move(Image);
        if (EntryImage) EntryImage->Bind(Machine);
    }
#endif

    void RunWorker(std::vector<std::string> Paths, NativeModuleGuid Owner,
                   void* State, const WorkerMain& Main) const override {
        if (!EntryProgram) throw std::logic_error("bundle host has no entry program for worker VM");
        auto WorkerNative = Native.Fork();
        Vm WorkerVm(EntryProgram->Program, kMaxScriptObjects);
        WorkerVm.SetScriptArgs(Machine.GetScriptArgs());
        WorkerVm.SetJitMode(WorkerJitMode);
        auto Loader = std::make_shared<BundleModuleLoader>(WorkerVm, Bundle, WorkerNative, EntryProgram);
#if FEATHER_ENABLE_AOT
        Loader->SetEntryImage(EntryImage);
#endif

        struct Guard {
            BundleModuleLoader& L;
            NativeLoader& N;
            ~Guard() {
                L.StopNativeModules();
                N.ReleaseRoots();
            }
        } Cleanup{*Loader, WorkerNative};

        Loader->WorkerOwner = Owner;
        Loader->WorkerState = State;
        Loader->EntryInitialized = false;
        WorkerVm.SetModulePaths(std::move(Paths));
        Loader->InstallImport();
        Main(*Loader);
        Loader->FinishNativeModules();
    }

    void* GetWorkerState(NativeModuleGuid Owner) const noexcept override {
        return Owner == WorkerOwner ? WorkerState : nullptr;
    }

    Value DispatchScript(const ScriptFunctionAddress& Address,
                         std::span<const std::uint8_t> Arguments) override {
        if (!Address.ModuleId.empty()) {
            auto Result = LoadScriptById(Address.ModuleId, true);
            if (Result.IsError()) return Result;
        } else if (!EntryInitialized) {
            if (EntryFailure) std::rethrow_exception(EntryFailure);
            if (EntryError.IsError()) return EntryError;
            try {
                EntryError = EntryProgram->Initialize(Machine);
            } catch (...) {
                EntryFailure = std::current_exception();
                throw;
            }
            if (EntryError.IsError()) return EntryError;
            EntryError = {};
            EntryInitialized = true;
        }
        auto Values = Machine.DeserializeArguments(Arguments);
        return Address.ModuleId.empty() ? Machine.Run(Address.Constant, Values)
                                        : Machine.RunModule(Address.ModuleId, Address.Constant, Values);
    }

    void RegisterShutdown(std::function<void()> Finish, std::function<void()> Stop) override {
        Shutdown.emplace_back(std::move(Finish), std::move(Stop));
    }

    void FinishNativeModules() {
        for (std::size_t I = 0; I < Shutdown.size(); ++I) {
            auto Finish = Shutdown[I].first;
            Finish();
        }
    }

    void StopNativeModules() noexcept {
        for (auto It = Shutdown.rbegin(); It != Shutdown.rend(); ++It) It->second();
        Shutdown.clear();
    }

private:
    Value Resolve(std::string_view Caller, std::string_view Specifier) {
        if (Specifier == "type") return Machine.GetTypeModule();
        if (Specifier == "vm") return Machine.GetVmModule();

        if (!Specifier.starts_with("./") && !Specifier.starts_with("../")) {
            if (!IsBareName(Specifier)) {
                return Value::Error("invalid module name: " + std::string(Specifier));
            }
            std::vector<std::filesystem::path> SearchPaths;
            for (const auto& Dir : Machine.GetModulePaths()) {
                SearchPaths.push_back(FileModulePath::FromUtf8(Dir));
            }
            if (auto Found = Native.Resolve(Machine, Specifier, SearchPaths, this)) {
                return *Found;
            }
            // Check bundled bare-name script modules (e.g. "delegate").
            std::string BareId(Specifier);
            if (Bundle.ScriptModules.contains(BareId) || Bundle.ScriptAotPaths.contains(BareId)) {
                return LoadScriptById(BareId, true);
            }
            return Value::Error("bundled module not found: " + std::string(Specifier));
        }

        std::string Normalized = NormalizeRelativeId(Caller, Specifier);
        if (Normalized == Bundle.EntryId) {
            throw std::invalid_argument("entry script cannot import itself");
        }
        return LoadScriptById(Normalized, true);
    }

    Value LoadScriptById(const std::string& Id, bool Initialize) {
        if (auto Found = Cache.find(Id); Found != Cache.end()) {
            if (!Initialize) return Machine.GetModuleNamespace(Id);
            auto Res = Machine.InitializeModule(Id, Found->second.Initializer);
            return Res.IsError() ? Res : Machine.GetModuleNamespace(Id);
        }

        CompiledProgram Program;
#if FEATHER_ENABLE_AOT
        std::shared_ptr<const Aot::NativeImage> Image;
        if (auto AotIt = Bundle.ScriptAotPaths.find(Id); AotIt != Bundle.ScriptAotPaths.end()) {
            Image = Aot::NativeImage::Load(AotIt->second);
            Program = Image->Program;
        } else
#endif
        {
            auto It = Bundle.ScriptModules.find(Id);
            if (It == Bundle.ScriptModules.end()) {
                return Value::Error("bundled script module not found: " + Id);
            }
            Program = DeserializeProgram(It->second);
        }

        if (Program.UsesQuickOperators) {
            throw std::runtime_error("module " + Id + " uses unsupported quick operators");
        }
        Program.LoadInto(Machine, Id);
#if FEATHER_ENABLE_AOT
        if (Image) Image->Bind(Machine, Id);
#endif
        auto [InsertedIt, _] = Cache.emplace(Id, std::move(Program));
        if (!Initialize) return Machine.GetModuleNamespace(Id);
        auto Res = Machine.InitializeModule(Id, InsertedIt->second.Initializer);
        return Res.IsError() ? Res : Machine.GetModuleNamespace(Id);
    }

    Vm& Machine;
    const BundleData& Bundle;
    NativeLoader& Native;
    const CompiledProgram* EntryProgram = nullptr;
#if FEATHER_ENABLE_AOT
    std::shared_ptr<const Aot::NativeImage> EntryImage;
#endif
    JitMode WorkerJitMode = JitMode::Auto;
    NativeModuleGuid WorkerOwner{};
    void* WorkerState = nullptr;
    bool EntryInitialized = true;
    Value EntryError;
    std::exception_ptr EntryFailure;
    std::map<std::string, CompiledProgram> Cache;
    std::vector<std::pair<std::function<void()>, std::function<void()>>> Shutdown;
};

void CheckResult(const Value& Result, const char* Stage, const Vm& Machine) {
    if (!Result.IsError()) return;
    auto* Error = dynamic_cast<ErrorObject*>(Result.AsObject());
    std::string Message = std::string(Stage) + ": ";
    Message += Error ? Error->GetMessage() : "unknown language error";
    throw std::runtime_error(Message);
}

int RunStub(std::vector<std::string> ScriptArgs) {
    try {
        auto RawBundle = ReadSelfBundleResource();
        auto View = ParseBundle(RawBundle);
        auto Bundle = PrepareBundle(View);

        CompiledProgram EntryProgram;
#if FEATHER_ENABLE_AOT
        std::shared_ptr<const Aot::NativeImage> EntryImage;
        if (Bundle.EntryIsAot) {
            EntryImage = Aot::NativeImage::Load(Bundle.EntryAotPath);
            EntryProgram = EntryImage->Program;
        } else
#else
        if (Bundle.EntryIsAot) {
            throw std::runtime_error("this stub was built without AOT support");
        }
#endif
        {
            EntryProgram = DeserializeProgram(Bundle.EntryBytecode);
        }

        if (EntryProgram.UsesQuickOperators) {
            throw std::runtime_error("entry script uses unsupported quick operators");
        }

        NativeLoader Native(std::cin, std::cout);
        Vm Machine(EntryProgram.Program, kMaxScriptObjects);
        Machine.SetScriptArgs(std::move(ScriptArgs));

        auto Loader = std::make_shared<BundleModuleLoader>(Machine, Bundle, Native, &EntryProgram);
#if FEATHER_ENABLE_AOT
        Loader->SetEntryImage(EntryImage);
#endif
        struct Guard {
            BundleModuleLoader& L;
            NativeLoader& N;
            ~Guard() {
                L.StopNativeModules();
                N.ReleaseRoots();
            }
        } Cleanup{*Loader, Native};

        Loader->InstallImport();
        CheckResult(EntryProgram.Initialize(Machine), "initializer failed", Machine);
        if (auto Main = EntryProgram.Functions.find("main"); Main != EntryProgram.Functions.end()) {
            const auto& Proto = EntryProgram.Program->Constants.at(Main->second).Function;
            if (!Proto || Proto->ParameterCount != 0) {
                throw std::runtime_error("main must have no parameters");
            }
            CheckResult(Machine.Run(Main->second), "main failed", Machine);
        }
        Loader->FinishNativeModules();
        return Machine.GetExitCode();
    } catch (const std::exception& Failure) {
#if defined(_WIN32) && defined(FEATHERPACK_GUI)
        std::wstring Msg = FileModulePath::FromUtf8(Failure.what()).wstring();
        MessageBoxW(nullptr, Msg.c_str(), L"FeatherPack Runtime Error", MB_OK | MB_ICONERROR);
#else
        std::cerr << "featherpack-runtime: " << Failure.what() << '\n';
#endif
        return 1;
    }
}

} // namespace

#if defined(_WIN32) && defined(FEATHERPACK_GUI)
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int ArgCount = 0;
    LPWSTR* Argv = CommandLineToArgvW(GetCommandLineW(), &ArgCount);
    std::vector<std::string> Args;
    if (Argv) {
        for (int I = 1; I < ArgCount; ++I) {
            Args.push_back(Feather::FileModulePath::ToUtf8(std::filesystem::path(Argv[I])));
        }
        LocalFree(Argv);
    }
    return RunStub(std::move(Args));
}
#elif defined(_WIN32)
int wmain(int ArgCount, wchar_t** Arguments) {
    std::vector<std::string> Args;
    for (int I = 1; I < ArgCount; ++I) {
        Args.push_back(Feather::FileModulePath::ToUtf8(std::filesystem::path(Arguments[I])));
    }
    return RunStub(std::move(Args));
}
#else
int main(int ArgCount, char** Arguments) {
    std::vector<std::string> Args;
    for (int I = 1; I < ArgCount; ++I) Args.emplace_back(Arguments[I]);
    return RunStub(std::move(Args));
}
#endif
