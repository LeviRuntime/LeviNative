#include "lr/native/mod/LeviNative.h"
#include "lr/native/MetadataManager.h"
#include "lr/native/services/MetadataManagerService.public.h"
#include <algorithm>
#include <chrono>
#include <ll/api/base/Meta.h>
#include <ll/api/mod/RegisterHelper.h>
#include <ll/api/service/ServiceManager.h>
#include <ranges>

namespace lr::native {

LeviNative& LeviNative::getInstance() {
    static LeviNative instance;
    return instance;
}

bool LeviNative::load() {
    auto started = std::chrono::steady_clock::now();
    auto manager = std::make_shared<MetadataManager>();
    if (auto directory = mSelf.getModDir() / u8"metadata"; std::filesystem::exists(directory)) {
        auto packages =
            std::filesystem::directory_iterator{directory}
            | std::views::transform(&std::filesystem::directory_entry::path)
            | std::views::filter([](std::filesystem::path const& entry) { return entry.extension() == ".bin"; })
            | std::ranges::to<std::vector>();
        std::ranges::sort(packages);
        if (auto result = manager->load(packages); !result) {
            result.error().log(mSelf.getLogger());
            return false;
        }
    }
    if (!registerServices(manager)) return false;

    auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    getSelf().getLogger().info(
        "Loaded {count} native SDK packages in {elapsed} ms",
        fmt::arg("count", manager->packages().size()),
        fmt::arg("elapsed", elapsed)
    );
    return true;
}

bool LeviNative::enable() { return true; }

bool LeviNative::disable() { return true; }

bool LeviNative::unload() {
    ll::service::ServiceManager::getInstance().unregisterService(getSelf());
    return true;
}

bool LeviNative::registerServices(std::shared_ptr<MetadataManager> const& manager) {
    constexpr size_t                        kVersionProbeLimit = 5;
    auto&                                   sm                 = ll::service::ServiceManager::getInstance();
    std::vector<ll::service::ServiceIdView> registered;
    registered.reserve(kVersionProbeLimit);
    bool success          = true;
    auto registerVersions = [&]<template <size_t> class ServiceTemplate>() {
        ll::meta::unroll<kVersionProbeLimit>([&]<size_t Index> {
            constexpr size_t version = Index + 1;
            if constexpr (requires { typename ServiceTemplate<version>; }) {
                static_assert(
                    version < kVersionProbeLimit,
                    "Increase kVersionProbeLimit before adding this service version"
                );
                if (!success) return;
                using Service = ServiceTemplate<version>;
                auto service  = std::make_shared<Service>(manager);
                if (!sm.registerService(service)) {
                    success = false;
                    getSelf().getLogger().error("Failed to register {}@{}", Service::ServiceId.name, version);
                    return;
                }
                registered.push_back(Service::ServiceId);
            }
        });
    };
    registerVersions.template operator()<MetadataManagerService>();
    if (!success) {
        for (auto& id : registered) sm.unregisterService(id);
    }
    return success;
}

LL_REGISTER_MOD(LeviNative, LeviNative::getInstance());

} // namespace lr::native
