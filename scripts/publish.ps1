# 一键发布到 GitHub（Windows PowerShell 5.1 / PowerShell 7 均可用）
#
# 交互式：      powershell -ExecutionPolicy Bypass -File scripts/publish.ps1
# 非交互式：    $env:GITHUB_TOKEN='ghp_xxx'; powershell -ExecutionPolicy Bypass -File scripts/publish.ps1 -Repo yourname/spate
# 只演练：      powershell -ExecutionPolicy Bypass -File scripts/publish.ps1 -Repo yourname/spate -DryRun
#
# 前提：GitHub 上已建好空仓库（不要勾选 README / gitignore / license）。

param(
    [string]$Repo = '',
    [string]$Token = $env:GITHUB_TOKEN,
    [switch]$DryRun,
    [string]$Tag = 'v1.0.0'
)

$ErrorActionPreference = 'Stop'
Set-Location (Split-Path -Parent $PSScriptRoot)

# 0) 工作区必须干净
$dirty = @(git status --porcelain)
if ($dirty.Count -gt 0) {
    Write-Host '工作区不干净，请先提交：' -ForegroundColor Yellow
    $dirty | ForEach-Object { Write-Host ('  ' + $_) }
    exit 1
}

if (-not $Repo) { $Repo = Read-Host 'GitHub 仓库（形如 yourname/spate）' }
if (-not $Token -and -not $DryRun) {
    $sec = Read-Host 'GitHub Personal Access Token（需要 repo 权限）' -AsSecureString
    $bstr = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($sec)
    $Token = [Runtime.InteropServices.Marshal]::PtrToStringAuto($bstr)
}

Write-Host ('当前提交：' + (git log --oneline -1))

# 1) 打标签
$existing = @(git tag -l $Tag)
if ($existing.Count -eq 0) {
    if (-not $DryRun) {
        git tag -a $Tag -m ('spsc::spate ' + $Tag)
        Write-Host ('已创建标签 ' + $Tag)
    } else {
        Write-Host ('[DryRun] 将创建标签 ' + $Tag)
    }
}

# 2) 配置 remote（带 token 时走 https）
if ($Token) {
    $url = 'https://x-access-token:' + $Token + '@github.com/' + $Repo + '.git'
} else {
    $url = 'https://github.com/' + $Repo + '.git'
}
git remote remove origin 2>$null
git remote add origin $url

if ($DryRun) {
    Write-Host '[DryRun] 将执行：git push -u origin main --follow-tags' -ForegroundColor Cyan
    git remote -v
    exit 0
}

# 3) 推送
git push -u origin main --follow-tags
if ($LASTEXITCODE -ne 0) { Write-Host 'push 失败' -ForegroundColor Red; exit 1 }

# 4) 从 remote URL 中抹掉 token，避免留在 .git/config
git remote set-url origin ('https://github.com/' + $Repo + '.git')
Write-Host ('已发布：https://github.com/' + $Repo) -ForegroundColor Green