set_project("LLLayerRidge")
set_xmakever("3.1.1")
set_allowedplats("windows")
set_allowedarchs("x64")
set_languages("cxx20")
set_toolchains("clang-cl")
set_exceptions("cxx")
set_runtimes("MD")
add_cxxflags("/W4", "/utf-8", {tools = {"clang_cl", "cl"}})
add_rules("mode.debug", "mode.release")

option("target_type")
    set_default("client")
    set_values("server", "client")
    set_showmenu(true)
    set_description("LeviLamina platform")
option_end()

option("with_bedrock")
    set_default(false)
    set_showmenu(true)
    set_description("Build and package the LeviLamina DLL")
option_end()

add_requires("nlohmann_json v3.12.0", "stb 2025.03.14")
add_requires("sqlite3 3.54.0+100", "zstd v1.5.7", "zlib v1.3.2", "snappy 1.2.2")
add_requires("lmdb 0.9.31")

if has_config("with_bedrock") then
    add_repositories("levimc-repo https://github.com/LiteLDev/xmake-repo.git")
    add_requires("levilamina 26.60.9", {configs = {target_type = get_config("target_type")}})
    add_requires("levibuildscript 0.6.2")
    add_requires("glm 1.0.1")
end

rule("hlsl_dxc")
    before_build(function (target)
        import("core.project.config")
        import("core.project.depend")
        import("lib.detect.find_tool")

        local dxc = os.getenv("DXC_PATH")
        if dxc then
            assert(os.isfile(dxc), "DXC_PATH must point to dxc.exe: " .. dxc)
        else
            local kits = os.getenv("WindowsSdkDir") or
                path.join(os.getenv("ProgramFiles(x86)") or "C:/Program Files (x86)", "Windows Kits", "10")
            local version = config.get("vs_sdkver") or "10.0.26100.0"
            dxc = path.join(kits, "bin", version, "x64", "dxc.exe")
            if not os.isfile(dxc) then
                local versions = os.dirs(path.join(kits, "bin", "10.*"))
                table.sort(versions, function (a, b) return a > b end)
                for _, directory in ipairs(versions) do
                    local candidate = path.join(directory, "x64", "dxc.exe")
                    if os.isfile(candidate) then
                        dxc = candidate
                        break
                    end
                end
            end
            if not os.isfile(dxc) then
                local tool = find_tool("dxc")
                assert(tool, "Windows SDK x64 dxc.exe is required. Set DXC_PATH to its full path.")
                dxc = tool.program
            end
        end

        local root = os.projectdir()
        local output = path.join(root, "build", "generated", "shaders")
        os.mkdir(output)
        local shaders = {
            {source = "lod_bounds", stage = "vs", entry = "VSMain", name = "lod_bounds_vs"},
            {source = "lod_opaque", stage = "vs", entry = "VSMain", name = "lod_opaque_vs"},
            {source = "lod_opaque", stage = "ps", entry = "PSShaderpackWater", name = "lod_shaderpack_water_ps"},
            {source = "lod_opaque", stage = "ps", entry = "PSShaderpack", name = "lod_shaderpack_ps"},
            {source = "lod_opaque", stage = "ps", entry = "PSOpaque", name = "lod_opaque_ps"},
            {source = "lod_opaque", stage = "ps", entry = "PSTransparent", name = "lod_transparent_ps"},
            {source = "clear_depth_probe", stage = "vs", entry = "VSMain", name = "clear_depth_probe_vs"},
            {source = "clear_depth_probe", stage = "ps", entry = "PSMain", name = "clear_depth_probe_ps"},
            {source = "lod_composite", stage = "vs", entry = "VSMain", name = "lod_composite_vs"},
            {source = "lod_composite", stage = "vs", entry = "VSMainFarDepth", name = "lod_composite_far_vs"},
            {source = "lod_composite", stage = "ps", entry = "PSMain", name = "lod_composite_ps"},
            {source = "lod_composite", stage = "ps", entry = "PSMainHwDepth", name = "lod_composite_hwdepth_ps"},
            {source = "lod_composite", stage = "ps", entry = "PSMain", name = "v2_composite_ps", define = "V2_SUN_SHADOWS"},
            {source = "lod_composite", stage = "ps", entry = "PSMainHwDepth", name = "v2_composite_hwdepth_ps", define = "V2_SUN_SHADOWS"},
            {source = "lod_composite", stage = "ps", entry = "PSMainHwFarDepth", name = "v2_composite_far_ps", define = "V2_SUN_SHADOWS"},
            {source = "v2_quad_render", stage = "ps", entry = "PSOpaque", name = "v2_sun_opaque_ps", define = "WRITE_SUN_MASK"},
            {source = "v2_quad_render", stage = "ps", entry = "PSCutout", name = "v2_sun_cutout_ps", define = "WRITE_SUN_MASK"},
            {source = "v2_quad_render", stage = "ps", entry = "PSWater", name = "v2_sun_water_ps", define = "WRITE_SUN_MASK"},
            {source = "v2_hiz", stage = "cs", entry = "CSHiZTiles", name = "v2_hiz_copy_cs"},
            {source = "v2_hiz", stage = "cs", entry = "CSHiZCaptureHalf", name = "v2_hiz_capture_cs"},
            {source = "v2_hiz", stage = "cs", entry = "CSHiZCaptureHalfOnly", name = "v2_hiz_capture_half_cs"},
            {source = "v2_hiz", stage = "cs", entry = "CSHiZFilterHalf", name = "v2_hiz_filter_cs"},
            {source = "v2_hiz", stage = "cs", entry = "CSHiZTail", name = "v2_hiz_reduce_cs"},
            {source = "v2_atlas_upload", stage = "cs", entry = "CSScatterAtlas", name = "v2_atlas_upload_cs"},
            {source = "v2_atlas_upload", stage = "cs", entry = "CSScatterAtlas", name = "v2_atlas_upload_wide_cs", define = "ATLAS_WIDE"},
            {source = "v2_sun_shadow", stage = "cs", entry = "CSHalfSunShadow", name = "v2_sun_shadow_cs"},
            {source = "v2_hierarchy_filter", stage = "cs", entry = "CSPrepareDispatch", name = "v2_hierarchy_prep_cs"},
            {source = "v2_hierarchy_filter", stage = "cs", entry = "CSHierarchyStep", name = "v2_hierarchy_step_cs"},
            {source = "v2_select_cull", stage = "cs", entry = "CSSelectAndCull", name = "v2_select_cull_cs"},
            {source = "v2_select_cull", stage = "cs", entry = "CSSelectPhase1", name = "v2_select_phase1_cs"},
            {source = "v2_select_cull", stage = "cs", entry = "CSMeshDispatch", name = "v2_mesh_dispatch_cs"},
            {source = "v2_quad_render", stage = "vs", entry = "VSMain", name = "v2_quad_vs"},
            {source = "v2_quad_mesh", stage = "as", sm = "6_5", entry = "ASMain", name = "v2_quad_as"},
            {source = "v2_quad_mesh", stage = "ms", sm = "6_5", entry = "MSMain", name = "v2_quad_ms"},
            {source = "v2_quad_render", stage = "ps", entry = "PSOpaque", name = "v2_quad_opaque_ps"},
            {source = "v2_quad_render", stage = "ps", entry = "PSCutout", name = "v2_quad_cutout_ps"},
            {source = "v2_quad_render", stage = "ps", entry = "PSWater", name = "v2_quad_water_ps"},
            {source = "v2_quad_render", stage = "ps", entry = "PSTranslucent", name = "v2_quad_translucent_ps"},
            {source = "v2_quad_render", stage = "ps", entry = "PSShaderpackOpaque", name = "v2_quad_shaderpack_opaque_ps"},
            {source = "v2_quad_render", stage = "ps", entry = "PSShaderpackEdge", name = "v2_quad_shaderpack_edge_ps"},
            {source = "v2_quad_render", stage = "ps", entry = "PSShaderpackCutout", name = "v2_quad_shaderpack_cutout_ps"},
            {source = "v2_quad_render", stage = "ps", entry = "PSShaderpackWater", name = "v2_quad_shaderpack_water_ps"},
            {source = "v2_quad_render", stage = "vs", entry = "VSArke", name = "v2_quad_arke_vs"},
            {source = "v2_quad_render", stage = "vs", entry = "VSArkeRadial", name = "v2_quad_arke_radial_vs"},
            {source = "v2_quad_render", stage = "ps", entry = "PSArkeOpaque", name = "v2_quad_arke_opaque_ps"},
            {source = "v2_quad_render", stage = "ps", entry = "PSArkeCutout", name = "v2_quad_arke_cutout_ps"},
            {source = "v2_quad_render", stage = "ps", entry = "PSArkeEdge", name = "v2_quad_arke_edge_ps"},
            {source = "v2_quad_render", stage = "ps", entry = "PSArkeAlpha", name = "v2_quad_arke_alpha_ps"},
            {source = "v2_quad_mesh", stage = "ms", sm = "6_5", entry = "MSMainArke", name = "v2_quad_arke_ms"},
            {source = "v2_quad_mesh", stage = "ms", sm = "6_5", entry = "MSMainArkeRadial", name = "v2_quad_arke_radial_ms"},
            {source = "v2_quad_render", stage = "vs", entry = "VSArkeOcclusion", name = "v2_arke_occlusion_vs"},
            {source = "v2_quad_render", stage = "ps", entry = "PSArkeOcclusion", name = "v2_arke_occlusion_ps"},
        }
        for _, item in ipairs(shaders) do
            local source = path.join(root, "src", "lod_render_d3d12", "shaders", item.source .. ".hlsl")
            local header = path.join(output, item.name .. ".hpp")
            local inputs = {source, dxc, path.join(root, "xmake.lua")}
            if item.source == "v2_select_cull" or item.source == "v2_hierarchy_filter" then
                table.insert(inputs, path.join(path.directory(source), "cull_common.hlsli"))
            end
            if item.source == "v2_select_cull" or item.source == "v2_quad_mesh" then
                table.insert(inputs, path.join(path.directory(source), "mesh_dispatch.hlsli"))
            end
            if item.source == "v2_quad_render" or item.source == "lod_composite" or item.source == "v2_sun_shadow" then
                table.insert(inputs, path.join(path.directory(source), "terrain_fog.hlsli"))
            end
            depend.on_changed(function ()
                local dxil = path.join(output, item.name .. ".dxil")
                local profile = item.stage .. "_" .. (item.sm or "6_0")
                local args = {"-T", profile, "-E", item.entry, "-HV", "2021",
                    "-Ges", "-WX", "-O3", "-Qstrip_debug", "-Qstrip_reflect",
                    "-Fo", dxil, "-Fh", header, "-Vn", "horizon_" .. item.name, source}
                if item.define then table.insert(args, 1, "-D" .. item.define .. "=1") end
                os.vrunv(dxc, args)
            end, {
                dependfile = target:dependfile(header),
                files = inputs,
                lastmtime = os.mtime(header),
                changed = not os.isfile(header) or target:is_rebuilt()
            })
        end
    end)
