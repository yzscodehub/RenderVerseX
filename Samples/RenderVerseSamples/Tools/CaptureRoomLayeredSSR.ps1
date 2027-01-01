#Requires -Version 5.1
[CmdletBinding()]
param(
    [ValidatePattern('^[a-zA-Z][a-zA-Z0-9-]{0,40}$')]
    [string]$RunId = ('ssr-' + [guid]::NewGuid().ToString('N')),
    [ValidateSet('DX12','Vulkan')][string]$Backend = 'DX12',
    [ValidateSet('off','red','blue','both','moved','jump','sweep','settle')][string]$Lights = 'moved',
    [ValidateSet(1,2,4)][int]$Samples = 4,
    [ValidateRange(1,4294967295)][uint32]$Seed = 2603,
    [switch]$DisableSSR
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
# Follow init.ps1 on Windows hosts where the first pwsh shim starts 5.1.
if ($PSVersionTable.PSVersion.Major -lt 7) {
    $forward = @('-NoProfile','-File',$PSCommandPath,'-RunId',$RunId,'-Backend',$Backend,
                 '-Lights',$Lights,'-Samples',"$Samples",'-Seed',"$Seed")
    if ($DisableSSR) { $forward += '-DisableSSR' }
    foreach ($candidate in @(Get-Command pwsh -CommandType Application -All -ErrorAction SilentlyContinue |
            Select-Object -ExpandProperty Source -Unique)) {
        $major = & $candidate -NoProfile -Command '[Console]::Write($PSVersionTable.PSVersion.Major)' 2>$null
        if ($LASTEXITCODE -eq 0 -and "$major" -match '^([7-9]|[1-9][0-9]+)$') {
            Write-Output "Using PowerShell $major at $candidate"
            & $candidate @forward
            if ($LASTEXITCODE -ne 0) { throw "PowerShell $major capture failed with exit code $LASTEXITCODE" }
            return
        }
    }
    throw 'PowerShell 7 or later is required for shader cooking.'
}
$root = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../..')).Path
$tree = Join-Path $root 'build/win_x64_release'
$exe = Join-Path $tree 'Samples/RenderVerseSamples/Release/RenderVerseSamplesCooked.exe'
if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) {
    throw 'Build the RenderVerseSamplesCooked Release target first.'
}
$Backend = if ($Backend -eq 'DX12') { 'DX12' } else { 'Vulkan' }
$api = $Backend.ToLowerInvariant()
$Lights = $Lights.ToLowerInvariant()
$run = Join-Path $tree "RealScene/RoomLayers/$RunId"
& (Join-Path $PSScriptRoot 'CookRoomGILayers.ps1') -RunId $RunId -Backend $Backend
$reportPath = Join-Path $run 'beauty.json'
$imagePath = Join-Path $run 'beauty.ppm'
$arguments = @(
    '--sample', 'authored-living-room', '--backend', $api,
    '--cooked-shader-root', (Join-Path $run 'Shaders'), '--pipeline', 'deferred',
    '--render-path', 'direct', '--quality', 'high', '--view', 'hero', '--borderless-window',
    '--smoke', '--frames', '120', '--capture-tick', '120', '--fixed-delta', '0.0166666666666667',
    '--wait-ready', '--ready-timeout-ms', '180000', '--ready-max-frames', '900',
    '--width', '2560', '--height', '1440', '--screenshot', $imagePath,
    '--report', $reportPath, '--diagnostics', '--validation', '--showcase-profile', 'cinematic',
    '--room-gi', '--room-gi-view', 'beauty', '--room-gi-seed', "$Seed", '--room-exposure-ev100', '1',
    '--exposure-qualification-probe', '--room-gi-lights', $Lights, '--room-gi-layers',
    '--room-gi-samples', "$Samples"
)
if (-not $DisableSSR) { $arguments += '--room-gi-ssr' }

