#include "lr/native/Package.public.h"
#include "lr/native_data/Reader.public.h"
#include <algorithm>
#include <cctype>
#include <ll/api/base/Containers.h>
#include <ll/api/i18n/I18n.h>
#include <ll/api/utils/ErrorUtils.h>
#include <mutex>

namespace lr::native {
using native_data::Lookup;
using native_data::MetadataIndex;

struct Package::Impl {
public:
    struct Header {
        std::string         mIncludePath;
        std::vector<uint32> mDeclarations;
        std::vector<uint32> mTypeDefinitions;
        std::vector<uint32> mMacros;
    };
    native_data::CatalogReader                                            mReader;
    std::vector<std::filesystem::path>                                    mStaticLibraries;
    std::mutex                                                            mSyntaxMutex;
    std::optional<std::pair<size_t, std::deque<native_data::SyntaxNode>>> mSyntaxPage;
    std::optional<std::deque<native_data::SyntaxNode>>                    mSyntax;
    ll::SmallDenseMap<std::string, uint32>                                mPaths;
    std::vector<std::string>                                              mRoots;
    std::vector<Header>                                                   mHeaders;

public:
    Impl(native_data::Archive archive, MetadataIndex metadata);
    HeaderView view(uint32 index) const;

    static std::string normalizedPath(std::string_view path) {
        auto value =
            std::filesystem::path(std::u8string_view(reinterpret_cast<char8_t const*>(path.data()), path.size()))
                .lexically_normal()
                .generic_u8string();
        return {reinterpret_cast<char const*>(value.data()), value.size()};
    }

