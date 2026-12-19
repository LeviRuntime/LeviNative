#include "lr/native_data/Archive.public.h"
#include <algorithm>
#include <array>
#include <deque>
#include <fstream>
#include <future>
#include <iomanip>
#include <limits>
#include <mutex>
#include <parallel_hashmap/phmap.h>
#include <random>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>
#include <zstd.h>

namespace lr::native_data {
namespace {
// Content identity / accidental corruption detection, not an authenticity signature.
uint64_t checksum(std::span<std::byte const> bytes, uint64_t result = 14695981039346656037ull) {
    for (auto value : bytes) result = (result ^ std::to_integer<uint8_t>(value)) * 1099511628211ull;
    return result;
}

std::string hexadecimal(uint64_t value) {
    std::ostringstream stream;
    stream << std::hex << std::setfill('0') << std::setw(16) << value;
    return stream.str();
}

class Writer {
public:
    Bytes mBytes;

    void integer(uint64_t value, size_t width = 8) {
        for (size_t index = 0; index < width; ++index) mBytes.push_back(std::byte(value >> (index * 8)));
    }

    void string(std::string_view value) {
        integer(value.size(), 4);
        auto bytes = std::as_bytes(std::span(value));
        mBytes.insert(mBytes.end(), bytes.begin(), bytes.end());
    }
};

class Reader {
private:
    std::span<std::byte const> mBytes;
    size_t                     mOffset{};

public:
    explicit Reader(std::span<std::byte const> bytes) : mBytes(bytes) {}

    uint64_t integer(size_t width = 8) {
        if (width > mBytes.size() - mOffset) throw std::runtime_error("Truncated binary package");
        uint64_t value{};
        for (size_t index = 0; index < width; ++index)
            value |= uint64_t(std::to_integer<uint8_t>(mBytes[mOffset++])) << (index * 8);
        return value;
    }

    std::string string() {
        auto size = integer(4);
        if (size > mBytes.size() - mOffset) throw std::runtime_error("Truncated binary string");
        std::string value(reinterpret_cast<char const*>(mBytes.data() + mOffset), size);
        mOffset += size;
        return value;
    }

    void finish() const {
        if (mOffset != mBytes.size()) throw std::runtime_error("Unexpected trailing binary data");
    }
};
} // namespace

static constexpr std::string_view Magic      = "LRNATIVE";
static constexpr uint64_t         MaxSection = std::min(
    {uint64_t(std::numeric_limits<size_t>::max()),
     uint64_t(std::numeric_limits<std::streamsize>::max()),
     uint64_t(ZSTD_MAX_INPUT_SIZE)}
);

// Use a short sibling name: suffixing the original filename can exceed
// Windows path limits even when the final relocated header fits.
class Publication {
private:
    std::filesystem::path mTemporary;

public:
    std::ofstream mOutput;

    explicit Publication(std::filesystem::path const& path) {
        auto directory = path.parent_path();
        if (!directory.empty()) std::filesystem::create_directories(directory);
        std::random_device random;
        auto               temporary = directory / (hexadecimal((uint64_t(random()) << 32) | random()) + ".tmp");
        mOutput.open(temporary, std::ios::binary | std::ios::noreplace);
        if (mOutput) mTemporary = std::move(temporary);
    }

    void publish(std::filesystem::path const& path) {
        std::filesystem::rename(mTemporary, path);
        mTemporary.clear();
    }

