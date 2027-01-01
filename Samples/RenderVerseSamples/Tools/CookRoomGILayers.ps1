#Requires -Version 7.0
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidatePattern('^[a-zA-Z][a-zA-Z0-9-]{0,40}$')][string]$RunId,
    [ValidateSet('DX12', 'Vulkan')][string]$Backend = 'Vulkan',
    [string]$BuildDir = 'build/win_x64_release',
    [ValidateSet('Debug', 'Release')][string]$Configuration = 'Release'
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$root = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../..')).Path
$buildRoot = (Resolve-Path -LiteralPath (Join-Path $root 'build')).Path
$build = (Resolve-Path -LiteralPath (Join-Path $root $BuildDir)).Path
if (-not $build.StartsWith($buildRoot + [IO.Path]::DirectorySeparatorChar,
        [StringComparison]::OrdinalIgnoreCase) -or
    -not (Test-Path -LiteralPath (Join-Path $build 'CMakeCache.txt') -PathType Leaf)) {
    throw 'Select a configured repository-local build tree.'
}
$source = Join-Path $root 'Source/Runtime/Render/Shaders'
$cooker = Join-Path $build "Source/Programs/RVXCook/$Configuration/RVXCook.exe"
if (-not (Test-Path -LiteralPath $cooker -PathType Leaf)) { throw 'Build RVXCook first.' }
$run = Join-Path $build "RealScene/RoomLayers/$RunId"
if (Test-Path -LiteralPath $run) { throw "Preserving prior output $run" }
New-Item -ItemType Directory -Path $run | Out-Null
$package = Join-Path $run 'Shaders'
$catalogs = @('Programs', 'PointHistory')
$proof = [ordered]@{
    backend = $Backend
    cookerSha256 = (Get-FileHash -LiteralPath $cooker -Algorithm SHA256).Hash
    catalogs = [ordered]@{}
    programs = [ordered]@{}
}
Push-Location -LiteralPath $run
try {
    foreach ($name in $catalogs) {
        $catalog = Join-Path $source "$name.rvxshadercatalog.json"
        $proof.catalogs[$name] = (Get-FileHash -LiteralPath $catalog -Algorithm SHA256).Hash
        $expected = @((Get-Content -LiteralPath $catalog -Raw | ConvertFrom-Json).programs |
            Where-Object { $_.backends -contains $Backend })
        $destination = Join-Path $run $name
        & $cooker --source $source --output $destination --shader-catalog $catalog --shader-backend $Backend --fail-on-errors
        if ($LASTEXITCODE -ne 0) { throw "Shader compilation failed for $name" }
        $files = @(Get-ChildItem -LiteralPath (Join-Path $destination $Backend) -File -Filter '*.rvxshader')
        if ($files.Count -ne $expected.Count -or ($name -eq 'PointHistory' -and $files.Count -ne 5)) {
            throw "Incomplete program inventory for $name"
        }
        foreach ($file in $files) {
            if ($proof.programs.Contains($file.Name)) { throw "Conflicting program $($file.Name)" }
            $proof.programs[$file.Name] = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash
        }
    }
    $output = New-Item -ItemType Directory -Path (Join-Path $package $Backend)
    foreach ($name in $catalogs) {
        foreach ($file in Get-ChildItem -LiteralPath (Join-Path $run "$name/$Backend") -File -Filter '*.rvxshader') {
            $path = Join-Path $output.FullName $file.Name
            [IO.File]::Copy($file.FullName, $path, $false)
            if ((Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -ne $proof.programs[$file.Name]) {
                throw "Copy mismatch for $($file.Name)"
            }
        }
    }
    $proof | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $run 'inventory.json') -Encoding utf8
} finally {
    Pop-Location
}
Write-Output "Cooked shader root $package"
