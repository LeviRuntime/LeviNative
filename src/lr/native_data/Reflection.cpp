#include "lr/native_data/Archive.public.h"
#include "lr/native_data/Collection.h"
#include "lr/native_data/Reflection.public.h"
#include <clang/AST/ASTContext.h>
#include <clang/AST/Attr.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/DeclTemplate.h>
#include <clang/AST/ExprCXX.h>
#include <clang/AST/ExprConcepts.h>
#include <clang/AST/Mangle.h>
#include <clang/AST/RecordLayout.h>
#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/AST/VTableBuilder.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Basic/TargetInfo.h>
#include <clang/Frontend/ASTUnit.h>
#include <clang/Lex/HeaderSearch.h>
#include <clang/Lex/Lexer.h>
#include <clang/Lex/PreprocessingRecord.h>
#include <clang/Lex/Preprocessor.h>
#include <clang/UnifiedSymbolResolution/USRGeneration.h>
#include <filesystem>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/Support/raw_ostream.h>
#include <memory>

namespace lr::native_data {
class Collector : public clang::RecursiveASTVisitor<Collector> {
private:
    static std::string     pathText(llvm::StringRef name, clang::FileManager const& files);
    static Access          accessOf(clang::AccessSpecifier access);
    static DeclarationKind declarationKind(clang::Decl::Kind kind);
    static SyntaxKind      declarationSyntaxKind(clang::Decl::Kind kind);
    static SyntaxKind      statementKind(clang::Stmt::StmtClass kind);
    static TypeKind        typeKind(clang::Type::TypeClass kind);
    static TypeTraits      typeTraits(clang::QualType type, clang::ASTContext& context, bool complete);

    using Visitor = clang::RecursiveASTVisitor<Collector>;

    clang::ASTContext&                                   mContext;
    clang::SourceManager&                                mSources;
    clang::PrintingPolicy                                mPolicy;
    std::unique_ptr<clang::MangleContext>                mMangler;
    Collection&                                          mResult;
    SymbolCache*                                         mCache;
    llvm::StringSet<>                                    mImported;
    llvm::DenseMap<void const*, std::string_view>        mTypeIds;
    llvm::DenseMap<clang::Decl const*, std::string_view> mDeclIds;
    llvm::DenseMap<void const*, uint64_t>                mNodes;
    llvm::DenseSet<void const*>                          mVisited;
    std::vector<clang::Stmt*>                            mStatements;
    std::vector<uint64_t>                                mParents;
    std::vector<uint64_t>                                mOwners;
    llvm::DenseMap<uint64_t, size_t>                     mDeclarationIndices;

    llvm::DenseMap<clang::FileID, uint32_t> mSourceIndices;

    uint32_t sourceIndex(clang::SourceLocation location) {
        if (location.isInvalid()) return 0;
        auto id = mSources.getFileID(location);
        if (id.isInvalid()) return 0;
        auto [found, inserted] = mSourceIndices.try_emplace(id, 0);
        if (inserted) {
            if (auto file = mSources.getFileEntryRefForID(id)) {
                found->second = static_cast<uint32_t>(mResult.mSourcePaths.size());
                mResult.mSourcePaths.push_back(pathText(file->getName(), mSources.getFileManager()));
            }
        }
        return found->second;
    }

    std::string source(clang::SourceLocation location) {
        auto spelling = mSources.getSpellingLoc(location);
        return mResult.mSourcePaths[sourceIndex(spelling)];
    }

    std::string text(clang::SourceRange range) const {
        if (range.isInvalid()) return {};
        return clang::Lexer::getSourceText(
                   clang::CharSourceRange::getTokenRange(range),
                   mSources,
                   mContext.getLangOpts()
        )
            .str();
    }

    uint64_t syntax(clang::Stmt const* statement) {
        if (!statement) return 0;
        auto pointer           = const_cast<clang::Stmt*>(statement);
        auto [found, inserted] = mNodes.try_emplace(pointer, mResult.mSyntax.size() + 1);
        if (inserted) {
            addNode(found->second, statementKind(statement->getStmtClass()), statement->getSourceRange());
            mStatements.push_back(pointer);
        }
        return found->second;
    }

    // Named, non-overloadable declarations in external scopes have a stable
    // USR even if a preceding edit moves every source location and syntax ID.
    // Template arguments, anonymous entities and local linkage require Clang.
    std::string identityKey(clang::Decl const* declaration) {
        switch (declaration->getKind()) {
        case clang::Decl::Namespace:
        case clang::Decl::Record:
        case clang::Decl::CXXRecord:
        case clang::Decl::Enum:
        case clang::Decl::EnumConstant:
        case clang::Decl::Field:
        case clang::Decl::Typedef:
        case clang::Decl::TypeAlias:
            break;
        default:
            return {};
        }
        auto named = llvm::cast<clang::NamedDecl>(declaration);
        if (!named->getIdentifier() || named->isImplicit() || named->isTemplated() || named->hasAttrs()
            || named->getOwningModule() || named->isFromASTFile() || named->isInAnonymousNamespace())
            return {};
        auto        scope = named->getDeclContext();
        std::string parent;
        if (!scope->isTranslationUnit()) {
            auto owner = llvm::dyn_cast<clang::NamedDecl>(scope);
            if (!owner || !owner->getIdentifier() || !owner->isExternallyVisible() || owner->isTemplated()
                || !llvm::isa<clang::NamespaceDecl, clang::TagDecl>(owner))
                return {};
            parent = identity(owner);
            if (!parent.starts_with("c:@")) return {};
        }
        return std::string("usr|") + named->getDeclKindName() + '|' + parent + '|' + named->getNameAsString();
    }

    std::string identity(clang::Decl const* declaration) {
        if (!declaration || llvm::isa<clang::TranslationUnitDecl>(declaration)) return {};
        if (auto found = mDeclIds.find(declaration); found != mDeclIds.end()) return std::string(found->second);
        auto key    = mCache ? identityKey(declaration) : std::string{};
        auto result = key.empty() ? std::string{} : mCache->findSymbol(key);
        if (result.empty()) {
            llvm::SmallString<128> buffer;
            if (!clang::index::generateUSRForDecl(declaration, buffer)) result = std::string(buffer);
        }
        if (!key.empty() && result.starts_with("c:@")) mCache->recordSymbol(std::move(key), result);
        if (result == "c:") result.clear();
        if (result.empty()) {
            auto location = mSources.getSpellingLoc(declaration->getLocation());
            result = source(location) + ':' + std::to_string(location.isValid() ? mSources.getFileOffset(location) : 0)
                   + ':' + declaration->getDeclKindName();
        }
        // Clang can give distinct anonymous local records the same USR inside
        // a function template specialization. Qualify both the type and its
        // members, whose USRs embed that same ambiguous enclosing record.
        for (auto current = declaration; current;
             current      = llvm::dyn_cast_or_null<clang::Decl>(current->getDeclContext())) {
            auto tag = llvm::dyn_cast<clang::TagDecl>(current);
            if (!tag || tag->getIdentifier()) continue;
            auto location = mSources.getSpellingLoc(tag->getCanonicalDecl()->getLocation());
            if (location.isValid())
                result += "@anonymous:" + source(location) + ':' + std::to_string(mSources.getFileOffset(location));
        }
        mDeclIds.try_emplace(declaration, mResult.internText(result));
        return result;
    }

    bool canLayout(clang::QualType type) const {
        return !type.isNull() && !type->isDependentType() && !type->isIncompleteType() && !type->isFunctionType()
            && !type->isUndeducedType() && !type->isVariablyModifiedType() && !type->isSizelessType()
            && !type->isPlaceholderType();
    }

