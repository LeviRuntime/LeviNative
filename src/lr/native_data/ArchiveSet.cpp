#include "lr/native_data/ArchiveSet.public.h"
#include <algorithm>
#include <parallel_hashmap/phmap.h>

namespace lr::native_data {
namespace fs = std::filesystem;

Result<std::vector<CatalogReader const*>>
ArchiveSet::resolve(std::span<std::string const> roots, Lookup const& lookup) {
    if (roots.empty()) return std::unexpected("Cannot create an empty SDK snapshot");
    std::vector<CatalogReader const*>                       ordered;
    phmap::flat_hash_map<std::string, CatalogReader const*> loaded;
    auto collect = [&](auto&& self, std::string const& name) -> Result<CatalogReader const*> {
        if (!Manifest::validName(name)) return std::unexpected("Invalid SDK package name: " + name);
        if (auto it = loaded.find(name); it != loaded.end()) return it->second;
        auto found = lookup(name);
        if (!found) return std::unexpected(found.error());
        if (!*found || (*found)->manifest().mName != name) return std::unexpected("Incorrect SDK package: " + name);
        auto& manifest = (*found)->manifest();
        if (!loaded.empty()) {
            auto& baseline = loaded.begin()->second->manifest();
            if (manifest.mTarget != baseline.mTarget || manifest.mCompiler != baseline.mCompiler)
                return std::unexpected("Incompatible SDK compiler or target: " + name);
        }
        // Register before walking edges: contextual packages can form cycles.
        loaded.emplace(name, *found);
        for (auto& dep : manifest.mDependencies) {
            auto child = self(self, dep.mName);
            if (!child) return std::unexpected(child.error());
            auto& identity = dep.mContextual ? (*child)->manifest().mContext : (*child)->archive().identity();
            if (identity.empty() || identity != dep.mIdentity)
                return std::unexpected("The SDK dependency does not match: " + name + " -> " + dep.mName);
        }
        ordered.push_back(*found);
        return *found;
    };
    for (auto& root : roots) {
        if (auto result = collect(collect, root); !result) return std::unexpected(result.error());
    }
    auto depends = [&](auto&&                                  self,
                       Manifest const&                         from,
                       std::string const&                      name,
                       phmap::flat_hash_set<std::string_view>& seen) -> bool {
        if (!seen.insert(from.mName).second) return false;
        for (auto& dep : from.mDependencies)
            if (dep.mName == name || self(self, loaded.at(dep.mName)->manifest(), name, seen)) return true;
        return false;
    };
    for (size_t i = 0; i < roots.size(); ++i) {
        auto& a = loaded.at(roots[i])->manifest();
        for (size_t j = 0; j < i; ++j) {
            auto& b = loaded.at(roots[j])->manifest();
            if (a.mArguments == b.mArguments || (!a.mContext.empty() && a.mContext == b.mContext)) continue;
            phmap::flat_hash_set<std::string_view> left, right;
            if (!depends(depends, a, b.mName, left) && !depends(depends, b, a.mName, right))
                return std::unexpected(
                    "Independent SDK roots have incompatible compiler arguments: " + a.mName + ", " + b.mName
                );
        }
    }
    phmap::flat_hash_map<std::string_view, LayoutEntry const*> records;
    size_t                                                     count{};
    for (auto package : ordered) count += package->index().mLayouts.size();
    records.reserve(count);
    for (auto package : ordered) {
        for (auto& layout : package->index().mLayouts) {
            auto [it, added] = records.try_emplace(layout.mId, &layout);
            if (added) continue;
            auto& other = *it->second;
            if (other.mSize != layout.mSize || other.mAlign != layout.mAlign
                || (other.mDefinition && layout.mDefinition && *other.mDefinition != *layout.mDefinition))
                return std::unexpected("The SDK snapshot has incompatible definitions or layouts: " + layout.mId);
            if (layout.mDefinition) it->second = &layout;
        }
    }
    return ordered;
}

Result<ArchiveSet>
ArchiveSet::open(fs::path const& directory, std::vector<std::string> roots, std::span<fs::path const> overrides) try {
    phmap::flat_hash_map<std::string, std::shared_ptr<CatalogReader>> loaded;
    for (auto& path : overrides) {
        auto package = CatalogReader::open(path);
        if (!package) return std::unexpected(package.error());
        auto& name = (*package)->manifest().mName;
        if (!loaded.emplace(name, *package).second) return std::unexpected("Duplicate SDK override: " + name);
        if (!std::ranges::contains(roots, name)) roots.push_back(name);
    }
    auto ordered = resolve(roots, [&](std::string const& name) -> Result<CatalogReader const*> {
        if (auto it = loaded.find(name); it != loaded.end()) return it->second.get();
        auto text    = std::u8string_view(reinterpret_cast<char8_t const*>(name.data()), name.size());
        auto package = CatalogReader::open(directory / (fs::path(text) += ".bin"));
        if (!package) return std::unexpected(package.error());
        loaded.emplace(name, *package);
        return package->get();
    });
    if (!ordered) return std::unexpected(ordered.error());
    ArchiveSet result;
    for (auto package : *ordered) result.mPackages.push_back(loaded.at(package->manifest().mName));
    for (auto& name : roots) result.mRoots.push_back(loaded.at(name));
    return result;
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

Result<std::shared_ptr<Type const>> ArchiveSet::type(CatalogReader const& source, std::string_view id) const {
    auto& context = source.manifest().mContext;
    for (auto& package : mPackages) {
        if (package.get() != &source && (context.empty() || context != package->manifest().mContext)) continue;
        auto value = package->type(id);
        if (!value || *value) return value;
    }
    return std::unexpected("Unknown type in " + source.manifest().mName + ": " + std::string(id));
}
} // namespace lr::native_data
