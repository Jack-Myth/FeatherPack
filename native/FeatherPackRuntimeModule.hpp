#pragma once

#include "BundleFormat.hpp"

#include <Feather/Runtime.h>

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace FeatherPack {

struct RuntimeAssetIndex {
    std::string BundleDir;
    std::vector<BundleViewEntry> Assets;
    std::unordered_map<std::string, std::size_t> ByLowerPath;

    void Add(const BundleViewEntry& Entry);
    const BundleViewEntry* Find(std::string_view Path) const;
};

// Returns the Feather native declaration (.fdecl) text for the built-in "featherpack" module.
std::string RuntimeModuleDeclarationText();

// Builds and installs the built-in "featherpack" module namespace into the given VM.
Feather::Value BuildRuntimeModule(Feather::Vm& Machine, const RuntimeAssetIndex& Index);

} // namespace FeatherPack
