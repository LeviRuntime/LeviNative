#include "lr/native_data/Reader.public.h"
#include <algorithm>
#include <deque>
#include <mutex>

namespace lr::native_data {
static auto candidates(std::vector<uint64_t> const& keys, MetadataIndex::Key category, std::string_view key) {
    return std::ranges::equal_range(keys, MetadataIndex::fingerprint(category, key), {}, [](uint64_t item) {
        return uint32_t(item >> 32);
    });
}
Result<> MetadataIndex::validateArchive(Archive const& archive) const {
    for (size_t i = 0; i < mPages.size(); ++i) {
        auto section = std::string(Archive::DeclarationPagePrefix) + std::to_string(i);
        if (!archive.sectionSize(section)) return std::unexpected("Missing SDK declaration section " + section);
    }
    for (size_t i = 0; i < typePageCount(); ++i) {
        auto section = std::string(Archive::MetadataTypesSection);
        if (i) section += "/" + std::to_string(i);
        if (!archive.sectionSize(section)) return std::unexpected("Missing SDK graph section " + section);
    }
    for (size_t i = 0; i < syntaxPageCount(); ++i) {
        auto section = std::string(Archive::MetadataSyntaxSection);
        if (i) section += "/" + std::to_string(i);
        if (!archive.sectionSize(section)) return std::unexpected("Missing SDK graph section " + section);
    }
    return {};
}

struct CatalogReader::Impl {
public:
    struct Page {
        std::vector<Declaration>        mRoots;
        std::vector<Declaration const*> mItems;
    };
    Archive                                                           mArchive;
    MetadataIndex                                                     mIndex;
    std::mutex                                                        mMutex;
    std::vector<std::weak_ptr<Page const>>                            mPages;
    std::deque<std::shared_ptr<Page const>>                           mRecent;
    std::mutex                                                        mAllMutex;
    std::vector<std::shared_ptr<Page const>>                          mPinned;
    std::vector<Declaration const*>                                   mAll;
    std::mutex                                                        mTypeMutex;
    size_t                                                            mTypeLimit = 1;
    std::deque<std::pair<size_t, std::shared_ptr<std::vector<Type>>>> mTypes;

    std::shared_ptr<std::vector<Type>> mFullTypes;

public:
    Impl(Archive archive, MetadataIndex index)
    : mArchive(std::move(archive)),
      mIndex(std::move(index)),
      mPages(mIndex.mPages.size()) {}

