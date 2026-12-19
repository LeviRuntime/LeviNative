#pragma once
#include "lr/native_data/Metadata.public.h"

namespace lr::native_data {

// One lexical directive in a metadata-only header. Conditions are evaluated
// by the consuming preprocessor, including arms skipped during generation.
struct Directive {
public:
    enum class Kind : uint8_t {
        Define,
        Undef,
        Include,
        If,
        Ifdef,
        Ifndef,
        Elif,
        Elifdef,
        Elifndef,
        Else,
        Endif,
        PragmaOnce,
        Pragma,
        MacroInclude,
        ConditionalInclude,
        Error,
        Warning,
        Declarations,
        Unsupported
    };
    Kind        mKind{};
    uint32_t    mLine{};
    uint32_t    mIncludeIndex{};
    std::string mOperand;

public:
    static std::expected<std::vector<Directive>, std::string> readList(std::span<std::byte const> bytes);
};

using DirectiveList = std::vector<Directive>;

// The token stream retains spelling identities and source coordinates required
// by serialized ASTs. Gaps omit comments and other non-semantic trivia.
struct HeaderTokens {
public:
    std::vector<std::string> mSpellings;
    std::vector<uint32_t>    mIndices;
    std::vector<uint32_t>    mGaps;

public:
    static Result<std::string> render(std::span<std::byte const> bytes, uint64_t sourceSize);
};
} // namespace lr::native_data
