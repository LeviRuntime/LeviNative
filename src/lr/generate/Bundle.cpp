#include "lr/generate/Cache.h"
#include "lr/generate/Encoding.h"
#include "lr/generate/Project.h"
#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>
#include <llvm/ADT/SmallBitVector.h>
#include <parallel_hashmap/phmap.h>

namespace lr::native::generate {
namespace {
struct Partition {
    native_data::Metadata                         mMetadata;
    std::deque<native_data::CollectedDeclaration> mDeclarations;
    native_data::SyntaxBuffer                     mSyntax;
    std::vector<native_data::Entry>               mEntries;
    llvm::SmallBitVector                          mDependencies;
    bool                                          mOmittedSources{};
};

// Keep the graph indexes alive only while assigning the collected nodes.
// Edges refer to context-wide IDs, including edges crossing package boundaries.
class PartitionGraph {
private:
    struct TypeLocation {
        size_t mIndex;
        size_t mOwner;
    };

    native_data::Collection&                        mReflection;
    std::vector<Partition>&                         mPartitions;
    size_t                                          mBuiltin;
    phmap::flat_hash_map<std::string, size_t>       mDeclarations;
    phmap::flat_hash_map<std::string, TypeLocation> mTypes;
    std::vector<size_t>                             mSyntaxOwners;
    std::vector<std::optional<size_t>>              mSourceOwners;
    phmap::flat_hash_map<std::string_view, size_t>  mFiles;

    size_t typeOwner(std::string_view id) {
        auto found = mTypes.find(id);
        if (found == mTypes.end()) return mBuiltin;
        auto& location = found->second;
        if (location.mOwner != mPartitions.size()) return location.mOwner;
        // Break cycles during recursive resolution. The table is complete before types move.
        location.mOwner    = mBuiltin;
        auto&  type        = mReflection.mTypes[location.mIndex];
        auto   declaration = mDeclarations.find(type.mDeclaration);
        size_t owner       = declaration != mDeclarations.end() ? declaration->second : mBuiltin;
        auto   consider    = [&](std::string const& dependency) {
            if (owner == mBuiltin && !dependency.empty()) owner = typeOwner(dependency);
        };
        // A dependent extent belongs to the template that declared it. Do not
        // make the builtins (or the element provider) import their consumer.
        if (type.mExtentExpression) owner = mSyntaxOwners.at(type.mExtentExpression);
        consider(type.mElement);
        consider(type.mQualifierType);
        consider(type.mResult);
        for (auto& parameter : type.mParameters) consider(parameter);
        for (auto& argument : type.mArguments) consider(argument.mType);
        return location.mOwner = owner;
    }

    void dependType(size_t owner, std::string_view id) {
        if (!id.empty()) mPartitions[owner].mDependencies.set(typeOwner(id));
    }

    void dependDecl(size_t owner, std::string_view id) {
        if (id.empty()) return;
        if (auto found = mDeclarations.find(id); found != mDeclarations.end())
            mPartitions[owner].mDependencies.set(found->second);
    }

    void dependSyntax(size_t owner, uint64_t id) {
        if (id) mPartitions[owner].mDependencies.set(mSyntaxOwners.at(id));
    }

    void dependArgument(size_t owner, native_data::TemplateArgument const& argument) {
        dependType(owner, argument.mType);
        dependDecl(owner, argument.mDeclaration);
        dependSyntax(owner, argument.mExpression);
        for (auto& element : argument.mElements) dependArgument(owner, element);
    }

    void dependParameter(size_t owner, native_data::TemplateParameter const& parameter) {
        dependType(owner, parameter.mType);
        dependArgument(owner, parameter.mDefault);
        for (auto& nested : parameter.mParameters) dependParameter(owner, nested);
    }

    void distributeTypes() {
        mTypes.reserve(mReflection.mTypes.size());
        for (size_t index = 0; index < mReflection.mTypes.size(); ++index)
            mTypes.try_emplace(mReflection.mTypes[index].mId, TypeLocation{index, mPartitions.size()});
        // Reserve exact partition sizes instead of repeatedly reallocating the
        // multi-million-node vectors while the frontend index remains resident.
        std::vector<size_t> typeCounts(mPartitions.size());
        for (auto& type : mReflection.mTypes) ++typeCounts[typeOwner(type.mId)];
        for (size_t index = 0; index < mPartitions.size(); ++index) {
            mPartitions[index].mMetadata.mTypes.reserve(typeCounts[index]);
        }
        for (auto& type : mReflection.mTypes) {
            auto owner = typeOwner(type.mId);
            dependType(owner, type.mElement);
            dependType(owner, type.mQualifierType);
            dependSyntax(owner, type.mExtentExpression);
            dependType(owner, type.mResult);
            dependDecl(owner, type.mDeclaration);
            for (auto& parameter : type.mParameters) dependType(owner, parameter);
            for (auto& argument : type.mArguments) dependArgument(owner, argument);
            mPartitions[owner].mMetadata.mTypes.push_back(std::move(type));
        }
        decltype(mReflection.mTypes){}.swap(mReflection.mTypes);
    }

