[CmdletBinding()]
param(
    [ValidateSet('All', 'x64', 'x86')]
    [string]$Architecture = 'All'
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression.FileSystem
foreach ($arch in 'x64','x86') {
    if ($Architecture -ne 'All' -and $Architecture -ne $arch) { continue }
    $platform = if ($arch -eq 'x64') { 'x64' } else { 'Win32' }
    $ai = if ($arch -eq 'x64') { 'AIUsage/build/x64/Release/plugins' } else { 'AIUsage/build/Release/plugins' }
    $files = [ordered]@{}
    foreach ($doc in 'README.md','README.en.md','LICENSE','LICENSE-TrafficMonitor','THIRD_PARTY_NOTICES.md','AIUsage/LICENSE','AIUsage/NOTICE.md','AIUsage/PRIVACY.md') {
        $files[$doc] = $doc
    }
    foreach ($dll in 'DiskSpace.dll','AntigravityQuota.dll') {
        $files["plugins/$dll"] = "dist/$platform/$dll"
    }
    foreach ($file in 'ClaudeUsagePlugin.dll','ClaudeUsagePlugin/claude-web-helper.ps1',
             'ClaudeUsagePlugin/helper/claude-web-helper/index.mjs',
             'ClaudeUsagePlugin/helper/claude-web-helper/package.json',
             'ClaudeUsagePlugin/helper/claude-web-helper/package-lock.json') {
        $files["plugins/$file"] = "$ai/$file"
    }
    $output = Join-Path $PSScriptRoot "dist/TrafficMonitor-Plugins-$arch.zip"
    $tmp = "$output.$([guid]::NewGuid()).tmp"
    $zip = [IO.Compression.ZipFile]::Open($tmp, 'Create')
    try {
        foreach ($entry in $files.GetEnumerator()) {
            $source = Join-Path $PSScriptRoot $entry.Value
            [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $source, $entry.Key)
        }
    } finally {
        $zip.Dispose()
    }
    Move-Item -LiteralPath $tmp -Destination $output -Force
    Get-FileHash -LiteralPath $output
}
