package("levinativedata")
    set_homepage("https://github.com/LeviRuntime/LeviNative")
    set_description("Static LeviNative archive reader and codecs for offline tools")
    set_license("GPL-3.0")
    add_urls(
        "https://github.com/LeviRuntime/LeviNative/releases/download/v$(version)/levinativedata-sdk-windows-x64.zip"
    )
    add_versionfiles("versions.txt")
    add_configs("shared", { default = false, type = "boolean", readonly = true })
    add_configs("runtimes", { default = "MD", type = "string", readonly = true })
    add_deps("zstd 1.5.7", { configs = { shared = false } })

    on_install(function(package)
        assert(
            os.isfile("include/lr/native_data/Reader.h") and os.isfile("include/lr/native_data/Metadata.h"),
            "Incomplete LeviNative data SDK"
        )
        os.cp("*", package:installdir())
    end)
