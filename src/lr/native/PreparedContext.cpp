#include "lr/native/PreparedContext.public.h"
#include "lr/native_data/Context.public.h"
#include "lr/native_data/Reader.public.h"
#include <algorithm>
#include <fstream>
#include <ll/api/base/Containers.h>
#include <ll/api/i18n/I18n.h>
#include <ll/api/utils/ErrorUtils.h>
#include <mutex>
#include <random>

namespace lr::native {
namespace fs = std::filesystem;

struct PreparedContext::Impl {
public:
    std::shared_ptr<MetadataSnapshotService<1> const> mSnapshot;
    fs::path                                          mDirectory;
    native_data::ContextFiles                         mFiles;
    std::vector<std::string>                          mArguments;

public:
    ~Impl() {
        if (mDirectory.empty()) return;
        std::error_code error;
        fs::remove_all(mDirectory, error);
    }

    static std::string cacheKey(MetadataSnapshotService<1> const& snapshot, bool includeAst, bool materializeSources) {
        uint64 hash   = 14695981039346656037ull;
        auto   append = [&](std::string_view value) {
            for (auto character : value) hash = (hash ^ static_cast<unsigned char>(character)) * 1099511628211ull;
            hash = (hash ^ 0xff) * 1099511628211ull;
        };
        append(includeAst ? "ast" : "source");
        append(materializeSources ? "materialized-sources" : "lazy-sources");
        for (auto& root : snapshot.roots()) {
            append(root->manifest().mName);
            append(root->identity());
        }
        std::vector<std::pair<std::string_view, std::string_view>> packages;
        packages.reserve(snapshot.packages().size());
        for (auto& package : snapshot.packages()) packages.emplace_back(package->manifest().mName, package->identity());
        std::ranges::sort(packages);
        for (auto& [name, identity] : packages) {
            append(name);
            append(identity);
        }

        return fmt::format("{:016x}", hash);
    }
};

PreparedContext::PreparedContext(std::unique_ptr<Impl> impl) : mImpl(std::move(impl)) {}
PreparedContext::~PreparedContext() = default;
MetadataSnapshotService<1> const&           PreparedContext::snapshot() const { return *mImpl->mSnapshot; }
fs::path const&                             PreparedContext::directory() const { return mImpl->mDirectory; }
fs::path const&                             PreparedContext::overlay() const { return mImpl->mFiles.mOverlay; }
std::span<native_data::SourceMapping const> PreparedContext::files() const { return mImpl->mFiles.mFiles; }
bool PreparedContext::requiresAstRebuild() const { return mImpl->mFiles.mRebuildAst; }
std::span<native_data::CompilerArtifact const> PreparedContext::compilerArtifacts() const {
    return mImpl->mFiles.mArtifacts;
}
std::span<std::string const> PreparedContext::arguments() const { return mImpl->mArguments; }

ll::Expected<std::shared_ptr<PreparedContext const>> PreparedContext::create(
    std::shared_ptr<MetadataSnapshotService<1> const> snapshot,
    fs::path const&                                   cache,
    bool                                              includeAst,
    bool                                              materializeSources,
    bool                                              shareAst
) try {
    auto roots    = snapshot->roots();
    auto packages = snapshot->packages();
    struct CachedSources {
        native_data::ContextFiles mFiles;
        std::string               mOverlay;
    };
    static std::mutex                                                        preparationMutex;
    static ll::SmallDenseMap<fs::path, CachedSources>                        preparedContexts;
    static ll::SmallDenseMap<fs::path, std::weak_ptr<PreparedContext const>> liveAstContexts;

    std::lock_guard preparationLock(preparationMutex);
    if (roots.empty()) return ll::makeI18nStringError<"Cannot prepare an empty SDK snapshot">();
    fs::create_directories(cache);
    auto directory = fs::canonical(cache);
    auto key       = Impl::cacheKey(*snapshot, includeAst, materializeSources);
    auto cacheId   = directory / key;
    // A lazy AST context contains only immutable compiler inputs. Reuse it while
    // another consumer owns it, and never bind a reloaded package to an old snapshot.
    if (shareAst) {
        auto found = liveAstContexts.find(cacheId);
        if (found != liveAstContexts.end()) {
            auto current = found->second.lock();
            if (current && std::ranges::equal(current->snapshot().packages(), packages)
                && std::ranges::equal(current->snapshot().roots(), roots))
                return current;
        }
    }
    auto impl       = std::make_unique<PreparedContext::Impl>();
    impl->mSnapshot = std::move(snapshot);
    std::random_device random;
    for (size_t attempt = 0; attempt < 32; ++attempt) {
        auto candidate = directory / ("sdk-" + std::to_string((uint64(random()) << 32) | random()));
        if (fs::create_directory(candidate)) {
            impl->mDirectory = std::move(candidate);
            break;
        }
    }
    if (impl->mDirectory.empty()) return ll::makeI18nStringError<"Cannot allocate an SDK context directory">();
    // Only materialized source files live in the shared cache. Lazy contexts can
    // point at module files in their own working directory.
    bool const cacheSources = !includeAst && materializeSources;
    auto       cached       = cacheSources ? preparedContexts.find(cacheId) : preparedContexts.end();
    if (cached != preparedContexts.end()) {
        impl->mFiles          = cached->second.mFiles;
        impl->mFiles.mOverlay = impl->mDirectory / "overlay.yaml";
        std::ofstream overlay(impl->mFiles.mOverlay, std::ios::binary | std::ios::trunc);
        overlay << cached->second.mOverlay;
        overlay.close();
        if (!overlay) return ll::makeI18nStringError<"Cannot reuse SDK context overlay">();
    } else {
        std::vector<native_data::ContextPackage> inputs;
        inputs.reserve(packages.size());
        for (auto& package : packages) inputs.push_back({package->reader().archive(), package->manifest()});
        auto sourceCache = cacheSources ? directory / ("source-cache-" + key) : fs::path{};
        auto files       = native_data::ContextFiles::materialize(
            inputs,
            impl->mDirectory,
            includeAst,
            sourceCache,
            materializeSources
        );
        if (!files)
            return ll::makeI18nStringError<"Cannot prepare SDK context files: {reason}">(
                fmt::arg("reason", files.error())
            );
        impl->mFiles = std::move(*files);
    }
    auto arguments = roots.back()->manifest().contextArguments(impl->mFiles, includeAst);
    if (!arguments)
        return ll::makeI18nStringError<"Cannot prepare SDK compiler arguments: {reason}">(
            fmt::arg("reason", arguments.error())
        );
    impl->mArguments = std::move(*arguments);
    if (includeAst) impl->mArguments.insert(impl->mArguments.end(), {"-Xclang", "-detailed-preprocessing-record"});
    if (cacheSources && cached == preparedContexts.end()) {
        std::ifstream overlay(impl->mFiles.mOverlay, std::ios::binary);
        if (!overlay) return ll::makeI18nStringError<"Cannot cache SDK context overlay">();
        std::string overlayText{std::istreambuf_iterator<char>(overlay), std::istreambuf_iterator<char>()};
        if (preparedContexts.size() >= 8) preparedContexts.erase(preparedContexts.begin());
        preparedContexts.insert_or_assign(cacheId, CachedSources{impl->mFiles, std::move(overlayText)});
    }
    auto result = std::shared_ptr<PreparedContext const>(new PreparedContext(std::move(impl)));
    if (shareAst) {
        for (auto it = liveAstContexts.begin(); it != liveAstContexts.end();) {
            if (it->second.expired()) liveAstContexts.erase(it++);
            else ++it;
        }
        liveAstContexts.insert_or_assign(cacheId, result);
    }
    return result;
} catch (...) {
    return ll::makeExceptionError();
}
} // namespace lr::native
