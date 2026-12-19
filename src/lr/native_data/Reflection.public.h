#pragma once
#include "lr/native_data/Metadata.public.h"
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace clang {
class CXXRecordDecl;
class FunctionDecl;
namespace CodeGen {
class CodeGenModule;
}
} // namespace clang

namespace lr::native_data {

// Clang's ABI classification, detached from the target-specific CodeGen context.
// These are lowering decisions, not a description of physical register allocation.
enum class AbiPassing : uint8_t {
    Direct,
    Extend,
    Indirect,
    IndirectAliased,
    Ignore,
    Expand,
    CoerceAndExpand,
    TargetSpecific,
    InAlloca
};
struct AbiValue {
    AbiPassing  mPassing{};
    std::string mCoercion;
    uint64_t    mAlignment{};
    uint32_t    mOffset{};
    bool        mByValue{};
    bool        mSignExtend{};
    bool        mZeroExtend{};
    bool        mSRetAfterThis{};
};
struct FunctionAbi {
    uint32_t                mCallingConvention{};
    bool                    mVariadic{};
    AbiValue                mReturn;
    std::optional<AbiValue> mThis;
    std::vector<AbiValue>   mParameters;
};

// Static compiler-side API. The caller owns Clang's AST and supplies a complete
// definition. The returned graph contains no pointers into the frontend.
[[nodiscard]] Metadata collectRecord(clang::CXXRecordDecl& definition);

[[nodiscard]] Metadata collectFunction(clang::FunctionDecl& function);
// Only concrete prototypes whose by-value types are complete can be lowered.
[[nodiscard]] std::optional<FunctionAbi>
classifyFunction(clang::FunctionDecl& function, clang::CodeGen::CodeGenModule& module);
} // namespace lr::native_data