rule_end()

target("lod_core")
    add_packages("nlohmann_json", "stb")
    set_kind("static")
    add_files("src/lod_core/src/*.cpp")
    add_headerfiles("src/lod_core/include/(horizon/lod_core/*.hpp)")
    add_includedirs("src/lod_core/include", {public = true})
target_end()

target("lod_storage")
    set_kind("static")
    add_deps("lod_core", {public = true})
    add_packages("sqlite3", "zstd", "lmdb", {public = true})
    add_files("src/lod_storage/src/*.cpp")
    add_headerfiles("src/lod_storage/include/(horizon/lod_storage/*.hpp)")
    add_includedirs("src/lod_storage/include", {public = true})
    add_includedirs("src")
target_end()

target("leveldb_importer")
    set_kind("static")
    add_deps("lod_core", "lod_storage", {public = true})
    add_packages("zlib", "snappy", {public = true})
    add_files("src/leveldb_importer/src/*.cpp")
    add_headerfiles("src/leveldb_importer/include/(horizon/leveldb_importer/*.hpp)")
    add_includedirs("src/leveldb_importer/include", {public = true})
    add_includedirs("src")
target_end()

target("lod_engine")
    set_kind("static")
    add_deps("lod_core", "lod_storage", "leveldb_importer", {public = true})
    add_files("src/lod_engine/src/*.cpp")
    add_headerfiles("src/lod_engine/include/(horizon/lod_engine/*.hpp)")
    add_includedirs("src/lod_engine/include", {public = true})
