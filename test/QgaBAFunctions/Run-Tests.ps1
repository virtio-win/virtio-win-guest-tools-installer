param(
    [ValidateSet('Win32', 'x64', 'ARM64')][string]$Platform = 'Win32',
    [ValidateSet('Debug', 'Release')][string]$Configuration = 'Release'
)
$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$root = Join-Path $repoRoot 'virtio-win-installers-bundler\QgaBAFunctions'
# Use the same SDK, headers and compiler settings as the DLL.
& msbuild.exe "$root\QgaBAFunctions.vcxproj" -restore -t:Rebuild -nologo -v:m `
    "-p:Platform=$Platform" "-p:Configuration=$Configuration" -p:QgaBAFunctionsTests=true
if ($LASTEXITCODE -ne 0) { throw 'Callback test compilation failed' }
& "$root\bin\$Platform\$Configuration\tests\QgaBAFunctionsTests.exe"
if ($LASTEXITCODE -ne 0) { throw 'Callback tests failed' }
