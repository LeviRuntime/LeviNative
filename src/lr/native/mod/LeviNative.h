#pragma once
#include <ll/api/mod/NativeMod.h>
#include <memory>

namespace lr::native {
class MetadataManager;

class LeviNative {
private:
    ll::mod::NativeMod& mSelf;

public:
    static LeviNative& getInstance();

    LeviNative() : mSelf(*ll::mod::NativeMod::current()) {}

    [[nodiscard]] ll::mod::NativeMod& getSelf() const { return mSelf; }

    bool load();
    bool enable();
    bool disable();
    bool unload();

    bool registerServices(std::shared_ptr<MetadataManager> const& manager);
};

} // namespace lr::native
