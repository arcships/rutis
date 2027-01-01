# Verified Windows x64 package inputs, with no engine source checkout.
param(
    [string]$PythonExe = "python.exe",
    [string]$Toolchain = "C:/msys64/ucrt64",
    [string]$Work = "$PSScriptRoot/../../target/embedded-stock",
    [switch]$Backing,
    [switch]$Benchmark
)
$ErrorActionPreference = "Stop"
function Invoke-RutisChecked([string]$Program, [string[]]$Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program failed ($LASTEXITCODE)" }
}
$root = (Resolve-Path "$PSScriptRoot/../..").Path
$py = (Get-Command $PythonExe).Source
$homeDir = & $py -c "import sys,struct; assert sys.version_info[:2]==(3,14) and struct.calcsize('P')==8; print(sys.base_prefix)"
if ($LASTEXITCODE -or !(Test-Path "$homeDir/python314.dll")) { throw "Windows CPython 3.14 x64 with development headers required" }
$oldHome = $env:RUTIS_PYTHON_HOME
$before = $env:PATH
try {
    $env:PATH = "$homeDir;$Toolchain/bin;$before"
    $out = (New-Item -ItemType Directory -Path $Work -Force).FullName
    $env:RUTIS_PYTHON_HOME = $homeDir
    $id = "microsoft.javascript.libnode.win-x64"
    $version = "26.3.28"
    $archive = "$out/libnode.zip"
    if (!(Test-Path $archive)) {
        Invoke-WebRequest "https://api.nuget.org/v3-flatcontainer/$id/$version/$id.$version.nupkg" -OutFile $archive
    }
    if ((Get-FileHash -Algorithm SHA256 -Path $archive).Hash -ne "98522CE8B126CE2E6AF38E93ADCF7B7BB5C64C4046753601C1FE4E8827684831") {
        throw "Incorrect libnode archive"
    }
    Expand-Archive -LiteralPath $archive -DestinationPath "$out/node" -Force
    $fixtures = "$out/packages"
    if (!(Test-Path "$fixtures/.ready") -or !(Test-Path "$fixtures/a/crc32c-2.9.post0.dist-info")) {
        Invoke-RutisChecked $py @("-B", "$root/cpp/tests/embedded_prepare.py", $fixtures)
        Set-Content -Path "$fixtures/.ready" -Value $version
    }
    $example = "$out/example"
    if (!(Test-Path -LiteralPath $example)) {
        Copy-Item -LiteralPath "$root/cpp/embedded/example" -Destination $example -Recurse
    }
    $build = "$out/stock"
    $headers = ""
    if ($Backing) {
        $nodeVersion = "26.15.0"
        if ((Get-Item "$out/node/runtimes/win-x64/native/libnode.dll").VersionInfo.ProductVersion -ne $nodeVersion) {
            throw "The V8 adapter requires libnode $nodeVersion"
        }
        $archive = "$out/node-v$nodeVersion-headers.tar.gz"
        if (!(Test-Path -LiteralPath $archive)) {
            Invoke-WebRequest "https://nodejs.org/dist/v$nodeVersion/node-v$nodeVersion-headers.tar.gz" -OutFile $archive
        }
        if ((Get-FileHash -Algorithm SHA256 -LiteralPath $archive).Hash -ne "2C0357E2B36E35B7C4CAB98DA6C09E21765C83165DA7842FAEDC7BB09133B176") {
            throw "Incorrect Node header archive"
        }
        Invoke-RutisChecked tar.exe @("-xf",$archive,"-C",$out)
        $headers = "$out/node-v$nodeVersion/include/node"
        $build = "$out/store"
    }
    Invoke-RutisChecked cmake @("-S", $root, "-B", $build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
        "-DBUILD_TESTING=ON", "-DRUTIS_EMBEDDED_PACKAGES=ON", "-DOPENSSL_ROOT_DIR=$Toolchain",
        "-DPython3_EXECUTABLE=$py", "-DPython3_ROOT_DIR=$homeDir", "-DRUTIS_LIBNODE_ROOT=$out/node",
        "-DRUTIS_NODE_HEADERS=$headers", "-DRUTIS_EMBEDDED_FIXTURES=$fixtures")
    Invoke-RutisChecked cmake @("--build", $build, "--parallel", "3", "--target", "rutis-host", "rutis-embedded-host", "rutis-embedded-values")
    Invoke-RutisChecked ctest @("--test-dir", $build, "--output-on-failure", "--no-tests=error", "-R", "^embedded-")
    if ($Benchmark) {
        $embedded = "$build/cpp/embedded/rutis-embedded-host.exe"
        $process = "$build/cpp/rutis-host.exe"
        Invoke-RutisChecked $py @("-B","$root/cpp/bench/embedded.py",$embedded,$process,$fixtures,"$out/results.json")
        Invoke-RutisChecked $py @("-B","$root/cpp/bench/embedded_scale.py",$embedded,$process,$fixtures,"$out/scale.json")
    }
} finally {
    $env:RUTIS_PYTHON_HOME = $oldHome
    $env:PATH = $before
}
