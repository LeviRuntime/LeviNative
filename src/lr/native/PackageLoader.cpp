#include "lr/native/MetadataManager.h"
#include "lr/native/MetadataRegistry.h"
#include "lr/native_data/Archive.public.h"
#include <algorithm>
#include <atomic>
#include <ll/api/i18n/I18n.h>
#include <ll/api/utils/ErrorUtils.h>
#include <numeric>
#include <thread>

namespace lr::native {
namespace fs = std::filesystem;
using Handle = std::shared_ptr<Package const>;

class PackageLoader {
private:
    struct Input {
        fs::path             mFile;
        native_data::Archive mArchive;
        uint64               mSize;
        ll::Expected<Handle> mPackage{Handle{}};
    };

    // Large inputs first to overlap decompression and index construction. Limit
    // decompressed scratch space separately from the number of workers. A package
    // larger than the budget is admitted alone. Results stay in caller order.
    static void decodeBatch(std::span<Input> inputs) {
        constexpr uint64    budget = 128ull << 20;
        std::vector<size_t> order(inputs.size());
        std::iota(order.begin(), order.end(), size_t{});
        std::ranges::sort(order, std::greater{}, [&](size_t i) { return inputs[i].mSize; });
        auto limit = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 4u);
        for (size_t begin = 0; begin < order.size();) {
            size_t end       = begin;
            uint64 remaining = budget;
            while (end < order.size()) {
                auto size = inputs[order[end]].mSize;
                if (size > remaining && end != begin) break;
                remaining -= std::min(size, remaining);
                ++end;
            }
            std::atomic_size_t next{begin};
            auto               worker = [&] {
                for (;;) {
                    auto index = next.fetch_add(1, std::memory_order_relaxed);
                    if (index >= end) return;
                    auto& input    = inputs[order[index]];
                    input.mPackage = Package::open(std::move(input.mArchive), input.mFile);
                }
            };
            std::vector<std::jthread> workers;
            for (size_t i = 1; i < std::min<size_t>(limit, end - begin); ++i) workers.emplace_back(worker);
            worker();
            begin = end;
        }
    }

    ll::SmallDenseMap<fs::path, size_t> mFiles;
    std::vector<Input>                  mInputs;
    std::vector<size_t>                 mRoots;
    struct Edge {
        size_t mParent;
        size_t mDependency;
        size_t mTarget;
    };
    std::vector<Edge> mEdges;

    ll::Expected<size_t> schedule(fs::path const& file) {
        auto canonical      = fs::weakly_canonical(file);
        auto [it, inserted] = mFiles.try_emplace(std::move(canonical), mInputs.size());
        if (!inserted) return it->second;
        auto archive = native_data::Archive::open(file);
        if (!archive)
            return ll::makeI18nStringError<"Cannot open SDK archive: {reason}">(fmt::arg("reason", archive.error()));
        auto size = archive->sectionSize(native_data::Archive::MetadataIndexSection);
        if (!size)
            return ll::makeI18nStringError<"The SDK package has no metadata: {path}">(fmt::arg("path", file.string()));
        mInputs.push_back({file, std::move(*archive), *size});
        return it->second;
    }

public:
    ll::Expected<> prepare(std::span<fs::path const> paths) {
        mRoots.reserve(paths.size());
        mInputs.reserve(paths.size());
        for (auto& path : paths) {
            auto root = schedule(path);
            if (!root) return ll::forwardError(root.error());
            mRoots.push_back(*root);
        }
        // Only the coordinator discovers edges. A cycle or shared dependency
        // reuses its slot instead of waiting on a worker that needs this one.
        for (size_t begin = 0; begin < mInputs.size();) {
            auto end = mInputs.size();
            decodeBatch(std::span(mInputs).subspan(begin));
            for (size_t i = begin; i < end; ++i) {
                if (!mInputs[i].mPackage) return ll::forwardError(mInputs[i].mPackage.error());
                auto& manifest = (*mInputs[i].mPackage)->manifest();
                if (!native_data::Manifest::validName(manifest.mName))
                    return ll::makeI18nStringError<"The SDK package name is invalid">();
                auto directory = mInputs[i].mFile.parent_path();
                for (size_t j = 0; j < manifest.mDependencies.size(); ++j) {
                    auto& name = manifest.mDependencies[j].mName;
                    if (!native_data::Manifest::validName(name))
                        return ll::makeI18nStringError<"The SDK dependency name is invalid">();
                    auto target = schedule(directory / (name + ".bin"));
                    if (!target) return ll::forwardError(target.error());
                    mEdges.push_back({i, j, *target});
                }
            }
            begin = end;
        }
        for (auto [parent, dependency, target] : mEdges) {
            auto& expected = (*mInputs[parent].mPackage)->manifest().mDependencies[dependency];
            auto& actual   = **mInputs[target].mPackage;
            auto& identity = expected.mContextual ? actual.manifest().mContext : actual.identity();
            if (actual.manifest().mName != expected.mName || identity.empty() || identity != expected.mIdentity)
                return ll::makeI18nStringError<"The SDK dependency does not match: {name}">(
                    fmt::arg("name", expected.mName)
                );
        }
        return {};
    }

