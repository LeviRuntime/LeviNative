#include "lr/generate/Cache.h"
#include <algorithm>
#include <array>
#include <fstream>
#include <glaze/json.hpp>
#include <iostream>
#include <llvm/ADT/ScopeExit.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/BLAKE3.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/SHA256.h>
#include <parallel_hashmap/phmap.h>

namespace lr::native::generate {
struct CacheRecord {
public:
    struct FileStamp {
    public:
        std::string mPath;
        std::string mHash;
        int64_t     mModified{};

    public:
        bool unchanged() const {
            std::error_code error;
            auto            path = pathValue(mPath);
            if (!fs::is_regular_file(path, error) || modified(path) != mModified) return false;
            auto hash = GenerationCache::fileHash(path);
            return hash && *hash == mHash;
        }
    };

    struct PackageStamp {
        FileStamp   mOutput;
        std::string mInput;
    };

    struct SymbolStamp {
        std::string mKey;
        std::string mSymbol;
    };

    uint32_t                  mVersion{1};
    std::string               mSignature;
    std::vector<FileStamp>    mSources;
    std::vector<PackageStamp> mPackages;
    std::string               mEnvironment;
    std::string               mSymbolHash;
    std::vector<SymbolStamp>  mSymbols;

public:
    bool unchanged(std::string_view signature) const {
        return mSignature == signature && !mPackages.empty() && std::ranges::all_of(mSources, &FileStamp::unchanged)
            && std::ranges::all_of(mPackages, &FileStamp::unchanged, &PackageStamp::mOutput);
    }