target_end()

target("lod_engine_tests")
    set_rundir(os.projectdir())
    set_kind("binary")
    add_deps("lod_engine")
    add_files("tests/lod_engine/main.cpp")
target_end()

target("pre_generation_path_tests")
    set_kind("binary")
    add_files("tests/pre_generation/path_test.cpp")
target_end()

target("localization_tests")
    set_kind("binary")
    set_languages("c++20")
    add_files("tests/localization/main.cpp", "src/mc_adapter/v26_60_9/game_language.cpp",
              "src/mc_adapter/v26_60_9/translation_*.cpp")
    add_includedirs("src/mc_adapter/v26_60_9")
target_end()

target("lod_shaders")
    set_kind("phony")
    set_default(false)
    set_policy("build.fence", true)
    add_rules("hlsl_dxc")
target_end()

target("lod_render_d3d12")
    set_kind("static")
    add_deps("lod_shaders")
    add_deps("lod_core", {public = true})
    add_files("src/lod_render_d3d12/src/*.cpp")
    add_headerfiles("src/lod_render_d3d12/include/(horizon/lod_render_d3d12/*.hpp)")
    add_includedirs("src/lod_render_d3d12/include", {public = true})
    add_includedirs("build/generated/shaders")
    add_defines("WIN32_LEAN_AND_MEAN", "NOMINMAX", {public = true})
    add_syslinks("d3d12", "dxgi", {public = true})
