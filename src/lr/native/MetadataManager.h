#pragma once
#include "lr/native/MetadataSnapshot.h"

namespace lr::native {
struct MetadataRegistry;

class MetadataManager {
private:
    std::shared_ptr<MetadataRegistry> mImpl;

    static std::vector<DeclarationRef> collectReferences(
        std::span<std::shared_ptr<Package const> const> packages,
        std::string_view                                key,
        std::vector<uint32> (Package::*lookup)(std::string_view) const
    );

public:
    MetadataManager();
    ~MetadataManager();
    MetadataManager(MetadataManager const&)            = delete;
    MetadataManager& operator=(MetadataManager const&) = delete;

    [[nodiscard]] ll::Expected<std::vector<std::shared_ptr<Package const>>>
                                                               load(std::span<std::filesystem::path const> paths);
    [[nodiscard]] ll::Expected<std::shared_ptr<Package const>> load(std::filesystem::path const& path);
    [[nodiscard]] ll::Expected<>                               unload(std::string_view name);
    [[nodiscard]] ll::Expected<>                               unload(std::span<std::string const> names);
    [[nodiscard]] std::vector<std::shared_ptr<Package const>>  packages() const;
    [[nodiscard]] ll::Expected<std::unique_ptr<MetadataSnapshot const>> snapshot(
        std::span<std::string const>                    roots,
        std::span<std::shared_ptr<Package const> const> overrides,
        std::span<ResolverBinding const>                resolvers = {}
    ) const;
    [[nodiscard]] std::vector<DeclarationRef> find(std::string_view name) const;
    [[nodiscard]] std::vector<DeclarationRef>
    find(std::span<std::shared_ptr<Package const> const> packages, std::string_view name) const;
    [[nodiscard]] std::vector<DeclarationRef>           members(std::string_view declarationId) const;
    [[nodiscard]] std::vector<DeclarationRef>           derived(std::string_view declarationId) const;
    [[nodiscard]] ll::Expected<native_data::Type>       type(std::string_view id) const;
    [[nodiscard]] ll::Expected<native_data::SyntaxNode> syntax(std::string_view context, uint64 id) const;
    [[nodiscard]] ll::Expected<std::string>             source(DeclarationRef const& reference) const;
    [[nodiscard]] ll::Expected<>
         registerResolver(std::string_view package, std::string_view declarationId, AddressResolver resolver);
    void unregisterResolver(std::string_view package, std::string_view declarationId);
    [[nodiscard]] ll::Expected<ResolvedSymbol>                 resolve(DeclarationRef const& reference) const;
    [[nodiscard]] ll::Expected<std::shared_ptr<Package const>> openArchive(std::filesystem::path const& path) const;
    [[nodiscard]] ll::Expected<std::shared_ptr<void>> registerResolvers(std::span<ResolverBinding const> bindings);
};
} // namespace lr::native
