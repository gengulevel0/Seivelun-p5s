$ErrorActionPreference = "Continue"

# Auto-elevate to Administrator (triggers one Windows UAC prompt)
$currentPrincipal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $currentPrincipal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Host "正在请求管理员权限以安装编译工具，请在弹窗中点击 [是]..." -ForegroundColor Yellow
    Start-Process -FilePath "powershell.exe" -ArgumentList "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`"" -Verb RunAs
    exit 0
}

Write-Host "============================================================" -ForegroundColor Cyan
Write-Host "  P5SMod 编译环境一键安装 (Git + CMake + VS2022 C++ BuildTools)" -ForegroundColor Cyan
Write-Host "============================================================" -ForegroundColor Cyan
Write-Host ""

Write-Host "[1/3] 正在安装 Git..." -ForegroundColor Yellow
winget install --id Git.Git -e --accept-package-agreements --accept-source-agreements
if ($LASTEXITCODE -ne 0) {
    Write-Host "Git 安装返回码: $LASTEXITCODE (若已安装可忽略)" -ForegroundColor DarkYellow
}

Write-Host ""
Write-Host "[2/3] 正在安装 CMake..." -ForegroundColor Yellow
winget install --id Kitware.CMake -e --accept-package-agreements --accept-source-agreements
if ($LASTEXITCODE -ne 0) {
    Write-Host "CMake 安装返回码: $LASTEXITCODE (若已安装可忽略)" -ForegroundColor DarkYellow
}

Write-Host ""
Write-Host "[3/3] 正在安装 Visual Studio 2022 Build Tools (C++ 桌面开发工具)..." -ForegroundColor Yellow
Write-Host "      此步需下载约 2~3 GB，耗时约 3~8 分钟，请耐心等待不要关闭窗口..." -ForegroundColor Gray
winget install --id Microsoft.VisualStudio.2022.BuildTools -e --accept-package-agreements --accept-source-agreements --override "--wait --passive --norestart --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"

Write-Host ""
Write-Host "============================================================" -ForegroundColor Green
Write-Host "  安装流程已结束！正在检查安装结果..." -ForegroundColor Green
Write-Host "============================================================" -ForegroundColor Green

$checks = @(
    @{ Name = "Git";    Path = "C:\Program Files\Git\cmd\git.exe" },
    @{ Name = "CMake";  Path = "C:\Program Files\CMake\bin\cmake.exe" },
    @{ Name = "VSWhere"; Path = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" }
)

foreach ($c in $checks) {
    if (Test-Path $c.Path) {
        Write-Host "  [OK] $($c.Name): $($c.Path)" -ForegroundColor Green
    } else {
        Write-Host "  [!!] 未在默认路径找到 $($c.Name)" -ForegroundColor Red
    }
}

Write-Host ""
Write-Host "全部完成后，回到对话框告诉我“装好了”，我立刻帮你编译 P5SMod.asi！" -ForegroundColor Cyan
Write-Host ""
Pause
