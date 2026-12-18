param(
    [string]$Version = "",
    [string]$BuildDir = "",
    [string]$OutDir = ""
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot

if ([string]::IsNullOrWhiteSpace($Version)) {
    $cmakeContent = Get-Content (Join-Path $RepoRoot "CMakeLists.txt") -Raw
    if ($cmakeContent -match 'project\s*\(\s*Seivelun-p5s\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)') {
        $Version = $matches[1]
    } else {
        Write-Error "Failed to parse version from CMakeLists.txt; pass -Version explicitly."
        exit 1
    }
}

if ([string]::IsNullOrWhiteSpace($BuildDir)) {
    $BuildDir = Join-Path $RepoRoot "build\ninja-release"
}
if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $RepoRoot "dist"
}

$proxyDllPath = Join-Path $BuildDir "xinput1_3.dll"
$seivelunDir = Join-Path $BuildDir "Seivelun"
if (-not (Test-Path $proxyDllPath)) {
    Write-Error "xinput1_3.dll not found at $proxyDllPath. Run .\scripts\build.ps1 -Config Release first."
    exit 1
}

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$variants = @(
    @{
        Name  = "Seivelun-p5s-v$Version.zip"
        Dlls  = @(
            "amd_fidelityfx_loader_dx12.dll",
            "amd_fidelityfx_upscaler_dx12.dll",
            "nvngx_dlss.dll",
            "libxess.dll"
        )
    },
    @{
        Name  = "Seivelun-p5s-v$Version-DLSS.zip"
        Dlls  = @("nvngx_dlss.dll")
    },
    @{
        Name  = "Seivelun-p5s-v$Version-FSR4.zip"
        Dlls  = @(
            "amd_fidelityfx_loader_dx12.dll",
            "amd_fidelityfx_upscaler_dx12.dll"
        )
    },
    @{
        Name  = "Seivelun-p5s-v$Version-XeSS.zip"
        Dlls  = @("libxess.dll")
    }
)

$stageBase = Join-Path $env:TEMP ("seivelun_pkg_" + [Guid]::NewGuid().ToString("N"))
try {
    foreach ($v in $variants) {
        $stageDir = Join-Path $stageBase $v.Name
        $stageSub = Join-Path $stageDir "Seivelun"
        New-Item -ItemType Directory -Force -Path $stageSub | Out-Null

        # Release archives contain xinput1_3.dll, Seivelun\<upscaler DLLs>, and README.md
        # (intentionally excluding root LICENSE to avoid colliding with the vanilla game's license\ directory).
        Copy-Item $proxyDllPath (Join-Path $stageDir "xinput1_3.dll") -Force
        Copy-Item (Join-Path $RepoRoot "README.md") (Join-Path $stageDir "README.md") -Force

        foreach ($dll in $v.Dlls) {
            $srcDll = Join-Path $seivelunDir $dll
            if (-not (Test-Path $srcDll)) {
                Write-Error "Missing upscaler runtime DLL: $srcDll"
                exit 1
            }
            Copy-Item $srcDll (Join-Path $stageSub $dll) -Force
        }

        $zipPath = Join-Path $OutDir $v.Name
        if (Test-Path $zipPath) {
            Remove-Item $zipPath -Force
        }
        Compress-Archive -Path (Join-Path $stageDir "xinput1_3.dll"), (Join-Path $stageDir "README.md"), $stageSub -DestinationPath $zipPath -CompressionLevel Optimal
        $sizeMB = [math]::Round((Get-Item $zipPath).Length / 1MB, 2)
        Write-Host "[Package] Created $($v.Name) ($sizeMB MB)" -ForegroundColor Green
    }
} finally {
    if (Test-Path $stageBase) {
        Remove-Item -Recurse -Force $stageBase
    }
}
