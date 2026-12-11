#Requires -Version 5.1
# Testes unitarios da DLL sem GPU: compila tests\proxy_test.cpp (que inclui o
# fonte da DLL e troca o driver por um falso) e roda o executavel.
# Uso: powershell -ExecutionPolicy Bypass -File tests/proxy_test.ps1

$ErrorActionPreference = "Stop"
$repo = Split-Path -Parent $PSScriptRoot
& (Join-Path $repo "scripts\build_spider_proxy.ps1") -WithTests

# Pasta nova: o teste de rotacao precisa comecar sem spiderfix.log ao lado do exe.
$dir = Join-Path ([System.IO.Path]::GetTempPath()) ("spiderfix_unit_" + [Guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Path $dir | Out-Null
try {
    Copy-Item -LiteralPath (Join-Path $repo "release\proxy_test.exe") -Destination $dir
    & (Join-Path $dir "proxy_test.exe")
    $rc = $LASTEXITCODE
} finally {
    Remove-Item -LiteralPath $dir -Recurse -Force -ErrorAction SilentlyContinue
}
if ($rc -ne 0) {
    Write-Output "proxy_test FALHOU (codigo $rc)."
    exit 1
}
Write-Output "proxy_test passou."
exit 0
