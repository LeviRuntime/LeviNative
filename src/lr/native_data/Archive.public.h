#pragma once
#include "lr/native_data/CompilerArtifact.public.h"
#include "lr/native_data/Metadata.public.h"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace lr::native_data {

struct MetadataIndex;

struct Entry {
    std::string mName;
    Bytes       mBytes;
    // Optional file-backed payload, mutually exclusive with mBytes.
    std::filesystem::path mFile{};
    // Retain a virtual section's original size while omitting its payload.
    bool     mOmitted{};
    uint64_t mOmittedSize{};
};

struct SectionInfo {
    std::string mName;
    uint64_t    mStored{};
    uint64_t    mSize{};
};

struct CompressionOptions {
    // Zstd levels 1..22; 9 balances generation time and distribution size.
    int mLevel{9};
};

class Archive {
private:
    struct Impl;
    std::shared_ptr<Impl> mImpl;

    explicit Archive(std::shared_ptr<Impl> impl);

public:
    static constexpr std::string_view MetadataIndexSection  = "metadata";
    static constexpr std::string_view DeclarationPagePrefix = "metadata/declarations/";
    static constexpr std::string_view MetadataTypesSection  = "metadata/types";
    static constexpr std::string_view MetadataSyntaxSection = "metadata/syntax";
    static Result<Archive>            open(std::filesystem::path const& path);
    static Result<>
    write(std::filesystem::path const& path, std::span<Entry const> entries, CompressionOptions options = {});
    static std::string                fingerprint(std::span<std::byte const> bytes);
    static Result<std::vector<Entry>> metadataSections(Metadata const& metadata);

    [[nodiscard]] std::string const&                    identity() const;
    [[nodiscard]] std::vector<std::string>              entries() const;
    [[nodiscard]] std::vector<SectionInfo>              sections() const;
    [[nodiscard]] Result<uint64_t>                      sectionSize(std::string_view name) const;
    [[nodiscard]] Result<Bytes>                         read(std::string_view name) const;
    [[nodiscard]] Result<Metadata>                      metadata() const;
    [[nodiscard]] Result<std::vector<Declaration>>      declarationPage(MetadataIndex const& index, size_t page) const;
    [[nodiscard]] Result<std::vector<Type>>             typePage(MetadataIndex const& index, size_t page) const;
    [[nodiscard]] Result<std::deque<SyntaxNode>>        syntaxPage(MetadataIndex const& index, size_t page) const;
    [[nodiscard]] Result<std::vector<CompilerArtifact>> compilerArtifacts() const;
    Result<> extract(std::string_view name, std::filesystem::path const& path) const;
};

} // namespace lr::native_data
