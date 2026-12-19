# Local visual study, not Golden approval or a substitute for required suites.
# GPU producers are deliberately serial. Existing evidence is never overwritten.
# Requires prebuilt host, cooked shader catalog and licensed scene packages.
#Requires -Version 7.0
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidatePattern('^[a-zA-Z0-9-]+$')][string]$RunId,
    [string]$BuildDir = 'build/win_x64_debug',
    [string]$Preset = 'win_x64_debug',
    [ValidateSet('Debug','Release','RelWithDebInfo')][string]$Configuration = 'Debug',
    [string]$CookedShaderRoot = '',
    [ValidateSet('dx12','vulkan')][string]$Backend = 'dx12',
    [ValidateSet('direct','gpu-driven')][string]$RenderPath = 'direct',
    [ValidateSet('realtime','cinematic')][string]$ShowcaseProfile,
    [switch]$ShowcaseTour,
    [ValidateSet('bistro-showcase','authored-living-room','roadside-station','rainfall-gorge')]
    [string[]]$Scenes = @('bistro-showcase','authored-living-room','roadside-station'),
    [ValidateSet('forward-plus','deferred')]
    [string[]]$Pipelines = @('forward-plus','deferred'),
    [ValidateSet('none','exposure','ao','gpu-culling')][string]$Probe = 'none',
    [switch]$RoomGI,
    [Nullable[uint32]]$RoomGISeed = $null,
    [ValidateSet('beauty','raw','spatial','history','raster-diffuse','specular','residual')]
    [string]$RoomGIView = 'beauty',
    [Nullable[double]]$RoomExposureEV100 = $null,
    [ValidateRange(8, 10000)][int]$CaptureTick = 120,
    [ValidateRange(2, 32)][int]$CaptureWindow,
    [ValidateRange(320, 7680)][int]$Width = 2560,
    [ValidateRange(180, 4320)][int]$Height = 1440,
    [switch]$BorderlessWindow,
    [switch]$DeferredInstancing,
    [switch]$DisableInstancing,
    [switch]$RoomGISsr,
    [ValidateSet('hero','bay','detail','walkthrough','street','overview','interior','shore','forest','cascade','vista')]
    [string]$View = 'hero',
    # SampleRunner shares one deadline across pre-roll and all exact-frame waits.
    [ValidateRange(1, 3600000)][int]$ReadyTimeoutMs,
    [switch]$RoomGlobalIBL
)
$ErrorActionPreference = 'Stop'
$RenderPath = $RenderPath.ToLowerInvariant()
if ($Probe -eq 'gpu-culling' -and $RenderPath -ne 'gpu-driven') {
    throw 'The GPU culling readback requires -RenderPath gpu-driven.'
}
if ($RenderPath -eq 'gpu-driven' -and ($ShowcaseProfile -ne 'realtime' -or
    'rainfall-gorge' -in $Scenes -or $DeferredInstancing -or $DisableInstancing -or
    $RoomGI -or $RoomGISsr -or $RoomGlobalIBL -or $Probe -notin @('none','gpu-culling'))) {
    throw 'Use a realtime Bistro, Northline or room capture without incompatible probes or Direct-only overrides.'
}
if ($DeferredInstancing -and ($DisableInstancing -or !$ShowcaseProfile -or 'rainfall-gorge' -in $Scenes -or
    $Pipelines.Count -ne 1 -or $Pipelines[0] -ne 'deferred')) {
    throw 'DeferredInstancing requires an explicit non-Nature showcase with the Deferred pipeline.'
}
if ($RoomGlobalIBL -and ($Scenes.Count -ne 1 -or $Scenes[0] -ne 'authored-living-room' -or
    $ShowcaseProfile -ne 'realtime' -or $Pipelines.Count -ne 1 -or $Pipelines[0] -ne 'deferred' -or
    $ShowcaseTour -or $View -ne 'hero' -or $Probe -eq 'ao' -or $RoomGI -or $RoomGISsr -or
    $null -ne $RoomGISeed -or $PSBoundParameters.ContainsKey('RoomGIView'))) {
    throw 'RoomGlobalIBL requires the fixed authored-living-room hero view, realtime profile, deferred pipeline and no GI experiments or camera motion.'
}
if ($ShowcaseTour -and (!$ShowcaseProfile -or $Scenes.Count -ne 1 -or
    $Scenes[0] -eq 'rainfall-gorge' -or $View -eq 'walkthrough' -or $Probe -ne 'none')) {
    throw 'A showcase tour requires one profiled scene with a static anchor and no probe. Use -View walkthrough for the gorge.'
}
if ($View -in @('bay','detail') -and ($Scenes.Count -ne 1 -or $Scenes[0] -ne 'roadside-station')) {
    throw 'The bay and detail cameras belong to roadside-station.'
}
if ($View -in @('street','overview','interior') -and ($Scenes.Count -ne 1 -or $Scenes[0] -ne 'bistro-showcase')) {
    throw 'The street, overview and interior cameras belong to bistro-showcase.'
}
if ($View -in @('shore','forest','cascade','vista') -and
    ($Scenes.Count -ne 1 -or $Scenes[0] -ne 'rainfall-gorge')) {
    throw 'The shore, forest, cascade and vista cameras belong to rainfall-gorge.'
}
if ($View -eq 'walkthrough' -and ($Scenes.Count -ne 1 -or
    $Scenes[0] -notin @('roadside-station','rainfall-gorge'))) {
    throw 'Select roadside-station or rainfall-gorge for a walkthrough.'
}
if ($View -eq 'walkthrough' -and $Scenes[0] -eq 'roadside-station') {
    if (-not $PSBoundParameters.ContainsKey('CaptureTick')) { $CaptureTick = 480 }
    if ($CaptureTick -notin @(360, 480, 900)) {
        throw 'The Northline walkthrough supports ticks 360 (off), 480 (on) and 900 (return).'
    }
}
if ($null -ne $RoomGISeed -and (-not $RoomGI -or $RoomGISeed -eq 0)) {
    throw 'RoomGISeed requires RoomGI and a seed in [1,4294967295].'
}
if ($RoomGISsr -and (-not $RoomGI -or $RoomGIView -ne 'beauty')) {
    throw 'RoomGISsr requires RoomGI and the beauty view.'
}
if ($RoomGI -and ($Scenes.Count -ne 1 -or $Scenes[0] -ne 'authored-living-room' -or
    $Pipelines.Count -ne 1 -or $Pipelines[0] -ne 'deferred')) {
    throw 'RoomGI requires the single authored-living-room / deferred selection.'
}
$cinematicRoom = $ShowcaseProfile -eq 'cinematic' -and 'authored-living-room' -in $Scenes
if ($CaptureWindow -and (!$ShowcaseProfile -or $CaptureWindow -gt $CaptureTick -or
    $Width -ne 2560 -or $Height -ne 1440 -or $RoomGI -or $RoomGISsr -or $cinematicRoom -or
    $Probe -ne 'none' -or $null -ne $RoomGISeed -or $RoomGIView -ne 'beauty')) {
    throw 'CaptureWindow requires native 2K, a showcase profile, enough ticks and no qualification or GI probe.'
}
if ($cinematicRoom -and $ShowcaseTour) { $RoomGISsr = $true }
if ($cinematicRoom -and ($Pipelines.Count -ne 1 -or $Pipelines[0] -ne 'deferred')) {
    throw 'The cinematic authored-living-room profile requires -Pipelines deferred.'
}
Set-StrictMode -Version Latest

