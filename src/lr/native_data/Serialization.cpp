#include "lr/native_data/Serialization.h"
#include "lr/native_data/Catalog.public.h"
#include <exception>
#include <glaze/beve.hpp>
#include <glaze/core/ostream_buffer.hpp>
#include <ostream>
#include <tuple>

namespace lr::native_data {
std::span<Declaration const> Declaration::members() const {
    return std::visit([](auto& definition) -> std::span<Declaration const> {
        if constexpr (requires { definition.mMembers; }) return definition.mMembers;
        else if constexpr (requires { definition.mLocals; }) return definition.mLocals;
        else return {};
    }, mDefinition);
}

namespace {
enum class MetadataSection : uint8_t { Index = 0, Types = 1, Syntax = 2 };
}

template <class T>
static Result<> writeObject(T const& value, Bytes& output) try {
    if (auto error = glz::write_beve(value, output)) return std::unexpected(glz::format_error(error));
    return {};
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

template <class T>
static Result<> readObject(T& value, std::span<std::byte const> input) try {
    auto error = glz::read<glz::opts{.format = glz::BEVE, .error_on_missing_keys = true}>(value, input);
    if (error) return std::unexpected(glz::format_error(error));
    if (error.count != input.size()) return std::unexpected("Unexpected trailing SDK metadata");
    return {};
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

#define CodecMethods(Type)                                                                                             \
    Result<> Type::write(Bytes& output) const { return writeObject(*this, output); }                                   \
    Result<> Type::read(std::span<std::byte const> input) { return readObject(*this, input); }

CodecMethods(TemplateArgument) CodecMethods(Parameter) CodecMethods(TemplateParameter) CodecMethods(Base) CodecMethods(VirtualSlot) CodecMethods(TypeTraits) CodecMethods(Type) CodecMethods(
    SyntaxEdge
) CodecMethods(SyntaxNode) CodecMethods(Dependency) CodecMethods(SourceInclude) CodecMethods(Source) CodecMethods(Manifest) CodecMethods(Namespace) CodecMethods(PointerLayout) CodecMethods(Record) CodecMethods(EnumValue) CodecMethods(Enumeration) CodecMethods(Function) CodecMethods(Field) CodecMethods(Variable) CodecMethods(Alias) CodecMethods(Template) CodecMethods(Macro) CodecMethods(OtherDeclaration) CodecMethods(Declaration) CodecMethods(DeclarationPage) CodecMethods(LayoutBase) CodecMethods(LayoutField) CodecMethods(LayoutDefinition) CodecMethods(LayoutEntry) CodecMethods(SyntaxRange) CodecMethods(MetadataIndex)

#undef CodecMethods

    Result<> Metadata::write(Bytes& output) const {
    return writeObject(*this, output);
}

Result<> Metadata::read(std::span<std::byte const> input) {
    if (auto result = readObject(*this, input); !result) return result;
    if (mSchema != metadataSchema) return std::unexpected("Unsupported SDK metadata schema");
    return {};
}

// Positional BEVE avoids repeating field names for millions of nested nodes.
// Tag each partition explicitly, including empty graphs with the same wire shape.
static Result<> readSection(std::span<std::byte const> bytes, MetadataSection expected, auto&... members) {
    uint32_t schema{};
    uint8_t  kind{};
    auto     view  = std::tie(schema, kind, members...);
    auto     error = glz::read_beve_untagged(view, bytes);
    if (error) return std::unexpected(glz::format_error(error));
    if (error.count != bytes.size()) return std::unexpected("Unexpected trailing SDK metadata");
    if (schema != metadataSchema) return std::unexpected("Unsupported SDK metadata schema");
    if (kind != static_cast<uint8_t>(expected)) return std::unexpected("Invalid SDK metadata section kind");
    return {};
}

template <class Graph>
static Result<>
writeGraphPage(Graph const& graph, uint32_t schema, MetadataSection section, size_t page, Bytes& output) try {
    auto pages = graph.empty() ? 1 : 1 + (graph.size() - 1) / MetadataIndex::GraphPageSize;
    if (page >= pages) return std::unexpected("Invalid graph page");
    auto  start = page * MetadataIndex::GraphPageSize;
    auto  count = std::min(MetadataIndex::GraphPageSize, graph.size() - start);
    Graph part;
    part.assign(graph.begin() + start, graph.begin() + start + count);
    auto kind = static_cast<uint8_t>(section);
    auto view = std::tie(schema, kind, part);
    if (auto error = glz::write_beve_untagged(view, output)) return std::unexpected(glz::format_error(error));
    return {};
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

Result<> Metadata::writeTypePage(size_t page, Bytes& output) const {
    return writeGraphPage(mTypes, mSchema, MetadataSection::Types, page, output);
}

Result<> Metadata::writeSyntaxPage(size_t page, Bytes& output) const {
    return writeGraphPage(mSyntax, mSchema, MetadataSection::Syntax, page, output);
}

template <class Graph>
static Result<Graph>
readGraphPage(Archive const& archive, MetadataIndex const& index, MetadataSection section, size_t page) try {
    auto types = section == MetadataSection::Types;
    auto count = types ? index.mTypeKeys.size() : index.mSyntaxCount;
    if (page >= (types ? index.typePageCount() : index.syntaxPageCount()))
        return std::unexpected("Invalid SDK graph page number");
    auto name = std::string(types ? Archive::MetadataTypesSection : Archive::MetadataSyntaxSection);
    if (page) name += "/" + std::to_string(page);
    auto bytes = archive.read(name);
    if (!bytes) return std::unexpected(bytes.error());
    Graph result;
    if (auto decoded = readSection(*bytes, section, result); !decoded) return std::unexpected(decoded.error());
    if (result.size() != std::min<uint64_t>(MetadataIndex::GraphPageSize, count - page * MetadataIndex::GraphPageSize))
        return std::unexpected("Invalid SDK graph page length");
    return result;
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

Result<std::vector<Type>> Archive::typePage(MetadataIndex const& index, size_t page) const {
    return readGraphPage<std::vector<Type>>(*this, index, MetadataSection::Types, page);
}

Result<std::deque<SyntaxNode>> Archive::syntaxPage(MetadataIndex const& index, size_t page) const {
    return readGraphPage<std::deque<SyntaxNode>>(*this, index, MetadataSection::Syntax, page);
}

Result<> MetadataIndex::writeSection(uint32_t schema, Bytes& output) const try {
    auto kind = static_cast<uint8_t>(MetadataSection::Index);
    auto view = std::tie(schema, kind, *this);
    if (auto error = glz::write_beve_untagged(view, output)) return std::unexpected(glz::format_error(error));
    return {};
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

Result<> Metadata::writeDeclarationPage(DeclarationPage const& page, Bytes& output) const try {
    auto roots = std::span(mDeclarations).subspan(page.mRootBegin, page.mRoots);
    if (auto error = glz::write_beve(roots, output)) return std::unexpected(glz::format_error(error));
    return {};
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

Result<std::vector<Declaration>> Archive::declarationPage(MetadataIndex const& index, size_t page) const try {
    if (page >= index.mPages.size()) return std::unexpected("Invalid SDK declaration page number");
    auto bytes = read(std::string(DeclarationPagePrefix) + std::to_string(page));
    if (!bytes) return std::unexpected(bytes.error());
    std::vector<Declaration> roots;
    auto error = glz::read<glz::opts{.format = glz::BEVE, .error_on_missing_keys = true}>(roots, *bytes);
    if (error) return std::unexpected(glz::format_error(error));
    size_t count{};
    Declaration::forEach(roots, [&](auto&) { ++count; });
    auto& descriptor = index.mPages[page];
    if (error.count != bytes->size() || roots.size() != descriptor.mRoots || count != descriptor.mCount)
        return std::unexpected("Invalid SDK declaration page contents");
    return roots;
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

Result<> MetadataIndex::readSection(std::span<std::byte const> bytes) try {
    auto result = lr::native_data::readSection(bytes, MetadataSection::Index, *this);
    if (!result) return std::unexpected(result.error());
    return validate();
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

Result<> Metadata::readJson(std::string_view json) try {
    auto error = glz::read<glz::opts{.error_on_missing_keys = true}>(*this, json);
    if (error) return std::unexpected(glz::format_error(error));
    if (error.count != json.size()) return std::unexpected("Unexpected trailing SDK metadata");
    if (mSchema != metadataSchema) return std::unexpected("Unsupported SDK metadata schema");
    return {};
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

Result<std::string> Metadata::writeJson() const try {
    auto json = glz::write<JsonOptions{}>(*this);
    if (!json) return std::unexpected(glz::format_error(json.error()));
    return std::move(*json);
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

Result<> Metadata::write(std::ostream& output) const try {
    if (!output) return std::unexpected("Cannot write SDK metadata stream");
    glz::basic_ostream_buffer<std::ostream> buffer(output);
    if (auto error = glz::write_beve(*this, buffer)) return std::unexpected(glz::format_error(error));
    if (!output) return std::unexpected("Cannot write SDK metadata stream");
    return {};
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

Result<std::vector<Entry>> Archive::metadataSections(Metadata const& metadata) try {
    std::vector<Entry> entries;
    auto               index = MetadataIndex::build(metadata);
    if (!index) return std::unexpected(index.error());
    Bytes encoded;
    if (auto result = index->writeSection(metadata.mSchema, encoded); !result) return std::unexpected(result.error());
    entries.push_back({std::string(MetadataIndexSection), std::move(encoded)});
    for (size_t page = 0; page < index->typePageCount(); ++page) {
        Bytes bytes;
        if (auto result = metadata.writeTypePage(page, bytes); !result) return std::unexpected(result.error());
        auto name = std::string(MetadataTypesSection);
        if (page) name += "/" + std::to_string(page);
        entries.push_back({std::move(name), std::move(bytes)});
    }
    for (size_t page = 0; page < index->syntaxPageCount(); ++page) {
        Bytes bytes;
        if (auto result = metadata.writeSyntaxPage(page, bytes); !result) return std::unexpected(result.error());
        auto name = std::string(MetadataSyntaxSection);
        if (page) name += "/" + std::to_string(page);
        entries.push_back({std::move(name), std::move(bytes)});
    }
    for (size_t i = 0; i < index->mPages.size(); ++i) {
        Bytes bytes;
        if (auto result = metadata.writeDeclarationPage(index->mPages[i], bytes); !result)
            return std::unexpected(result.error());
        entries.push_back({std::string(DeclarationPagePrefix) + std::to_string(i), std::move(bytes)});
    }
    return entries;
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

Result<Metadata> Archive::metadata() const {
    auto bytes = read(MetadataIndexSection);
    if (!bytes) return std::unexpected(bytes.error());
    MetadataIndex index;
    if (auto result = index.readSection(*bytes); !result) return std::unexpected(result.error());
    Metadata metadata;
    metadata.mManifest = std::move(index.mManifest);
    if (!index.mPages.empty()) {
        auto& last = index.mPages.back();
        metadata.mDeclarations.reserve(size_t(last.mRootBegin) + last.mRoots);
    }
    for (size_t i = 0; i < index.mPages.size(); ++i) {
        auto roots = declarationPage(index, i);
        if (!roots) return std::unexpected(roots.error());
        for (auto& root : *roots) metadata.mDeclarations.push_back(std::move(root));
    }
    for (size_t page = 0; page < index.typePageCount(); ++page) {
        auto types = typePage(index, page);
        if (!types) return std::unexpected(types.error());
        for (auto& type : *types) metadata.mTypes.push_back(std::move(type));
    }
    for (size_t page = 0; page < index.syntaxPageCount(); ++page) {
        auto syntax = syntaxPage(index, page);
        if (!syntax) return std::unexpected(syntax.error());
        for (auto& node : *syntax) metadata.mSyntax.push_back(std::move(node));
    }
    return metadata;
}
} // namespace lr::native_data
