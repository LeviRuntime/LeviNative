#pragma once
#include "lr/native_data/Metadata.public.h"
#include "lr/native_data/Preprocessing.public.h"
#include <filesystem>
#include <functional>
#include <ll/api/Expected.h>
#include <ll/api/base/StdInt.h>
#include <memory>
#include <string_view>

namespace lr::native_data {
class Archive;
class CatalogReader;
} // namespace lr::native_data

namespace lr::native {
// All views borrow the package. Indices address Package::declaration(index), including
// nested declarations. Direct include edges and their completeness live on mSource.
struct HeaderView {
    native_data::Source const& mSource;
    std::string_view           mIncludePath;
    std::span<uint32 const>    mDeclarations;
    std::span<uint32 const>    mTypeDefinitions;
    std::span<uint32 const>    mMacros;
};

class Package {
private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;
    explicit Package(std::unique_ptr<Impl> impl);
    friend class PackageLoader;
    friend class MetadataSnapshot;
    friend class PreparedContext;
    friend class MetadataManager;

    static ll::Expected<std::shared_ptr<Package const>>
                                      open(native_data::Archive archive, std::filesystem::path const& file);
    native_data::CatalogReader const& reader() const;
    ll::Expected<std::optional<native_data::Type>>       lookupType(std::string_view id) const;
    ll::Expected<std::optional<native_data::SyntaxNode>> lookupSyntax(uint64 id) const;

public:
    virtual ~Package();
    Package(Package const&)            = delete;
    Package& operator=(Package const&) = delete;
    Package(Package&&)                 = delete;
    Package& operator=(Package&&)      = delete;

    // The returned shared pointer aliases and pins just the containing page. Explicit declarations()
    // enumerates (and pins) the entire graph for the package lifetime.
    [[nodiscard]] virtual size_t                                           declarationCount() const;
    [[nodiscard]] virtual size_t                                           residentDeclarationCount() const;
    [[nodiscard]] virtual std::shared_ptr<native_data::Declaration const>  declaration(size_t index) const;
    [[nodiscard]] virtual native_data::Manifest const&                     manifest() const;
    [[nodiscard]] virtual std::string const&                               identity() const;
    [[nodiscard]] virtual std::span<native_data::Declaration const* const> declarations() const;
    // Resolved against this package, including private snapshot overrides.
    [[nodiscard]] virtual std::span<std::filesystem::path const> staticLibraries() const;
    // Original paths and include spellings use Windows path semantics and the manifest search order.
    [[nodiscard]] virtual std::optional<HeaderView> header(std::string_view path) const;
    [[nodiscard]] virtual std::optional<HeaderView> headerForDeclaration(size_t index) const;
    [[nodiscard]] virtual std::vector<uint32>       find(std::string_view nameOrId) const;
    // Like find(), excluding implicit declarations and forwards superseded by a
    // definition with the same name and canonical ID in this package.
    [[nodiscard]] virtual std::vector<uint32> findImportCandidates(std::string_view name) const;
    // Qualified name, declaration ID, canonical ID, or package-local declared type ID.
    [[nodiscard]] virtual std::vector<uint32> findTypeDefinitions(std::string_view key) const;
    [[nodiscard]] virtual std::shared_ptr<native_data::Declaration const> declarationById(std::string_view id) const;
    [[nodiscard]] virtual std::vector<uint32>                             members(std::string_view id) const;
    [[nodiscard]] virtual std::vector<uint32>                             derived(std::string_view id) const;
    [[nodiscard]] virtual std::optional<uint32>                           findSymbol(std::string_view mangled) const;
    // Render one token-backed SDK or compiler resource into an in-memory header.
    [[nodiscard]] virtual ll::Expected<std::string> renderHeader(std::string_view entry) const;
    // Lexical directives are stored separately for headers without AST or source payloads.
    [[nodiscard]] virtual ll::Expected<native_data::DirectiveList>         directives(std::string_view path) const;
    [[nodiscard]] virtual ll::Expected<native_data::Bytes>                 read(std::string_view section) const;
    [[nodiscard]] virtual ll::Expected<uint64>                             sectionSize(std::string_view section) const;
    [[nodiscard]] virtual ll::Expected<std::span<native_data::Type const>> types() const;
    [[nodiscard]] virtual ll::Expected<std::reference_wrapper<std::deque<native_data::SyntaxNode> const>>
    syntax() const;
};

struct DeclarationRef {
public:
    std::shared_ptr<Package const>                  mPackage;
    size_t                                          mIndex;
    std::shared_ptr<native_data::Declaration const> mHandle = mPackage ? mPackage->declaration(mIndex) : nullptr;

public:
    [[nodiscard]] native_data::Declaration const& declaration() const { return *mHandle; }
};
} // namespace lr::native
