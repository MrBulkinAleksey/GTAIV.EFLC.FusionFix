newoption {
    trigger     = "with-version",
    value       = "STRING",
    description = "Current version",
}

-- The folder a project is deployed to, and the game it is started from when debugging,
-- is the path of one machine and does not belong in the repository. It is read from a
-- `.env` file next to this script, which is not tracked by git and holds one
-- `<KEY>=<folder>` line per game (quotes and a trailing slash are optional), see the
-- readme. A project whose key is missing is not deployed at all.
local envkeys = nil
function envdir(key)
   if not envkeys then
      envkeys = {}
      local text = io.readfile(path.join(_SCRIPT_DIR, ".env")) or ""
      for line in text:gmatch("[^\r\n]+") do
         local k, v = line:match("^%s*([%w_]+)%s*=%s*(.-)%s*$")
         if k and v ~= "" then
            v = v:gsub('^"', ""):gsub('"$', ""):gsub("^'", ""):gsub("'$", "")
            envkeys[k] = v
         end
      end
   end

   local value = envkeys[key]
   if not value then return nil end

   value = value:gsub("[%s\\/]+$", "")
   if value == "" then return nil end

   return path.translate(value)
end

local major = os.date("%d")
local minor = os.date("%m")
local build = os.date("%Y")
local revision = os.date("%H") .. os.date("%M")

