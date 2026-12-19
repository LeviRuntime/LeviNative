#include "lr/generate/Encoding.h"
#include "lr/native_data/Catalog.public.h"
#include "lr/native_data/Serialization.h"
#include <fstream>
#include <glaze/beve.hpp>
#include <iostream>
#include <tuple>

namespace lr::native::generate {

struct Statistics {
    std::string                           mIdentity;
    uint64_t                              mFileSize{};
    uint64_t                              mStored{};
    uint64_t                              mRaw{};
    std::vector<native_data::SectionInfo> mSections;
};

void Project::report() const {
    auto archive = checked(native_data::Archive::open(mInput));
    auto output  = [&](std::string const& json) {
        if (mOutput.empty()) std::cout << json << '\n';
        else writeText(mOutput, json);
    };
    if (mCommand == "dump") {
        auto metadata = checked(archive.metadata());
        return output(checked(metadata.writeJson()));
    }
    auto writeJson = [&](auto const& value) {
        auto json = glz::write<native_data::JsonOptions{}>(value);
        if (!json) throw std::runtime_error(glz::format_error(json.error()));
        output(*json);
    };
    if (mCommand == "summary") return writeJson(Summary::read(archive));
    Statistics stats{archive.identity(), fs::file_size(mInput), 0, 0, archive.sections()};
    for (auto& section : stats.mSections) {
        stats.mStored += section.mStored;
        stats.mRaw    += section.mSize;
    }
    return writeJson(stats);
}

void Package::inspect() const {
    native_data::MetadataIndex index;
    checked(index.readSection(checked(mArchive.read(native_data::Archive::MetadataIndexSection))));
    checked(index.validateArchive(mArchive));
    phmap::flat_hash_map<std::string, std::pair<int64_t, int64_t>> layouts;
    layouts.reserve(index.mTypeKeys.size());
    for (size_t page = 0; page < index.typePageCount(); ++page) {
        auto types = checked(mArchive.typePage(index, page));
        for (auto& type : types) layouts.try_emplace(std::move(type.mId), type.mSize, type.mAlign);
    }
    std::cout << mManifest.mName << " " << mArchive.identity() << " " << mManifest.mTarget << '\n';
    for (auto& dependency : mManifest.mDependencies)
        std::cout << "Dependency " << dependency.mName << ' ' << dependency.mIdentity << '\n';
    for (size_t page = 0; page < index.mPages.size(); ++page) {
        auto roots = checked(mArchive.declarationPage(index, page));
        native_data::Declaration::forEach(roots, [&](auto& value) {
            int64_t size{-1}, align{-1}, offset{-1};
            std::visit([&](auto& definition) {
                if constexpr (requires { definition.mSize; }) {
                    size  = definition.mSize;
                    align = definition.mAlign;
                }
                if constexpr (requires { definition.mBitOffset; }) offset = definition.mBitOffset;
                if constexpr (requires { definition.mType; }) {
                    if (auto found = layouts.find(definition.mType); found != layouts.end())
                        std::tie(size, align) = found->second;
                }
            }, value.mDefinition);
            std::cout << magic_enum::enum_name(value.mKind) << ' ' << value.mName << " size=" << size
                      << " align=" << align << " offset=" << offset << '\n';
        });
    }
}

Summary Summary::read(native_data::Archive const& archive) {
    if (!archive.sectionSize("summary")) {
        native_data::MetadataIndex index;
        checked(index.readSection(checked(archive.read(native_data::Archive::MetadataIndexSection))));
        return {
            native_data::metadataSchema,
            std::move(index.mManifest),
            index.mOwners.size(),
            index.mTypeKeys.size(),
            index.mSyntaxCount
        };
    }
    auto    bytes = checked(archive.read("summary"));
    Summary summary;
    auto    error = glz::read<glz::opts{.format = glz::BEVE, .error_on_missing_keys = true}>(summary, bytes);
    if (error) throw std::runtime_error(glz::format_error(error));
    if (error.count != bytes.size() || summary.mSchema != native_data::metadataSchema)
        throw std::runtime_error("Invalid SDK summary");
    return summary;
}

native_data::Entry Summary::write() const {
    native_data::Entry entry{"summary", {}};
    if (auto error = glz::write_beve(*this, entry.mBytes)) throw std::runtime_error(glz::format_error(error));
    return entry;
}

native_data::Entry EncodedMetadata::sourceStubs() {
    auto marker = std::as_bytes(std::span(std::string_view{"PCHSTUB1"}));
    return {
        "source-stubs",
        {marker.begin(), marker.end()}
    };
}

EncodedMetadata::~EncodedMetadata() {
    std::error_code error;
    for (auto& file : mFiles) fs::remove(file, error);
}

Summary EncodedMetadata::append(
    fs::path const&                  prefix,
    native_data::Metadata const&     metadata,
    std::vector<native_data::Entry>& entries
) {
    auto               index = checked(native_data::MetadataIndex::build(metadata));
    native_data::Bytes encoded;
    checked(index.writeSection(metadata.mSchema, encoded));
    entries.push_back({std::string(native_data::Archive::MetadataIndexSection), std::move(encoded)});
    auto store = [&](std::string name, auto write) {
        native_data::Bytes page;
        checked(write(page));
        auto file  = prefix;
        file      += ".page." + std::to_string(mFiles.size());
        mFiles.push_back(file);
        std::ofstream stream(file, std::ios::binary | std::ios::trunc);
        stream.write(reinterpret_cast<char const*>(page.data()), page.size());
        stream.close();
        if (!stream) throw std::runtime_error("Cannot write temporary SDK metadata page");
        entries.push_back({std::move(name), {}, std::move(file)});
    };
    for (size_t i = 0; i < index.mPages.size(); ++i)
        store(
            std::string(native_data::Archive::DeclarationPagePrefix) + std::to_string(i),
            [&](native_data::Bytes& output) { return metadata.writeDeclarationPage(index.mPages[i], output); }
        );
    for (size_t i = 0; i < index.typePageCount(); ++i) {
        auto name = std::string(native_data::Archive::MetadataTypesSection);
        if (i) name += "/" + std::to_string(i);
        store(std::move(name), [&](native_data::Bytes& output) { return metadata.writeTypePage(i, output); });
    }
    for (size_t i = 0; i < index.syntaxPageCount(); ++i) {
        auto name = std::string(native_data::Archive::MetadataSyntaxSection);
        if (i) name += "/" + std::to_string(i);
        store(std::move(name), [&](native_data::Bytes& output) { return metadata.writeSyntaxPage(i, output); });
    }

    return {
        metadata.mSchema,
        std::move(index.mManifest),
        index.mOwners.size(),
        metadata.mTypes.size(),
        metadata.mSyntax.size()
    };
}
} // namespace lr::native::generate
