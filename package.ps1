#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Builds the server (Release x64) and gathers what ANOTHER Visual Studio project needs to use it:
#
#    <output>\include          headers
#    <output>\lib              libraries to link
#    <output>\bin              Xplatbase.dll, appserver-media.exe and the chosen codec modules
#    <output>\appserver.props  property sheet: import it in the project and nothing else is needed
#
#  Usage (from the repository folder):
#    powershell -ExecutionPolicy Bypass -File package.ps1                      H.264 and audio
#    powershell -ExecutionPolicy Bypass -File package.ps1 -Codecs h265,av1     these too
#    powershell -ExecutionPolicy Bypass -File package.ps1 -Codecs all          every codec
#
#    -NoAudio      leaves AAC and Opus out: the videos have no sound
#    -Output       destination folder (default: dist\appserver-x64)
#    -NoBuild      gathers what is already built

param(
    [string[]] $Codecs = @(),
    [switch]   $NoAudio,
    [string]   $Output = "",
    [switch]   $NoBuild
)

$ErrorActionPreference = "Stop"
$root = $PSScriptRoot
function Stop-Package($text) { Write-Host "ERROR: $text" -ForegroundColor Red; exit 1 }

# ---- what goes in --------------------------------------------------------------------------------
$modules = [ordered]@{
    h264 = @("codec_h264_plugin.dll", "openh264.dll")
    aac  = @("codec_aac_plugin.dll")
    opus = @("codec_opus_plugin.dll")
    h265 = @("codec_h265_plugin.dll", "libde265.dll")
    vp9  = @("codec_vp9_plugin.dll")
    av1  = @("codec_av1_plugin.dll")
}
$asked = @($Codecs | ForEach-Object { $_ -split "[,; ]+" } | Where-Object { $_ } | ForEach-Object { $_.ToLower() })
foreach ($c in $asked) { if ($c -ne "all" -and -not $modules.Contains($c)) { Stop-Package "unknown codec '$c'. Use: $($modules.Keys -join ', ') or all." } }
$chosen = @($modules.Keys | Where-Object {
    $_ -eq "h264" -or $asked -contains $_ -or
    (($_ -eq "aac" -or $_ -eq "opus") -and -not $NoAudio) -or
    ($asked -contains "all" -and -not ($NoAudio -and ($_ -eq "aac" -or $_ -eq "opus")))
})

$xplat = "Libs\xplatbase\Xplatbase\Xplatbase"
$libs = @(
    "x64\Release\appserver.lib", "x64\Release\HttpServer.lib", "x64\Release\yason.lib",
    "Core\MediaGateway\x64\Release\MediaGateway.lib",
    "Core\WebRtc\x64\Release\WebRtc.lib", "Core\WebRtc\x64\Release\client\wrtc_client.lib",
    "Core\codecs\x64\Release\codec_core.lib", "Core\codecs\x64\Release\codec_hw.lib", "Core\codecs\x64\Release\libyuv.lib",
    "$xplat\x64\Release\dll\Xplatbase.lib"        # the one of the DLL: a single xplatbase in the process, codecs included
)

# ---- build ---------------------------------------------------------------------------------------
if (-not $NoBuild) {
    if (-not (Test-Path "$root\Core\WebRtc\third_party\boringssl\lib\win-x64\Release\ssl.lib")) {
        Stop-Package "BoringSSL is not built. Run once: Core\WebRtc\third_party\boringssl\build_windows.bat"
    }
    if (-not (Test-Path "$root\Core\codecs\x64\Release\libyuv.lib") -or -not (Test-Path "$root\Core\codecs\x265\_vsbuild\Release\x265-static.lib")) {
        Stop-Package "the codecs are not built. Run once: Core\codecs\build-codecs.bat Release"
    }
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $msbuild = $null
    if (Test-Path $vswhere) { $msbuild = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -find "MSBuild\**\Bin\MSBuild.exe" | Select-Object -First 1 }
    if (-not $msbuild) { Stop-Package "Visual Studio (MSBuild) was not found." }
    Write-Host "Building Release x64..."
    & $msbuild "$root\appserver.sln" "/t:test\minimal_server" /p:Configuration=Release /p:Platform=x64 /m /nologo /v:quiet /clp:ErrorsOnly
    if ($LASTEXITCODE -ne 0) { Stop-Package "the build failed." }
}

# ---- everything has to be there before the old package goes ----------------------------------------
$bin = @("x64\Release\appserver-media.exe", "$xplat\x64\Release\dll\Xplatbase.dll")
foreach ($c in $chosen) { foreach ($f in $modules[$c]) { $bin += "x64\Release\$f" } }
foreach ($f in $libs + $bin) { if (-not (Test-Path "$root\$f")) { Stop-Package "missing $f. Run without -NoBuild." } }

if (-not $Output) { $Output = "$root\dist\appserver-x64" }
$Output = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Output)
if ((Test-Path $Output) -and (Get-ChildItem $Output -Force | Select-Object -First 1)) {
    if (-not (Test-Path "$Output\package.txt")) { Stop-Package "$Output is not empty and was not made by this script. Choose another folder." }
    foreach ($d in "include", "lib", "bin", "licenses") { if (Test-Path "$Output\$d") { Remove-Item "$Output\$d" -Recurse -Force } }
}

