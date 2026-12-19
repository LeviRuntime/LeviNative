#include "lr/native/MetadataManager.h"
#include "lr/native/MetadataRegistry.h"
#include "lr/native/Resolver.public.h"
#include <Windows.h>
#include <ll/api/i18n/I18n.h>
#include <ll/api/memory/Symbol.h>
#include <ll/api/utils/ErrorUtils.h>

namespace lr::native {

ResolverTable::Callback ResolverTable::remove(
    Package const*                              package,
    std::string const&                          id,
    std::weak_ptr<AddressResolver const> const* expected
) {
    auto owner = mPackages.find(package);
    if (owner == mPackages.end()) return {};
    auto found = owner->second.find(id);
    if (found == owner->second.end()) return {};
    if (expected && (expected->owner_before(found->second) || found->second.owner_before(*expected))) return {};
    auto retired = std::move(found->second);
    owner->second.erase(found);
    if (owner->second.empty()) mPackages.erase(owner);
    return retired;
}

ll::Expected<>
MetadataManager::registerResolver(std::string_view package, std::string_view id, AddressResolver resolver) try {
    if (!resolver) return ll::makeI18nStringError<"The native address resolver is empty">();
    std::shared_ptr<Package const> owner;
    auto                           name = std::string(package);
    {
        std::lock_guard lock(mImpl->mMutex);
        if (!mImpl->mActive) return ll::makeI18nStringError<"The SDK service has been invalidated">();
        auto found = mImpl->mPackages.find(name);
        if (found == mImpl->mPackages.end()) return ll::makeI18nStringError<"The SDK declaration does not exist">();
        owner = found->second;
    }
    // Page decoding may block. Recheck the package instance before publishing.
    if (id.empty() || !owner->declarationById(id))
        return ll::makeI18nStringError<"The SDK declaration does not exist">();
    auto            entry = std::make_shared<AddressResolver const>(std::move(resolver));
    std::lock_guard lock(mImpl->mMutex);
    if (!mImpl->mActive) return ll::makeI18nStringError<"The SDK service has been invalidated">();
    auto found = mImpl->mPackages.find(name);
    if (found == mImpl->mPackages.end() || found->second != owner)
        return ll::makeI18nStringError<"The SDK declaration belongs to an unloaded package">();
    if (!mImpl->mResolvers.mPackages[owner.get()].try_emplace(std::string(id), entry).second)
        return ll::makeI18nStringError<"A native address resolver is already registered">();
    return {};
} catch (...) {
    return ll::makeExceptionError();
}

void MetadataManager::unregisterResolver(std::string_view package, std::string_view id) {
    ResolverTable::Callback retired;
    std::lock_guard         lock(mImpl->mMutex);
    auto                    owner = mImpl->mPackages.find(std::string(package));
    if (owner == mImpl->mPackages.end()) return;
    retired = mImpl->mResolvers.remove(owner->second.get(), std::string(id));
}

ll::Expected<std::shared_ptr<void>> MetadataManager::registerResolvers(std::span<ResolverBinding const> bindings) try {
    if (bindings.empty()) return ll::makeI18nStringError<"No native resolver bindings were supplied">();
    struct Registration {
    public:
        struct Entry {
            std::weak_ptr<Package const>         mPackage;
            std::string                          mId;
            std::weak_ptr<AddressResolver const> mIdentity;
            ResolverTable::Callback              mRetired;
        };
        std::weak_ptr<MetadataRegistry> mRegistry;
        std::vector<Entry>              mEntries;

    public:
        ~Registration() {
            auto registry = mRegistry.lock();
            if (!registry) return;
            std::lock_guard lock(registry->mMutex);
            for (auto& entry : mEntries) {
                auto package = entry.mPackage.lock();
                if (!package) continue;
                // Captures are destroyed after the lock is released.
                entry.mRetired = registry->mResolvers.remove(package.get(), entry.mId, &entry.mIdentity);
            }
        }
    };

    auto lease = std::make_shared<Registration>();
    lease->mEntries.reserve(bindings.size());
    std::vector<ResolverTable::Callback> callbacks;
    callbacks.reserve(bindings.size());
    for (auto& [package, id, resolver] : bindings) {
        if (!package || !resolver || id.empty() || !package->declarationById(id))
            return ll::makeI18nStringError<"Invalid native resolver for {id}">(fmt::arg("id", id));
        auto& callback = callbacks.emplace_back(std::make_shared<AddressResolver const>(resolver));
        lease->mEntries.push_back({package, id, callback, {}});
    }
    std::lock_guard lock(mImpl->mMutex);
    if (!mImpl->mActive) return ll::makeI18nStringError<"The SDK service has been invalidated">();
    // Commit once, so duplicate bindings and allocation failures leave the registry intact.
    auto next = mImpl->mResolvers.mPackages;
    for (size_t i = 0; i < bindings.size(); ++i) {
        auto& [package, id, resolver] = bindings[i];
        auto found                    = mImpl->mPackages.find(package->manifest().mName);
        if (found == mImpl->mPackages.end() || found->second != package)
            return ll::makeI18nStringError<"The native resolver package is not loaded: {name}">(
                fmt::arg("name", package->manifest().mName)
            );
        if (!next[package.get()].try_emplace(id, callbacks[i]).second)
            return ll::makeI18nStringError<"A native address resolver is already registered for {id}">(
                fmt::arg("id", id)
            );
    }
    lease->mRegistry = mImpl;
    mImpl->mResolvers.mPackages.swap(next);
    return std::static_pointer_cast<void>(lease);
} catch (...) {
    return ll::makeExceptionError();
}

ll::Expected<ResolvedSymbol> MetadataManager::resolve(DeclarationRef const& reference) const {
    return mImpl->resolve(reference);
}

ll::Expected<ResolvedSymbol>
MetadataRegistry::resolve(DeclarationRef const& reference, ResolverTable const* overrides) const try {
    if (!reference.mPackage || reference.mIndex >= reference.mPackage->declarationCount()
        || reference.mHandle != reference.mPackage->declaration(reference.mIndex))
        return ll::makeI18nStringError<"The SDK declaration reference is invalid">();

    auto&                   declaration = reference.declaration();
    auto&                   package     = reference.mPackage;
    ResolverTable::Callback resolver;
    {
        std::lock_guard lock(mMutex);
        if (!mActive) return ll::makeI18nStringError<"The SDK service has been invalidated">();
        auto* table = &mResolvers;
        if (overrides && overrides->mPackages.contains(package.get())) table = overrides;
        else {
            auto found = mPackages.find(package->manifest().mName);
            if (found == mPackages.end() || found->second != package)
                return ll::makeI18nStringError<"The SDK declaration belongs to an unloaded package">();
        }
        auto owner = table->mPackages.find(package.get());
        if (owner != table->mPackages.end()) {
            auto found = owner->second.find(declaration.mId);
            if (found != owner->second.end()) resolver = found->second;
        }
    }

    bool const tls = native_data::hasFlag(declaration.mFlags, native_data::DeclarationFlags::ThreadLocal);
    if (resolver) {
        auto result = (*resolver)(reference);
        if (!result) return ll::forwardError(result.error());
        if (result->mDeclaration.mPackage != reference.mPackage || result->mDeclaration.mIndex != reference.mIndex
            || result->mDeclaration.mHandle != reference.mHandle)
            return ll::makeI18nStringError<"The native resolver returned a different declaration">();
        if (!result->mAddress) return ll::makeI18nStringError<"The native resolver returned a null address">();
        if (tls != (result->mAccess == SymbolAccess::ThreadLocalAccessor))
            return ll::makeI18nStringError<"Resolver thread-local access does not match the declaration">();
        return result;
    }
    if (tls)
        return ll::makeI18nStringError<"The TLS declaration requires an address resolver for the calling thread">();
    if (native_data::hasFlag(declaration.mFlags, native_data::DeclarationFlags::Local))
        return ll::makeI18nStringError<"The local declaration requires an address resolver from its provider">();
    auto mangled = std::visit([](auto& definition) -> std::string const* {
        if constexpr (requires { definition.mMangled; }) return &definition.mMangled;
        else return nullptr;
    }, declaration.mDefinition);
    if (!mangled || mangled->empty()) return ll::makeI18nStringError<"The declaration has no linked implementation">();
    std::optional<ll::Error> failure;
    for (auto& provider : reference.mPackage->manifest().mRuntimeLibraries) {
        auto result = resolveProvider(provider, *mangled, reference);
        if (result) return result;
        if (failure) failure->join(std::move(result.error()));
        else failure = std::move(result.error());
    }
    if (failure) return ll::forwardError(*failure);
    return ll::makeI18nStringError<"The native implementation could not be resolved: {name}">(
        fmt::arg("name", declaration.mName)
    );
} catch (...) {
    return ll::makeExceptionError();
}

ll::Expected<ResolvedSymbol> MetadataRegistry::resolveProvider(
    std::string const&    library,
    std::string const&    symbol,
    DeclarationRef const& declaration
) try {
    if (!declaration.mPackage->manifest().mTarget.starts_with("x86_64-pc-windows-msvc")) {
        return ll::makeI18nStringError<"The SDK target cannot execute in this process">();
    }
    auto name =
        std::filesystem::path(std::u8string_view(reinterpret_cast<char8_t const*>(library.data()), library.size()));
    // MC delay imports name a logical provider. LL may return an accessor outside any PE image.
    bool const minecraft = _wcsicmp(name.c_str(), L"bedrock_runtime.dll") == 0;
    HMODULE    module{};
    if (!GetModuleHandleExW(0, minecraft ? L"LeviLamina.dll" : name.c_str(), &module)) {
        if (minecraft) return ll::makeI18nStringError<"The Minecraft symbol provider is not loaded">();
        return ll::makeI18nStringError<"The SDK provider library is not loaded: {library}">(
            fmt::arg("library", library)
        );
    }
    std::shared_ptr<void> owner(module, [](void* handle) { FreeLibrary(static_cast<HMODULE>(handle)); });
    if (minecraft) {
        auto address = ll::memory::SymbolView{symbol}.resolve(true);
        if (!address)
            return ll::makeI18nStringError<"The Minecraft symbol could not be resolved: {symbol}">(
                fmt::arg("symbol", symbol)
            );
        return ResolvedSymbol{address, std::move(owner), declaration};
    }
    auto    address = reinterpret_cast<void*>(GetProcAddress(module, symbol.c_str()));
    HMODULE actual{};
    if (!address
        || !GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(address),
            &actual
        )
        || actual != module) {
        return ll::makeI18nStringError<"The symbol does not belong to the SDK provider library">();
    }
    return ResolvedSymbol{address, std::move(owner), declaration};
} catch (...) {
    return ll::makeExceptionError();
}
} // namespace lr::native
