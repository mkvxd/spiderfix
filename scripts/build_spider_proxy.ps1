[CmdletBinding()]
param(
    # Tambem compila tests\proxy_test.cpp em release\proxy_test.exe (testes sem GPU).
    [switch]$WithTests
)

$ErrorActionPreference = "Stop"

if (-not [Environment]::Is64BitProcess) { throw "Rode em PowerShell x64. Alvo e x64 e ml64 nao existe em x86." }

$Repo = Split-Path -Parent $PSScriptRoot
$SrcDir = Join-Path $Repo "src"
$OutDir = Join-Path $Repo "release"
$Src = Join-Path $SrcDir "SpiderD3D12Proxy.cpp"
$Asm = Join-Path $SrcDir "D3D12ProxyStubs.asm"
$Def = Join-Path $SrcDir "d3d12_proxy.def"
$Rc = Join-Path $SrcDir "spiderfix.rc"
$Out = Join-Path $OutDir "d3d12.dll"
$Obj = Join-Path $OutDir "D3D12Proxy.obj"
$AsmObj = Join-Path $OutDir "D3D12ProxyStubs.obj"
$ResObj = Join-Path $OutDir "spiderfix.res"

foreach ($f in @($Src, $Asm, $Def, $Rc)) {
    if (!(Test-Path -LiteralPath $f)) { throw "Nao encontrei: $f" }
}

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
# PDB de um build anterior e reaproveitado pelo link: a idade gravada na DLL
# sobe e o binario deixa de ser reprodutivel. Sempre comeca do zero.
foreach ($stale in @("d3d12.pdb", "vc140.pdb")) {
    Remove-Item -LiteralPath (Join-Path $OutDir $stale) -Force -ErrorAction SilentlyContinue
}

$vcvars = $vswhereDir = $null
# Ja num dev env x64 (CI apos msvc-dev-cmd): nao roda vswhere/vcvars de novo.
if ($env:VSCMD_ARG_TGT_ARCH -ne "x64") {
    foreach ($c in @(
        "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe",
        "${env:ProgramFiles}\Microsoft Visual Studio\Installer\vswhere.exe"
    )) {
        if (Test-Path -LiteralPath $c) {
            $vswhereDir = Split-Path -Parent $c
            $vsPath = & $c -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
            $candidate = "$vsPath\VC\Auxiliary\Build\vcvars64.bat"
            if ($vsPath -and (Test-Path -LiteralPath $candidate)) { $vcvars = $candidate }
            break
        }
    }
}

$clArgs = @("/nologo", "/EHsc", "/std:c++17", "/O2", "/MT", "/W4", "/WX", "/permissive-",
    "/Zi", "/guard:cf", "/DNDEBUG", "/DWIN32_LEAN_AND_MEAN", "/LD", "/Brepro",
    $Src, $AsmObj, $ResObj, "/Fe:$Out", "/Fo:$Obj", "/Fd:$(Join-Path $OutDir 'vc140.pdb')",
    "/link", "/DEF:$Def", "/DEBUG", "/OPT:REF", "/OPT:ICF", "/GUARD:CF", "/MACHINE:X64",
    "/Brepro", "/PDBALTPATH:%_PDB%",
    "user32.lib")

if ($vcvars) {
    # Importa o ambiente do vcvars via .cmd temporario (quotacao estavel no PS 5.1 e 7+).
    $tmpCmd = Join-Path ([System.IO.Path]::GetTempPath()) ("spiderfix_vcvars_" + [Guid]::NewGuid().ToString("N") + ".cmd")
    # vcvars do VS 18 chama vswhere pelo PATH; sem isso imprime "nao reconhecido".
    "@echo off`r`nset `"PATH=$vswhereDir;%PATH%`"`r`ncall `"$vcvars`" >nul`r`nset" | Set-Content -LiteralPath $tmpCmd -Encoding Ascii
    try {
        foreach ($line in (& cmd /s /c "`"$tmpCmd`"")) {
            $i = $line.IndexOf("=")
            if ($i -gt 0) { Set-Item -Path ("env:" + $line.Substring(0, $i)) -Value $line.Substring($i + 1) }
        }
    } finally {
        Remove-Item -LiteralPath $tmpCmd -Force -ErrorAction SilentlyContinue
    }
} elseif ($env:VSCMD_ARG_TGT_ARCH -and ($env:VSCMD_ARG_TGT_ARCH -ne "x64")) {
    throw "Ambiente de build aponta para $($env:VSCMD_ARG_TGT_ARCH), precisa de x64 (Developer PowerShell x64)."
}

foreach ($t in @("cl.exe", "ml64.exe", "link.exe", "rc.exe")) {
    if (-not (Get-Command $t -ErrorAction SilentlyContinue)) { throw "$t nao encontrado. Rode via Developer PowerShell x64 ou instale MSVC x64 + SDK." }
}

# ml64 nao aceita /Brepro; o timestamp do PE final vem do link /Brepro.
& ml64.exe /nologo /WX /Zi /c /Fo $AsmObj $Asm
if ($LASTEXITCODE -ne 0) { throw "ml64 falhou: $LASTEXITCODE" }

& rc.exe /nologo /fo $ResObj $Rc
if ($LASTEXITCODE -ne 0) { throw "rc falhou: $LASTEXITCODE" }

& cl.exe @clArgs
if ($LASTEXITCODE -ne 0) { throw "cl falhou: $LASTEXITCODE" }

if (!(Test-Path -LiteralPath (Join-Path $OutDir "d3d12.pdb"))) { Write-Warning "PDB nao gerado em $OutDir." }

Write-Host "Build OK: $Out"

if ($WithTests) {
    # O teste inclui o .cpp da DLL: mesmas flags de aviso, sem /LD nem .def.
    $TestExe = Join-Path $OutDir "proxy_test.exe"
    & cl.exe /nologo /EHsc /std:c++17 /Od /MT /W4 /WX /permissive- /DWIN32_LEAN_AND_MEAN `
        (Join-Path $Repo "tests\proxy_test.cpp") "/Fe:$TestExe" "/Fo:$(Join-Path $OutDir 'proxy_test.obj')" `
        /link user32.lib
    if ($LASTEXITCODE -ne 0) { throw "cl (testes) falhou: $LASTEXITCODE" }
    Write-Host "Testes OK: $TestExe"
}
