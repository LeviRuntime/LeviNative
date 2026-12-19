#pragma once
#include "lr/native_data/Catalog.public.h"

namespace lr::native_data {

enum class Lookup { Name, Import, Member, TypeDefinition, Derived, Symbol };

// The reader owns its archive. Handles pin only the pages they reference;
// unrelated reads, eviction and destruction of the reader cannot invalidate them.
class CatalogReader {
private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;

public:
    CatalogReader(Archive archive, MetadataIndex index);
    ~CatalogReader();
    CatalogReader(CatalogReader const&)            = delete;
    CatalogReader& operator=(CatalogReader const&) = delete;

    static Result<std::shared_ptr<CatalogReader>> open(std::filesystem::path const& path);
    Archive const&                                archive() const;
    MetadataIndex const&                          index() const;
    Manifest const&                               manifest() const;
    size_t                                        residentDeclarationCount() const;
    bool                                          importCandidate(size_t ordinal) const;
    std::string_view                              sourcePath(size_t ordinal) const;
    Result<std::shared_ptr<Declaration const>>    declaration(size_t ordinal) const;
    Result<std::span<Declaration const* const>>   declarations() const;
    Result<std::vector<uint32_t>>                 find(Lookup lookup, std::string_view key) const;
    Result<std::shared_ptr<Type const>>           type(std::string_view id) const;
    Result<std::span<Type const>>                 types() const;
    void                                          setTypePageLimit(size_t pages);
};

} // namespace lr::native_data
