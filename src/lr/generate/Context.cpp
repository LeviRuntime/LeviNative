#include "lr/generate/Cache.h"
#include "lr/generate/Encoding.h"
#include <algorithm>
#include <deque>
#include <glaze/beve.hpp>
#include <iostream>
#include <parallel_hashmap/phmap.h>
#include <set>

namespace lr::native::generate {

std::string Package::buildContext(native_data::Manifest const& manifest, std::string_view sourceSignature) {
    std::string signature = manifest.mCompiler + '\n' + manifest.mTarget;
    for (auto& argument : manifest.mArguments) signature += '\n' + argument;
    for (auto& dependency : manifest.mDependencies) signature += '\n' + dependency.mIdentity;
    for (auto& library : manifest.mStaticLibraries) signature += "\nstatic:" + library;
    signature += sourceSignature;
    return native_data::Archive::fingerprint(std::as_bytes(std::span(signature)));
}

// A metadata-only dependency cannot supply a parent PCH. During generation
// the consumer includes its headers normally. Verify the same producer inputs
// before excluding their declarations and files from the consumer's archive.
void Package::addMetadataDependency(std::vector<std::string>& arguments) const {
    std::string sourceSignature;
    for (auto& source : mManifest.mSources)
        sourceSignature += '\n' + checked(GenerationCache::fileHash(pathValue(source.mOriginalPath)));
    if (buildContext(mManifest, sourceSignature) != mManifest.mContext)
        throw std::runtime_error("Metadata dependency inputs changed, regenerate " + mManifest.mName);
    for (auto& include : mManifest.mIncludePaths) arguments.push_back("-I" + include);
}

Context::Context(std::vector<fs::path> const& paths) {
    // Recursive loads keep references to the current package's manifest.
    std::deque<Package>                       packages;
    phmap::flat_hash_map<std::string, size_t> indices;
    phmap::flat_hash_map<fs::path, size_t>    files;
    phmap::flat_hash_set<std::string_view>    visiting;
    std::vector<size_t>                       order;
    auto                                      load = [&](auto&& self, fs::path const& path) -> size_t {
        auto file = fs::weakly_canonical(path);
        if (auto found = files.find(file); found != files.end()) return found->second;
        auto archive = checked(native_data::Archive::open(path));
        auto summary = Summary::read(archive);
        if (!native_data::Manifest::validName(summary.mManifest.mName)) throw std::runtime_error("Invalid SDK name");
        if (auto found = indices.find(summary.mManifest.mName); found != indices.end()) {
            if (packages[found->second].mArchive.identity() != archive.identity())
                throw std::runtime_error("Conflicting SDK identity: " + summary.mManifest.mName);
            files.emplace(std::move(file), found->second);
            return found->second;
        }
        auto index = packages.size();
        packages.push_back({path, std::move(archive), std::move(summary.mManifest)});
        auto& manifest = packages.back().mManifest;
        indices.emplace(manifest.mName, index);
        files.emplace(std::move(file), index);
        visiting.insert(manifest.mName);
        for (auto& dependency : manifest.mDependencies) {
            if (!dependency.mContextual && visiting.contains(dependency.mName))
                throw std::runtime_error("Cyclic chained AST dependency: " + dependency.mName);
            auto  loadedIndex = self(self, path.parent_path() / pathValue(dependency.mName + ".bin"));
            auto& loaded      = packages[loadedIndex];
            auto  identity    = dependency.mContextual ? loaded.mManifest.mContext : loaded.mArchive.identity();
            if (loaded.mManifest.mName != dependency.mName || identity.empty() || identity != dependency.mIdentity
                || loaded.mManifest.mCompiler != manifest.mCompiler || loaded.mManifest.mTarget != manifest.mTarget)
                throw std::runtime_error("Incompatible SDK dependency: " + dependency.mName);
        }
        visiting.erase(manifest.mName);
        order.push_back(index);
        return index;
    };
    for (auto& path : paths) load(load, path);
    mPackages.reserve(order.size());
    for (auto index : order) mPackages.push_back(std::move(packages[index]));
}

native_data::ContextFiles Context::materialize(
    fs::path const& output,
    bool            includeAst,
    bool            materializeSources,
    bool            sourceLocationStubs,
    fs::path const& sourceCache
) const {
    std::vector<native_data::ContextPackage> inputs;
    inputs.reserve(mPackages.size());
    for (auto& package : mPackages) inputs.push_back({package.mArchive, package.mManifest});
    return checked(
        native_data::ContextFiles::materialize(
            inputs,
            output,
            includeAst,
            sourceCache,
            materializeSources,
            sourceLocationStubs
        )
    );
}

fs::path Context::prepare(
    fs::path const&           output,
    std::vector<std::string>& arguments,
    bool                      materializeSources,
    bool                      sourceLocationStubs
) const {
    // Archive identities cover the complete payload. Keep restored files under
    // that immutable closure, independent of the consumer's current headers.
    std::string restored  = sourceLocationStubs ? "stubs" : "sources";
    restored             += materializeSources ? "\nmaterialized" : "\nlocations";
    for (auto& package : mPackages) restored += '\n' + package.mManifest.mName + ':' + package.mArchive.identity();
    auto  cache = output / "cache" / native_data::Archive::fingerprint(std::as_bytes(std::span(restored)));
    auto  files = materialize(output, true, materializeSources, sourceLocationStubs, cache);
    auto& root  = mPackages.back();
    native_data::Manifest manifest;
    manifest.mIncludePaths = root.mManifest.mIncludePaths;
    manifest.mArguments    = std::move(arguments);
    arguments              = checked(manifest.contextArguments(files));
    bool chained           = !files.mRebuildAst && !root.mManifest.mAstPath.empty();
    for (auto& package : mPackages) {
        if (&package == &root) continue;
        if (std::ranges::none_of(root.mManifest.mDependencies, [&](auto& dependency) {
            return dependency.mName == package.mManifest.mName;
        }))
            chained = false;
    }
    if (chained) {
        arguments.insert(arguments.end(), {"-include-pch", root.mManifest.mAstPath});
        return pathValue(root.mManifest.mAstPath);
    }
    if (!materializeSources) throw std::runtime_error("Source-free AST emission requires a compatible master PCH");

    // Independent AST files cannot share Clang's type identity. Reconstruct one
    // context from the archived sources, including cyclic header dependencies.
    std::string           signature = Compilation::compilerVersion();
    std::set<std::string> headers;
    for (auto& package : mPackages) {
        signature += '\n' + package.mManifest.mName + ':' + package.mArchive.identity();
        headers.insert(package.mManifest.mHeaders.begin(), package.mManifest.mHeaders.end());
        for (auto& include : package.mManifest.mIncludePaths) arguments.push_back("-I" + include);
    }
    if (headers.empty()) throw std::runtime_error("The SDK context has no entry headers");
    for (auto& argument : arguments) signature += '\n' + argument;
    auto identity = native_data::Archive::fingerprint(std::as_bytes(std::span(signature)));
    auto ast      = fs::absolute(output / pathValue("context-" + identity + ".pch"));
    if (!fs::is_regular_file(ast)) {
        std::string code;
        for (auto& header : headers) code += "#include " + quoteText(header) + '\n';
        auto input = output / pathValue("context-" + identity + ".hpp");
        writeText(input, code);
        auto flags = arguments;
        flags.insert(flags.end(), {"-x", "c++-header"});
        std::cout << "Rebuilding SDK AST context " << identity << '\n' << std::flush;
        checked(Compilation::compile(input, ast, flags, {}, Compilation::Mode::AstOnly));
    }
    // ASTUnit saves the compiler's specific module cache directory, whereas the
    // driver computes it again for the consumer. The local rebuild already used
    // this invocation and source validation remains enabled.
    if (files.mRebuildAst)
        arguments.insert(arguments.end(), {"-Xclang", "-fallow-pch-with-different-modules-cache-path"});
    arguments.insert(arguments.end(), {"-include-pch", pathText(ast)});
    return ast;
}

void Context::writeImport(fs::path const& output) const {
    auto arguments = mPackages.back().mManifest.mArguments;
    prepare(output, arguments);
    auto response  = Compilation::responseText(arguments);
    response      += "-Xclang\n-detailed-preprocessing-record\n";
    writeText(output / "import.rsp", response);
}

void Context::emit(fs::path const& output) const {
    auto arguments   = mPackages.back().mManifest.mArguments;
    auto work        = output;
    work            += ".context";
    auto sourceFree  = std::ranges::any_of(mPackages, [](Package const& value) {
        return value.mArchive.sectionSize("source-stubs").has_value();
    });
    auto ast         = prepare(work, arguments, !sourceFree, sourceFree);
    writeText(output, checked(Compilation::emitCpp(ast, work / "overlay.yaml", std::move(arguments))));
}

void Context::restore(fs::path const& output) const {
    auto& manifest  = mPackages.back().mManifest;
    auto  files     = materialize(output, false);
    auto  arguments = checked(manifest.contextArguments(files, false));
    for (auto& include : manifest.mIncludePaths) arguments.push_back("-I" + include);
    writeText(output / "source.rsp", Compilation::responseText(arguments));
    std::string entry;
    for (auto& header : manifest.mHeaders) entry += "#include " + quoteText(header) + '\n';
    writeText(output / "entry.hpp", entry);
}

void Context::exportSources(fs::path const& output) const {
    for (auto& current : mPackages) {
        auto root = output / pathValue(current.mManifest.mName);
        for (auto& source : current.mManifest.mSources) {
            auto relative = pathValue(source.mRelativePath).lexically_normal();
            if (relative.empty() || relative.is_absolute() || relative.has_root_name() || *relative.begin() == "..")
                throw std::runtime_error("Invalid exported source path");
            checked(current.mArchive.extract(source.mEntry, root / relative));
        }
    }
}

std::vector<std::string> Context::importedSources(fs::path const& parent) const {
    std::vector<std::string> result;
    for (auto& package : mPackages) {
        for (auto& source : package.mManifest.mSources) result.push_back(source.mOriginalPath);
        if (!package.mArchive.sectionSize("ast-context/metadata")) continue;
        auto                    bytes = checked(package.mArchive.read("ast-context/metadata"));
        native_data::ContextAst context;
        auto error = glz::read<glz::opts{.format = glz::BEVE, .error_on_missing_keys = true}>(context, bytes);
        if (error) throw std::runtime_error(glz::format_error(error));
        if (error.count != bytes.size()) throw std::runtime_error("Unexpected trailing SDK context metadata");
        result.push_back(std::move(context.mSourcePath));
    }
    if (!parent.empty() && std::ranges::none_of(mPackages, [&](auto& package) {
        return package.mManifest.mAstPath == pathText(parent);
    })) {
        auto source = parent;
        source.replace_extension(".hpp");
        result.push_back(pathText(source));
    }
    return result;
}

void Context::archive(fs::path const& ast, std::vector<native_data::Entry>& entries) const {
    if (ast.empty()) return;
    // Chained parents are already archived by their owning packages. Only the
    // temporary merged context needs its own PCH and primary source buffer.
    if (std::ranges::any_of(mPackages, [&](auto& package) { return package.mManifest.mAstPath == pathText(ast); }))
        return;
    auto source = ast;
    source.replace_extension(".hpp");
    native_data::Entry metadata{"ast-context/metadata", {}};
    if (auto error = glz::write_beve(
            native_data::ContextAst{pathText(ast), modified(ast), pathText(source), modified(source)},
            metadata.mBytes
        ))
        throw std::runtime_error(glz::format_error(error));
    entries.push_back(std::move(metadata));
    entries.push_back({"ast-context/ast", {}, ast});
    entries.push_back({"ast-context/source", {}, source});
}

void Context::archiveCompilerArtifacts(
    Compilation const&               compilation,
    fs::path const&                  parent,
    std::vector<native_data::Entry>& entries
) const {
    phmap::flat_hash_set<std::string> owned;
    if (!parent.empty()) owned.insert(pathText(parent));
    for (auto& package : mPackages) {
        owned.insert(package.mManifest.mAstPath);
        for (auto& artifact : checked(package.mArchive.compilerArtifacts())) owned.insert(artifact.mOriginalPath);
    }
    std::vector<native_data::CompilerArtifact> artifacts;
    for (auto artifact : compilation.mArtifacts) {
        if (!owned.insert(artifact.mOriginalPath).second) continue;
        artifact.mEntry = "compiler/" + std::to_string(artifacts.size());
        entries.push_back({artifact.mEntry, {}, pathValue(artifact.mOriginalPath)});
        artifacts.push_back(std::move(artifact));
    }
    if (artifacts.empty()) return;
    native_data::Entry metadata{"compiler/metadata", {}};
    if (auto error = glz::write_beve(artifacts, metadata.mBytes)) throw std::runtime_error(glz::format_error(error));
    entries.push_back(std::move(metadata));
}
} // namespace lr::native::generate
