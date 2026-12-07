#pragma once

#include <Feather/NativeModule.h>

#include <filesystem>
#include <iosfwd>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace FeatherPack {

class NativeLoader final {
public:
    NativeLoader(std::istream& Input, std::ostream& Output);

    static std::filesystem::path LibraryPath(const std::filesystem::path& Directory, std::string_view Name);
    static std::optional<std::string> ExportDeclarations(std::string_view Name, const std::filesystem::path& Library);

    std::optional<Feather::Value> Resolve(
        Feather::Vm& Machine,
        std::string_view Name,
        const std::vector<std::filesystem::path>& SearchPaths,
        Feather::NativeModuleHost* Host);

    NativeLoader Fork() const { return NativeLoader(Input, Output); }
    void ReleaseRoots() noexcept;

private:
    struct Loaded {
        Feather::NativeModuleGuid Id;
        std::string Name;
        Feather::Value Root;
    };

    std::istream& Input;
    std::ostream& Output;
    std::map<std::filesystem::path, std::shared_ptr<void>> Handles;
    std::vector<Loaded> Libraries;
    std::map<std::string, Feather::Value> ByName;
};

} // namespace FeatherPack
