#include "lr/native/MetadataManager.h"
#include "lr/native/services/MetadataManagerService.public.h"
#include <atomic>
#include <ll/api/i18n/I18n.h>
#include <ll/api/utils/ErrorUtils.h>
#include <type_traits>
#include <utility>

namespace lr::native::inline service {

static_assert(MetadataManagerService<1>::ServiceId.name == "lr::native::MetadataManager");

template <>
struct MetadataManagerServiceV1<1>::Impl {
public:
    std::shared_ptr<Manager> mManager;

public:
    explicit Impl(std::shared_ptr<Manager> manager) : mManager(std::move(manager)) {}

    template <class F>
    auto invoke(F&& operation) const -> std::invoke_result_t<F, Manager&> try {
        if (!mManager) return ll::makeI18nStringError<"The SDK service has been invalidated">();
        return operation(*mManager);
    } catch (...) {
        return ll::makeExceptionError();
    }
};

template <>
MetadataManagerServiceV1<1>::MetadataManagerServiceV1(std::shared_ptr<Manager> manager)
: mImpl(std::make_unique<Impl>(std::move(manager))) {}

template <>
MetadataManagerServiceV1<1>::~MetadataManagerServiceV1() = default;

template <>
auto MetadataManagerServiceV1<1>::invalidate() -> void {
    mImpl->mManager = nullptr;
}

template <>
auto MetadataManagerServiceV1<1>::load(std::span<std::filesystem::path const> paths)
    -> ll::Expected<std::vector<PackageHandle>> {
    return mImpl->invoke([&](auto& manager) { return manager.load(paths); });
}

template <>
auto MetadataManagerServiceV1<1>::load(std::filesystem::path const& path) -> ll::Expected<PackageHandle> {
    return mImpl->invoke([&](auto& manager) { return manager.load(path); });
}

template <>
auto MetadataManagerServiceV1<1>::unload(std::string_view name) -> ll::Expected<> {
    return mImpl->invoke([&](auto& manager) { return manager.unload(name); });
}

template <>
auto MetadataManagerServiceV1<1>::unload(std::span<std::string const> names) -> ll::Expected<> {
    return mImpl->invoke([&](auto& manager) { return manager.unload(names); });
}

template <>
auto MetadataManagerServiceV1<1>::packages() const -> std::vector<PackageHandle> {
    if (auto manager = mImpl->mManager) return manager->packages();
    return {};
}

template <>
auto MetadataManagerServiceV1<1>::snapshot(
    std::span<std::string const>     roots,
    std::span<PackageHandle const>   overrides,
    std::span<ResolverBinding const> resolvers
) const -> ll::Expected<SnapshotHandle> {
    return mImpl->invoke([&](Manager& manager) -> ll::Expected<SnapshotHandle> {
        auto snapshot = manager.snapshot(roots, overrides, resolvers);
        if (!snapshot) return ll::forwardError(snapshot.error());
        return SnapshotHandle(std::make_shared<SnapshotService>(std::move(*snapshot)));
    });
}

template <>
auto MetadataManagerServiceV1<1>::snapshot(std::string_view root) const -> ll::Expected<SnapshotHandle> try {
    std::string roots[]{std::string(root)};
    return snapshot(roots);
} catch (...) {
    return ll::makeExceptionError();
}

template <>
auto MetadataManagerServiceV1<1>::find(std::string_view name) const -> std::vector<DeclarationRef> {
    if (auto manager = mImpl->mManager) return manager->find(name);
    return {};
}

template <>
auto MetadataManagerServiceV1<1>::find(SnapshotService const& snapshot, std::string_view name) const
    -> std::vector<DeclarationRef> {
    if (auto manager = mImpl->mManager) return manager->find(snapshot.packages(), name);
    return {};
}

template <>
auto MetadataManagerServiceV1<1>::members(std::string_view id) const -> std::vector<DeclarationRef> {
    if (auto manager = mImpl->mManager) return manager->members(id);
    return {};
}

template <>
auto MetadataManagerServiceV1<1>::derived(std::string_view id) const -> std::vector<DeclarationRef> {
    if (auto manager = mImpl->mManager) return manager->derived(id);
    return {};
}

template <>
auto MetadataManagerServiceV1<1>::type(std::string_view id) const -> ll::Expected<native_data::Type> {
    return mImpl->invoke([&](auto& manager) { return manager.type(id); });
}

template <>
auto MetadataManagerServiceV1<1>::syntax(std::string_view context, uint64 id) const
    -> ll::Expected<native_data::SyntaxNode> {
    return mImpl->invoke([&](auto& manager) { return manager.syntax(context, id); });
}

template <>
auto MetadataManagerServiceV1<1>::source(DeclarationRef const& reference) const -> ll::Expected<std::string> {
    return mImpl->invoke([&](auto& manager) { return manager.source(reference); });
}

template <>
auto MetadataManagerServiceV1<1>::registerResolver(
    std::string_view package,
    std::string_view id,
    AddressResolver  resolver
) -> ll::Expected<> {
    return mImpl->invoke([&](auto& manager) { return manager.registerResolver(package, id, std::move(resolver)); });
}

template <>
auto MetadataManagerServiceV1<1>::unregisterResolver(std::string_view package, std::string_view id) -> void {
    if (auto manager = mImpl->mManager) manager->unregisterResolver(package, id);
}

template <>
auto MetadataManagerServiceV1<1>::resolve(DeclarationRef const& reference) const -> ll::Expected<ResolvedSymbol> {
    return mImpl->invoke([&](auto& manager) { return manager.resolve(reference); });
}

template <>
auto MetadataManagerServiceV1<1>::openArchive(std::filesystem::path const& path) const -> ll::Expected<PackageHandle> {
    return mImpl->invoke([&](auto& manager) { return manager.openArchive(path); });
}

template <>
auto MetadataManagerServiceV1<1>::registerResolvers(std::span<ResolverBinding const> bindings)
    -> ll::Expected<std::shared_ptr<void>> {
    return mImpl->invoke([&](auto& manager) { return manager.registerResolvers(bindings); });
}

template class MetadataManagerServiceV1<1>;

} // namespace lr::native::inline service
