#include "lr/native/MetadataSnapshot.h"
#include "lr/native/PreparedContext.public.h"
#include "lr/native/services/MetadataSnapshotService.public.h"
#include <utility>

namespace lr::native::inline service {

static_assert(MetadataSnapshotService<1>::ServiceId.name == "lr::native::MetadataSnapshot");

template <>
MetadataSnapshotServiceV1<1>::MetadataSnapshotServiceV1(std::unique_ptr<Snapshot const> snapshot)
: mSnapshot(std::move(snapshot)) {}

template <>
MetadataSnapshotServiceV1<1>::~MetadataSnapshotServiceV1() = default;

template <>
auto MetadataSnapshotServiceV1<1>::packages() const -> std::span<std::shared_ptr<Package const> const> {
    return mSnapshot->packages();
}

template <>
auto MetadataSnapshotServiceV1<1>::roots() const -> std::span<std::shared_ptr<Package const> const> {
    return mSnapshot->roots();
}

template <>
auto MetadataSnapshotServiceV1<1>::findSymbol(std::string_view mangled) const
    -> ll::Expected<std::optional<DeclarationRef>> {
    return mSnapshot->findSymbol(mangled);
}

template <>
auto MetadataSnapshotServiceV1<1>::resolve(DeclarationRef const& reference) const -> ll::Expected<ResolvedSymbol> {
    return mSnapshot->resolve(reference);
}

template <>
auto MetadataSnapshotServiceV1<1>::type(std::string_view package, std::string_view id) const
    -> ll::Expected<native_data::Type> {
    return mSnapshot->type(package, id);
}

template <>
auto MetadataSnapshotServiceV1<1>::syntax(std::string_view package, uint64 id) const
    -> ll::Expected<native_data::SyntaxNode> {
    return mSnapshot->syntax(package, id);
}

template <>
auto MetadataSnapshotServiceV1<1>::prepare(
    std::filesystem::path const& cache,
    bool                         includeAst,
    bool                         materializeSources
) const -> ll::Expected<std::shared_ptr<PreparedContext const>> {
    // Private bindings are tied to a particular snapshot, even for identical archives.
    bool const shareAst = includeAst && !materializeSources && !mSnapshot->hasPrivateResolvers();
    return PreparedContext::create(
        std::static_pointer_cast<MetadataSnapshotServiceV1<1> const>(shared_from_this()),
        cache,
        includeAst,
        materializeSources,
        shareAst
    );
}

template class MetadataSnapshotServiceV1<1>;

} // namespace lr::native::inline service