    TemplateArgument argument(clang::TemplateArgument const& value) {
        TemplateArgument         result;
        llvm::raw_string_ostream stream(result.mValue);
        value.print(mPolicy, stream, true);
        switch (value.getKind()) {
        case clang::TemplateArgument::Null:
            result.mKind = TemplateArgumentKind::Null;
            break;
        case clang::TemplateArgument::Type:
            result.mKind = TemplateArgumentKind::Type;
            result.mType = typeId(value.getAsType());
            break;
        case clang::TemplateArgument::Declaration:
            result.mKind        = TemplateArgumentKind::Declaration;
            result.mDeclaration = identity(value.getAsDecl());
            result.mType        = typeId(value.getParamTypeForDecl());
            break;
        case clang::TemplateArgument::NullPtr:
            result.mKind = TemplateArgumentKind::NullPtr;
            result.mType = typeId(value.getNullPtrType());
            break;
        case clang::TemplateArgument::Integral:
            result.mKind = TemplateArgumentKind::Integral;
            result.mType = typeId(value.getIntegralType());
            break;
        case clang::TemplateArgument::StructuralValue:
            result.mKind = TemplateArgumentKind::StructuralValue;
            result.mType = typeId(value.getStructuralValueType());
            break;
        case clang::TemplateArgument::Template:
        case clang::TemplateArgument::TemplateExpansion:
            result.mKind        = value.getKind() == clang::TemplateArgument::Template
                                    ? TemplateArgumentKind::Template
                                    : TemplateArgumentKind::TemplateExpansion;
            result.mDeclaration = identity(value.getAsTemplateOrTemplatePattern().getAsTemplateDecl());
            break;
        case clang::TemplateArgument::Expression:
            result.mKind       = TemplateArgumentKind::Expression;
            result.mExpression = syntax(value.getAsExpr());
            result.mType       = typeId(value.getAsExpr()->getType());
            break;
        case clang::TemplateArgument::Pack:
            result.mKind = TemplateArgumentKind::Pack;
            for (auto& element : value.pack_elements()) result.mElements.push_back(argument(element));
            break;
        }
        return result;
    }

    std::string typeId(clang::QualType type) {
        if (type.isNull()) return {};
        auto key = type.getAsOpaquePtr();
        if (auto found = mTypeIds.find(key); found != mTypeIds.end()) return std::string(found->second);
        Type value;
        value.mKind          = typeKind(type->getTypeClass());
        value.mCanonicalKind = typeKind(type.getCanonicalType()->getTypeClass());
        value.mSpelling      = type.getAsString(mPolicy);
        value.mCanonical     = type.getCanonicalType().getAsString(mPolicy);
        if (auto alias = llvm::dyn_cast<clang::TypedefType>(type.getTypePtr())) {
            // QualTypeNames rewrites arbitrary type nodes and cannot represent
            // every dependent Clang type. Qualify the alias declaration only,
            // keeping expression printing output of enclosing specializations.
            llvm::raw_string_ostream stream(value.mSpelling);
            value.mSpelling.clear();
            auto qualifiers = type.getLocalQualifiers().getAsString(mPolicy);
            if (!qualifiers.empty()) stream << qualifiers << ' ';
            alias->getDecl()->printQualifiedName(stream, mPolicy);
        }
        llvm::SmallString<128> usr;
        clang::index::generateUSRForType(type, mContext, usr);
        // USRs describe semantic identity and erase some type sugar. Node IDs
        // are local to this traversal and must also distinguish wrappers and
        // separate source occurrences with identical printed names.
        auto index     = mResult.mTypes.size();
        auto signature = std::string(usr) + '\n' + std::to_string(static_cast<uint16_t>(value.mKind)) + '\n'
                       + value.mSpelling + '\n' + std::to_string(index);
        value.mId      = Archive::fingerprint(std::as_bytes(std::span(signature)));
        mTypeIds.try_emplace(key, mResult.internText(value.mId));
        mResult.mTypes.emplace_back();
        if (type.isConstQualified()) value.mQualifiers |= TypeQualifiers::Const;
        if (type.isVolatileQualified()) value.mQualifiers |= TypeQualifiers::Volatile;
        if (type.isRestrictQualified()) value.mQualifiers |= TypeQualifiers::Restrict;
        if (type.getQualifiers().hasUnaligned()) value.mQualifiers |= TypeQualifiers::Unaligned;
        value.mAddressSpace = static_cast<uint32_t>(type.getAddressSpace());
        value.mDependent    = type->isDependentType();
        auto complete       = canLayout(type);
        value.mTraits       = typeTraits(type, mContext, complete);
        if (complete) {
            value.mSize  = mContext.getTypeSizeInChars(type).getQuantity();
            value.mAlign = mContext.getTypeAlignInChars(type).getQuantity();
        }
        if (auto tag = type->getAsTagDecl()) value.mDeclaration = identity(tag);
        auto member = [&](clang::NestedNameSpecifier qualifier, clang::IdentifierInfo const* identifier) {
            if (!identifier || qualifier.getKind() != clang::NestedNameSpecifier::Kind::Type) return;
            value.mQualifierType   = typeId(clang::QualType(qualifier.getAsType(), 0));
            value.mDependentMember = identifier->getName().str();
        };
        if (auto name = llvm::dyn_cast<clang::DependentNameType>(type.getTypePtr()))
            member(name->getQualifier(), name->getIdentifier());
        if (auto pack = llvm::dyn_cast<clang::PackExpansionType>(type.getTypePtr()))
            value.mElement = typeId(pack->getPattern());
        if (auto alias = llvm::dyn_cast<clang::TypedefType>(type.getTypePtr())) {
            value.mDeclaration = identity(alias->getDecl());
            value.mElement     = typeId(alias->getDecl()->getUnderlyingType());
        } else if (auto automatic = llvm::dyn_cast<clang::AutoType>(type.getTypePtr())) {
            value.mElement = typeId(automatic->getDeducedType());
        } else if (auto substituted = llvm::dyn_cast<clang::SubstTemplateTypeParmType>(type.getTypePtr())) {
            value.mElement = typeId(substituted->getReplacementType());
        } else if (type->isPointerType() || type->isReferenceType() || type->isBlockPointerType()) {
            value.mElement = typeId(type->getPointeeType());
        } else if (auto member = type->getAs<clang::MemberPointerType>()) {
            value.mElement     = typeId(member->getPointeeType());
            value.mDeclaration = identity(member->getMostRecentCXXRecordDecl());
        } else if (auto array = mContext.getAsArrayType(type)) {
            value.mElement = typeId(array->getElementType());
            if (auto constant = llvm::dyn_cast<clang::ConstantArrayType>(array))
                value.mCount = int64_t(constant->getSize().getLimitedValue(INT64_MAX));
            else if (auto dependent = llvm::dyn_cast<clang::DependentSizedArrayType>(array))
                value.mExtentExpression = syntax(dependent->getSizeExpr());
        } else if (auto function = type->getAs<clang::FunctionType>()) {
            value.mResult            = typeId(function->getReturnType());
            value.mCallingConvention = clang::FunctionType::getNameForCallConv(function->getCallConv()).str();
            if (auto prototype = llvm::dyn_cast<clang::FunctionProtoType>(function)) {
                value.mVariadic = prototype->isVariadic();
                for (auto parameter : prototype->param_types()) value.mParameters.push_back(typeId(parameter));
            }
        } else if (auto attributed = llvm::dyn_cast<clang::AttributedType>(type.getTypePtr())) {
            value.mElement = typeId(attributed->getModifiedType());
        }
        if (auto specialization = type->getAs<clang::TemplateSpecializationType>()) {
            value.mDeclaration = identity(specialization->getTemplateName().getAsTemplateDecl());
            if (auto dependent = specialization->getTemplateName().getAsDependentTemplateName())
                member(dependent->getQualifier(), dependent->getName().getIdentifier());
            for (auto& item : specialization->template_arguments()) value.mArguments.push_back(argument(item));
        } else if (auto record = type->getAsCXXRecordDecl()) {
            if (auto specialization = llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(record))
                for (auto& item : specialization->getTemplateArgs().asArray())
                    value.mArguments.push_back(argument(item));
        }
        auto id               = value.mId;
        mResult.mTypes[index] = std::move(value);
        return id;
    }

