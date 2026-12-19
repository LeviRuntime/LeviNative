#include "lr/native_data/Catalog.public.h"
#include <algorithm>
#include <cctype>
#include <parallel_hashmap/phmap.h>

namespace lr::native_data {
using Key = MetadataIndex::Key;

uint32_t MetadataIndex::fingerprint(Key category, std::string_view key) {
    uint32_t hash = 2166136261u ^ static_cast<uint32_t>(category);
    for (unsigned char byte : key) hash = (hash ^ byte) * 16777619u;
    return hash;
}

bool MetadataIndex::definesType(Declaration const& declaration) {
    if (hasFlag(declaration.mFlags, DeclarationFlags::Implicit)) return false;
    auto& definition = declaration.mDefinition;
    if (std::holds_alternative<Alias>(definition)) return true;
    return hasFlag(declaration.mFlags, DeclarationFlags::Definition)
        && (std::holds_alternative<Record>(definition) || std::holds_alternative<Enumeration>(definition));
}

template <class Emit>
void MetadataIndex::forEachKey(Declaration const& value, Emit&& emit) {
    auto add = [&](Key category, std::string_view text) {
        if (!text.empty()) emit(category, text);
    };
    add(Key::Name, value.mName);
    add(Key::Name, value.mId);
    add(Key::Member, value.mParent);
    auto type = definesType(value);
    if (type) {
        add(Key::Type, value.mName);
        add(Key::Type, value.mId);
        add(Key::Type, value.mCanonicalId);
    }
    std::visit([&](auto& definition) {
        if constexpr (requires { definition.mType; }) {
            if (type) add(Key::Type, definition.mType);
        }
        if constexpr (requires { definition.mMangled; }) add(Key::Symbol, definition.mMangled);
        if constexpr (requires { definition.mBases; }) {
            for (auto& base : definition.mBases) add(Key::Derived, base.mDeclaration);
        }
    }, value.mDefinition);
}

bool MetadataIndex::matchesKey(Declaration const& value, Key category, std::string_view key) {
    bool match = false;
    forEachKey(value, [&](Key candidate, std::string_view text) { match |= candidate == category && text == key; });
    return match;
}

LayoutEntry MetadataIndex::layoutEntry(std::string const& id, uint32_t index, Record const& record) {
    LayoutEntry layout{id, index, record.mSize, record.mAlign, {}};
    if (!record.mOdrHash) return layout;
    auto& definition         = layout.mDefinition.emplace();
    definition.mOdrHash      = *record.mOdrHash;
    definition.mVirtualSlots = record.mVirtualSlots;
    for (auto& base : record.mBases) definition.mBases.push_back({base.mDeclaration, base.mVirtual, base.mOffset});
    for (auto& member : record.mMembers)
        if (auto field = std::get_if<Field>(&member.mDefinition))
            definition.mFields.push_back({field->mBitOffset, field->mBitWidth});
    return layout;
}
Result<MetadataIndex> MetadataIndex::build(Metadata const& metadata) try {
    auto pathKey = [](std::string_view name) {
        auto path =
            std::filesystem::path(std::u8string_view(reinterpret_cast<char8_t const*>(name.data()), name.size()))
                .lexically_normal()
                .generic_u8string();
        std::string key(reinterpret_cast<char const*>(path.data()), path.size());
        std::ranges::transform(key, key.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        return key;
    };
    MetadataIndex result;
    result.mManifest = metadata.mManifest;
    if (metadata.mTypes.size() > Missing) return std::unexpected("SDK type index exceeds 32-bit capacity");
    result.mTypeKeys.reserve(metadata.mTypes.size());
    for (auto& type : metadata.mTypes) {
        result.mTypeKeys.push_back((uint64_t(fingerprint(Key::Type, type.mId)) << 32) | result.mTypeKeys.size());
    }
    std::ranges::sort(result.mTypeKeys);
    for (auto& node : metadata.mSyntax) {
        if (result.mSyntaxCount++ % GraphPageSize == 0) result.mSyntaxRanges.push_back({node.mId, node.mId});
        auto& range    = result.mSyntaxRanges.back();
        range.mMinimum = std::min(range.mMinimum, node.mId);
        range.mMaximum = std::max(range.mMaximum, node.mId);
    }
    auto& sources = metadata.mManifest.mSources;
    if (sources.size() > Missing || metadata.mDeclarations.size() > Missing)
        return std::unexpected("SDK index exceeds 32-bit capacity");
    phmap::flat_hash_map<std::string_view, uint32_t> originals;
    phmap::flat_hash_map<std::string, uint32_t>      paths;
    originals.reserve(sources.size());
    paths.reserve(sources.size());
    for (uint32_t i = 0; i < sources.size(); ++i) {
        originals.emplace(sources[i].mOriginalPath, i);
        paths.emplace(pathKey(sources[i].mOriginalPath), i);
    }
    // Auto-import needs a definition, not hundreds of forward declarations
    // scattered across unrelated headers. Preserve all of them for reflection.
    using Identity = std::pair<std::string_view, std::string_view>;
    phmap::flat_hash_set<Identity> definitions;
    Declaration::forEach(metadata.mDeclarations, [&](Declaration const& value) {
        if (!value.mCanonicalId.empty() && definesType(value)) definitions.emplace(value.mName, value.mCanonicalId);
    });
    constexpr size_t TargetPageSize = 512;
    for (uint32_t root = 0; root < metadata.mDeclarations.size(); ++root) {
        if (result.mPages.empty() || result.mPages.back().mCount >= TargetPageSize)
            result.mPages.push_back({static_cast<uint32_t>(result.mOwners.size()), 0, root, 0});
        auto& page = result.mPages.back();
        ++page.mRoots;
        Declaration::forEach(std::span(metadata.mDeclarations).subspan(root, 1), [&](Declaration const& value) {
            if (result.mOwners.size() == Missing) throw std::length_error("SDK index exceeds 32-bit capacity");
            auto index = static_cast<uint32_t>(result.mOwners.size());
            ++page.mCount;
            forEachKey(value, [&](Key category, std::string_view key) {
                result.mKeys.push_back((uint64_t(fingerprint(category, key)) << 32) | index);
            });
            if (auto record = std::get_if<Record>(&value.mDefinition); record && record->mSize >= 0)
                result.mLayouts.push_back(layoutEntry(value.mId, index, *record));
            auto [owner, inserted] = originals.try_emplace(value.mSource, Missing);
            if (inserted && !value.mSource.empty()) {
                auto found = paths.find(pathKey(value.mSource));
                if (found != paths.end()) owner->second = found->second;
            }
            result.mOwners.push_back(value.mSource.empty() ? Missing : owner->second);
            uint8_t flags = definesType(value) ? TypeDefinition : 0;
            if (value.mKind == DeclarationKind::MacroDefinition && !hasFlag(value.mFlags, DeclarationFlags::Implicit))
                flags |= MacroDefinition;
            if (hasFlag(value.mFlags, DeclarationFlags::Implicit)
                || (!hasFlag(value.mFlags, DeclarationFlags::Definition)
                    && (std::holds_alternative<Record>(value.mDefinition)
                        || std::holds_alternative<Enumeration>(value.mDefinition))
                    && definitions.contains(Identity{value.mName, value.mCanonicalId})))
                flags |= SkipImport;
            result.mFlags.push_back(flags);
        });
    }
    std::ranges::sort(result.mKeys);
    auto duplicates = std::ranges::unique(result.mKeys);
    result.mKeys.erase(duplicates.begin(), duplicates.end());
    return result;
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

Result<> MetadataIndex::validate() const {
    if (mTypeKeys.size() > Missing || !std::ranges::is_sorted(mTypeKeys)
        || std::ranges::any_of(mTypeKeys, [&](uint64_t key) { return uint32_t(key) >= mTypeKeys.size(); }))
        return std::unexpected("Invalid SDK type index");
    if (mSyntaxRanges.size() != (mSyntaxCount ? syntaxPageCount() : 0)
        || std::ranges::any_of(mSyntaxRanges, [](auto& range) { return range.mMaximum < range.mMinimum; }))
        return std::unexpected("Invalid SDK syntax index");
    auto count = mOwners.size();
    if (count > Missing || mFlags.size() != count || mManifest.mSources.size() > Missing)
        return std::unexpected("Invalid SDK catalog dimensions");
    uint64_t begin{}, root{};
    for (auto& page : mPages) {
        if (!page.mRoots || page.mRoots > page.mCount || begin != page.mBegin || root != page.mRootBegin)
            return std::unexpected("Invalid SDK declaration page");
        begin += page.mCount;
        root  += page.mRoots;
    }
    if (begin != count) return std::unexpected("Invalid SDK declaration count");
    for (auto owner : mOwners)
        if (owner != Missing && owner >= mManifest.mSources.size()) return std::unexpected("Invalid SDK source index");
    for (auto& layout : mLayouts)
        if (layout.mIndex >= count) return std::unexpected("Invalid SDK layout index");
    if (!std::ranges::is_sorted(mKeys)
        || std::ranges::any_of(mKeys, [&](uint64_t key) { return uint32_t(key) >= count; }))
        return std::unexpected("Invalid SDK declaration index");
    return {};
}
size_t MetadataIndex::typePageCount() const {
    return mTypeKeys.empty() ? 1 : 1 + (mTypeKeys.size() - 1) / GraphPageSize;
}

size_t MetadataIndex::syntaxPageCount() const { return mSyntaxCount ? 1 + (mSyntaxCount - 1) / GraphPageSize : 1; }

} // namespace lr::native_data
