#Requires -Version 7.0
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidatePattern('^[a-zA-Z0-9-]+$')][string]$RunId,
    [string]$BuildDir = 'build/win_x64_debug'
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$root = (Resolve-Path (Join-Path $PSScriptRoot '../../..')).Path
$buildRoot = (Resolve-Path (Join-Path $root 'build')).Path
$build = (Resolve-Path (Join-Path $root $BuildDir)).Path
if (-not $build.StartsWith($buildRoot + [IO.Path]::DirectorySeparatorChar,
        [StringComparison]::OrdinalIgnoreCase) -or
    -not (Test-Path -LiteralPath (Join-Path $build 'CMakeCache.txt') -PathType Leaf)) {
    throw 'Use a configured repository-local Debug build tree.'
}

$cooker = Join-Path $build 'Source/Programs/RVXCook/Debug/RVXCook.exe'
if (-not (Test-Path -LiteralPath $cooker -PathType Leaf)) {
    throw 'Build the Debug RVXCook target first.'
}
$output = Join-Path $build "RealScene/RoomMIS/$RunId"
if (Test-Path -LiteralPath $output) { throw "Experiment already exists: $output" }
New-Item -ItemType Directory -Path $output | Out-Null
$source = Join-Path $output 'Source'
Copy-Item -LiteralPath (Join-Path $root 'Source/Runtime/Render/Shaders') -Destination $source -Recurse
$shader = Join-Path $source 'RayTracing/RayTracedDiffuseGI.hlsl'
$old = [IO.File]::ReadAllText($shader)
$guard = '#define RVX_GI_ENVIRONMENT_MIS 0'
if ($old.IndexOf($guard) -lt 0 -or $old.IndexOf($guard) -ne $old.LastIndexOf($guard)) {
    throw 'Expected one default-disabled environment MIS experiment in the GI shader.'
}
[IO.File]::WriteAllText($shader, $old.Replace($guard, '#define RVX_GI_ENVIRONMENT_MIS 1'))

$shaders = Join-Path $output 'Shaders'
$arguments = @('--source', $source, '--output', $shaders,
    '--shader-catalog', (Join-Path $source 'Programs.rvxshadercatalog.json'),
    '--shader-backend', 'DX12', '--fail-on-errors')
& $cooker @arguments *> (Join-Path $output 'cook.log')
if ($LASTEXITCODE -ne 0) { throw "Environment MIS shader cook failed. See $output/cook.log." }
Write-Output $shaders
