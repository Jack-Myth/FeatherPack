#include "BundleFormat.hpp"
#include "FeatherPackRuntimeModule.hpp"
#include "NativeLoader.hpp"
#include "SplashWindow.hpp"

#include <Feather/Config.h>
#if FEATHER_ENABLE_INTERPRETER && !defined(FEATHERPACK_AOT_ONLY)
#include <Feather/Export.h>
namespace Feather::Codegen {
FEATHER_CODEGEN_API void EnsureCodegenRegistered() noexcept;
}
#endif
#if FEATHER_ENABLE_AOT
#include <Feather/Aot.h>
#endif
#ifdef FEATHERPACK_STATIC_AOT
extern "C" const FeatherAotHeader* FeatherAotQueryStaticBundle();
#endif
#include <Feather/FileModulePath.hpp>
#include <Feather/Import.h>
#include <Feather/Program.h>
#include <Feather/Runtime.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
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

class ExtractionDirectory final {
public:
    ExtractionDirectory() = default;
    ExtractionDirectory(const ExtractionDirectory&) = delete;
    ExtractionDirectory& operator=(const ExtractionDirectory&) = delete;

    ~ExtractionDirectory() {
        if (Root.empty()) return;
        std::error_code Error;
        std::filesystem::remove_all(Root, Error);
    }

    const std::filesystem::path& Create() {
        const auto Temp = std::filesystem::temp_directory_path();
        std::random_device Random;
        for (int Attempt = 0; Attempt < 64; ++Attempt) {
            const auto Id = (std::uint64_t{Random()} << 32) | Random();
            auto Candidate = Temp / ("FeatherPack-" + HexHash64(Id));
            // Only take ownership if this process created the directory.
            if (std::filesystem::create_directory(Candidate)) {
                Root = std::move(Candidate);
                return Root;
            }
        }
        throw std::runtime_error("cannot allocate a unique FeatherPack extraction directory");
    }

private:
    std::filesystem::path Root;
};

struct BundleData {
    std::string EntryId;
    bool EntryIsAot = false;
    std::span<const std::uint8_t> EntryBytecode;
    std::filesystem::path EntryAotPath;
    std::map<std::string, std::span<const std::uint8_t>> ScriptModules;
    std::map<std::string, std::filesystem::path> ScriptAotPaths;
#if FEATHER_ENABLE_AOT
    std::map<std::string, std::shared_ptr<const Aot::NativeImage>> StaticAotModules;
#endif
    std::vector<std::unique_ptr<std::vector<std::uint8_t>>> OwnedBuffers;
    std::filesystem::path ModulesDir;
    RuntimeAssetIndex AssetIndex;
};

std::filesystem::path BundleOutputPath(const std::filesystem::path& Root, std::string_view Name) {
    const auto Path = FileModulePath::FromUtf8(Name);
    const auto Invalid = [&] {
        return std::runtime_error("invalid extracted file path: " + std::string(Name));
    };
    if (Path.has_root_path() || !Path.has_filename() || Path.filename() == "." || Name.find('\0') != Name.npos) {
        throw Invalid();
    }
    for (const auto& Part : Path) {
        if (Part == "..") throw Invalid();
#ifdef _WIN32
        const auto& Text = Part.native();
        if (Part != "." && (Text.find(L':') != Text.npos || Text.ends_with(L'.') || Text.ends_with(L' '))) {
            throw Invalid();
        }
#endif
    }
    return Root / Path;
}

struct ExtractTask {
    const BundleViewEntry* Entry = nullptr;
    std::filesystem::path Dest;
};

