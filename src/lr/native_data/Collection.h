#pragma once
#include "lr/native_data/Metadata.public.h"
#include <deque>
#include <filesystem>
#include <llvm/ADT/StringSet.h>
#include <ranges>
#include <utility>

namespace clang {
class ASTUnit;
}

namespace lr::native_data {

// Declarations remain flat until each source has been assigned to its library.
struct CollectedDeclaration {
public:
    std::optional<uint32_t>        mOdrHash;
    std::optional<PointerLayout>   mPointerLayout;
    uint64_t                       mOwner{};
    bool                           mFixedEnum{};
    std::vector<EnumValue>         mValues;
    std::string_view               mId;
    std::string_view               mParent;
    std::string_view               mName;
    DeclarationKind                mKind{};
    std::string_view               mMangled;
    std::string_view               mSource;
    uint32_t                       mLine{};
    uint32_t                       mColumn{};
    int64_t                        mSize{-1};
    int64_t                        mAlign{-1};
    int64_t                        mBitOffset{-1};
    std::string_view               mCanonicalId;
    std::string_view               mLexicalParent;
    std::string_view               mTypeId;
    std::string_view               mResultType;
    std::string_view               mCallingConvention;
    std::string_view               mValue;
    std::string_view               mTemplate;
    uint64_t                       mRequires{};
    uint64_t                       mInitializer{};
    uint64_t                       mConstraint{};
    uint64_t                       mBody{};
    Access                         mAccess{};
    DeclarationFlags               mFlags{};
    int64_t                        mBitWidth{-1};
    uint64_t                       mSyntax{};
    std::vector<Parameter>         mParameters;
    std::vector<Base>              mBases;
    std::vector<TemplateParameter> mTemplateParameters;
    std::vector<TemplateArgument>  mTemplateArguments;
    std::vector<VirtualSlot>       mVirtualSlots;
    std::vector<std::string>       mAttributes;
    std::vector<std::string>       mOverrides;

public:
    Definition intoDefinition(std::vector<Declaration> children);
};

// Keep source paths interned until the owning partition is serialized. Node
// IDs are one-based and remain stable across partition moves.
struct SyntaxLocation {
    uint32_t mSpelling{};
    uint32_t mExpansion{};
};

// Collection owns interned text until all partitions have been published. Keep
// the public, owning schema representation at the serialization boundary.
struct CollectedSyntaxNode {
public:
    uint64_t                mId{};
    SyntaxKind              mKind{};
    uint64_t                mBegin{};
    uint64_t                mEnd{};
    uint64_t                mExpansionBegin{};
    uint64_t                mExpansionEnd{};
    std::string_view        mDeclaration;
    std::string_view        mType;
    std::string_view        mReference;
    std::vector<uint64_t>   mChildren;
    std::vector<SyntaxEdge> mEdges;
    std::string_view        mName;
    std::string_view        mOperator;
    std::string_view        mValue;
    std::string_view        mCast;
    ValueCategory           mValueCategory{};
    bool                    mDependent{};
    bool                    mNoexcept{};
    bool                    mPostfix{};
    bool                    mSubstitutionFailure{};
    std::optional<bool>     mSatisfied;

public:
    SyntaxNode intoNode() &&;
};

// MSVC deque retains popped blocks. Release completed chunks during the
// partition pass instead of retaining a second multi-million-node buffer.
class SyntaxBuffer {
private:
    static constexpr size_t                       ChunkSize = 4096;
    std::vector<std::vector<CollectedSyntaxNode>> mChunks;
    size_t                                        mSize{};

public:
    size_t               size() const { return mSize; }
    CollectedSyntaxNode& operator[](size_t index) { return mChunks[index / ChunkSize][index % ChunkSize]; }
    auto                 nodes() const { return mChunks | std::views::join; }

    void push_back(CollectedSyntaxNode node) {
        if (mSize % ChunkSize == 0) mChunks.emplace_back().reserve(ChunkSize);
        mChunks.back().push_back(std::move(node));
        ++mSize;
    }

    template <class F>
    void drain(F consume) {
        for (auto& chunk : mChunks) {
            for (auto& node : chunk) consume(std::move(node));
            std::vector<CollectedSyntaxNode>{}.swap(chunk);
        }
        mChunks.clear();
        mSize = 0;
    }
};

class SymbolCache;

struct Collection {
public:
    llvm::StringSet<>                                mText;
    std::vector<std::string>                         mSourcePaths{std::string{}};
    std::vector<SyntaxLocation>                      mSyntaxLocations{SyntaxLocation{}};
    std::deque<CollectedDeclaration>                 mDeclarations;
    std::vector<Type>                                mTypes;
    SyntaxBuffer                                     mSyntax;
    std::vector<std::pair<std::string, std::string>> mIncludes;
    std::vector<std::string>                         mSearchPaths;

public:
    std::string_view internText(std::string_view text);
    Result<>         writeSyntax(std::filesystem::path const& path);
    Result<>         readSyntax(std::filesystem::path const& path);

    static std::vector<Declaration> organize(std::deque<CollectedDeclaration> declarations, bool keepFirstRoot = false);

    void restoreLocations(std::deque<SyntaxNode>& nodes) const {
        for (auto& node : nodes) {
            auto location         = mSyntaxLocations.at(node.mId);
            node.mSource          = mSourcePaths.at(location.mSpelling);
            node.mExpansionSource = mSourcePaths.at(location.mExpansion);
        }
    }
    void collectTranslationUnit(clang::ASTUnit& unit, std::vector<std::string> const& imported, SymbolCache* cache);
};

class SymbolCache {
public:
    virtual ~SymbolCache()                                                       = default;
    virtual std::string findSymbol(std::string const& key)                       = 0;
    virtual void        recordSymbol(std::string key, std::string const& symbol) = 0;
};

} // namespace lr::native_data