    std::optional<PointerLayout> pointerLayout(clang::CXXRecordDecl const& record) {
        clang::QualType pointee;
        bool            conversion{};
        for (auto method : record.methods()) {
            if (method->isDeleted() || method->isInvalidDecl() || method->isTemplated()) continue;
            if (auto cast = llvm::dyn_cast<clang::CXXConversionDecl>(method))
                conversion |= cast->getConversionType()->isBooleanType();
            if (method->getOverloadedOperator() != clang::OO_Arrow || method->getNumParams()
                || !method->getReturnType()->isPointerType())
                continue;
            auto candidate = method->getReturnType()->getPointeeType().getCanonicalType().getUnqualifiedType();
            if (candidate->getAsCXXRecordDecl() == &record || candidate->isDependentType()) continue;
            if (!pointee.isNull() && !mContext.hasSameType(candidate, pointee)) return {};
            pointee = candidate;
        }
        if (pointee.isNull()) return {};
        PointerLayout result{typeId(pointee), -1, conversion};
        unsigned      matches{};
        bool          uncertain{};
        auto          visit = [&](auto&& self, clang::CXXRecordDecl const& current, int64_t offset) -> void {
            if (matches > 1 || uncertain) return;
            if (current.isUnion() || current.isInvalidDecl()) {
                uncertain = true;
                return;
            }
            auto& layout = mContext.getASTRecordLayout(&current);
            for (auto field : current.fields()) {
                if (field->isBitField()) continue;
                auto type = field->getType().getCanonicalType();
                auto location =
                    offset + int64_t(layout.getFieldOffset(field->getFieldIndex()) / mContext.getCharWidth());
                if (type->isPointerType() && mContext.hasSameUnqualifiedType(type->getPointeeType(), pointee)) {
                    if (++matches > 1) return;
                    result.mOffset = location;
                } else if (auto nested = type->getAsCXXRecordDecl(); nested && nested->getDefinition()) {
                    // A member has its own complete-object virtual base layout.
                    // It is not described by the outermost record's vbases().
                    if (nested->getDefinition()->getNumVBases()) uncertain = true;
                    else self(self, *nested->getDefinition(), location);
                }
            }
            for (auto& base : current.bases()) {
                if (base.isVirtual()) continue;
                auto parent = base.getType()->getAsCXXRecordDecl();
                if (parent && parent->getDefinition())
                    self(self, *parent->getDefinition(), offset + layout.getBaseClassOffset(parent).getQuantity());
            }
        };
        visit(visit, record, 0);
        auto& layout = mContext.getASTRecordLayout(&record);
        for (auto& base : record.vbases()) {
            auto parent = base.getType()->getAsCXXRecordDecl();
            if (parent && parent->getDefinition())
                visit(visit, *parent->getDefinition(), layout.getVBaseClassOffset(parent).getQuantity());
        }
        if (uncertain || matches != 1) result.mOffset = -1;
        return result;
    }

    TemplateParameter templateParameter(clang::NamedDecl const* declaration) {
        TemplateParameter value;
        value.mId   = identity(declaration);
        value.mName = declaration->getNameAsString();
        if (auto parameter = llvm::dyn_cast<clang::TemplateTypeParmDecl>(declaration)) {
            value.mKind  = TemplateParameterKind::Type;
            value.mDepth = parameter->getDepth();
            value.mIndex = parameter->getIndex();
            value.mPack  = parameter->isParameterPack();
            if (parameter->hasDefaultArgument())
                value.mDefault = argument(parameter->getDefaultArgument().getArgument());
        } else if (auto parameter = llvm::dyn_cast<clang::NonTypeTemplateParmDecl>(declaration)) {
            value.mKind  = TemplateParameterKind::Value;
            value.mType  = typeId(parameter->getType());
            value.mDepth = parameter->getDepth();
            value.mIndex = parameter->getIndex();
            value.mPack  = parameter->isParameterPack();
            if (parameter->hasDefaultArgument())
                value.mDefault = argument(parameter->getDefaultArgument().getArgument());
        } else if (auto parameter = llvm::dyn_cast<clang::TemplateTemplateParmDecl>(declaration)) {
            value.mKind  = TemplateParameterKind::Template;
            value.mDepth = parameter->getDepth();
            value.mIndex = parameter->getIndex();
            value.mPack  = parameter->isParameterPack();
            if (parameter->hasDefaultArgument())
                value.mDefault = argument(parameter->getDefaultArgument().getArgument());
            for (auto nested : *parameter->getTemplateParameters())
                value.mParameters.push_back(templateParameter(nested));
        }
        return value;
    }

    void addNode(uint64_t id, SyntaxKind kind, clang::SourceRange range) {
        CollectedSyntaxNode value;
        value.mId          = id;
        value.mKind        = std::move(kind);
        auto  begin        = mSources.getSpellingLoc(range.getBegin());
        auto  end          = mSources.getSpellingLoc(range.getEnd());
        auto& location     = mResult.mSyntaxLocations.emplace_back();
        location.mSpelling = sourceIndex(begin);
        if (begin.isValid() && end.isValid() && mSources.getFileID(begin) == mSources.getFileID(end)) {
            value.mBegin = mSources.getFileOffset(begin);
            value.mEnd =
                mSources.getFileOffset(end) + clang::Lexer::MeasureTokenLength(end, mSources, mContext.getLangOpts());
        }
        if (!location.mSpelling && !mParents.empty())
            location.mSpelling = mResult.mSyntaxLocations[mParents.back()].mSpelling;
        if (range.isValid()) {
            auto expansion      = mSources.getExpansionRange(range);
            auto first          = expansion.getBegin();
            auto last           = expansion.getEnd();
            location.mExpansion = sourceIndex(first);
            if (first.isValid() && last.isValid() && mSources.getFileID(first) == mSources.getFileID(last)) {
                value.mExpansionBegin = mSources.getFileOffset(first);
                value.mExpansionEnd   = mSources.getFileOffset(last);
                if (expansion.isTokenRange())
                    value.mExpansionEnd += clang::Lexer::MeasureTokenLength(last, mSources, mContext.getLangOpts());
            }
        }
        if (!location.mExpansion && !mParents.empty())
            location.mExpansion = mResult.mSyntaxLocations[mParents.back()].mExpansion;
        mResult.mSyntax.push_back(std::move(value));
    }

    uint64_t enter(void const* pointer, SyntaxKind kind, clang::SourceRange range) {
        auto [found, inserted] = mNodes.try_emplace(pointer, mResult.mSyntax.size() + 1);
        auto id                = found->second;
        if (inserted) addNode(id, kind, range);
        if (!mParents.empty()) mResult.mSyntax[mParents.back() - 1].mChildren.push_back(id);
        if (!mVisited.insert(pointer).second) return 0;
        mParents.push_back(id);
        return id;
    }

    void edge(uint64_t id, SyntaxRole role, clang::Stmt const* child, uint32_t index = 0) {
        auto target = syntax(child);
        if (target) mResult.mSyntax[id - 1].mEdges.push_back({role, target, index});
    }