void RunParallelExtraction(const std::vector<ExtractTask>& Tasks) {
    if (Tasks.empty()) return;

    std::set<std::filesystem::path> ParentDirs;
    for (const auto& Task : Tasks) {
        auto Parent = Task.Dest.parent_path();
        if (!Parent.empty()) ParentDirs.insert(std::move(Parent));
    }
    for (const auto& Dir : ParentDirs) {
        std::filesystem::create_directories(Dir);
    }

    std::atomic<std::size_t> NextIndex{0};
    std::atomic<bool> Failed{false};
    std::mutex ErrorMutex;
    std::exception_ptr FirstError;

    auto Worker = [&]() {
        while (!Failed.load(std::memory_order_relaxed)) {
            std::size_t Idx = NextIndex.fetch_add(1, std::memory_order_relaxed);
            if (Idx >= Tasks.size()) break;
            try {
                ExtractEntryToFile(*Tasks[Idx].Entry, Tasks[Idx].Dest);
            } catch (...) {
                Failed.store(true, std::memory_order_relaxed);
                std::lock_guard<std::mutex> Lock(ErrorMutex);
                if (!FirstError) FirstError = std::current_exception();
                return;
            }
        }
    };

    unsigned int Hw = std::thread::hardware_concurrency();
    std::size_t WorkerCount = std::min<std::size_t>(Tasks.size(), std::clamp(Hw ? Hw : 4u, 2u, 6u));
    if (WorkerCount <= 1) {
        Worker();
    } else {
        std::vector<std::thread> Threads;
        Threads.reserve(WorkerCount);
        for (std::size_t I = 0; I < WorkerCount; ++I) Threads.emplace_back(Worker);
        for (auto& T : Threads) T.join();
    }
    if (FirstError) std::rethrow_exception(FirstError);
}

BundleData PrepareBundle(const BundleView& View, ExtractionDirectory& Extraction) {
    BundleData Data;

    auto MaterializeSpan = [&](const BundleViewEntry& Entry) -> std::span<const std::uint8_t> {
        if (Entry.Compression == CompressionKind::None) {
            return Entry.Data;
        }
        auto Dec = std::make_unique<std::vector<std::uint8_t>>(DecompressEntry(Entry));
        std::span<const std::uint8_t> ViewSpan(Dec->data(), Dec->size());
        Data.OwnedBuffers.push_back(std::move(Dec));
        return ViewSpan;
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
            NeedsDiskExtract = true;
            break;
        case EntryKind::Asset:
            NeedsDiskExtract = true;
            Data.AssetIndex.Add(Entry);
            break;
        case EntryKind::LazyAsset:
            Data.AssetIndex.Add(Entry);
            break;
        case EntryKind::Metadata:
            break;
        }
    }

#ifndef FEATHERPACK_STATIC_AOT
    if (!HasEntry) {
        throw std::runtime_error("bundle contains no entry script");
    }
