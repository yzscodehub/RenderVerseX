param(
    [string]$RepositoryRoot = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path,
    [ValidateSet('1k','2k')][string]$Resolution = '2k',
    [ValidateSet('props','surfaces')][string]$AssetSet = 'props',
    [long]$MaxDownloadBytes = 134217728
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
# Build-time acquisition only. No code from the provider is executed and no
# existing file is overwritten on a changed hash. Powered by Poly Haven.
$headers = @{'User-Agent'='RenderVerseX-AssetPreparation/1.0 (Powered by Poly Haven)'}
$curl = (Get-Command curl.exe -ErrorAction Stop).Source
$ids = @('tool_cart','metal_tool_chest','old_tyre','industrial_wall_lamp','Shelf_01','metal_toolbox')
$type = 'models'
if($AssetSet -eq 'surfaces') { $type = 'textures'; $ids = @('concrete_floor_painted','painted_plaster_wall') }
$root = [IO.Path]::GetFullPath((Join-Path $RepositoryRoot "assets/$type/polyhaven-workshop"))
New-Item -ItemType Directory -Path $root -Force | Out-Null
$metadata = Invoke-RestMethod "https://api.polyhaven.com/assets?type=$type" -Headers $headers -TimeoutSec 45
$plan = @()
$total = 0L
foreach($id in $ids) {
    $files = Invoke-RestMethod "https://api.polyhaven.com/files/$id" -Headers $headers -TimeoutSec 45
    $model = $files.gltf.$Resolution.gltf
    $items = @([pscustomobject]@{path="$id/${id}_${Resolution}.gltf";spec=$model})
    foreach($p in $model.include.PSObject.Properties) {
        $items += [pscustomobject]@{path="$id/$($p.Name)";spec=$p.Value}
    }
    foreach($item in $items) {
        $uri = [Uri]$item.spec.url
        $parts = $item.path.Split('/')
        if($uri.Scheme -ne 'https' -or $uri.Host -ne 'dl.polyhaven.org' -or
           $item.path.Contains('\') -or $item.path.Contains(':') -or
           ($parts | Where-Object {$_ -in @('','..','.')}) -or
           [IO.Path]::GetExtension($item.path) -notin @('.gltf','.bin','.jpg','.png')) {
            throw "Rejected provider URL/path/type: $($item.path)"
        }
        if($item.spec.size -le 0 -or $item.spec.md5 -notmatch '^[a-f0-9]{32}$') {
            throw "Missing size/checksum: $($item.path)"
        }
        $total += [long]$item.spec.size
        if($total -gt $MaxDownloadBytes) {throw 'Workshop download exceeds explicit byte budget'}
    }
    $plan += [pscustomobject]@{id=$id;info=$metadata.$id;items=$items}
}
Write-Output "Powered by Poly Haven: $($plan.Count) assets ($AssetSet), $total planned bytes, resolution $Resolution"
$receipt = @()
foreach($asset in $plan) {
    foreach($item in $asset.items) {
        $path = [IO.Path]::GetFullPath((Join-Path $root $item.path))
        if(-not $path.StartsWith($root + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) {
            throw 'Download destination escaped the asset directory'
        }
        New-Item -ItemType Directory -Path ([IO.Path]::GetDirectoryName($path)) -Force | Out-Null
        if(Test-Path -LiteralPath $path) {
            if((Get-Item -LiteralPath $path).Length -ne $item.spec.size -or
               (Get-FileHash -LiteralPath $path -Algorithm MD5).Hash.ToLower() -ne $item.spec.md5) {
                throw "Existing asset differs; refusing overwrite: $path"
            }
        } else {
            $partial = $path + '.partial'
            if(Test-Path -LiteralPath $partial) {
                # Retain interrupted bytes without allowing them to masquerade
                # as a complete model or overwriting unrelated local contents.
                Move-Item -LiteralPath $partial -Destination ($partial + '.failed-' + [Guid]::NewGuid().ToString('N'))
            }
            & $curl --fail --location --http1.1 --proto '=https' --proto-redir '=https' `
                --retry 2 --retry-delay 2 --connect-timeout 30 --max-time 180 `
                --user-agent $headers['User-Agent'] --silent --show-error `
                --output $partial $item.spec.url
            if($LASTEXITCODE -ne 0) {throw "Download failed, partial retained: $($item.path)"}
            if((Get-Item -LiteralPath $partial).Length -ne $item.spec.size -or
               (Get-FileHash -LiteralPath $partial -Algorithm MD5).Hash.ToLower() -ne $item.spec.md5) {
                throw "Provider checksum mismatch; partial file retained: $partial"
            }
            Move-Item -LiteralPath $partial -Destination $path
        }
        $receipt += [ordered]@{assetId=$asset.id;path=$item.path;url=$item.spec.url;
            byteCount=[long]$item.spec.size;providerMd5=$item.spec.md5;
            sha256=(Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLower()}
        Write-Output "Verified $($item.path)"
    }
}
# Provenance is generated data beside the ignored source assets, not runtime input.
$record = [ordered]@{schema='RVX.WorkshopAcquisition';schemaVersion=1;
    provider='Poly Haven';credit='Powered by Poly Haven';license='CC0-1.0';
    licenseUrl='https://polyhaven.com/license';resolution=$Resolution;assetSet=$AssetSet;
    plannedBytes=$total;assets=@($plan | ForEach-Object {
        [ordered]@{id=$_.id;name=$_.info.name;authors=$_.info.authors;
            sourceUrl="https://polyhaven.com/a/$($_.id)";filesHash=$_.info.files_hash}
    });files=$receipt}
$receiptPath = Join-Path $root "acquisition-$Resolution.json"
if(Test-Path -LiteralPath $receiptPath) {throw "Receipt already exists; verified assets preserved: $receiptPath"}
$record | ConvertTo-Json -Depth 12 | Set-Content -LiteralPath $receiptPath -Encoding utf8
Write-Output "Acquisition complete: $receiptPath"
