#include "NativeLoader.hpp"

#include <Feather/FileModulePath.hpp>

#include <stdexcept>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace FeatherPack {
namespace {

std::string NativeSuffix() {
#ifdef _WIN32
    return ".felib.dll";
#elif defined(__APPLE__)
    return ".felib.dylib";
#else
    return ".felib.so";
#endif
}

std::shared_ptr<void> OpenLibrary(const std::filesystem::path& Path) {
#ifdef _WIN32
    auto* Handle = LoadLibraryExW(
        Path.c_str(),
        nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!Handle) {
        throw std::runtime_error("cannot load native module " + Feather::FileModulePath::ToUtf8(Path) +
                                 " (Windows error " + std::to_string(GetLastError()) + ")");
    }
    return {Handle, [](void* P) { FreeLibrary(static_cast<HMODULE>(P)); }};
#else
    auto* Handle = dlopen(Path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!Handle) {
        throw std::runtime_error("cannot load native module " + Feather::FileModulePath::ToUtf8(Path) +
                                 ": " + dlerror());
    }
    return {Handle, [](void* P) { dlclose(P); }};
#endif
}

template<class Entry>
Entry FindEntry(void* Handle, const char* Name) {
#ifdef _WIN32
    auto* Symbol = GetProcAddress(static_cast<HMODULE>(Handle), Name);
#else
    auto* Symbol = dlsym(Handle, Name);
#endif
    return reinterpret_cast<Entry>(Symbol);
}

const Feather::NativeModuleDescriptor& DescriptorFor(void* Handle, std::string_view Name) {
    auto Entry = FindEntry<Feather::NativeModuleEntry>(Handle, Feather::NativeModuleEntryName);
    auto* Descriptor = Entry ? Entry() : nullptr;
    if (!Descriptor || Descriptor->Id == Feather::NativeModuleGuid{} || !Descriptor->Name ||
        Name != Descriptor->Name) {
        throw std::runtime_error("invalid native module descriptor: " + std::string(Name));
    }
    return *Descriptor;
}

} // namespace

NativeLoader::NativeLoader(std::istream& Input, std::ostream& Output)
    : Input(Input), Output(Output) {}

void NativeLoader::ReleaseRoots() noexcept {
    ByName.clear();
    for (auto& Lib : Libraries) Lib.Root = {};
}

std::filesystem::path NativeLoader::LibraryPath(const std::filesystem::path& Directory, std::string_view Name) {
    return Directory / (std::string(Name) + NativeSuffix());
}

std::optional<std::string> NativeLoader::ExportDeclarations(std::string_view Name, const std::filesystem::path& Library) {
    auto Handle = OpenLibrary(std::filesystem::canonical(Library));
    try {
        auto Register = FindEntry<Feather::NativeExportEntry>(Handle.get(), Feather::NativeExportEntryName);
        if (!Register) return std::nullopt;
        const auto& Descriptor = DescriptorFor(Handle.get(), Name);
        Feather::NativeRegistry Registry(Descriptor.Id, Descriptor.Name);
        Register(Registry);
        return Registry.Declaration().Describe();
    } catch (const std::exception& Err) {
        throw std::runtime_error("cannot export native declarations for " + std::string(Name) + ": " + Err.what());
    } catch (...) {
        throw std::runtime_error("cannot export native declarations for " + std::string(Name));
    }
}

std::optional<Feather::Value> NativeLoader::Resolve(
    Feather::Vm& Machine,
    std::string_view Name,
    const std::vector<std::filesystem::path>& SearchPaths,
    Feather::NativeModuleHost* Host) {
    if (auto Found = ByName.find(std::string(Name)); Found != ByName.end()) {
        return Found->second;
    }
    for (const auto& Directory : SearchPaths) {
        auto Candidate = LibraryPath(Directory, Name);
        if (!std::filesystem::is_regular_file(Candidate)) continue;
        auto Path = std::filesystem::canonical(Candidate);
        auto Existing = Handles.find(Path);
        auto Handle = Existing == Handles.end() ? OpenLibrary(Path) : Existing->second;
        const auto& Descriptor = DescriptorFor(Handle.get(), Name);
        for (const auto& Lib : Libraries) {
            if (Lib.Id == Descriptor.Id) {
                throw std::runtime_error("duplicate native module GUID: " + Feather::FileModulePath::ToUtf8(Path));
            }
        }
        Handles.try_emplace(Path, Handle);

        auto Register = FindEntry<Feather::NativeExportEntry>(Handle.get(), Feather::NativeExportEntryName);
        Feather::NativeModuleContext Context{Machine, &Input, &Output, Host};
        Feather::Value Root;
        if (Register) {
            Feather::NativeRegistry Registry(Descriptor.Id, Descriptor.Name);
            Register(Registry);
            Root = Registry.Install(Machine);
            if (Descriptor.Create) {
                auto Status = Descriptor.Create(Context);
                if (Status.IsError()) return Status;
                if (Status.GetType() != Feather::ValueType::Null) {
                    throw std::runtime_error("registered module initializer must return null: " +
                                             Feather::FileModulePath::ToUtf8(Path));
                }
            }
        } else {
            if (!Descriptor.Create) {
                throw std::runtime_error("native module has no exports or initializer: " +
                                         Feather::FileModulePath::ToUtf8(Path));
            }
            Root = Descriptor.Create(Context);
        }
        if (Root.IsError()) return Root;
        if (Root.GetType() != Feather::ValueType::Object || Root.IsScriptObject() ||
            Root.GetObjectType() != Feather::ObjectType::Host) {
            throw std::runtime_error("native module must return a Host object: " +
                                     Feather::FileModulePath::ToUtf8(Path));
        }
        Libraries.push_back(Loaded{Descriptor.Id, std::string(Name), Root});
        ByName.emplace(std::string(Name), Root);
        return Root;
    }
    return std::nullopt;
}

} // namespace FeatherPack
