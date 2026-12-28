param(
    [ValidateSet('Win32', 'x64')][string[]]$Platform = @('Win32', 'x64'),
    [ValidateSet('Debug', 'Release')][string]$Configuration = 'Release'
)
$ErrorActionPreference = 'Stop'
$msbuildPath = $null
$msbuildCommand = Get-Command msbuild.exe -CommandType Application -ErrorAction SilentlyContinue
if ($msbuildCommand) {
    $msbuildPath = $msbuildCommand.Source
} else {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path -LiteralPath $vswhere) {
        $msbuildPath = & $vswhere -latest -products '*' `
            -requires Microsoft.Component.MSBuild Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
            -find 'MSBuild\Current\Bin\amd64\MSBuild.exe' | Select-Object -First 1
        if ($LASTEXITCODE -ne 0) { throw 'Visual Studio discovery with vswhere failed' }
    }
}
if (-not $msbuildPath) {
    throw 'MSBuild with C++ build tools was not found. Use a Visual Studio/EWDK build environment, or install Visual Studio Build Tools with the Desktop development with C++ workload and a Windows SDK.'
}
Write-Host "Using MSBuild: $msbuildPath"
$repoRoot = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$root = Join-Path $repoRoot 'virtio-win-installers-bundler\QgaBAFunctions'
# Use the same SDK, headers and compiler settings as the DLL.
foreach ($targetPlatform in $Platform) {
    Write-Host "Building QGA callback tests: $targetPlatform|$Configuration"
    & $msbuildPath "$root\QgaBAFunctions.vcxproj" -restore -t:Rebuild -nologo -v:m `
        "-p:Platform=$targetPlatform" "-p:Configuration=$Configuration" -p:QgaBAFunctionsTests=true
    if ($LASTEXITCODE -ne 0) {
        throw "Callback test compilation failed for $targetPlatform (exit code $LASTEXITCODE)"
    }
    Write-Host "Running QGA callback tests: $targetPlatform|$Configuration"
    & "$root\bin\$targetPlatform\$Configuration\tests\QgaBAFunctionsTests.exe"
    if ($LASTEXITCODE -ne 0) {
        throw "Callback tests failed for $targetPlatform (exit code $LASTEXITCODE)"
    }
}
