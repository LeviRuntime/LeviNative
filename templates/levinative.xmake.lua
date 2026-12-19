package("levinative")
    set_kind("library", { headeronly = true })
    set_homepage("https://github.com/LeviRuntime/LeviNative")
    set_description("LeviNative service headers and data library SDK for LeviLamina plugins")
    set_license("GPL-3.0")
    local base = "https://github.com/LeviRuntime/LeviNative/releases/download/v$(version)/"
    for _, side in ipairs({ "server", "client" }) do
        add_urls(base .. "levinative-sdk-" .. side .. "-windows-x64.zip", { alias = side })
    end
    add_configs("target_type", { default = "server", type = "string", values = { "server", "client" } })
    add_versionfiles("versions.txt")

    on_load(function(package)
        package:add("deps", "levinativedata " .. package:version_str(), { system = false })
        local side = package:config("target_type")
        assert(package:sourcehash(side), "Missing LeviNative SDK checksum for " .. side)
        for _, url in ipairs(package:urls()) do
            if package:url_alias(url) == side then
                package:urls_set({ url })
                return
            end
        end
        raise("Missing LeviNative SDK URL for " .. side)
    end)

    on_install(function(package)
        os.cp("*", package:installdir())
    end)
