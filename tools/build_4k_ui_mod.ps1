param(
    [string]$WorkDir = "",
    [string]$OutModDir = "",
    [int]$GpuIndex = 0
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($WorkDir))   { $WorkDir   = Join-Path $RepoRoot "work_4k_ui" }
if ([string]::IsNullOrWhiteSpace($OutModDir)) { $OutModDir = Join-Path $RepoRoot "dist\P5S-4K-UI-Fonts" }

$esrExe  = Join-Path $RepoRoot "tools\bin\realesrgan-full\realesrgan-ncnn-vulkan.exe"
$texExe  = Join-Path $RepoRoot "tools\bin\texconv.exe"
$toolExe = Join-Path $RepoRoot "tools\p5s_asset_tool\p5s_asset_tool.exe"

$rgbIn   = Join-Path $WorkDir "rgb"
$alpIn   = Join-Path $WorkDir "alpha"
$rgbUp   = Join-Path $WorkDir "up_rgb"
$alpUp   = Join-Path $WorkDir "up_alpha"
$merged  = Join-Path $WorkDir "merged_rgba"
$ddsOut  = Join-Path $OutModDir "textures"

New-Item -ItemType Directory -Force -Path $rgbUp, $alpUp, $merged, $ddsOut | Out-Null

$swTotal = [System.Diagnostics.Stopwatch]::StartNew()

Write-Host "[Stage 1/4] Upscaling RGB channels 2x on GPU $GpuIndex (realesr-animevideov3)..."
$sw = [System.Diagnostics.Stopwatch]::StartNew()
& $esrExe -i $rgbIn -o $rgbUp -n realesr-animevideov3 -s 2 -g $GpuIndex -t 400 -j 4:4:4 -f png
if ($LASTEXITCODE -ne 0) { throw "RGB upscale failed with exit code $LASTEXITCODE" }
$rgbCount = (Get-ChildItem $rgbUp -Filter "*.png").Count
Write-Host ("  -> RGB upscaled: $rgbCount files in {0:F1}s" -f $sw.Elapsed.TotalSeconds)

Write-Host "[Stage 2/4] Upscaling Alpha channels 2x on GPU $GpuIndex (realesr-animevideov3)..."
$sw.Restart()
& $esrExe -i $alpIn -o $alpUp -n realesr-animevideov3 -s 2 -g $GpuIndex -t 400 -j 4:4:4 -f png
if ($LASTEXITCODE -ne 0) { throw "Alpha upscale failed with exit code $LASTEXITCODE" }
$alpCount = (Get-ChildItem $alpUp -Filter "*.png").Count
Write-Host ("  -> Alpha upscaled: $alpCount files in {0:F1}s" -f $sw.Elapsed.TotalSeconds)

Write-Host "[Stage 3/4] Merging upscaled RGB + Alpha into 4K RGBA PNGs..."
$sw.Restart()
& $toolExe merge-rgba $WorkDir
if ($LASTEXITCODE -ne 0) { throw "merge-rgba failed with exit code $LASTEXITCODE" }
$mergedFiles = Get-ChildItem $merged -Filter "*.png"
Write-Host ("  -> Merged RGBA: $($mergedFiles.Count) files in {0:F1}s" -f $sw.Elapsed.TotalSeconds)

Write-Host "[Stage 4/4] Encoding all $($mergedFiles.Count) textures to BC7_UNORM_SRGB DDS with mipmaps on GPU..."
$sw.Restart()
# Process in chunks of 200 via -flist to keep texconv memory bounded and report progress
$chunkSize = 200
$total = $mergedFiles.Count
for ($i = 0; $i -lt $total; $i += $chunkSize) {
    $end = [Math]::Min($i + $chunkSize - 1, $total - 1)
    $batch = $mergedFiles[$i..$end]
    $flist = Join-Path $WorkDir "flist_batch.txt"
    $batch | ForEach-Object { $_.FullName } | Set-Content -Path $flist -Encoding ASCII
    & $texExe -f BC7_UNORM_SRGB -m 0 -y -nologo -o $ddsOut -flist $flist | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "texconv batch $i..$end failed with exit code $LASTEXITCODE" }
    Write-Host ("  -> Encoded {0}/{1} BC7 DDS ({2:F1}s elapsed)" -f ($end + 1), $total, $sw.Elapsed.TotalSeconds)
}

$ddsFiles = Get-ChildItem $ddsOut -Filter "*.dds"
$totalMB = ($ddsFiles | Measure-Object -Property Length -Sum).Sum / 1MB
Write-Host ("ALL DONE! {0} 4K BC7 DDS files ({1:F1} MB) generated in {2:F1}s!" -f $ddsFiles.Count, $totalMB, $swTotal.Elapsed.TotalSeconds)
