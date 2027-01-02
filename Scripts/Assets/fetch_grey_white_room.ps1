param([string]$RepositoryRoot = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$commit = '2b9fc945d7016048fe7099d67de9024241714ff3'
$root = Join-Path $RepositoryRoot 'assets/models/grey-white-room'
New-Item -ItemType Directory -Path $root -Force | Out-Null
$raw = "https://raw.githubusercontent.com/ErfanMo77/gltf-research-scenes/$commit/scenes/living-room"
$media = "https://media.githubusercontent.com/media/ErfanMo77/gltf-research-scenes/$commit/scenes/living-room"
$files = @(
    @{path='living_room_extended.gltf';url="$raw/gltf/living_room_extended.gltf";size=119278;sha=''},
    @{path='living_room.bin';url="$media/gltf/living_room.bin";size=13680660;sha='13365708f56b59b2e255070ae392af43df7d15c032da6ffd04bde7750c6e0c7c'},
    @{path='Sky19.pfm';url="$media/source/textures/Sky%2019.pfm";size=50331671;sha='9a7552ab18a95f105d5ffa583ab80b173fcd09db04bd36181538b80712fc14ca'},
    @{path='LICENSE.txt';url="$raw/source/LICENSE.txt";size=527;sha=''},
    @{path='README.source.md';url="$raw/README.md";size=1134;sha=''},
    @{path='conversion.yaml';url="$raw/gltf/conversion.yaml";size=5223;sha=''}
)
$curl = (Get-Command curl.exe -ErrorAction Stop).Source
$records = @()
foreach($file in $files) {
    $path = Join-Path $root $file.path
    if(-not (Test-Path -LiteralPath $path)) {
        $part = $path + '.partial'
        if(Test-Path -LiteralPath $part) {throw "Prior partial download preserved: $part"}
        & $curl --fail --location --http1.1 --proto '=https' --proto-redir '=https' `
            --retry 2 --retry-delay 2 --max-time 240 --connect-timeout 30 `
            --user-agent RenderVerseX-SceneEvaluation/1.0 --silent --show-error --output $part $file.url
        if($LASTEXITCODE -ne 0){throw "Download failed: $($file.path)"}
        if((Get-Item -LiteralPath $part).Length -ne $file.size){throw "Wrong payload size: $part"}
        if($file.sha -and (Get-FileHash -LiteralPath $part -Algorithm SHA256).Hash.ToLower() -ne $file.sha){throw "LFS hash mismatch: $part"}
        Move-Item -LiteralPath $part -Destination $path
    }
    if((Get-Item -LiteralPath $path).Length -ne $file.size){throw "Existing payload size mismatch: $path"}
    $sha = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLower()
    if($file.sha -and $sha -ne $file.sha){throw "Existing LFS hash mismatch: $path"}
    $records += [ordered]@{path=$file.path;url=$file.url;byteCount=$file.size;sha256=$sha}
    Write-Output "Verified $($file.path)"
}
$receipt = [ordered]@{schema='RVX.AuthoredSceneAcquisition';schemaVersion=1;
    scene='The Grey & White Room';author='Wig42';license='CC-BY-3.0';
    source='https://benedikt-bitterli.me/resources/';
    adaptation='https://github.com/ErfanMo77/gltf-research-scenes';commit=$commit;files=$records}
$output = Join-Path $root 'acquisition.json'
if(Test-Path -LiteralPath $output){throw 'Acquisition receipt exists; verified source files preserved'}
$receipt | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath $output -Encoding utf8
Write-Output "Complete authored scene downloaded: $root"
