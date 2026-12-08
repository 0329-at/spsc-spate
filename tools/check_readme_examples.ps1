# check_readme_examples.ps1 —— 把 README 里的每个 ```cpp 代码块当独立程序编译并运行
#
# 目的：README 声称"每段都是完整程序、复制就能跑"，这个脚本负责证明它。
# 约定：含 `int main` 的代码块视为完整程序，必须编译通过、退出码为 0。
#
# 用法（在仓库根目录）：
#   powershell -ExecutionPolicy Bypass -File tools/check_readme_examples.ps1
#
# 退出码：0 = 全部通过；1 = 有代码块编译失败或运行失败。

$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot
Push-Location $root
try {
    $compiler = 'F:\mingw64\bin\g++.exe'
    if (-not (Test-Path $compiler)) {
        $compiler = 'g++'
    }

    $readme = Get-Content -Raw 'README.md'
    $blocks = [regex]::Matches($readme, '(?s)```cpp\r?\n(.*?)```')
    $outDir = Join-Path $root 'build\readme_check'
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null

    $index  = 0
    $failed = 0
    foreach ($block in $blocks) {
        $code = $block.Groups[1].Value
        if ($code -notmatch 'int main') {
            continue   # 片段，不当作程序
        }
        $index++
        $src  = Join-Path $outDir "ex_$index.cpp"
        $exe  = Join-Path $outDir "ex_$index.exe"
        [IO.File]::WriteAllText($src, $code, (New-Object System.Text.UTF8Encoding($false)))

        $compileLog = & $compiler -std=c++23 -O2 -I src $src -o $exe -pthread 2>&1
        if ($LASTEXITCODE -ne 0) {
            Write-Host "FAIL compile: ex_$index.cpp" -ForegroundColor Red
            $compileLog | Select-Object -First 20 | ForEach-Object { Write-Host "  $_" }
            $failed++
            continue
        }

        $output  = & $exe
        $code_rc = $LASTEXITCODE
        if ($code_rc -ne 0) {
            Write-Host "FAIL run:     ex_$index.cpp (exit $code_rc)" -ForegroundColor Red
            $output | ForEach-Object { Write-Host "  $_" }
            $failed++
            continue
        }
        Write-Host ("ok   ex_{0}: {1}" -f $index, ($output -join ' | ')) -ForegroundColor Green
    }

    if ($index -eq 0) {
        Write-Host '没有找到完整程序（含 int main 的 ```cpp 代码块）' -ForegroundColor Yellow
        exit 1
    }
    if ($failed -ne 0) {
        Write-Host "$failed/$index 个 README 示例失败" -ForegroundColor Red
        exit 1
    }
    Write-Host "全部 $index 个 README 示例编译并运行通过" -ForegroundColor Green
    exit 0
}
finally {
    Pop-Location
}
