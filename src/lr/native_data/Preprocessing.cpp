#include "lr/native_data/Preprocessing.public.h"
#include <algorithm>
#include <glaze/beve.hpp>

namespace lr::native_data {
Result<std::string> HeaderTokens::render(std::span<std::byte const> bytes, uint64_t sourceSize) try {
    HeaderTokens tokens;
    auto         error = glz::read<glz::opts{.format = glz::BEVE, .error_on_missing_keys = true}>(tokens, bytes);
    if (error) return std::unexpected(glz::format_error(error));
    if (error.count != bytes.size() || tokens.mIndices.size() != tokens.mGaps.size() || sourceSize > UINT32_MAX)
        return std::unexpected("Invalid SDK header token stream");
    std::string text(static_cast<size_t>(sourceSize), ' ');
    size_t      cursor{};
    for (size_t i = 0; i < tokens.mIndices.size(); ++i) {
        auto index = tokens.mIndices[i];
        if (index >= tokens.mSpellings.size() || tokens.mGaps[i] > text.size() - cursor)
            return std::unexpected("Invalid SDK header token location");
        cursor         += tokens.mGaps[i];
        auto& spelling  = tokens.mSpellings[index];
        if (spelling.empty() || spelling.size() > text.size() - cursor)
            return std::unexpected("Invalid SDK header token length");
        std::copy(spelling.begin(), spelling.end(), text.data() + cursor);
        cursor += spelling.size();
    }
    return text;
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

Result<DirectiveList> Directive::readList(std::span<std::byte const> bytes) try {
    DirectiveList directives;
    auto          error = glz::read<glz::opts{.format = glz::BEVE, .error_on_missing_keys = true}>(directives, bytes);
    if (error) return std::unexpected(glz::format_error(error));
    if (error.count != bytes.size()) return std::unexpected("Unexpected trailing SDK preprocessing data");
    return directives;
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}
} // namespace lr::native_data
