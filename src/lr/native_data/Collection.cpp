#include "lr/native_data/Collection.h"
#include "lr/native_data/Serialization.h"
#include <fstream>
#include <glaze/beve.hpp>
#include <limits>
#include <parallel_hashmap/phmap.h>

namespace lr::native_data {
SyntaxNode CollectedSyntaxNode::intoNode() && {
    return {
        mId,
        mKind,
        {},
        mBegin,
        mEnd,
        {},
        mExpansionBegin,
        mExpansionEnd,
        std::string(mDeclaration),
        std::string(mType),
        std::string(mReference),
        std::move(mChildren),
        std::move(mEdges),
        std::string(mName),
        std::string(mOperator),
        std::string(mValue),
        std::string(mCast),
        mValueCategory,
        mDependent,
        mNoexcept,
        mPostfix,
        mSubstitutionFailure,
        mSatisfied
    };
}

std::string_view Collection::internText(std::string_view text) {
    if (text.empty()) return {};
    auto key = mText.insert(llvm::StringRef(text.data(), text.size())).first->getKey();
    return {key.data(), key.size()};
}

Result<> Collection::writeSyntax(std::filesystem::path const& path) try {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    auto          integer = [&](uint64_t value) { output.write(reinterpret_cast<char const*>(&value), sizeof(value)); };
    integer(mSyntax.size());
    std::vector<SyntaxNode> nodes;
    nodes.reserve(4096);
    Bytes bytes;
    auto  flush = [&] {
        if (nodes.empty()) return;
        bytes.clear();
        if (auto error = glz::write_beve(nodes, bytes)) throw std::runtime_error(glz::format_error(error));
        integer(bytes.size());
        output.write(reinterpret_cast<char const*>(bytes.data()), bytes.size());
        if (!output) throw std::runtime_error("Cannot write temporary syntax nodes");
        nodes.clear();
    };
    mSyntax.drain([&](CollectedSyntaxNode&& node) {
        nodes.push_back(std::move(node).intoNode());
        if (nodes.size() == 4096) flush();
    });
    flush();
    output.close();
    if (!output) return std::unexpected("Cannot write temporary syntax nodes");
    return {};
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

Result<> Collection::readSyntax(std::filesystem::path const& path) try {
    if (mSyntax.size()) return std::unexpected("Cannot replace collected syntax nodes");
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) return std::unexpected("Cannot read temporary syntax nodes");
    auto end = input.tellg();
    input.seekg(0);
    auto integer = [&] {
        uint64_t value{};
        if (!input.read(reinterpret_cast<char*>(&value), sizeof(value)))
            throw std::runtime_error("Truncated temporary syntax nodes");
        return value;
    };
    auto  remaining = integer();
    Bytes bytes;
    while (remaining) {
        auto size     = integer();
        auto position = input.tellg();
        if (position < 0 || end < position || size > uint64_t(end - position))
            return std::unexpected("Invalid temporary syntax frame size");
        bytes.resize(size);
        if (!input.read(reinterpret_cast<char*>(bytes.data()), bytes.size()))
            return std::unexpected("Cannot read temporary syntax frame");
        std::vector<SyntaxNode> nodes;
        auto error = glz::read<glz::opts{.format = glz::BEVE, .error_on_missing_keys = true}>(nodes, bytes);
        if (error) return std::unexpected(glz::format_error(error));
        if (error.count != bytes.size() || nodes.empty() || nodes.size() > remaining)
            return std::unexpected("Invalid temporary syntax node count");
        remaining -= nodes.size();
        for (auto& node : nodes) {
            mSyntax.push_back(
                {node.mId,
                 node.mKind,
                 node.mBegin,
                 node.mEnd,
                 node.mExpansionBegin,
                 node.mExpansionEnd,
                 internText(node.mDeclaration),
                 internText(node.mType),
                 internText(node.mReference),
                 std::move(node.mChildren),
                 std::move(node.mEdges),
                 internText(node.mName),
                 internText(node.mOperator),
                 internText(node.mValue),
                 internText(node.mCast),
                 node.mValueCategory,
                 node.mDependent,
                 node.mNoexcept,
                 node.mPostfix,
                 node.mSubstitutionFailure,
                 node.mSatisfied}
            );
        }
    }
    if (input.peek() != std::char_traits<char>::eof()) return std::unexpected("Trailing temporary syntax nodes");
    return {};
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

Definition CollectedDeclaration::intoDefinition(std::vector<Declaration> children) {
    using enum DeclarationKind;
    switch (mKind) {
    case NamespaceDecl:
        return Namespace{std::move(children)};
    case RecordDecl:
    case CXXRecordDecl:
    case ClassTemplateSpecializationDecl:
    case ClassTemplatePartialSpecializationDecl:
        return Record{
            mOdrHash,
            std::string(mTypeId),
            mSize,
            mAlign,
            std::move(mBases),
            std::move(mVirtualSlots),
            std::string(mTemplate),
            std::move(mRequires),
            std::move(mTemplateParameters),
            std::move(mTemplateArguments),
            std::move(children),
            std::move(mPointerLayout)
        };
    case EnumDecl:
        return Enumeration{
            std::string(mTypeId),
            std::string(mResultType),
            mSize,
            mAlign,
            mFixedEnum,
            std::move(mValues),
            std::move(children)
        };
    case FunctionDecl:
    case CXXMethodDecl:
    case CXXConstructorDecl:
    case CXXDestructorDecl:
    case CXXConversionDecl:
    case CXXDeductionGuideDecl:
        return Function{
            std::string(mTypeId),
            std::string(mMangled),
            std::string(mResultType),
            std::string(mCallingConvention),
            std::move(mParameters),
            std::move(mRequires),
            std::string(mTemplate),
            std::move(mTemplateParameters),
            std::move(mTemplateArguments),
            std::move(mOverrides),
            mBody,
            std::move(children)
        };
    case FieldDecl:
        return Field{std::string(mTypeId), mBitOffset, mBitWidth, mInitializer, std::move(children)};
    case VarDecl:
    case VarTemplateSpecializationDecl:
    case VarTemplatePartialSpecializationDecl:
        return Variable{
            std::string(mTypeId),
            std::string(mMangled),
            mInitializer,
            std::string(mTemplate),
            std::move(mRequires),
            std::move(mTemplateParameters),
            std::move(mTemplateArguments),
            std::move(children)
        };
    case TypedefDecl:
    case TypeAliasDecl:
        return Alias{std::string(mTypeId), std::string(mResultType), std::move(children)};
    case ClassTemplateDecl:
    case FunctionTemplateDecl:
    case VarTemplateDecl:
    case TypeAliasTemplateDecl:
    case BuiltinTemplateDecl:
    case ConceptDecl:
        return Template{std::move(mTemplateParameters), mRequires, mConstraint, std::move(children)};
    case MacroDefinition: {
        Macro macro;
        for (auto& parameter : mParameters) macro.mParameters.push_back(std::move(parameter.mName));
        macro.mBody = std::string(mValue);
        return macro;
    }
    default:
        return OtherDeclaration{std::string(mTypeId), std::string(mValue), std::move(children)};
    }
}
std::vector<Declaration> Collection::organize(std::deque<CollectedDeclaration> declarations, bool keepFirstRoot) {
    constexpr auto                            Invalid = std::numeric_limits<size_t>::max();
    phmap::flat_hash_map<uint64_t, size_t>    indices;
    phmap::flat_hash_map<std::string, size_t> contexts;
    indices.reserve(declarations.size());
    contexts.reserve(declarations.size());
    for (size_t index = 0; index < declarations.size(); ++index) {
        auto& value = declarations[index];
        if (value.mSyntax) indices.try_emplace(value.mSyntax, index);
        using enum DeclarationKind;
        switch (value.mKind) {
        case NamespaceDecl:
        case RecordDecl:
        case CXXRecordDecl:
        case ClassTemplateSpecializationDecl:
        case ClassTemplatePartialSpecializationDecl: {
            auto [found, inserted] = contexts.try_emplace(value.mId, index);
            if (!inserted && hasFlag(value.mFlags, DeclarationFlags::Definition)
                && !hasFlag(value.mFlags, DeclarationFlags::Implicit))
                found->second = index;
            break;
        }
        default:
            break;
        }
    }
    std::vector<size_t> parents(declarations.size(), Invalid);
    std::vector<size_t> childCounts(declarations.size());
    std::vector<size_t> roots;
    roots.reserve(declarations.size());
    for (size_t index = 0; index < declarations.size(); ++index) {
        auto& value = declarations[index];
        auto  owner = indices.find(value.mOwner);
        // Keep template patterns in their wrapper. Out-of-line members belong
        // to their semantic class even when written in a namespace scope.
        using enum DeclarationKind;
        auto   ownerKind       = owner != indices.end() ? declarations[owner->second].mKind : DeclarationKind{};
        bool   templatePattern = ownerKind == ClassTemplateDecl || ownerKind == FunctionTemplateDecl
                              || ownerKind == VarTemplateDecl || ownerKind == TypeAliasTemplateDecl;
        size_t parent          = Invalid;
        if (!(keepFirstRoot && index == 0) && !templatePattern && value.mParent != value.mLexicalParent) {
            if (auto context = contexts.find(value.mParent); context != contexts.end()) {
                parent = context->second;
            }
        }
        if (parent == Invalid) {
            if (owner == indices.end()) roots.push_back(index);
            else parent = owner->second;
        }
        parents[index] = parent;
        if (parent != Invalid) ++childCounts[parent];
    }

    // Keep all child indices in one contiguous block. The previous
    // vector<vector<size_t>> allocated one vector object per declaration and
    // fragmented the heap on large SDKs.
    std::vector<size_t> offsets(declarations.size() + 1);
    for (size_t index = 0; index < declarations.size(); ++index) {
        offsets[index + 1] = offsets[index] + childCounts[index];
        childCounts[index] = offsets[index + 1];
    }
    std::vector<size_t> childEntries(offsets.back());
    for (size_t index = declarations.size(); index-- > 0;) {
        auto parent = parents[index];
        if (parent != Invalid) childEntries[--childCounts[parent]] = index;
    }
    parents.clear();
    parents.shrink_to_fit();
    childCounts.clear();
    childCounts.shrink_to_fit();

    auto build = [&](auto&& self, std::span<size_t const> entries) -> std::vector<Declaration> {
        std::vector<Declaration> result;
        result.reserve(entries.size());
        for (auto index : entries) {
            auto&       value = declarations[index];
            Declaration declaration;
            declaration.mId            = std::string(value.mId);
            declaration.mCanonicalId   = std::string(value.mCanonicalId);
            declaration.mParent        = std::string(value.mParent);
            declaration.mLexicalParent = std::string(value.mLexicalParent);
            declaration.mName          = std::string(value.mName);
            declaration.mKind          = value.mKind;
            declaration.mSource        = std::string(value.mSource);
            declaration.mLine          = value.mLine;
            declaration.mColumn        = value.mColumn;
            declaration.mAccess        = value.mAccess;
            declaration.mFlags         = value.mFlags;
            declaration.mSyntax        = value.mSyntax;
            declaration.mAttributes    = std::move(value.mAttributes);
            auto children = std::span(childEntries).subspan(offsets[index], offsets[index + 1] - offsets[index]);
            declaration.mDefinition = value.intoDefinition(self(self, children));
            result.push_back(std::move(declaration));
        }
        return result;
    };
    return build(build, roots);
}
} // namespace lr::native_data
