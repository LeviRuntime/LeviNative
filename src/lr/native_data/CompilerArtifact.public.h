#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace lr::native_data {
// Serialized compiler inputs referenced by the main AST, including chained PCHs
// and module files. Empty module names identify ordinary precompiled headers.
struct CompilerArtifact {
    std::string              mOriginalPath;
    std::string              mEntry;
    std::string              mSourcePath;
    std::string              mModuleName;
    int64_t                  mModified{};
    bool                     mStandardModule{};
    bool                     mImplicitModule{};
    std::vector<std::string> mImports;
};

struct SourceMapping {
    std::string           mPackage;
    std::string           mOriginalPath;
    std::filesystem::path mPath;
    int64_t               mModified{};
    bool                  mAst{};
};
} // namespace lr::native_data