    ~Publication() {
        if (mTemporary.empty()) return;
        if (mOutput.is_open()) mOutput.close();
        std::error_code error;
        std::filesystem::remove(mTemporary, error);
    }
};

// Large sections are independent, length-prefixed Zstd frames. The directory
// digest folds the uncompressed frame digests in order. Neither the input nor
// the entire output needs to be resident while extracting a large AST.
static constexpr uint64_t BlockSize        = 4ull << 20;
static constexpr uint64_t BlockedThreshold = 2 * BlockSize;
struct Block {
    Bytes    mData;
    uint64_t mDigest;
};
static uint64_t fold(uint64_t digest, uint64_t block) {
    Writer writer;
    writer.integer(block);
    return checksum(writer.mBytes, digest);
}

static Bytes readBytes(std::ifstream& stream, size_t size) {
    Bytes bytes(size);
    if (!stream.read(reinterpret_cast<char*>(bytes.data()), size)) throw std::runtime_error("Cannot read package");
    return bytes;
}

template <class Sink>
static Result<> decodeBlocks(std::ifstream& stream, uint64_t stored, uint64_t size, uint64_t expected, Sink& sink) {
    std::deque<std::future<Result<Block>>> pending;
    auto                                   concurrency = std::clamp(std::thread::hardware_concurrency(), 1u, 6u);
    uint64_t                               digest      = 14695981039346656037ull;
    while (size || !pending.empty()) {
        while (size && pending.size() < concurrency) {
            if (stored < 4) return std::unexpected("Missing SDK block length");
            auto length  = Reader(readBytes(stream, 4)).integer(4);
            stored      -= 4;
            auto bytes   = std::min(size, BlockSize);
            if (!length || length > stored || length > ZSTD_compressBound(bytes))
                return std::unexpected("Invalid SDK block length");
            stored -= length;
            size   -= bytes;
            pending.push_back(
                std::async(std::launch::async, [input = readBytes(stream, length), bytes]() -> Result<Block> {
                Block block{Bytes(bytes), 0};
                if (ZSTD_findFrameCompressedSize(input.data(), input.size()) != input.size()
                    || ZSTD_decompress(block.mData.data(), bytes, input.data(), input.size()) != bytes)
                    return std::unexpected("Corrupt SDK block");
                block.mDigest = checksum(block.mData);
                return block;
            })
            );
        }
        auto block = pending.front().get();
        pending.pop_front();
        if (!block) return std::unexpected(block.error());
        if (!sink(block->mData)) return std::unexpected("Cannot write SDK section");
        digest = fold(digest, block->mDigest);
    }
    if (stored || digest != expected) return std::unexpected("Corrupt SDK section");
    return {};
}

static Result<> encodeBlocks(
    std::ofstream& stream,
    std::ifstream& source,
    Entry const&   entry,
    uint64_t       size,
    int            level,
    uint64_t&      stored,
    uint64_t&      digest
) {
    std::deque<std::future<Result<Block>>> pending;
    uint64_t                               position{};
    // Keep compression workspaces bounded even at high compression levels.
    auto concurrency = level > 12 ? 1u : 3u;
    while (position < size || !pending.empty()) {
        while (position < size && pending.size() < concurrency) {
            auto bytes  = std::min(size - position, BlockSize);
            auto input  = entry.mFile.empty()
                            ? Bytes(entry.mBytes.begin() + position, entry.mBytes.begin() + position + bytes)
                            : readBytes(source, bytes);
            position   += bytes;
            pending.push_back(std::async(std::launch::async, [input = std::move(input), level]() -> Result<Block> {
                Block block{Bytes(ZSTD_compressBound(input.size())), checksum(input)};
                auto  length = ZSTD_compress(block.mData.data(), block.mData.size(), input.data(), input.size(), level);
                if (ZSTD_isError(length)) return std::unexpected(ZSTD_getErrorName(length));
                block.mData.resize(length);
                return block;
            }));
        }
        auto block = pending.front().get();
        pending.pop_front();
        if (!block) return std::unexpected(block.error());
        Writer length;
        length.integer(block->mData.size(), 4);
        stream.write(reinterpret_cast<char const*>(length.mBytes.data()), 4);
        stream.write(reinterpret_cast<char const*>(block->mData.data()), block->mData.size());
        if (!stream) return std::unexpected("Cannot write SDK block");
        stored += 4 + block->mData.size();
        digest  = fold(digest, block->mDigest);
    }
    return {};
}

template <class Sink>
static Result<> decodeSection(
    std::ifstream& stream,
    ZSTD_DCtx*     decoder,
    uint64_t       stored,
    uint64_t       size,
    uint64_t       expected,
    Sink&&         sink
) {
    if (size >= BlockedThreshold) return decodeBlocks(stream, stored, size, expected, sink);
    if (!decoder) return std::unexpected("Cannot allocate SDK decompressor");
    // Most SDK headers are only a few KiB. Avoid allocating and zeroing two
    // streaming buffers (256 KiB) for every small file in a full SDK restore.
    if (size <= 65536 && stored <= ZSTD_compressBound(size)) {
        auto  input = readBytes(stream, size_t(stored));
        Bytes output(size);
        if (ZSTD_findFrameCompressedSize(input.data(), input.size()) != input.size()
            || ZSTD_decompressDCtx(decoder, output.data(), output.size(), input.data(), input.size()) != size
            || checksum(output) != expected)
            return std::unexpected("Corrupt SDK section");
        if (!sink(output)) return std::unexpected("Cannot write SDK section");
        return {};
    }
    auto status = ZSTD_DCtx_reset(decoder, ZSTD_reset_session_and_parameters);
    if (ZSTD_isError(status)) return std::unexpected(ZSTD_getErrorName(status));
    Bytes    input(ZSTD_DStreamInSize());
    Bytes    output(ZSTD_DStreamOutSize());
    uint64_t produced{};
    uint64_t digest  = 14695981039346656037ull;
    size_t   pending = 1;
    while (stored) {
        auto count = size_t(std::min<uint64_t>(stored, input.size()));
        if (!stream.read(reinterpret_cast<char*>(input.data()), count))
            return std::unexpected("Cannot read SDK section");
        stored -= count;
        ZSTD_inBuffer buffer{input.data(), count, 0};
        do {
            ZSTD_outBuffer decoded{output.data(), output.size(), 0};
            auto           before = buffer.pos;
            pending               = ZSTD_decompressStream(decoder, &decoded, &buffer);
            if (ZSTD_isError(pending) || decoded.pos > size - produced
                || (!pending && (stored || buffer.pos != buffer.size)))
                return std::unexpected("Corrupt SDK section");
            if (before == buffer.pos && decoded.pos == 0 && pending) {
                if (buffer.pos == buffer.size) break;
                return std::unexpected("Corrupt SDK section");
            }
            auto bytes  = std::span(output).first(decoded.pos);
            produced   += decoded.pos;
            if (!sink(bytes)) return std::unexpected("Cannot write SDK section");
            digest = checksum(bytes, digest);
            if (!pending) break;
            if (buffer.pos == buffer.size && decoded.pos < output.size()) break;
        } while (true);
    }
    if (pending || produced != size || digest != expected) return std::unexpected("Corrupt SDK section");
    return {};
}

struct Archive::Impl {
    struct Section {
        std::string mName;
        uint64_t    mOffset;
        uint64_t    mStored;
        uint64_t    mSize;
        uint64_t    mChecksum;
    };

