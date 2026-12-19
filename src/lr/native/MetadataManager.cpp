#include "lr/native/MetadataManager.h"
#include "lr/native/MetadataRegistry.h"
#include <ll/api/i18n/I18n.h>
#include <ll/api/utils/ErrorUtils.h>

namespace lr::native {

MetadataManager::MetadataManager() : mImpl(std::make_shared<MetadataRegistry>()) {}

MetadataManager::~MetadataManager() {
    decltype(mImpl->mResolvers) retired;
    decltype(mImpl->mPackages)  packages;
    {
        std::lock_guard lock(mImpl->mMutex);
        mImpl->mActive = false;
        retired.mPackages.swap(mImpl->mResolvers.mPackages);
        packages.swap(mImpl->mPackages);
    }
}

ll::Expected<> MetadataManager::unload(std::string_view name) try {
    std::string names[]{std::string(name)};
    return unload(std::span<std::string const>(names));
} catch (...) {
    return ll::makeExceptionError();
}

ll::Expected<> MetadataManager::unload(std::span<std::string const> names) try {
    // Resolver captures can call back into the manager when destroyed.
    // Release them after the lock, including on exception paths.
    std::vector<ResolverTable::Bindings>        retired;
    std::vector<std::shared_ptr<Package const>> packages;
    std::lock_guard                             lock(mImpl->mMutex);
    if (!mImpl->mActive) return ll::makeI18nStringError<"The SDK service has been invalidated">();
    ll::SmallDenseSet<std::string> removing(names.begin(), names.end());
    if (removing.empty()) return {};
    for (auto& name : removing)
        if (!mImpl->mPackages.contains(name))
            return ll::makeI18nStringError<"The SDK package does not exist: {name}">(fmt::arg("name", name));
    for (auto& [name, package] : mImpl->mPackages) {
        if (removing.contains(name)) continue;
        for (auto& dependency : package->manifest().mDependencies)
            if (removing.contains(dependency.mName))
                return ll::makeI18nStringError<"The SDK package {name} is required by {dependent}">(
                    fmt::arg("name", dependency.mName),
                    fmt::arg("dependent", name)
                );
    }
    retired.reserve(removing.size());
    packages.reserve(removing.size());
    for (auto& name : removing) {
        auto  package  = mImpl->mPackages.find(name);
        auto& bindings = mImpl->mResolvers.mPackages;
        if (auto found = bindings.find(package->second.get()); found != bindings.end()) {
            retired.push_back(std::move(found->second));
            bindings.erase(found);
        }
        packages.push_back(std::move(package->second));
        mImpl->mPackages.erase(package);
    }
    return {};
} catch (...) {
    return ll::makeExceptionError();
}

std::vector<std::shared_ptr<Package const>> MetadataManager::packages() const {
    std::lock_guard                             lock(mImpl->mMutex);
    std::vector<std::shared_ptr<Package const>> result;
    result.reserve(mImpl->mPackages.size());
    for (auto& [_, package] : mImpl->mPackages) result.push_back(package);
    return result;
}

std::vector<DeclarationRef> MetadataManager::collectReferences(
    std::span<std::shared_ptr<Package const> const> packages,
    std::string_view                                key,
    std::vector<uint32> (Package::*lookup)(std::string_view) const
) {
    std::vector<DeclarationRef> result;
    for (auto& package : packages)
        for (auto index : ((*package).*lookup)(key)) result.push_back({package, index});
    return result;
}

std::vector<DeclarationRef> MetadataManager::find(std::string_view name) const {
    return collectReferences(packages(), name, &Package::find);
}

std::vector<DeclarationRef>
MetadataManager::find(std::span<std::shared_ptr<Package const> const> packages, std::string_view name) const {
    return collectReferences(packages, name, &Package::find);
}

std::vector<DeclarationRef> MetadataManager::members(std::string_view id) const {
    return collectReferences(packages(), id, &Package::members);
}

std::vector<DeclarationRef> MetadataManager::derived(std::string_view id) const {
    return collectReferences(packages(), id, &Package::derived);
}

ll::Expected<native_data::Type> MetadataManager::type(std::string_view id) const {
    std::optional<native_data::Type> result;
    std::string                      context;
    for (auto& package : packages()) {
        auto types = package->lookupType(id);
        if (!types) return ll::forwardError(types.error());
        if (*types) {
            auto scope = package->manifest().mContext;
            if (scope.empty()) scope = package->identity();
            if (result && scope != context)
                return ll::makeI18nStringError<"The SDK type is ambiguous; query a package snapshot: {id}">(
                    fmt::arg("id", id)
                );
            context = std::move(scope);
            result  = std::move(**types);
        }
    }
    if (result) return std::move(*result);
    return ll::makeI18nStringError<"The SDK type does not exist: {id}">(fmt::arg("id", id));
}

ll::Expected<native_data::SyntaxNode> MetadataManager::syntax(std::string_view context, uint64 id) const {
    if (context.empty()) return ll::makeI18nStringError<"A syntax query requires an explicit SDK context">();
    for (auto& package : packages()) {
        if (package->manifest().mContext != context) continue;
        auto syntax = package->lookupSyntax(id);
        if (!syntax) return ll::forwardError(syntax.error());
        if (*syntax) return std::move(**syntax);
    }
    return ll::makeI18nStringError<"The SDK syntax node does not exist: {id}">(fmt::arg("id", id));
}

ll::Expected<std::string> MetadataManager::source(DeclarationRef const& reference) const {
    {
        std::lock_guard lock(mImpl->mMutex);
        if (!mImpl->mActive) return ll::makeI18nStringError<"The SDK service has been invalidated">();
    }
    if (!reference.mPackage || reference.mIndex >= reference.mPackage->declarationCount())
        return ll::makeI18nStringError<"The SDK declaration reference is invalid">();
    auto header = reference.mPackage->headerForDeclaration(reference.mIndex);
    if (!header) return ll::makeI18nStringError<"The SDK source does not exist">();
    auto bytes = reference.mPackage->read(header->mSource.mEntry);
    if (!bytes) return ll::forwardError(bytes.error());
    return std::string(reinterpret_cast<char const*>(bytes->data()), bytes->size());
}

} // namespace lr::native
