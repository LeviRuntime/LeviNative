package("levinativegen")
    set_kind("binary")
    set_homepage("https://github.com/LeviRuntime/LeviNative")
    set_description("LeviNative metadata generator with its matching Clang resources")
    set_license("GPL-3.0")
    add_urls("https://github.com/LeviRuntime/LeviNative/releases/download/v$(version)/levinativegen-windows-x64.zip")
    add_versionfiles("versions.txt")

    on_install(function(package)
        assert(
            os.isfile("bin/LeviNativeGenerate.exe") and os.isfile("bin/clang++.exe"),
            "Incomplete LeviNative generator package"
        )
        assert(#os.dirs("bin/lib/clang/*/include") == 1, "Missing or ambiguous Clang resource headers")
        os.cp("*", package:installdir())
    end)