    void describe(clang::Stmt* statement, uint64_t id) {
        using enum SyntaxRole;
        if (auto expression = llvm::dyn_cast<clang::Expr>(statement)) {
            mResult.mSyntax[id - 1].mValueCategory = expression->isLValue() ? ValueCategory::Lvalue
                                                   : expression->isXValue() ? ValueCategory::Xvalue
                                                                            : ValueCategory::Prvalue;
            mResult.mSyntax[id - 1].mDependent     = expression->isTypeDependent() || expression->isValueDependent();
        }
        if (auto literal = llvm::dyn_cast<clang::IntegerLiteral>(statement)) {
            llvm::SmallString<64> number;
            literal->getValue().toString(number, 10, literal->getType()->isSignedIntegerType());
            mResult.mSyntax[id - 1].mValue = mResult.internText(std::string(number));
        } else if (auto literal = llvm::dyn_cast<clang::FloatingLiteral>(statement)) {
            llvm::SmallString<64> number;
            literal->getValue().toString(number);
            mResult.mSyntax[id - 1].mValue = mResult.internText(std::string(number));
        } else if (auto literal = llvm::dyn_cast<clang::StringLiteral>(statement)) {
            // Preserve code units, including embedded NUL and wide encodings.
            std::string value;
            for (unsigned index = 0; index < literal->getLength(); ++index) {
                if (index) value += ',';
                value += std::to_string(literal->getCodeUnit(index));
            }
            mResult.mSyntax[id - 1].mValue = mResult.internText(value);
        } else if (auto literal = llvm::dyn_cast<clang::CharacterLiteral>(statement)) {
            mResult.mSyntax[id - 1].mValue = mResult.internText(std::to_string(literal->getValue()));
        } else if (auto literal = llvm::dyn_cast<clang::CXXBoolLiteralExpr>(statement)) {
            mResult.mSyntax[id - 1].mValue = mResult.internText(literal->getValue() ? "true" : "false");
        }
        if (auto operation = llvm::dyn_cast<clang::BinaryOperator>(statement)) {
            mResult.mSyntax[id - 1].mOperator = mResult.internText(operation->getOpcodeStr().str());
            edge(id, Left, operation->getLHS());
            edge(id, Right, operation->getRHS());
        } else if (auto operation = llvm::dyn_cast<clang::UnaryOperator>(statement)) {
            mResult.mSyntax[id - 1].mOperator =
                mResult.internText(clang::UnaryOperator::getOpcodeStr(operation->getOpcode()).str());
            mResult.mSyntax[id - 1].mPostfix = operation->isPostfix();
            edge(id, Operand, operation->getSubExpr());
        }
        if (auto cast = llvm::dyn_cast<clang::CastExpr>(statement)) {
            mResult.mSyntax[id - 1].mCast = mResult.internText(cast->getCastKindName());
            edge(id, Operand, cast->getSubExpr());
        }
        if (auto call = llvm::dyn_cast<clang::CallExpr>(statement)) {
            edge(id, Callee, call->getCallee());
            for (unsigned index = 0; index < call->getNumArgs(); ++index)
                edge(id, Argument, call->getArg(index), index);
        }
        if (auto call = llvm::dyn_cast<clang::CXXConstructExpr>(statement)) {
            mResult.mSyntax[id - 1].mReference = mResult.internText(identity(call->getConstructor()));
            for (unsigned index = 0; index < call->getNumArgs(); ++index)
                edge(id, Argument, call->getArg(index), index);
        }
        if (auto member = llvm::dyn_cast<clang::MemberExpr>(statement)) {
            mResult.mSyntax[id - 1].mName     = mResult.internText(member->getMemberDecl()->getNameAsString());
            mResult.mSyntax[id - 1].mOperator = mResult.internText(member->isArrow() ? "->" : ".");
            edge(id, Base, member->getBase());
        }
        if (auto member = llvm::dyn_cast<clang::CXXDependentScopeMemberExpr>(statement)) {
            mResult.mSyntax[id - 1].mName     = mResult.internText(member->getMember().getAsString());
            mResult.mSyntax[id - 1].mOperator = mResult.internText(member->isArrow() ? "->" : ".");
            if (!member->isImplicitAccess()) edge(id, Base, member->getBase());
        }
        if (auto reference = llvm::dyn_cast<clang::DeclRefExpr>(statement))
            mResult.mSyntax[id - 1].mName = mResult.internText(reference->getDecl()->getNameAsString());
        if (auto subscript = llvm::dyn_cast<clang::ArraySubscriptExpr>(statement)) {
            edge(id, Base, subscript->getBase());
            edge(id, Index, subscript->getIdx());
        }
        if (auto conditional = llvm::dyn_cast<clang::ConditionalOperator>(statement)) {
            edge(id, Condition, conditional->getCond());
            edge(id, Then, conditional->getTrueExpr());
            edge(id, Else, conditional->getFalseExpr());
        }
        if (auto branch = llvm::dyn_cast<clang::IfStmt>(statement)) {
            edge(id, Init, branch->getInit());
            edge(id, Condition, branch->getCond());
            edge(id, Then, branch->getThen());
            edge(id, Else, branch->getElse());
        }
        if (auto loop = llvm::dyn_cast<clang::ForStmt>(statement)) {
            edge(id, Init, loop->getInit());
            edge(id, Condition, loop->getCond());
            edge(id, Increment, loop->getInc());
            edge(id, Body, loop->getBody());
        }
        if (auto loop = llvm::dyn_cast<clang::WhileStmt>(statement)) {
            edge(id, Condition, loop->getCond());
            edge(id, Body, loop->getBody());
        }
        if (auto loop = llvm::dyn_cast<clang::DoStmt>(statement)) {
            edge(id, Body, loop->getBody());
            edge(id, Condition, loop->getCond());
        }
        if (auto result = llvm::dyn_cast<clang::ReturnStmt>(statement)) edge(id, Result, result->getRetValue());
        if (auto lambda = llvm::dyn_cast<clang::LambdaExpr>(statement)) edge(id, Body, lambda->getBody());
        if (auto requirement = llvm::dyn_cast<clang::RequiresExpr>(statement)) {
            if (!requirement->isValueDependent()) mResult.mSyntax[id - 1].mSatisfied = requirement->isSatisfied();
        }
        if (auto specialization = llvm::dyn_cast<clang::ConceptSpecializationExpr>(statement)) {
            mResult.mSyntax[id - 1].mReference = mResult.internText(identity(specialization->getNamedConcept()));
            if (!specialization->isValueDependent()) mResult.mSyntax[id - 1].mSatisfied = specialization->isSatisfied();
        }
    }

    void requirementInfo(uint64_t id, clang::concepts::Requirement const* requirement) {
        auto& node      = mResult.mSyntax[id - 1];
        node.mDependent = requirement->isDependent();
        if (!requirement->isDependent()) node.mSatisfied = requirement->isSatisfied();
    }

    void vtable(CollectedDeclaration& value, clang::CXXRecordDecl const* record) {
        if (!record->isDynamicClass()) return;
        auto context = mContext.getVTableContext();
        auto append  = [&](clang::VTableLayout const& layout, int64_t offset) {
            auto components = layout.vtable_components();
            for (size_t index = 0; index < components.size(); ++index) {
                auto& component = components[index];
                if (!component.isFunctionPointerKind()) continue;
                VirtualSlot slot;
                auto        method = component.getKind() == clang::VTableComponent::CK_UnusedFunctionPointer
                                       ? component.getUnusedFunctionDecl()
                                       : component.getFunctionDecl();
                slot.mDeclaration  = identity(method);
                switch (component.getKind()) {
                case clang::VTableComponent::CK_FunctionPointer:
                    slot.mKind = VirtualSlotKind::Function;
                    break;
                case clang::VTableComponent::CK_CompleteDtorPointer:
                    slot.mKind = VirtualSlotKind::CompleteDestructor;
                    break;
                case clang::VTableComponent::CK_DeletingDtorPointer:
                    slot.mKind = VirtualSlotKind::DeletingDestructor;
                    break;
                case clang::VTableComponent::CK_UnusedFunctionPointer:
                    slot.mKind = VirtualSlotKind::UnusedFunction;
                    break;
                default:
                    llvm_unreachable("Invalid function slot");
                }
                slot.mIndex       = index;
                slot.mTableOffset = offset;
                for (auto& [thunkIndex, thunk] : layout.vtable_thunks()) {
                    if (thunkIndex != index) continue;
                    slot.mThisAdjustment   = thunk.This.NonVirtual;
                    slot.mReturnAdjustment = thunk.Return.NonVirtual;
                    if (context->isMicrosoft()) {
                        slot.mThisVtordispOffset = thunk.This.Virtual.Microsoft.VtordispOffset;
                        slot.mThisVbptrOffset    = thunk.This.Virtual.Microsoft.VBPtrOffset;
                        slot.mThisVbOffsetOffset = thunk.This.Virtual.Microsoft.VBOffsetOffset;
                        slot.mReturnVbptrOffset  = thunk.Return.Virtual.Microsoft.VBPtrOffset;
                        slot.mReturnVbIndex      = thunk.Return.Virtual.Microsoft.VBIndex;
                    } else {
                        slot.mThisVirtualOffset   = thunk.This.Virtual.Itanium.VCallOffsetOffset;
                        slot.mReturnVirtualOffset = thunk.Return.Virtual.Itanium.VBaseOffsetOffset;
                    }
                }
                value.mVirtualSlots.push_back(std::move(slot));
            }
        };
        if (context->isMicrosoft()) {
            auto microsoft = static_cast<clang::MicrosoftVTableContext*>(context);
            for (auto& pointer : microsoft->getVFPtrOffsets(record))
                append(
                    microsoft->getVFTableLayout(record, pointer->FullOffsetInMDC),
                    pointer->FullOffsetInMDC.getQuantity()
                );
        } else {
            append(static_cast<clang::ItaniumVTableContext*>(context)->getVTableLayout(record), 0);
        }
    }

