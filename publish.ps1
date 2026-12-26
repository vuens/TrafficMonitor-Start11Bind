# 一键双端发布：编译（可选）→ 提交 → 推 GitHub → 推 Gitee → 核对两边 sha
# 用法：
#   .\publish.ps1                      # 自动提交信息
#   .\publish.ps1 -Message "修 xxx"     # 自定义提交信息
#   .\publish.ps1 -NoBuild             # 跳过编译（源码没动、只改文档时）
# 前置：本目录下有 include\（TrafficMonitor 的插件接口头）才会自动编译；
#       凭据走 Windows 凭据管理器 / 环境变量，脚本里不存令牌。
[CmdletBinding()]
param(
  [string]$Message = '',
  [switch]$NoBuild,
  [string]$Branch = 'main',
  [string]$GithubUrl = 'https://github.com/vuens/TrafficMonitor-Start11Bind.git',
  [string]$GiteeUrl  = 'https://gitee.com/vuens/TrafficMonitor-Start11Bind.git',
  [string]$AuthorName = 'vuens',
  [string]$AuthorEmail = 'vuens@users.noreply.github.com'
)

$ErrorActionPreference = 'Stop'
function Emit($k, $v) { "$k=$v" }

# 把用户名塞进 https 地址（不含令牌）：Windows 凭据管理器按「主机 + 用户名」存 PAT，
# 地址里没有用户名时会找不到凭据，而 GCM 交互被禁用，push 就会直接失败。
function WithUser([string]$url, [string]$user) {
  if ($url -match '^https://[^@/]+@') { return $url }
  if ($url -match '^https://(github\.com|gitee\.com)/(.+)$') { return "https://$user@$($Matches[1])/$($Matches[2])" }
  return $url
}

Push-Location $PSScriptRoot
try {
  # 0. 编译（只有头文件目录存在时才编）
  $inc = Join-Path $PSScriptRoot 'include'
  if (-not $NoBuild) {
    if (Test-Path -LiteralPath $inc) {
      & (Join-Path $PSScriptRoot 'build.ps1') -IncludeDir $inc
      if ($LASTEXITCODE -ne 0) { Emit result 'build-failed'; exit 3 }
    } else {
      Emit build 'skipped（没有 include\ 目录，跳过编译）'
    }
  }

  # 1. 提交
  if (-not $Message) { $Message = '更新 ' + (Get-Date -Format 'yyyy-MM-dd HH:mm') }
  if (-not (git config user.email)) {
    git config user.name  $AuthorName
    git config user.email $AuthorEmail
  }
  git add -A
  $staged = @(git diff --cached --name-only)
  if ($staged.Count -gt 0) {
    git commit -m $Message | Out-Null
    Emit commit "$($staged.Count) 个文件"
  } else {
    Emit commit 'nothing-to-commit'
  }
  $head = (git rev-parse HEAD).Trim()
  Emit head $head

  # 2. GitHub
  $ghPush = WithUser $GithubUrl $AuthorName
  git remote remove origin 2>$null | Out-Null
  git remote add origin $ghPush
  $out = (& git push -u origin $Branch 2>&1 | Out-String)
  if ($LASTEXITCODE -ne 0) { Emit result 'github-failed'; Emit detail (($out -split "`n" | Where-Object { $_.Trim() } | Select-Object -Last 3) -join ' | '); exit 4 }

  # 3. Gitee
  $gtPush = WithUser $GiteeUrl $AuthorName
  git remote remove gitee 2>$null | Out-Null
  git remote add gitee $gtPush
  $out = (& git push -u gitee $Branch 2>&1 | Out-String)
  if ($LASTEXITCODE -ne 0) { Emit result 'gitee-failed'; Emit detail (($out -split "`n" | Where-Object { $_.Trim() } | Select-Object -Last 3) -join ' | '); exit 5 }

  # 4. 核对两边 sha
  $gh = ''
  $gt = ''
  try { $l = (git ls-remote $GithubUrl "refs/heads/$Branch" 2>&1 | Out-String).Trim(); if ($l -match '^([0-9a-f]{40})') { $gh = $Matches[1] } } catch { }
  try { $l = (git ls-remote $GiteeUrl  "refs/heads/$Branch" 2>&1 | Out-String).Trim(); if ($l -match '^([0-9a-f]{40})') { $gt = $Matches[1] } } catch { }
  Emit github_sha $gh
  Emit gitee_sha  $gt
  if ($gh -eq $head -and $gt -eq $head) { Emit result 'pushed-both' }
  elseif ($gh -eq $head) { Emit result 'gitee-unverified' }
  else { Emit result 'push-unverified' }
}
finally { Pop-Location }
