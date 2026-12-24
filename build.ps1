[CmdletBinding()]
param(
    [ValidateSet('All', 'x64', 'x86')]
    [string]$Architecture = 'All',

    [switch]$SkipTests
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'

# Some terminal hosts provide both "Path" and "PATH" in the Windows
# environment block. MSBuild treats environment keys case-insensitively and
# cannot start cl.exe when both spellings are present.
$pathKeys = @([Environment]::GetEnvironmentVariables().Keys | Where-Object { $_ -ieq 'Path' })
if ($pathKeys -contains 'Path' -and $pathKeys -contains 'PATH') {
    [Environment]::SetEnvironmentVariable('PATH', $null, 'Process')
}

if (-not (Test-Path -LiteralPath $vswhere)) {
    throw 'Visual Studio Installer (vswhere.exe) was not found.'
}

$installationPath = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $installationPath) {
    throw 'Visual Studio 2022 C++ Build Tools were not found.'
}

$msbuild = Join-Path $installationPath 'MSBuild\Current\Bin\MSBuild.exe'
if (-not (Test-Path -LiteralPath $msbuild)) {
    throw "MSBuild was not found at: $msbuild"
}

$platforms = switch ($Architecture) {
    'x64' { @('x64') }
    'x86' { @('Win32') }
    default { @('x64', 'Win32') }
}

foreach ($platform in $platforms) {
    & $msbuild (Join-Path $root 'DiskSpace.vcxproj') /m /restore /p:Configuration=Release /p:Platform=$platform /v:minimal
    if ($LASTEXITCODE -ne 0) {
        throw "Plugin build failed for $platform."
    }

    & $msbuild (Join-Path $root 'AntigravityQuota.vcxproj') /m /p:Configuration=Release /p:Platform=$platform /v:minimal
    if ($LASTEXITCODE) { throw "Gemini build failed for $platform." }

    & $msbuild (Join-Path $root 'AIUsage\ClaudeUsagePlugin.sln') /m /p:Configuration=Release /p:Platform=$platform /v:minimal
    if ($LASTEXITCODE) { throw "AI Usage build failed for $platform." }

    if (-not $SkipTests) {
        & $msbuild (Join-Path $root 'GeminiQuotaLimitTests.vcxproj') /m /p:Configuration=Release /p:Platform=$platform /v:minimal
        if ($LASTEXITCODE) { throw "Gemini test build failed for $platform." }
        & (Join-Path $root "build\tests\$platform\GeminiQuotaLimitTests.exe")
        if ($LASTEXITCODE) { throw "Gemini tests failed for $platform." }

        & $msbuild (Join-Path $root 'DiskSpaceSmokeTest.vcxproj') /m /restore /p:Configuration=Release /p:Platform=$platform /v:minimal
        if ($LASTEXITCODE -ne 0) {
            throw "Smoke-test build failed for $platform."
        }

        $testExe = Join-Path $root "build\tests\$platform\DiskSpaceSmokeTest.exe"
        $pluginDll = Join-Path $root "dist\$platform\DiskSpace.dll"
        & $testExe $pluginDll
        if ($LASTEXITCODE -ne 0) {
            throw "Smoke test failed for $platform."
        }
    }
}

Write-Host 'Build completed successfully.'