#endif

    if (NeedsDiskExtract) {
        const auto& Root = Extraction.Create();
        Data.ModulesDir = Root / "modules";
        Data.AssetIndex.BundleDir = FileModulePath::ToUtf8(Root);
        const auto AotDir = Root / "aot";

        std::vector<ExtractTask> Tasks;
        std::size_t AotModuleIndex = 0;
        for (const auto& Entry : View.Entries) {
            if (Entry.Kind == EntryKind::EntryAot) {
                auto Target = AotDir / "entry.fnc";
                Data.EntryAotPath = Target;
                Tasks.push_back(ExtractTask{&Entry, std::move(Target)});
            } else if (Entry.Kind == EntryKind::ScriptAot) {
                auto Target = AotDir / ("mod_" + std::to_string(AotModuleIndex++) + ".fnc");
                Data.ScriptAotPaths.emplace(Entry.Path, Target);
                Tasks.push_back(ExtractTask{&Entry, std::move(Target)});
            } else if (Entry.Kind == EntryKind::NativeModule || Entry.Kind == EntryKind::SharedBinary) {
                Tasks.push_back(ExtractTask{&Entry, BundleOutputPath(Data.ModulesDir, Entry.Path)});
            } else if (Entry.Kind == EntryKind::Asset) {
                Tasks.push_back(ExtractTask{&Entry, BundleOutputPath(Root, Entry.Path)});
            }
        }

        RunParallelExtraction(Tasks);

#ifdef _WIN32
        if (!SetEnvironmentVariableW(L"FEATHER_BUNDLE_DIR", Root.c_str())) {
            throw std::runtime_error("cannot set FEATHER_BUNDLE_DIR (Windows error " + std::to_string(GetLastError()) + ")");
        }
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
        if (Specifier == "featherpack") {
            if (!FeatherPackModuleRoot) {
                auto Mod = BuildRuntimeModule(Machine, Bundle.AssetIndex);
                FeatherPackModule = Mod;
                FeatherPackModuleRoot = Machine.AddToRoot(Mod);
            }
            return FeatherPackModule;
        }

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
            if (Bundle.ScriptModules.contains(BareId) || Bundle.ScriptAotPaths.contains(BareId)
#if FEATHER_ENABLE_AOT
                || Bundle.StaticAotModules.contains(BareId)
#endif
            ) {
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
        if (auto StaticIt = Bundle.StaticAotModules.find(Id); StaticIt != Bundle.StaticAotModules.end()) {
            Image = StaticIt->second;
            Program = Image->Program;
        } else if (auto AotIt = Bundle.ScriptAotPaths.find(Id); AotIt != Bundle.ScriptAotPaths.end()) {
            Image = Aot::NativeImage::Load(AotIt->second);
            Program = Image->Program;
        } else
#endif
        {
#ifdef FEATHERPACK_AOT_ONLY
            throw std::runtime_error("AOT-only stub cannot execute bytecode module: " + Id);
#else
            auto It = Bundle.ScriptModules.find(Id);
            if (It == Bundle.ScriptModules.end()) {
                return Value::Error("bundled script module not found: " + Id);
            }
            Program = DeserializeProgram(It->second);
#endif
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
    Value FeatherPackModule;
    std::optional<RootHandle> FeatherPackModuleRoot;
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
#if FEATHER_ENABLE_INTERPRETER && !defined(FEATHERPACK_AOT_ONLY)
        Feather::Codegen::EnsureCodegenRegistered();
#endif
        auto RawBundle = ReadSelfBundleResource();
        auto View = ParseBundle(RawBundle);
        SplashScope Splash(ReadSplashConfig(View));
        // The VM, native libraries, and AOT images release their handles before extraction is removed.
        ExtractionDirectory Extraction;
        auto Bundle = PrepareBundle(View, Extraction);

        CompiledProgram EntryProgram;
#if FEATHER_ENABLE_AOT
        std::shared_ptr<const Aot::NativeImage> EntryImage;
#ifdef FEATHERPACK_STATIC_AOT
        auto StaticBundle = Aot::NativeBundle::OpenStatic(FeatherAotQueryStaticBundle());
        EntryImage = StaticBundle.Entry;
        EntryProgram = EntryImage->Program;
        for (auto& [ModId, ModImg] : StaticBundle.Modules) {
            Bundle.StaticAotModules.emplace(ModId, std::move(ModImg));
        }
#else
        if (Bundle.EntryIsAot) {
            EntryImage = Aot::NativeImage::Load(Bundle.EntryAotPath);
            EntryProgram = EntryImage->Program;
        } else
#endif
#else
        if (Bundle.EntryIsAot) {
            throw std::runtime_error("this stub was built without AOT support");
        }
#endif
#ifndef FEATHERPACK_STATIC_AOT
        {
#ifdef FEATHERPACK_AOT_ONLY
            throw std::runtime_error("AOT-only stub requires AOT-compiled entry");
#else
            EntryProgram = DeserializeProgram(Bundle.EntryBytecode);
#endif
        }
#endif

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
    // A GUI process launched from Explorer has no console. Keep inherited
    // pipes/files, but let ordinary script logging succeed without a console.
    for (auto* Stream : {stdout, stderr}) {
        if (_fileno(Stream) < 0) {
            FILE* Sink = nullptr;
            freopen_s(&Sink, "NUL", "w", Stream);
        }
    }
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
