#pragma once
#include "lr/native_data/Collection.h"
#include "lr/native_data/Context.public.h"
#include "lr/native_data/Preprocessing.public.h"
#include <clang/Frontend/ASTUnit.h>
#include <functional>
#include <parallel_hashmap/phmap.h>

namespace lr::native::generate {
namespace fs = std::filesystem;

std::string pathText(fs::path const& path);
std::string pathKey(fs::path const& path);
fs::path    pathValue(std::string_view value);
std::string quoteText(std::string_view value);
void        writeText(fs::path const& file, std::string_view value, bool preserveTimestamp = false);

struct Toolchain {
public:
    fs::path mGenerator;
    fs::path mCompiler;
    fs::path mResourceDir;

public:
    static Toolchain current();
};

struct SourceFile {
public:
    fs::path mPath;
    // The parsed source is normally already a regular file. Virtual buffers
    // are materialized here so archive generation can consume them in a
    // bounded stream without retaining another copy in the frontend result.
    fs::path                   mFile;
    int64_t                    mModified{};
    native_data::DirectiveList mDirectives;

public:
    static native_data::Entry tokenize(std::string const& name, fs::path const& file);
    native_data::Entry        entry(std::string const& name, bool omit) const;
};

struct Compilation {
public:
    enum class Mode { AstOnly, Metadata, MetadataWithDirectives };

    struct OrderedHeaders {
        std::unique_ptr<clang::ASTUnit> mUnit;
        bool                            mChanged{};
    };

    std::string                                mCompiler;
    std::string                                mTarget;
    std::vector<SourceFile>                    mFiles;
    std::vector<native_data::CompilerArtifact> mArtifacts;
    phmap::flat_hash_set<std::string>          mCompilerInputs;
    native_data::Collection                    mReflection;

public:
    static std::string              compilerVersion();
    static std::vector<std::string> driverArguments(std::vector<std::string> const& arguments);
    static std::string              responseText(std::vector<std::string> const& arguments);

    static native_data::Result<OrderedHeaders>
    orderHeaders(fs::path const& input, std::vector<std::string> const& arguments, std::vector<fs::path>& headers);

    static native_data::Result<std::string>
    emitCpp(fs::path const& ast, fs::path const& overlay, std::vector<std::string> arguments);

    static native_data::Result<Compilation> compile(
        fs::path const&                              input,
        fs::path const&                              ast,
        std::vector<std::string> const&              arguments,
        std::vector<std::string> const&              imported,
        Mode                                         mode,
        native_data::SymbolCache*                    cache        = nullptr,
        std::function<void(std::string_view)> const& progress     = {},
        std::unique_ptr<clang::ASTUnit>              unit         = {},
        fs::path const&                              nativeParent = {}
    );
};

} // namespace lr::native::generate
