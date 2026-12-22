#Requires -Version 7.0
# Create one diagnostic catalog under a new run directory. Standard shaders are never modified.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidatePattern('^[a-zA-Z0-9-]+$')][string]$RunId,
    [Parameter(Mandatory)][ValidateSet('SSRFootprint','RoomPointBounce','RoomPointCone')][string]$Variant,
    [ValidateSet('DX12','Vulkan')][string]$Backend = 'DX12',
    [string]$BuildDir = 'build/win_x64_release',
    [ValidateSet('Debug', 'Release', 'RelWithDebInfo')][string]$Configuration = 'Release'
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$root = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../..')).Path
$trees = (Resolve-Path -LiteralPath (Join-Path $root 'build')).Path
$treePath = if ([IO.Path]::IsPathRooted($BuildDir)) { $BuildDir } else { Join-Path $root $BuildDir }
$tree = (Resolve-Path -LiteralPath $treePath).Path
if (!$tree.StartsWith($trees + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase) -or
    !(Test-Path -LiteralPath (Join-Path $tree 'CMakeCache.txt') -PathType Leaf)) {
    throw 'Use a configured repository-local build tree.'
}
$cooker = Join-Path $tree "Source/Programs/RVXCook/$Configuration/RVXCook.exe"
if (!(Test-Path -LiteralPath $cooker -PathType Leaf)) { throw 'Build the selected RVXCook configuration first.' }
if ($Variant -in @('RoomPointBounce','RoomPointCone') -and $Backend -ne 'DX12') {
    throw 'The room point-light reference requires the DX12 ray tracing pipeline.'
}
$destination = Join-Path $tree "RealScene/ShaderVariants/$RunId"
if (Test-Path -LiteralPath $destination) { throw "Experiment already exists: $destination" }
$original = Join-Path $root 'Source/Runtime/Render/Shaders'
if ($Variant -in @('RoomPointBounce','RoomPointCone')) {
    $relative = 'RayTracing/RayTracedDiffuseGI.hlsl'
    $define = 'RVX_GI_POINT_BOUNCE_REFERENCE'
} else {
    $relative = 'Reflection/HiZScreenSpaceReflection.hlsl'
    $define = 'RVX_SSR_EMPTY_FOOTPRINT'
}
$template = [IO.File]::ReadAllText((Join-Path $original $relative))
$guard = "#define $define 0"
if ($template.IndexOf($guard) -lt 0 -or $template.IndexOf($guard) -ne $template.LastIndexOf($guard)) {
    throw "Expected one default-disabled $define in $relative."
}
New-Item -ItemType Directory -Path $destination | Out-Null
$source = Join-Path $destination 'Source'
Copy-Item -LiteralPath $original -Destination $source -Recurse
$shader = Join-Path $source $relative
$value = if ($Variant -eq 'RoomPointCone') { 2 } else { 1 }
[IO.File]::WriteAllText($shader, $template.Replace($guard, "#define $define $value"))
$shaders = Join-Path $destination 'Shaders'
$log = Join-Path $destination 'cook.log'
$arguments = @('--source', $source, '--output', $shaders,
    '--shader-catalog', (Join-Path $source 'Programs.rvxshadercatalog.json'),
    '--shader-backend', $Backend, '--fail-on-errors')
& $cooker @arguments *> $log
if ($LASTEXITCODE -ne 0) { throw "Diagnostic shader cook failed. See $log." }
if ([IO.File]::ReadAllText((Join-Path $original $relative)) -cne $template) {
    throw 'Shader changed during the diagnostic cook.'
}
Write-Output $shaders
