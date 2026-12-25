# Compiles test_framegen.cpp and runs it on this machine's AMD GPU, with and without the RDNA3 payload.
# Needs a configured build (vcpkg headers and AMD's runtime DLLs come from it) and the output of build_pack.py.
param(
    [string]$Build = "build/ALL",
    [string]$Payload = "build/rdna3-framegen"
)
$ErrorActionPreference = "Stop"
Set-Location (Resolve-Path "$PSScriptRoot/../..")

$work = Join-Path ([IO.Path]::GetTempPath()) "rdna3-framegen-test"
$ffx = Join-Path $work "FidelityFX"
New-Item -ItemType Directory -Force $ffx | Out-Null
Copy-Item "$Build/ffx-runtime/Shaders/Upscaling/FidelityFX/*.dll" $ffx -Force
Copy-Item "$Payload/Shaders/Upscaling/FidelityFX/Rdna3" $ffx -Recurse -Force

# Stand-in for include/PCH.h.
Set-Content "$work/shim.h" @'
#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <format>
#include <iostream>
#include <string>
namespace logger {
    template <class... A> void info(std::format_string<A...> f, A&&... a) { std::cout << "[info] " << std::format(f, std::forward<A>(a)...) << std::endl; }
    template <class... A> void error(std::format_string<A...> f, A&&... a) { std::cout << "[error] " << std::format(f, std::forward<A>(a)...) << std::endl; }
}
'@

$env:Path += ";${env:ProgramFiles(x86)}/Microsoft Visual Studio/Installer"
$vs = & vswhere.exe -latest -products * -property installationPath
$vcpkg = (Get-ChildItem "$Build/vcpkg_installed/*/include/directx/d3dx12.h" | Select-Object -First 1).Directory.Parent.FullName
$bat = "$work/build.bat"
Set-Content $bat @"
@echo off
call "$vs\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cl /nologo /std:c++latest /EHsc /O2 /W4 /D_WINDOWS /DNOMINMAX /DWIN32_LEAN_AND_MEAN /external:W0 /external:I"$vcpkg" /external:Iinclude /FI"$work\shim.h" /Fo"$work\\" /Fe"$work\test_framegen.exe" tools\rdna3-framegen\test_framegen.cpp d3d12.lib dxgi.lib user32.lib oleaut32.lib runtimeobject.lib || exit /b 1
"@
cmd /c $bat
if ($LASTEXITCODE) { exit 1 }

$failed = 0
foreach ($run in @("stock", "1920", "1080"), @("ml", "1920", "1080"), @("ml", "2560", "1440"), @("ml", "3840", "2160")) {
    & "$work/test_framegen.exe" $ffx @run
    if ($LASTEXITCODE) { $failed = 1 }
}
exit $failed