    // Only cache external, ordinary functions whose ABI is fully described by
    // their namespace and builtin prototype. USRs alone omit the result type.
    std::string symbolKey(clang::NamedDecl const* named, CollectedDeclaration const& value) const {
        auto function = llvm::dyn_cast<clang::FunctionDecl>(named);
        if (!function || !function->getIdentifier() || !function->isExternallyVisible() || function->isExternC()
            || function->getTemplatedKind() != clang::FunctionDecl::TK_NonTemplate || function->getOwningModule()
            || function->hasAttrs() || function->isImplicit() || !function->getDeclContext()->isFileContext())
            return {};
        for (auto context = function->getDeclContext(); !context->isTranslationUnit(); context = context->getParent()) {
            auto scope = llvm::dyn_cast<clang::NamespaceDecl>(context);
            if (!scope || scope->hasAttrs() || !scope->getIdentifier()) return {};
        }
        auto prototype = function->getType()->getAs<clang::FunctionProtoType>();
        if (!prototype || !prototype->getReturnType()->isBuiltinType()) return {};
        for (auto parameter : function->parameters())
            if (parameter->hasAttrs() || !parameter->getType()->isBuiltinType()) return {};
        return "link|" + mContext.getTargetInfo().getTriple().str() + '|' + std::string(value.mId) + '|'
             + std::string(value.mCallingConvention) + '|'
             + function->getType().getCanonicalType().getAsString(mPolicy);
    }

    void function(CollectedDeclaration& value, clang::FunctionDecl const* declaration) {
        auto type         = declaration->getType()->getAs<clang::FunctionType>();
        value.mResultType = mResult.internText(typeId(declaration->getReturnType()));
        value.mCallingConvention =
            mResult.internText(clang::FunctionType::getNameForCallConv(type->getCallConv()).str());
        if (declaration->isThisDeclarationADefinition()) value.mFlags |= DeclarationFlags::Definition;
        if (declaration->getStorageClass() == clang::SC_Static) value.mFlags |= DeclarationFlags::Static;
        if (declaration->isInlineSpecified() || declaration->isInlined()) value.mFlags |= DeclarationFlags::Inline;
        if (declaration->isDeleted()) value.mFlags |= DeclarationFlags::Deleted;
        if (declaration->isDefaulted()) value.mFlags |= DeclarationFlags::Defaulted;
        if (declaration->isConstexpr()) value.mFlags |= DeclarationFlags::Constexpr;
        if (declaration->isConsteval()) value.mFlags |= DeclarationFlags::Consteval;
        if (declaration->isVariadic()) value.mFlags |= DeclarationFlags::Variadic;
        if (auto prototype = llvm::dyn_cast<clang::FunctionProtoType>(type))
            if (!clang::isUnresolvedExceptionSpec(prototype->getExceptionSpecType()) && prototype->isNothrow())
                value.mFlags |= DeclarationFlags::Noexcept;
        value.mRequires = syntax(declaration->getTrailingRequiresClause().ConstraintExpr);
        if (declaration->doesThisDeclarationHaveABody()) value.mBody = syntax(declaration->getBody());
        for (auto parameter : declaration->parameters()) {
            value.mParameters.push_back(
                {identity(parameter),
                 parameter->getNameAsString(),
                 typeId(parameter->getType()),
                 parameter->hasDefaultArg() && !parameter->hasUninstantiatedDefaultArg()
                     ? syntax(parameter->getDefaultArg())
                     : 0,
                 parameter->isParameterPack()}
            );
        }
        if (auto method = llvm::dyn_cast<clang::CXXMethodDecl>(declaration)) {
            if (method->isStatic()) value.mFlags |= DeclarationFlags::Static;
            if (method->isConst()) value.mFlags |= DeclarationFlags::Const;
            if (method->isVolatile()) value.mFlags |= DeclarationFlags::Volatile;
            if (method->isVirtual()) value.mFlags |= DeclarationFlags::Virtual;
            if (method->isPureVirtual()) value.mFlags |= DeclarationFlags::Pure;
            if (method->getRefQualifier() == clang::RQ_LValue) value.mFlags |= DeclarationFlags::LvalueRef;
            if (method->getRefQualifier() == clang::RQ_RValue) value.mFlags |= DeclarationFlags::RvalueRef;
            for (auto overridden : method->overridden_methods()) value.mOverrides.push_back(identity(overridden));
        }
        if (auto specialization = declaration->getTemplateSpecializationInfo()) {
            value.mTemplate = mResult.internText(identity(specialization->getTemplate()));
            for (auto& item : specialization->TemplateArguments->asArray())
                value.mTemplateArguments.push_back(argument(item));
        }
    }

public:
    static Metadata collectRequested(clang::Decl& root);

    Collector(
        clang::ASTContext&              context,
        Collection&                     result,
        std::vector<std::string> const& imported,
        SymbolCache*                    cache
    )
    : mContext(context),
      mSources(context.getSourceManager()),
      mPolicy(context.getPrintingPolicy()),
      mMangler(context.createMangleContext()),
      mResult(result),
      mCache(cache) {
        // Qualifying expressions inside template arguments can recursively print
        // their enclosing specialization (for example dependent array bounds).
        // Semantic identity comes from declaration/type IDs, not display text.
        mPolicy.FullyQualifiedName = false;
        for (auto& file : imported) mImported.insert(file);
    }

    bool shouldVisitTemplateInstantiations() const { return true; }
    bool shouldVisitImplicitCode() const { return true; }

    bool TraverseDecl(clang::Decl* declaration) {
        if (!declaration) return true;
        // Native dependency declarations already have an owning package. External
        // PCH/module declarations still need indexing, including unused APIs.
        if (declaration->isFromASTFile()
            && mImported.contains(source(mSources.getExpansionLoc(declaration->getLocation()))))
            return true;
        auto id = enter(declaration, declarationSyntaxKind(declaration->getKind()), declaration->getSourceRange());
        if (!id) return true;
        mResult.mSyntax[id - 1].mDeclaration = mResult.internText(identity(declaration));
        mOwners.push_back(id);
        auto result = Visitor::TraverseDecl(declaration);
        mOwners.pop_back();
        if (auto enumeration = llvm::dyn_cast<clang::EnumDecl>(declaration);
            enumeration && enumeration->isCompleteDefinition()) {
            auto found = mDeclarationIndices.find(id);
            if (found != mDeclarationIndices.end()) {
                auto&  values = mResult.mDeclarations[found->second].mValues;
                size_t index{};
                for (auto constant : enumeration->enumerators()) values[index++].mSyntax = mNodes.lookup(constant);
            }
        }
        mParents.pop_back();
        return result;
    }

    bool dataTraverseStmtPre(clang::Stmt* statement) {
        auto id = enter(statement, statementKind(statement->getStmtClass()), statement->getSourceRange());
        if (!id) return false;
        if (auto expr = llvm::dyn_cast<clang::Expr>(statement))
            mResult.mSyntax[id - 1].mType = mResult.internText(typeId(expr->getType()));
        describe(statement, id);
        if (auto reference = llvm::dyn_cast<clang::DeclRefExpr>(statement))
            mResult.mSyntax[id - 1].mReference = mResult.internText(identity(reference->getDecl()));
        if (auto member = llvm::dyn_cast<clang::MemberExpr>(statement))
            mResult.mSyntax[id - 1].mReference = mResult.internText(identity(member->getMemberDecl()));
        return true;
    }