    ll::Expected<std::vector<Handle>> publish(MetadataRegistry& registry) const {
        std::lock_guard lock(registry.mMutex);
        if (!registry.mActive) return ll::makeI18nStringError<"The SDK service has been invalidated">();
        auto packages = registry.mPackages;
        for (auto& input : mInputs) {
            auto& package  = *input.mPackage;
            auto& manifest = package->manifest();
            if (!packages.empty()) {
                auto& baseline = packages.begin()->second->manifest();
                if (baseline.mTarget != manifest.mTarget || baseline.mCompiler != manifest.mCompiler)
                    return ll::makeI18nStringError<"The SDK compiler or target does not match the loaded SDK">();
            }
            auto [it, inserted] = packages.try_emplace(manifest.mName, package);
            if (!inserted && it->second->identity() != package->identity())
                return ll::makeI18nStringError<"The SDK package has conflicting builds: {name}">(
                    fmt::arg("name", manifest.mName)
                );
        }
        std::vector<Handle> roots;
        roots.reserve(mRoots.size());
        for (auto index : mRoots) roots.push_back(packages.at((*mInputs[index].mPackage)->manifest().mName));
        registry.mPackages.swap(packages);
        return roots;
    }
};

ll::Expected<Handle> MetadataManager::openArchive(fs::path const& path) const try {
    {
        std::lock_guard lock(mImpl->mMutex);
        if (!mImpl->mActive) return ll::makeI18nStringError<"The SDK service has been invalidated">();
    }
    auto archive = native_data::Archive::open(path);
    if (!archive)
        return ll::makeI18nStringError<"Cannot open SDK archive: {reason}">(fmt::arg("reason", archive.error()));
    return Package::open(std::move(*archive), path);
} catch (...) {
    return ll::makeExceptionError();
}

ll::Expected<Handle> MetadataManager::load(fs::path const& path) try {
    auto result = load(std::span<fs::path const>(&path, 1));
    if (!result) return ll::forwardError(result.error());
    return std::move(result->front());
} catch (...) {
    return ll::makeExceptionError();
}

ll::Expected<std::vector<Handle>> MetadataManager::load(std::span<fs::path const> paths) try {
    std::lock_guard batch(mImpl->mLoadMutex);
    {
        std::lock_guard lock(mImpl->mMutex);
        if (!mImpl->mActive) return ll::makeI18nStringError<"The SDK service has been invalidated">();
    }
    PackageLoader transaction;
    auto          prepared = transaction.prepare(paths);
    if (!prepared) return ll::forwardError(prepared.error());
    return transaction.publish(*mImpl);
} catch (...) {
    return ll::makeExceptionError();
}
} // namespace lr::native
