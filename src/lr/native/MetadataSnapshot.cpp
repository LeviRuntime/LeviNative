#include "lr/native/MetadataSnapshot.h"
#include "lr/native/MetadataManager.h"
#include "lr/native/MetadataRegistry.h"
#include "lr/native_data/ArchiveSet.public.h"
#include <algorithm>
#include <ll/api/i18n/I18n.h>
#include <ll/api/utils/ErrorUtils.h>
#include <type_traits>

namespace lr::native {

ll::Expected<std::unique_ptr<MetadataSnapshot const>> MetadataManager::snapshot(
    std::span<std::string const>                    roots,
    std::span<std::shared_ptr<Package const> const> overrides,
    std::span<ResolverBinding const>                resolvers
) const try {
    decltype(mImpl->mPackages) packagesByName;
    {
        std::lock_guard lock(mImpl->mMutex);
        if (!mImpl->mActive) return ll::makeI18nStringError<"The SDK service has been invalidated">();
        packagesByName = mImpl->mPackages;
    }
    if (roots.empty() && overrides.empty()) return ll::makeI18nStringError<"Cannot create an empty SDK snapshot">();
    ll::SmallDenseSet<std::string> overrideNames;
    for (auto& package : overrides) {
        if (!package) return ll::makeI18nStringError<"A module package override is empty">();
        auto& name = package->manifest().mName;
        if (!native_data::Manifest::validName(name))
            return ll::makeI18nStringError<"The module package name is invalid">();
        if (auto global = packagesByName.find(name);
            global != packagesByName.end()
            && (global->second->manifest().mTarget != package->manifest().mTarget
                || global->second->manifest().mCompiler != package->manifest().mCompiler))
            return ll::makeI18nStringError<"The module package compiler or target does not match: {name}">(
                fmt::arg("name", name)
            );
        if (!overrideNames.insert(name).second)
            return ll::makeI18nStringError<"A module package is overridden more than once: {name}">(
                fmt::arg("name", name)
            );
        packagesByName[name] = package;
    }
    std::vector<std::string> defaultRoots;
    if (roots.empty()) {
        defaultRoots.reserve(overrides.size());
        for (auto& package : overrides) defaultRoots.push_back(package->manifest().mName);
        roots = defaultRoots;
    }

    auto lookup = [&](std::string const& name) -> native_data::Result<native_data::CatalogReader const*> {
        auto found = packagesByName.find(name);
        if (found == packagesByName.end()) return std::unexpected("The SDK package does not exist: " + name);
        return &found->second->reader();
    };
    auto ordered = native_data::ArchiveSet::resolve(roots, lookup);
    if (!ordered)
        return ll::makeI18nStringError<"Cannot build SDK snapshot: {reason}">(fmt::arg("reason", ordered.error()));
    auto result       = std::make_unique<MetadataSnapshot>();
    result->mRegistry = mImpl;
    auto local        = overrides.empty() ? nullptr : std::make_shared<ResolverTable>();
    result->mPackages.reserve(ordered->size());
    result->mRoots.reserve(roots.size());
    for (auto reader : *ordered) {
        auto& name    = reader->manifest().mName;
        auto& package = packagesByName.at(name);
        if (overrideNames.contains(name)) local->mPackages.try_emplace(package.get());
        result->mPackages.push_back(package);
    }
    for (auto& name : roots) result->mRoots.push_back(packagesByName.at(name));
    for (auto& [package, id, resolver] : resolvers) {
        if (!local || !package || !local->mPackages.contains(package.get()))
            return ll::makeI18nStringError<"The resolver does not belong to an active private SDK package">();
        if (!resolver || id.empty() || !package->declarationById(id))
            return ll::makeI18nStringError<"Invalid private SDK resolver for {id}">(fmt::arg("id", id));
        auto& bindings = local->mPackages.at(package.get());
        if (!bindings.try_emplace(id, std::make_shared<AddressResolver const>(resolver)).second)
            return ll::makeI18nStringError<"Duplicate private SDK resolver for {id}">(fmt::arg("id", id));
    }
    result->mPrivateResolvers = std::move(local);
    return std::unique_ptr<MetadataSnapshot const>(std::move(result));
} catch (...) {
    return ll::makeExceptionError();
}

std::span<std::shared_ptr<Package const> const> MetadataSnapshot::packages() const { return mPackages; }
std::span<std::shared_ptr<Package const> const> MetadataSnapshot::roots() const { return mRoots; }
bool MetadataSnapshot::hasPrivateResolvers() const { return bool(mPrivateResolvers); }

template <class T, class Key>
ll::Expected<T> MetadataSnapshot::lookup(
    std::string_view package,
    Key              id,
    ll::Expected<std::optional<T>> (Package::*query)(Key) const
) const {
    auto scope = std::ranges::find_if(mPackages, [&](auto& value) { return value->manifest().mName == package; });
    if (scope == mPackages.end())
        return ll::makeI18nStringError<"The SDK package is outside this snapshot: {name}">(fmt::arg("name", package));
    auto& context = (*scope)->manifest().mContext;
    for (auto& current : mPackages) {
        if (current != *scope && (context.empty() || current->manifest().mContext != context)) continue;
        auto value = ((*current).*query)(id);
        if (!value) return ll::forwardError(value.error());
        if (*value) return std::move(**value);
    }
    if constexpr (std::is_same_v<T, native_data::Type>)
        return ll::makeI18nStringError<"The SDK type does not exist in this context: {id}">(fmt::arg("id", id));
    else return ll::makeI18nStringError<"The SDK syntax node does not exist in this context: {id}">(fmt::arg("id", id));
}

ll::Expected<native_data::Type> MetadataSnapshot::type(std::string_view package, std::string_view id) const {
    return lookup(package, id, &Package::lookupType);
}

ll::Expected<native_data::SyntaxNode> MetadataSnapshot::syntax(std::string_view package, uint64 id) const {
    return lookup(package, id, &Package::lookupSyntax);
}

ll::Expected<std::optional<DeclarationRef>> MetadataSnapshot::findSymbol(std::string_view mangled) const try {
    std::vector<DeclarationRef> candidates;
    for (auto& package : mPackages) {
        if (auto index = package->findSymbol(mangled)) candidates.push_back({package, *index});
    }
    if (candidates.empty()) return std::optional<DeclarationRef>{};
    if (candidates.size() == 1) return std::optional{std::move(candidates.front())};

    // Inspect registrations consistently without running callbacks or decoding
    // archive pages under the registry mutex. A bare redeclaration is not an owner.
    auto                         registry = mRegistry.lock();
    std::unique_lock<std::mutex> lock;
    if (registry) lock = std::unique_lock(registry->mMutex);
    auto bound = [&](DeclarationRef const& ref) {
        auto& package = ref.mPackage;
        auto& id      = ref.declaration().mId;
        if (mPrivateResolvers) {
            auto it = mPrivateResolvers->mPackages.find(package.get());
            if (it != mPrivateResolvers->mPackages.end()) return it->second.contains(id);
        }
        if (!registry) return false;
        auto it = registry->mResolvers.mPackages.find(package.get());
        return it != registry->mResolvers.mPackages.end() && it->second.contains(id);
    };
    DeclarationRef const* owner{};
    DeclarationRef const* runtime{};
    for (auto& ref : candidates) {
        auto&      libraries = ref.mPackage->manifest().mRuntimeLibraries;
        bool const resolved  = bound(ref);
        auto       conflict  = resolved ? owner : nullptr;
        if (!libraries.empty() && runtime && runtime->mPackage->manifest().mRuntimeLibraries != libraries)
            conflict = runtime;
        if (conflict)
            return ll::makeI18nStringError<"Ambiguous native symbol {symbol} in {first} and {second}">(
                fmt::arg("symbol", mangled),
                fmt::arg("first", conflict->mPackage->manifest().mName),
                fmt::arg("second", ref.mPackage->manifest().mName)
            );
        if (resolved) owner = &ref;
        if (!libraries.empty()) runtime = &ref;
    }
    return std::optional{owner ? *owner : runtime ? *runtime : candidates.front()};
} catch (...) {
    return ll::makeExceptionError();
}

ll::Expected<ResolvedSymbol> MetadataSnapshot::resolve(DeclarationRef const& reference) const {
    if (!std::ranges::contains(mPackages, reference.mPackage))
        return ll::makeI18nStringError<"The native declaration is outside this SDK snapshot">();
    auto registry = mRegistry.lock();
    if (!registry) return ll::makeI18nStringError<"The SDK service has been invalidated">();
    return registry->resolve(reference, mPrivateResolvers.get());
}

} // namespace lr::native
