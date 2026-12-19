#pragma once
#include "lr/native/Resolver.public.h"
#include <ll/api/service/Service.h>

namespace lr::native {
class MetadataSnapshot;
class PreparedContext;

inline namespace service {
// Created by the manager for a single dependency closure, never registered globally.
template <size_t Version>
    requires(Version == 1)
class MetadataSnapshotServiceV1 : public ll::service::ServiceImpl<MetadataSnapshot, Version> {
public:
    using Snapshot = MetadataSnapshot;

private:
    std::unique_ptr<Snapshot const> mSnapshot;

public:
    explicit MetadataSnapshotServiceV1(std::unique_ptr<Snapshot const> snapshot);
    ~MetadataSnapshotServiceV1() override;

    [[nodiscard]] virtual std::span<std::shared_ptr<Package const> const> packages() const;
    [[nodiscard]] virtual std::span<std::shared_ptr<Package const> const> roots() const;
    [[nodiscard]] virtual ll::Expected<std::optional<DeclarationRef>>     findSymbol(std::string_view mangled) const;
    [[nodiscard]] virtual ll::Expected<ResolvedSymbol>    resolve(DeclarationRef const& reference) const;
    [[nodiscard]] virtual ll::Expected<native_data::Type> type(std::string_view package, std::string_view id) const;
    [[nodiscard]] virtual ll::Expected<native_data::SyntaxNode> syntax(std::string_view package, uint64 id) const;
    // A lazy compiler VFS can serve archived sources without expanding them on disk.
    [[nodiscard]] virtual ll::Expected<std::shared_ptr<PreparedContext const>>
    prepare(std::filesystem::path const& cache, bool includeAst = true, bool materializeSources = true) const;
};

template <size_t Version>
struct MetadataSnapshotServiceSelector;

template <>
struct MetadataSnapshotServiceSelector<1> {
    using type = MetadataSnapshotServiceV1<1>;
};

template <size_t Version>
using MetadataSnapshotService       = typename MetadataSnapshotServiceSelector<Version>::type;
using MetadataSnapshotServiceLatest = MetadataSnapshotService<1>;
} // namespace service
} // namespace lr::native
