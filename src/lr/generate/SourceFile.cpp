#include "lr/generate/Encoding.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <clang/Basic/LangOptions.h>
#include <clang/Lex/Lexer.h>
#include <fstream>
#include <glaze/beve.hpp>
#include <llvm/Support/MemoryBuffer.h>
#include <parallel_hashmap/phmap.h>

namespace lr::native::generate {

std::string pathText(fs::path const& path) {
    auto value = path.generic_u8string();
    return {reinterpret_cast<char const*>(value.data()), value.size()};
}

std::string pathKey(fs::path const& path) {
    auto result = pathText(path.lexically_normal());
#if defined(_WIN32)
    std::ranges::transform(result, result.begin(), [](unsigned char value) { return char(std::tolower(value)); });
#endif
    return result;
}

fs::path pathValue(std::string_view value) {
    return fs::path(std::u8string_view(reinterpret_cast<char8_t const*>(value.data()), value.size()));
}

void writeText(fs::path const& file, std::string_view value, bool preserveTimestamp) {
    if (preserveTimestamp && fs::is_regular_file(file)) {
        auto buffer = llvm::MemoryBuffer::getFile(pathText(file), false, false);
        if (!buffer) throw std::runtime_error("Cannot read " + pathText(file));
        if ((*buffer)->getBuffer() == llvm::StringRef(value)) return;
    }
    fs::create_directories(file.parent_path());
    std::ofstream output(file, std::ios::binary | std::ios::trunc);
    output.write(value.data(), value.size());
    output.close();
    if (!output) throw std::runtime_error("Cannot write " + pathText(file));
}

int64_t modified(fs::path const& file) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::clock_cast<std::chrono::system_clock>(fs::last_write_time(file)).time_since_epoch()
    )
        .count();
}

void Project::Build::archiveSources(
    Compilation const&               compilation,
    native_data::Manifest&           manifest,
    std::vector<native_data::Entry>& entries
) const {
    bool const recordDirectives = mMode == Compilation::Mode::MetadataWithDirectives;
    // Keep compiler-readable definition tokens for syntax that cannot be
    // expressed by the ordinary ABI declaration renderer.
    phmap::flat_hash_set<std::string> definitionHeaders;
    if (recordDirectives) {
        using namespace native_data;
        phmap::flat_hash_set<std::string_view> definitions;
        for (auto& declaration : compilation.mReflection.mDeclarations) {
            if (hasFlag(declaration.mFlags, DeclarationFlags::Implicit)) continue;
            if (declaration.mBody || declaration.mInitializer || declaration.mRequires || declaration.mConstraint
                || !declaration.mTemplateParameters.empty() || !declaration.mTemplate.empty()
                || !declaration.mBases.empty() || declaration.mBitWidth >= 0 || !declaration.mAttributes.empty()
                || hasFlag(declaration.mFlags, DeclarationFlags::Constexpr)
                || hasFlag(declaration.mFlags, DeclarationFlags::Inline))
                definitions.insert(declaration.mSource);
        }
        definitionHeaders.reserve(definitions.size());
        for (auto file : definitions) definitionHeaders.insert(pathKey(pathValue(file)));
    }
    SourceIndex sources(mDependencies, compilation.mFiles.size());
    manifest.mSources.reserve(compilation.mFiles.size());
    for (auto& file : compilation.mFiles) {
        auto&       path = file.mPath;
        std::string relative;
        if (path == mInput) relative = "entry.hpp";
        for (size_t index = 0; relative.empty() && index < mProject.mRoots.size(); ++index) {
            auto value = path.lexically_relative(mProject.mRoots[index]);
            if (!value.empty() && !value.is_absolute() && *value.begin() != "..")
                relative = "include/" + std::to_string(index) + '/' + pathText(value);
        }
        if (relative.empty())
            throw std::runtime_error(
                "Unassigned SDK header; supply its package as a dependency or declare an owning root: " + pathText(path)
            );
        auto entry = sources.add(manifest, file, std::move(relative));
        if (recordDirectives) {
            auto groups = std::ranges::count(
                file.mDirectives,
                native_data::Directive::Kind::Declarations,
                &native_data::Directive::mKind
            );
            bool const hasPragma = std::ranges::any_of(file.mDirectives, [](auto& directive) {
                return directive.mKind == native_data::Directive::Kind::Pragma;
            });
            if (groups > 1 || (groups && hasPragma) || definitionHeaders.contains(pathKey(path)))
                entries.push_back(SourceFile::tokenize(entry, file.mFile));
            native_data::Entry directives{"preprocessing/" + entry, {}};
            if (auto error = glz::write_beve(file.mDirectives, directives.mBytes))
                throw std::runtime_error(glz::format_error(error));
            entries.push_back(std::move(directives));
        }
        entries.push_back(file.entry(entry, mProject.mOmitSourceSections));
    }
    for (auto& [from, to] : compilation.mReflection.mIncludes) sources.resolve(from, to);
}

SourceIndex::SourceIndex(Context const& dependencies, size_t sourceCount) {
    for (auto& dependency : dependencies.mPackages) sourceCount += dependency.mManifest.mSources.size();
    mSources.reserve(sourceCount);
    // Imported sources are valid include targets but have no local index.
    for (auto& dependency : dependencies.mPackages)
        for (auto& source : dependency.mManifest.mSources)
            mSources.try_emplace(pathKey(pathValue(source.mOriginalPath)), Location{});
}

