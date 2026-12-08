 <#
.SYNOPSIS
在 Linux 容器里编译并跑基准（Windows 侧入口）。

.DESCRIPTION
同步 src/ 与 third_party/ 到容器，然后在容器内用 g++-14 -O3 -march=native 编译两个基准文件，
按需运行。容器需要 libbenchmark-dev（apt 安装即可，1.8.x 可用）。

.EXAMPLE
pwsh -File tools/run_bench_linux.ps1
pwsh -File tools/run_bench_linux.ps1 -Filter 'scenario/' -MinTime 1s
#>

[CmdletBinding()]
param(
    [string]$Filter = '',
    [string]$MinTime = '0.25s',
    [string]$Container = 'my-ubuntu24'
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Push-Location $root
try {
    Write-Host "== 同步源码到 ${Container}:/work" -ForegroundColor Cyan
    docker exec $Container bash -lc 'mkdir -p /work/tools'
    if ($LASTEXITCODE -ne 0) { throw "容器 $Container 不可用（docker exec mkdir 失败）" }

    docker cp "src/." "${Container}:/work/src/"
    if ($LASTEXITCODE -ne 0) { throw "docker cp src 失败" }
    docker cp "third_party/." "${Container}:/work/third_party/"
    docker cp "tools/bench_linux_build.sh" "${Container}:/work/tools/bench_linux_build.sh"
    if ($LASTEXITCODE -ne 0) { throw "docker cp tools 失败" }

    Write-Host "== 容器内编译并运行（filter='$Filter', min_time=$MinTime）" -ForegroundColor Cyan
    docker exec $Container bash /work/tools/bench_linux_build.sh $Filter $MinTime
    if ($LASTEXITCODE -ne 0) { throw "容器内基准失败（rc=$LASTEXITCODE）" }
}
finally {
    Pop-Location
}