target_end()

target("rd_bridge_probe")
    set_kind("static")
    add_deps("lod_core", {public = true})
    add_files("src/rd_bridge/probe/frame_probe.cpp", "src/rd_bridge/probe/d3d12_topology_probe.cpp",
        "src/rd_bridge/probe/d3d12_capture.cpp")
    add_headerfiles("src/(rd_bridge/probe/*.hpp)")
    add_includedirs("src", {public = true})
    add_packages("nlohmann_json", {public = true})
    add_defines("WIN32_LEAN_AND_MEAN", "NOMINMAX")
    add_syslinks("d3d12", "dxgi", "user32", {public = true})
target_end()

target("lod_core_tests")
    set_rundir(os.projectdir())
    set_kind("binary")
    add_deps("lod_core", "rd_bridge_probe")
    add_files("tests/lod_core/main.cpp")
target_end()

target("d3d12_probe_tests")
    set_kind("binary")
    add_deps("rd_bridge_probe")
    add_defines("WIN32_LEAN_AND_MEAN", "NOMINMAX")
    add_includedirs("src/lod_render_d3d12/include")
    add_files("tests/d3d12_probe/main.cpp")
target_end()

target("lod_storage_tests")
    set_kind("binary")
    add_deps("leveldb_importer")
    add_files("tests/lod_storage/main.cpp")
target_end()

target("lod_viewer")
    set_kind("binary")
    add_deps("lod_core", "lod_render_d3d12", "leveldb_importer", "lod_engine")
    add_syslinks("d3d12", "dxgi", "user32", "gdi32", "ole32", "windowscodecs")
    add_files("apps/lod_viewer/main.cpp")
target_end()

target("rd_bridge_live")
    set_kind("static")
    add_deps("lod_shaders")
    add_deps("lod_render_d3d12", "rd_bridge_probe", {public = true})
    add_files("src/rd_bridge/live/*.cpp")
    add_headerfiles("src/(rd_bridge/live/*.hpp)")
    add_includedirs("build/generated/shaders")
    add_includedirs("src", {public = true})
    add_syslinks("d3d12", "dxgi", "user32")
    add_defines("WIN32_LEAN_AND_MEAN", "NOMINMAX")
target_end()

target("rd_bridge_live_tests")
    set_kind("binary")
    add_deps("rd_bridge_live", "lod_render_d3d12", "lod_core", "lod_engine")
    add_syslinks("d3d12", "dxgi", "d3dcompiler")
    add_files("tests/rd_bridge_live/main.cpp", "src/mc_adapter/v26_60_9/client_config.cpp",
              "src/mc_adapter/v26_60_9/game_language.cpp", "src/mc_adapter/v26_60_9/translation_*.cpp")
target_end()

target("lllayerridge")
    local mod_version = "0.1.3"
    set_kind("shared")
    set_symbols("debug")
    set_enabled(has_config("with_bedrock"))
    on_load(function (target)
        import("core.project.config")
        if config.get("with_bedrock") then
            assert(config.get("target_type") == "client", "LLLayerRidge requires --target_type=client.")
        end
    end)
    if has_config("with_bedrock") then
        set_languages("cxx23")
        add_rules("@levibuildscript/linkrule")
        add_rules("@levibuildscript/modpacker", {
            modName = "LLLayerRidge",
            modFile = "lllayerridge.dll",
            modVersion = mod_version
        })
        add_packages("levilamina", "levibuildscript", "glm", "nlohmann_json")
        add_deps("rd_bridge_probe", "rd_bridge_live", "lod_engine")
        add_defines("UNICODE", "_UNICODE")
        add_cxxflags("-Wno-microsoft-cast", "-Wno-invalid-offsetof", "-Wno-overloaded-virtual",
            "-Wno-ignored-qualifiers", "-Wno-missing-field-initializers", "-Wno-pragma-system-header-outside-header",
            {tools = {"clang_cl"}})
        add_defines('HORIZON_VERSION="' .. mod_version .. '"')
        add_includedirs("third_party/tessera")
        add_shflags("/PDBALTPATH:%_PDB%", {force = true})
        add_syslinks("user32", "gdi32")
        add_files("src/mc_adapter/v26_60_9/*.cpp")
        add_headerfiles("src/mc_adapter/v26_60_9/*.hpp", "src/rd_bridge/**.hpp")
    end
target_end()
