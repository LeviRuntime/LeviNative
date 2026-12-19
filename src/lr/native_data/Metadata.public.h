#pragma once
#include "lr/native_data/Kinds.public.h"
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace lr::native_data {

using Bytes = std::vector<std::byte>;

template <class T = void>
using Result = std::expected<T, std::string>;

struct ContextFiles;

// Each data structure writes one complete BEVE value and reads one complete value.
// Writing replaces the output buffer; reading rejects trailing bytes.

enum class Access : uint8_t { None, Public, Protected, Private };

enum class TypeQualifiers : uint8_t {
    None      = 0,
    Const     = 1 << 0,
    Volatile  = 1 << 1,
    Restrict  = 1 << 2,
    Unaligned = 1 << 3
};

constexpr TypeQualifiers operator|(TypeQualifiers left, TypeQualifiers right) {
    return TypeQualifiers(static_cast<uint8_t>(left) | static_cast<uint8_t>(right));
}
constexpr TypeQualifiers& operator|=(TypeQualifiers& left, TypeQualifiers right) { return left = left | right; }
constexpr bool            hasFlag(TypeQualifiers value, TypeQualifiers flag) {
    return (static_cast<uint8_t>(value) & static_cast<uint8_t>(flag)) == static_cast<uint8_t>(flag);
}

enum class DeclarationFlags : uint64_t {
    None            = 0,
    Implicit        = 1ull << 0,
    Definition      = 1ull << 1,
    Dependent       = 1ull << 2,
    Static          = 1ull << 3,
    Const           = 1ull << 4,
    Volatile        = 1ull << 5,
    Inline          = 1ull << 6,
    Virtual         = 1ull << 7,
    Pure            = 1ull << 8,
    Abstract        = 1ull << 9,
    Final           = 1ull << 10,
    Deleted         = 1ull << 11,
    Defaulted       = 1ull << 12,
    Noexcept        = 1ull << 13,
    Variadic        = 1ull << 14,
    ThreadLocal     = 1ull << 15,
    DllExport       = 1ull << 16,
    DllImport       = 1ull << 17,
    Constexpr       = 1ull << 18,
    Consteval       = 1ull << 19,
    Mutable         = 1ull << 20,
    ScopedEnum      = 1ull << 21,
    Union           = 1ull << 22,
    LvalueRef       = 1ull << 23,
    RvalueRef       = 1ull << 24,
    FunctionMacro   = 1ull << 25,
    Local           = 1ull << 26,
    ExternalLinkage = 1ull << 28,
    Class           = 1ull << 27 // C++ `class` key; needed to reproduce MSVC decorated names.
};

constexpr DeclarationFlags operator|(DeclarationFlags left, DeclarationFlags right) {
    return DeclarationFlags(static_cast<uint64_t>(left) | static_cast<uint64_t>(right));
}
constexpr DeclarationFlags operator&(DeclarationFlags left, DeclarationFlags right) {
    return DeclarationFlags(static_cast<uint64_t>(left) & static_cast<uint64_t>(right));
}
constexpr DeclarationFlags& operator|=(DeclarationFlags& left, DeclarationFlags right) { return left = left | right; }
constexpr bool              hasFlag(DeclarationFlags value, DeclarationFlags flag) { return (value & flag) == flag; }

struct TemplateArgument {
public:
    TemplateArgumentKind          mKind{};
    std::string                   mType;
    std::string                   mValue;
    std::string                   mDeclaration;
    uint64_t                      mExpression{};
    std::vector<TemplateArgument> mElements;

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct Parameter {
public:
    std::string mId;
    std::string mName;
    std::string mType;
    uint64_t    mDefault{};
    bool        mPack{};

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct TemplateParameter {
public:
    std::string                    mId;
    std::string                    mName;
    TemplateParameterKind          mKind{};
    std::string                    mType;
    TemplateArgument               mDefault;
    uint32_t                       mDepth{};
    uint32_t                       mIndex{};
    bool                           mPack{};
    std::vector<TemplateParameter> mParameters;

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct Base {
public:
    std::string mDeclaration;
    std::string mType;
    Access      mAccess{};
    bool        mVirtual{};
    int64_t     mOffset{-1};

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct VirtualSlot {
public:
    std::string     mDeclaration;
    VirtualSlotKind mKind{};
    uint64_t        mIndex{};
    int64_t         mTableOffset{};
    int64_t         mThisAdjustment{};
    int64_t         mReturnAdjustment{};
    int64_t         mThisVirtualOffset{};
    int64_t         mThisVtordispOffset{};
    int64_t         mThisVbptrOffset{};
    int64_t         mThisVbOffsetOffset{};
    int64_t         mReturnVirtualOffset{};
    int64_t         mReturnVbptrOffset{};
    int64_t         mReturnVbIndex{};

public:
    bool operator==(VirtualSlot const&) const = default;

    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

// Canonical semantic facts, independent of typedef spelling. Layout traits
// are only available for complete, non-dependent object types.
struct TypeTraits {
public:
    std::string mBuiltin; // Clang BuiltinType kind (e.g. UInt, Char_S), empty for non-builtins.
    bool        mIsUnsigned{};
    bool        mIsSigned{};
    bool        mHasLayoutTraits{};
    bool        mIsPOD{};
    bool        mIsTriviallyCopyable{};
    bool        mIsTriviallyDestructible{};
    bool        mIsStandardLayout{};

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct Type {
public:
    std::string                   mId;
    TypeKind                      mKind{};
    TypeTraits                    mTraits;
    std::string                   mSpelling;
    std::string                   mCanonical;
    std::string                   mDeclaration;
    std::string                   mElement;
    std::string                   mResult;
    std::string                   mCallingConvention;
    std::vector<std::string>      mParameters;
    std::vector<TemplateArgument> mArguments;
    TypeQualifiers                mQualifiers{};
    uint32_t                      mAddressSpace{};
    int64_t                       mSize{-1};
    int64_t                       mAlign{-1};
    int64_t                       mCount{-1};
    bool                          mVariadic{};
    bool                          mDependent{};
    TypeKind                      mCanonicalKind{};
    // Dependent lookup is a type edge, not a split of the printed spelling.
    std::string mQualifierType;
    std::string mDependentMember;
    uint64_t    mExtentExpression{};

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

enum class SyntaxRole : uint8_t {
    Operand,
    Left,
    Right,
    Condition,
    Then,
    Else,
    Init,
    Increment,
    Body,
    Callee,
    Argument,
    Base,
    Index,
    Result,
    Parameter,
    Requirement,
    Constraint,
    ReturnTypeConstraint,
    Type,
    Initializer,
    Handler
};

enum class ValueCategory : uint8_t { None, Lvalue, Xvalue, Prvalue };

struct SyntaxEdge {
public:
    SyntaxRole mRole{};
    uint64_t   mNode{};
    uint32_t   mIndex{};

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

// Spelling offsets address the archived definition buffer. Expansion offsets
// identify the invocation that owns a macro-generated node. Ranges are half-open.
// Complete compiler semantics remain in the serialized Clang AST.
struct SyntaxNode {
public:
    uint64_t                mId{};
    SyntaxKind              mKind{};
    std::string             mSource;
    uint64_t                mBegin{};
    uint64_t                mEnd{};
    std::string             mExpansionSource;
    uint64_t                mExpansionBegin{};
    uint64_t                mExpansionEnd{};
    std::string             mDeclaration;
    std::string             mType;
    std::string             mReference;
    std::vector<uint64_t>   mChildren;
    std::vector<SyntaxEdge> mEdges;
    std::string             mName;
    std::string             mOperator;
    std::string             mValue;
    std::string             mCast;
    ValueCategory           mValueCategory{};
    bool                    mDependent{};
    bool                    mNoexcept{};
    bool                    mPostfix{};
    bool                    mSubstitutionFailure{};
    std::optional<bool>     mSatisfied;

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct Dependency {
public:
    std::string mName;
    std::string mIdentity;
    bool        mContextual{};

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct SourceInclude {
public:
    uint32_t    mSourceIndex{};
    std::string mExternalPath;

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct Source {
public:
    std::string mOriginalPath;
    std::string mRelativePath;
    std::string mEntry;
    int64_t     mModified{};
    // Same-package include targets use a source index; cross-package targets
    // retain their original path. This preserves include order without repeating
    // local source paths for every edge.
    std::vector<SourceInclude> mIncludes;
    // False when any active include target was outside the distributed sources.
    bool mIncludesComplete{true};

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct Manifest {
public:
    std::string              mName;
    std::string              mTarget;
    std::string              mCompiler;
    std::string              mAstPath;
    int64_t                  mAstModified{};
    std::vector<std::string> mLinks;
    std::vector<std::string> mArguments;
    std::vector<Dependency>  mDependencies;
    std::vector<Source>      mSources;
    std::string              mContext;
    std::string              mAstProvider;
    std::vector<std::string> mHeaders;
    std::vector<std::string> mIncludePaths;
    // File names relative to lib/<package>/ beside the metadata directory.
    std::vector<std::string> mStaticLibraries;
    // Providers promise ABI compatibility; individual DLL builds are interchangeable.
    std::vector<std::string> mRuntimeLibraries;

public:
    Result<>    write(Bytes& output) const;
    Result<>    read(std::span<std::byte const> input);
    static bool validName(std::string_view name) {
        return !name.empty() && !name.ends_with('.') && !name.ends_with(' ')
            && name.find_first_of("/\\:") == std::string_view::npos && name.find('\0') == std::string_view::npos;
    }
    static bool validStaticLibrary(std::string_view name) {
        auto dot = name.rfind('.');
        if (!validName(name) || dot == std::string_view::npos || dot == 0) return false;
        std::string extension(name.substr(dot));
        for (char& c : extension)
            if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        return extension == ".lib" || extension == ".a";
    }
    Result<std::vector<std::string>> contextArguments(ContextFiles const& files, bool includeAst = true) const;
};

// The lookup index complements the complete serialized Clang AST. It does not
// substitute a printed type spelling for a C++ definition or template body.
struct Declaration;

struct Namespace {
public:
    std::vector<Declaration> mMembers;

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct PointerLayout {
public:
    std::string mPointee;
    // Unique matching pointer subobject, in bytes. Not proof of operator-> behavior.
    int64_t mOffset{-1};
    bool    mBooleanConversion{};

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct Record {
public:
    // Compare complete definitions produced by the same compiler. Packing
    // flags still require an independent check of the actual ABI layout.
    std::optional<uint32_t>        mOdrHash;
    std::string                    mType;
    int64_t                        mSize{-1};
    int64_t                        mAlign{-1};
    std::vector<Base>              mBases;
    std::vector<VirtualSlot>       mVirtualSlots;
    std::string                    mTemplate;
    uint64_t                       mRequires{};
    std::vector<TemplateParameter> mTemplateParameters;
    std::vector<TemplateArgument>  mTemplateArguments;
    std::vector<Declaration>       mMembers;
    std::optional<PointerLayout>   mPointerLayout;

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct EnumValue {
public:
    std::string              mId;
    std::string              mName;
    std::string              mValue;
    uint64_t                 mInitializer{};
    std::string              mType;
    std::string              mSource;
    uint32_t                 mLine{};
    uint32_t                 mColumn{};
    uint64_t                 mSyntax{};
    std::vector<std::string> mAttributes;

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct Enumeration {
public:
    std::string              mType;
    std::string              mUnderlyingType;
    int64_t                  mSize{-1};
    int64_t                  mAlign{-1};
    bool                     mFixed{};
    std::vector<EnumValue>   mValues;
    std::vector<Declaration> mMembers;

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct Function {
public:
    std::string                    mType;
    std::string                    mMangled;
    std::string                    mResultType;
    std::string                    mCallingConvention;
    std::vector<Parameter>         mParameters;
    uint64_t                       mRequires{};
    std::string                    mTemplate;
    std::vector<TemplateParameter> mTemplateParameters;
    std::vector<TemplateArgument>  mTemplateArguments;
    std::vector<std::string>       mOverrides;
    uint64_t                       mBody{};
    std::vector<Declaration>       mLocals;

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct Field {
public:
    std::string              mType;
    int64_t                  mBitOffset{-1};
    int64_t                  mBitWidth{-1};
    uint64_t                 mInitializer{};
    std::vector<Declaration> mMembers;

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct Variable {
public:
    std::string                    mType;
    std::string                    mMangled;
    uint64_t                       mInitializer{};
    std::string                    mTemplate;
    uint64_t                       mRequires{};
    std::vector<TemplateParameter> mTemplateParameters;
    std::vector<TemplateArgument>  mTemplateArguments;
    std::vector<Declaration>       mMembers;

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct Alias {
public:
    std::string              mType;
    std::string              mTarget;
    std::vector<Declaration> mMembers;

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct Template {
public:
    std::vector<TemplateParameter> mParameters;
    uint64_t                       mRequires{};
    uint64_t                       mConstraint{};
    std::vector<Declaration>       mMembers;

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct Macro {
public:
    std::vector<std::string> mParameters;
    std::string              mBody;

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

struct OtherDeclaration {
public:
    std::string              mType;
    std::string              mValue;
    std::vector<Declaration> mMembers;

public:
    Result<> write(Bytes& output) const;
    Result<> read(std::span<std::byte const> input);
};

using Definition =
    std::variant<Namespace, Record, Enumeration, Function, Field, Variable, Alias, Template, Macro, OtherDeclaration>;

// Definition ownership is a tree. IDs express semantic and cross-library references.
struct Declaration {
public:
    std::string              mId;
    std::string              mCanonicalId;
    std::string              mParent;
    std::string              mLexicalParent;
    std::string              mName;
    DeclarationKind          mKind{};
    std::string              mSource;
    uint32_t                 mLine{};
    uint32_t                 mColumn{};
    Access                   mAccess{};
    DeclarationFlags         mFlags{};
    uint64_t                 mSyntax{};
    std::vector<std::string> mAttributes;
    Definition               mDefinition;

public:
    Result<>                     write(Bytes& output) const;
    Result<>                     read(std::span<std::byte const> input);
    std::span<Declaration const> members() const;
    template <class F>
    static void forEach(std::span<Declaration const> declarations, F&& function) {
        for (auto& declaration : declarations) {
            function(declaration);
            forEach(declaration.members(), function);
        }
    }
};

inline constexpr uint32_t metadataSchema = 1;

struct DeclarationPage;

struct Metadata {
public:
    uint32_t                 mSchema{metadataSchema};
    Manifest                 mManifest;
    std::vector<Declaration> mDeclarations;
    std::vector<Type>        mTypes;
    std::deque<SyntaxNode>   mSyntax;

public:
    Result<>            write(Bytes& output) const;
    Result<>            read(std::span<std::byte const> input);
    Result<>            write(std::ostream& output) const;
    Result<std::string> writeJson() const;
    Result<>            readJson(std::string_view input);
    Result<>            writeDeclarationPage(DeclarationPage const& page, Bytes& output) const;
    Result<>            writeTypePage(size_t page, Bytes& output) const;
    Result<>            writeSyntaxPage(size_t page, Bytes& output) const;
};

} // namespace lr::native_data
