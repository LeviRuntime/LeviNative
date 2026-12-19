#include "lr/generate/Project.h"
#include <algorithm>
#include <glaze/json.hpp>
#include <iostream>
#include <llvm/ADT/StringRef.h>
#include <parallel_hashmap/phmap.h>

namespace lr::native::generate {

void Project::addResource(std::string_view value, bool directory) {
    auto equal = value.find('=');
    if (equal == std::string_view::npos || equal + 1 == value.size())
        throw std::runtime_error("Resource requires relative-name=path");
    auto name     = value.substr(0, equal);
    auto relative = pathValue(name);
    if (name.empty() || name.find_first_of("\\:") != std::string_view::npos || relative.has_root_path()
        || name.ends_with('/') || name.find("//") != std::string_view::npos)
        throw std::runtime_error("Invalid resource name");
    for (auto& part : relative)
        if (part == "." || part == ".." || part.empty()) throw std::runtime_error("Invalid resource name");
    auto root    = fs::absolute(pathValue(value.substr(equal + 1))).lexically_normal();
    auto section = "resources/" + std::string(name);
    if (!directory) {
        if (llvm::StringRef(name).equals_insensitive("index.json"))
            throw std::runtime_error("Reserved resource name: index.json");
        if (!fs::is_regular_file(root)) throw std::runtime_error("Resource file does not exist: " + pathText(root));
        mResources.push_back({std::move(section), {}, std::move(root)});
        return;
    }

    if (!fs::is_directory(root)) throw std::runtime_error("Resource directory does not exist: " + pathText(root));
    std::vector<fs::path> files;
    for (auto& entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_symlink()) throw std::runtime_error("Resource symlinks are not supported");
        if (entry.is_regular_file()) files.push_back(entry.path());
    }
    std::ranges::sort(files);
    section += '/';
    for (auto& file : files)
        mResources.push_back({section + pathText(file.lexically_relative(root)), {}, std::move(file)});
}

void Project::archiveResources(std::vector<native_data::Entry>& entries) const {
    for (auto& directory : mHeaderDirectories) {
        if (std::ranges::none_of(mResources, [&](auto& resource) { return resource.mName.starts_with(directory); }))
            throw std::runtime_error("No matching resources for header directory: " + directory);
    }
    if (mResources.empty()) return;
    phmap::flat_hash_set<std::string> names;
    std::vector<std::string_view>     index;
    names.reserve(mResources.size());
    index.reserve(mResources.size());
    entries.reserve(entries.size() + mResources.size() + 1);
    for (auto& resource : mResources) {
#if defined(_WIN32)
        auto inserted = names.insert(llvm::StringRef(resource.mName).lower()).second;
#else
        auto inserted = names.insert(resource.mName).second;
#endif
        if (!inserted) throw std::runtime_error("Duplicate resource: " + resource.mName);
        index.push_back(resource.mName);
        if (std::ranges::any_of(mHeaderDirectories, [&](auto& directory) {
            return resource.mName.starts_with(directory);
        })) {
            entries.push_back({resource.mName, {}, {}, true, fs::file_size(resource.mFile)});
            entries.push_back(SourceFile::tokenize(resource.mName, resource.mFile));
        } else entries.push_back(resource);
    }
    auto json = glz::write_json(index);
    if (!json) throw std::runtime_error(glz::format_error(json.error()));
    auto bytes = std::as_bytes(std::span(*json));
    entries.push_back({
        "resources/index.json",
        {bytes.begin(), bytes.end()}
    });
}

void Project::pack() const {
    std::vector<native_data::Entry> entries;
    archiveResources(entries);
    auto output = mOutput / pathValue(mName + ".bin");
    checked(native_data::Archive::write(output, entries, mCompression));
    std::cout << pathText(output) << ": " << mResources.size() << " resources\n";
}

} // namespace lr::native::generate
