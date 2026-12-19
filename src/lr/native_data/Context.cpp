#include "lr/native_data/Context.public.h"
#include "lr/native_data/Serialization.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <fstream>
#include <glaze/beve.hpp>
#include <iomanip>
#include <parallel_hashmap/phmap.h>
#include <sstream>
#include <thread>

namespace lr::native_data {
namespace fs = std::filesystem;
static std::string pathText(fs::path const& path) {
    auto value = path.generic_u8string();
    return {reinterpret_cast<char const*>(value.data()), value.size()};
}

static fs::path pathValue(std::string_view value) {
    return fs::path(std::u8string_view(reinterpret_cast<char8_t const*>(value.data()), value.size()));
}

static std::string quote(std::string const& value) {
    std::ostringstream stream;
    stream << std::quoted(value);
    return stream.str();
}

static bool sameFile(fs::path const& left, fs::path const& right) {
    std::ifstream a(left, std::ios::binary), b(right, std::ios::binary);
    if (!a || !b) return false;
    std::array<char, 65536> x, y;
    do {
        a.read(x.data(), x.size());
        b.read(y.data(), y.size());
        if (a.gcount() != b.gcount() || !std::equal(x.begin(), x.begin() + a.gcount(), y.begin())) return false;
    } while (a && b);
    return a.eof() && b.eof();
}

struct SourceRestore {
public:
    Archive const*     mArchive;
    std::string        mEntry;
    fs::path           mFile;
    fs::file_time_type mTimestamp;
    uint64_t           mSize;
    bool               mStub;

public:
    Result<> run() const try {
        std::error_code error;
        if (mStub) {
            fs::create_directories(mFile.parent_path(), error);
            if (error) return std::unexpected("Cannot create SDK source-location stub directory");
            std::ofstream stub(mFile, std::ios::binary | std::ios::trunc);
            if (!stub) return std::unexpected("Cannot create SDK source-location stub: " + pathText(mFile));
            stub.close();
            fs::resize_file(mFile, mSize, error);
            if (error) return std::unexpected("Cannot size SDK source-location stub: " + pathText(mFile));
        } else if (auto extracted = mArchive->extract(mEntry, mFile); !extracted) {
            // Another process may have populated the same content-addressed cache.
            auto concurrentSize = fs::file_size(mFile, error);
            if (error || concurrentSize != mSize) return extracted;
        }
        fs::last_write_time(mFile, mTimestamp);
        return {};
    } catch (std::exception const& error) {
        return std::unexpected(error.what());
    }
};

Result<std::vector<CompilerArtifact>> Archive::compilerArtifacts() const {
    auto entries = this->entries();
    if (std::ranges::find(entries, "compiler/metadata") == entries.end()) return std::vector<CompilerArtifact>{};
    auto bytes = read("compiler/metadata");
    if (!bytes) return std::unexpected(bytes.error());
    std::vector<CompilerArtifact> result;
    auto error = glz::read<glz::opts{.format = glz::BEVE, .error_on_missing_keys = true}>(result, *bytes);
    if (error) return std::unexpected(glz::format_error(error));
    if (error.count != bytes->size()) return std::unexpected("Unexpected trailing compiler artifact metadata");
    phmap::flat_hash_set<fs::path>    paths;
    phmap::flat_hash_set<std::string> payloads;
    for (auto& artifact : result) {
        auto path = pathValue(artifact.mOriginalPath).lexically_normal();
        if (!path.is_absolute() || !paths.insert(path).second)
            return std::unexpected("Invalid or duplicate compiler artifact path: " + artifact.mOriginalPath);
        if ((!artifact.mSourcePath.empty() && !pathValue(artifact.mSourcePath).is_absolute())
            || (artifact.mSourcePath.empty() && (artifact.mModuleName.empty() || artifact.mStandardModule)))
            return std::unexpected("Invalid compiler artifact source: " + artifact.mSourcePath);
        if (!artifact.mEntry.starts_with("compiler/") || artifact.mEntry == "compiler/metadata"
            || std::ranges::find(entries, artifact.mEntry) == entries.end() || !payloads.insert(artifact.mEntry).second)
            return std::unexpected("Invalid compiler artifact entry: " + artifact.mEntry);
        if ((artifact.mStandardModule || artifact.mImplicitModule) && artifact.mModuleName.empty())
            return std::unexpected("Missing compiler artifact module name");
        if (artifact.mStandardModule && artifact.mImplicitModule)
            return std::unexpected("Named compiler module cannot be implicit");
        std::ranges::sort(artifact.mImports);
        for (size_t index = 0; index < artifact.mImports.size(); ++index)
            if (!pathValue(artifact.mImports[index]).is_absolute()
                || (index && artifact.mImports[index] == artifact.mImports[index - 1]))
                return std::unexpected("Invalid compiler artifact import: " + artifact.mImports[index]);
    }
    return result;
}

Result<ContextFiles> ContextFiles::materialize(
    std::span<ContextPackage const> packages,
    fs::path const&                 output,
    bool                            includeAst,
    fs::path const&                 sourceCache,
    bool                            materializeSources,
    bool                            sourceLocationStubs
) try {
    if (packages.empty()) return std::unexpected("Cannot prepare an empty SDK context");
    ContextFiles                                             result;
    phmap::flat_hash_set<fs::path>                           roots;
    phmap::flat_hash_set<std::string>                        sources, asts;
    phmap::flat_hash_map<std::string, size_t>                artifactsByPath;
    std::vector<std::vector<CompilerArtifact>>               packageArtifacts;
    std::vector<phmap::flat_hash_map<std::string, uint64_t>> packageSectionSizes;
    auto                                                     addRoot = [&](std::string const& path) {
        if (!path.empty()) roots.insert(pathValue(path).lexically_normal().parent_path());
    };
    for (auto& package : packages) {
        auto artifacts = package.mArchive.compilerArtifacts();
        if (!artifacts) return std::unexpected(artifacts.error());
        result.mRebuildAst |= std::ranges::any_of(*artifacts, &CompilerArtifact::mImplicitModule);
        for (auto& artifact : *artifacts) {
            addRoot(artifact.mOriginalPath);
            auto [found, inserted] = artifactsByPath.try_emplace(artifact.mOriginalPath, result.mArtifacts.size());
            if (inserted) result.mArtifacts.push_back(artifact);
            else {
                auto& previous = result.mArtifacts[found->second];
                if (previous.mSourcePath != artifact.mSourcePath || previous.mModuleName != artifact.mModuleName
                    || previous.mModified != artifact.mModified || previous.mStandardModule != artifact.mStandardModule
                    || previous.mImplicitModule != artifact.mImplicitModule || previous.mImports != artifact.mImports)
                    return std::unexpected("Conflicting SDK compiler artifact metadata: " + artifact.mOriginalPath);
            }
        }
        packageArtifacts.push_back(std::move(*artifacts));
        phmap::flat_hash_map<std::string, uint64_t> sectionSizes;
        for (auto& section : package.mArchive.sections()) sectionSizes.emplace(section.mName, section.mSize);
        packageSectionSizes.push_back(std::move(sectionSizes));
        addRoot(package.mManifest.mAstPath);
        asts.insert(package.mManifest.mAstPath);
        for (auto& source : package.mManifest.mSources) {
            addRoot(source.mOriginalPath);
            sources.insert(source.mOriginalPath);
        }
        for (auto& include : package.mManifest.mIncludePaths) roots.insert(pathValue(include).lexically_normal());
        auto entries = package.mArchive.entries();
        if (std::ranges::find(entries, "ast-context/metadata") != entries.end()) {
            auto bytes = package.mArchive.read("ast-context/metadata");
            if (!bytes) return std::unexpected(bytes.error());
            ContextAst context;
            auto error = glz::read<glz::opts{.format = glz::BEVE, .error_on_missing_keys = true}>(context, *bytes);
            if (error) return std::unexpected(glz::format_error(error));
            if (error.count != bytes->size()) return std::unexpected("Unexpected trailing SDK context metadata");
            addRoot(context.mAstPath);
            addRoot(context.mSourcePath);
            asts.insert(context.mAstPath);
            sources.insert(context.mSourcePath);
        }
    }
    std::vector<unsigned char> state(result.mArtifacts.size());
    auto                       visit = [&](auto&& self, size_t index) -> Result<> {
        auto& artifact = result.mArtifacts[index];
        if (state[index] == 2) return {};
        if (state[index] == 1)
            return std::unexpected("Cyclic SDK compiler artifact imports: " + artifact.mOriginalPath);
        state[index] = 1;
        if (!artifact.mSourcePath.empty() && !sources.contains(artifact.mSourcePath))
            return std::unexpected("Missing SDK compiler artifact source: " + artifact.mSourcePath);
        for (auto& import : artifact.mImports) {
            auto found = artifactsByPath.find(import);
            if (found == artifactsByPath.end()) {
                if (!asts.contains(import)) return std::unexpected("Missing SDK compiler artifact import: " + import);
            } else if (auto value = self(self, found->second); !value) return value;
        }
        state[index] = 2;
        return {};
    };
    for (size_t index = 0; index < result.mArtifacts.size(); ++index)
        if (auto value = visit(visit, index); !value) return std::unexpected(value.error());
    // A source-free root bundle is only produced after the generator has
    // serialized its complete context into the master PCH. For that explicit
    // package form, keep the PCH and its compiler artifacts together instead
    // of requiring unavailable implicit-module sources to rebuild the AST.
    size_t sourceFreePchPackage = packages.size();
    for (size_t index = 0; index < packages.size(); ++index) {
        if (!packageSectionSizes[index].contains("source-stubs") || packages[index].mManifest.mAstPath.empty())
            continue;
        if (sourceFreePchPackage != packages.size() || !packageSectionSizes[index].contains("ast")
            || packageSectionSizes[index].at("ast") == 0) {
            sourceFreePchPackage = packages.size();
            break;
        }
        sourceFreePchPackage = index;
    }
    bool sameContext = sourceFreePchPackage != packages.size();
    if (sameContext) {
        auto& context = packages[sourceFreePchPackage].mManifest.mContext;
        for (size_t index = 0; index < packages.size(); ++index) {
            auto& manifest = packages[index].mManifest;
            if (manifest.mContext.empty() || manifest.mContext == context) continue;
            // Independent metadata-only roots need no compiler artifacts.
            if (manifest.mAstPath.empty() && packageSectionSizes[index].contains("source-stubs")
                && packageArtifacts[index].empty())
                continue;
            sameContext = false;
            break;
        }
    }
    if (includeAst && sameContext) result.mRebuildAst = false;
    includeAst          = includeAst && !result.mRebuildAst;
    std::string overlay = "version: 0\ncase-sensitive: false\nuse-external-names: false\nroots:";
    bool        hasOverlayRoots{};
    phmap::flat_hash_map<fs::path, fs::path> directories;
    phmap::flat_hash_map<fs::path, size_t>   mapped;
    std::vector<SourceRestore>               pendingSources;
    pendingSources.reserve(sources.size());
    auto restoreSources = [&]() -> Result<> {
        std::vector<Result<>> statuses(pendingSources.size());
        std::atomic_size_t    next{};
        auto                  restore = [&] {
            for (;;) {
                auto index = next.fetch_add(1, std::memory_order_relaxed);
                if (index >= pendingSources.size()) break;
                statuses[index] = pendingSources[index].run();
            }
        };
        {
            std::vector<std::jthread> workers;
            auto                      concurrency =
                std::min<size_t>(std::clamp(std::thread::hardware_concurrency(), 1u, 4u), pendingSources.size());
            for (size_t index = 1; index < concurrency; ++index) workers.emplace_back(restore);
            restore();
        }
        for (auto& status : statuses)
            if (!status) return status;
        pendingSources.clear();
        return {};
    };
    auto redirect = [&](ContextPackage const& package,
                        std::string const&    original,
                        std::string_view      entry,
                        int64_t               time,
                        uint64_t              size,
                        bool                  ast,
                        bool                  shared     = false,
                        bool                  sourceStub = false) -> Result<> {
        auto path = pathValue(original).lexically_normal();
        if (!path.is_absolute()) return std::unexpected("SDK source path is not absolute: " + original);
        if (auto found = mapped.find(path); found != mapped.end()) {
            if (!shared) return std::unexpected("Duplicate SDK source ownership: " + original);
            if (auto restored = restoreSources(); !restored) return restored;
            auto& previous  = result.mFiles[found->second];
            auto  temporary = output / "duplicate-artifact";
            auto  extracted = package.mArchive.extract(entry, temporary);
            if (!extracted) return extracted;
            auto equal = previous.mModified == time && sameFile(previous.mPath, temporary);
            fs::remove(temporary);
            if (!equal) return std::unexpected("Conflicting SDK compiler artifact: " + original);
            return {};
        }
        mapped.emplace(path, result.mFiles.size());
        auto root = path.parent_path();
        // Pick roots from the complete context, independent of package order.
        // Overlapping directory-remap entries hide each other's children.
        for (auto candidate = root; !candidate.empty();) {
            if (roots.contains(candidate)) root = candidate;
            auto parent = candidate.parent_path();
            if (parent == candidate) break;
            candidate = std::move(parent);
        }
        auto rootText = pathText(root);
        auto storage  = sourceCache.empty() ? output / "sources" / std::to_string(directories.size())
                                            : sourceCache / Archive::fingerprint(std::as_bytes(std::span(rootText)));
        auto [found, inserted] = directories.try_emplace(root, std::move(storage));
        if (inserted) {
            overlay         += "\n  - type: directory-remap\n    name: " + quote(rootText)
                             + "\n    external-contents: " + quote(pathText(fs::absolute(found->second)));
            hasOverlayRoots  = true;
        }
        auto            file = fs::absolute(found->second / path.lexically_relative(root));
        std::error_code cacheError;
        auto            cachedSize = sourceCache.empty() ? 0 : fs::file_size(file, cacheError);
        auto            cached     = !sourceCache.empty() && !cacheError && cachedSize == size;
        auto            modified   = std::chrono::time_point_cast<fs::file_time_type::duration>(
            std::chrono::sys_time<std::chrono::nanoseconds>(std::chrono::nanoseconds(time))
        );
        auto timestamp = std::chrono::clock_cast<std::chrono::file_clock>(modified);
        if (cached) cached = fs::last_write_time(file, cacheError) == timestamp && !cacheError;
        if (sourceStub || !cached) {
            fs::remove(file, cacheError);
            SourceRestore restore{&package.mArchive, std::string(entry), file, timestamp, size, sourceStub};
            if (ast) {
                if (auto restored = restore.run(); !restored) return restored;
            } else pendingSources.push_back(std::move(restore));
        }
        result.mFiles.push_back({package.mManifest.mName, original, file, time, ast});
        return {};
    };
    for (size_t packageIndex = 0; packageIndex < packages.size(); ++packageIndex) {
        auto& package = packages[packageIndex];
        auto  entries = package.mArchive.entries();
        for (auto& artifact : packageArtifacts[packageIndex]) {
            // Named modules remain semantic inputs in source mode. Their source
            // and import graph are also available for a compiler consumer to
            // rebuild; ordinary header modules rebuild from module maps.
            if (includeAst || artifact.mStandardModule)
                if (auto value = redirect(
                        package,
                        artifact.mOriginalPath,
                        artifact.mEntry,
                        artifact.mModified,
                        packageSectionSizes[packageIndex].at(artifact.mEntry),
                        true,
                        true
                    );
                    !value)
                    return std::unexpected(value.error());
        }
        if (includeAst && std::ranges::find(entries, "ast-context/metadata") != entries.end()) {
            auto bytes = package.mArchive.read("ast-context/metadata");
            if (!bytes) return std::unexpected(bytes.error());
            ContextAst context;
            auto error = glz::read<glz::opts{.format = glz::BEVE, .error_on_missing_keys = true}>(context, *bytes);
            if (error) return std::unexpected(glz::format_error(error));
            if (error.count != bytes->size()) return std::unexpected("Unexpected trailing SDK context metadata");
            if (auto value = redirect(
                    package,
                    context.mAstPath,
                    "ast-context/ast",
                    context.mAstModified,
                    packageSectionSizes[packageIndex].at("ast-context/ast"),
                    true
                );
                !value)
                return std::unexpected(value.error());
            if (auto value = redirect(
                    package,
                    context.mSourcePath,
                    "ast-context/source",
                    context.mSourceModified,
                    packageSectionSizes[packageIndex].at("ast-context/source"),
                    false
                );
                !value)
                return std::unexpected(value.error());
        }
        if (includeAst && !package.mManifest.mAstPath.empty()) {
            if (auto value = redirect(
                    package,
                    package.mManifest.mAstPath,
                    "ast",
                    package.mManifest.mAstModified,
                    packageSectionSizes[packageIndex].at("ast"),
                    true
                );
                !value)
                return std::unexpected(value.error());
        }
        bool const sourceStubPackage = std::ranges::find(entries, "source-stubs") != entries.end();
        if (materializeSources || (sourceLocationStubs && includeAst)) {
            for (auto& source : package.mManifest.mSources) {
                if (!materializeSources && !sourceStubPackage
                    && !packageSectionSizes[packageIndex].contains("tokens/" + source.mEntry))
                    continue;
                if (auto value = redirect(
                        package,
                        source.mOriginalPath,
                        source.mEntry,
                        source.mModified,
                        packageSectionSizes[packageIndex].at(source.mEntry),
                        false,
                        false,
                        !materializeSources && sourceLocationStubs
                    );
                    !value)
                    return std::unexpected(value.error());
            }
        }
    }
    if (auto restored = restoreSources(); !restored) return std::unexpected(restored.error());
    if (!hasOverlayRoots) overlay += " []";
    overlay         += '\n';
    result.mOverlay  = fs::absolute(output / "overlay.yaml");
    fs::create_directories(result.mOverlay.parent_path());
    std::ofstream stream(result.mOverlay, std::ios::binary | std::ios::trunc);
    stream << overlay;
    stream.close();
    if (!stream) return std::unexpected("Cannot write SDK VFS overlay");
    return result;
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

Result<std::vector<std::string>> Manifest::contextArguments(ContextFiles const& files, bool includeAst) const {
    includeAst = includeAst && !files.mRebuildAst;
    std::vector<std::string>          result;
    auto&                             arguments = mArguments;
    phmap::flat_hash_set<std::string> expanded, active;
    auto                              expandPch = [&](auto&& self, std::string const& path) -> Result<> {
        if (expanded.contains(path)) return {};
        if (!active.insert(path).second) return std::unexpected("Cyclic external PCH imports: " + path);
        auto found = std::ranges::find(files.mArtifacts, path, &CompilerArtifact::mOriginalPath);
        if (found == files.mArtifacts.end() || found->mSourcePath.empty())
            return std::unexpected("Missing source for external SDK PCH: " + path);
        for (auto& dependency : found->mImports) {
            auto imported = std::ranges::find(files.mArtifacts, dependency, &CompilerArtifact::mOriginalPath);
            if (imported == files.mArtifacts.end())
                return std::unexpected("Missing external PCH import: " + dependency);
            if (imported->mModuleName.empty())
                if (auto value = self(self, dependency); !value) return value;
        }
        result.insert(result.end(), {"-include", found->mSourcePath});
        active.erase(path);
        expanded.insert(path);
        return {};
    };
    for (size_t index = 0; index < arguments.size(); ++index) {
        auto& argument = arguments[index];
        if (argument == "-ivfsoverlay" || argument == "-fmodules-cache-path" || argument == "-fprebuilt-module-path"
            || argument == "-working-directory") {
            if (++index == arguments.size()) return std::unexpected("Incomplete SDK compiler arguments");
            continue;
        }
        if (argument.starts_with("-ivfsoverlay=") || argument.starts_with("-fmodules-cache-path=")
            || argument.starts_with("-fprebuilt-module-path=") || argument.starts_with("-working-directory="))
            continue;
        if (!includeAst && argument == "-include-pch") {
            if (++index == arguments.size()) return std::unexpected("Incomplete external PCH argument");
            if (auto value = expandPch(expandPch, arguments[index]); !value) return std::unexpected(value.error());
            continue;
        }
        if (!includeAst && (argument == "-fmodule-file" || argument.starts_with("-fmodule-file="))) {
            if (argument == "-fmodule-file" && ++index == arguments.size())
                return std::unexpected("Incomplete module file argument");
            continue;
        }
        result.push_back(argument);
    }
    // Driver defaults on the exporting machine are part of the archived
    // context too. Search their virtual identities without probing an installed
    // toolchain on the consumer's machine.
    // Re-adding a quote-only root as a system path leaks its headers into
    // angle includes. It also changes precedence for -I and -idirafter.
    phmap::flat_hash_set<std::string> explicitRoots;
    for (size_t index = 0; index < arguments.size(); ++index) {
        for (std::string_view prefix : {"-iquote", "-idirafter", "-isystem", "-I", "/I", "/imsvc", "/external:I"}) {
            if (!arguments[index].starts_with(prefix)) continue;
            auto root = std::string_view(arguments[index]).substr(prefix.size());
            if (root.empty() && index + 1 < arguments.size()) root = arguments[++index];
            if (!root.empty()) explicitRoots.insert(pathText(pathValue(root).lexically_normal()));
            break;
        }
    }
    for (auto& directory : mIncludePaths)
        if (!explicitRoots.contains(pathText(pathValue(directory).lexically_normal())))
            result.insert(result.end(), {"-isystem", directory});
    // Resolve names explicitly rather than relying on build-machine prebuilt
    // search directories, including modules loaded through transitive imports.
    for (auto& artifact : files.mArtifacts)
        if (artifact.mStandardModule) {
            auto file = std::ranges::find(files.mFiles, artifact.mOriginalPath, &SourceMapping::mOriginalPath);
            if (file == files.mFiles.end()) return std::unexpected("Missing named SDK module: " + artifact.mModuleName);
            // The PCM-to-object backend does not apply VFS driver options.
            result.push_back("-fmodule-file=" + artifact.mModuleName + '=' + pathText(file->mPath));
        }
    result.insert(result.end(), {"-ivfsoverlay", pathText(files.mOverlay)});
    if (std::ranges::any_of(files.mArtifacts, [](auto& value) { return !value.mModuleName.empty(); })) {
        result.push_back("-fmodules-cache-path=" + pathText(files.mOverlay.parent_path() / "module-cache"));
        if (includeAst) result.insert(result.end(), {"-Xclang", "-fallow-pch-with-different-modules-cache-path"});
    }
    return result;
}
} // namespace lr::native_data
