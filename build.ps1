<#
  Builds dist\TelegramLiquidGlass.exe (installer + launcher with the engine inside).

  Requirements:
    * llvm-mingw (https://github.com/mstorsjo/llvm-mingw/releases), any recent
      "ucrt-x86_64" build. Pass its folder with -Toolchain or put its bin folder on PATH.
    * Node.js, only when -Theme is given (regenerates the theme from theme-src).

  Usage:
    .\build.ps1 -Toolchain C:\tools\llvm-mingw-20261020-ucrt-x86_64
    .\build.ps1 -Toolchain C:\tools\llvm-mingw-... -Theme
#>
param(
    [string]$Toolchain = '',
    [switch]$Theme
)
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot

$bin = if ($Toolchain) { Join-Path $Toolchain 'bin' } else { '' }
function Tool($name) {
    $p = if ($bin) { Join-Path $bin "$name.exe" } else { (Get-Command "$name.exe" -ErrorAction SilentlyContinue).Source }
    if (-not $p -or -not (Test-Path $p)) { throw "$name.exe not found. Install llvm-mingw and pass -Toolchain <folder>." }
    return $p
}
$cc  = Tool 'x86_64-w64-mingw32-clang'
$cxx = Tool 'x86_64-w64-mingw32-clang++'
$rc  = Tool 'x86_64-w64-mingw32-windres'

function Run($exe, [string[]]$a) {
    & $exe @a
    if ($LASTEXITCODE -ne 0) { throw "$(Split-Path $exe -Leaf) failed ($LASTEXITCODE)" }
}

if ($Theme) { Run (Get-Command node).Source @('theme-src/make-theme.js') }

New-Item -ItemType Directory -Force build, build\obj, dist | Out-Null
$common = @('-O2', '-DUNICODE', '-D_UNICODE', '-DWINVER=0x0A00', '-D_WIN32_WINNT=0x0A00', '-DNTDDI_VERSION=0x0A000008', '-Wall')

# MinHook (C)
$mh = 'third_party/minhook'
$objs = @()
foreach ($c in "$mh/src/buffer.c", "$mh/src/hook.c", "$mh/src/trampoline.c", "$mh/src/hde/hde64.c") {
    $o = "build/obj/" + [IO.Path]::GetFileNameWithoutExtension($c) + '.o'
    Run $cc (@('-c', '-O2', '-w', "-I$mh/include", $c, '-o', $o))
    $objs += $o
}

# Engine DLL (static C++ runtime, so it has no dependencies)
Run $cxx ($common + @('-std=c++20', '-shared', '-static', "-I$mh/include",
    'src/engine/engine.cpp') + $objs + @('-o', 'build/TelegramLiquidGlass.dll',
    '-luser32', '-lgdi32', '-ldwmapi', '-ld3d11', '-ldxgi', '-ldcomp', '-lcomctl32', '-Wl,--no-insert-timestamp', '-s'))

# Launcher / installer with the engine and theme embedded
Run $rc @('-i', 'src/launcher/launcher.rc', '-o', 'build/obj/launcher.res.o', '-O', 'coff')
Run $cxx ($common + @('-std=c++20', '-static', '-mwindows', '-municode',
    'src/launcher/launcher.cpp', 'build/obj/launcher.res.o', '-o', 'dist/TelegramLiquidGlass.exe',
    '-luser32', '-lgdi32', '-lshell32', '-lole32', '-lcomctl32', '-ladvapi32', '-lwinhttp', '-lkernel32', '-Wl,--no-insert-timestamp', '-s'))

Copy-Item theme/LiquidGlass.tdesktop-theme dist/ -Force
$h = (Get-FileHash dist/TelegramLiquidGlass.exe -Algorithm SHA256).Hash
"$h  TelegramLiquidGlass.exe" | Set-Content dist/SHA256SUMS.txt -Encoding ascii
$h2 = (Get-FileHash dist/LiquidGlass.tdesktop-theme -Algorithm SHA256).Hash
"$h2  LiquidGlass.tdesktop-theme" | Add-Content dist/SHA256SUMS.txt -Encoding ascii
Get-ChildItem dist | Format-Table Name, Length