    bool dataTraverseStmtPost(clang::Stmt*) {
        mParents.pop_back();
        return true;
    }

    bool TraverseConceptTypeRequirement(clang::concepts::TypeRequirement* requirement) {
        auto failed = requirement->isSubstitutionFailure();
        auto range  = failed ? clang::SourceRange{} : requirement->getType()->getTypeLoc().getSourceRange();
        auto id     = enter(requirement, SyntaxKind::TypeRequirement, range);
        if (!id) return true;
        requirementInfo(id, requirement);
        mResult.mSyntax[id - 1].mSubstitutionFailure = failed;
        if (!failed) mResult.mSyntax[id - 1].mType = mResult.internText(typeId(requirement->getType()->getType()));
        auto result = Visitor::TraverseConceptTypeRequirement(requirement);
        mParents.pop_back();
        return result;
    }

    bool TraverseConceptExprRequirement(clang::concepts::ExprRequirement* requirement) {
        auto failed = requirement->isExprSubstitutionFailure();
        auto range  = failed ? clang::SourceRange{} : requirement->getExpr()->getSourceRange();
        auto id     = enter(
            requirement,
            requirement->isSimple() ? SyntaxKind::SimpleRequirement : SyntaxKind::CompoundRequirement,
            range
        );
        if (!id) return true;
        requirementInfo(id, requirement);
        mResult.mSyntax[id - 1].mSubstitutionFailure = failed;
        mResult.mSyntax[id - 1].mNoexcept            = requirement->hasNoexceptRequirement();
        if (!failed) edge(id, SyntaxRole::Operand, requirement->getExpr());
        auto& returnType = requirement->getReturnTypeRequirement();
        if (returnType.isTypeConstraint())
            edge(
                id,
                SyntaxRole::ReturnTypeConstraint,
                returnType.getTypeConstraint()->getImmediatelyDeclaredConstraint()
            );
        if (returnType.isSubstitutionFailure()) mResult.mSyntax[id - 1].mSubstitutionFailure = true;
        auto result = Visitor::TraverseConceptExprRequirement(requirement);
        mParents.pop_back();
        return result;
    }

    bool TraverseConceptNestedRequirement(clang::concepts::NestedRequirement* requirement) {
        auto failed = requirement->hasInvalidConstraint();
        auto range  = failed ? clang::SourceRange{} : requirement->getConstraintExpr()->getSourceRange();
        auto id     = enter(requirement, SyntaxKind::NestedRequirement, range);
        if (!id) return true;
        requirementInfo(id, requirement);
        mResult.mSyntax[id - 1].mSubstitutionFailure = failed;
        if (!failed) edge(id, SyntaxRole::Constraint, requirement->getConstraintExpr());
        auto result = Visitor::TraverseConceptNestedRequirement(requirement);
        mParents.pop_back();
        return result;
    }

    void finish() {
        // Some expressions (for example type template arguments) are referenced
        // by semantic types but are not reached by the lexical declaration walk.
        for (size_t index = 0; index < mStatements.size(); ++index)
            if (!mVisited.contains(mStatements[index])) TraverseStmt(mStatements[index]);
        for (auto& [pointer, id] : mNodes) {
            auto& node = mResult.mSyntax[id - 1];
            if (node.mKind != SyntaxKind::RequiresExpr) continue;
            auto     requirement = static_cast<clang::RequiresExpr const*>(pointer);
            uint32_t index{};
            for (auto parameter : requirement->getLocalParameters())
                mResult.mSyntax[id - 1].mEdges.push_back({SyntaxRole::Parameter, mNodes.lookup(parameter), index++});
            index = 0;
            for (auto item : requirement->getRequirements())
                mResult.mSyntax[id - 1].mEdges.push_back({SyntaxRole::Requirement, mNodes.lookup(item), index++});
        }
    }

    bool TraverseType(clang::QualType type, bool traverseQualifier = true) {
        typeId(type);
        return Visitor::TraverseType(type, traverseQualifier);
    }

