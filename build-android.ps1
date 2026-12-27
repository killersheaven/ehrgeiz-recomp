param(
    [string]$NdkDir = "%USERPROFILE%\AppData\Local\Android\Sdk\ndk\30.0.16248370",
    [string]$SdlRoot = "",
    [string]$SdlLibDir = "",
    [switch]$SkipGameCode
)
$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$NamcoRoot = Split-Path -Parent (Split-Path -Parent $Root)
if (-not $SdlRoot)   { $SdlRoot   = Join-Path $NamcoRoot "tools\SDL2-2.30.9" }
if (-not $SdlLibDir) { $SdlLibDir = Join-Path $NamcoRoot "tools\sdl2-android-arm64" }
$SdlInclude = Join-Path $SdlRoot "include"
$SdlSo = Join-Path $SdlLibDir "libSDL2.so"

$Out = Join-Path $Root "build\android_arm64"
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$Clang = Join-Path $NdkDir "toolchains\llvm\prebuilt\windows-x86_64\bin\aarch64-linux-android24-clang.cmd"
if (-not (Test-Path $Clang))      { throw "NDK clang not found: $Clang" }
if (-not (Test-Path $SdlInclude)) { throw "SDL2 include not found: $SdlInclude" }
if (-not (Test-Path $SdlSo))      { throw "libSDL2.so not found: $SdlSo (build klrssouledge\tools\sdl2-android-arm64 first)" }

$srcs = @(
    @{ Path = "runtime\psx_gpu.c";     Opt = "-O3" },
    @{ Path = "runtime\psx_gte.c";     Opt = "-O2" },
    @{ Path = "runtime\psx_overlay.c"; Opt = "-O2" },
    @{ Path = "runtime\psx_runtime.c"; Opt = "-O2" },
    @{ Path = "runtime\psx_audio.c";   Opt = "-O2" },
    @{ Path = "runtime\psx_memcard.c"; Opt = "-O2" },
    @{ Path = "runtime\psx_sdl.c";     Opt = "-O2" },
    @{ Path = "src\main_ez00.c";       Opt = "-O2" }
)
if (-not $SkipGameCode) {
    $srcs += @{ Path = "generated\ez00_usa.c"; Opt = "-O1" }
}

$objs = @()
foreach ($s in $srcs) {
    $obj = Join-Path $Out (([System.IO.Path]::GetFileNameWithoutExtension($s.Path)) + ".o")
    $objs += $obj
    Write-Host "CC [arm64-v8a $($s.Opt)] $($s.Path)"
    & $Clang $s.Opt -fPIC -DPSX_USE_SDL -I"$Root\runtime" -I"$SdlInclude" -c (Join-Path $Root $s.Path) -o $obj
    if ($LASTEXITCODE -ne 0) { throw "Failed compiling $($s.Path)" }
}

Copy-Item $SdlSo (Join-Path $Out "libSDL2.so") -Force
if (-not $SkipGameCode) {
    $SdlMainObj = Join-Path $SdlLibDir "SDL_android_main.o"
    if (Test-Path $SdlMainObj) { $objs += $SdlMainObj }
    $LibMain = Join-Path $Out "libmain.so"
    Write-Host "LD [arm64-v8a] -> $LibMain"
    & $Clang -shared @objs -L"$SdlLibDir" -lSDL2 -llog -lm -ldl "-Wl,-rpath,`$ORIGIN" -o $LibMain
    if ($LASTEXITCODE -ne 0) { throw "Failed linking $LibMain" }
    Write-Host "SUCCESS: Linked Android arm64-v8a libmain.so + libSDL2.so -> $Out"
} else {
    Write-Host "SUCCESS: Compiled Android arm64-v8a runtime objects -> $Out"
}
