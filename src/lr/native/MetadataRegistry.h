#pragma once
#include "lr/native/Resolver.public.h"
#include <ll/api/base/Containers.h>
#include <mutex>

namespace lr::native {

struct ResolverTable {
public:
    using Callback = std::shared_ptr<AddressResolver const>;
    using Bindings = ll::SmallDenseMap<std::string, Callback>;

    // An empty entry still marks an override. It never inherits global bindings.
    ll::SmallDenseMap<Package const*, Bindings> mPackages;

public:
    // An expired lease must not erase a later registration for the same declaration.
    Callback remove(
        Package const*                              package,
        std::string const&                          id,
        std::weak_ptr<AddressResolver const> const* expected = nullptr
    );
};

struct MetadataRegistry {
public:
    std::mutex         mLoadMutex; // Serialize decoding without blocking registry readers.
    mutable std::mutex mMutex;
    bool               mActive{true};
    ll::SmallDenseMap<std::string, std::shared_ptr<Package const>> mPackages;
    ResolverTable                                                  mResolvers;

public:
    [[nodiscard]] ll::Expected<ResolvedSymbol>
    resolve(DeclarationRef const& reference, ResolverTable const* overrides = nullptr) const;

private:
    static ll::Expected<ResolvedSymbol>
    resolveProvider(std::string const& library, std::string const& symbol, DeclarationRef const& declaration);
};
} // namespace lr::native
