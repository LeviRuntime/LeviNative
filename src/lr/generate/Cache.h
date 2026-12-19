#pragma once
#include "lr/generate/Project.h"

namespace lr::native::generate {

class GenerationCache final : public native_data::SymbolCache {
private:
    struct Impl;
    std::unique_ptr<Impl>           mImpl;
    native_data::CompressionOptions mCompression;

    static std::string digest(std::span<std::byte const> bytes);

public:
    GenerationCache(
        Project const&                  options,
        fs::path const&                 input,
        std::vector<std::string> const& arguments,
        std::vector<Package> const&     dependencies
    );
    ~GenerationCache() override;

    [[nodiscard]] bool hit() const;
    GenerationCache*   active() { return mImpl ? this : nullptr; }
    std::string        findSymbol(std::string const& key) override;
    void               recordSymbol(std::string key, std::string const& symbol) override;

    static native_data::Result<std::string> fileHash(fs::path const& path);

    std::string captureInputs(Compilation const& compilation, bool bundle);
    void        publish(fs::path const& output, std::span<native_data::Entry const> entries);
    void        finish();
};

} // namespace lr::native::generate
