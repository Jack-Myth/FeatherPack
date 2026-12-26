#include "FeatherPackRuntimeModule.hpp"

#include <Feather/ByteBuffer.h>
#include <Feather/FileModulePath.hpp>
#include <Feather/NativeModule.h>

#include <algorithm>
#include <memory>
#include <stdexcept>
#include <string>

namespace FeatherPack {
namespace {

using namespace Feather;
using T = NativeValueType;

constexpr NativeModuleGuid kRuntimeModuleGuid{{
    0x9b, 0x21, 0x6f, 0x83, 0x4a, 0x1c, 0x45, 0x9e,
    0xb2, 0x77, 0x10, 0x5d, 0x8a, 0x3f, 0xc4, 0x02
}};

std::string NormalizeAssetKey(std::string_view Path) {
    std::string Out;
    Out.reserve(Path.size());
    for (char C : Path) {
        if (C == '\\') C = '/';
        else if (C >= 'A' && C <= 'Z') C = static_cast<char>(C - 'A' + 'a');
        Out.push_back(C);
    }
    while (Out.starts_with("./")) Out.erase(0, 2);
    while (!Out.empty() && Out.front() == '/') Out.erase(0, 1);
    return Out;
}

struct ExtractorWrapper {
    std::unique_ptr<StreamEntryExtractor> Impl;
};

void PopulateRegistry(NativeRegistry& Module, const RuntimeAssetIndex* Index) {
    auto Extractor = Module.Class<ExtractorWrapper>("StreamExtractor");
    Extractor.Method("Step", {T::Number, {{"maxBytes", T::Number, Value::Number(1048576)}}},
                     [Key = Extractor.Key](NativeCallFrame& Frame) -> Value {
        try {
            auto& Self = Key.In(Frame.Machine()).Get(Frame.Receiver());
            if (!Self.Impl) return Value::Number(0);
            double RawMax = Frame.ArgumentOrDefault(0).AsNumber();
            std::uint64_t MaxBytes = RawMax > 0 ? static_cast<std::uint64_t>(RawMax) : 1048576ULL;
            return Value::Number(static_cast<double>(Self.Impl->Step(MaxBytes)));
        } catch (const std::exception& Err) {
            return Value::Error(Err.what());
        }
    });
    Extractor.Method("Written", {T::Number, {}},
                     [Key = Extractor.Key](NativeCallFrame& Frame) -> Value {
        auto& Self = Key.In(Frame.Machine()).Get(Frame.Receiver());
        return Value::Number(Self.Impl ? static_cast<double>(Self.Impl->Written()) : 0.0);
    });
    Extractor.Method("TotalSize", {T::Number, {}},
                     [Key = Extractor.Key](NativeCallFrame& Frame) -> Value {
        auto& Self = Key.In(Frame.Machine()).Get(Frame.Receiver());
        return Value::Number(Self.Impl ? static_cast<double>(Self.Impl->TotalSize()) : 0.0);
    });
    Extractor.Method("IsDone", {T::Bool, {}},
                     [Key = Extractor.Key](NativeCallFrame& Frame) -> Value {
        auto& Self = Key.In(Frame.Machine()).Get(Frame.Receiver());
        return Value::Bool(!Self.Impl || Self.Impl->IsDone());
    });
    Extractor.Method("Close", {T::Void, {}},
                     [Key = Extractor.Key](NativeCallFrame& Frame) -> Value {
        try {
            auto& Self = Key.In(Frame.Machine()).Get(Frame.Receiver());
            if (Self.Impl) {
                Self.Impl->Close();
                Self.Impl.reset();
            }
            return Value();
        } catch (const std::exception& Err) {
            return Value::Error(Err.what());
        }
    });
    Extractor.Method("Abort", {T::Void, {}},
                     [Key = Extractor.Key](NativeCallFrame& Frame) -> Value {
        auto& Self = Key.In(Frame.Machine()).Get(Frame.Receiver());
        if (Self.Impl) {
            Self.Impl->Abort();
            Self.Impl.reset();
        }
        return Value();
    });

    Module.Function("IsBundled", {T::Bool, {}}, [Index](NativeCallFrame&) -> Value {
        return Value::Bool(Index != nullptr);
    });

    Module.Function("BundleDir", {T::String, {}}, [Index](NativeCallFrame&) -> Value {
        return Value::String(Index ? Index->BundleDir : std::string{});
    });

    Module.Function("List",
                    {T::Array, {{"prefix", T::String, Value::String("")}}},
                    [Index](NativeCallFrame& Frame) -> Value {
        auto& Machine = Frame.Machine();
        auto* Arr = Machine.CreateArray();
        auto Guard = Machine.AddToRoot(Value::FromScript(Arr));
        if (!Index) return Value::FromScript(Arr);

        std::string Prefix = NormalizeAssetKey(Frame.ArgumentOrDefault(0).AsString());
        if (!Prefix.empty() && !Prefix.ends_with('/')) Prefix.push_back('/');

        for (const auto& Entry : Index->Assets) {
            std::string Norm = NormalizeAssetKey(Entry.Path);
            if (!Prefix.empty() && !Norm.starts_with(Prefix)) continue;

            auto* Obj = Machine.CreateScriptObject();
            Arr->AppendArray(Value::FromScript(Obj));
            Obj->SetRaw(Value::String("Path"), Value::String(Entry.Path));
            Obj->SetRaw(Value::String("Size"), Value::Number(static_cast<double>(Entry.RawSize)));
            Obj->SetRaw(Value::String("StoredSize"), Value::Number(static_cast<double>(Entry.Data.size())));
            Obj->SetRaw(Value::String("Compressed"), Value::Bool(Entry.Compression != CompressionKind::None));
            Obj->SetRaw(Value::String("Lazy"), Value::Bool(Entry.Kind == EntryKind::LazyAsset));
        }
        return Value::FromScript(Arr);
    });

    Module.Function("Exists", {T::Bool, {{"path", T::String}}}, [Index](NativeCallFrame& Frame) -> Value {
        if (!Index) return Value::Bool(false);
        return Value::Bool(Index->Find(Frame.Argument(0).AsString()) != nullptr);
    });

    Module.Function("Size", {T::Number, {{"path", T::String}}}, [Index](NativeCallFrame& Frame) -> Value {
        if (!Index) return Value::Error("not running inside a FeatherPack bundle");
        const auto* Entry = Index->Find(Frame.Argument(0).AsString());
        if (!Entry) return Value::Error("bundled asset not found: " + Frame.Argument(0).AsString());
        return Value::Number(static_cast<double>(Entry->RawSize));
    });

    Module.Function("ReadBytes", {T::Buffer, {{"path", T::String}}}, [Index](NativeCallFrame& Frame) -> Value {
        try {
            if (!Index) return Value::Error("not running inside a FeatherPack bundle");
            const auto* Entry = Index->Find(Frame.Argument(0).AsString());
            if (!Entry) return Value::Error("bundled asset not found: " + Frame.Argument(0).AsString());
            auto Bytes = DecompressEntry(*Entry);
            ByteBufferLibrary Lib(Frame.Machine());
            return Lib.Create(std::string(reinterpret_cast<const char*>(Bytes.data()), Bytes.size()));
        } catch (const std::exception& Err) {
            return Value::Error(Err.what());
        }
    });

    Module.Function("ReadText", {T::String, {{"path", T::String}}}, [Index](NativeCallFrame& Frame) -> Value {
        try {
            if (!Index) return Value::Error("not running inside a FeatherPack bundle");
            const auto* Entry = Index->Find(Frame.Argument(0).AsString());
            if (!Entry) return Value::Error("bundled asset not found: " + Frame.Argument(0).AsString());
            auto Bytes = DecompressEntry(*Entry);
            return Value::String(std::string(reinterpret_cast<const char*>(Bytes.data()), Bytes.size()));
        } catch (const std::exception& Err) {
            return Value::Error(Err.what());
        }
    });

    Module.Function("ExtractTo",
                    {T::Number, {{"path", T::String}, {"destPath", T::String}}},
                    [Index](NativeCallFrame& Frame) -> Value {
        try {
            if (!Index) return Value::Error("not running inside a FeatherPack bundle");
            const auto* Entry = Index->Find(Frame.Argument(0).AsString());
            if (!Entry) return Value::Error("bundled asset not found: " + Frame.Argument(0).AsString());
            auto Dest = FileModulePath::FromUtf8(Frame.Argument(1).AsString());
            auto Written = ExtractEntryToFile(*Entry, Dest);
            return Value::Number(static_cast<double>(Written));
        } catch (const std::exception& Err) {
            return Value::Error(Err.what());
        }
    });

    Module.Function("OpenExtractor",
                    {NativeValueType(Extractor.Key.Id), {{"path", T::String}, {"destPath", T::String}}},
                    [Index, Key = Extractor.Key](NativeCallFrame& Frame) -> Value {
        try {
            if (!Index) return Value::Error("not running inside a FeatherPack bundle");
            const auto* Entry = Index->Find(Frame.Argument(0).AsString());
            if (!Entry) return Value::Error("bundled asset not found: " + Frame.Argument(0).AsString());
            auto Dest = FileModulePath::FromUtf8(Frame.Argument(1).AsString());
            auto Wrapper = ExtractorWrapper{std::make_unique<StreamEntryExtractor>(*Entry, Dest)};
            return Key.In(Frame.Machine()).New(std::move(Wrapper));
        } catch (const std::exception& Err) {
            return Value::Error(Err.what());
        }
    });
}

} // namespace

void RuntimeAssetIndex::Add(const BundleViewEntry& Entry) {
    std::string Key = NormalizeAssetKey(Entry.Path);
    if (ByLowerPath.contains(Key)) return;
    ByLowerPath.emplace(std::move(Key), Assets.size());
    Assets.push_back(Entry);
}

const BundleViewEntry* RuntimeAssetIndex::Find(std::string_view Path) const {
    auto It = ByLowerPath.find(NormalizeAssetKey(Path));
    if (It == ByLowerPath.end()) return nullptr;
    return &Assets[It->second];
}

std::string RuntimeModuleDeclarationText() {
    static const std::string Cached = [] {
        NativeRegistry Reg(kRuntimeModuleGuid, "featherpack");
        PopulateRegistry(Reg, nullptr);
        return Reg.Declaration().Describe();
    }();
    return Cached;
}

Value BuildRuntimeModule(Vm& Machine, const RuntimeAssetIndex& Index) {
    NativeRegistry Reg(kRuntimeModuleGuid, "featherpack");
    PopulateRegistry(Reg, &Index);
    return Reg.Install(Machine);
}

} // namespace FeatherPack