    bool VisitDecl(clang::Decl* declaration) {
        // These declarations are embedded in their owning definition.
        if (llvm::isa<
                clang::EnumConstantDecl,
                clang::ParmVarDecl,
                clang::TemplateTypeParmDecl,
                clang::NonTypeTemplateParmDecl,
                clang::TemplateTemplateParmDecl>(declaration))
            return true;
        auto location = mSources.getExpansionLoc(declaration->getLocation());
        auto file     = source(location);
        if (file.empty() || mImported.contains(file)) return true;
        CollectedDeclaration value;
        for (auto owner = mOwners.rbegin() + 1; owner != mOwners.rend(); ++owner) {
            if (!mDeclarationIndices.contains(*owner)) continue;
            value.mOwner = *owner;
            break;
        }
        value.mId          = mResult.internText(identity(declaration));
        value.mCanonicalId = mResult.internText(identity(declaration->getCanonicalDecl()));
        value.mParent      = mResult.internText(identity(llvm::dyn_cast<clang::Decl>(declaration->getDeclContext())));
        value.mLexicalParent =
            mResult.internText(identity(llvm::dyn_cast<clang::Decl>(declaration->getLexicalDeclContext())));
        value.mSource = mResult.internText(std::move(file));
        value.mLine   = mSources.getSpellingLineNumber(location);
        value.mColumn = mSources.getSpellingColumnNumber(location);
        value.mKind   = declarationKind(declaration->getKind());
        value.mAccess = accessOf(declaration->getAccess());
        value.mSyntax = mNodes.lookup(declaration);
        if (declaration->isImplicit()) value.mFlags |= DeclarationFlags::Implicit;
        if (declaration->isTemplated()) value.mFlags |= DeclarationFlags::Dependent;
        if (declaration->hasAttr<clang::DLLExportAttr>()) value.mFlags |= DeclarationFlags::DllExport;
        if (declaration->hasAttr<clang::DLLImportAttr>()) value.mFlags |= DeclarationFlags::DllImport;
        if (declaration->hasAttr<clang::FinalAttr>()) value.mFlags |= DeclarationFlags::Final;
        for (auto attribute : declaration->attrs()) {
            std::string              printed;
            llvm::raw_string_ostream stream(printed);
            attribute->printPretty(stream, mPolicy);
            value.mAttributes.push_back(std::move(printed));
        }
        auto named = llvm::dyn_cast<clang::NamedDecl>(declaration);
        if (named) value.mName = mResult.internText(named->getQualifiedNameAsString());
        clang::QualType type;
        if (auto typed = llvm::dyn_cast<clang::ValueDecl>(declaration)) type = typed->getType();
        else if (auto typed = llvm::dyn_cast<clang::TypeDecl>(declaration)) type = mContext.getTypeDeclType(typed);
        if (!type.isNull()) {
            value.mTypeId                            = mResult.internText(typeId(type));
            mResult.mSyntax[value.mSyntax - 1].mType = mResult.internText(value.mTypeId);
        }
        bool dependent = declaration->isTemplated() || (!type.isNull() && type->isDependentType());
        if (!dependent && canLayout(type)) {
            value.mSize  = mContext.getTypeSizeInChars(type).getQuantity();
            value.mAlign = mContext.getTypeAlignInChars(type).getQuantity();
        }
        if (auto field = llvm::dyn_cast<clang::FieldDecl>(declaration)) {
            if (field->isMutable()) value.mFlags |= DeclarationFlags::Mutable;
            auto parent = field->getParent();
            if (!dependent && parent->isCompleteDefinition() && !parent->isInvalidDecl()) {
                value.mBitOffset = int64_t(mContext.getASTRecordLayout(parent).getFieldOffset(field->getFieldIndex()));
                if (field->isBitField()) value.mBitWidth = field->getBitWidthValue();
            }
            value.mInitializer = syntax(field->getInClassInitializer());
        }
        if (auto functionDecl = llvm::dyn_cast<clang::FunctionDecl>(declaration)) function(value, functionDecl);
        auto variable = llvm::dyn_cast<clang::VarDecl>(declaration);
        if (variable) {
            if (variable->isExternallyVisible()) value.mFlags |= DeclarationFlags::ExternalLinkage;
            if (variable->getStorageClass() == clang::SC_Static) value.mFlags |= DeclarationFlags::Static;
            if (variable->getTLSKind() != clang::VarDecl::TLS_None) value.mFlags |= DeclarationFlags::ThreadLocal;
            if (variable->isConstexpr()) value.mFlags |= DeclarationFlags::Constexpr;
            if (variable->isInline()) value.mFlags |= DeclarationFlags::Inline;
            if (variable->isThisDeclarationADefinition()) value.mFlags |= DeclarationFlags::Definition;
            if (variable->isLocalVarDecl()) value.mFlags |= DeclarationFlags::Local;
            value.mInitializer = syntax(variable->getInit());
            if (auto specialization = llvm::dyn_cast<clang::VarTemplateSpecializationDecl>(variable)) {
                value.mTemplate = mResult.internText(identity(specialization->getSpecializedTemplate()));
                for (auto& item : specialization->getTemplateArgs().asArray())
                    value.mTemplateArguments.push_back(argument(item));
            }
        }
        if (auto enumeration = llvm::dyn_cast<clang::EnumDecl>(declaration)) {
            if (enumeration->isScoped()) value.mFlags |= DeclarationFlags::ScopedEnum;
            if (enumeration->isCompleteDefinition()) value.mFlags |= DeclarationFlags::Definition;
            value.mResultType = mResult.internText(typeId(enumeration->getIntegerType()));
            value.mFixedEnum  = enumeration->isFixed();
            if (enumeration->isCompleteDefinition())
                for (auto constant : enumeration->enumerators()) {
                    EnumValue item;
                    item.mId   = identity(constant);
                    item.mName = constant->getNameAsString();
                    llvm::SmallString<32> number;
                    constant->getInitVal().toString(number, 10);
                    item.mValue       = std::string(number);
                    item.mInitializer = syntax(constant->getInitExpr());
                    item.mType        = typeId(constant->getType());
                    auto location     = mSources.getExpansionLoc(constant->getLocation());
                    item.mSource      = source(location);
                    item.mLine        = mSources.getSpellingLineNumber(location);
                    item.mColumn      = mSources.getSpellingColumnNumber(location);
                    // Enum children are traversed after VisitDecl. Their syntax ID is filled after traversal.
                    for (auto attribute : constant->attrs()) {
                        std::string              printed;
                        llvm::raw_string_ostream stream(printed);
                        attribute->printPretty(stream, mPolicy);
                        item.mAttributes.push_back(std::move(printed));
                    }
                    value.mValues.push_back(std::move(item));
                }
        }
        if (auto alias = llvm::dyn_cast<clang::TypedefNameDecl>(declaration))
            value.mResultType = mResult.internText(typeId(alias->getUnderlyingType()));
        if (auto record = llvm::dyn_cast<clang::RecordDecl>(declaration)) {
            if (record->isCompleteDefinition()) value.mFlags |= DeclarationFlags::Definition;
            if (record->isUnion()) value.mFlags |= DeclarationFlags::Union;
        }
        if (auto record = llvm::dyn_cast<clang::CXXRecordDecl>(declaration)) {
            if (record->isClass()) value.mFlags |= DeclarationFlags::Class;
            if (record->isCompleteDefinition()) {
                if (record->isAbstract()) value.mFlags |= DeclarationFlags::Abstract;
                bool layout = !record->isDependentType() && !record->isInvalidDecl();
                for (auto& base : record->bases()) {
                    Base info;
                    info.mType        = typeId(base.getType());
                    auto parent       = base.getType()->getAsCXXRecordDecl();
                    info.mDeclaration = identity(parent);
                    info.mAccess      = accessOf(base.getAccessSpecifier());
                    info.mVirtual     = base.isVirtual();
                    if (layout && parent) {
                        auto& recordLayout = mContext.getASTRecordLayout(record);
                        info.mOffset       = (base.isVirtual() ? recordLayout.getVBaseClassOffset(parent)
                                                               : recordLayout.getBaseClassOffset(parent))
                                                 .getQuantity();
                    }
                    value.mBases.push_back(std::move(info));
                }
                if (layout) {
                    value.mPointerLayout = pointerLayout(*record);
                    vtable(value, record);
                    if (record->isExternallyVisible() && !record->isImplicit()) value.mOdrHash = record->getODRHash();
                }
            }
            if (auto specialization = llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(record)) {
                value.mTemplate = mResult.internText(identity(specialization->getSpecializedTemplate()));
                for (auto& item : specialization->getTemplateArgs().asArray())
                    value.mTemplateArguments.push_back(argument(item));
            }
        }
        clang::TemplateParameterList const* parameters{};
        if (auto templated = llvm::dyn_cast<clang::TemplateDecl>(declaration))
            parameters = templated->getTemplateParameters();
        else if (auto partial = llvm::dyn_cast<clang::ClassTemplatePartialSpecializationDecl>(declaration))
            parameters = partial->getTemplateParameters();
        else if (auto partial = llvm::dyn_cast<clang::VarTemplatePartialSpecializationDecl>(declaration))
            parameters = partial->getTemplateParameters();
        if (parameters) {
            for (auto parameter : *parameters) value.mTemplateParameters.push_back(templateParameter(parameter));
            if (auto requiresClause = parameters->getRequiresClause()) value.mRequires = syntax(requiresClause);
        }
        if (auto conceptDecl = llvm::dyn_cast<clang::ConceptDecl>(declaration))
            value.mConstraint = syntax(conceptDecl->getConstraintExpr());
        bool hasSymbol = llvm::isa<clang::FunctionDecl>(declaration) || (variable && variable->hasGlobalStorage());
        if (!dependent && named && hasSymbol && !llvm::isa<clang::CXXDeductionGuideDecl>(declaration)
            && !declaration->isInvalidDecl() && (type.isNull() || !type->isUndeducedType())) {
            auto key     = mCache ? symbolKey(named, value) : std::string{};
            auto mangled = key.empty() ? std::string{} : mCache->findSymbol(key);
            if (mangled.empty()) {
                llvm::raw_string_ostream output(mangled);
                if (!mMangler->shouldMangleDeclName(named)) output << named->getName();
                else if (auto constructor = llvm::dyn_cast<clang::CXXConstructorDecl>(named))
                    mMangler->mangleName(clang::GlobalDecl(constructor, clang::Ctor_Complete), output);
                else if (auto destructor = llvm::dyn_cast<clang::CXXDestructorDecl>(named))
                    mMangler->mangleName(clang::GlobalDecl(destructor, clang::Dtor_Complete), output);
                else mMangler->mangleName(named, output);
            }
            // LLVM's no-prefix marker is not part of the linker/DLL export name.
            if (mangled.starts_with('\01')) mangled.erase(0, 1);
            if (!key.empty()) mCache->recordSymbol(std::move(key), mangled);
            value.mMangled = mResult.internText(mangled);
        }
        mDeclarationIndices.try_emplace(value.mSyntax, mResult.mDeclarations.size());
        mResult.mDeclarations.push_back(std::move(value));
        return true;
    }

