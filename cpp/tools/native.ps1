param([string] $Program)
# Windows PowerShell may discard quotes in JSON passed to native commands.
# Use the Windows argument quoting rules and inherit the caller's streams.
if ($env:OS -ne "Windows_NT" -or !($args -match '"')) {
    & $Program @args
    exit $LASTEXITCODE
}
$launch = New-Object System.Diagnostics.ProcessStartInfo
$launch.FileName = $Program
$launch.UseShellExecute = $false
$launch.WorkingDirectory = $PWD.Path
$launch.Arguments = ($args | ForEach-Object {
    '"' + ($_ -replace '(\\*)"', '$1$1\"' -replace '(\\+)$', '$1$1') + '"'
}) -join ' '
$child = [System.Diagnostics.Process]::Start($launch)
$child.WaitForExit()
$code = $child.ExitCode
$child.Dispose()
exit $code
