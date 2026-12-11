set_project("LeviSkull")
set_version("0.0.1")
set_xmakever("3.0.0")
set_allowedplats("windows")
set_allowedarchs("windows|x64")
add_rules("mode.release", "mode.debug")
set_languages("cxx23")
set_toolchains("clang-cl")
set_runtimes("MD")
set_exceptions("cxx")

add_repositories("levimc-repo https://github.com/LiteLDev/xmake-repo.git")
local loader_version = "26.60.14"
add_requires("levilamina " .. loader_version, {configs = {target_type = "server"}})
add_requires("levibuildscript")
package("leviskull-sqlite")
    set_urls("https://sqlite.org/2026/sqlite-amalgamation-3540100.zip")
    add_versions("3.54.1", "0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9")
    add_links("sqlite3")
    on_install("windows", function (package)
        io.writefile("xmake.lua", [[
            set_runtimes("MD")
            target("sqlite3")
                set_kind("static")
                add_files("sqlite3.c")
                add_headerfiles("sqlite3.h")
                add_defines("SQLITE_THREADSAFE=0", "SQLITE_OMIT_LOAD_EXTENSION=1", "SQLITE_DQS=0")
        ]])
        import("package.tools.xmake").install(package)
    end)
package_end()
add_requires("leviskull-sqlite 3.54.1")
add_requires("nlohmann_json 3.12.0")

option("native_pch")
    set_default(true)
    set_showmenu(true)
    set_description("Reuse the LeviLamina SDK headers when compiling the native DLL")
option_end()

local function common()
    add_defines("NOMINMAX", "WIN32_LEAN_AND_MEAN", "_ITERATOR_DEBUG_LEVEL=0")
    add_cxflags("/utf-8")
    add_includedirs("src/common/common", "src/common/windows", "$(builddir)/generated")
end

local function head_mask_config()
    add_configfiles("scripts/HeadMaskConfig.h.in", {filename = "HeadMaskConfig.h", pattern = "@(.-)@"})
    set_configdir("$(builddir)/generated")
    on_load(function (target)
        import("core.base.json")
        local config = assert(json.loadfile(path.join(os.projectdir(), "assets", "head-mask.json")))
        target:set("configvar", "HEAD_MASK_ID", config.id)
        target:set("configvar", "HEAD_MASK_VERSION", config.version)
        target:set("configvar", "HEAD_MASK_MARKER", string.format("%d", config.marker))
        target:set("configvar", "PLACED_HEAD_MARKER", string.format("%d", config.placed_marker))
    end)
end

target("LeviSkull-core")
    set_kind("static")
    common()
    head_mask_config()
    add_files("src/common/common/*.cpp", "src/common/$(plat)/*.cpp")
    add_packages("leviskull-sqlite", "nlohmann_json", {public = true})
    add_syslinks("bcrypt", "ole32", "windowscodecs", "winhttp", {public = true})

target("LeviSkull")
    set_kind("shared")
    add_rules("@levibuildscript/linkrule")
    common()
    add_deps("LeviSkull-core")
    add_packages("levilamina")
    add_defines('LEVISKULL_LOADER_VERSION="' .. loader_version .. '"')
    add_includedirs("src/server/$(plat)")
    add_files("src/server/$(plat)/*.cpp")
    add_cxflags("-Wno-invalid-offsetof", {force = true})
    if has_config("native_pch") then
        set_pcxxheader("src/server/windows/LeviLaminaPch.h")
        -- Limit suppression to diagnostics from xmake's Windows PCH wrapper.
        add_cxflags("-Wno-microsoft-include", "-Wno-pragma-system-header-outside-header", {force = true})
    end
    after_build(function (target)
        local workspace = os.getenv("LEVISKULL_WORKSPACE") or os.projectdir() .. "-local"
        local output = path.join(workspace, "bin", "LeviSkull")
        os.mkdir(output)
        os.cp(target:targetfile(), output)
        os.cp("manifest.json", output)
    end)

target("LeviSkull-tests")
    set_kind("binary")
    set_default(false)
    common()
    add_deps("LeviSkull-core")
    add_defines('LEVISKULL_FIXTURES="' .. path.join(os.projectdir(), "assets/test"):gsub("\\", "/") .. '"')
    add_files("test/common/common/Tests.cpp", "test/common/common/FrameTests.cpp")
    for _, case in ipairs({"messages", "command_access", "orientation", "texture", "packets", "store", "view", "chunks", "sparse_chunks",
        "java", "remote_io", "java_queue", "bedrock_lookup", "bedrock_model", "avatar_wire", "native_appearance", "head_mask",
        "placed_persona", "wear", "equipment", "classic_skin", "classic_animation_wire", "frames", "outbound_wire", "store_format",
        "skin_cache", "chunk_eviction", "wear_selection"}) do
        add_tests(case, {runargs = {case}})
    end

target("LeviSkull-stand-tests")
    set_kind("binary")
    set_default(false)
    common()
    add_deps("LeviSkull-core")
    add_files("test/common/common/StandTests.cpp")
    for _, case in ipairs({"wire", "lifecycle", "overlay", "display", "motion", "fit"}) do
        add_tests(case, {runargs = {case}})
    end
    add_tests("golden", {runargs = {"golden", path.join(os.projectdir(), "assets", "test")}})

target("LeviSkull-bench")
    set_kind("binary")
    set_default(false)
    common()
    add_files("test/common/common/Benchmarks.cpp")
