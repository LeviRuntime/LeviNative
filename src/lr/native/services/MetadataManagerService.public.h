#pragma once
#include "lr/native/PreparedContext.public.h"
#include "lr/native/services/MetadataSnapshotService.public.h"
#include <ll/api/service/Service.h>

namespace lr::native {
class MetadataManager;

inline namespace service {
template <size_t Version>
    requires(Version == 1)
class MetadataManagerServiceV1 : public ll::service::ServiceImpl<MetadataManager, Version> {
public:
    using Manager         = MetadataManager;
    using SnapshotService = MetadataSnapshotService<Version>;
    using SnapshotHandle  = std::shared_ptr<SnapshotService const>;
    using PackageHandle   = std::shared_ptr<Package const>;

private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;

public:
    explicit MetadataManagerServiceV1(std::shared_ptr<Manager> manager);
    ~MetadataManagerServiceV1() override;
    void invalidate() override;

    // Atomically load dependency closures. Results retain input order, including repeated paths.
    [[nodiscard]] virtual ll::Expected<std::vector<PackageHandle>> load(std::span<std::filesystem::path const> paths);
    [[nodiscard]] virtual ll::Expected<PackageHandle>              load(std::filesystem::path const& path);
    [[nodiscard]] virtual ll::Expected<>                           unload(std::string_view name);
    [[nodiscard]] virtual ll::Expected<>                           unload(std::span<std::string const> names);
    [[nodiscard]] virtual std::vector<PackageHandle>               packages() const;
    [[nodiscard]] virtual ll::Expected<SnapshotHandle>             snapshot(std::string_view root) const;
    // Create a private package view. Overrides replace same-named global packages
    // only in this snapshot; they are never registered in the manager.
    [[nodiscard]] virtual ll::Expected<SnapshotHandle> snapshot(
        std::span<std::string const>     roots,
        std::span<PackageHandle const>   overrides = {},
        std::span<ResolverBinding const> resolvers = {}
    ) const;
    [[nodiscard]] virtual std::vector<DeclarationRef> find(std::string_view name) const;
    [[nodiscard]] virtual std::vector<DeclarationRef>
    find(SnapshotService const& snapshot, std::string_view name) const;
    [[nodiscard]] virtual std::vector<DeclarationRef>           members(std::string_view declarationId) const;
    [[nodiscard]] virtual std::vector<DeclarationRef>           derived(std::string_view declarationId) const;
    [[nodiscard]] virtual ll::Expected<native_data::Type>       type(std::string_view id) const;
    [[nodiscard]] virtual ll::Expected<native_data::SyntaxNode> syntax(std::string_view context, uint64 id) const;
    [[nodiscard]] virtual ll::Expected<std::string>             source(DeclarationRef const& reference) const;
    [[nodiscard]] virtual ll::Expected<>
    registerResolver(std::string_view package, std::string_view declarationId, AddressResolver resolver);

    virtual void unregisterResolver(std::string_view package, std::string_view declarationId);
    [[nodiscard]] virtual ll::Expected<ResolvedSymbol> resolve(DeclarationRef const& reference) const;
    // Read an archive without registering an SDK or resolving its dependencies.
    [[nodiscard]] virtual ll::Expected<PackageHandle> openArchive(std::filesystem::path const& path) const;
    // All-or-nothing registration for loaded packages. Releasing the last lease
    // removes only this registration, never a subsequent provider of the same name.
    [[nodiscard]] virtual ll::Expected<std::shared_ptr<void>>
    registerResolvers(std::span<ResolverBinding const> bindings);
};

template <size_t Version>
struct MetadataManagerServiceSelector;

template <>
struct MetadataManagerServiceSelector<1> {
    using type = MetadataManagerServiceV1<1>;
};

template <size_t Version>
using MetadataManagerService       = typename MetadataManagerServiceSelector<Version>::type;
using MetadataManagerServiceLatest = MetadataManagerService<1>;

} // namespace service
} // namespace lr::native
