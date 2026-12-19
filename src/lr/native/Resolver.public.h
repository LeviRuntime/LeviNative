#pragma once
#include "lr/native/Package.public.h"

namespace lr::native {
enum class SymbolAccess : uint8 { Direct, Accessor, ThreadLocalAccessor };

struct ResolvedSymbol {
public:
    void*                 mAddress;
    std::shared_ptr<void> mModule;
    DeclarationRef        mDeclaration;
    SymbolAccess          mAccess = SymbolAccess::Direct;

public:
    // Accessors have ABI void*() noexcept. Never persist a TLS result across calls.
    [[nodiscard]] void* address() const noexcept {
        if (!mAddress || mAccess == SymbolAccess::Direct) return mAddress;
        return reinterpret_cast<void* (*)() noexcept>(mAddress)();
    }
};

// Invoked outside the registry lock. TLS providers return an accessor for the
// calling thread. mModule keeps the provider's state alive.
using AddressResolver = std::function<ll::Expected<ResolvedSymbol>(DeclarationRef const&)>;

// Bind by package instance and declaration, never by a package name alone.
struct ResolverBinding {
    std::shared_ptr<Package const> mPackage;
    std::string                    mDeclarationId;
    AddressResolver                mResolve;
};
} // namespace lr::native