# ---- gather --------------------------------------------------------------------------------------
function Copy-To($files, $folder) {
    New-Item -ItemType Directory -Force "$Output\$folder" | Out-Null
    Copy-Item $files "$Output\$folder" -Force
}
# where the headers of yason look for it: one copy only
$xinc = "include\yason\submodules\xplatbase\Xplatbase\Xplatbase"
Copy-To "$root\Core\appserver\include\*.h"   "include"
Copy-To "$root\Core\HttpServer\include\*.h"  "include"
Copy-To "$root\$xplat\include\*.h"           "$xinc\include"
Copy-To "$root\$xplat\src\*.h"               "$xinc\src"
Copy-To "$root\Libs\yason\yason\include\*.h" "include\yason\include"
Copy-To "$root\Libs\yason\yason\src\*.h"     "include\yason\src"
Copy-To @($libs | ForEach-Object { "$root\$_" }) "lib"
Copy-To @($bin  | ForEach-Object { "$root\$_" }) "bin"
Copy-To @("$root\LICENSE", "$root\THIRD-PARTY-NOTICES") "licenses"

$names = @($libs | ForEach-Object { Split-Path $_ -Leaf }) -join ";"
$props = @'
<?xml version="1.0" encoding="utf-8"?>
<!-- Made by package.ps1. Import it in a C or C++ project (Property Manager, Add Existing Property Sheet). -->
<Project ToolsVersion="4.0" xmlns="http://schemas.microsoft.com/developer/msbuild/2003">
  <PropertyGroup>
    <AppServerPackage>$(MSBuildThisFileDirectory)</AppServerPackage>
  </PropertyGroup>
  <ItemDefinitionGroup>
    <ClCompile>
      <AdditionalIncludeDirectories>$(AppServerPackage)include;$(AppServerPackage)include\yason\submodules\xplatbase\Xplatbase\Xplatbase\include;$(AppServerPackage)include\yason\submodules\xplatbase\Xplatbase\Xplatbase\src;$(AppServerPackage)include\yason\include;$(AppServerPackage)include\yason\src;%(AdditionalIncludeDirectories)</AdditionalIncludeDirectories>
      <PreprocessorDefinitions>XPLATBASE_USE_SHARED;%(PreprocessorDefinitions)</PreprocessorDefinitions>
      <!-- the libraries are Release: a Debug build of the project uses the same C runtime -->
      <RuntimeLibrary>MultiThreadedDLL</RuntimeLibrary>
      <UndefinePreprocessorDefinitions>_DEBUG;%(UndefinePreprocessorDefinitions)</UndefinePreprocessorDefinitions>
      <BasicRuntimeChecks>Default</BasicRuntimeChecks>
    </ClCompile>
    <Link>
      <AdditionalLibraryDirectories>$(AppServerPackage)lib;%(AdditionalLibraryDirectories)</AdditionalLibraryDirectories>
      <AdditionalDependencies>@LIBS@;%(AdditionalDependencies)</AdditionalDependencies>
      <AdditionalOptions>/ignore:4099 %(AdditionalOptions)</AdditionalOptions>   <!-- libraries without a PDB -->
    </Link>
  </ItemDefinitionGroup>
  <Target Name="AppServerPlatform" BeforeTargets="PrepareForBuild">
    <Error Condition="'$(Platform)' != 'x64'" Text="The appserver package is x64 only: choose the x64 platform." />
  </Target>
  <Target Name="AppServerCopyBin" AfterTargets="Build" Condition="'$(ConfigurationType)' == 'Application'">
    <ItemGroup>
      <AppServerBin Include="$(AppServerPackage)bin\*.*" />
    </ItemGroup>
    <Copy SourceFiles="@(AppServerBin)" DestinationFolder="$(OutDir)" SkipUnchangedFiles="true" />
  </Target>
</Project>
'@
[IO.File]::WriteAllText("$Output\appserver.props", $props.Replace("@LIBS@", $names))

$cl = Get-ChildItem "$root\test\minimal_server\x64\Release" -Recurse -Filter "minimal_server.lastbuildstate" -ErrorAction SilentlyContinue | Select-Object -First 1
$tools = if ($cl) { (Select-String -Path $cl.FullName -Pattern "VCToolsVersion=([\d.]+)" | Select-Object -First 1).Matches.Groups[1].Value } else { "unknown" }
[IO.File]::WriteAllLines("$Output\package.txt", @(
    "AppServer package, Release x64, made by package.ps1",
    "Codecs: $($chosen -join ', ')",
    "Visual C++ tools: $tools (build the project that uses it with the same version)"))

$size = [math]::Round((Get-ChildItem $Output -Recurse -File | Measure-Object Length -Sum).Sum / 1MB, 1)
Write-Host "Package ready: $Output ($size MB)"
Write-Host "Codecs: $($chosen -join ', ')"
if ($chosen -contains "h265") { Write-Host "Note: codec_h265_plugin.dll contains x265 (GPL version 2 or later). See licenses\THIRD-PARTY-NOTICES before distributing it." -ForegroundColor Yellow }