    void distributeDeclarations() {
        while (!mReflection.mDeclarations.empty()) {
            auto& declaration = mReflection.mDeclarations.front();
            auto  found       = mFiles.find(declaration.mSource);
            if (found == mFiles.end()) {
                mReflection.mDeclarations.pop_front();
                continue;
            }
            auto owner = found->second;
            dependType(owner, declaration.mTypeId);
            dependType(owner, declaration.mResultType);
            if (declaration.mPointerLayout) dependType(owner, declaration.mPointerLayout->mPointee);
            dependDecl(owner, declaration.mParent);
            dependDecl(owner, declaration.mLexicalParent);
            dependDecl(owner, declaration.mTemplate);
            dependSyntax(owner, declaration.mSyntax);
            dependSyntax(owner, declaration.mBody);
            dependSyntax(owner, declaration.mRequires);
            dependSyntax(owner, declaration.mConstraint);
            dependSyntax(owner, declaration.mInitializer);
            for (auto& parameter : declaration.mParameters) {
                dependType(owner, parameter.mType);
                dependSyntax(owner, parameter.mDefault);
            }
            for (auto& base : declaration.mBases) {
                dependType(owner, base.mType);
                dependDecl(owner, base.mDeclaration);
            }
            for (auto& parameter : declaration.mTemplateParameters) dependParameter(owner, parameter);
            for (auto& argument : declaration.mTemplateArguments) dependArgument(owner, argument);
            for (auto& value : declaration.mValues) {
                dependType(owner, value.mType);
                dependSyntax(owner, value.mInitializer);
                dependSyntax(owner, value.mSyntax);
            }
            for (auto& slot : declaration.mVirtualSlots) dependDecl(owner, slot.mDeclaration);
            for (auto& overridden : declaration.mOverrides) dependDecl(owner, overridden);
            mPartitions[owner].mDeclarations.push_back(std::move(declaration));
            mReflection.mDeclarations.pop_front();
        }
        mReflection.mDeclarations.shrink_to_fit();
    }

    void distributeSyntax() {
        mReflection.mSyntax.drain([&](native_data::CollectedSyntaxNode&& node) {
            auto owner = mSyntaxOwners.at(node.mId);
            if (auto spelling = mSourceOwners[mReflection.mSyntaxLocations[node.mId].mSpelling])
                mPartitions[owner].mDependencies.set(*spelling);
            dependType(owner, node.mType);
            dependDecl(owner, node.mDeclaration);
            dependDecl(owner, node.mReference);
            for (auto child : node.mChildren) dependSyntax(owner, child);
            for (auto& edge : node.mEdges) dependSyntax(owner, edge.mNode);
            mPartitions[owner].mSyntax.push_back(std::move(node));
        });
    }

public:
    PartitionGraph(native_data::Collection& collection, std::vector<Partition>& outputs, size_t builtinOwner)
    : mReflection(collection),
      mPartitions(outputs),
      mBuiltin(builtinOwner) {}

