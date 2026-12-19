add_rules("mode.debug", "mode.release")
add_rules("plugin.vsxmake.autoupdate")
add_rules("plugin.compile_commands.autoupdate")

add_repositories("ll-repo https://github.com/LiteLDev/xmake-repo.git")
add_repositories("mif-repo https://github.com/MiracleForest/xmake-repo.git")
add_repositories("lr-repo https://github.com/LeviRuntime/xmake-repo.git")

option("target_type")
    set_default("server")
    set_showmenu(true)
    set_values("server", "client")
option_end()

add_requires("levilamina 26.60.*", { configs = { target_type = get_config("target_type") or "server" } })
add_requires("lr-repo@llvm-prebuilt 23.1.7", { alias = "llvm-prebuilt", system = false })
add_requires("lr-repo@xmake-rules 0.1.0", { alias = "xmake-rules" })
add_requires("mimalloc v3.6.1", { configs = { override = true, shared = false } })
add_requires("levibuildscript 0.6.1", "zstd 1.5.7", "glaze v9.1.0", "magic_enum 0.9.7", "parallel-hashmap v2.0.0")

if not has_config("runtimes") then
    set_runtimes("MD")
end

-- global config
add_cxflags("/EHa", "/utf-8", "/W4", "/w44265", "/w44289", "/w44296", "/w45263", "/w44738", "/w45204", "/Ob3", "/Zo-")
add_defines("NOMINMAX", "UNICODE", "_SILENCE_CXX20_IS_ALWAYS_EQUAL_DEPRECATION_WARNING=1")
add_cxflags(
    "/EHs",
    "-Wno-microsoft-cast",
    "-Wno-invalid-offsetof",
    "-Wno-c++2b-extensions",
    "-Wno-microsoft-include",
    "-Wno-overloaded-virtual",
    "-Wno-ignored-qualifiers",
    "-Wno-missing-field-initializers",
    "-Wno-potentially-evaluated-expression",
    "-Wno-pragma-system-header-outside-header",
    { tools = { "clang_cl" } }
)
set_toolchains("clang-cl")
set_exceptions("none")
set_symbols("debug")
set_strip("all")
set_optimize("aggressive")

target("LeviNativeData")
    set_kind("static")
    add_packages("xmake-rules")
    add_includedirs("src")
    add_files("src/lr/native_data/**.cpp")
    add_headerfiles("src/(lr/native_data/**.h)")
    set_languages("c++23")
    add_packages("zstd", { public = true })
    add_packages("llvm-prebuilt", "glaze", "magic_enum", "parallel-hashmap")
    add_rules("@xmake-rules/sdkpacker", {
        output = "bin/@(target:name)-SDK",
        match = "regex",
        patterns = { [[^lr/native_data/[^/]+\.(public|p)\.h$]] },
    })

target("LeviNativeGenerate")
    set_kind("binary")
    add_packages("xmake-rules")
    add_deps("LeviNativeData")
    set_policy("build.fence", true)
    add_includedirs("src")
    add_files("src/lr/generate/**.cpp")
    add_headerfiles("src/(lr/generate/**.h)")
    set_languages("c++23")
    add_ldflags("/STACK:33554432", { force = true }) -- Clang's deeply nested MC AST exceeds the Windows default 1 MiB stack.
    add_packages("llvm-prebuilt", "glaze", "magic_enum", "mimalloc", "parallel-hashmap")
    add_rules("@xmake-rules/modpacker", {
        write_manifest = false,
        manifest = { author = "LeviRuntime" },
        repository_info = true,
        git_version = true,
        git_version_hash = true,
        rc = { copyright = true },
        asset_outputs = { "@(target:targetdir)" },
        assets = {
            {
                source = "@(package:llvm-prebuilt:installdir)/share/licenses/llvm/LICENSE.TXT",
                destination = "LICENSE-LLVM.txt",
            },
            {
                source = "@(package:llvm-prebuilt:installdir)/bin/clang++.exe",
                destination = "clang++.exe",
            },
            {
                source = "@(package:llvm-prebuilt:installdir)/lib/clang/@(package:llvm-prebuilt:version.major)/include",
                destination = "lib/clang/@(package:llvm-prebuilt:version.major)/include",
            },
        },
    })

target("LeviNative")
    set_kind("shared")
    add_packages("xmake-rules")
    add_deps("LeviNativeData", "LeviNativeGenerate")
    add_rules("@levibuildscript/linkrule")
    add_includedirs("src")
    add_files("src/lr/native/**.cpp")
    add_headerfiles("src/(lr/native/**.h)")
    set_languages("c++20")
    add_packages("levilamina")
    add_defines("_HAS_CXX23=1")
    add_rules("@xmake-rules/modpacker", {
        manifest = { author = "LeviRuntime" },
        repository_info = true,
        git_version = true,
        git_version_hash = true,
        rc = { copyright = true },
    })
    add_rules("@xmake-rules/sdkpacker", {
        output = "bin/@(target:name)-SDK",
        binary = false,
        match = "regex",
        patterns = { [[^lr/native/(services/)?[^/]+\.(public|p)\.h$]] },
    })
    add_rules("@xmake-rules/metadata", {
        generator = "@(dependency:LeviNativeGenerate:targetfile)",
        full = true,
        separate_dependencies = true,
        output = "bin/@(target:name)/metadata",
        scans = {
            "@(projectdir)/bin/@(dependency:LeviNativeData:name)-SDK/include",
            "@(package:levilamina:installdir)/include/ll/api",
            "@(package:levilamina:installdir)/include/mc",
        },
        owners = {
            {
                name = "LeviLamina",
                root = "@(package:levilamina:installdir)/include/ll",
                links = { "LeviLamina.lib" },
                libraries = { "LeviLamina.dll" },
            },
            {
                name = "Minecraft",
                root = "@(package:levilamina:installdir)/include/mc",
                links = { "LeviLamina.lib", "bedrock_runtime_api.lib" },
                libraries = { "LeviLamina.dll", "bedrock_runtime.dll" },
            },
        },
    })
