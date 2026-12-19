#pragma once
#include "lr/native_data/Reader.public.h"
#include <functional>

namespace lr::native_data {

struct ArchiveSet {
public:
    using Lookup = std::function<Result<CatalogReader const*>(std::string const&)>;

    std::vector<std::shared_ptr<CatalogReader>> mPackages;
    std::vector<std::shared_ptr<CatalogReader>> mRoots;

public:
    // The caller retains ownership of the readers returned by the lookup.
    static Result<std::vector<CatalogReader const*>> resolve(std::span<std::string const> roots, Lookup const& lookup);
    static Result<ArchiveSet>                        open(
        std::filesystem::path const&           directory,
        std::vector<std::string>               roots,
        std::span<std::filesystem::path const> overrides = {}
    );
    Result<std::shared_ptr<Type const>> type(CatalogReader const& source, std::string_view id) const;
};

} // namespace lr::native_data