    void preprocessing(clang::ASTUnit& unit) {
        auto& preprocessor = unit.getPreprocessor();
        for (auto entity : *preprocessor.getPreprocessingRecord()) {
            if (auto include = llvm::dyn_cast<clang::InclusionDirective>(entity)) {
                if (auto file = include->getFile())
                    mResult.mIncludes.emplace_back(
                        source(include->getSourceRange().getBegin()),
                        pathText(file->getName(), mSources.getFileManager())
                    );
            }
            auto macro = llvm::dyn_cast<clang::MacroDefinitionRecord>(entity);
            if (!macro) continue;
            auto location = macro->getSourceRange().getBegin();
            auto file     = source(location);
            if (file.empty() || mImported.contains(file)) continue;
            CollectedDeclaration value;
            value.mKind   = DeclarationKind::MacroDefinition;
            value.mName   = mResult.internText(macro->getName()->getName().str());
            value.mSource = mResult.internText(file);
            value.mLine   = mSources.getSpellingLineNumber(location);
            value.mColumn = mSources.getSpellingColumnNumber(location);
            llvm::SmallString<128> usr;
            clang::index::generateUSRForMacro(macro, mSources, usr);
            value.mId               = mResult.internText(std::string_view(usr.data(), usr.size()));
            value.mCanonicalId      = value.mId;
            auto definitionLocation = macro->getSourceRange().getEnd();
            auto definition = preprocessor.getMacroDefinitionAtLoc(macro->getName(), definitionLocation).getMacroInfo();
            std::string body;
            if (definition) {
                if (definition->isFunctionLike()) value.mFlags |= DeclarationFlags::FunctionMacro;
                if (definition->isVariadic()) value.mFlags |= DeclarationFlags::Variadic;
                for (auto parameter : definition->params())
                    value.mParameters.push_back({{}, parameter->getName().str(), {}, 0, false});
                for (auto& token : definition->tokens()) {
                    if (!body.empty() && token.hasLeadingSpace()) body += ' ';
                    body += preprocessor.getSpelling(token);
                }
            } else body = text(macro->getSourceRange());
            value.mValue = mResult.internText(body);
            mResult.mDeclarations.push_back(std::move(value));
        }
        for (auto& directory : preprocessor.getHeaderSearchInfo().search_dir_range())
            mResult.mSearchPaths.push_back(pathText(directory.getName(), mSources.getFileManager()));
    }
};

std::string Collector::pathText(llvm::StringRef name, clang::FileManager const& files) {
    llvm::SmallString<256> absolute(name);
    files.makeAbsolutePath(absolute, true);
    name      = absolute;
    auto path = std::filesystem::path(std::u8string_view(reinterpret_cast<char8_t const*>(name.data()), name.size()));
    auto text = path.lexically_normal().generic_u8string();
    return {reinterpret_cast<char const*>(text.data()), text.size()};
}

Access Collector::accessOf(clang::AccessSpecifier access) {
    switch (access) {
    case clang::AS_public:
        return Access::Public;
    case clang::AS_protected:
        return Access::Protected;
    case clang::AS_private:
        return Access::Private;
    case clang::AS_none:
        return Access::None;
    }
    llvm_unreachable("Invalid Clang access specifier");
}

DeclarationKind Collector::declarationKind(clang::Decl::Kind kind) {
    switch (kind) {
#define DECL(Derived, Base)                                                                                            \
    case clang::Decl::Derived:                                                                                         \
        return DeclarationKind::Derived##Decl;
#define ABSTRACT_DECL(...)
#include <clang/AST/DeclNodes.inc>
    }
    llvm_unreachable("Invalid Clang declaration kind");
}

SyntaxKind Collector::declarationSyntaxKind(clang::Decl::Kind kind) {
    switch (kind) {
#define DECL(Derived, Base)                                                                                            \
    case clang::Decl::Derived:                                                                                         \
        return SyntaxKind::Derived##Decl;
#define ABSTRACT_DECL(...)
#include <clang/AST/DeclNodes.inc>
    }
    llvm_unreachable("Invalid Clang declaration kind");
}

SyntaxKind Collector::statementKind(clang::Stmt::StmtClass kind) {
    switch (kind) {
#define STMT(Derived, Base)                                                                                            \
    case clang::Stmt::Derived##Class:                                                                                  \
        return SyntaxKind::Derived;
#define ABSTRACT_STMT(...)
#include <clang/AST/StmtNodes.inc>
    case clang::Stmt::NoStmtClass:
        return SyntaxKind::Unknown;
    }
    llvm_unreachable("Invalid Clang statement kind");
}

TypeKind Collector::typeKind(clang::Type::TypeClass kind) {
    switch (kind) {
#define TYPE(Derived, Base)                                                                                            \
    case clang::Type::Derived:                                                                                         \
        return TypeKind::Derived;
#define ABSTRACT_TYPE(Derived, Base)
#include <clang/AST/TypeNodes.inc>
    }
    llvm_unreachable("Invalid Clang type kind");
}

TypeTraits Collector::typeTraits(clang::QualType type, clang::ASTContext& context, bool complete) {
    TypeTraits result;
    auto       canonical = type.getCanonicalType();
    if (auto builtin = llvm::dyn_cast<clang::BuiltinType>(canonical.getTypePtr())) {
        switch (builtin->getKind()) {
#define BUILTIN_TYPE(Id, Singleton)                                                                                    \
    case clang::BuiltinType::Id:                                                                                       \
        result.mBuiltin = #Id;                                                                                         \
        break;
#include <clang/AST/BuiltinTypes.def>
        default:
            result.mBuiltin = builtin->getName(context.getPrintingPolicy()).str();
            break;
        }
    }
    result.mIsUnsigned = type->isUnsignedIntegerOrEnumerationType();
    result.mIsSigned   = type->isSignedIntegerOrEnumerationType();
    if (!complete || !type->isObjectType()) return result;
    result.mHasLayoutTraits         = true;
    result.mIsPOD                   = type.isCXX11PODType(context);
    result.mIsTriviallyCopyable     = type.isTriviallyCopyableType(context);
    result.mIsStandardLayout        = type->isStandardLayoutType();
    auto element                    = context.getBaseElementType(type);
    auto record                     = element->getAsCXXRecordDecl();
    result.mIsTriviallyDestructible = !record || record->hasTrivialDestructor();
    return result;
}

// Follow only concrete layout dependencies. Pointer and reference targets are
// links, not owners; walking them would pull in unrelated SDK graphs and cycles.
Metadata Collector::collectRequested(clang::Decl& root) {
    auto&                                 context = root.getASTContext();
    Collection                            result;
    Collector                             collector(context, result, {}, nullptr);
    llvm::DenseSet<clang::CXXRecordDecl*> visited;
    std::vector<clang::CXXRecordDecl*>    pending;
    auto                                  enqueue = [&](clang::QualType type) {
        if (type.isNull() || type->isDependentType()) return;
        auto record = context.getBaseElementType(type)->getAsCXXRecordDecl();
        if (!record) return;
        if (auto definition = record->getDefinition(); definition && visited.insert(definition).second)
            pending.push_back(definition);
    };
    if (auto function = llvm::dyn_cast<clang::FunctionDecl>(&root)) {
        collector.TraverseDecl(function);
        enqueue(function->getReturnType());
        for (auto parameter : function->parameters()) enqueue(parameter->getType());
    } else {
        auto record = llvm::cast<clang::CXXRecordDecl>(&root);
        visited.insert(record);
        pending.push_back(record);
    }
    for (size_t i = 0; i < pending.size(); ++i) {
        auto record = pending[i];
        collector.TraverseDecl(record);
        for (auto& base : record->bases()) enqueue(base.getType());
        for (auto field : record->fields()) enqueue(field->getType());
        for (auto declaration : record->decls()) {
            if (auto alias = llvm::dyn_cast<clang::TypedefNameDecl>(declaration)) enqueue(alias->getUnderlyingType());
        }
    }
    collector.finish();
    Metadata metadata;
    metadata.mDeclarations = Collection::organize(std::move(result.mDeclarations), true);
    metadata.mTypes        = std::move(result.mTypes);
    result.mSyntax.drain([&](auto&& node) { metadata.mSyntax.push_back(std::move(node).intoNode()); });
    result.restoreLocations(metadata.mSyntax);
    return metadata;
}
void Collection::collectTranslationUnit(
    clang::ASTUnit&                 unit,
    std::vector<std::string> const& imported,
    SymbolCache*                    cache
) {
    Collector collector(unit.getASTContext(), *this, imported, cache);
    collector.TraverseDecl(unit.getASTContext().getTranslationUnitDecl());
    collector.finish();
    collector.preprocessing(unit);
}

Metadata collectRecord(clang::CXXRecordDecl& definition) { return Collector::collectRequested(definition); }
Metadata collectFunction(clang::FunctionDecl& function) { return Collector::collectRequested(function); }
} // namespace lr::native_data
