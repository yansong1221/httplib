# 一键本地 HttpArena 压测（Windows -> WSL 入口）。
# 参数原样透传给 benchmark/run-local.sh；常用环境变量（如 $env:PROFILES）会由 WSL 继承。
$ErrorActionPreference = 'Stop'

$scriptPath = Join-Path $PSScriptRoot 'run-local.sh'
if (-not (Test-Path -LiteralPath $scriptPath)) {
    throw "找不到 $scriptPath"
}

$wslPath = [regex]::Replace(($scriptPath -replace '\\', '/'), '^([A-Za-z]):', {
    param($m)
    '/mnt/' + $m.Groups[1].Value.ToLower()
})

$parts = New-Object System.Collections.Generic.List[string]
$parts.Add("bash '$wslPath'")
foreach ($a in $args) {
    $escaped = ([string]$a).Replace("'", "'\''")
    $parts.Add("'$escaped'")
}

& wsl.exe -e bash -lc ($parts -join ' ')
exit $LASTEXITCODE
