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

   resdefines { "rsc_FileVersion_MAJOR=" .. major }
   resdefines { "rsc_FileVersion_MINOR=" .. minor }
   resdefines { "rsc_FileVersion_BUILD=" .. build }
   resdefines { "rsc_FileVersion_REVISION=" .. revision }
   resdefines { "rsc_FileVersion=\"" .. major .. "." .. minor .. "." .. build .. "\"" }
   resdefines { "rsc_ProductVersion=\"" .. productVersion .. "\"" }
   resdefines { "rsc_GitSHA1=\"" .. githash .. "\"" }
   resdefines { "rsc_GitSHA1W=L\"" .. githash .. "\"" }

   defines { "_CRT_SECURE_NO_WARNINGS" }

   includedirs { "source" }
   includedirs { "source/includes" }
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

   os.mkdir("shaders/external/gamma/asm")
   os.mkdir("source/resources/shaders/win32_30")

   -- Compile hlsl shaders to .fxo (Output to "../source/resources/shaders/win32_30"). Assembly variants are still output for convenience to "../shaders/external/%shadername%/asm".
   prebuildcommands {
      -- ConsoleGamma
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T fx_2_0 /nologo /Fo \"../source/resources/shaders/win32_30/ConsoleGamma.fxo\" /Fc \"../shaders/external/gamma/asm/ConsoleGamma.asm\" \"../shaders/external/gamma/fx/ConsoleGamma.fx\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T fx_2_0 /nologo /Fo \"../source/resources/shaders/win32_30/ConsoleGamma_Dither.fxo\" /Fc \"../shaders/external/gamma/asm/ConsoleGamma_Dither.asm\" \"../shaders/external/gamma/fx/ConsoleGamma_Dither.fx\"",
    }

   prebuildcommands {
      "for /R \"../source/resources/snow/\" %%f in (*.ps) do (\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E main /Fo \"../source/resources/snow/%%~nfps.pso\" %%f)",
      "for /R \"../source/resources/snow/\" %%f in (*.vs) do (\"../source/dxsdk/lib/x86/fxc.exe\" /T vs_3_0 /nologo /E main /Fo \"../source/resources/snow/%%~nfvs.vso\" %%f)",

      -- Compile HLSL shaders to .pso/.vso (output to ../source/resources/)
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E SSDraw /Fo \"../source/resources/SSDraw_PS.pso\" \"../source/resources/SunShafts_PS.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E SSPrepass /Fo \"../source/resources/SSPrepass_PS.pso\" \"../source/resources/SunShafts_PS.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E SSAdd /Fo \"../source/resources/SSAdd_PS.pso\" \"../source/resources/SunShafts_PS.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E ApplyFXAA /Fo \"../source/resources/FxaaPS.pso\" \"../source/resources/FXAA3_11.h\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E DX9_SMAALumaEdgeDetectionPS /Fo \"../source/resources/SMAA_EdgeDetection.pso\" \"../source/resources/SMAA.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E DX9_SMAABlendingWeightCalculationPS /Fo \"../source/resources/SMAA_BlendingWeightsCalculation.pso\" \"../source/resources/SMAA.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E DX9_SMAANeighborhoodBlendingPS /Fo \"../source/resources/SMAA_NeighborhoodBlending.pso\" \"../source/resources/SMAA.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T vs_3_0 /nologo /E DX9_SMAAEdgeDetectionVS /Fo \"../source/resources/SMAA_EdgeDetectionVS.vso\" \"../source/resources/SMAA.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T vs_3_0 /nologo /E DX9_SMAABlendingWeightCalculationVS /Fo \"../source/resources/SMAA_BlendingWeightsCalculationVS.vso\" \"../source/resources/SMAA.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T vs_3_0 /nologo /E DX9_SMAANeighborhoodBlendingVS /Fo \"../source/resources/SMAA_NeighborhoodBlendingVS.vso\" \"../source/resources/SMAA.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E ApplyCAS /Fo \"../source/resources/CAS_PS.pso\" \"../source/resources/CAS.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E ApplyCASMasked /Fo \"../source/resources/CASMasked_PS.pso\" \"../source/resources/CAS.hlsl\"",

      -- Temporal anti-aliasing
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T vs_3_0 /nologo /E VS_VelocityRigid /Fo \"../source/resources/temporal/VelocityRigid.vso\" \"../source/resources/temporal/Temporal.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T vs_3_0 /nologo /E VS_VelocitySkinned /Fo \"../source/resources/temporal/VelocitySkinned.vso\" \"../source/resources/temporal/Temporal.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E PS_Velocity /Fo \"../source/resources/temporal/Velocity.pso\" \"../source/resources/temporal/Temporal.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T vs_3_0 /nologo /E VS_BoneWrite /Fo \"../source/resources/temporal/BoneWrite.vso\" \"../source/resources/temporal/Temporal.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E PS_BoneWrite /Fo \"../source/resources/temporal/BoneWrite.pso\" \"../source/resources/temporal/Temporal.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E PS_CameraMotion /Fo \"../source/resources/temporal/CameraMotion.pso\" \"../source/resources/temporal/Temporal.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E PS_TemporalResolve /Fo \"../source/resources/temporal/TemporalResolve.pso\" \"../source/resources/temporal/Temporal.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E PS_OpaqueLuma /Fo \"../source/resources/temporal/OpaqueLuma.pso\" \"../source/resources/temporal/Temporal.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E PS_Reactive /Fo \"../source/resources/temporal/Reactive.pso\" \"../source/resources/temporal/Temporal.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E PS_RainLayer /Fo \"../source/resources/temporal/RainLayer.pso\" \"../source/resources/temporal/Temporal.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E PS_RainComposite /Fo \"../source/resources/temporal/RainComposite.pso\" \"../source/resources/temporal/Temporal.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E PS_SteadyDepth /Fo \"../source/resources/temporal/SteadyDepth.pso\" \"../source/resources/temporal/Temporal.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T vs_3_0 /nologo /E VS_PlayerShadowRigid /Fo \"../source/resources/temporal/PlayerShadowRigid.vso\" \"../source/resources/temporal/Temporal.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T vs_3_0 /nologo /E VS_PlayerShadowSkinned /Fo \"../source/resources/temporal/PlayerShadowSkinned.vso\" \"../source/resources/temporal/Temporal.hlsl\"",
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E PS_PlayerShadow /Fo \"../source/resources/temporal/PlayerShadow.pso\" \"../source/resources/temporal/Temporal.hlsl\"",

      -- HDR output
      "\"../source/dxsdk/lib/x86/fxc.exe\" /T ps_3_0 /nologo /E PS_HDROutput /Fo \"../source/resources/hdr/HDROutput.pso\" \"../source/resources/hdr/HDR.hlsl\"",
   }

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
   resdefines { "rsc_FileVersion_MAJOR=" .. major }
   resdefines { "rsc_FileVersion_MINOR=" .. minor }
   resdefines { "rsc_FileVersion_BUILD=" .. build }
   resdefines { "rsc_FileVersion_REVISION=" .. revision }
   resdefines { "rsc_FileVersion=\"" .. major .. "." .. minor .. "." .. build .. "\"" }
   resdefines { "rsc_ProductVersion=\"" .. productVersion .. "\"" }
   resdefines { "rsc_GitSHA1=\"" .. githash .. "\"" }
   resdefines { "rsc_GitSHA1W=L\"" .. githash .. "\"" }
   defines { "_CRT_SECURE_NO_WARNINGS", "_WINDOWS" }

