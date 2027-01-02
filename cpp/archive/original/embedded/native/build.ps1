# PowerShell 7, Windows x64, VS 2022 Build Tools and SDK, Node 24+, Ninja.
param(
    [string]$Work = "$PSScriptRoot/../../../target/embedded-nativegc",
    [string]$PythonExe = "python.exe",
    [ValidateRange(1,64)][int]$Jobs = 6,
    [switch]$Configure
)
$ErrorActionPreference = "Stop"
$g = (New-Item -ItemType Directory -Force -Path $Work).FullName
$py = (Get-Command $PythonExe).Source
$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio/Installer/vswhere.exe"
$vs = & $vswhere -latest -products * -version "[17.0,18.0)" -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$vs) { throw "VS 2022 C++ x64 Build Tools required" }
function Invoke-EngineBuild([string]$Program,[string[]]$Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE) { throw "$Program failed ($LASTEXITCODE)" }
}
function Expand-EngineSource($Name,$Uri,$Hash,$Destination,$Marker,$Strip=0) {
    $archive = "$g/$Name"
    if (!(Test-Path -LiteralPath $archive)) {
        Invoke-EngineBuild curl.exe @("-fL","--retry","3",$Uri,"-o","$archive.partial")
        Move-Item -LiteralPath "$archive.partial" -Destination $archive
    }
    if ((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne $Hash) {
        throw "Checksum mismatch for $archive"
    }
    if (!(Test-Path -LiteralPath "$Destination/$Marker")) {
        New-Item -ItemType Directory -Path $Destination -Force | Out-Null
        Invoke-EngineBuild tar.exe @("-xf",$archive,"-C",$Destination,"--strip-components",$Strip)
    }
}
$sha = "f4733d37c16700aae7f43d3c5c2ecf3e9097bc75"
$c = "$g/Python-3.14.10"
$n = "$g/jsi/deps/nodejs"
Expand-EngineSource "Python-3.14.10.tgz" "https://www.python.org/ftp/python/3.14.10/Python-3.14.10.tgz" "9E4996C19AE5A3DF31F10C37723661F71D3455D73BD005F79DF7098E5CC13192" $g "Python-3.14.10/Python/gc.c"
Expand-EngineSource "zlib-ng.zip" "https://codeload.github.com/python/cpython-source-deps/zip/zlib-ng-2.2.4" "9F3BDE7D774704F0CF3C2C31CA2E7DBD7E448912E9AC9BD70A603B4987D0F00D" "$c/externals/zlib-ng-2.2.4" "zlib-ng.h.in" 1
Expand-EngineSource $sha "https://codeload.github.com/microsoft/v8-jsi/zip/$sha" "64C800A4772FA1E20ABF768F02F2DCDF4F04C8123B9409F6220424B23C439704" $g "v8-jsi-$sha/deps/nodejs/configure.py"
Expand-EngineSource "clang.tar.xz" "https://commondatastorage.googleapis.com/chromium-browser-clang/Win/clang-llvmorg-23-init-484-gf646b915-1.tar.xz" "DE6622EC6D9D22B00316C47B2EB59E6CB7DBCB2D5B59F04F18C94714D0B35066" "$g/clang" "bin/clang-cl.exe"
if (!(Test-Path "$g/jsi")) {
    New-Item -ItemType Junction -Path "$g/jsi" -Target "$g/v8-jsi-$sha" | Out-Null
}
if ((Get-Item "$g/jsi").Target -ne (Get-Item "$g/v8-jsi-$sha").FullName) { throw "Unexpected jsi junction" }
Invoke-EngineBuild $py @("-B","$PSScriptRoot/inject.py","--node",$n,"--python",$c)
$previous = @{}
foreach ($name in "PATH","GYP_MSVS_OVERRIDE_PATH","GYP_MSVS_VERSION","PYTHONUTF8","VSLANG","CL") {
    $previous[$name] = [Environment]::GetEnvironmentVariable($name)
}
Push-Location $c
try {
    $env:CL = "/MP2"
    $env:VSLANG = "1033"
    $env:PYTHONUTF8 = "1"
    $env:GYP_MSVS_OVERRIDE_PATH = $vs
    $env:GYP_MSVS_VERSION = "2022"
    $env:PATH = "$g/clang/bin;"+$env:PATH
    foreach ($project in "_freeze_module","pythoncore") {
        Invoke-EngineBuild "$vs/MSBuild/Current/Bin/amd64/MSBuild.exe" @("PCbuild/$project.vcxproj","/p:Configuration=Release","/p:Platform=x64","/p:KillPython=false","/m:2","/p:CL_MPCount=2","/p:UseMultiToolTask=true","/p:MultiProcMaxCount=2","/v:minimal","/nologo")
    }
    $env:CL = $previous["CL"]
    Set-Location $n
    if ($Configure -or !(Test-Path "out/Release/obj/libnode.ninja")) {
        $settings = "$g/jsi/src/libnode_settings.gypi"
        (Get-Content $settings | Where-Object { $_ -notmatch 'AdditionalLibraryDirectories.*VCToolsInstallDir' }) | Set-Content -Encoding utf8NoBOM $settings
        Invoke-EngineBuild $py @("configure.py","--ninja","--shared","--dest-cpu=x64","--clang-cl=23.0","--without-inspector","--with-intl=small-icu","--v8-disable-temporal-support","--openssl-no-asm","--disable-single-executable-application","--without-npm")
        Invoke-EngineBuild $py @("-B","$PSScriptRoot/normalize.py",$g)
    }
    Invoke-EngineBuild ninja @("-C","out/Release","-j",$Jobs,"libnode.dll")
} finally {
    Pop-Location
    foreach ($entry in $previous.GetEnumerator()) {
        [Environment]::SetEnvironmentVariable($entry.Key,$entry.Value)
    }
}