std::string
SourceIndex::add(native_data::Manifest& manifest, SourceFile const& file, std::string relative, size_t partition) {
    auto& sources = manifest.mSources;
    if (sources.size() >= UINT32_MAX)
        throw std::runtime_error("SDK package contains too many source files for include metadata");
    auto index = static_cast<uint32_t>(sources.size());
    auto entry = "source/" + std::to_string(index);
    mSources.insert_or_assign(pathKey(file.mPath), Location{&manifest, index, partition});
    sources.push_back({pathText(file.mPath), std::move(relative), entry, file.mModified, {}, true});
    return entry;
}

std::optional<size_t> SourceIndex::owner(std::string_view file) const {
    auto found = mSources.find(pathKey(pathValue(file)));
    if (found == mSources.end() || !found->second.mManifest) return {};
    return found->second.mPartition;
}

std::optional<std::pair<size_t, size_t>> SourceIndex::resolve(std::string_view from, std::string_view to) const {
    auto origin = mSources.find(pathKey(pathValue(from)));
    if (origin == mSources.end() || !origin->second.mManifest) return {};
    auto& location = origin->second;
    auto& source   = location.mManifest->mSources[location.mIndex];
    auto  path     = pathValue(to);
    auto  target   = mSources.find(pathKey(path));
    if (target == mSources.end()) source.mIncludesComplete = false;
    else if (target->second.mManifest == location.mManifest) source.mIncludes.push_back({target->second.mIndex, {}});
    else {
        source.mIncludes.push_back({0, pathText(path.lexically_normal())});
        if (target->second.mManifest) return std::pair{location.mPartition, target->second.mPartition};
    }
    return {};
}

native_data::Entry SourceFile::entry(std::string const& name, bool omit) const {
    if (!omit) return {name, {}, mFile};
    std::error_code error;
    auto            size = fs::file_size(mFile, error);
    if (error) throw std::runtime_error("Cannot stat source section " + pathText(mFile));
    return {name, {}, {}, true, size};
}

native_data::Entry SourceFile::tokenize(std::string const& name, fs::path const& file) {
    auto buffer = llvm::MemoryBuffer::getFile(pathText(file));
    if (!buffer) throw std::runtime_error("Cannot tokenize header: " + pathText(file));
    auto bytes = (*buffer)->getBuffer();
    if (bytes.size() > UINT32_MAX) throw std::runtime_error("Header too large: " + pathText(file));
    clang::LangOptions language;
    language.CPlusPlus = language.CPlusPlus11 = language.CPlusPlus14 = language.CPlusPlus17 = language.CPlusPlus20 =
        true;
    language.LineComment = language.Digraphs = language.MicrosoftExt = true;
    clang::Lexer lexer({}, language, bytes.begin(), bytes.begin(), bytes.end());
    lexer.SetCommentRetentionState(true);
    native_data::HeaderTokens                        tokens;
    phmap::flat_hash_map<std::string_view, uint32_t> dictionary;
    size_t                                           end{};
    auto                                             append = [&](size_t offset, std::string_view spelling) {
        if (offset < end || offset > bytes.size() || spelling.size() > bytes.size() - offset)
            throw std::runtime_error("Invalid token position in " + pathText(file));
        auto [entry, inserted] = dictionary.try_emplace(spelling, static_cast<uint32_t>(dictionary.size()));
        if (inserted) tokens.mSpellings.emplace_back(spelling);
        tokens.mIndices.push_back(entry->second);
        tokens.mGaps.push_back(static_cast<uint32_t>(offset - end));
        end = offset + spelling.size();
    };
    // Keep line boundaries and escaped newlines between tokens. Source offsets
    // must agree with PCH locations even for macro arguments and token pasting.
    size_t       cursor{};
    clang::Token token;
    do {
        lexer.LexFromRawLexer(token);
        auto offset = token.is(clang::tok::eof) ? bytes.size() : token.getLocation().getRawEncoding();
        if (offset < cursor || offset > bytes.size())
            throw std::runtime_error("Invalid token offset in " + pathText(file));
        for (; cursor < offset; ++cursor) {
            if (bytes[cursor] == '\n' || bytes[cursor] == '\r' || bytes[cursor] == '\\')
                append(cursor, std::string_view(bytes.data() + cursor, 1));
        }
        if (token.is(clang::tok::eof)) break;
        cursor = offset + token.getLength();
        if (cursor > bytes.size()) throw std::runtime_error("Invalid token range in " + pathText(file));
        if (token.is(clang::tok::comment)) {
            // Preserve physical line numbers without terminating a directive
            // inside a block comment. No comment body enters the dictionary.
            auto comment = bytes.slice(offset, cursor);
            if (comment.find_first_of("\r\n") == llvm::StringRef::npos) continue;
            auto open  = comment.find_first_of("*/", 1);
            bool block = open != llvm::StringRef::npos && comment[open] == '*';
            auto close = block ? comment.rfind('*') : llvm::StringRef::npos;
            for (size_t i = 0; i < comment.size(); ++i) {
                if (comment[i] == '\r' || comment[i] == '\n' || i == 0 || i == open
                    || (block && (i == close || i + 1 == comment.size()))
                    || (comment[i] == '\\' && (!block || i < open || i > close)))
                    append(offset + i, std::string_view(comment.data() + i, 1));
            }
            continue;
        }
        append(offset, std::string_view(bytes.data() + offset, token.getLength()));
    } while (true);
    native_data::Entry result{"tokens/" + name, {}};
    if (auto error = glz::write_beve(tokens, result.mBytes)) throw std::runtime_error(glz::format_error(error));
    return result;
}

} // namespace lr::native::generate
