#pragma once
#include "lr/native/Resolver.public.h"

namespace lr::native {
struct MetadataRegistry;
struct ResolverTable;

class MetadataSnapshot {
private:
    std::vector<std::shared_ptr<Package const>> mPackages;
    std::vector<std::shared_ptr<Package const>> mRoots;
    std::weak_ptr<MetadataRegistry>             mRegistry;
    std::shared_ptr<ResolverTable const>        mPrivateResolvers;
    friend class MetadataManager;

    template <class T, class Key>
    ll::Expected<T>
    lookup(std::string_view package, Key id, ll::Expected<std::optional<T>> (Package::*query)(Key) const) const;

public:
    MetadataSnapshot()                                   = default;
    MetadataSnapshot(MetadataSnapshot const&)            = delete;
    MetadataSnapshot& operator=(MetadataSnapshot const&) = delete;

    [[nodiscard]] std::span<std::shared_ptr<Package const> const> packages() const;
    [[nodiscard]] std::span<std::shared_ptr<Package const> const> roots() const;
    [[nodiscard]] bool                                            hasPrivateResolvers() const;
    [[nodiscard]] ll::Expected<std::optional<DeclarationRef>>     findSymbol(std::string_view mangled) const;
    [[nodiscard]] ll::Expected<ResolvedSymbol>                    resolve(DeclarationRef const& reference) const;
    [[nodiscard]] ll::Expected<native_data::Type>       type(std::string_view package, std::string_view id) const;
    [[nodiscard]] ll::Expected<native_data::SyntaxNode> syntax(std::string_view package, uint64 id) const;
};
} // namespace lr::native