    std::string        symbolHash() const;
    static CacheRecord read(fs::path const& path);
    void               write(fs::path const& path) const;
};

std::string GenerationCache::digest(std::span<std::byte const> bytes) {
    return llvm::toHex(llvm::SHA256::hash({reinterpret_cast<uint8_t const*>(bytes.data()), bytes.size()}), true);
}

native_data::Result<std::string> GenerationCache::fileHash(fs::path const& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return std::unexpected("Cannot read cache input: " + pathText(path));
    llvm::SHA256            hash;
    std::array<char, 65536> buffer;
    while (input) {
        input.read(buffer.data(), buffer.size());
        hash.update(llvm::StringRef(buffer.data(), size_t(input.gcount())));
    }
    if (!input.eof()) return std::unexpected("Cannot hash cache input: " + pathText(path));
    return llvm::toHex(hash.final(), true);
}

std::string CacheRecord::symbolHash() const {
    llvm::SHA256 hash;
    hash.update(mEnvironment);
    for (auto& entry : mSymbols) {
        hash.update(std::to_string(entry.mKey.size()) + ':');
        hash.update(entry.mKey);
        hash.update(std::to_string(entry.mSymbol.size()) + ':');
        hash.update(entry.mSymbol);
    }
    return llvm::toHex(hash.final(), true);
}

CacheRecord CacheRecord::read(fs::path const& path) {
    if (!fs::is_regular_file(path)) return {};
    auto buffer = llvm::MemoryBuffer::getFile(pathText(path));
    if (!buffer) throw std::runtime_error("Cannot read " + pathText(path));
    CacheRecord record;
    if (glz::read_json(record, std::string_view((*buffer)->getBuffer()))) return {};
    return record;
}

void CacheRecord::write(fs::path const& path) const {
    auto json = glz::write_json(*this);
    if (!json) throw std::runtime_error(glz::format_error(json.error()));
    writeText(path, *json);
}

struct GenerationCache::Impl {
    fs::path                                       mPath;
    CacheRecord                                    mRecord;
    std::vector<CacheRecord::PackageStamp>         mPrevious;
    phmap::flat_hash_map<fs::path, size_t>         mInputs;
    std::string                                    mGenerator;
    bool                                           mHit{};
    phmap::flat_hash_map<std::string, std::string> mSymbols;
    size_t                                         mReused{};
    size_t                                         mReusedIds{};
    size_t                                         mIds{};
};

GenerationCache::~GenerationCache() = default;

GenerationCache::GenerationCache(
    Project const&                  options,
    fs::path const&                 input,
    std::vector<std::string> const& arguments,
    std::vector<Package> const&     dependencies
)
: mCompression(options.mCompression) {
    auto recordPath = input.parent_path() / "generation-cache.json";
    auto previous   = options.mIncremental ? CacheRecord::read(recordPath) : CacheRecord{};
    // A failed generation must never leave a usable success marker.
    fs::remove(recordPath);
    if (!options.mIncremental) return;
    mImpl        = std::make_unique<Impl>();
    mImpl->mPath = recordPath;

    llvm::SHA256 signature;
    auto         append = [&](std::string_view value) {
        signature.update(std::to_string(value.size()) + ':');
        signature.update(value);
    };
    auto paths = [&](auto& values) {
        append(std::to_string(values.size()));
        for (auto& value : values) append(pathText(value));
    };
    auto strings = [&](auto& values) {
        append(std::to_string(values.size()));
        for (auto& value : values) append(value);
    };
    append(options.mCommand);
    append(options.mName);
    append(pathText(options.mOutput));
    append(pathText(fs::current_path()));
    append(std::to_string(options.mCompression.mLevel));
    append(options.mOmitSourceSections ? "omit-source-sections" : "include-source-sections");
    append(options.mOmitAstSection ? "omit-ast" : "include-ast");
    append(options.mSplitSystem ? "split-system" : "owned-system-types");
    paths(options.mRoots);
    paths(options.mHeaders);
    paths(options.mScans);
    strings(arguments);
    strings(options.mLinks);
    strings(options.mLibraries);
    strings(options.mStaticLibraries);
    strings(options.mHeaderDirectories);
    for (auto& resource : options.mResources) {
        append(resource.mName);
        append(pathText(resource.mFile));
        append(checked(fileHash(resource.mFile)));
    }
    append(std::to_string(options.mOwners.size()));
    for (auto& owner : options.mOwners) {
        append(owner.mName);
        append(pathText(owner.mRoot));
        strings(owner.mLinks);
        strings(owner.mLibraries);
        strings(owner.mStaticLibraries);
    }
    append(std::to_string(options.mPackageDependencies.size()));
    for (auto& [name, dependency] : options.mPackageDependencies) {
        append(name);
        append(dependency);
    }
    for (auto& package : dependencies) {
        append(pathText(package.mPath));
        append(checked(fileHash(package.mPath)));
    }
    auto tools = Toolchain::current();
    // Both executables are checked on every invocation, including full cache hits.
    auto toolHash = [](fs::path const& path) {
        auto buffer = llvm::MemoryBuffer::getFile(pathText(path), false, false);
        if (!buffer) throw std::runtime_error("Cannot read SDK tool: " + pathText(path));
        llvm::BLAKE3 hash;
        hash.update((*buffer)->getBuffer());
        return llvm::toHex(hash.final(), true);
    };
    mImpl->mGenerator = toolHash(tools.mGenerator);
    append(mImpl->mGenerator);
    append(toolHash(tools.mCompiler));

    // Re-run preprocessing to observe negative include lookups, shadowing,
    // environment-dependent search paths, and volatile predefined macros.
    // Verbose driver output also captures effective target/ABI/config options.
    auto command = arguments;
    bool cl      = std::ranges::find(command, "--driver-mode=cl") != command.end();
    command.insert(command.end(), {"-E", "-v"});
    command.emplace_back(cl ? "/clang:-dD" : "-dD");
    command.emplace_back(cl ? "/clang:-CC" : "-CC");
    command.push_back(pathText(input));
    auto response = input.parent_path() / "cache-preprocess.rsp";
    auto output   = pathText(input.parent_path() / "cache-preprocess.ii");
    auto errors   = pathText(input.parent_path() / "cache-preprocess.log");
    auto cleanup  = llvm::scope_exit([&] {
        std::error_code ignored;
        fs::remove(response, ignored);
        fs::remove(pathValue(output), ignored);
        fs::remove(pathValue(errors), ignored);
    });
    writeText(response, Compilation::responseText(command));
    std::string                                   compilerText = pathText(tools.mCompiler);
    std::string                                   responseArg  = '@' + pathText(response);
    std::array<llvm::StringRef, 2>                raw{compilerText, responseArg};
    std::array<std::optional<llvm::StringRef>, 3> redirects{llvm::StringRef{}, output, errors};
    std::string                                   executionError;
    auto status = llvm::sys::ExecuteAndWait(compilerText, raw, std::nullopt, redirects, 0, 0, &executionError);
    if (status != 0) {
        auto diagnostics = llvm::MemoryBuffer::getFile(errors);
        if (diagnostics) executionError += '\n' + (*diagnostics)->getBuffer().str();
        throw std::runtime_error("Incremental preprocessing failed: " + executionError);
    }
    append(checked(fileHash(pathValue(errors))));
    mImpl->mRecord.mEnvironment = llvm::toHex(signature.result(), true);
    append(checked(fileHash(pathValue(output))));
    mImpl->mRecord.mSignature = llvm::toHex(signature.final(), true);
    if (previous.mVersion != 1) return;
    if (previous.unchanged(mImpl->mRecord.mSignature)) {
        mImpl->mHit = true;
        previous.write(recordPath);
        std::cout << "SDK_CACHE_HIT " << options.mName << '\n';
        return;
    }
    mImpl->mPrevious = std::move(previous.mPackages);
    if (previous.mEnvironment == mImpl->mRecord.mEnvironment && previous.mSymbolHash == previous.symbolHash()) {
        mImpl->mSymbols.reserve(previous.mSymbols.size());
        for (auto& entry : previous.mSymbols)
            mImpl->mSymbols.try_emplace(std::move(entry.mKey), std::move(entry.mSymbol));
    }
}

bool GenerationCache::hit() const { return mImpl && mImpl->mHit; }

std::string GenerationCache::findSymbol(std::string const& key) {
    auto found = mImpl->mSymbols.find(key);
    if (found == mImpl->mSymbols.end()) return {};
    if (key.starts_with("usr|")) ++mImpl->mReusedIds;
    else ++mImpl->mReused;
    return found->second;
}

void GenerationCache::recordSymbol(std::string key, std::string const& symbol) {
    if (key.starts_with("usr|")) ++mImpl->mIds;
    mImpl->mRecord.mSymbols.push_back({std::move(key), symbol});
}

std::string GenerationCache::captureInputs(Compilation const& compilation, bool bundle) {
    if (mImpl) {
        // Only the frontend needs the previous symbol index. Release it before partitioning.
        decltype(mImpl->mSymbols){}.swap(mImpl->mSymbols);
        auto count = compilation.mFiles.size() + compilation.mArtifacts.size();
        mImpl->mInputs.reserve(count);
        mImpl->mRecord.mSources.reserve(count);
    }

    auto capture = [&](fs::path const& file, std::string const& original, int64_t timestamp) {
        auto hash = checked(fileHash(file));
        if (mImpl) {
            auto& sources = mImpl->mRecord.mSources;
            mImpl->mInputs.try_emplace(file, sources.size());
            sources.push_back({original, hash, timestamp});
        }
        return hash;
    };

    // Only bundle signatures include compiler artifacts and source names.
    std::string signature;
    if (bundle || mImpl) {
        for (auto& artifact : compilation.mArtifacts) {
            auto path = pathValue(artifact.mOriginalPath);
            // Virtual imports are already covered by their archive identities.
            if (!fs::is_regular_file(path)) continue;
            auto hash = capture(path, artifact.mOriginalPath, modified(path));
            if (bundle) signature += '\n' + artifact.mOriginalPath + ':' + hash;
        }
    }
    for (auto& file : compilation.mFiles) {
        auto path  = pathText(file.mPath);
        signature += '\n';
        if (bundle) signature += path + ':';
        signature += capture(file.mFile, path, file.mModified);
    }
    return signature;
}

void GenerationCache::publish(fs::path const& output, std::span<native_data::Entry const> entries) {
    if (!mImpl) {
        checked(native_data::Archive::write(output, entries, mCompression));
        return;
    }
    // Compare complete serialized package inputs, including the context and
    // source timestamps. Sharing a name or declarations is never sufficient.
    llvm::SHA256 hash;
    auto         append = [&](std::string_view value) {
        hash.update(std::to_string(value.size()) + ':');
        hash.update(value);
    };
    append(mImpl->mGenerator);
    append(std::to_string(mCompression.mLevel));
    for (auto& entry : entries) {
        append(entry.mName);
        append(entry.mOmitted ? std::to_string(entry.mOmittedSize) : "payload");
        if (entry.mFile.empty()) append(digest(entry.mBytes));
        else if (auto it = mImpl->mInputs.find(entry.mFile); it != mImpl->mInputs.end())
            append(mImpl->mRecord.mSources[it->second].mHash);
        else append(checked(fileHash(entry.mFile)));
    }
    auto input = llvm::toHex(hash.final(), true);
    auto path  = pathText(output);
    auto found = std::ranges::find_if(mImpl->mPrevious, [&](auto& value) {
        return value.mOutput.mPath == path && value.mInput == input;
    });
    if (found != mImpl->mPrevious.end() && found->mOutput.unchanged()) {
        mImpl->mRecord.mPackages.push_back(*found);
        std::cout << "SDK_PACKAGE_CACHE_HIT " << pathText(output.stem()) << '\n';
        return;
    }
    checked(native_data::Archive::write(output, entries, mCompression));
    mImpl->mRecord.mPackages.push_back({
        {path, checked(fileHash(output)), modified(output)},
        std::move(input)
    });
}

void GenerationCache::finish() {
    if (!mImpl || !std::ranges::all_of(mImpl->mRecord.mSources, &CacheRecord::FileStamp::unchanged)) return;
    mImpl->mRecord.mSymbolHash = mImpl->mRecord.symbolHash();
    mImpl->mRecord.write(mImpl->mPath);
    std::cout << "SDK_DECLARATION_INDEX reused=" << mImpl->mReusedIds << " total=" << mImpl->mIds << '\n';
    std::cout << "SDK_SYMBOL_INDEX reused=" << mImpl->mReused
              << " total=" << mImpl->mRecord.mSymbols.size() - mImpl->mIds << '\n';
}
} // namespace lr::native::generate
