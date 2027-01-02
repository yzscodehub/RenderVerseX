#requires -Version 7.0
<#
.SYNOPSIS
    Check the bytes of one local RenderVerseX scene using a separately recorded
    package.json SHA-256. No engine, SDK, repository or network is required.
.DESCRIPTION
    Only reads files. This checks transfer integrity, not license, hardware,
    runtime behavior, provenance of the supplied digest or Shipping eligibility.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Package,
    [Parameter(Mandatory)][ValidatePattern('^[a-fA-F0-9]{64}$')][string]$ManifestSha256
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Assert-OrdinaryEntry([System.IO.FileSystemInfo]$Entry) {
    if (($Entry.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
        throw "Links and junctions are not part of a scene package: $($Entry.FullName)"
    }
}

# Normalize lexically before looking up any user-supplied directory.
if ($Package -match '^[\\/]{2}' -or $Package -match '^[^\\/]+::') {
    throw 'Package must use a local filesystem path.'
}
$base = $ExecutionContext.SessionState.Path.CurrentFileSystemLocation.ProviderPath
$full = [System.IO.Path]::GetFullPath($Package, $base)
if ($full -notmatch '^[A-Za-z]:[\\/]' -or $full.Substring(2).Contains(':')) {
    throw 'Package must use a local Windows drive.'
}
$volume = [System.IO.DriveInfo]::new([System.IO.Path]::GetPathRoot($full))
if ($volume.DriveType -notin @([System.IO.DriveType]::Fixed, [System.IO.DriveType]::Removable)) {
    throw 'The scene must be on a local fixed or removable drive.'
}
$root = [System.IO.DirectoryInfo]::new($full)
$walk = [System.Collections.Generic.Stack[System.IO.DirectoryInfo]]::new()
for ($current = $root; $null -ne $current; $current = $current.Parent) {
    $walk.Push($current)
}
while ($walk.Count) {
    $current = $walk.Pop()
    if (-not $current.Exists) { throw 'Package directory does not exist.' }
    Assert-OrdinaryEntry $current
}
$manifest = Get-Item -LiteralPath (Join-Path $root.FullName 'package.json') -Force
Assert-OrdinaryEntry $manifest
if ($manifest -isnot [System.IO.FileInfo] -or $manifest.Length -gt 64MB) {
    throw 'Expected a regular package manifest.'
}
# Parse exactly the bytes bound to the external digest.
[byte[]]$raw = [System.IO.File]::ReadAllBytes($manifest.FullName)
$stream = [System.IO.MemoryStream]::new($raw, $false)
try { $identity = (Get-FileHash -Algorithm SHA256 -InputStream $stream).Hash }
finally { $stream.Dispose() }
if ($identity -ne $ManifestSha256) { throw 'The manifest differs from the supplied digest.' }
$json = [System.Text.UTF8Encoding]::new($false, $true).GetString($raw)
$description = ConvertFrom-Json -InputObject $json -AsHashtable -Depth 64
if ($description.schema -cne 'RVX.LocalCookedScene' -or $description.schemaVersion -ne 1 -or
    $description.platform -cne 'windows-x64' -or $description.launcher -cne 'Launch.ps1' -or
    $description.scene -cnotin @('rainfall-gorge', 'bistro-showcase', 'authored-living-room', 'roadside-station')) {
    throw 'Unknown local scene contract.'
}
$pending = [System.Collections.Generic.Dictionary[string,object]]::new([System.StringComparer]::Ordinal)
$distinct = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
foreach ($item in $description.files) {
    $path = $item.path
    if ($path -isnot [string] -or $path -match '(^|/)(\.{0,2})(/|$)|[\\:\x00-\x1f]' -or
        $path -ieq 'package.json' -or -not $distinct.Add($path) -or
        $item.sha256 -isnot [string] -or $item.sha256 -cnotmatch '^[0-9a-f]{64}$' -or
        ($item.bytes -isnot [int] -and $item.bytes -isnot [long]) -or $item.bytes -lt 0) {
        throw "Invalid or repeated inventory entry: $path"
    }
    $pending.Add($path, $item)
}
foreach ($name in @('Launch.ps1','RenderVerseSamplesCooked.exe','Shaders/DX12.sha256','Shaders/Vulkan.sha256')) {
    if (-not $pending.ContainsKey($name)) { throw "Missing inventory entry: $name" }
}
$count = $pending.Count
[long]$total = 0
$directories = [System.Collections.Generic.Stack[System.IO.DirectoryInfo]]::new()
$directories.Push($root)
# Read paths discovered in the tree. Never use manifest input as a filesystem path.
while ($directories.Count -gt 0) {
    $directory = $directories.Pop()
    foreach ($entry in $directory.EnumerateFileSystemInfos()) {
        Assert-OrdinaryEntry $entry
        if ($entry -is [System.IO.DirectoryInfo]) {
            $directories.Push($entry)
            continue
        }
        $name = [System.IO.Path]::GetRelativePath($root.FullName, $entry.FullName).Replace('\', '/')
        if ($name -ceq 'package.json') { continue }
        if (-not $pending.ContainsKey($name)) { throw "Unexpected file: $name" }
        $expected = $pending[$name]
        if ($entry.Length -ne $expected.bytes -or
            (Get-FileHash -LiteralPath $entry.FullName -Algorithm SHA256).Hash -ne $expected.sha256) {
            throw "Size or SHA-256 mismatch: $name"
        }
        $total += $entry.Length
        [void]$pending.Remove($name)
    }
}
if ($pending.Count) { throw "Missing file: $($pending.Keys | Select-Object -First 1)" }
if ((Get-FileHash -LiteralPath $manifest.FullName -Algorithm SHA256).Hash -ne $ManifestSha256) {
    throw 'The manifest changed during verification.'
}
[pscustomobject]@{
    Scene = $description.scene
    Version = $description.version
    Files = $count
    Bytes = $total
    ManifestSha256 = $identity.ToLowerInvariant()
    Verified = $true
}
