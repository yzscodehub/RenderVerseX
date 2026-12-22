# Reference input for local diagnosis, never an automatically approved Golden.
#Requires -Version 7.0
[CmdletBinding()]
param([string]$RepositoryRoot = (Resolve-Path (Join-Path $PSScriptRoot '../../..')).Path)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$commit = '2b9fc945d7016048fe7099d67de9024241714ff3'
$hash = '67856bd4405d0dc16157acb852cb4b94a0a7a2dd84b86b8a66d3c77923b5606a'
$size = 1385991
$url = "https://media.githubusercontent.com/media/ErfanMo77/gltf-research-scenes/$commit/scenes/living-room/source/TungstenRender.png"
$root = Join-Path $RepositoryRoot 'assets/models/grey-white-room/reference'
$image = Join-Path $root 'TungstenRender.png'
New-Item -ItemType Directory -Path $root -Force | Out-Null
if (-not (Test-Path -LiteralPath $image)) {
    $part = "$image.partial"
    if (Test-Path -LiteralPath $part) { throw "Prior partial preserved: $part" }
    & curl.exe --fail --location --http1.1 --proto '=https' --proto-redir '=https' `
        --max-time 120 --connect-timeout 30 --silent --show-error --output $part $url
    if ($LASTEXITCODE -ne 0) { throw 'Reference download failed; partial preserved.' }
    if ((Get-Item -LiteralPath $part).Length -ne $size -or
        (Get-FileHash -LiteralPath $part -Algorithm SHA256).Hash.ToLowerInvariant() -ne $hash) {
        throw 'Reference LFS size/hash mismatch; partial preserved.'
    }
    Move-Item -LiteralPath $part -Destination $image
}
if ((Get-Item -LiteralPath $image).Length -ne $size -or
    (Get-FileHash -LiteralPath $image -Algorithm SHA256).Hash.ToLowerInvariant() -ne $hash) {
    throw 'Existing reference differs from the pinned LFS object.'
}
$record = [ordered]@{ schema='RVX.AuthoredSceneReference'; schemaVersion=1;
    scene='The Grey & White Room'; originalAuthor='Wig42'; license='CC-BY-3.0';
    collection='https://benedikt-bitterli.me/resources/';
    referenceRenderer='Tungsten'; sourceCommit=$commit; sourceUri=$url;
    path='TungstenRender.png'; sha256=$hash; byteCount=$size; approvedGolden=$false;
    caveat='Tungsten to PBRT to glTF conversion is approximate; this reference is not a pixel-identical runtime contract.' }
$receipt = Join-Path $root 'reference.json'
if (-not (Test-Path -LiteralPath $receipt)) {
    $record | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath $receipt -Encoding utf8NoBOM
}
Write-Output "Verified reference: $image"
