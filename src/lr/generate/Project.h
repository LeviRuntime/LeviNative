#pragma once
#include "lr/generate/Frontend.h"
#include <stdexcept>
#include <type_traits>

namespace lr::native::generate {

struct Package {
public:
    fs::path              mPath;
    native_data::Archive  mArchive;
    native_data::Manifest mManifest;

public:
    void               inspect() const;
    static std::string buildContext(native_data::Manifest const& manifest, std::string_view sourceSignature);
    void               addMetadataDependency(std::vector<std::string>& arguments) const;
};

struct Context {
public:
    std::vector<Package> mPackages;

public:
    explicit Context(std::vector<fs::path> const& paths);
    native_data::ContextFiles materialize(
        fs::path const& output,
        bool            includeAst,
        bool            materializeSources  = true,
        bool            sourceLocationStubs = false,
        fs::path const& sourceCache         = {}
    ) const;
    fs::path prepare(
        fs::path const&           output,
        std::vector<std::string>& arguments,
        bool                      materializeSources  = true,
        bool                      sourceLocationStubs = false
    ) const;
    void writeImport(fs::path const& output) const;
    void emit(fs::path const& output) const;
    void restore(fs::path const& output) const;
    void exportSources(fs::path const& output) const;

    std::vector<std::string> importedSources(fs::path const& parent) const;
    void                     archive(fs::path const& ast, std::vector<native_data::Entry>& entries) const;
    void                     archiveCompilerArtifacts(
        Compilation const&               compilation,
        fs::path const&                  parent,
        std::vector<native_data::Entry>& entries
    ) const;
};

struct Owner {
    std::string              mName;
    fs::path                 mRoot;
    std::vector<std::string> mLinks;
    std::vector<std::string> mLibraries;
    std::vector<std::string> mStaticLibraries;
};

class GenerationCache;

struct Project {
public:
    std::string                                      mCommand;
    std::string                                      mName;
    std::string                                      mSection;
    fs::path                                         mOutput;
    fs::path                                         mWorkDirectory;
    fs::path                                         mInput;
    fs::path                                         mCompilationDatabase;
    fs::path                                         mSource;
    std::optional<size_t>                            mCompileCommand;
    native_data::CompressionOptions                  mCompression;
    bool                                             mIncremental{};
    bool                                             mProgress{};
    bool                                             mSplitSystem{true};
    bool                                             mOmitSourceSections{};
    bool                                             mOmitAstSection{};
    std::vector<fs::path>                            mRoots;
    std::vector<fs::path>                            mHeaders;
    std::vector<fs::path>                            mDependencies;
    std::vector<std::string>                         mArguments{"-std=c++23"};
    std::vector<std::string>                         mLinks;
    std::vector<std::string>                         mLibraries;
    std::vector<std::string>                         mStaticLibraries;
    std::vector<Owner>                               mOwners;
    std::vector<std::pair<std::string, std::string>> mPackageDependencies;
    std::vector<fs::path>                            mScans;
    std::vector<native_data::Entry>                  mResources;
    std::vector<std::string>                         mHeaderDirectories;

public:
    Project(int count, char** arguments);
    void run() const;
    void progress(size_t current, size_t total, std::string_view message) const;

private:
    class Build {
    private:
        Project const&           mProject;
        bool                     mBundle;
        Compilation::Mode        mMode;
        fs::path                 mWork;
        fs::path                 mInput{mWork / "entry.hpp"};
        fs::path                 mAst{mWork / "module.pch"};
        fs::path                 mDependencyAst;
        Context                  mDependencies;
        std::vector<std::string> mArguments;
        std::vector<fs::path>    mHeaders;
        std::string              mSourceSignature;

        void                  prepareBundle();
        native_data::Manifest makeManifest(std::string const& name, Compilation const& compilation) const;
        void                  archiveSources(
            Compilation const&               compilation,
            native_data::Manifest&           manifest,
            std::vector<native_data::Entry>& entries
        ) const;
        void writeBundle(Compilation& compilation, GenerationCache& cache) const;
        void writePackage(Compilation& compilation, GenerationCache& cache) const;

    public:
        explicit Build(Project const& project);
        void run();
    };

    void loadCompilationArguments();
    void addResource(std::string_view value, bool directory);
    void archiveResources(std::vector<native_data::Entry>& entries) const;
    void generate() const;
    void report() const;
    void pack() const;
};

template <class T>
T checked(native_data::Result<T> result) {
    if (!result) throw std::runtime_error(result.error());
    if constexpr (!std::is_void_v<T>) return std::move(*result);
}

int64_t modified(fs::path const& file);

} // namespace lr::native::generate
