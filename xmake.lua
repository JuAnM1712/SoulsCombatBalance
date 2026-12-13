-- CommonLibSSE-NG library (downloaded to lib/commonlibsse-ng)
includes("lib/commonlibsse-ng")

set_project("SoulsCombatBalance")
set_version("1.0.0")
set_license("GPL-3.0-or-later")
set_languages("c++23")
set_warnings("allextra")

add_rules("mode.debug", "mode.releasedbg")

target("SoulsCombatBalance")
    add_rules("commonlibsse-ng.plugin", {
        name = "SoulsCombatBalance",
        author = "JuAnM1712",
        description = "Damage multipliers by enemy type"
    })

    add_files("src/**.cpp")
    add_headerfiles("src/**.h")
    add_includedirs("src")
    set_pcxxheader("src/pch.h")
