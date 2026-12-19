#pragma once
#include "lr/native_data/Metadata.public.h"
#include <concepts>
#include <glaze/json.hpp>
#include <magic_enum/magic_enum.hpp>

namespace lr::native_data {
struct JsonOptions : glz::opts {
public:
    bool escape_control_characters{true};

public:
    constexpr JsonOptions() { prettify = true; }
};
} // namespace lr::native_data

namespace magic_enum::customize {
template <>
struct enum_range<lr::native_data::SyntaxKind> {
    static constexpr int min = 0;
    static constexpr int max = 363;
};
} // namespace magic_enum::customize

namespace glz {
// Generate Glaze's enum metadata from the existing enum declarations.
// Bitmask combinations retain their numeric representation.
template <class T>
    requires(
        std::same_as<T, lr::native_data::SyntaxRole> || std::same_as<T, lr::native_data::ValueCategory>
        || std::same_as<T, lr::native_data::Access> || std::same_as<T, lr::native_data::DeclarationKind>
        || std::same_as<T, lr::native_data::TypeKind> || std::same_as<T, lr::native_data::SyntaxKind>
        || std::same_as<T, lr::native_data::TemplateArgumentKind>
        || std::same_as<T, lr::native_data::TemplateParameterKind> || std::same_as<T, lr::native_data::VirtualSlotKind>
    )
struct meta<T> {
    static constexpr auto keys  = magic_enum::enum_names<T>();
    static constexpr auto value = magic_enum::enum_values<T>();
};
// Glaze 9.1's enum hash builder uses an 8-bit index for this 364-value enum.
// Keep its normal JSON string decoder, then resolve names without that table.
template <>
struct from<JSON, lr::native_data::SyntaxKind> {
    template <auto Opts>
    static void op(auto& value, is_context auto&& ctx, auto&& it, auto end) noexcept {
        std::string name;
        parse<JSON>::op<Opts>(name, ctx, it, end);
        if (bool(ctx.error)) return;
        auto result = magic_enum::enum_cast<lr::native_data::SyntaxKind>(name);
        if (result) value = *result;
        else ctx.error = error_code::unexpected_enum;
    }
};

template <>
struct meta<lr::native_data::Definition> {
    static constexpr std::string_view tag = "kind";
    static constexpr auto             ids = std::array{
        "namespace",
        "record",
        "enum",
        "function",
        "field",
        "variable",
        "alias",
        "template",
        "macro",
        "other"
    };
};
} // namespace glz