project "GTAIV.EFLC.FusionFix.Helper"
   kind "WindowedApp"
   targetdir "bin"
   targetname "GTAIV.EFLC.FusionFix"
   targetextension ".exe"
   -- Must not overwrite the plugin's GTAIV.EFLC.FusionFix.pdb in the same folder
   symbolspath "$(OutDir)GTAIV.EFLC.FusionFix.Helper.pdb"

   files { "source/helper/*.cpp", "source/helper/*.hpp", "source/includes/renderer/*.hpp", "source/helper/*.inl" }
   files { "source/includes/upscaler_protocol.hpp", "source/includes/raytracing_scene_protocol.hpp" }
   files { "source/resources/Versioninfo.rc" }

   includedirs { "build" }
   includedirs { "source/includes" }
   includedirs { "external/dlss/include" }
   includedirs { "external/fidelityfx/api/include" }
   includedirs { "external/fidelityfx/upscalers/include" }
   includedirs { "external/fidelityfx/framegeneration/include" }
   libdirs { "external/dlss/lib/Windows_x86_64/x64" }
   links { "d3d12", "dxgi", "shell32", "nvsdk_ngx_s" }

   prebuildcommands {
      "set \"DXC=dxc.exe\" & for /d %%d in (\"$(WindowsSdkDir)bin\\10.*\") do if exist \"%%~fd\\x64\\dxc.exe\" set \"DXC=%%~fd\\x64\\dxc.exe\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E Skin -O3 -WX -Vn DxrSkinShader -Fh \"../build/dxr_Skin.h\" \"../source/helper/dxrskin.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E Faces -O3 -WX -Vn DxrFacesShader -Fh \"../build/dxr_Faces.h\" \"../source/helper/dxrskin.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E GatherInstances -O3 -WX -Vn DxrGatherInstancesShader -Fh \"../build/dxr_GatherInstances.h\" \"../source/helper/dxrskin.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E ResetTiles -O3 -WX -Vn DxrResetTilesShader -Fh \"../build/dxr_ResetTiles.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E Classify -O3 -WX -Vn DxrClassifyShader -Fh \"../build/dxr_Classify.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E TileArgs -O3 -WX -Vn DxrTileArgsShader -Fh \"../build/dxr_TileArgs.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E Trace -O3 -WX -Vn DxrTraceShader -Fh \"../build/dxr_Trace.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E Trace -O3 -D DXR_DIRECT_TRACE=1 -WX -Vn DxrDirectTraceShader -Fh \"../build/dxr_DirectTrace.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E TraceSorted -O3 -WX -Vn DxrTraceSortedShader -Fh \"../build/dxr_TraceSorted.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E BuildLightGrid -O3 -WX -Vn DxrBuildLightGridShader -Fh \"../build/dxr_BuildLightGrid.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E Trace -O1 -D DXR_COMPACT_TRACE=1 -WX -Vn DxrCompactTraceShader -Fh \"../build/dxr_CompactTrace.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E FillReflection -O3 -WX -Vn DxrFillReflectionShader -Fh \"../build/dxr_FillReflection.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E Temporal -O3 -WX -Vn DxrTemporalShader -Fh \"../build/dxr_Temporal.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E Filter -O3 -WX -Vn DxrFilterShader -Fh \"../build/dxr_Filter.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E TraceGlass -O3 -WX -Vn DxrTraceGlassShader -Fh \"../build/dxr_TraceGlass.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_0 -E PrepareInputs -O3 -WX -Vn PrepareInputsShader -Fh \"../build/PrepareInputs.h\" \"../source/helper/upscaleinputs.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_0 -E SpatialFallback -O3 -WX -Vn SpatialFallbackShader -Fh \"../build/SpatialFallback.h\" \"../source/helper/upscaleinputs.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E UpdateProbes -O3 -WX -Vn DxrUpdateProbesShader -Fh \"../build/dxr_UpdateProbes.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E IntegrateFog -O3 -WX -Vn DxrIntegrateFogShader -Fh \"../build/dxr_IntegrateFog.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E ClassifyWater -O3 -WX -Vn DxrClassifyWaterShader -Fh \"../build/dxr_ClassifyWater.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E TraceWater -O3 -WX -Vn DxrTraceWaterShader -Fh \"../build/dxr_TraceWater.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E TraceLighting -O3 -WX -Vn DxrTraceLightingShader -Fh \"../build/dxr_TraceLighting.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E TraceDiffuseHits -O3 -WX -Vn DxrTraceDiffuseHitsShader -Fh \"../build/dxr_TraceDiffuseHits.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -D DEFERRED_DIFFUSE=1 -E TraceLighting -O3 -WX -Vn DxrShadeLightingShader -Fh \"../build/dxr_ShadeLighting.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E ResolveLighting -O3 -WX -Vn DxrResolveLightingShader -Fh \"../build/dxr_ResolveLighting.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E TraceScene -O3 -WX -Vn DxrTraceSceneShader -Fh \"../build/dxr_TraceScene.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_0 -E BuildRasterHiZ -O3 -WX -Vn DxrBuildRasterHiZShader -Fh \"../build/dxr_BuildRasterHiZ.h\" \"../source/helper/dxrraster.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_0 -E CullScene -O3 -WX -Vn DxrCullSceneShader -Fh \"../build/dxr_CullScene.h\" \"../source/helper/dxrraster.hlsl\"",
      "\"%DXC%\" -nologo -T vs_6_0 -E RasterVS -O3 -WX -Vn DxrRasterVSShader -Fh \"../build/dxr_RasterVS.h\" \"../source/helper/dxrraster.hlsl\"",
      "\"%DXC%\" -nologo -T ps_6_0 -E RasterPS -O3 -WX -Vn DxrRasterPSShader -Fh \"../build/dxr_RasterPS.h\" \"../source/helper/dxrraster.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E ResolveVisibility -D DXR_RASTER=1 -O3 -WX -Vn DxrResolveVisibilityShader -Fh \"../build/dxr_ResolveVisibility.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E ShadeRaster -D DXR_RASTER=1 -O3 -WX -Vn DxrShadeRasterShader -Fh \"../build/dxr_ShadeRaster.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E TraceRasterBounce -D DXR_RASTER=1 -O3 -WX -Vn DxrTraceRasterBounceShader -Fh \"../build/dxr_TraceRasterBounce.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E TraceRasterBounce -D DXR_RASTER=1 -D DXR_SINGLE_BOUNCE=1 -O3 -WX -Vn DxrSingleRasterBounceShader -Fh \"../build/dxr_SingleRasterBounce.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E ClassifyRasterBounce -D DXR_RASTER=1 -D DXR_SINGLE_BOUNCE=1 -O3 -WX -Vn DxrClassifyRasterBounceShader -Fh \"../build/dxr_ClassifyRasterBounce.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E TraceCompactedBounce -D DXR_RASTER=1 -D DXR_SINGLE_BOUNCE=1 -D DXR_COMPACT_KIND=0 -O3 -WX -Vn DxrDiffuseRasterBounceShader -Fh \"../build/dxr_DiffuseRasterBounce.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E TraceCompactedBounce -D DXR_RASTER=1 -D DXR_SINGLE_BOUNCE=1 -D DXR_COMPACT_KIND=1 -O3 -WX -Vn DxrGlossyRasterBounceShader -Fh \"../build/dxr_GlossyRasterBounce.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E IntersectRasterBounce -D DXR_RASTER=1 -O3 -WX -Vn DxrIntersectRasterBounceShader -Fh \"../build/dxr_IntersectRasterBounce.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E ResolveRasterBounce -D DXR_RASTER=1 -O3 -WX -Vn DxrResolveRasterBounceShader -Fh \"../build/dxr_ResolveRasterBounce.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E ShadeRasterBounce -D DXR_RASTER=1 -O3 -WX -Vn DxrShadeRasterBounceShader -Fh \"../build/dxr_ShadeRasterBounce.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E CompositeRaster -D DXR_RASTER=1 -O3 -WX -Vn DxrCompositeRasterShader -Fh \"../build/dxr_CompositeRaster.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E FilterRaster -D DXR_RASTER=1 -O3 -WX -Vn DxrFilterRasterShader -Fh \"../build/dxr_FilterRaster.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E FilterRaster -D DXR_RASTER=1 -D DXR_FILTER_WIDE=1 -O3 -WX -Vn DxrFilterRasterWideShader -Fh \"../build/dxr_FilterRasterWide.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E PostFxRaster -D DXR_RASTER=1 -O3 -WX -Vn DxrPostFxExtractShader -Fh \"../build/dxr_PostFxExtract.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E PostFxRaster -D DXR_RASTER=1 -D DXR_POSTFX_COMBINE=1 -O3 -WX -Vn DxrPostFxCombineShader -Fh \"../build/dxr_PostFxCombine.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E BuildCloudVolume -D DXR_RASTER=1 -O3 -WX -Vn DxrCloudVolumeShader -Fh \"../build/dxr_CloudVolume.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E UpdateSkyCloudLut -D DXR_RASTER=1 -O3 -WX -Vn DxrSkyCloudLutShader -Fh \"../build/dxr_SkyCloudLut.h\" \"../source/helper/dxrreflections.hlsl\"",
      "\"%DXC%\" -nologo -T cs_6_5 -E RenderClouds -D DXR_RASTER=1 -O3 -WX -Vn DxrRenderCloudsShader -Fh \"../build/dxr_RenderClouds.h\" \"../source/helper/dxrreflections.hlsl\"",
   }

   local gamedir = envdir("GTAIV_DIR")
   if gamedir then
      local plugins = gamedir .. "\\plugins"
      -- Deployed next to an installed plugin, like the plugin itself
      postbuildcommands {
         "if exist \"" .. plugins .. "\\GTAIV.EFLC.FusionFix.asi\" copy /y \"$(TargetPath)\" \"" .. plugins .. "\\\"",
      }
   end

   filter "configurations:Debug"
      defines { "DEBUG" }
      symbols "On"

   filter "configurations:Release"
      defines { "NDEBUG" }
      optimize "On"
      symbols "On"
