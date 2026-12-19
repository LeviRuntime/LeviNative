#include "lr/native_data/Reflection.public.h"
#include <clang/AST/ASTContext.h>
#include <clang/AST/DeclCXX.h>
#include <clang/CodeGen/CodeGenABITypes.h>
#include <llvm/Support/raw_ostream.h>

namespace lr::native_data {
using clang::CodeGen::ABIArgInfo;
static AbiPassing passing(ABIArgInfo::Kind kind) {
    using enum AbiPassing;
    switch (kind) {
    case ABIArgInfo::Direct:
        return Direct;
    case ABIArgInfo::Extend:
        return Extend;
    case ABIArgInfo::Indirect:
        return Indirect;
    case ABIArgInfo::IndirectAliased:
        return IndirectAliased;
    case ABIArgInfo::Ignore:
        return Ignore;
    case ABIArgInfo::Expand:
        return Expand;
    case ABIArgInfo::CoerceAndExpand:
        return CoerceAndExpand;
    case ABIArgInfo::TargetSpecific:
        return TargetSpecific;
    case ABIArgInfo::InAlloca:
        return InAlloca;
    }
    llvm_unreachable("Unknown Clang ABI argument kind");
}

static AbiValue classify(ABIArgInfo const& info) {
    AbiValue value;
    value.mPassing = passing(info.getKind());
    if (info.canHaveCoerceToType() && info.getCoerceToType()) {
        llvm::raw_string_ostream stream(value.mCoercion);
        info.getCoerceToType()->print(stream, false, true);
    }
    if (info.isDirect() || info.isExtend()) {
        value.mOffset    = info.getDirectOffset();
        value.mAlignment = info.getDirectAlign();
    }
    if (info.isExtend()) {
        value.mSignExtend = info.isSignExt();
        value.mZeroExtend = info.isZeroExt();
    }
    if (info.isIndirect() || info.isIndirectAliased()) value.mAlignment = info.getIndirectAlign().getQuantity();
    if (info.isIndirect()) {
        value.mByValue       = info.getIndirectByVal();
        value.mSRetAfterThis = info.isSRetAfterThis();
    }
    return value;
}
std::optional<FunctionAbi> classifyFunction(clang::FunctionDecl& function, clang::CodeGen::CodeGenModule& module) {
    if (function.isInvalidDecl() || function.isTemplated() || function.getType()->isDependentType()
        || llvm::isa<clang::CXXConstructorDecl, clang::CXXDestructorDecl>(function))
        return {};
    clang::CanQual<clang::FunctionProtoType> prototype =
        function.getASTContext().getCanonicalType(function.getType()).getAs<clang::FunctionProtoType>();
    if (!prototype || function.getReturnType()->isUndeducedType()) return {};
    auto resultType = function.getReturnType();
    if (!resultType->isVoidType() && resultType->isIncompleteType()) return {};
    for (auto param : function.parameters())
        if (param->getType()->isIncompleteType()) return {};
    auto  method   = llvm::dyn_cast<clang::CXXMethodDecl>(&function);
    bool  instance = method && method->isImplicitObjectMemberFunction();
    auto& signature =
        instance ? clang::CodeGen::arrangeCXXMethodType(module, method->getParent(), prototype.getTypePtr(), method)
                 : clang::CodeGen::arrangeFreeFunctionType(module, prototype);
    auto args = signature.arguments();
    if (args.size() != function.getNumParams() + static_cast<size_t>(instance)) return {};
    FunctionAbi result;
    result.mCallingConvention = signature.getEffectiveCallingConvention();
    result.mVariadic          = signature.isVariadic();
    result.mReturn            = classify(signature.getReturnInfo());
    if (instance) {
        result.mThis = classify(args.front().info);
        args         = args.drop_front();
    }
    for (auto& arg : args) result.mParameters.push_back(classify(arg.info));
    return result;
}
} // namespace lr::native_data
