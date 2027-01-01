param(
    [Parameter(Mandatory)][string]$Headers,
    [Parameter(Mandatory)][string]$NodeLib,
    [Parameter(Mandatory)][string]$OutDir
)
$ErrorActionPreference = 'Stop'
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
if (!(Test-Path $vswhere)) { throw 'MSVC x64 Build Tools are required for the V8 adapter' }
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$vs) { throw 'Install MSVC x64 Build Tools and the Windows SDK' }
Import-Module "$vs/Common7/Tools/Microsoft.VisualStudio.DevShell.dll"
Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
Push-Location $OutDir
try {
    & cl.exe /nologo /std:c++20 /Zc:__cplusplus /O2 /EHsc /MD /LD /DNAPI_VERSION=9 /DBUILDING_NODE_EXTENSION "/I$Headers" "$PSScriptRoot/backing.cpp" $NodeLib /link /OUT:rutis-backing.dll
    if ($LASTEXITCODE) { throw 'Cannot build the V8 backing store adapter' }
} finally { Pop-Location }