    Result<std::shared_ptr<Page const>> load(size_t number) {
        std::lock_guard lock(mMutex);
        auto            page = mPages[number].lock();
        if (!page) {
            auto roots = mArchive.declarationPage(mIndex, number);
            if (!roots) return std::unexpected(roots.error());
            auto fresh = std::make_shared<Page>();
            fresh->mItems.reserve(mIndex.mPages[number].mCount);
            fresh->mRoots = std::move(*roots);
            Declaration::forEach(fresh->mRoots, [&](auto& value) { fresh->mItems.push_back(&value); });
            page           = std::move(fresh);
            mPages[number] = page;
        }
        if (mRecent.empty() || mRecent.back() != page) {
            std::erase(mRecent, page);
            mRecent.push_back(page);
            if (mRecent.size() > 8) mRecent.pop_front();
        }
        return page;
    }
};

CatalogReader::CatalogReader(Archive archive, MetadataIndex index)
: mImpl(std::make_unique<Impl>(std::move(archive), std::move(index))) {}
CatalogReader::~CatalogReader() = default;

Result<std::shared_ptr<CatalogReader>> CatalogReader::open(std::filesystem::path const& path) {
    auto file = Archive::open(path);
    if (!file) return std::unexpected(file.error());
    auto bytes = file->read(Archive::MetadataIndexSection);
    if (!bytes) return std::unexpected(bytes.error());
    MetadataIndex index;
    if (auto result = index.readSection(*bytes); !result) return std::unexpected(result.error());
    if (auto result = index.validateArchive(*file); !result) return std::unexpected(result.error());
    return std::make_shared<CatalogReader>(std::move(*file), std::move(index));
}

Archive const&       CatalogReader::archive() const { return mImpl->mArchive; }
MetadataIndex const& CatalogReader::index() const { return mImpl->mIndex; }
Manifest const&      CatalogReader::manifest() const { return index().mManifest; }

size_t CatalogReader::residentDeclarationCount() const {
    std::lock_guard lock(mImpl->mMutex);
    size_t          count{};
    for (auto& slot : mImpl->mPages)
        if (auto page = slot.lock()) count += page->mItems.size();
    return count;
}

bool CatalogReader::importCandidate(size_t ordinal) const {
    return ordinal < index().mFlags.size() && !(index().mFlags[ordinal] & MetadataIndex::SkipImport);
}

std::string_view CatalogReader::sourcePath(size_t ordinal) const {
    auto owner = index().mOwners.at(ordinal);
    if (owner == MetadataIndex::Missing) return {};
    return manifest().mSources.at(owner).mOriginalPath;
}

Result<std::shared_ptr<Declaration const>> CatalogReader::declaration(size_t ordinal) const {
    if (ordinal >= index().mOwners.size())
        return std::unexpected("Invalid SDK declaration index " + std::to_string(ordinal));
    auto& pages = index().mPages;
    auto  it    = std::ranges::upper_bound(pages, ordinal, {}, &DeclarationPage::mBegin) - 1;
    auto  page  = mImpl->load(it - pages.begin());
    if (!page) return std::unexpected(page.error());
    auto value = (*page)->mItems[ordinal - it->mBegin];
    return std::shared_ptr<Declaration const>(std::move(*page), value);
}

Result<std::span<Declaration const* const>> CatalogReader::declarations() const {
    std::lock_guard lock(mImpl->mAllMutex);
    if (mImpl->mPinned.empty()) {
        std::vector<Declaration const*> declarations;
        declarations.reserve(index().mOwners.size());
        std::vector<std::shared_ptr<Impl::Page const>> pinned;
        for (size_t i = 0; i < index().mPages.size(); ++i) {
            auto page = mImpl->load(i);
            if (!page) return std::unexpected(page.error());
            pinned.push_back(std::move(*page));
            auto& items = pinned.back()->mItems;
            declarations.insert(declarations.end(), items.begin(), items.end());
        }
        mImpl->mPinned = std::move(pinned);
        mImpl->mAll    = std::move(declarations);
    }
    return std::span<Declaration const* const>(mImpl->mAll);
}

Result<std::vector<uint32_t>> CatalogReader::find(Lookup lookup, std::string_view key) const {
    auto category = MetadataIndex::Key::Name;
    switch (lookup) {
    case Lookup::Import:
    case Lookup::Name:
        break;
    case Lookup::Member:
        category = MetadataIndex::Key::Member;
        break;
    case Lookup::TypeDefinition:
        category = MetadataIndex::Key::Type;
        break;
    case Lookup::Derived:
        category = MetadataIndex::Key::Derived;
        break;
    case Lookup::Symbol:
        category = MetadataIndex::Key::Symbol;
        break;
    }
    std::vector<uint32_t> result;
    for (auto entry : candidates(index().mKeys, category, key)) {
        auto ordinal = uint32_t(entry);
        if (lookup == Lookup::Import && !importCandidate(ordinal)) continue;
        auto item = declaration(ordinal);
        if (!item) return std::unexpected(item.error());
        if (MetadataIndex::matchesKey(**item, category, key)) result.push_back(ordinal);
    }
    return result;
}

void CatalogReader::setTypePageLimit(size_t pages) {
    std::lock_guard lock(mImpl->mTypeMutex);
    mImpl->mTypeLimit = std::max<size_t>(1, pages);
    while (mImpl->mTypes.size() > mImpl->mTypeLimit) mImpl->mTypes.pop_front();
}

Result<std::shared_ptr<Type const>> CatalogReader::type(std::string_view id) const {
    std::lock_guard lock(mImpl->mTypeMutex);
    auto&           cache = mImpl->mTypes;
    for (auto key : candidates(index().mTypeKeys, MetadataIndex::Key::Type, id)) {
        auto ordinal = uint32_t(key);
        if (auto& full = mImpl->mFullTypes) {
            auto& item = full->at(ordinal);
            if (item.mId == id) return std::shared_ptr<Type const>(full, &item);
            continue;
        }
        auto number = ordinal / MetadataIndex::GraphPageSize;
        auto it     = std::ranges::find_if(cache, [&](auto& pair) { return pair.first == number; });
        if (it == cache.end()) {
            auto decoded = archive().typePage(index(), number);
            if (!decoded) return std::unexpected(decoded.error());
            if (cache.size() == mImpl->mTypeLimit) cache.pop_front();
            cache.emplace_back(number, std::make_shared<std::vector<Type>>(std::move(*decoded)));
            it = std::prev(cache.end());
        }
        auto& value = it->second->at(ordinal % MetadataIndex::GraphPageSize);
        if (value.mId == id) return std::shared_ptr<Type const>(it->second, &value);
    }
    return nullptr;
}

Result<std::span<Type const>> CatalogReader::types() const {
    std::lock_guard lock(mImpl->mTypeMutex);
    if (!mImpl->mFullTypes) {
        auto graph = std::make_shared<std::vector<Type>>();
        graph->reserve(index().mTypeKeys.size());
        for (size_t page = 0; page < index().typePageCount(); ++page) {
            auto decoded = archive().typePage(index(), page);
            if (!decoded) return std::unexpected(decoded.error());
            for (auto& item : *decoded) graph->push_back(std::move(item));
        }
        mImpl->mFullTypes = std::move(graph);
        mImpl->mTypes.clear();
    }
    return std::span<Type const>(*mImpl->mFullTypes);
}
} // namespace lr::native_data
