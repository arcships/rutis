# Quick rebuild from an existing PowerShell session. Use build_ftlc.py --test for the suite.
param(
    [string]$Compiler = $env:FTLC,
    [ValidateRange(1, 256)][int]$Jobs = 4,
    [switch]$Release,
    [switch]$WithoutModules
)
$ErrorActionPreference = 'Stop'
$target = Join-Path (Split-Path -Parent $PSScriptRoot) 'target/ftlc'
if (!$Compiler) {
    $localCompiler = Join-Path $target 'toolchain/ftlc.exe'
    if (Test-Path -LiteralPath $localCompiler) { $Compiler = $localCompiler }
    else { $Compiler = (Get-Command ftlc.exe -CommandType Application).Source }
}
$bin = Join-Path $target 'bin'
$opt = '-O0'
if ($Release) {
    $bin = Join-Path $target 'release'
    $opt = '-O3'
}
if (!$WithoutModules) {
    $options = @('-B', "$PSScriptRoot/build_ftlc.py", '--compiler', $Compiler, '--out-dir', $bin, '-j', $Jobs)
    if ($Release) { $options += '--release' }
    & python @options
    if ($LASTEXITCODE -ne 0) { throw "Module host build failed with exit code $LASTEXITCODE" }
    return
}
[void][System.IO.Directory]::CreateDirectory($bin)
$sources = (Get-ChildItem -LiteralPath "$PSScriptRoot/src" -Filter '*.cpp' -File | Where-Object Name -ne 'main.cpp' | Sort-Object Name).FullName
$sources += "$PSScriptRoot/src/main.cpp"
& $Compiler --cache=off '-std=c++23' $opt "-j$Jobs" "-I$PSScriptRoot/include" @sources -o "$bin/rutis-host.exe"
if ($LASTEXITCODE -ne 0) { throw "FTLC failed with exit code $LASTEXITCODE" }
