#pragma once
#include "lr/native_data/Archive.public.h"
#include "lr/native_data/CompilerArtifact.public.h"

namespace lr::native_data {

// Optional archive section for a PCH rebuilt from independent SDK branches.
struct ContextAst {
    std::string mAstPath;
    int64_t     mAstModified{};
    std::string mSourcePath;
    int64_t     mSourceModified{};
};

struct ContextPackage {
    Archive const&  mArchive;
    Manifest const& mManifest;
};

struct ContextFiles {
public:
    std::filesystem::path         mOverlay;
    std::vector<SourceMapping>    mFiles;
    std::vector<CompilerArtifact> mArtifacts;
    // Implicit module caches bypass Clang's VFS. Consumers must rebuild a local
    // AST from archived headers instead of importing the original serialized AST.
    bool mRebuildAst{};

public:
    // Restores files only. The compiler consumer merges or rebuilds ASTs.
    static Result<ContextFiles> materialize(
        std::span<ContextPackage const> packages,
        std::filesystem::path const&    output,
        bool                            includeAst          = true,
        std::filesystem::path const&    sourceCache         = {},
        bool                            materializeSources  = true,
        bool                            sourceLocationStubs = false
    );
};

} // namespace lr::native_data