function Assert-DeferredBatch {
    param($Work, [long]$Sequence, [string]$Run)
    if ($Work.requested -isnot [bool] -or !$Work.requested -or $Work.frameSequence -ne $Sequence -or
        $Work.preflightSucceeded -isnot [bool] -or !$Work.preflightSucceeded -or
        $Work.batches -le 0 -or $Work.fallbackBatches -ne 0 -or
        $Work.plannedBatches -ne $Work.batches -or $Work.plannedPackets -ne $Work.executedPackets -or
        $Work.draws -le 0 -or $Work.draws -ge $Work.instances -or $Work.instances -ne $Work.executedPackets) {
        throw "Missing complete same-frame Deferred Direct instancing execution: $Run"
    }
}

function Assert-TemporalCaptureWindow {
    param([string]$Stem, [int]$Count, [int]$FinalTick, $Capture)
    $manifest = Get-Content -LiteralPath "$Stem-window.json" -Raw -Encoding UTF8 | ConvertFrom-Json
    if ($manifest.schema -cne 'RVX.TemporalCaptureWindow' -or $manifest.schemaVersion -ne 1 -or
        $manifest.width -ne 2560 -or $manifest.height -ne 1440 -or $manifest.frames.Count -ne $Count) {
        throw "Invalid capture window header for $Stem"
    }
    $name = [IO.Path]::GetFileName($Stem)
    $epoch = $manifest.frames[0].temporalEpoch
    for ($i=0; $i -lt $Count; ++$i) {
        $row = $manifest.frames[$i]
        $offset = $Count - 1 - $i
        $tick = $FinalTick - $offset
        $path = if ($offset) { "$Stem-frame-$tick.ppm" } else { "$Stem.ppm" }
        if ($row.tick -ne $tick -or $row.requestId -ne $i + 1 -or
            $row.frameSequence -ne $Capture.captureCarryingFrameSequence - $offset -or
            $row.frameSequence -le 0 -or $row.temporalEpoch -le 0 -or $row.temporalEpoch -ne $epoch -or
            $row.cameraIdentity -ne $Capture.captureCameraEntityPacked -or
            $row.configurationRevision -ne $Capture.captureConfigurationRevision -or
            $row.surfaceGeneration -ne $Capture.captureSurfaceGeneration -or
            $row.sceneRuntimeId -ne $Capture.captureSceneRuntimeId -or $row.sourceSceneRevision -le 0 -or
            $row.taaExecuted -isnot [bool] -or !$row.taaExecuted -or
            $row.iblExecuted -isnot [bool] -or !$row.iblExecuted -or
            $row.aoExecuted -isnot [bool] -or !$row.aoExecuted -or
            $row.aoConsumed -isnot [bool] -or !$row.aoConsumed -or
            $row.fallbackUsed -isnot [bool] -or $row.fallbackUsed -or
            $row.image -cne [IO.Path]::GetFileName($path) -or
            (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -ine $row.imageSha256) {
            throw "Mismatched or incomplete $name capture window at tick $tick"
        }
        if ($DeferredInstancing) {
            Assert-DeferredBatch -Work $row.deferredInstancing -Sequence $row.frameSequence -Run "$name tick $tick"
        }
        $lane = $row.submission
        if ($lane.selectedTier -cne $lane.executedTier -or $lane.tierFallbackReason -cne 'None') {
            throw "Submission fallback in $name at tick $tick"
        }
        if ($RenderPath -eq 'gpu-driven') {
            if ($lane.executedTier -cnotin @('IndirectGrouped','GPUResidentScene') -or
                $lane.directOpaqueDraws -ne 0 -or $lane.indirectOpaqueBatches -le 0 -or
                $lane.indirectSourcePackets -lt $lane.indirectOpaqueBatches -or
                ($null -ne $row.opaqueDraws -and
                 ($row.opaqueDraws -le 0 -or $row.opaqueDraws -gt $lane.indirectOpaqueBatches))) {
                throw "Incomplete GPU submission evidence in $name at tick $tick"
            }
        } elseif ($lane.executedTier -cne 'Direct' -or $lane.indirectOpaqueBatches -ne 0 -or
                  $lane.indirectSourcePackets -ne 0 -or $lane.directOpaqueDraws -ne $row.opaqueDraws) {
            throw "Mismatched Direct submission evidence in $name at tick $tick"
        }
    }
    if ($manifest.frames[-1].sourceSceneRevision -ne $Capture.captureSceneRevision) {
        throw "Capture window disagrees with the final scene revision for $name"
    }
}

function Assert-RoomIrradianceEvidence {
    param([Parameter(Mandatory)]$Report, [bool]$GlobalOnly, [string]$Run)
    $diagnostics = $Report.renderDiagnostics
    $local = $diagnostics.localIrradiance
    $presented = $Report.presentedFrameSequence
    $intent = $Report.PSObject.Properties['roomGlobalIBL']
    if ($diagnostics.textureIBLEnabled -isnot [bool] -or !$diagnostics.textureIBLEnabled -or
        $diagnostics.diffuseGIRequested -isnot [bool] -or $diagnostics.diffuseGIRequested -or
        $local.requested -isnot [bool] -or $local.inputsReady -isnot [bool] -or
        $local.executedFrame -isnot [long] -or $local.presentedFrame -isnot [long] -or
        $presented -isnot [long] -or $presented -le 0) {
        throw "Invalid realtime room IBL evidence: $Run"
    }
    if ($GlobalOnly) {
        if (!$intent -or $intent.Value -isnot [bool] -or !$intent.Value -or
            $local.requested -or $local.inputsReady -or $local.executedFrame -ne 0 -or
            $local.presentedFrame -ne 0 -or 'LocalDiffuseIrradiance' -in $Report.enabledFeatures) {
            throw "Global room control lacks explicit intent or contains local probe evidence: $Run"
        }
    } elseif ($intent -or !$local.requested -or !$local.inputsReady -or
        $local.executedFrame -ne $presented -or $local.presentedFrame -ne $presented) {
        throw "Missing same-frame local irradiance for the realtime room: $Run"
    }
}

. (Join-Path $PSScriptRoot 'NativeSceneEvidence.ps1')
. (Join-Path $PSScriptRoot 'ShowcaseSubmissionEvidence.ps1')
$Backend = $Backend.ToLowerInvariant()
$nativeReportVariable = Get-SceneValidationReportVariable $Backend
$shaderBackend = if ($Backend -eq 'dx12') { 'DX12' } else { 'Vulkan' }
$root = (Resolve-Path (Join-Path $PSScriptRoot '../../..')).Path
$buildPath = if ([IO.Path]::IsPathRooted($BuildDir)) { $BuildDir } else { Join-Path $root $BuildDir }
$build = (Resolve-Path -LiteralPath $buildPath).Path
if (-not $build.StartsWith((Join-Path $root 'build') + [IO.Path]::DirectorySeparatorChar,
        [StringComparison]::OrdinalIgnoreCase) -or
    -not (Test-Path -LiteralPath (Join-Path $build 'CMakeCache.txt') -PathType Leaf)) {
    throw 'Use a configured repository-local build tree.'
}
$exe = Join-Path $build "Samples/RenderVerseSamples/$Configuration/RenderVerseSamplesCooked.exe"
$shaders = Join-Path $build "Tests/Fixtures/Gfx25CandidateShaders/$shaderBackend"
if ($CookedShaderRoot) {
    $shaderPath = if ([IO.Path]::IsPathRooted($CookedShaderRoot)) {
        $CookedShaderRoot
    } else {
        Join-Path $root $CookedShaderRoot
    }
    $shaders = (Resolve-Path -LiteralPath $shaderPath).Path
}
$output = Join-Path $build "RealScene/Captures/$RunId"
if (-not (Test-Path -LiteralPath $exe -PathType Leaf) -or
    -not (Test-Path -LiteralPath $shaders -PathType Container)) {
    throw "Build the cooked host and RVXGfx25CandidateCookedShaders$shaderBackend first."
}
if (Test-Path -LiteralPath $output) { throw "Evidence already exists: $output" }
if ($Scenes.Count -eq 0 -or $Pipelines.Count -eq 0 -or
    @($Scenes | Select-Object -Unique).Count -ne $Scenes.Count -or
    @($Pipelines | Select-Object -Unique).Count -ne $Pipelines.Count) {
    throw 'Scene/pipeline selection must be nonempty and unique.'
}
$commit = (& git -c "safe.directory=$($root.Replace('\','/'))" -C $root rev-parse HEAD).Trim()
if ($LASTEXITCODE -ne 0) { throw 'Cannot bind source commit.' }
$exeHash = (Get-FileHash -LiteralPath $exe -Algorithm SHA256).Hash
# Record actual cooked byte inventory as well as HEAD: this worktree may be dirty.
function Get-ShaderInventory {
    @(Get-ChildItem -LiteralPath $shaders -File -Recurse | Sort-Object FullName |
    ForEach-Object { [ordered]@{ path = [IO.Path]::GetRelativePath($shaders, $_.FullName);
        sha256 = (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash } })
}
$shaderInventory = @(Get-ShaderInventory)
New-Item -ItemType Directory -Path $output | Out-Null
$environment = @{}
foreach ($key in @('RVX_VALIDATION_SOURCE_COMMIT','RVX_VALIDATION_PRESET',
    'RVX_VALIDATION_RUN_ID','RVX_DX12_DEBUG_QUEUE_REPORT_PATH','RVX_VULKAN_VALIDATION_REPORT_PATH')) {
    $environment[$key] = [Environment]::GetEnvironmentVariable($key, 'Process')
}
$results = [Collections.Generic.List[object]]::new()
Push-Location (Split-Path $exe)
try {
    $env:RVX_VALIDATION_SOURCE_COMMIT = $commit
    $env:RVX_VALIDATION_PRESET = $Preset
    Remove-Item -Path Env:RVX_DX12_DEBUG_QUEUE_REPORT_PATH,Env:RVX_VULKAN_VALIDATION_REPORT_PATH -ErrorAction SilentlyContinue
    foreach ($scene in $Scenes) { foreach ($pipeline in $Pipelines) {
        $id = "$RunId-$scene-$pipeline"
        $stem = Join-Path $output "$scene-$pipeline"
        $env:RVX_VALIDATION_RUN_ID = $id
        [Environment]::SetEnvironmentVariable($nativeReportVariable, "$stem-native.json", 'Process')
        $readyTimeout = if ($PSBoundParameters.ContainsKey('ReadyTimeoutMs')) {
            $ReadyTimeoutMs
        } elseif ($scene -eq 'bistro-showcase' -or $View -eq 'walkthrough') {
            1200000
        } else { 120000 }
        # The host checks its total frame limit against the requested tick.
        # Leave headroom for pre-roll on long routes within the host cap.
        $frameLimit = [Math]::Min(10000, [Math]::Max(2400, $CaptureTick + 240))
        $arguments = @('--sample',$scene,'--backend',$Backend,'--cooked-shader-root',$shaders,
            '--pipeline',$pipeline,'--render-path',$RenderPath,'--quality','high','--view',$View,
            '--smoke','--frames',"$CaptureTick",'--capture-tick',"$CaptureTick",'--fixed-delta','0.0166666666666667',
            '--wait-ready','--ready-timeout-ms',$readyTimeout,'--ready-max-frames',"$frameLimit",
            '--width',"$Width",'--height',"$Height",'--screenshot',"$stem.ppm",
            '--report',"$stem.json",'--diagnostics','--validation')
        if ($ShowcaseProfile) { $arguments += @('--showcase-profile',$ShowcaseProfile) }
        if ($ShowcaseTour) { $arguments += '--showcase-tour' }
        if ($CaptureWindow) { $arguments += @('--capture-window', "$CaptureWindow") }
        if ($BorderlessWindow) { $arguments += '--borderless-window' }
        if ($DeferredInstancing) { $arguments += '--deferred-instancing' }
        if ($DisableInstancing) { $arguments += @('--instancing', 'disabled') }
        if ($Probe -eq 'exposure') { $arguments += '--exposure-qualification-probe' }
        if ($Probe -eq 'gpu-culling') { $arguments += '--gpu-scene-culling-qualification' }
        if ($RoomGlobalIBL) { $arguments += '--room-global-ibl' }
        if ($RoomGI) { $arguments += '--room-gi' }
        if ($RoomGISsr) { $arguments += '--room-gi-ssr' }
        if ($null -ne $RoomGISeed) {
            $arguments += @('--room-gi-seed', $RoomGISeed.ToString([Globalization.CultureInfo]::InvariantCulture))
        }
        if ($RoomGIView -ne 'beauty') { $arguments += @('--room-gi-view', $RoomGIView) }
        if ($null -ne $RoomExposureEV100) {
            $arguments += @('--room-exposure-ev100', $RoomExposureEV100.ToString([Globalization.CultureInfo]::InvariantCulture))
        }
        # AO probe intentionally introduces host-owned camera motion to test
        # reprojection. It must not be compared as a fixed-camera beauty frame.
        if ($Probe -eq 'ao') { $arguments += '--ambient-occlusion-qualification-probe' }
        $timer = [Diagnostics.Stopwatch]::StartNew()
        & $exe @arguments *> "$stem.log"
        $timer.Stop()
        $exitCode = $LASTEXITCODE
        [ordered]@{
            runId=$id; executableSha256=$exeHash; readyTimeoutMs=$readyTimeout
            processElapsedMs=$timer.ElapsedMilliseconds; exitCode=$exitCode; arguments=$arguments
        } | ConvertTo-Json | Set-Content -LiteralPath "$stem-launch.json" -Encoding utf8NoBOM
        if ($exitCode -ne 0) { throw "$id exited $exitCode; see $stem.log" }
        # API debug layers do not observe commands rejected by the RHI before
        # submission. Such errors invalidate even an otherwise successful frame.
        if (Select-String -LiteralPath "$stem.log" -Pattern '\[(RHI|RENDER|CORE)\]\s+\[(error|critical)\]' -Quiet) {
            throw "Engine error in $stem.log"
        }
        foreach ($path in @("$stem.json","$stem-native.json","$stem.ppm")) {
            if (-not (Test-Path -LiteralPath $path -PathType Leaf) -or
                (Get-Item -LiteralPath $path).Length -eq 0) { throw "Missing evidence: $path" }
        }
        $report = Get-Content -LiteralPath "$stem.json" -Raw | ConvertFrom-Json
        Assert-SceneValidationEvidence $Backend "$stem-native.json" $report.renderDiagnostics -RequireNoWarnings
        $expectsRoomGI = $RoomGI -or ($cinematicRoom -and $scene -eq 'authored-living-room')
        if ($expectsRoomGI -and (-not $report.renderDiagnostics.diffuseGIRequested -or
            -not $report.renderDiagnostics.diffuseGICompleted -or
            -not $report.renderDiagnostics.diffuseGIHistorySampled -or
            -not $report.renderDiagnostics.diffuseGIHistoryCommitted -or
            $report.renderDiagnostics.diffuseGIFrameSequence -ne $report.presentedFrameSequence -or
            $report.renderDiagnostics.diffuseGIHistoryFrameSequence -ne $report.renderDiagnostics.diffuseGIFrameSequence -or
            $report.renderDiagnostics.diffuseGIRays -le 0 -or
            $report.renderDiagnostics.diffuseGIInvalidSamples -ne 0)) {
            throw 'Required GI GPU completion evidence is missing or invalid.'
        }
        if ($expectsRoomGI -and -not $RoomGISsr -and $RoomGIView -eq 'beauty' -and $report.renderDiagnostics.litReflectionRays -le 0) {
            throw 'Incident-lit reflection dispatch evidence is missing.'
        }
        # SampleScreenshotWriter emits a canonical RGB8 P6 header. The sample
        # report echoes the requested dimensions, so check the actual readback.
        $header = [Text.Encoding]::ASCII.GetBytes("P6`n$Width $Height`n255`n")
        $image = [IO.File]::OpenRead("$stem.ppm")
        try {
            if ($image.Length -ne $header.Length + ([long]$Width * $Height * 3)) {
                throw "Unexpected P6 capture size: $id"
            }
            foreach ($byte in $header) {
                if ($image.ReadByte() -ne $byte) { throw "Unexpected P6 capture header: $id" }
            }
        } finally {
            $image.Dispose()
        }
        $capture = $report.visualContractReceipt
        $frame = $capture.captureCarryingFrameSequence
        $receipt = $capture.renderExecutionReceipt
        if ($null -ne $RoomGISeed -and
            $report.visualContractReceipt.deterministicSeed -ne $RoomGISeed) {
            throw "Expected seed $RoomGISeed in executed capture receipt: $id"
        }
        if ($RoomGISsr) {
            $ssr = $report.renderDiagnostics.presentedSSRTrace
            if ($report.renderDiagnostics.diffuseGIFrameSequence -ne $frame -or
                $report.renderDiagnostics.litReflectionRays -ne 0 -or
                $ssr.frameSequence -ne $frame -or -not $ssr.presented -or
                -not $ssr.graphExecutionFinalized -or -not $ssr.executed -or
                -not $ssr.hiZBuilt -or -not $ssr.traceScheduled -or $ssr.hiZMipCount -le 0 -or
                $ssr.hiZPassCount -ne $ssr.hiZMipCount -or $ssr.tracePassCount -ne 1 -or
                $ssr.resolvePassCount -ne 1) {
                throw "Missing same-frame GI and SSR trace execution: $id"
            }
            $features = @($receipt.features | Where-Object phase -eq 'reflection')
            if ($features.Count -ne 1) { throw "Expected one reflection feature: $id" }
            $feature = $features[0]
            if (-not $feature.selected -or -not $feature.readiness.executed -or $feature.fallbackUsed -or
                $feature.executedGraphPassCount -ne $feature.graphPassCount -or
                $feature.graphPassNames.Count -ne $feature.graphPassCount -or
                $feature.graphPassNames -ccontains 'SSRNeutralReflectionInputs') {
                throw "Incomplete reflection feature execution: $id"
            }
            foreach ($pass in @('RayTracedDiffuseGI','SSRHiZBase','SSRHiZTrace','SSRProbeIBLResolve')) {
                if (@($feature.graphPassNames -ceq $pass).Count -ne 1) {
                    throw "Missing or duplicate $pass in capture receipt: $id"
                }
            }
            if (@($feature.graphPassNames -ceq 'SSRHiZReduce').Count -ne ($ssr.hiZMipCount - 1)) {
                throw "Hi-Z mip chain does not match the capture receipt: $id"
            }
        }
        $ao = $receipt.ambientOcclusion
        if (-not $report.pass -or $report.validationRunId -ne $id -or
            $report.sampleName -ne $scene -or $report.requestedBackend -ne $Backend -or
            $report.backend -ne $Backend -or $receipt.backend -ne $Backend -or
            $report.requestedRenderPath -ne $RenderPath -or $report.actualRenderPath -ne $RenderPath -or
            $report.width -ne $Width -or $report.height -ne $Height -or $report.quality -ne 'high' -or
            ($ShowcaseProfile -and $report.showcaseProfile -ne $ShowcaseProfile) -or
            ($ShowcaseTour -and -not $report.showcaseTour) -or
            -not $capture.satisfied -or $capture.captureTick -ne $CaptureTick -or
            $capture.cameraBookmarkId -ne $View -or $capture.requestedPipeline -ne $pipeline -or
            $frame -le 0 -or $report.presentedFrameSequence -ne $frame -or
            $receipt.frameIdentity.frameSequence -ne $frame -or
            $receipt.frameIdentity.sceneRevision -ne $capture.captureSceneRevision -or
            $receipt.frameIdentity.surfaceGeneration -ne $capture.captureSurfaceGeneration -or
            $receipt.frameIdentity.configurationRevision -ne $capture.captureConfigurationRevision -or
            $receipt.viewIdentity.role -ne 'main' -or $receipt.viewIdentity.subViewIndex -ne 0 -or
            $receipt.viewIdentity.sceneRuntimeId -ne $capture.captureSceneRuntimeId -or
            $receipt.viewIdentity.cameraEntityPacked -ne $capture.captureCameraEntityPacked -or
            $receipt.build.sourceCommit -ne $commit -or $receipt.build.preset -ne $Preset -or
            $receipt.resolvedRecipe -ne $pipeline -or -not $receipt.succeeded -or
            -not $receipt.presented -or -not $receipt.lighting.iblExecutionReady -or
            -not $ao.executed -or -not $ao.lightingConsumerExecuted -or $ao.fallbackUsed -or
            -not $receipt.postProcess.taaExecuted -or $receipt.postProcess.fallbackUsed -or
            @($report.fallbackReasons).Count -ne 0 -or
            @($receipt.features | Where-Object fallbackUsed).Count -ne 0) {
            throw "Incomplete or failed rendering evidence: $id"
        }
        if ($ShowcaseProfile) {
            Assert-DrawLane $report.renderDiagnostics $RenderPath
            Assert-DrawLighting $ao $receipt.postProcess
        }
        $realtimeRoom = $scene -eq 'authored-living-room' -and $ShowcaseProfile -eq 'realtime' -and
            $pipeline -eq 'deferred'
        if ($DisableInstancing -and $report.renderDiagnostics.instancingRequestedMode -cne 'Disabled') {
            throw "The instancing control was not honored: $id"
        }
        if ($DeferredInstancing) {
            $inst = $report.renderDiagnostics.deferredInstancing
            Assert-DeferredBatch -Work $inst -Sequence $frame -Run $id
        }
        if ($realtimeRoom) {
            Assert-RoomIrradianceEvidence -Report $report -GlobalOnly ([bool]$RoomGlobalIBL) -Run $id
        }
        if ($scene -eq 'rainfall-gorge') {
            if ($report.renderDiagnostics.instancingRequestedMode -cne 'Disabled') {
                throw "Gorge requires per-object wind deformation bindings: $id"
            }
            if ($View -ne 'walkthrough') {
                $velocity = @($receipt.features | Where-Object { $_.graphPassNames -ccontains 'ObjectVelocityPass' })
                if ($velocity.Count -ne 1 -or !$velocity[0].selected -or !$velocity[0].readiness.executed -or
                    $velocity[0].executedGraphPassCount -ne $velocity[0].graphPassCount -or
                    $report.renderDiagnostics.vegetationVelocityDraws -le 0) {
                    throw "No confirmed wind-enabled masked object velocity draws: $id"
                }
            }
            $streams = @($receipt.features | Where-Object { $_.graphPassNames -ccontains 'RiverSurface' })
            if ($streams.Count -ne 1 -or -not $streams[0].selected -or -not $streams[0].readiness.executed -or
                $streams[0].executedGraphPassCount -ne $streams[0].graphPassCount -or
                @($streams[0].graphPassNames -ceq 'RiverSurface').Count -ne 1 -or
                'RainfallGorgeFullyResident' -notin $report.enabledFeatures -or
                -not ($report.resourceDiagnostics -match '^Gorge terrain chunks=64, mesh LOD switches=\d+$')) {
                throw "Gorge residency, terrain selection or river execution is incomplete: $id"
            }
        }
        if ($scene -ne 'authored-living-room' -and
            (-not $report.renderDiagnostics.directionalShadowSamplingEnabled -or
             $report.renderDiagnostics.directionalShadowDrawCount -le 0)) {
            throw "Expected directional shadow execution: $id"
        }
        if ($Probe -eq 'exposure' -and -not $receipt.postProcess.exposureProbeReady) {
            throw "Missing exposure readback: $id"
        }
        if ($Probe -eq 'ao' -and (-not $ao.probeReady -or $ao.probeOccludedSampleCount -le 0 -or
            $ao.probeOccludedSampleCount -ge $ao.probeSampleCount)) { throw "Neutral/missing AO probe: $id" }
        if ($scene -in @('bistro-showcase', 'roadside-station') -and
            $report.visualContractReceipt.visualContractVersion -ne 2) {
            throw "Expected a v2 showcase manifest. Stage the current scene before capture: $id"
        }
        if ($scene -in @('bistro-showcase', 'roadside-station') -and $View -ne 'walkthrough') {
            $d = $report.renderDiagnostics
            $shadowSpots = if ($scene -eq 'bistro-showcase') { 3 } else { 2 }
            if ($d.spotShadowRequestedCount -ne $shadowSpots -or
                $d.localShadowRequestCount -ne $shadowSpots -or -not $d.localShadowAtlasReady -or
                $d.localShadowCasterDrawCount -le 0 -or $d.localShadowFallbackReason) {
                throw "Expected $shadowSpots shadow-casting fixtures in $id"
            }
        }
        if ($scene -eq 'bistro-showcase') {
            $models = @($report.assets | Where-Object { $_.id -eq 'bistro-v1' -and $_.loaded })
            if ($models.Count -ne 1 -or 'BistroFullyResident' -notin $report.enabledFeatures -or
                'bistro.source_nodes=5908' -notin $report.resourceDiagnostics -or
                'bistro.materials=254' -notin $report.resourceDiagnostics -or
                $report.renderDiagnostics.pointLightAdmittedCount -ne 14 -or
                $report.renderDiagnostics.spotLightAdmittedCount -ne 3 -or
                $report.renderDiagnostics.renderSceneObjectCount -ne 2909 -or
                $report.renderDiagnostics.visibleObjectCount -le 1) {
                throw "Bistro model or multi-object presentation evidence missing: $id"
            }
        }
        if ($scene -eq 'roadside-station') {
            $models = @($report.assets | Where-Object loaded | ForEach-Object id)
            if ('roadside-station-v1' -notin $models -or 'service-bay-bench-v1' -notin $models) {
                throw "Missing station architecture or inspection bench: $id"
            }
            if ($View -ne 'walkthrough' -and 'RoadsideStationInspectionLightsOn' -notin $report.enabledFeatures) {
                throw "Expected the inspection lights for a static Northline view: $id"
            }
            if ($View -eq 'walkthrough' -and $CaptureTick -in @(360,480,900)) {
                $switchOn = $CaptureTick -eq 480
                $requiredState = if ($switchOn) { 'RoadsideStationInspectionLightsOn' } else { 'RoadsideStationInspectionLightsOff' }
                if ($requiredState -notin $report.enabledFeatures -or
                    'RoadsideStationSwitchReached' -notin $report.enabledFeatures -or
                    ($CaptureTick -eq 900 -and 'RoadsideStationReturnedToForecourt' -notin $report.enabledFeatures)) {
                    throw "Roadside walkthrough evidence disagrees with tick ${CaptureTick}: $id"
                }
                $observed = @{}
                foreach ($line in $report.resourceDiagnostics) {
                    if ($line -match '^roadside\.([a-z_]+)=(-?[0-9]+(?:\.[0-9]+)?)$') {
                        $observed[$Matches[1]] = [double]::Parse($Matches[2], [Globalization.CultureInfo]::InvariantCulture)
                    }
                }
                $returned = $CaptureTick -eq 900
                $x = if ($returned) { 6000 } else { 3080 }
                $z = if ($returned) { 11000 } else { 20 }
                $toggles = if ($returned) { 2 } elseif ($switchOn) { 1 } else { 0 }
                if ($observed.walkthrough_tick -ne $CaptureTick -or $observed.entered_office -ne 1 -or
                    $observed.entered_bay -ne 1 -or $observed.inspection_toggle_count -ne $toggles -or
                    !$observed.ContainsKey('position_x_mm') -or !$observed.ContainsKey('position_z_mm') -or
                    !$observed.ContainsKey('inspection_total_candela') -or
                    (!$switchOn -and $observed.inspection_total_candela -ne 0) -or
                    ($observed.inspection_total_candela -gt 0) -ne $switchOn -or
                    [Math]::Abs($observed.position_x_mm - $x) -gt 20 -or
                    [Math]::Abs($observed.position_z_mm - $z) -gt 20) {
                    throw "Roadside walkthrough position or measured light state is incorrect: $id"
                }
                if ($switchOn -and (-not $report.renderDiagnostics.localShadowAtlasReady -or
                    $report.renderDiagnostics.spotShadowRequestedCount -lt 2 -or
                    $report.renderDiagnostics.localShadowCasterDrawCount -le 0)) {
                    throw "Inspection lights did not produce local shadows: $id"
                }
            }
        }
        $result = [ordered]@{ scene=$scene; pipeline=$pipeline; runId=$id; roomGI=$expectsRoomGI;
            deterministicSeed=$report.visualContractReceipt.deterministicSeed;
            report="$stem.json"; reportSha256=(Get-FileHash "$stem.json" -Algorithm SHA256).Hash;
            catalog=$report.catalogPath; catalogSha256=(Get-FileHash $report.catalogPath -Algorithm SHA256).Hash;
            imageSha256=(Get-FileHash "$stem.ppm" -Algorithm SHA256).Hash;
            nativeSha256=(Get-FileHash "$stem-native.json" -Algorithm SHA256).Hash }
        if ($realtimeRoom) {
            $result['roomGlobalIBL'] = [bool]$RoomGlobalIBL
            $result['presentedFrameSequence'] = $report.presentedFrameSequence
            $result['textureIBLEnabled'] = $report.renderDiagnostics.textureIBLEnabled
            $result['localIrradiance'] = $report.renderDiagnostics.localIrradiance
        }
        if ($CaptureWindow) {
            Assert-TemporalCaptureWindow -Stem $stem -Count $CaptureWindow -FinalTick $CaptureTick -Capture $capture
            $result['windowSha256'] = (Get-FileHash -LiteralPath "$stem-window.json" -Algorithm SHA256).Hash
        }
        if ($DeferredInstancing) { $result['deferredInstancing'] = $inst }
        $diagnostics = $report.renderDiagnostics
        if ($Probe -eq 'gpu-culling') {
            $result['cullingReadback'] = Read-ShowcaseCullingEvidence $diagnostics $frame
        }
        $result['submission'] = [ordered]@{
            tier = $diagnostics.renderPolicyExecutedTier
            directOpaqueDraws = $diagnostics.gpuDrivenOpaqueDirectDrawCount
            indirectOpaqueBatches = $diagnostics.gpuDrivenOpaqueIndirectBatchCount
            indirectOpaquePackets = $diagnostics.gpuDrivenOpaqueSubmittedSourcePacketCount
            executedOpaqueDraws = if ($diagnostics.opaqueExecutedDrawCountAvailable) {
                $diagnostics.opaqueExecutedDrawCount
            } else { $null }
        }
        $results.Add($result)
        Write-Output "${id}: rendering and native diagnostics passed"
    } }
    if ((Get-FileHash -LiteralPath $exe -Algorithm SHA256).Hash -ne $exeHash) {
        throw 'Executable changed during study.'
    }
    if ((ConvertTo-Json -InputObject @(Get-ShaderInventory) -Depth 4 -Compress) -cne
        (ConvertTo-Json -InputObject $shaderInventory -Depth 4 -Compress)) {
        throw 'Cooked shaders changed during study.'
    }
    foreach ($result in $results) {
        if ((Get-FileHash $result.catalog -Algorithm SHA256).Hash -ne $result.catalogSha256) {
            throw 'Asset catalog changed during study.'
        }
    }
    $singleCinematicRoom = $cinematicRoom -and $Scenes.Count -eq 1
    $recordedSeed = if ($singleCinematicRoom -and $null -eq $RoomGISeed) { $results[0].deterministicSeed } else { $RoomGISeed }
    $recordedExposure = if ($singleCinematicRoom -and $null -eq $RoomExposureEV100) { 1 } else { $RoomExposureEV100 }
    $study = [ordered]@{ schema='RVX.RealSceneStudy'; schemaVersion=1; sourceCommit=$commit;
        runId=$RunId; backend=$Backend; renderPath=$RenderPath; preset=$Preset; configuration=$Configuration;
        probe=$Probe; width=$Width; height=$Height; captureTick=$CaptureTick;
        roomGI=($RoomGI -or $singleCinematicRoom); roomGIView=$RoomGIView; roomGISeed=$recordedSeed;
        roomExposureEV100=$recordedExposure; cookedShaderRoot=$shaders;
        executableSha256=$exeHash; shaders=$shaderInventory; results=$results;
        visualApproval=$false; note='Local current-byte functional study, not immutable commit qualification or Golden approval.' }
    if ($ShowcaseProfile -eq 'realtime' -and 'authored-living-room' -in $Scenes -and 'deferred' -in $Pipelines) {
        $study['roomGlobalIBL'] = [bool]$RoomGlobalIBL
    }
    if ($RoomGISsr) { $study['roomGISsr'] = $true }
    if ($CookedShaderRoot) { $study['shaderRootOverride'] = $true }
    if ($RoomGI -or $RoomGISsr -or $RoomGIView -ne 'beauty' -or
        $null -ne $RoomGISeed -or $null -ne $RoomExposureEV100) {
        $study['roomSettingsOverride'] = $true
    }
    if ($CaptureWindow) { $study['captureWindow'] = $CaptureWindow }
    if ($DeferredInstancing) { $study['deferredInstancing'] = $true }
    if ($DisableInstancing) { $study['instancingDisabled'] = $true }
    if ($ShowcaseProfile) { $study['showcaseProfile'] = $ShowcaseProfile }
    if ($ShowcaseTour) { $study['showcaseTour'] = $true }
    $study['view'] = $View
    $study | ConvertTo-Json -Depth 12 | Set-Content -LiteralPath (Join-Path $output 'study.json') -Encoding utf8NoBOM
} finally {
    Pop-Location
    foreach ($key in $environment.Keys) { [Environment]::SetEnvironmentVariable($key, $environment[$key], 'Process') }
}