    static std::string pathKey(std::string value) {
        std::ranges::transform(value, value.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        return value;
    }

    template <class T>
    static ll::Expected<T> convert(native_data::Result<T> result) {
        if (!result)
            return ll::makeI18nStringError<"The SDK package is invalid: {reason}">(fmt::arg("reason", result.error()));
        return std::move(*result);
    }
};

Package::Impl::Impl(native_data::Archive archive, native_data::MetadataIndex metadata)
: mReader(std::move(archive), std::move(metadata)),
  mHeaders(mReader.manifest().mSources.size()) {
    auto& catalog  = mReader.index();
    auto& manifest = catalog.mManifest;
    mRoots.reserve(manifest.mIncludePaths.size());
    for (auto& directory : manifest.mIncludePaths) {
        if (directory.empty()) continue;
        auto root = pathKey(normalizedPath(directory));
        if (!root.ends_with('/')) root += '/';
        mRoots.push_back(std::move(root));
    }
    mPaths.reserve(mHeaders.size());
    for (uint32 index = 0; index < mHeaders.size(); ++index) {
        auto&  source = manifest.mSources[index];
        auto   path   = normalizedPath(source.mOriginalPath);
        auto   key    = pathKey(path);
        size_t prefix{};
        for (auto& root : mRoots)
            if (root.size() > prefix && key.starts_with(root)) prefix = root.size();
        if (prefix) mHeaders[index].mIncludePath = path.substr(prefix);
        mPaths.emplace(std::move(key), index);
    }
    for (uint32 i = 0; i < catalog.mOwners.size(); ++i) {
        auto owner = catalog.mOwners[i];
        if (owner == MetadataIndex::Missing) continue;
        auto& header = mHeaders[owner];
        header.mDeclarations.push_back(i);
        if (catalog.mFlags[i] & MetadataIndex::TypeDefinition) header.mTypeDefinitions.push_back(i);
        if (catalog.mFlags[i] & MetadataIndex::MacroDefinition) header.mMacros.push_back(i);
    }
}

HeaderView Package::Impl::view(uint32 index) const {
    auto& header = mHeaders[index];
    return {
        mReader.manifest().mSources[index],
        header.mIncludePath,
        header.mDeclarations,
        header.mTypeDefinitions,
        header.mMacros
    };
}

Package::Package(std::unique_ptr<Impl> impl) : mImpl(std::move(impl)) {}
Package::~Package() = default;

ll::Expected<std::shared_ptr<Package const>>
Package::open(native_data::Archive archive, std::filesystem::path const& file) try {
    MetadataIndex index;
    if (archive.sectionSize(native_data::Archive::MetadataIndexSection)
        || !archive.sectionSize("resources/index.json")) {
        auto bytes = Impl::convert(archive.read(native_data::Archive::MetadataIndexSection));
        if (!bytes) return ll::forwardError(bytes.error());
        if (auto decoded = index.readSection(*bytes); !decoded)
            return ll::makeI18nStringError<"Invalid SDK metadata index: {reason}">(fmt::arg("reason", decoded.error()));
        if (auto valid = index.validateArchive(archive); !valid)
            return ll::makeI18nStringError<"Invalid SDK archive: {reason}">(fmt::arg("reason", valid.error()));
    }
    auto  impl     = std::make_unique<Impl>(std::move(archive), std::move(index));
    auto& manifest = impl->mReader.manifest();
    if (!manifest.mStaticLibraries.empty()) {
        if (!native_data::Manifest::validName(manifest.mName))
            return ll::makeI18nStringError<"The SDK package name is invalid">();
        auto directory =
            std::filesystem::absolute(file).lexically_normal().parent_path().parent_path() / "lib" / manifest.mName;
        for (auto& name : manifest.mStaticLibraries) {
            if (!native_data::Manifest::validStaticLibrary(name))
                return ll::makeI18nStringError<"Invalid static library name in SDK package {package}: {name}">(
                    fmt::arg("package", manifest.mName),
                    fmt::arg("name", name)
                );
            impl->mStaticLibraries.push_back(directory / name);
        }
    }
    return std::shared_ptr<Package const>(new Package(std::move(impl)));
} catch (...) {
    return ll::makeExceptionError();
}

native_data::CatalogReader const& Package::reader() const { return mImpl->mReader; }
native_data::Manifest const&      Package::manifest() const { return reader().manifest(); }
std::string const&                Package::identity() const { return reader().archive().identity(); }

std::span<std::filesystem::path const> Package::staticLibraries() const { return mImpl->mStaticLibraries; }

size_t Package::declarationCount() const { return reader().index().mOwners.size(); }
size_t Package::residentDeclarationCount() const { return reader().residentDeclarationCount(); }
std::shared_ptr<native_data::Declaration const> Package::declaration(size_t index) const {
    return Impl::convert(reader().declaration(index)).value();
}
std::span<native_data::Declaration const* const> Package::declarations() const {
    return Impl::convert(reader().declarations()).value();
}

std::optional<HeaderView> Package::header(std::string_view path) const {
    if (path.empty()) return std::nullopt;
    auto key   = Impl::pathKey(Impl::normalizedPath(path));
    auto found = mImpl->mPaths.find(key);
    if (found != mImpl->mPaths.end()) return mImpl->view(found->second);
    for (auto& root : mImpl->mRoots) {
        auto match = mImpl->mPaths.find(root + key);
        if (match != mImpl->mPaths.end()) return mImpl->view(match->second);
    }
    return std::nullopt;
}

std::optional<HeaderView> Package::headerForDeclaration(size_t index) const {
    auto& owners = reader().index().mOwners;
    if (index >= owners.size() || owners[index] == MetadataIndex::Missing) return std::nullopt;
    return mImpl->view(owners[index]);
}

std::vector<uint32> Package::find(std::string_view key) const {
    return Impl::convert(reader().find(Lookup::Name, key)).value();
}
std::vector<uint32> Package::findImportCandidates(std::string_view name) const {
    return Impl::convert(reader().find(Lookup::Import, name)).value();
}
std::vector<uint32> Package::findTypeDefinitions(std::string_view key) const {
    return Impl::convert(reader().find(Lookup::TypeDefinition, key)).value();
}
std::vector<uint32> Package::members(std::string_view key) const {
    return Impl::convert(reader().find(Lookup::Member, key)).value();
}
std::vector<uint32> Package::derived(std::string_view key) const {
    return Impl::convert(reader().find(Lookup::Derived, key)).value();
}

std::shared_ptr<native_data::Declaration const> Package::declarationById(std::string_view id) const {
    for (auto index : findTypeDefinitions(id)) {
        auto declaration = this->declaration(index);
        if (declaration->mId == id || declaration->mCanonicalId == id) return declaration;
    }
    for (auto index : find(id))
        if (auto value = declaration(index); value->mId == id) return value;
    return nullptr;
}

std::optional<uint32> Package::findSymbol(std::string_view mangled) const {
    auto matches = Impl::convert(reader().find(Lookup::Symbol, mangled)).value();
    if (matches.empty()) return std::nullopt;
    return matches.front();
}

ll::Expected<std::string> Package::renderHeader(std::string_view entry) const try {
    auto size = sectionSize(entry);
    if (!size) return ll::forwardError(size.error());
    auto tokens = read("tokens/" + std::string(entry));
    if (!tokens) return ll::forwardError(tokens.error());
    return Impl::convert(native_data::HeaderTokens::render(*tokens, *size));
} catch (...) {
    return ll::makeExceptionError();
}

ll::Expected<native_data::DirectiveList> Package::directives(std::string_view path) const try {
    auto owner = header(path);
    if (!owner) return ll::makeI18nStringError<"Unknown SDK header: {path}">(fmt::arg("path", path));
    auto bytes = read("preprocessing/" + owner->mSource.mEntry);
    if (!bytes) return ll::forwardError(bytes.error());
    return Impl::convert(native_data::Directive::readList(*bytes));
} catch (...) {
    return ll::makeExceptionError();
}

ll::Expected<native_data::Bytes> Package::read(std::string_view section) const {
    return Impl::convert(reader().archive().read(section));
}
ll::Expected<uint64> Package::sectionSize(std::string_view section) const {
    return Impl::convert(reader().archive().sectionSize(section));
}

// Small, independently replaceable working sets. Lookups return values, so a
// page can be evicted as soon as the next query acquires this package lock.
ll::Expected<std::optional<native_data::Type>> Package::lookupType(std::string_view id) const try {
    auto type = Impl::convert(reader().type(id));
    if (!type) return ll::forwardError(type.error());
    if (!*type) return std::optional<native_data::Type>{};
    return std::optional(**type);
} catch (...) {
    return ll::makeExceptionError();
}

ll::Expected<std::optional<native_data::SyntaxNode>> Package::lookupSyntax(uint64 id) const try {
    std::lock_guard lock(mImpl->mSyntaxMutex);
    auto&           ranges = reader().index().mSyntaxRanges;
    for (size_t page = 0; page < ranges.size(); ++page) {
        auto& range = ranges[page];
        if (id < range.mMinimum || id > range.mMaximum) continue;
        if (!mImpl->mSyntax && (!mImpl->mSyntaxPage || mImpl->mSyntaxPage->first != page)) {
            auto decoded = Impl::convert(reader().archive().syntaxPage(reader().index(), page));
            if (!decoded) return ll::forwardError(decoded.error());
            mImpl->mSyntaxPage.emplace(page, std::move(*decoded));
        }
        auto& nodes = mImpl->mSyntax ? *mImpl->mSyntax : mImpl->mSyntaxPage->second;
        auto  begin = mImpl->mSyntax ? page * MetadataIndex::GraphPageSize : 0;
        auto  end   = std::min(nodes.size(), begin + MetadataIndex::GraphPageSize);
        for (size_t i = begin; i < end; ++i)
            if (nodes[i].mId == id) return std::optional(nodes[i]);
    }
    return std::optional<native_data::SyntaxNode>{};
} catch (...) {
    return ll::makeExceptionError();
}

ll::Expected<std::span<native_data::Type const>> Package::types() const try {
    return Impl::convert(reader().types());
} catch (...) {
    return ll::makeExceptionError();
}

ll::Expected<std::reference_wrapper<std::deque<native_data::SyntaxNode> const>> Package::syntax() const try {
    std::lock_guard lock(mImpl->mSyntaxMutex);
    if (!mImpl->mSyntax) {
        std::deque<native_data::SyntaxNode> graph;
        for (size_t page = 0; page < reader().index().syntaxPageCount(); ++page) {
            auto decoded = Impl::convert(reader().archive().syntaxPage(reader().index(), page));
            if (!decoded) return ll::forwardError(decoded.error());
            for (auto& item : *decoded) graph.push_back(std::move(item));
        }
        mImpl->mSyntax.emplace(std::move(graph));
        mImpl->mSyntaxPage.reset();
    }
    return std::cref(*mImpl->mSyntax);
} catch (...) {
    return ll::makeExceptionError();
}

} // namespace lr::native