    void distribute(size_t root, SourceIndex const& sources) {
        // Source paths are interned and remain stable until all partitions are written.
        mSourceOwners.resize(mReflection.mSourcePaths.size());
        mFiles.reserve(mReflection.mSourcePaths.size());
        for (size_t i = 1; i < mReflection.mSourcePaths.size(); ++i) {
            auto& path       = mReflection.mSourcePaths[i];
            mSourceOwners[i] = sources.owner(path);
            if (mSourceOwners[i]) mFiles.emplace(path, *mSourceOwners[i]);
        }
        mDeclarations.reserve(mReflection.mDeclarations.size());
        for (auto& declaration : mReflection.mDeclarations) {
            if (auto found = mFiles.find(declaration.mSource); found != mFiles.end()) {
                mDeclarations.try_emplace(declaration.mId, found->second);
                for (auto& value : declaration.mValues) mDeclarations.try_emplace(value.mId, found->second);
            }
        }
        mSyntaxOwners.resize(mReflection.mSyntax.size() + 1, mBuiltin);
        for (auto& node : mReflection.mSyntax.nodes()) {
            auto location = mReflection.mSyntaxLocations.at(node.mId);
            auto owner =
                mSourceOwners[location.mExpansion ? location.mExpansion : location.mSpelling].value_or(mBuiltin);
            if (node.mKind == native_data::SyntaxKind::TranslationUnitDecl) owner = root;
            if (!node.mId || node.mId >= mSyntaxOwners.size())
                throw std::runtime_error("Invalid collected syntax node ID");
            mSyntaxOwners[node.mId] = owner;
            // Parameters and implicit declarations live in the syntax graph even
            // when they have no standalone declaration entry.
            if (!node.mDeclaration.empty()) mDeclarations.try_emplace(node.mDeclaration, owner);
        }

        distributeTypes();
        distributeDeclarations();
        distributeSyntax();
    }
};
} // namespace

void Project::Build::prepareBundle() {
    for (auto& owner : mProject.mOwners)
        if (!native_data::Manifest::validName(owner.mName)) throw std::runtime_error("Invalid SDK owner name");
    for (auto& dependency : mDependencies.mPackages) {
        auto& name = dependency.mManifest.mName;
        if (name == mProject.mName
            || std::ranges::find(mProject.mOwners, name, &Owner::mName) != mProject.mOwners.end())
            throw std::runtime_error("SDK output owner conflicts with dependency package: " + name);
    }

    for (auto& directory : mProject.mScans) {
        std::vector<fs::path> found;
        for (auto& entry : fs::recursive_directory_iterator(directory)) {
            if (!entry.is_regular_file()) continue;
            auto extension = entry.path().extension();
            if (extension == ".h" || extension == ".hpp" || extension == ".hxx") found.push_back(entry.path());
        }
        std::ranges::sort(found);
        std::ranges::move(found, std::back_inserter(mHeaders));
    }
    if (mHeaders.empty()) throw std::runtime_error("bundle requires entry headers or --scan");

    phmap::flat_hash_map<std::string, size_t> indexes;
    indexes.reserve(mHeaders.size());
    std::vector<fs::path> unique;
    unique.reserve(mHeaders.size());
    for (auto& path : mHeaders)
        if (indexes.try_emplace(pathKey(path), unique.size()).second) unique.push_back(std::move(path));

    std::ifstream previous(mWork / "header-order.txt");
    if (!previous) {
        mHeaders = std::move(unique);
        return;
    }
    mHeaders.clear();
    std::vector<bool> used(unique.size());
    for (std::string line; std::getline(previous, line);) {
        auto found = indexes.find(pathKey(pathValue(line)));
        if (found == indexes.end() || used[found->second]) continue;
        used[found->second] = true;
        mHeaders.push_back(std::move(unique[found->second]));
    }
    for (size_t index = 0; index < unique.size(); ++index)
        if (!used[index]) mHeaders.push_back(std::move(unique[index]));
}

void Project::Build::writeBundle(Compilation& compilation, GenerationCache& cache) const {
    auto& reflection = compilation.mReflection;
    auto  owners     = mProject.mOwners;
    for (auto& root : mProject.mRoots)
        owners.push_back({mProject.mName, root, mProject.mLinks, mProject.mLibraries, mProject.mStaticLibraries});
    phmap::flat_hash_set<std::string_view> dependencyNames;
    dependencyNames.reserve(mDependencies.mPackages.size());
    for (auto& dependency : mDependencies.mPackages) dependencyNames.insert(dependency.mManifest.mName);
    // Fresh builtin/type nodes belong to this generation context. Never replace
    // an input graph's system package with this context's partial partition.
    auto systemName = [&](std::string const& name) {
        auto result = dependencyNames.contains(name) ? mProject.mName + "." + name : name;
        if (dependencyNames.contains(result))
            throw std::runtime_error("SDK system output conflicts with dependency package: " + result);
        return result;
    };

    auto contains = [](std::string_view root, std::string_view path) {
        return path.starts_with(root)
            && (path.size() == root.size() || root.ends_with('/') || path[root.size()] == '/');
    };
    std::vector<std::string> ownerRoots;
    ownerRoots.reserve(owners.size() + reflection.mSearchPaths.size());
    for (auto& owner : owners) ownerRoots.push_back(pathKey(owner.mRoot));

    // System roots come from the compiler that actually parsed this SDK.
    for (auto& search : reflection.mSearchPaths) {
        auto path = pathValue(search);
        auto key  = pathKey(path);
        if (std::ranges::any_of(ownerRoots, [&](auto& root) { return contains(root, key); })) continue;
        std::string name;
        if (key.find("/vc/tools/msvc/") != std::string::npos) name = "MSVC";
        else if (key.find("/windows kits/") != std::string::npos) name = "WindowsSDK";
        else if (key.find("/lib/clang/") != std::string::npos) name = "Clang";
        else continue;
        owners.push_back({mProject.mSplitSystem ? systemName(name) : mProject.mName, path, {}, {}, {}});
        ownerRoots.push_back(std::move(key));
    }
    std::vector<Partition>                    partitions;
    phmap::flat_hash_map<std::string, size_t> names;
    names.reserve(owners.size() + 3);
    auto partition = [&](std::string const& name) {
        auto [found, inserted] = names.try_emplace(name, partitions.size());
        if (inserted) {
            partitions.emplace_back();
            partitions.back().mMetadata.mManifest = makeManifest(name, compilation);
        }
        return found->second;
    };
    auto                            root    = partition(mProject.mName);
    auto                            builtin = mProject.mSplitSystem ? partition(systemName("Clang")) : root;
    std::vector<native_data::Entry> compilerEntries;
    mDependencies.archiveCompilerArtifacts(compilation, mDependencyAst, compilerEntries);
    std::optional<size_t> compilerOwner;
    if (!compilerEntries.empty()) {
        auto name = mProject.mName + ".CompilerInputs";
        if (std::ranges::any_of(owners, [&](auto& owner) { return owner.mName == name; }))
            throw std::runtime_error("Reserved compiler input package name: " + name);
        compilerOwner                       = partition(name);
        partitions[*compilerOwner].mEntries = std::move(compilerEntries);
    }
    for (auto& owner : owners) {
        auto& manifest = partitions[partition(owner.mName)].mMetadata.mManifest;
        auto  merge    = [](auto& output, auto& inputs) {
            for (auto& input : inputs)
                if (!std::ranges::contains(output, input)) output.push_back(input);
        };
        merge(manifest.mLinks, owner.mLinks);
        merge(manifest.mRuntimeLibraries, owner.mLibraries);
        merge(manifest.mStaticLibraries, owner.mStaticLibraries);
    }
    for (auto& output : partitions) output.mDependencies.resize(partitions.size());
    {
        SourceIndex sources(mDependencies, compilation.mFiles.size());
        for (auto& file : compilation.mFiles) {
            auto        key      = pathKey(file.mPath);
            auto        index    = root;
            std::string relative = "entry.hpp";
            if (file.mPath != mInput) {
                size_t selected = owners.size();
                for (size_t i = 0; i < ownerRoots.size(); ++i) {
                    if ((selected == owners.size() || ownerRoots[i].size() > ownerRoots[selected].size())
                        && contains(ownerRoots[i], key))
                        selected = i;
                }
                if (selected == owners.size())
                    throw std::runtime_error("Unassigned SDK source: " + pathText(file.mPath));
                index    = names.at(owners[selected].mName);
                relative = "include/" + std::to_string(selected) + '/'
                         + pathText(file.mPath.lexically_relative(owners[selected].mRoot));
            }
            // Compiler inputs originally under the master root must not make the
            // shared artifact package depend on the master AST. Their declarations
            // and sources travel together in the compiler input partition.
            if (compilerOwner && index == root && compilation.mCompilerInputs.contains(pathText(file.mPath)))
                index = *compilerOwner;
            auto& value = partitions[index];
            auto  entry = sources.add(value.mMetadata.mManifest, file, std::move(relative), index);
            value.mEntries.push_back(file.entry(entry, mProject.mOmitSourceSections));
            if (mProject.mOmitSourceSections) {
                if (index == root) value.mOmittedSources = true;
                else value.mEntries.push_back(SourceFile::tokenize(entry, file.mFile));
            }
        }
        decltype(compilation.mFiles){}.swap(compilation.mFiles);
        // External PCHs/modules belong to a separate context package. Every leaf can
        // resolve its compiler inputs without depending on the master AST package.
        if (compilerOwner) {
            for (size_t index = 0; index < partitions.size(); ++index)
                if (index != *compilerOwner) partitions[index].mDependencies.set(*compilerOwner);
            for (auto& input : compilation.mCompilerInputs)
                if (auto owner = sources.owner(input)) partitions[*compilerOwner].mDependencies.set(*owner);
        }
        phmap::flat_hash_set<std::string> entryHeaders;
        entryHeaders.reserve(mHeaders.size());
        for (auto& [from, to] : reflection.mIncludes) {
            auto dependency = sources.resolve(from, to);
            if (!dependency) continue;
            auto [origin, destination] = *dependency;
            partitions[origin].mDependencies.set(destination);
            if (entryHeaders.insert(to).second) partitions[destination].mMetadata.mManifest.mHeaders.push_back(to);
        }
        for (auto& header : mHeaders) {
            auto name  = pathText(header);
            auto owner = sources.owner(name);
            if (owner && entryHeaders.insert(name).second)
                partitions[*owner].mMetadata.mManifest.mHeaders.push_back(std::move(name));
        }
        PartitionGraph(reflection, partitions, builtin).distribute(root, sources);
    }
    std::string context = compilation.mCompiler + '\n' + compilation.mTarget;
    for (auto& flag : mArguments) context += '\n' + flag;
    for (auto& dependency : mDependencies.mPackages) context += '\n' + dependency.mArchive.identity();
    context += mSourceSignature;
    for (auto& owner : owners) {
        context += '\n' + owner.mName + ':' + pathText(owner.mRoot);
        for (auto& link : owner.mLinks) context += '\n' + link;
        for (auto& library : owner.mStaticLibraries) context += "\nstatic:" + library;
        for (auto& library : owner.mLibraries) context += '\n' + library;
    }
    // A static library can use another archive without including it in any public header.
    for (auto& [name, dependency] : mProject.mPackageDependencies) {
        if (!names.contains(name) || !names.contains(dependency))
            throw std::runtime_error("Unknown SDK package in link dependency: " + name + " -> " + dependency);
        partitions[names.at(name)].mDependencies.set(names.at(dependency));
        context += "\ndependency:" + name + "=" + dependency;
    }
    context                                 = native_data::Archive::fingerprint(std::as_bytes(std::span(context)));
    auto& master                            = partitions[root];
    master.mMetadata.mManifest.mAstPath     = pathText(mAst);
    master.mMetadata.mManifest.mAstModified = modified(mAst);
    master.mEntries.push_back({"ast", {}, mAst});
    mDependencies.archive(mDependencyAst, master.mEntries);
    mProject.archiveResources(master.mEntries);
    master.mDependencies.set();
    for (size_t i = 0; i < partitions.size(); ++i) {
        auto& value       = partitions[i];
        auto& manifest    = value.mMetadata.mManifest;
        manifest.mContext = context;
        for (auto dependency : value.mDependencies.set_bits())
            if (dependency != i)
                manifest.mDependencies.push_back({partitions[dependency].mMetadata.mManifest.mName, context, true});
        for (auto& dependency : mDependencies.mPackages)
            manifest.mDependencies.push_back({dependency.mManifest.mName, dependency.mArchive.identity()});
    }

    // Once dependencies are named, release each partition immediately after publication.
    size_t published{};
    for (auto& output : partitions) {
        auto  value    = std::move(output);
        auto& metadata = value.mMetadata;
        auto& entries  = value.mEntries;
        auto& name     = metadata.mManifest.mName;
        mProject.progress(7 * partitions.size() + published++, 8 * partitions.size(), "Writing " + name);
        value.mSyntax.drain([&](auto&& node) { metadata.mSyntax.push_back(std::move(node).intoNode()); });
        reflection.restoreLocations(metadata.mSyntax);
        metadata.mDeclarations = native_data::Collection::organize(std::move(value.mDeclarations));
        if (value.mOmittedSources) entries.push_back(EncodedMetadata::sourceStubs());
        EncodedMetadata encoded;
        auto            summaryPosition = entries.size();
        auto            summary         = encoded.append(mWork / pathValue(name + ".metadata"), metadata, entries);
        entries.insert(entries.begin() + summaryPosition, summary.write());
        cache.publish(mProject.mOutput / pathValue(name + ".bin"), entries);
        std::cout << name << ": " << summary.mDeclarations << " declarations, " << summary.mTypes << " types, "
                  << summary.mSyntax << " syntax nodes, " << metadata.mManifest.mSources.size() << " sources\n";
    }
}
} // namespace lr::native::generate
