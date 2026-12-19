#pragma once
#include "lr/generate/Project.h"
#include <parallel_hashmap/phmap.h>

namespace lr::native::generate {

// Optional archive section: context consumers do not need the full index.
struct Summary {
public:
    uint32_t              mSchema{};
    native_data::Manifest mManifest;
    size_t                mDeclarations{};
    size_t                mTypes{};
    size_t                mSyntax{};

public:
    static Summary     read(native_data::Archive const& archive);
    native_data::Entry write() const;
};

class SourceIndex {
private:
    struct Location {
        native_data::Manifest* mManifest;
        uint32_t               mIndex;
        size_t                 mPartition;
    };
    phmap::flat_hash_map<std::string, Location> mSources;

public:
    SourceIndex(Context const& dependencies, size_t sourceCount);
    std::string
    add(native_data::Manifest& manifest, SourceFile const& file, std::string relative, size_t partition = 0);
    std::optional<size_t> owner(std::string_view file) const;
    // Record the include and return a dependency only when it crosses two output partitions.
    std::optional<std::pair<size_t, size_t>> resolve(std::string_view from, std::string_view to) const;
};

// Temporary files outlive archive publication, including the incremental-cache check.
class EncodedMetadata {
private:
    std::vector<fs::path> mFiles;

public:
    EncodedMetadata()                                  = default;
    EncodedMetadata(EncodedMetadata const&)            = delete;
    EncodedMetadata& operator=(EncodedMetadata const&) = delete;
    ~EncodedMetadata();

    Summary
    append(fs::path const& prefix, native_data::Metadata const& metadata, std::vector<native_data::Entry>& entries);
    static native_data::Entry sourceStubs();
};

} // namespace lr::native::generate