if _OPTIONS["with-version"] then
   local t = {}
   for i in _OPTIONS["with-version"]:gmatch("([^.]+)") do
      t[#t + 1], _ = i:gsub("%D+", "")
   end
   while #t < 4 do t[#t + 1] = 0 end
   major    = math.min(tonumber(t[1]), 255)
   minor    = math.min(tonumber(t[2]), 255)
   build    = math.min(tonumber(t[3]), 65535)
   revision = math.min(tonumber(t[4]), 65535)
end

local githash = ""
local f = io.popen("git rev-parse --short HEAD")
if f then
   githash = f:read("*a"):gsub("%s+", "")
   f:close()
end

local productVersion = major .. "." .. minor .. "." .. build .. "." .. revision
if githash ~= "" then
   productVersion = productVersion .. "-" .. githash
end

os.mkdir("build")
local versionHeader = table.concat({
   "#pragma once",
   "#define rsc_FileVersion_MAJOR " .. major,
   "#define rsc_FileVersion_MINOR " .. minor,
   "#define rsc_FileVersion_BUILD " .. build,
   "#define rsc_FileVersion_REVISION " .. revision,
   "#define rsc_FileVersion \"" .. major .. "." .. minor .. "." .. build .. "\"",
   "#define rsc_ProductVersion \"" .. productVersion .. "\"",
   "#define rsc_GitSHA1 \"" .. githash .. "\"",
   "#define rsc_GitSHA1W L\"" .. githash .. "\"",
   ""
}, "\n")
if io.readfile("build/version_generated.h") ~= versionHeader then
   io.writefile("build/version_generated.h", versionHeader)
end

workspace "GTAIV.EFLC.FusionFix"
   configurations { "Release", "Debug" }
   architecture "x86"
   location "build"
   cppdialect "C++latest"
   kind "SharedLib"
   language "C++"
   targetdir "bin/%{cfg.buildcfg}"
   targetextension ".asi"
   buildoptions { "/dxifcInlineFunctions- /Zc:__cplusplus /utf-8" }
   staticruntime "On"
   characterset ("Unicode")
   multiprocessorcompile ("On")
   startproject "GTAIV.EFLC.FusionFix"

   resdefines { "rsc_CompanyName=\"GTAIV.EFLC.FusionFix\"" }
   resdefines { "rsc_LegalCopyright=\"GPL-3.0 license\""}
   resdefines { "rsc_InternalName=\"%{prj.name}\"", "rsc_ProductName=\"%{prj.name}\"", "rsc_OriginalFilename=\"%{cfg.buildtarget.name}\"" }
   resdefines { "rsc_FileDescription=\"GTAIV.EFLC.FusionFix\"" }
   resdefines { "rsc_UpdateUrl=\"https://github.com/ThirteenAG/GTAIV.EFLC.FusionFix\"" }

   resincludedirs { "source/resources", "build" }

   defines { "_CRT_SECURE_NO_WARNINGS" }

   includedirs { "source" }
   includedirs { "source/includes" }
   includedirs { "source/helper/include" }
   includedirs { "source/ledsdk" }
   includedirs { "source/dxsdk" }
   libdirs { "source/ledsdk" }
   libdirs { "source/dxsdk" }
   files { "source/**.h", "source/*.hpp", "source/*.cpp", "source/*.hxx", "source/**.ixx" }
   files { "source/nightshadows/*.hpp", "source/nightshadows/*.inl" }
   files { "source/resources/Versioninfo.rc" }
   files { "source/resources/Shaders.rc" }
   files { "source/resources/LODLights.rc" }
   files { "source/resources/snow/*.rc" }
   files { "source/resources/temporal/*.rc" }
   files { "source/resources/hdr/*.rc" }
   links { "LogitechLEDLib.lib" }

   includedirs { "external/injector/safetyhook/include" }
   includedirs { "external/injector/zydis" }
   includedirs { "external/hooking" }
   includedirs { "external/injector/include" }
   includedirs { "external/inireader" }
   includedirs { "external/Vulkan-Headers/include" }
   includedirs { "external/modupdater/dist" }
   includedirs { "source/gxt/src" }
   libdirs { "external/modupdater/dist" }
   files { "external/hooking/Hooking.Patterns.h", "external/hooking/Hooking.Patterns.cpp" }
   files { "external/injector/safetyhook/include/**.hpp", "external/injector/safetyhook/src/**.cpp" }
   files { "external/injector/zydis/**.h", "external/injector/zydis/**.c" }
   files { "source/gxt/src/**.h", "source/gxt/src/**.cpp" }
   files { "data/plugins/*.ini" }

   filter "configurations:Debug"
      defines { "DEBUG" }
      symbols "On"
      links { "libmodupdater_debug_win32.lib" }

   filter "configurations:Release"
      defines { "NDEBUG" }
      optimize "On"
      links { "libmodupdater_release_win32.lib" }

project "GTAIV.EFLC.FusionFix"
   targetdir "bin"

   -- Only the ASI embeds these files. Workspace commands let the installer,
   -- tests and proxy overwrite the same outputs concurrently under MSBuild -m.
   local function compileShader(source, profile, entry, output, options)
      return string.format('"../source/dxsdk/lib/x86/fxc.exe" /T %s /nologo /E %s%s /Fo "../source/resources/%s" "../source/resources/%s" || exit /b 1',
         profile, entry, options and (" " .. options) or "", output, source)
   end

   prebuildcommands {
      -- Package the default D3D9 effects beside their configurable sources.
      "for %%f in (\"..\\source\\resources\\*.fx\") do (\"..\\source\\dxsdk\\lib\\x86\\fxc.exe\" /T fx_2_0 /nologo /Fo \"%%~dpnf.fxo\" \"%%~ff\" || exit /b 1)",
      "for /R \"../source/resources/snow/\" %%f in (*.ps) do (\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E main /Fo \"../source/resources/snow/%%~nfps.pso\" \"%%~ff\" || exit /b 1)",
      "for /R \"../source/resources/snow/\" %%f in (*.vs) do (\"../source/dxsdk/lib/x86/fxc.exe\" /T vs_3_0 /nologo /E main /Fo \"../source/resources/snow/%%~nfvs.vso\" \"%%~ff\" || exit /b 1)",

      -- Compile HLSL shaders to .pso/.vso (output to ../source/resources/)
      compileShader("SunShafts_PS.hlsl", "ps_3_0", "SSDraw", "SSDraw_PS.pso"),
      compileShader("SunShafts_PS.hlsl", "ps_3_0", "SSPrepass", "SSPrepass_PS.pso"),
      compileShader("SunShafts_PS.hlsl", "ps_3_0", "SSAdd", "SSAdd_PS.pso"),
      compileShader("FXAA3_11.h", "ps_3_0", "ApplyFXAA", "FxaaPS.pso"),
      compileShader("SMAA.hlsl", "ps_3_0", "DX9_SMAALumaEdgeDetectionPS", "SMAA_EdgeDetection.pso"),
      compileShader("SMAA.hlsl", "ps_3_0", "DX9_SMAABlendingWeightCalculationPS", "SMAA_BlendingWeightsCalculation.pso"),
      compileShader("SMAA.hlsl", "ps_3_0", "DX9_SMAANeighborhoodBlendingPS", "SMAA_NeighborhoodBlending.pso"),
      compileShader("SMAA.hlsl", "ps_3_0", "DX9_SMAANeighborhoodBlendingHDRPS", "SMAA_NeighborhoodBlendingHDR.pso"),
      compileShader("SMAA.hlsl", "vs_3_0", "DX9_SMAAEdgeDetectionVS", "SMAA_EdgeDetectionVS.vso"),
      compileShader("SMAA.hlsl", "vs_3_0", "DX9_SMAABlendingWeightCalculationVS", "SMAA_BlendingWeightsCalculationVS.vso"),
      compileShader("SMAA.hlsl", "vs_3_0", "DX9_SMAANeighborhoodBlendingVS", "SMAA_NeighborhoodBlendingVS.vso"),
      compileShader("CAS.hlsl", "ps_3_0", "ApplyCAS", "CAS_PS.pso"),
      compileShader("CAS.hlsl", "ps_3_0", "ApplyCASMasked", "CASMasked_PS.pso"),
      compileShader("CAS.hlsl", "ps_3_0", "ApplyCASRendered", "CASRendered_PS.pso"),
      compileShader("CAS.hlsl", "ps_3_0", "ApplyCASMaskedSDR", "CASMaskedSDR_PS.pso"),
      compileShader("CAS.hlsl", "ps_3_0", "ApplyCASRenderedSDR", "CASRenderedSDR_PS.pso"),
      compileShader("CAS.hlsl", "ps_3_0", "ApplyCASUnmasked", "CASUnmasked_PS.pso"),

      -- Temporal anti-aliasing
      compileShader("temporal/Temporal.hlsl", "vs_3_0", "VS_VelocityRigid", "temporal/VelocityRigid.vso"),
      compileShader("temporal/Temporal.hlsl", "vs_3_0", "VS_VelocityWheel", "temporal/VelocityWheel.vso"),
      compileShader("temporal/Temporal.hlsl", "vs_3_0", "VS_VelocitySingleBone", "temporal/VelocitySingleBone.vso"),
      compileShader("temporal/Temporal.hlsl", "vs_3_0", "VS_VelocitySkinned", "temporal/VelocitySkinned.vso"),
      compileShader("temporal/Temporal.hlsl", "ps_3_0", "PS_Velocity", "temporal/Velocity.pso"),
      compileShader("temporal/Temporal.hlsl", "ps_3_0", "PS_CameraMotion", "temporal/CameraMotion.pso"),
      compileShader("temporal/Temporal.hlsl", "ps_3_0", "PS_CameraMotion", "temporal/CameraMotionDepth.pso", "/D WRITE_SCENE_DEPTH=1"),
      compileShader("temporal/Temporal.hlsl", "ps_3_0", "PS_TemporalResolve", "temporal/TemporalResolve.pso"),
      compileShader("temporal/Temporal.hlsl", "ps_3_0", "PS_TemporalResolve", "temporal/TemporalInPlace.pso", "/D RESOLVE_IN_PLACE=1"),
      compileShader("temporal/Temporal.hlsl", "ps_3_0", "PS_OpaqueLuma", "temporal/OpaqueLuma.pso"),
      compileShader("temporal/Temporal.hlsl", "ps_3_0", "PS_Reactive", "temporal/Reactive.pso"),
      compileShader("temporal/Temporal.hlsl", "ps_3_0", "PS_RainLayer", "temporal/RainLayer.pso"),
      compileShader("temporal/Temporal.hlsl", "ps_3_0", "PS_RainComposite", "temporal/RainComposite.pso"),
      compileShader("temporal/Temporal.hlsl", "ps_3_0", "PS_SteadyDepth", "temporal/SteadyDepth.pso"),
      compileShader("temporal/Temporal.hlsl", "vs_3_0", "VS_PlayerShadowRigid", "temporal/PlayerShadowRigid.vso"),
      compileShader("temporal/Temporal.hlsl", "vs_3_0", "VS_PlayerShadowSkinned", "temporal/PlayerShadowSkinned.vso"),
      compileShader("temporal/Temporal.hlsl", "ps_3_0", "PS_PlayerShadow", "temporal/PlayerShadow.pso"),

      -- Final SDR and HDR output
      compileShader("hdr/HDR.hlsl", "ps_3_0", "PS_SDROutput", "hdr/SDROutput.pso"),
      compileShader("hdr/HDR.hlsl", "ps_3_0", "PS_HDROutput", "hdr/HDROutput.pso"),
   }

   local gamedir = envdir("GTAIV_DIR")
   if gamedir then
      local plugins = gamedir .. "\\plugins"
      -- Only the built .asi is deployed: the contents of `data` are put in place by the
      -- installer, and a build copying them over a game folder would overwrite the files
      -- of an installed mod with the ones of the working tree. A plugin that is already
      -- installed is replaced, a folder that does not have one is left alone.
      postbuildcommands {
         "if exist \"" .. plugins .. "\\$(TargetFileName)\" copy /y \"$(TargetPath)\" \"" .. plugins .. "\\\"",
      }
      debugdir (gamedir)
      debugcommand (gamedir .. "\\GTAIV.exe")
   end

project "GTAIV.EFLC.FusionFixInstaller"
   kind "WindowedApp"
   language "C++"
   targetdir "bin/%{cfg.buildcfg}"
   targetextension ".exe"
   staticruntime "On"

   files { "installer/*.rc" }
   files { "installer/main.cpp" }
   removefiles { "source/**" }
   removefiles { "external/**" }
   files { "source/resources/Versioninfo.rc" }

   filter "configurations:Debug"
      defines { "DEBUG" }
      symbols "On"

   filter "configurations:Release"
      defines { "NDEBUG" }
      optimize "On"

-- Tests of the logic that needs no game (tests/*.cpp on the headers in source), run by CI after the build.
-- Built under build/tests so the packages never take it.
project "GTAIV.EFLC.FusionFix.Tests"
   kind "ConsoleApp"
   language "C++"
   targetdir "build/tests/%{cfg.buildcfg}"
   targetextension ".exe"
   staticruntime "On"

   removefiles { "source/**" }
   removefiles { "external/**" }
   removefiles { "data/**" }
   files { "tests/*.hpp", "tests/*.cpp" }

   filter "configurations:Debug"
      defines { "DEBUG" }
      symbols "On"

   filter "configurations:Release"
      defines { "NDEBUG" }
      optimize "On"

project "d3d9"
   language "C++"
   targetdir "bin"
   targetextension ".dll"
   staticruntime "On"

   removefiles { "source/**" }
   removefiles { "external/**" }
   files { "source/d3d9/d3d9.def" }
   files { "source/d3d9/d3d9.cpp" }
   files { "source/resources/Versioninfo.rc" }

   filter "configurations:Debug"
      defines { "DEBUG" }
      symbols "On"

   filter "configurations:Release"
      defines { "NDEBUG" }
      optimize "On"

-- 64-bit helper running NVIDIA DLSS and AMD FSR (GTAIV.EFLC.FusionFix.exe, next to the plugin).
-- Visual Studio solutions cannot mix platforms, so it has a solution of its own:
-- build/GTAIV.EFLC.FusionFix.Helper.slnx
workspace "GTAIV.EFLC.FusionFix.Helper"
   configurations { "Release", "Debug" }
   architecture "x86_64"
   location "build"
   cppdialect "C++latest"
   language "C++"
   characterset ("Unicode")
   staticruntime "On"
   -- The NGX static loader is built against the release runtime
   runtime "Release"
   multiprocessorcompile ("On")
   startproject "GTAIV.EFLC.FusionFix.Helper"

   resdefines { "rsc_CompanyName=\"GTAIV.EFLC.FusionFix\"" }
   resdefines { "rsc_LegalCopyright=\"GPL-3.0 license\""}
   resdefines { "rsc_InternalName=\"%{prj.name}\"", "rsc_ProductName=\"%{prj.name}\"", "rsc_OriginalFilename=\"%{cfg.buildtarget.name}\"" }
   resdefines { "rsc_FileDescription=\"GTAIV.EFLC.FusionFix upscaler helper\"" }
   resdefines { "rsc_UpdateUrl=\"https://github.com/ThirteenAG/GTAIV.EFLC.FusionFix\"" }
   defines { "_CRT_SECURE_NO_WARNINGS", "_WINDOWS" }

project "GTAIV.EFLC.FusionFix.Helper"
   kind "WindowedApp"
   targetdir "bin"
   targetname "GTAIV.EFLC.FusionFix"
   targetextension ".exe"
   -- Must not overwrite the plugin's GTAIV.EFLC.FusionFix.pdb in the same folder
   symbolspath "$(OutDir)GTAIV.EFLC.FusionFix.Helper.pdb"

   files { "source/helper/*.cpp", "source/helper/*.hpp", "source/helper/include/renderer/*.hpp", "source/helper/*.inl" }
   files { "source/helper/include/upscaler_protocol.hpp", "source/helper/include/raytracing_scene_protocol.hpp" }
   files { "source/resources/Versioninfo.rc" }

   includedirs { "build" }
   includedirs { "source/helper/include" }
   includedirs { "source/includes" }
   includedirs { "external/dlss/include" }
   includedirs { "external/fidelityfx/api/include" }
   includedirs { "external/fidelityfx/upscalers/include" }
   includedirs { "external/fidelityfx/framegeneration/include" }
   libdirs { "external/dlss/lib/Windows_x86_64/x64" }
   links { "d3d12", "dxgi", "shell32", "nvsdk_ngx_s" }

   prebuildcommands {
      "powershell -NoProfile -ExecutionPolicy Bypass -File \"../source/helper/prepare_nrd.ps1\"",
      "if errorlevel 1 exit /b 1",
      "powershell -NoProfile -ExecutionPolicy Bypass -File \"../source/helper/compile_shaders.ps1\" -SdkDir \"$(WindowsSdkDir)\"",
   }

   local gamedir = envdir("GTAIV_DIR")
   if gamedir then
      local plugins = gamedir .. "\\plugins"
      -- Deployed next to an installed plugin, like the plugin itself
      postbuildcommands {
         "if exist \"" .. plugins .. "\\GTAIV.EFLC.FusionFix.asi\" copy /y \"$(TargetPath)\" \"" .. plugins .. "\\\"",
         "if exist \"" .. plugins .. "\\GTAIV.EFLC.FusionFix.asi\" copy /y \"$(TargetDir)FusionFix.NRD.*\" \"" .. plugins .. "\\\"",
      }
   end

   filter "configurations:Debug"
      defines { "DEBUG" }
      symbols "On"

   filter "configurations:Release"
      defines { "NDEBUG" }
      optimize "On"
      symbols "On"

-- Own FG records on the helper's command list; it does not implement an AMD swapchain.
workspace "GTAIV.EFLC.FusionFix.FrameInterpolation"
   configurations { "Release", "Debug" }
   architecture "x86_64"
   location "build"
   cppdialect "C++20"
   language "C++"
   staticruntime "On"
   characterset "Unicode"
   multiprocessorcompile "On"

project "GTAIV.EFLC.FusionFix.FrameInterpolation"
   kind "SharedLib"
   targetdir "bin"
   targetextension ".dll"
   objdir "build/obj/own-frameinterpolation/%{cfg.buildcfg}"
   defines { "OWN_FI_BUILD", "OWN_FI_NO_PIX", "_WINDOWS", "WIN32_LEAN_AND_MEAN", "NOMINMAX", "_CRT_SECURE_NO_WARNINGS" }
   includedirs { "build/own-frameinterpolation" }
   files {
      "source/frameinterpolation/*.h", "source/frameinterpolation/*.cpp", "source/frameinterpolation/*.hlsl",
      "tools/own-frameinterpolation/*.py", "tools/own-frameinterpolation/*.ps1", "tools/own-frameinterpolation/*.md",
      "external/fidelityfx-src/**.h", "external/fidelityfx-src/**.hpp",
      "external/fidelityfx-src/**.hlsl", "external/fidelityfx-src/provenance.json",
      "external/fidelityfx-src/backend/dx12/ffx_dx12.cpp",
      "external/fidelityfx-src/api/internal/ffx_assert.cpp",
      "external/fidelityfx-src/api/internal/ffx_message.cpp",
      "external/fidelityfx-src/api/internal/ffx_object_management.cpp",
      "external/fidelityfx-src/framegeneration/fsr3/internal/ffx_frameinterpolation.cpp",
      "external/fidelityfx-src/framegeneration/fsr3/internal/ffx_opticalflow.cpp",
   }
   filter "files:**.hlsl"
      buildaction "None"
   filter "files:tools/own-frameinterpolation/**"
      buildaction "None"
   filter {}
   links { "d3d12", "dxgi", "dxguid" }
   prebuildcommands {
      'python "../tools/own-frameinterpolation/verify_sources.py"',
      'python "../tools/own-frameinterpolation/compile_shaders.py" --dxc "%OWN_FI_DXC%"',
   }
   filter "configurations:Debug"
      symbols "On"
      defines { "DEBUG" }
   filter "configurations:Release"
      optimize "Speed"
      defines { "NDEBUG" }