Push-Location -LiteralPath $run
try {
    & $exe @arguments *> 'sample.log'
    if ($LASTEXITCODE -ne 0) { throw "Capture failed. See $run/sample.log" }
    $report = Get-Content -LiteralPath $reportPath -Encoding UTF8 -Raw | ConvertFrom-Json
    $d = $report.renderDiagnostics
    $v = $report.visualContractReceipt
    $frame = $report.presentedFrameSequence
    $lightsExpected = if ($Lights -eq 'off') { 0 } elseif ($Lights -in 'red','blue') { 1 } else { 2 }
    if (-not $report.pass -or -not $v.satisfied -or $v.captureTick -ne 120 -or $v.deterministicSeed -ne $Seed -or
        $report.backend -ne $api -or $report.width -ne 2560 -or $report.height -ne 1440 -or
        $report.fallbackReasons.Count -ne 0 -or $frame -le 0 -or $v.captureCarryingFrameSequence -ne $frame -or
        -not $d.nativeValidationAvailable -or -not $d.nativeValidationEnabled -or -not $d.nativeValidationReadComplete -or
        $d.nativeValidationWarningCount -or $d.nativeValidationErrorCount -or $d.nativeValidationCorruptionCount -or
        -not $v.renderExecutionReceipt.presented -or -not $v.renderExecutionReceipt.executionSucceeded -or
        -not $v.renderExecutionReceipt.succeeded -or $v.renderExecutionReceipt.frameIdentity.frameSequence -ne $frame -or
        -not $d.diffuseGIRequested -or -not $d.diffuseGICompleted -or $d.diffuseGIInvalidSamples -or $d.diffuseGIFrameSequence -ne $frame -or
        $d.diffuseGIHits -le 0 -or $d.diffuseGIHits -gt $d.diffuseGIRays -or $d.litReflectionRays -ne 0 -or
        -not $d.pointLightsEnabled -or $d.pointLightCount -ne $lightsExpected -or $d.pointLightTruncated -ne 0 -or
        -not $d.diffuseGIHistoryCommitted -or $d.diffuseGIHistoryFrameSequence -ne $frame -or
        $d.diffuseGIHistorySampled -ne ($Lights -ne 'jump') -or
        -not $d.diffuseGIEnvironmentHistorySampled -or -not $d.diffuseGIEnvironmentHistoryCommitted -or
        $d.diffuseGIEnvironmentHistoryFrameSequence -ne $frame) {
        throw "Incomplete presentation or GI evidence. See $reportPath"
    }
    $tracePresent = $d.PSObject.Properties.Name -contains 'presentedSSRTrace'
    if ('RoomLocalSpecularOcclusion' -notin $report.enabledFeatures -or
        'LocalDiffuseIrradiance' -in $report.enabledFeatures -or
        -not $d.localIrradiance.requested -or -not $d.localIrradiance.inputsReady -or
        $d.localIrradiance.executedFrame -ne $frame -or $d.localIrradiance.presentedFrame -ne $frame) {
        throw "Missing indoor specular occlusion on the captured frame. See $reportPath"
    }
    $marked = $report.enabledFeatures -contains 'RoomGIScreenSpaceTraceExecuted'
    if ($tracePresent -ne (-not $DisableSSR) -or $marked -ne $tracePresent) {
        throw "Reflection selection and execution differ. See $reportPath"
    }
    $giPasses = @('DiffuseGICounterClear','RayTracedDiffuseGI','DiffuseGISpatial1','DiffuseGISpatial2',
        'DiffuseGIPointSpatial1','DiffuseGIPointSpatial2','DiffuseGIEnvironmentResolve','DiffuseGITemporalResolve',
        'DiffuseGIReplacement','DiffuseGIDiagnosticReadback')
    $reflectionPasses = @()
    if ($tracePresent) {
        $ssr = $d.presentedSSRTrace
        if ($ssr.frameSequence -ne $frame -or -not $ssr.presented -or -not $ssr.executed -or
            -not $ssr.graphExecutionFinalized -or -not $ssr.hiZBuilt -or -not $ssr.traceScheduled -or
            $ssr.hiZMipCount -isnot [long] -or $ssr.hiZMipCount -gt 32 -or
            $ssr.hiZMipCount -le 0 -or $ssr.hiZPassCount -ne $ssr.hiZMipCount -or
            $ssr.tracePassCount -ne 1 -or $ssr.resolvePassCount -ne 1) {
            throw "Incomplete SSR trace. See $reportPath"
        }
        $reflectionPasses = @('SSRHiZBase') + @('SSRHiZReduce') * ($ssr.hiZMipCount - 1) + @('SSRHiZTrace','SSRProbeIBLResolve')
    }
    $features = $v.renderExecutionReceipt.features
    foreach ($item in $features) {
        if (($item.featureId -ne 13 -and @($item.graphPassNames -cmatch '^(DiffuseGI|RayTracedDiffuseGI)').Count) -or
            ($item.featureId -ne 9 -and ($item.phase -ceq 'reflection' -or @($item.graphPassNames -clike 'SSR*').Count))) {
            throw "Misplaced GI or SSR pass. See $reportPath"
        }
    }
    foreach ($owner in 13,9) {
        $found = @($features | Where-Object featureId -eq $owner)
        if ($found.Count -ne 1) { throw "Missing or duplicate feature $owner. See $reportPath" }
        $item = $found[0]
        $expected = $giPasses
        $phase = 'lighting'
        if ($owner -eq 9) { $expected = $reflectionPasses; $phase = 'reflection' }
        if ($item.featureId -isnot [long] -or $item.phase -cne $phase -or
            $item.featureSchemaVersion -ne 1 -or $item.requirement -cne 'required' -or
            $item.selected -isnot [bool] -or !$item.selected -or $item.fallbackUsed -isnot [bool] -or $item.fallbackUsed -or
            $item.readiness.executed -isnot [bool] -or !$item.readiness.executed -or
            $item.graphPassCount -isnot [long] -or $item.executedGraphPassCount -isnot [long] -or
            $item.graphPassCount -ne $expected.Count -or $item.executedGraphPassCount -ne $expected.Count -or
            $item.graphPassNames -isnot [array] -or $item.graphPassNames.Count -ne $expected.Count -or
            $item.contractCompletedWithoutGraphWork -isnot [bool] -or
            $item.contractCompletedWithoutGraphWork -ne ($expected.Count -eq 0)) {
            throw "Incomplete execution for feature $owner. See $reportPath"
        }
        for ($i = 0; $i -lt $expected.Count; ++$i) {
            if ($item.graphPassNames[$i] -cne $expected[$i]) { throw "Wrong pass order for feature $owner" }
        }
    }
    [ordered]@{
        diffuseGIFeatureId = 13
        backend = $api
        lights = $Lights
        samples = $Samples
        seed = $Seed
        ssr = $tracePresent
        frameSequence = $frame
        arguments = $arguments
        programSha256 = (Get-FileHash -LiteralPath $exe -Algorithm SHA256).Hash
        inventorySha256 = (Get-FileHash -LiteralPath 'inventory.json' -Algorithm SHA256).Hash
        reportSha256 = (Get-FileHash -LiteralPath $reportPath -Algorithm SHA256).Hash
        imageSha256 = (Get-FileHash -LiteralPath $imagePath -Algorithm SHA256).Hash
    } | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath 'capture.json' -Encoding utf8
    Write-Output "Captured frame $frame in $imagePath"
} finally {
    Pop-Location
}
