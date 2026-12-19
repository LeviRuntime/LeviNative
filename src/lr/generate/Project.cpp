#include "lr/generate/Project.h"
#include "lr/generate/Cache.h"
#include "lr/generate/Encoding.h"
#include <llvm/ADT/ScopeExit.h>
#include <llvm/Support/Duration.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/raw_ostream.h>
#if defined(_WIN32)
#  include <Windows.h>
#endif
#include <algorithm>
#include <chrono>
#include <iostream>

namespace lr::native::generate {
using native_data::Entry;

void Project::progress(size_t current, size_t total, std::string_view message) const {
    if (mProgress) std::cout << "SDK_PROGRESS " << current << ' ' << total << ' ' << message << '\n' << std::flush;
}

void Project::generate() const {
    if (mCommand == "pack") {
        if (!native_data::Manifest::validName(mName) || mOutput.empty() || mResources.empty())
            throw std::runtime_error("pack requires --name, --output and --resource or --resource-dir");
    } else if (
        !native_data::Manifest::validName(mName) || mRoots.empty() || mOutput.empty()
        || (mCommand == "build" && mHeaders.empty())
    ) {
        throw std::runtime_error(
            mCommand == "bundle" ? "bundle requires --name, --root and --output"
                                 : "build requires --name, --output, --header and --root"
        );
    }

    fs::create_directories(mOutput);
#if defined(_WIN32)
    auto key   = pathKey(fs::weakly_canonical(mOutput));
    auto hash  = native_data::Archive::fingerprint(std::as_bytes(std::span(key)));
    auto name  = L"Local\\LeviNativeGenerate." + std::wstring(hash.begin(), hash.end());
    auto mutex = CreateMutexW(nullptr, false, name.c_str());
    if (!mutex) throw std::runtime_error("Cannot create SDK output mutex: " + std::to_string(GetLastError()));
    llvm::scope_exit closeMutex([&] { CloseHandle(mutex); });
    auto             status = WaitForSingleObject(mutex, 0);
    if (status == WAIT_TIMEOUT) {
        std::cerr << "SDK_GENERATION_WAIT " << pathText(mOutput) << '\n' << std::flush;
        status = WaitForSingleObject(mutex, INFINITE);
    }
    if (status != WAIT_OBJECT_0 && status != WAIT_ABANDONED)
        throw std::runtime_error("Cannot lock SDK output: " + std::to_string(GetLastError()));
    llvm::scope_exit unlockMutex([&] { ReleaseMutex(mutex); });
#else
    // Keep the file: unlinking a released lock could give queued/new writers
    // different files to lock. OS locks disappear even after process termination.
    auto                 path = pathText(mOutput / ".levinative-generate.lock");
    std::error_code      error;
    llvm::raw_fd_ostream stream(
        path,
        error,
        llvm::sys::fs::CD_OpenAlways,
        llvm::sys::fs::FA_Read | llvm::sys::fs::FA_Write,
        llvm::sys::fs::OF_None
    );
    if (error) throw std::runtime_error("Cannot open SDK output lock " + path + ": " + error.message());
    auto lock = stream.tryLockFor(std::chrono::milliseconds::zero());
    if (!lock) {
        error = llvm::errorToErrorCode(lock.takeError());
        if (error != std::errc::no_lock_available)
            throw std::runtime_error("Cannot lock SDK output " + path + ": " + error.message());
        std::cerr << "SDK_GENERATION_WAIT " << pathText(mOutput) << '\n' << std::flush;
        lock = stream.lock();
        if (!lock) throw std::runtime_error("Cannot lock SDK output " + path + ": " + llvm::toString(lock.takeError()));
    }
#endif

    if (mCommand == "pack") return pack();
    Build(*this).run();
}

Project::Build::Build(Project const& project)
: mProject(project),
  mBundle(project.mCommand == "bundle"),
  mMode(
      project.mOmitAstSection && project.mOmitSourceSections ? Compilation::Mode::MetadataWithDirectives
                                                             : Compilation::Mode::Metadata
  ),
  mWork(
      (project.mWorkDirectory.empty() ? project.mOutput : project.mWorkDirectory) / pathValue(project.mName + ".build")
  ),
  mDependencies(project.mDependencies),
  mArguments(project.mArguments),
  mHeaders(project.mHeaders) {}

void Project::Build::run() {
    mProject.progress(0, 8, "Collecting headers");
    if (mBundle) prepareBundle();
    auto writeInput = [&] {
        std::string code;
        for (auto& header : mHeaders) code += "#include " + quoteText(pathText(header)) + '\n';
        writeText(mInput, code, true);
    };
    writeInput();

    mProject.progress(1, 8, "Preparing dependencies");
    auto& packages = mDependencies.mPackages;
    if (mProject.mOmitAstSection && std::ranges::all_of(packages, [](Package const& dependency) {
        return dependency.mManifest.mAstPath.empty() && dependency.mArchive.sectionSize("source-stubs");
    })) {
        for (auto& dependency : packages) dependency.addMetadataDependency(mArguments);
    } else if (!packages.empty()) {
        mDependencyAst = mDependencies.prepare(mWork / "dependencies", mArguments);
    }
    mArguments.insert(mArguments.end(), {"-x", "c++-header"});
    mProject.progress(2, 8, "Checking generation cache");
    auto cache = std::make_unique<GenerationCache>(mProject, mInput, mArguments, packages);
    if (cache->hit()) {
        mProject.progress(8, 8, "Cache hit");
        return;
    }
    std::unique_ptr<clang::ASTUnit> unit;
    if (mBundle) {
        mProject.progress(3, 8, "Resolving header order");
        auto ordered = checked(Compilation::orderHeaders(mInput, mArguments, mHeaders));
        unit         = std::move(ordered.mUnit);
        if (ordered.mChanged) {
            writeInput();
            cache = std::make_unique<GenerationCache>(mProject, mInput, mArguments, packages);
        }
        std::string saved;
        for (auto& header : mHeaders) saved += pathText(header) + '\n';
        writeText(mWork / "header-order.txt", saved, true);
    }
    llvm::scope_exit sourceCacheCleanup([&] {
        std::error_code error;
        fs::remove_all(mWork / "source-cache", error);
    });
    mProject.progress(4, 8, "Parsing headers");
    auto   imported    = mDependencies.importedSources(mDependencyAst);
    size_t phase       = 4;
    auto   compilation = checked(
        Compilation::compile(mInput, mAst, mArguments, imported, mMode, cache->active(), [&](std::string_view message) {
        mProject.progress(++phase, 8, message);
    }, std::move(unit), mDependencyAst)
    );

    mProject.progress(7, 8, "Hashing and partitioning metadata");
    mSourceSignature = cache->captureInputs(compilation, mBundle);
    if (mBundle) writeBundle(compilation, *cache);
    else writePackage(compilation, *cache);
    cache->finish();
    mProject.progress(8, 8, "Generated");
}

native_data::Manifest Project::Build::makeManifest(std::string const& name, Compilation const& compilation) const {
    native_data::Manifest manifest;
    manifest.mName         = name;
    manifest.mCompiler     = compilation.mCompiler;
    manifest.mTarget       = compilation.mTarget;
    manifest.mArguments    = mProject.mArguments;
    manifest.mIncludePaths = compilation.mReflection.mSearchPaths;
    if (mBundle) manifest.mAstProvider = mProject.mName;
    return manifest;
}

void Project::Build::writePackage(Compilation& compilation, GenerationCache& cache) const {
    auto&                 reflection = compilation.mReflection;
    native_data::Metadata metadata;
    auto&                 manifest = metadata.mManifest;
    manifest                       = makeManifest(mProject.mName, compilation);
    if (!mProject.mOmitAstSection) {
        manifest.mAstPath     = pathText(mAst);
        manifest.mAstModified = modified(mAst);
    }
    manifest.mLinks            = mProject.mLinks;
    manifest.mStaticLibraries  = mProject.mStaticLibraries;
    manifest.mRuntimeLibraries = mProject.mLibraries;
    for (auto& header : mHeaders) manifest.mHeaders.push_back(pathText(header));
    for (auto& dependency : mDependencies.mPackages) {
        if (dependency.mManifest.mCompiler != manifest.mCompiler || dependency.mManifest.mTarget != manifest.mTarget)
            throw std::runtime_error("SDK compiler/target mismatch");
        manifest.mDependencies.push_back({dependency.mManifest.mName, dependency.mArchive.identity()});
    }
    std::vector<Entry> entries;
    mDependencies.archive(mDependencyAst, entries);
    mDependencies.archiveCompilerArtifacts(compilation, mDependencyAst, entries);
    archiveSources(compilation, manifest, entries);
    manifest.mContext      = Package::buildContext(manifest, mSourceSignature);
    metadata.mDeclarations = native_data::Collection::organize(std::move(reflection.mDeclarations));
    metadata.mTypes        = std::move(reflection.mTypes);
    reflection.mSyntax.drain([&](auto&& node) { metadata.mSyntax.push_back(std::move(node).intoNode()); });
    reflection.restoreLocations(metadata.mSyntax);
    EncodedMetadata encoded;
    auto            summary = encoded.append(mWork / "metadata.beve", metadata, entries);
    entries.push_back(summary.write());
    if (!mProject.mOmitAstSection) entries.push_back({"ast", {}, mAst});
    if (mProject.mOmitSourceSections) entries.push_back(EncodedMetadata::sourceStubs());
    mProject.archiveResources(entries);
    auto output = mProject.mOutput / pathValue(mProject.mName + ".bin");
    cache.publish(output, entries);
    std::cout << pathText(output) << ": " << summary.mDeclarations << " declarations, " << manifest.mSources.size()
              << " owned sources\n";
}

} // namespace lr::native::generate
