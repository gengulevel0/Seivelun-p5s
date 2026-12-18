param(
    [ValidateSet("Release", "Debug")]
    [string]$Config = "Release",
    [switch]$Clean
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot
$BuildDir = Join-Path $RepoRoot "build\ninja-$($Config.ToLower())"

if ($Clean -and (Test-Path $BuildDir)) {
    Write-Host "[Seivelun] Cleaning build directory: $BuildDir" -ForegroundColor Yellow
    Remove-Item -Recurse -Force $BuildDir
}

$cmakePath = @(
    "C:\Program Files\CMake\bin\cmake.exe",
    "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe",
    "C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
) | Where-Object { Test-Path $_ } | Select-Object -First 1

if (-not $cmakePath) {
    $cmd = Get-Command cmake -ErrorAction SilentlyContinue
    if ($cmd) { $cmakePath = $cmd.Source }
}
if (-not $cmakePath) {
    Write-Error "CMake not found."
    exit 1
}

$vcvars = @(
    "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
    "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat",
    "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat",
    "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat"
) | Where-Object { Test-Path $_ } | Select-Object -First 1

if (-not $vcvars) {
    Write-Error "Visual Studio 2022 vcvars64.bat not found."
    exit 1
}

$ninjaPath = @(
    "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe",
    "C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
) | Where-Object { Test-Path $_ } | Select-Object -First 1

# Import MSVC x64 environment from vcvars64.bat into this PowerShell session
Write-Host "[Seivelun] Loading MSVC x64 environment..." -ForegroundColor Cyan
$envLines = cmd /c "`"$vcvars`" >nul && set"
foreach ($line in $envLines) {
    if ($line -match "^([^=]+)=(.*)$") {
        [System.Environment]::SetEnvironmentVariable($matches[1], $matches[2], "Process")
    }
}

# Prefer English MSVC diagnostics when the 1033 language pack is installed
$env:VSLANG = "1033"

if (Test-Path "C:\Program Files\Git\cmd") {
    $env:PATH = "C:\Program Files\Git\cmd;$env:PATH"
}

$cmakeArgs = @(
    "-S", $RepoRoot,
    "-B", $BuildDir,
    "-G", "Ninja",
    "-DCMAKE_BUILD_TYPE=$Config",
    "-DCMAKE_C_COMPILER=cl.exe",
    "-DCMAKE_CXX_COMPILER=cl.exe",
    "-DCMAKE_POLICY_DEFAULT_CMP0141=NEW",
    "-DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded",
    "-DCMAKE_POLICY_VERSION_MINIMUM=3.5"
)
if ($ninjaPath) {
    $cmakeArgs += "-DCMAKE_MAKE_PROGRAM=$ninjaPath"
}

Write-Host "[Seivelun] Configuring x64 ($Config)..." -ForegroundColor Cyan
& $cmakePath @cmakeArgs
if ($LASTEXITCODE -ne 0) {
    Write-Error "CMake configure failed with exit code $LASTEXITCODE"
    exit $LASTEXITCODE
}

# Repair CMake + Chinese MSVC /utf-8 double-encoded msvc_deps_prefix in rules.ninja
# so Ninja reliably tracks header dependencies on zh-CN Windows builds.
$rulesNinja = Join-Path $BuildDir "CMakeFiles\rules.ninja"
if (Test-Path $rulesNinja) {
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    $gbk = [System.Text.Encoding]::GetEncoding(936)
    $content = [System.IO.File]::ReadAllText($rulesNinja, $utf8NoBom)
    $trueZhPrefix = "注意: 包含文件:  "
    $mojibakeZhPrefix = $gbk.GetString($utf8NoBom.GetBytes($trueZhPrefix))
    if ($content.Contains($mojibakeZhPrefix)) {
        $content = $content.Replace($mojibakeZhPrefix, $trueZhPrefix)
        [System.IO.File]::WriteAllText($rulesNinja, $content, $utf8NoBom)
        Write-Host "[Seivelun] Fixed double-encoded Chinese MSVC msvc_deps_prefix in rules.ninja." -ForegroundColor DarkCyan
    }
}

Write-Host "[Seivelun] Building Seivelun.asi, xinput1_3.dll, and P5S-Persona-Editor.dll ($Config)..." -ForegroundColor Cyan
& $cmakePath --build $BuildDir --parallel
if ($LASTEXITCODE -ne 0) {
    Write-Error "CMake build failed with exit code $LASTEXITCODE"
    exit $LASTEXITCODE
}

$outAsi = Join-Path $BuildDir "Seivelun.asi"
$outDll = Join-Path $BuildDir "xinput1_3.dll"
$outPlugin = Join-Path $BuildDir "P5S-Persona-Editor.dll"
if ((Test-Path $outAsi) -and (Test-Path $outDll)) {
    Write-Host "[Seivelun] Build succeeded!" -ForegroundColor Green
    Write-Host "  Standalone Proxy DLL (Clean Game): $outDll" -ForegroundColor Green
    Write-Host "  ASI Plugin (Coexistence Mode):     $outAsi" -ForegroundColor Green
    if (Test-Path $outPlugin) {
        Write-Host "  Official Native Plugin:            $outPlugin" -ForegroundColor Green
    }
} else {
    Write-Error "Build completed but expected artifacts were not found in $BuildDir"
    exit 1
}