    std::ifstream mFile;
    std::mutex    mMutex;
    // Section reads already hold mMutex. Reuse the decompressor across the
    // thousands of independent source frames instead of reallocating it each time.
    std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> mDecoder{ZSTD_createDCtx(), ZSTD_freeDCtx};
    std::vector<Section>                                 mSections;
    phmap::flat_hash_map<std::string_view, size_t>       mByName;
    std::string                                          mIdentity;
};

Archive::Archive(std::shared_ptr<Impl> impl) : mImpl(std::move(impl)) {}

Result<Archive> Archive::open(std::filesystem::path const& path) try {
    auto impl = std::make_shared<Impl>();
    impl->mFile.open(path, std::ios::binary | std::ios::ate);
    if (!impl->mFile) return std::unexpected("Cannot open SDK package: " + path.string());
    auto size = uint64_t(impl->mFile.tellg());
    impl->mFile.seekg(0);
    if (size < 24) return std::unexpected("Truncated SDK package header");
    auto header = readBytes(impl->mFile, 24);
    if (!std::equal(Magic.begin(), Magic.end(), reinterpret_cast<char const*>(header.data()))) {
        return std::unexpected("Invalid SDK package magic");
    }
    Reader reader(std::span(header).subspan(8));
    if (reader.integer(4) != 1) return std::unexpected("Unsupported SDK package format");
    auto count     = reader.integer(4);
    auto tableSize = reader.integer();
    if (tableSize > MaxSection || tableSize > size - 24 || count > tableSize / 36) {
        return std::unexpected("Invalid SDK package directory");
    }
    impl->mSections.reserve(count);
    impl->mByName.reserve(count);
    auto     table = readBytes(impl->mFile, tableSize);
    Reader   directory(table);
    uint64_t end = 24 + tableSize;
    for (uint64_t index = 0; index < count; ++index) {
        Impl::Section section{
            directory.string(),
            directory.integer(),
            directory.integer(),
            directory.integer(),
            directory.integer()
        };
        if (section.mName.empty() || section.mOffset != end || section.mSize > MaxSection || section.mOffset > size
            || section.mStored > size - section.mOffset) {
            return std::unexpected("Invalid SDK package section");
        }
        end += section.mStored;
        impl->mSections.push_back(std::move(section));
        auto sectionIndex = impl->mSections.size() - 1;
        if (!impl->mByName.emplace(impl->mSections.back().mName, sectionIndex).second)
            return std::unexpected("Invalid SDK package section");
    }
    directory.finish();
    if (end != size) return std::unexpected("SDK package size mismatch");
    impl->mIdentity = hexadecimal(checksum(table));
    return Archive(std::move(impl));
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

std::string Archive::fingerprint(std::span<std::byte const> bytes) { return hexadecimal(checksum(bytes)); }

std::string const& Archive::identity() const { return mImpl->mIdentity; }

std::vector<std::string> Archive::entries() const {
    std::vector<std::string> result;
    for (auto& section : mImpl->mSections) result.push_back(section.mName);
    return result;
}

std::vector<SectionInfo> Archive::sections() const {
    std::vector<SectionInfo> result;
    result.reserve(mImpl->mSections.size());
    for (auto& section : mImpl->mSections) result.push_back({section.mName, section.mStored, section.mSize});
    return result;
}

Result<uint64_t> Archive::sectionSize(std::string_view name) const {
    auto found = mImpl->mByName.find(name);
    if (found == mImpl->mByName.end()) return std::unexpected("Missing SDK section: " + std::string(name));
    return mImpl->mSections[found->second].mSize;
}

Result<Bytes> Archive::read(std::string_view name) const try {
    auto foundIndex = mImpl->mByName.find(name);
    if (foundIndex == mImpl->mByName.end()) return std::unexpected("Missing SDK section: " + std::string(name));
    auto& found = mImpl->mSections[foundIndex->second];
    if (!found.mStored && !found.mChecksum)
        return std::unexpected("SDK section payload was omitted: " + std::string(name));
    std::lock_guard lock(mImpl->mMutex);
    mImpl->mFile.clear();
    mImpl->mFile.seekg(found.mOffset);
    Bytes  result(found.mSize);
    size_t position{};
    auto   decoded = decodeSection(
        mImpl->mFile,
        mImpl->mDecoder.get(),
        found.mStored,
        found.mSize,
        found.mChecksum,
        [&](std::span<std::byte const> bytes) {
        std::ranges::copy(bytes, result.begin() + position);
        position += bytes.size();
        return true;
    }
    );
    if (!decoded) return std::unexpected(decoded.error());
    return result;
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

Result<> Archive::extract(std::string_view name, std::filesystem::path const& path) const try {
    auto position = mImpl->mByName.find(name);
    if (position == mImpl->mByName.end()) return std::unexpected("Missing SDK section: " + std::string(name));
    auto& found = mImpl->mSections[position->second];
    if (!found.mStored && !found.mChecksum)
        return std::unexpected("SDK section payload was omitted: " + std::string(name));
    Publication pending(path);
    auto&       output = pending.mOutput;
    if (!output) return std::unexpected("Cannot create SDK output: " + path.string());
    if (found.mSize <= 65536) {
        // Keep filesystem publication outside the archive's reader lock so
        // independent small source files can be restored concurrently.
        auto bytes = read(name);
        if (!bytes) return std::unexpected(bytes.error());
        output.write(reinterpret_cast<char const*>(bytes->data()), bytes->size());
    } else {
        std::lock_guard lock(mImpl->mMutex);
        mImpl->mFile.clear();
        mImpl->mFile.seekg(found.mOffset);
        auto result = decodeSection(
            mImpl->mFile,
            mImpl->mDecoder.get(),
            found.mStored,
            found.mSize,
            found.mChecksum,
            [&](std::span<std::byte const> bytes) {
            output.write(reinterpret_cast<char const*>(bytes.data()), bytes.size());
            return bool(output);
        }
        );
        if (!result) return result;
    }
    output.close();
    if (!output) return std::unexpected("Cannot write SDK extraction output");
    pending.publish(path);
    return {};
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

Result<>
Archive::write(std::filesystem::path const& path, std::span<Entry const> entries, CompressionOptions options) try {
    if (options.mLevel < 1 || options.mLevel > 22) return std::unexpected("SDK compression level must be in 1..22");
    if (entries.size() > UINT32_MAX) return std::unexpected("Too many SDK sections");
    uint64_t                               tableSize{};
    phmap::flat_hash_set<std::string_view> names;
    names.reserve(entries.size());
    for (auto& entry : entries) {
        if (entry.mName.empty() || entry.mBytes.size() > MaxSection || entry.mName.size() > UINT32_MAX
            || (!entry.mFile.empty() && !entry.mBytes.empty())
            || (entry.mOmitted && (!entry.mBytes.empty() || !entry.mFile.empty() || entry.mOmittedSize > MaxSection))
            || !names.insert(entry.mName).second)
            return std::unexpected("Invalid SDK section: " + entry.mName);
        tableSize += 36 + entry.mName.size();
    }
    Publication pending(path);
    auto&       stream = pending.mOutput;
    if (!stream) return std::unexpected("Cannot create SDK output: " + path.string());
    stream.write(Magic.data(), Magic.size());
    Writer header;
    header.integer(1, 4);
    header.integer(entries.size(), 4);
    header.integer(tableSize);
    auto append = [&](Bytes const& bytes) { stream.write(reinterpret_cast<char const*>(bytes.data()), bytes.size()); };
    append(header.mBytes);
    // Leave space for the directory, then write it after the payloads.
    stream.seekp(static_cast<std::streamoff>(tableSize), std::ios::cur);
    if (!stream) return std::unexpected("Cannot reserve SDK package directory");
    auto encoder = std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)>(ZSTD_createCCtx(), ZSTD_freeCCtx);
    if (!encoder) return std::unexpected("Cannot allocate SDK compressor");
    auto status = ZSTD_CCtx_setParameter(encoder.get(), ZSTD_c_compressionLevel, options.mLevel);
    if (ZSTD_isError(status)) return std::unexpected(ZSTD_getErrorName(status));
    Bytes    buffer(ZSTD_CStreamOutSize());
    Writer   directory;
    uint64_t offset = 24 + tableSize;
    for (auto& entry : entries) {
        if (entry.mOmitted) {
            directory.string(entry.mName);
            directory.integer(offset);
            directory.integer(0);
            directory.integer(entry.mOmittedSize);
            directory.integer(0);
            continue;
        }
        status = ZSTD_CCtx_reset(encoder.get(), ZSTD_reset_session_only);
        if (ZSTD_isError(status)) return std::unexpected(ZSTD_getErrorName(status));
        std::ifstream source;
        uint64_t      sourceSize = entry.mBytes.size();
        if (!entry.mFile.empty()) {
            source.open(entry.mFile, std::ios::binary | std::ios::ate);
            if (!source || source.tellg() < 0) return std::unexpected("Cannot open SDK section source");
            sourceSize = uint64_t(source.tellg());
            source.seekg(0);
        }
        if (sourceSize > MaxSection) return std::unexpected("SDK section is too large");
        status = ZSTD_CCtx_setPledgedSrcSize(encoder.get(), sourceSize);
        if (ZSTD_isError(status)) return std::unexpected(ZSTD_getErrorName(status));
        uint64_t stored{};
        uint64_t digest   = 14695981039346656037ull;
        auto     compress = [&](std::span<std::byte const> bytes, bool last) -> Result<> {
            digest = checksum(bytes, digest);
            ZSTD_inBuffer input{bytes.data(), bytes.size(), 0};
            do {
                ZSTD_outBuffer output{buffer.data(), buffer.size(), 0};
                status = ZSTD_compressStream2(encoder.get(), &output, &input, last ? ZSTD_e_end : ZSTD_e_continue);
                if (ZSTD_isError(status)) return std::unexpected(ZSTD_getErrorName(status));
                stream.write(reinterpret_cast<char const*>(buffer.data()), output.pos);
                if (!stream) return std::unexpected("Cannot write SDK package");
                stored += output.pos;
            } while (input.pos < input.size || (last && status));
            return {};
        };
        if (sourceSize >= BlockedThreshold) {
            if (auto result = encodeBlocks(stream, source, entry, sourceSize, options.mLevel, stored, digest); !result)
                return result;
        } else if (entry.mFile.empty()) {
            if (auto result = compress(entry.mBytes, true); !result) return result;
        } else {
            Bytes    input(ZSTD_CStreamInSize());
            uint64_t remaining = sourceSize;
            do {
                auto count = size_t(std::min<uint64_t>(remaining, input.size()));
                if (!source.read(reinterpret_cast<char*>(input.data()), count))
                    return std::unexpected("Cannot read SDK section source");
                remaining -= count;
                if (auto result = compress(std::span(input).first(count), remaining == 0); !result) return result;
            } while (remaining);
        }
        directory.string(entry.mName);
        directory.integer(offset);
        directory.integer(stored);
        directory.integer(sourceSize);
        directory.integer(digest);
        offset += stored;
    }
    stream.seekp(24);
    append(directory.mBytes);
    stream.close();
    if (!stream) return std::unexpected("Cannot write SDK package");
    pending.publish(path);
    return {};
} catch (std::exception const& error) {
    return std::unexpected(error.what());
}

} // namespace lr::native_data
