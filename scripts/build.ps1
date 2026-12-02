# Windows 一键入口：定位 VS 工具链 → 注入 MSVC / Windows SDK 环境 → 调用 CMake 预设。
#
# 与 scripts/verify.sh 的共同约定（第一批 1.1）：
#   - 用 vswhere 定位 Visual Studio，不再硬编码安装路径；
#   - 直接注入 INCLUDE / LIB / PATH，不调用 vcvars64.bat（受限 shell 会拦 reg.exe）；
#   - VSLANG=1033 稳定 /showIncludes 的英文前缀，控制台用 UTF-8；
#   - vcpkg / ninja 位置取自环境变量，未设置时按常见位置探测。
#
# 用法:
#   powershell -ExecutionPolicy Bypass -File scripts/build.ps1
#   powershell -ExecutionPolicy Bypass -File scripts/build.ps1 -Action all
#   powershell -ExecutionPolicy Bypass -File scripts/build.ps1 -Action deps
param(
    [ValidateSet("configure", "build", "test", "all", "deps")]
    [string]$Action = "all",
    [string]$BuildDir = "build",
    [int]$Jobs = 0
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot

function Fail([string]$Message) {
    Write-Error $Message
    exit 1
}

# ---- Visual Studio / MSVC / Windows SDK ------------------------------------
function Find-VSInstall {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $found = & $vswhere -latest -products * `
            -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
            -property installationPath 2>$null
        if ($found) { return ($found | Select-Object -First 1).Trim() }
    }
    foreach ($guess in @(
            "D:\Program Files\Microsoft Visual Studio\2022\Community",
            "C:\Program Files\Microsoft Visual Studio\2022\Community",
            "D:\Program Files\Microsoft Visual Studio\2022\Professional",
            "C:\Program Files\Microsoft Visual Studio\2022\Professional")) {
        if (Test-Path (Join-Path $guess "VC\Tools\MSVC")) { return $guess }
    }
    Fail "未找到 Visual Studio（需要 Desktop development with C++）。请安装 VS 2022 或设置环境后改用 scripts/verify.sh。"
}

function Get-LatestDir([string]$Parent, [string]$Filter = "*") {
    if (-not (Test-Path $Parent)) { return $null }
    $dirs = Get-ChildItem $Parent -Directory -Filter $Filter |
        Sort-Object Name -Descending
    if (-not $dirs) { return $null }
    return $dirs[0].FullName
}

$vs = Find-VSInstall
$msvcTools = Get-LatestDir (Join-Path $vs "VC\Tools\MSVC")
if (-not $msvcTools) { Fail "在 $vs 下找不到 VC\Tools\MSVC" }

$sdkRoot = $env:WindowsSdkDir
if (-not $sdkRoot) { $sdkRoot = "C:\Program Files (x86)\Windows Kits\10" }
$sdkVersion = Get-LatestDir (Join-Path $sdkRoot "Include")
if (-not $sdkVersion) { Fail "找不到 Windows 10/11 SDK：$sdkRoot\Include" }
$sdkVersion = Split-Path -Leaf $sdkVersion

Write-Host "MSVC     : $msvcTools"
Write-Host "SDK      : $sdkRoot $sdkVersion"

# 直接注入等价环境：vcvars64.bat 会调用 reg.exe，在受限 shell 中被拦截。
$env:INCLUDE = @(
    (Join-Path $msvcTools "include"),
    (Join-Path $sdkRoot "Include\$sdkVersion\ucrt"),
    (Join-Path $sdkRoot "Include\$sdkVersion\shared"),
    (Join-Path $sdkRoot "Include\$sdkVersion\um"),
    (Join-Path $sdkRoot "Include\$sdkVersion\winrt")
) -join ";"
$env:LIB = @(
    (Join-Path $msvcTools "lib\x64"),
    (Join-Path $sdkRoot "Lib\$sdkVersion\ucrt\x64"),
    (Join-Path $sdkRoot "Lib\$sdkVersion\um\x64")
) -join ";"
$env:PATH = @(
    (Join-Path $msvcTools "bin\Hostx64\x64"),
    (Join-Path $sdkRoot "bin\$sdkVersion\x64"),
    $env:PATH
) -join ";"

# /showIncludes 前缀与代码页：中文语言包下 cl.exe 默认输出 "注意: 包含文件:"，
# Ninja 依赖记录会因此失效。统一英文输出，控制台仍按 UTF-8 显示中文日志。
$env:VSLANG = "1033"
try {
    [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding $false
} catch {
    Write-Warning "无法设置控制台编码为 UTF-8：$_"
}

# ---- vcpkg / ninja 默认值 ---------------------------------------------------
function Resolve-VcpkgRoot {
    if ($env:VCPKG_ROOT -and (Test-Path $env:VCPKG_ROOT)) { return $env:VCPKG_ROOT }
    foreach ($guess in @("D:\vcpkg", "C:\vcpkg", (Join-Path $env:USERPROFILE "vcpkg"))) {
        if (Test-Path (Join-Path $guess "scripts\buildsystems\vcpkg.cmake")) { return $guess }
    }
    Fail "未找到 vcpkg：请设置 VCPKG_ROOT 指向 vcpkg 根目录。"
}

$env:VCPKG_ROOT = Resolve-VcpkgRoot
if (-not $env:VCPKG_TRIPLET) { $env:VCPKG_TRIPLET = "x64-windows" }

if (-not (Get-Command ninja -ErrorAction SilentlyContinue)) {
    $ninjaDir = Get-LatestDir (Join-Path $env:VCPKG_ROOT "downloads\tools") "ninja-*"
    if ($ninjaDir) { $env:PATH = "$ninjaDir;$env:PATH" }
}
if (-not (Get-Command ninja -ErrorAction SilentlyContinue)) {
    Fail "找不到 ninja：请安装 ninja 或让 vcpkg 下载 ninja 工具。"
}

# ---- 执行 -------------------------------------------------------------------
$preset = "default"
if ($BuildDir -ne "build") {
    Write-Warning "CMakePresets 固定 binaryDir=build；-BuildDir 仅对 deps 探针生效。"
}

$buildArgs = @("--build", "--preset", $preset)
if ($Jobs -gt 0) { $buildArgs += @("--parallel", "$Jobs") }

function Invoke-Step([string]$Name, [scriptblock]$Body) {
    Write-Host "`n===== $Name ====="
    & $Body
    if ($LASTEXITCODE -ne 0) { Fail "$Name 失败（exit=$LASTEXITCODE）" }
}

switch ($Action) {
    "configure" { Invoke-Step "configure" { cmake --preset $preset } }
    "build" { Invoke-Step "build" { cmake @buildArgs } }
    "test" { Invoke-Step "test" { ctest --preset $preset } }
    "all" {
        Invoke-Step "configure" { cmake --preset $preset }
        Invoke-Step "build" { cmake @buildArgs }
        Invoke-Step "test" { ctest --preset $preset }
    }
    "deps" {
        # 依赖跟踪探针需要已构建的目录；顺带跑一次构建保证对象存在。
        Invoke-Step "build" { cmake @buildArgs }
        Invoke-Step "header-deps" {
            bash (Join-Path $PSScriptRoot "check_header_deps.sh") $BuildDir
        }
    }
}

Write-Host "`nOK: $Action 完成。工作目录: $root"
