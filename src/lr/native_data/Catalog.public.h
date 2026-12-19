#pragma once
#include "lr/native_data/Archive.public.h"

namespace lr::native_data {
// Declaration ordinals are preorder positions, including nested declarations.
// Pages always contain whole root subtrees; no borrowed member can move when
// another page is opened. Only the directory and search keys are resident.
struct DeclarationPage {
public:
    uint32_t mBegin{};
    uint32_t mCount{};
    uint32_t mRootBegin{};
    uint32_t mRoots{};

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};
// Snapshot validation must not fault in declaration pages. Preserve the exact
// ABI facts, excluding traversal-local type IDs, syntax IDs and method bodies.
struct LayoutBase {
public:
    std::string mDeclaration;
    bool        mVirtual{};
    int64_t     mOffset{};

public:
    bool operator==(LayoutBase const&) const = default;

    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};
struct LayoutField {
public:
    int64_t mBitOffset{};
    int64_t mBitWidth{};

public:
    bool operator==(LayoutField const&) const = default;

    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};
struct LayoutDefinition {
public:
    uint32_t                 mOdrHash{};
    std::vector<LayoutBase>  mBases;
    std::vector<LayoutField> mFields;
    std::vector<VirtualSlot> mVirtualSlots;

public:
    bool operator==(LayoutDefinition const&) const = default;

    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};
struct LayoutEntry {
public:
    std::string                     mId;
    uint32_t                        mIndex{};
    int64_t                         mSize{};
    int64_t                         mAlign{};
    std::optional<LayoutDefinition> mDefinition;

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};
struct SyntaxRange {
public:
    uint64_t mMinimum{};
    uint64_t mMaximum{};

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};
struct MetadataIndex {
public:
    enum class Key : uint8_t { Name, Type, Member, Derived, Symbol };
    static constexpr uint8_t  TypeDefinition  = 1;
    static constexpr uint8_t  MacroDefinition = 2;
    static constexpr uint8_t  SkipImport      = 4;
    static constexpr uint32_t Missing         = UINT32_MAX;
    static constexpr size_t   GraphPageSize   = 1024;

    Manifest                     mManifest;
    std::vector<DeclarationPage> mPages;
    std::vector<uint64_t>        mKeys;
    std::vector<uint32_t>        mOwners;
    std::vector<uint8_t>         mFlags;
    std::vector<LayoutEntry>     mLayouts;
    std::vector<uint64_t>        mTypeKeys;
    uint64_t                     mSyntaxCount{};
    std::vector<SyntaxRange>     mSyntaxRanges;

public:
    Result<>                     write(Bytes& output) const;
    Result<>                     read(std::span<std::byte const> input);
    Result<>                     readSection(std::span<std::byte const> input);
    Result<>                     writeSection(uint32_t schema, Bytes& output) const;
    Result<>                     validate() const;
    Result<>                     validateArchive(Archive const& archive) const;
    static Result<MetadataIndex> build(Metadata const& metadata);
    static uint32_t              fingerprint(Key category, std::string_view key);
    static bool                  matchesKey(Declaration const& declaration, Key category, std::string_view key);
    size_t                       typePageCount() const;
    size_t                       syntaxPageCount() const;

private:
    static bool definesType(Declaration const& declaration);
    template <class Emit>
    static void        forEachKey(Declaration const& declaration, Emit&& emit);
    static LayoutEntry layoutEntry(std::string const& id, uint32_t index, Record const& record);
};
} // namespace lr::native_data
