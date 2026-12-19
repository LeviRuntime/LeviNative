#pragma once
#include "lr/native/services/MetadataSnapshotService.public.h"
#include "lr/native_data/CompilerArtifact.public.h"
#include <memory>
#include <span>

namespace lr::native {
// Shared handles retain restored files and SDK snapshots after logical removal.
class PreparedContext {
private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;
    explicit PreparedContext(std::unique_ptr<Impl> impl);
    friend MetadataSnapshotService<1>;

    static ll::Expected<std::shared_ptr<PreparedContext const>> create(
        std::shared_ptr<MetadataSnapshotService<1> const> snapshot,
        std::filesystem::path const&                      cache,
        bool                                              includeAst,
        bool                                              materializeSources,
        bool                                              shareAst
    );

public:
    virtual ~PreparedContext();
    PreparedContext(PreparedContext const&)            = delete;
    PreparedContext& operator=(PreparedContext const&) = delete;

    [[nodiscard]] virtual MetadataSnapshotService<1> const&              snapshot() const;
    [[nodiscard]] virtual std::filesystem::path const&                   directory() const;
    [[nodiscard]] virtual std::filesystem::path const&                   overlay() const;
    [[nodiscard]] virtual std::span<native_data::SourceMapping const>    files() const;
    [[nodiscard]] virtual bool                                           requiresAstRebuild() const;
    [[nodiscard]] virtual std::span<native_data::CompilerArtifact const> compilerArtifacts() const;
    // Raw Clang driver arguments, including VFS, without selecting a PCH.
    [[nodiscard]] virtual std::span<std::string const> arguments() const;
};
} // namespace lr::native
