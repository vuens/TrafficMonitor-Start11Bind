# 编译 Start11Bind 插件（PowerShell 版，避免 cmd 批处理的编码问题）
#
# 前置：
#   1. 装 Visual Studio 2022（或 Build Tools 2022），带 C++ 工作负载；
#   2. 把 TrafficMonitor 源码里的 src/include/PluginInterface.h 放到本目录的 include\ 下。
#
# 用法：
#   .\build.ps1                       # 自动找 vcvars64.bat、用 .\include
#   .\build.ps1 -VcVars "C:\...\vcvars64.bat"
#   .\build.ps1 -IncludeDir "D:\tm\src\include"

param(
    [string]$VcVars = '',
    [string]$IncludeDir = ''
)

$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $here

# ---------------- 找 vcvars64.bat ----------------
function Find-VcVars {
    if ($VcVars) {
        if (Test-Path $VcVars) { return $VcVars }
        throw "指定的 vcvars64.bat 不存在: $VcVars"
    }
    if ($env:VCVARS64 -and (Test-Path $env:VCVARS64)) { return $env:VCVARS64 }

    # 用 vswhere 定位（VS 2017 及以上都自带）
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        $p = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find 'VC\Auxiliary\Build\vcvars64.bat' 2>$null
        if ($p) { return ($p | Select-Object -First 1) }
    }

    # 常见安装位置兜底
    $globs = @(
        "$env:ProgramFiles\Microsoft Visual Studio\2022\*\VC\Auxiliary\Build\vcvars64.bat",
        "${env:ProgramFiles(x86)}\Microsoft Visual Studio\2022\*\VC\Auxiliary\Build\vcvars64.bat",
        "$env:ProgramFiles\Microsoft Visual Studio\2019\*\VC\Auxiliary\Build\vcvars64.bat",
        "${env:ProgramFiles(x86)}\Microsoft Visual Studio\2019\*\VC\Auxiliary\Build\vcvars64.bat"
    )
    foreach ($g in $globs) {
        $hit = Get-ChildItem $g -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($hit) { return $hit.FullName }
    }
    throw "找不到 vcvars64.bat。请装 Visual Studio 2022 的 C++ 工作负载，或用 -VcVars 指定路径。"
}

$vcv = Find-VcVars
Write-Host "vcvars: $vcv"

$out = cmd /c "call `"$vcv`" >nul 2>&1 && set"
foreach ($l in $out) {
    if ($l -match '^([A-Za-z_][A-Za-z0-9_]*)=') {
        $i = $l.IndexOf('=')
        [Environment]::SetEnvironmentVariable($l.Substring(0, $i), $l.Substring($i + 1), 'Process')
    }
}

# ---------------- 找插件接口头 ----------------
if (-not $IncludeDir) { $IncludeDir = Join-Path $here 'include' }
if (-not (Test-Path (Join-Path $IncludeDir 'PluginInterface.h'))) {
    throw "找不到 PluginInterface.h。请把 TrafficMonitor 源码里的 src/include/PluginInterface.h 放到 $IncludeDir\ 下，或用 -IncludeDir 指定目录。"
}
Write-Host "include: $IncludeDir"

Remove-Item *.dll, *.lib, *.exp, *.obj -Force -ErrorAction SilentlyContinue

$clArgs = @(
    '/nologo', '/LD', '/EHsc', '/MT', '/O2', '/utf-8', '/DUNICODE', '/D_UNICODE',
    "/I$IncludeDir",
    'src\Start11Bind.cpp', '/Fe:Start11Bind.dll',
    '/link', 'user32.lib', 'comctl32.lib', 'advapi32.lib', 'gdi32.lib',
    'ole32.lib', 'oleaut32.lib', 'uiautomationcore.lib'
)
& cl.exe @clArgs
if ($LASTEXITCODE -ne 0) { throw "编译失败，退出码 $LASTEXITCODE" }

$dll = Join-Path $here 'Start11Bind.dll'
if (-not (Test-Path $dll)) { throw '没有生成 Start11Bind.dll' }
Write-Host ("编译成功: {0} ({1:N0} 字节)" -f $dll, (Get-Item $dll).Length)
