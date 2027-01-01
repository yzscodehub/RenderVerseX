# Exercise only the pure evidence checks. Never execute the native host or create a study directory.
if ($PSVersionTable.PSVersion.Major -lt 7) {
    # The first pwsh on PATH may redirect to Windows PowerShell. Use the
    # same version probe as init.ps1 before parsing the comparison code.
    foreach ($exe in @(Get-Command pwsh -CommandType Application -All -ErrorAction SilentlyContinue |
                       Select-Object -ExpandProperty Source -Unique)) {
        $major = & $exe -NoProfile -NonInteractive -Command '[Console]::Write($PSVersionTable.PSVersion.Major)' 2>$null
        if ($LASTEXITCODE -eq 0 -and "$major" -match '^\d+$' -and [int]$major -ge 7) {
            & $exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $PSCommandPath
            exit $LASTEXITCODE
        }
    }
    throw 'PowerShell 7 or later is required for the submission evidence checks.'
}
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$scriptFile = Join-Path $PSScriptRoot '../../Samples/RenderVerseSamples/Tools/CompareDrawSubmission.ps1'
. (Join-Path $PSScriptRoot '../../Samples/RenderVerseSamples/Tools/ShowcaseSubmissionEvidence.ps1')
$errors = $null
$tree = [Management.Automation.Language.Parser]::ParseFile($scriptFile, [ref]$null, [ref]$errors)
if ($errors.Count) { throw ($errors.Message -join "`n") }
$functions = $tree.FindAll({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] }, $false)
foreach ($name in @('Get-DrawScene','Measure-Distribution','Measure-DrawPresentation','Assert-DrawAssessment')) {
    $fn = @($functions | Where-Object Name -ceq $name)
    if ($fn.Count -ne 1) { throw "Missing contract function $name" }
    . ([scriptblock]::Create($fn[0].Extent.Text))
}

function Assert-Rejected([scriptblock]$Check, [string]$Pattern) {
    try { & $Check } catch {
        if ($_.Exception.Message -match $Pattern) { return }
        throw
    }
    throw "Invalid evidence accepted: $Pattern"
}

# 300 integer intervals add up to five seconds exactly. Averaging the
# converted milliseconds first can put this valid run just below 60 FPS.
function Test-ShowcasePresentBoundary {
    $scriptFile = Join-Path $PSScriptRoot '../../Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1'
    $errors = $null
    $tree = [Management.Automation.Language.Parser]::ParseFile($scriptFile, [ref]$null, [ref]$errors)
    if ($errors.Count) { throw ($errors.Message -join "`n") }
    foreach ($fn in $tree.FindAll({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] }, $false)) {
        if ($fn.Name -in 'Measure-SeriesValues', 'Read-FrameTiming', 'Test-PresentationBudget',
                         'Assert-SceneGIUInt', 'Assert-MixedGeometryFrame') {
            . ([scriptblock]::Create($fn.Extent.Text))
        }
    }
    $PrepareAhead = $DeferredInstancing = $TraceWorker = $false
    $warmupFrames = 60
    $measuredFrames = 300
    $report = @{ presentedFrameSequence=360; renderDiagnostics=@{renderPolicyExecutedTier='Direct'} }
    $launch = @{ environment=@{RVX_VALIDATION_RUN_ID='boundary'}; scene='boundary'; camera=@{view='hero'}
                  renderPath='direct'; showcaseProfile='realtime'; traceSetup=$false }
    $cpu = [pscustomobject]@{accepted=1;frameApply=0;frameBeginAcquire=0;visibility=0;prepare=0;policy=0
                            graphBuild=0;graphCompile=0;graphRecord=0;submit=0;present=0}
    $rows = foreach ($i in 1..300) {
        [pscustomobject]@{tick=60+$i;sourceFrameSequence=60+$i;cpuNs=$cpu;memoryQuerySupported=$false
            presentIntervalNs=16666667-[int]($i -le 100)
            gpu=@{completionValue=$i;timestampFrequency=1000;timestampValidBits=64;elapsedTimestampTicks=1;terminalCriticalPathMs=1.0}
            work=@{visibleObjects=1;opaqueDraws=1;directionalShadowDraws=0;localShadowDraws=0;gpuSceneAllocationBytes=0;gpuSceneUploadBytes=0}
            submission=@{selectedTier='Direct';executedTier='Direct';tierFallbackReason='None'
                         directOpaqueDraws=1;indirectOpaqueBatches=0;indirectSourcePackets=0}}
    }
    $series = @{schema='RVX.SampleBenchmarkFrameSeries';schemaVersion=1;runId='boundary';sample='boundary'
        view='hero'; renderPath='direct';showcaseProfile='realtime';presentIntervalClock='render-steady-clock-present-return'
        surfaceGeneration=1;warmupFrames=60;requestedMeasuredFrames=300;cpuSampleCount=300;gpuSampleCount=300;rows=$rows}
    $exact = Read-FrameTiming $series $report $launch
    if ($exact.meanFps -ne 60) { throw "Exactly five seconds should give 60 FPS, got $($exact.meanFps.ToString('R'))" }
    if (!(Test-PresentationBudget $exact 60 16.67)) { throw 'Rejected an exact FPS boundary.' }
    $rows[0].presentIntervalNs++
    if (Test-PresentationBudget (Read-FrameTiming $series $report $launch) 60 16.67) { throw 'Accepted one nanosecond over budget.' }
    foreach ($row in $rows) { $row.presentIntervalNs = 15000000 }
    foreach ($i in 0..15) { $rows[$i].presentIntervalNs = 16670000 }
    if (!(Test-PresentationBudget (Read-FrameTiming $series $report $launch) 60 16.67)) { throw 'Rejected exact P95.' }
    foreach ($i in 0..15) { $rows[$i].presentIntervalNs++ }
    $slow = Read-FrameTiming $series $report $launch
    if (Test-PresentationBudget $slow 60 16.67) { throw 'Accepted P95 above threshold.' }
    if ($slow.overRealtimeBudgetFrames -ne 16 -or $slow.p99PresentIntervalNs -ne 16670001) {
        throw 'Wrong count of late frames or P99 interval.'
    }
    foreach ($row in $rows) { $row.presentIntervalNs = 16670000 }
    foreach ($i in 0..2) { $rows[$i].presentIntervalNs++ }
    $boundary = Read-FrameTiming $series $report $launch
    if ($boundary.overRealtimeBudgetFrames -ne 3 -or $boundary.p99PresentIntervalNs -ne 16670000) {
        throw 'P99 must use the 297th of 300 sorted intervals and keep the same raw deadline.'
    }

    # A submitted page command is not an observed draw. Keep the total unknown on every row.
    foreach ($row in $rows) {
        $row.work.opaqueDraws = $null
        $row.submission = [pscustomobject]@{selectedTier='Direct'; executedTier='Direct'; tierFallbackReason='None'
            directOpaqueDraws=1L; indirectOpaqueBatches=0L; indirectSourcePackets=0L
            virtualGeometryBatches=1L; virtualGeometryCommands=32L}
    }
    $mixed = Read-FrameTiming $series $report $launch -MixedGeometry
    if ($null -ne $mixed.work.opaqueDraws -or $mixed.p99PresentIntervalNs -ne $boundary.p99PresentIntervalNs) {
        throw 'Mixed draw count or measured interval was invented.'
    }
    Assert-Rejected { Read-FrameTiming $series $report $launch } 'Unexpected virtual geometry'
    Assert-Rejected { Assert-DrawSeriesLane $rows[0] 'Direct' } 'mixed'
    $middle = $rows[143]
    foreach ($change in @(@{virtualGeometryBatches=0L}, @{virtualGeometryBatches=2L},
                           @{virtualGeometryBatches=$true}, @{virtualGeometryCommands=0L},
                           @{virtualGeometryCommands='32'}, @{directOpaqueDraws=0L},
                           @{indirectOpaqueBatches=1L}, @{indirectSourcePackets=1L},
                           @{selectedTier='IndirectGrouped'}, @{executedTier='GPUResidentScene'},
                           @{tierFallbackReason='PlannedFallback'})) {
        $key = @($change.Keys)[0]
        $previous = $middle.submission.$key
        $middle.submission.$key = $change[$key]
        Assert-Rejected { Read-FrameTiming $series $report $launch -MixedGeometry } 'Mixed geometry|SceneGI integer'
        $middle.submission.$key = $previous
    }
    $middle.work.opaqueDraws = 1L
    Assert-Rejected { Read-FrameTiming $series $report $launch -MixedGeometry } 'unknown total'
}
Test-ShowcasePresentBoundary

function Test-MixedGeometryClock {
    $file = Join-Path $PSScriptRoot '../../Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1'
    $base = @{ RunId='bad-geometry-clock'; VirtualGeometryDescriptor='unused.json'; SceneGI='diffuse'
               Scenes=@('rainfall-gorge'); Backend=@('vulkan'); BuildDir='__no_geometry_build__' }
    foreach ($change in @(@{VirtualGeometryDescriptor=' '}, @{ShowcaseProfile='cinematic'}, @{Pipeline='forward-plus'},
                           @{RenderPath='gpu-driven'}, @{View='walkthrough'}, @{SceneGI='lit'}, @{SceneGISamples='2'},
                           @{Backend=@('dx12','vulkan')}, @{Scenes=@('roadside-station')}, @{Scenes=@('authored-living-room')},
                           @{Scenes=@('rainfall-gorge','bistro-showcase')}, @{Motion=$true;MotionEndTick=361},
                           @{Motion=$true;SceneGIComparisonRound=$true}, @{TraceSetup=$true}, @{TraceWorker='normal'},
                           @{PrepareAhead=$true}, @{TraceGpuPasses=$true}, @{DiagnosticShaderRoot='other'},
                           @{GpuReadyMaxFrames=2400}, @{CinematicUHD=$true}, @{DeferredInstancing=$true},
                           @{SceneGIMask='alpha'}, @{SceneGIProbes=$true}, @{SceneGIMaskAudit=$true},
                           @{SceneGIScreen='trace'}, @{SceneGIGather=$true}, @{SceneGISurface='fill'},
                           @{SceneGIRadiance='reuse'}, @{SceneGIAdaptive='reuse'})) {
        $candidate = $base.Clone()
        foreach ($k in $change.Keys) { $candidate[$k] = $change[$k] }
        Assert-Rejected { & $file @candidate } 'VirtualGeometryDescriptor requires'
    }
    $base.Remove('SceneGI')
    Assert-Rejected { & $file @base } 'VirtualGeometryDescriptor requires'

    $errors = $null
    $ast = [Management.Automation.Language.Parser]::ParseFile($file,[ref]$null,[ref]$errors)
    if ($errors.Count) { throw ($errors.Message -join "`n") }
    foreach ($fn in $ast.FindAll({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] }, $false)) {
        if ($fn.Name -in 'Assert-SceneGIUInt','Assert-SceneGIFlags','Assert-MixedGeometryBudget') {
            . ([scriptblock]::Create($fn.Extent.Text))
        }
    }
    function New-WorkCharge([long]$Resident) {
        @{io=0; decoded=0; queued=0; staging=0; resident=$Resident; retiring=0}
    }
    function New-WorkSnapshot([long]$Used) {
        $limit = 4096L * 1MB
        @{schemaVersion=1; enabled=$true; epoch=1; activeLeases=$Used/32; peakDevice=64
          limits=@{io=$limit;decoded=$limit;queued=$limit;staging=$limit;device=$limit}
          used=(New-WorkCharge $Used); peak=@{io=0;decoded=0;queued=12;staging=8;resident=64;retiring=0}
          byClass=@{geometry=(New-WorkCharge ($Used/2));texture=(New-WorkCharge ($Used/2))
                    lighting=(New-WorkCharge 0);shadow=(New-WorkCharge 0)}
          estimatedDeviceUploads=0;queriedDeviceUploads=3;deniedUploads=0;deferredUploads=0
          poolRequirementBytes=[long]($Used*3/4);poolEstimatedBytes=0;poolRejections=0;poolReserveSkips=0}
    }
    $json = @{workBudget=(New-WorkSnapshot 64);shutdownWorkBudget=(New-WorkSnapshot 0)
              gpuSceneAllocationBytes=4;gpuSceneBudget=@{residentBytes=8;stagingBytes=0;estimatedResidentBytes=4
                estimatedStagingBytes=0;rejections=0}} | ConvertTo-Json -Depth 5 -Compress
    Assert-MixedGeometryBudget (ConvertFrom-Json $json)
    foreach ($mutation in @({$d.workBudget.limits.device=4096L}, {$d.workBudget.poolRejections=1L},
                            {$d.workBudget.deniedUploads=1L}, {$d.workBudget.peakDevice=1L},
                            {$d.workBudget.byClass.geometry.resident=33L}, {$d.gpuSceneBudget.rejections=1L},
                            {$d.gpuSceneBudget.residentBytes=40L}, {$d.shutdownWorkBudget.epoch=2L},
                            {$d.shutdownWorkBudget.activeLeases=1L}, {$d.shutdownWorkBudget.peak.queued=0L},
                            {$d.shutdownWorkBudget = $d.workBudget})) {
        $d = ConvertFrom-Json $json
        & $mutation
        Assert-Rejected { Assert-MixedGeometryBudget $d } 'SceneGI integer|accounting|render budget|survived shutdown'
    }
}
Test-MixedGeometryClock

$defaults = @{}
foreach ($parameter in $tree.ParamBlock.Parameters) {
    if ($parameter.DefaultValue) {
        $defaults[$parameter.Name.VariablePath.UserPath] = $parameter.DefaultValue.SafeGetValue()
    }
}
if ($defaults.Scenes.Count -ne 1 -or $defaults.Scenes[0] -cne 'bistro-showcase' -or
    $defaults.Pipeline -cne 'deferred' -or $defaults.Width -ne 2560 -or $defaults.Height -ne 1440 -or
    $defaults.Configuration -cne 'Release' -or $defaults.BuildDir -cne 'build/win_x64_release') {
    throw 'Default comparison must be one Release QHD Bistro capture pair before timing.'
}
foreach ($name in @('bistro-showcase','roadside-station','authored-living-room')) {
    $request = Get-DrawScene $name 'pr'
    $tick = if ($name -eq 'bistro-showcase') { 24 } else { 120 }
    if ($request.quality -cne 'high' -or $request.tick -ne $tick -or $request.view -cne 'hero' -or !$request.package) {
        throw "Invalid cooked scene request $name"
    }
}
Assert-Rejected { Get-DrawScene rainfall-gorge pr } 'unsupported'
if ((Get-DrawScene rendering-stress nightly).view -cne 'benchmark-nightly' -or
    (Get-DrawScene gpu-driven pr).view -cne 'benchmark' -or (Get-DrawScene pbr-materials pr).quality -cne 'high') {
    throw 'Explicit synthetic comparisons must retain their camera and quality settings.'
}

$lane = @{
    opaqueExecutionCompleted=$true; renderPolicyExecutedTier='GPUResidentScene'
    renderPolicySelectedTier='GPUResidentScene'; renderPolicyTierFallbackReason='None'
    gpuDrivenRequestedMode='ForceEnabled'; gpuDrivenEnabled=$true; gpuDrivenGraphPassAdded=$true
    gpuDrivenGraphPassRecorded=$true; gpuDrivenExecutionRecorded=$true
    gpuDrivenOpaqueIndirectRequested=$true; gpuDrivenOpaqueIndirectEligible=$true
    gpuDrivenOpaqueIndirectSubmitted=$true; gpuDrivenOpaqueIndirectBatchCount=506
    gpuDrivenOpaqueIndirectDrawUpperBound=506; gpuDrivenOpaqueSubmittedSourcePacketCount=2567
    gpuDrivenOpaqueDirectDrawCount=0; opaqueExecutedDrawCountAvailable=$false; opaqueExecutedDrawCount=0
}
Assert-DrawLane $lane 'gpu-driven'
$lane.renderPolicySelectedTier = 'IndirectGrouped'
Assert-Rejected { Assert-DrawLane $lane 'gpu-driven' } 'fallback'
$lane.renderPolicySelectedTier = 'GPUResidentScene'
$lane.gpuDrivenOpaqueIndirectDrawUpperBound = 540
Assert-Rejected { Assert-DrawLane $lane 'gpu-driven' } 'recorded indirect'
$lane.gpuDrivenOpaqueIndirectDrawUpperBound = 506
$lane.gpuDrivenOpaqueSubmittedSourcePacketCount = 3
Assert-Rejected { Assert-DrawLane $lane 'gpu-driven' } 'recorded indirect'
$lane.gpuDrivenOpaqueSubmittedSourcePacketCount = 2567
$series = @{ presentIntervalClock='render-steady-clock-present-return'; rows=@(
    @{presentIntervalNs=10000000}, @{presentIntervalNs=20000000}, @{presentIntervalNs=30000000}) }
$distribution = Measure-DrawPresentation $series
if ($distribution.mean -ne 20 -or $distribution.p95 -ne 30 -or 1000 / $distribution.mean -ne 50) {
    throw 'Presentation throughput must use the mean time over all intervals.'
}
$series.rows[1].presentIntervalNs = 0
Assert-Rejected { Measure-DrawPresentation $series } 'presentation interval'
$lane.opaqueExecutedDrawCountAvailable = $true
Assert-Rejected { Assert-DrawLane $lane 'gpu-driven' } 'recorded indirect'
$lane.opaqueExecutedDrawCount = 507
Assert-Rejected { Assert-DrawLane $lane 'gpu-driven' } 'recorded indirect'
$lane.opaqueExecutedDrawCountAvailable = $false
$lane.opaqueExecutedDrawCount = 2
Assert-Rejected { Assert-DrawLane $lane 'gpu-driven' } 'recorded indirect'
$lane.opaqueExecutedDrawCount = 0
$frame = @{ tick=66; work=@{opaqueDraws=$null}; submission=@{executedTier='GPUResidentScene';
    selectedTier='GPUResidentScene'; tierFallbackReason='None';
    directOpaqueDraws=0; indirectOpaqueBatches=506; indirectSourcePackets=2567} }
Assert-DrawSeriesLane $frame 'GPUResidentScene'
$frame.submission.tierFallbackReason = 'PlannedFallback'
Assert-Rejected { Assert-DrawSeriesLane $frame 'GPUResidentScene' } 'submission tier'
$frame.submission.tierFallbackReason = 'None'
Assert-Rejected { Assert-DrawSeriesLane $frame 'IndirectGrouped' } 'submission tier'
$frame.work.opaqueDraws = 0
Assert-Rejected { Assert-DrawSeriesLane $frame 'GPUResidentScene' } 'Invalid observed'
$frame.work.opaqueDraws = 507
Assert-Rejected { Assert-DrawSeriesLane $frame 'GPUResidentScene' } 'mixed'
$frame.work.opaqueDraws = 140
$frame.submission.directOpaqueDraws = 140
Assert-Rejected { Assert-DrawSeriesLane $frame 'GPUResidentScene' } 'mixed'
$frame.submission.executedTier = 'Direct'
$frame.submission.selectedTier = 'Direct'
Assert-Rejected { Assert-DrawSeriesLane $frame 'Direct' } 'mixed'
$frame.submission.indirectOpaqueBatches = $frame.submission.indirectSourcePackets = 0
Assert-DrawSeriesLane $frame 'Direct'
$opaque = @{
    requested=$true; required=$true; readbackAllocated=$true; copyRecorded=$true
    submissionAccepted=$true; completionObserved=$true; compared=$true; matched=$true
    inputCoverageCompared=$true; inputCoverageMatched=$true; directVisibilityCoverageCompared=$true
    directVisibilityCoverageMatched=$true; cullOutputsCompared=$true; cullOutputsMatched=$true
    indirectArgumentsCompared=$true; indirectArgumentsMatched=$true; rasterPayloadMatched=$true
    rasterPayloadCompared=$true; tierOneRasterTranscriptCompared=$true; tierOneRasterTranscriptMatched=$true
    frameSequence=900; capturedTier='GPUResidentScene'; gpuSceneLeaseVersion=13; candidateVersion=4
    activeRowVersion=5; mismatch='None'
    completionValue=21; recordEpoch=3; observedGPUInputPacketCount=8; expectedGPUInputPacketCount=8
    missingDirectVisiblePacketCount=0; expectedVisibleInstanceCount=4; observedVisibleInstanceCount=4
    expectedSubmittedDrawCount=2; observedSubmittedDrawCount=2; drawGroupCount=3; gpuOnlyVisiblePacketCount=0
}
$proof = @{
    gpuSceneQualificationTargetFrameSequence=900; gpuSceneQualificationTargetPublishedSequence=900
    gpuSceneQualificationTargetSubmittedSequence=900; gpuSceneQualificationTargetPresentedSequence=900
    renderPolicyExecutedTier='GPUResidentScene'; gpuDrivenOpaqueIndirectBatchCount=3; gpuSceneResidentVersion=13
    gpuDrivenOpaqueSubmittedSourcePacketCount=8; gpuSceneOpaqueQualification=$opaque
    gpuSceneDepthQualification=@{required=$false}
}
$readback = Read-ShowcaseCullingEvidence $proof 900
if ($readback.Opaque.commands -ne 2 -or $readback.Opaque.groups -ne 3 -or
    $readback.Opaque.visibleInstances -ne 4 -or $readback.Contains('Depth')) {
    throw 'Post-fence values cannot be inferred from submission counts.'
}
Assert-Rejected { Read-ShowcaseCullingEvidence $proof 901 } 'different presentation'
$opaque.gpuSceneLeaseVersion = $opaque.candidateVersion
Assert-Rejected { Read-ShowcaseCullingEvidence $proof 900 } 'Invalid GPU scene lease'
$opaque.gpuSceneLeaseVersion = $proof.gpuSceneResidentVersion
$opaque.candidateVersion = 0
Assert-Rejected { Read-ShowcaseCullingEvidence $proof 900 } 'Invalid GPU scene lease'
$opaque.candidateVersion = 4
$opaque.activeRowVersion = 0
Assert-Rejected { Read-ShowcaseCullingEvidence $proof 900 } 'coverage'
$opaque.activeRowVersion = 5
$opaque.mismatch = 'InputCoverage'
Assert-Rejected { Read-ShowcaseCullingEvidence $proof 900 } 'coverage'
$opaque.mismatch = 'None'
$opaque.missingDirectVisiblePacketCount = 1
Assert-Rejected { Read-ShowcaseCullingEvidence $proof 900 } 'coverage'
$opaque.missingDirectVisiblePacketCount = 0
$opaque.capturedTier = $proof.renderPolicyExecutedTier = 'IndirectGrouped'
Assert-Rejected { Read-ShowcaseCullingEvidence $proof 900 } 'Unexpected GPU scene lease'
$opaque.gpuSceneLeaseVersion = $opaque.candidateVersion = 0
$proof.gpuSceneDepthQualification = $opaque.Clone()
$readback = Read-ShowcaseCullingEvidence $proof 900
if ($readback.Depth.commands -ne 2) { throw 'Missing depth readback.' }
foreach ($identity in @('recordEpoch', 'completionValue')) {
    $proof.gpuSceneDepthQualification[$identity]++
    Assert-Rejected { Read-ShowcaseCullingEvidence $proof 900 } 'one recording and completion'
    $proof.gpuSceneDepthQualification[$identity]--
}
$proof.gpuSceneDepthQualification.tierOneRasterTranscriptMatched = $false
Assert-Rejected { Read-ShowcaseCullingEvidence $proof 900 } 'Depth GPU proof'
$lane.gpuDrivenOpaqueDirectDrawCount = 1
Assert-Rejected { Assert-DrawLane $lane 'gpu-driven' } 'recorded indirect'
$lane.gpuDrivenOpaqueDirectDrawCount = 0
$lane.gpuDrivenOpaqueIndirectBatchCount = 0
Assert-Rejected { Assert-DrawLane $lane 'gpu-driven' } 'recorded indirect'
$ao = @{ executed=$true; lightingConsumerExecuted=$true; fallbackUsed=$false; outputPublished=$true
    aoFieldContentHash=17; lightingAOFieldContentHash=17 }
$post = @{ taaExecuted=$true; fallbackUsed=$false }
Assert-DrawLighting $ao $post
$ao.lightingConsumerExecuted = $false
Assert-Rejected { Assert-DrawLighting $ao $post } 'AO consumption'
$ao.lightingConsumerExecuted = $true
$ao.lightingAOFieldContentHash = 18
Assert-Rejected { Assert-DrawLighting $ao $post } 'AO consumption'

$Pipeline='forward-plus'
$Backend='dx12'
$Width=2560
$Height=1440
$product = @{ seed=2612; manifestSha256='abc'; assets=@{ 'bistro-v1'=@{ digest='def' } } }
$fp = @{ sampleId='bistro-showcase'; backend=$Backend; device='device'; engineBuild='test'; sampleRevision='2'
    assetSet='rvx-asset-set-v1|model:bistro-v1@cooked-artifact:self-contained-artifact:sha256:def:bytes=1:files=1'
    renderConfiguration='forward-plus|direct|high|2560x1440|view=hero|fixed-time=1/60|deterministic-seed=2612|capture-tick=0|validation=off|assessment-profile=benchmark|sample-manifest-v=1|sample-manifest-sha256=abc' }
$assessment = @{ schema='RVX.FrameworkAssessmentReport'; schemaVersion=2; blocked=$false
    metadata=@{ fingerprint=$fp; values=@{ 'assetContent.assetSetStatus'='verified' } } }
Assert-DrawAssessment $assessment $product 'bistro-showcase' direct
$product.seed++
Assert-Rejected { Assert-DrawAssessment $assessment $product 'bistro-showcase' direct } 'deterministic-seed'

# Exercise sampling requests without evaluating the benchmark runner itself.
. (Join-Path $PSScriptRoot '../../Samples/RenderVerseSamples/Tools/SceneGIEvidence.ps1')
function Test-SceneGIPhysicalLobeCounters {
    # Four diffuse misses plus a reflected hit followed by 63 transmitted
    # blockers and a visible miss. The 64 shadows also belong to R.
    $overlap = [pscustomobject]@{receivers=1L; lightEvaluations=1L; shadowRays=64L
                                 shadowVisible=1L; shadowTruncated=0L; litReflections=$true}
    Assert-SceneGIPathCounts $overlap 69L 64L 65L 4 3840 2160
    # P=8,294,400 and D=4P. At L=64 both independent bounds are
    # 4,246,732,800, even though the sum of two such lobes need not fit.
    $work = [pscustomobject]@{receivers=8294400L; lightEvaluations=66355200L
                              shadowRays=2147483647L; shadowVisible=0L
                              shadowTruncated=0L; litReflections=$true}
    Assert-SceneGIPathCounts $work 4294967295L 4294967294L 2147483647L 4 3840 2160
    Assert-Rejected { Assert-SceneGIPathCounts $work 4294967296L 4294967295L 2147483648L 4 3840 2160 } 'SceneGI UInt32'
    Assert-Rejected { Assert-SceneGIPathCounts $work 4294967295L 4294967296L 2147483647L 4 3840 2160 } 'SceneGI UInt32'
    Assert-Rejected { Assert-SceneGIPathCounts $work 4294967295L 4294967294L 4294967296L 4 3840 2160 } 'SceneGI UInt32'
    foreach ($bad in @(-1L, 1.5, '4294967295', $true, $null)) {
        Assert-Rejected { Assert-SceneGIPathCounts $work $bad 10L 1L 4 3840 2160 } 'SceneGI UInt32'
    }

    # Isolate each rejected physical decomposition (R, S, T-R and T-S).
    $max = 4294967295L
    $over = 4246732801L
    Assert-Rejected { Assert-SceneGIPathCounts $work $max $max $over 4 3840 2160 } 'SceneGI lobe'
    Assert-Rejected { Assert-SceneGIPathCounts $work $max $max 1L 4 3840 2160 } 'SceneGI lobe'
    $work.shadowRays = $over
    Assert-Rejected { Assert-SceneGIPathCounts $work $max $max 2147483647L 4 3840 2160 } 'SceneGI lobe'
    $work.shadowRays = 1L
    Assert-Rejected { Assert-SceneGIPathCounts $work $max $max 2147483647L 4 3840 2160 } 'SceneGI lobe'
    # A wrapped aggregate is below its independently counted component.
    Assert-Rejected { Assert-SceneGIPathCounts $work 100L 99L 101L 4 3840 2160 } 'SceneGI lobe'
    $work.shadowRays = 101L
    Assert-Rejected { Assert-SceneGIPathCounts $work 100L 99L 1L 4 3840 2160 } 'SceneGI lobe'
    $work.shadowRays = 4294967296L
    Assert-Rejected { Assert-SceneGIPathCounts $work 100L 99L 1L 4 3840 2160 } 'SceneGI UInt32'
    $work.shadowRays = 2147483647L
    Assert-Rejected { Assert-SceneGIPathCounts $work $max $max 2147483647L 4 3840 2160 8294399L } 'full-density lit'
    $work | Add-Member -NotePropertyName sampling -NotePropertyValue ([pscustomobject]@{flags=1L})
    Assert-Rejected { Assert-SceneGIPathCounts $work $max $max 2147483647L 4 3840 2160 } 'full-density lit'
}
Test-SceneGIPhysicalLobeCounters

function Test-SceneGISamplingRequests {
    $base = @('--scene-gi','diffuse','--scene-gi-samples','1')
    $cases = @(
        @{mask=''; probes=$false; audit=$false; flags=0; extra=@()}
        @{mask='alpha'; probes=$false; audit=$false; flags=1; extra=@('--scene-gi-mask','alpha')}
        @{mask=''; probes=$true; audit=$false; flags=2; extra=@('--scene-gi-probes')}
        @{mask='alpha'; probes=$true; audit=$false; flags=3; extra=@('--scene-gi-mask','alpha','--scene-gi-probes')}
        @{mask=''; probes=$false; audit=$true; flags=4; extra=@('--scene-gi-mask-audit')}
        @{mask='alpha'; probes=$true; audit=$true; flags=7; extra=@('--scene-gi-mask','alpha','--scene-gi-probes','--scene-gi-mask-audit')}
        @{mask='compare'; probes=$false; audit=$false; flags=13; extra=@('--scene-gi-mask','compare')}
        @{mask='compare'; probes=$true; audit=$false; flags=15; extra=@('--scene-gi-mask','compare','--scene-gi-probes')}
    )
    foreach ($case in $cases) {
        $flags = Resolve-SceneGISampling diffuse 1 realtime $case.mask $case.probes $case.audit $false
        if ($flags -ne $case.flags -or (@(Get-SceneGISamplingArguments $flags) -join '|') -cne ($case.extra -join '|')) {
            throw "Wrong SceneGI request $($case.flags)"
        }
        $launch = [pscustomobject]@{arguments=$base + $case.extra}
        if ($flags) { $launch | Add-Member -NotePropertyName sceneGISamplingFlags -NotePropertyValue ([long]$flags) }
        Assert-SceneGISamplingLaunch $launch $flags
        if ($flags -band 4) {
            Assert-Rejected { Resolve-SceneGISampling diffuse 1 realtime $case.mask $case.probes $case.audit $true } 'screenshot'
            Assert-Rejected { Assert-SceneGISamplingFingerprint @("scene-gi-sampling=$flags") $flags } 'fingerprint'
        } else {
            $timed = Resolve-SceneGISampling diffuse 1 realtime $case.mask $case.probes $case.audit $true
            if ($timed -ne $flags) { throw 'Inconsistent SceneGI timing options.' }
            $tokens = @('scene-gi=diffuse','scene-gi-samples=1')
            if ($flags) { $tokens += "scene-gi-sampling=$flags" }
            Assert-SceneGISamplingFingerprint $tokens $flags
            Assert-Rejected { Assert-SceneGISamplingFingerprint ($tokens + "scene-gi-sampling=$flags") $flags } 'fingerprint'
        }
        $launch.arguments += '--scene-gi-probes'
        Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags } 'sampling options'
    }
    Assert-Rejected { Resolve-SceneGISampling '' 1 realtime alpha $false $false $false } 'Realtime diffuse'
    Assert-Rejected { Resolve-SceneGISampling lit 1 realtime '' $true $false $false } 'Realtime diffuse'
    Assert-Rejected { Resolve-SceneGISampling diffuse 2 realtime alpha $false $false $false } 'Realtime diffuse'
    Assert-Rejected { Resolve-SceneGISampling diffuse 1 cinematic '' $false $true $false } 'Realtime diffuse'
    Assert-Rejected { Resolve-SceneGISampling diffuse 1 realtime compare $true $true $false } 'already includes'
    Assert-Rejected { Assert-SceneGISamplingFingerprint @('scene-gi=diffuse','scene-gi-samples=1') 2 } 'fingerprint'
    Assert-Rejected { Assert-SceneGISamplingFingerprint @('scene-gi-sampling=02') 2 } 'fingerprint'
    $bad = [pscustomobject]@{arguments=$base + @('--scene-gi-mask','compare'); sceneGISamplingFlags=1L}
    Assert-Rejected { Assert-SceneGISamplingLaunch $bad 1 } 'sampling arguments'
    $bad.sceneGISamplingFlags = '1'
    Assert-Rejected { Assert-SceneGISamplingLaunch $bad 1 } 'sampling flags'
    Assert-Rejected { Assert-SceneGISamplingLaunch $bad 0 } 'sampling flags'
    $bad.PSObject.Properties.Remove('sceneGISamplingFlags')
    Assert-Rejected { Assert-SceneGISamplingLaunch $bad 1 } 'sampling flags'
}
Test-SceneGISamplingRequests

function Test-SceneGIScreenRequests {
    $base = @('--showcase-profile','realtime','--pipeline','deferred','--render-path','direct','--quality','high',
              '--scene-gi','diffuse','--scene-gi-samples','1')
    foreach ($mode in 'trace','verify') {
        foreach ($bits in 0..3) {
            $probes = [bool]($bits -band 2)
            $mask = if ($bits -band 1) { 'alpha' } else { '' }
            $flags = Resolve-SceneGISampling diffuse 1 realtime $mask $probes $false $false $mode direct
            $expected = if ($mode -eq 'verify') { 48 + $bits } else { 16 + $bits }
            $extra = @()
            if ($mask) { $extra += @('--scene-gi-mask','alpha') }
            if ($probes) { $extra += '--scene-gi-probes' }
            $extra += @('--scene-gi-screen',$mode)
            if ($flags -ne $expected -or (@(Get-SceneGISamplingArguments $flags) -join '|') -cne ($extra -join '|')) {
                throw "Wrong SceneGI screen request $expected"
            }
            $launch = [pscustomobject]@{arguments=$base + $extra + @('--screenshot','a.ppm'); sceneGISamplingFlags=[long]$flags}
            Assert-SceneGISamplingLaunch $launch $flags
            $launch.arguments += @('--pixel-probe','1','2')
            Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags } 'pixel probes'
            foreach ($option in '--gpu-scene-culling-qualification','--direct-opaque-raster-readback-qualification',
                '--exposure-qualification-probe','--ambient-occlusion-qualification-probe',
                '--hiz-reflection-qualification-probe','--require-hiz-reflection-execution',
                '--toon-outline-qualification-probe','--translucency-qualification-probe',
                '--lifetime-report','--lifetime-warmup-frames','--qualification-performance') {
                $launch.arguments = $base + $extra + @('--screenshot','a.ppm',$option)
                Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags } 'excludes qualification'
            }
            $launch.arguments = $base + $extra + @('--screenshot','a.ppm','--showcase-gpu-pass-report','a.json')
            if ($mode -eq 'verify') {
                Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags } 'screenshot'
                $launch.arguments = $base + $extra
                Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags } 'screenshot'
                Assert-Rejected { Assert-SceneGISamplingFingerprint @("scene-gi-sampling=$flags") $flags } 'fingerprint'
                Assert-Rejected { Resolve-SceneGISampling diffuse 1 realtime $mask $probes $false $true verify direct } 'screenshot'
            } else {
                if ((Resolve-SceneGISampling diffuse 1 realtime $mask $probes $false $true trace direct) -ne $expected) {
                    throw 'Wrong SceneGI screen timing flags.'
                }
                Assert-SceneGISamplingFingerprint @("scene-gi-sampling=$flags") $flags
                foreach ($report in '--benchmark-frame-series','--showcase-gpu-pass-report') {
                    $launch.arguments = $base + $extra + @($report,'a.json')
                    Assert-SceneGISamplingLaunch $launch $flags
                }
            }
            $launch.arguments = $base + $extra + @('--screenshot','a.ppm')
            $launch.arguments[5] = 'gpu-driven'
            Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags } 'screen launch'
        }
    }
    foreach ($invalid in 20,29,32,35,52,63,80) {
        Assert-Rejected { Get-SceneGISamplingArguments $invalid } 'sampling flags'
    }
    foreach ($entry in 'CaptureRealScenes.ps1','MeasureShowcasePerformance.ps1') {
        $file = Join-Path $PSScriptRoot "../../Samples/RenderVerseSamples/Tools/$entry"
        $request = @{RunId='invalid-screen'; SceneGI='diffuse'; SceneGIScreen='trace'; BuildDir='__no_screen_build__'}
        Assert-Rejected { & $file @request -SceneGIMask compare } 'mask audit'
        Assert-Rejected { & $file @request -SceneGIMaskAudit } 'mask audit'
        Assert-Rejected { & $file @request -RenderPath gpu-driven } 'requires Direct'
        Assert-Rejected { & $file @request -ShowcaseProfile cinematic } 'Realtime diffuse'
        Assert-Rejected { & $file @request -SceneGISamples 2 } 'Realtime diffuse'
        if ($entry -eq 'MeasureShowcasePerformance.ps1') {
            $request.SceneGIScreen = 'verify'
            Assert-Rejected { & $file @request } 'screenshot'
            Assert-Rejected { & $file @request -TraceGpuPasses } 'screenshot'
        }
    }
}
Test-SceneGIScreenRequests

function Test-SceneGIScreenCounters {
    $fixture = @{
        sceneGIRequest='diffuse'; sceneGISamples=1; sceneGISamplingFlags=19; diffuseGITransmissionSegments=0
        sceneGI=@{receivers=16; materials=4; litReflections=$false; lightEvaluations=8
            shadowRays=2; shadowVisible=1; shadowTruncated=0
            sampling=@{version=1; flags=19; samples=1; segmentLimit=64; tracedReceivers=10; sharedReceivers=6
                maskCandidates=0; fastMaskCandidates=0; ignoredMaskCandidates=0
                screen=@{attempted=10; proposed=6; reused=6; hardwareFirst=4; matched=0; differentMaterial=0
                    differentPosition=0; differentNormal=0; differentTransport=0; eligibleSlots=3; sceneBlocked=0}}}
    } | ConvertTo-Json -Depth 6
    function Assert-ScreenRow($Row, $Rays, $Hits) {
        $traced = Get-SceneGITracedReceivers $Row $Row.sceneGISamplingFlags 2560 1440
        $segments = Get-SceneGITransmissionSegments $Row $Row.sceneGISamplingFlags
        Assert-SceneGIPathCounts $Row.sceneGI $Rays $Hits 0 1 2560 1440 $traced $segments
    }
    # Four hardware path rays and six reused hits leave two physical shadow rays.
    $row = ConvertFrom-Json $fixture
    Assert-ScreenRow $row 6 3
    Assert-Rejected { Assert-ScreenRow $row 5 3 } 'Inconsistent SceneGI'
    Assert-Rejected { Assert-ScreenRow $row 6 2 } 'Inconsistent SceneGI'
    Assert-Rejected { Assert-ScreenRow $row 637 635 } 'Inconsistent SceneGI'
    $row.diffuseGITransmissionSegments = 1L
    Assert-ScreenRow $row 6 3
    $row.diffuseGITransmissionSegments = 2L
    Assert-Rejected { Assert-ScreenRow $row 6 3 } 'Inconsistent SceneGI'
    $row.diffuseGITransmissionSegments = 0L
    $row.sceneGI.lightEvaluations = 1L
    Assert-Rejected { Assert-ScreenRow $row 6 3 } 'Inconsistent SceneGI'
    $row.diffuseGITransmissionSegments = 1L
    Assert-ScreenRow $row 6 3
    $row = ConvertFrom-Json $fixture
    $window = [pscustomobject]@{transmissionSegments=1L}
    if ((Get-SceneGITransmissionSegments $window 51 -Window) -ne 1L) { throw 'Wrong window transmission count.' }
    Assert-Rejected { Get-SceneGITransmissionSegments $window 3 -Window } 'transmission segments'
    Assert-Rejected { Get-SceneGITransmissionSegments $row 3 } 'transmission segments'
    foreach ($value in $null,$false,0.0,'1',-1L,4294967296L) {
        $window.transmissionSegments = $value
        Assert-Rejected { Get-SceneGITransmissionSegments $window 19 -Window } 'transmission segments'
    }
    Assert-Rejected { Get-SceneGITransmissionSegments $window 19 } 'transmission segments'
    Assert-Rejected { Get-SceneGITransmissionSegments $row 19 -Window } 'transmission segments'
    foreach ($change in @(@{attempted=16L}, @{proposed=11L}, @{reused=5L}, @{hardwareFirst=5L},
                           @{matched=1L}, @{differentTransport=4294967296L}, @{differentPosition=-1L},
                           @{matched=$false}, @{reused='6'}, @{reused=6.0}, @{eligibleSlots=0L},
                           @{eligibleSlots=5L}, @{sceneBlocked=1L}, @{sceneBlocked=2L})) {
        $bad = ConvertFrom-Json $fixture
        foreach ($key in $change.Keys) { $bad.sceneGI.sampling.screen.$key = $change[$key] }
        Assert-Rejected { Assert-ScreenRow $bad 6 3 } 'SceneGI'
    }
    $bad = ConvertFrom-Json $fixture
    $bad.sceneGISamplingFlags = $bad.sceneGI.sampling.flags = 3L
    $bad.PSObject.Properties.Remove('diffuseGITransmissionSegments')
    Assert-Rejected { Assert-ScreenRow $bad 12 9 } 'sampling schema'
    $bad = ConvertFrom-Json $fixture
    $bad.sceneGI.sampling.screen | Add-Member -NotePropertyName extra -NotePropertyValue 0L
    Assert-Rejected { Assert-ScreenRow $bad 6 3 } 'sampling schema'
    $bad.sceneGI.sampling.screen = $null
    Assert-Rejected { Assert-ScreenRow $bad 6 3 } 'sampling schema'
    $bad.sceneGI.sampling.PSObject.Properties.Remove('screen')
    Assert-Rejected { Assert-ScreenRow $bad 6 3 } 'sampling schema'

    $q = $row.sceneGI.sampling.screen
    $q.reused = $q.proposed = 10L
    $q.hardwareFirst = 0L
    $row.sceneGI.shadowRays = $row.sceneGI.shadowVisible = 0L
    Assert-ScreenRow $row 0 0
    $row.diffuseGITransmissionSegments = 1L
    Assert-Rejected { Assert-ScreenRow $row 0 0 } 'Inconsistent SceneGI'
    $row.diffuseGITransmissionSegments = 0L
    $row.sceneGI.shadowRays = 1L
    Assert-Rejected { Assert-ScreenRow $row 1 0 } 'Inconsistent SceneGI'
    $q.proposed = $q.reused = $q.eligibleSlots = 0L
    $q.sceneBlocked = 1L
    $q.hardwareFirst = 10L
    Assert-ScreenRow $row 11 9

    $row = ConvertFrom-Json $fixture
    $row.sceneGISamplingFlags = $row.sceneGI.sampling.flags = 51L
    $q = $row.sceneGI.sampling.screen
    Assert-Rejected { Assert-ScreenRow $row 12 9 } 'screen evidence'
    $q.reused = 0L
    $q.hardwareFirst = 10L
    $q.matched = 2L
    $q.differentMaterial = $q.differentPosition = $q.differentNormal = $q.differentTransport = 1L
    Assert-ScreenRow $row 12 9
    $q.differentNormal = 0L
    Assert-Rejected { Assert-ScreenRow $row 12 9 } 'screen evidence'
    $q.differentNormal = 1L
    $row.sceneGI.lightEvaluations = 1L
    $row.sceneGI.shadowRays = 1L
    $row.sceneGI.shadowVisible = 0L
    # One shadow hit leaves only one hardware hit for two verified matches.
    Assert-Rejected { Assert-ScreenRow $row 12 2 } 'Inconsistent SceneGI'
    # Five confirmed first hits and one transmissive shadow hit consume six
    # physical hits. The same hit belongs to both shadow and transmission.
    $row.sceneGI.shadowRays = 2L
    $row.sceneGI.shadowVisible = 1L
    $row.diffuseGITransmissionSegments = 1L
    Assert-ScreenRow $row 12 6
    $row.sceneGI.shadowVisible = 0L
    Assert-Rejected { Assert-ScreenRow $row 12 6 } 'Inconsistent SceneGI'
    $row.sceneGI.shadowVisible = 1L
    $row.diffuseGITransmissionSegments = 2L
    Assert-Rejected { Assert-ScreenRow $row 12 6 } 'Inconsistent SceneGI'
}
Test-SceneGIScreenCounters

function Test-SceneGIGatherRequests {
    $base = @('--showcase-profile','realtime','--pipeline','deferred','--render-path','direct','--quality','high',
              '--scene-gi','diffuse','--scene-gi-samples','1')
    foreach ($mask in '','alpha') {
        $flags = if ($mask) { 65 } else { 64 }
        $extra = if ($mask) { @('--scene-gi-mask','alpha','--scene-gi-gather') } else { '--scene-gi-gather' }
        foreach ($timing in $true,$false) {
            $resolved = Resolve-SceneGISampling diffuse 1 realtime $mask $false $false $timing '' direct $true
            if ($resolved -ne $flags -or (@(Get-SceneGISamplingArguments $flags) -join '|') -cne ($extra -join '|')) {
                throw "Wrong SceneGI gather request $flags"
            }
        }
        Assert-SceneGISamplingFingerprint @("scene-gi-sampling=$flags") $flags
        $launch = [pscustomobject]@{arguments=$base + $extra; sceneGISamplingFlags=[long]$flags}
        Assert-SceneGISamplingLaunch $launch $flags
        foreach ($report in '--screenshot','--benchmark-frame-series','--showcase-gpu-pass-report') {
            $launch.arguments = $base + $extra + @($report,'output')
            Assert-SceneGISamplingLaunch $launch $flags
        }
        foreach ($bad in '--pixel-probe','--exposure-qualification-probe','--lifetime-report','--scene-gi-probes',
                          '--scene-gi-gather','--scene-gi-screen','--scene-gi-mask-audit','enabled') {
            $launch.arguments = $base + $extra + $bad
            Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags } 'SceneGI'
        }
    }
    foreach ($invalid in 66,68,77,80,112,128) {
        Assert-Rejected { Get-SceneGISamplingArguments $invalid } 'sampling flags'
        Assert-Rejected { Assert-SceneGISamplingFingerprint @("scene-gi-sampling=$invalid") $invalid } 'fingerprint'
    }
    foreach ($entry in 'CaptureRealScenes.ps1','MeasureShowcasePerformance.ps1') {
        $file = Join-Path $PSScriptRoot "../../Samples/RenderVerseSamples/Tools/$entry"
        $request = @{RunId='invalid-gather'; SceneGI='diffuse'; SceneGIGather=$true; BuildDir='__no_gather_build__'}
        Assert-Rejected { & $file @request -SceneGIProbes } 'gather requires'
        Assert-Rejected { & $file @request -SceneGIScreen trace } 'gather requires'
        Assert-Rejected { & $file @request -SceneGIScreen verify } 'gather requires'
        Assert-Rejected { & $file @request -SceneGIMask compare } 'gather requires'
        Assert-Rejected { & $file @request -SceneGIMaskAudit } 'gather requires'
        Assert-Rejected { & $file @request -RenderPath gpu-driven } 'gather requires'
        Assert-Rejected { & $file @request -ShowcaseProfile cinematic } 'Realtime diffuse'
        Assert-Rejected { & $file @request -SceneGISamples 2 } 'Realtime diffuse'
    }
}
Test-SceneGIGatherRequests

function Test-SceneGISurfaceRequests {
    $base = @('--showcase-profile','realtime','--pipeline','deferred','--render-path','direct','--quality','high',
              '--scene-gi','diffuse','--scene-gi-samples','1')
    foreach ($mode in 'source','fill','verify','reuse') {
        foreach ($mask in '','alpha') {
            $flags = if ($mask) { 193 } else { 192 }
            $extra = @()
            if ($mask) { $extra += @('--scene-gi-mask','alpha') }
            $extra += @('--scene-gi-gather','--scene-gi-surface',$mode)
            $argsList = $base + $extra
            $launch = [pscustomobject]@{sceneGISamplingFlags=[long]$flags; sceneGISurfaceMode=$mode; arguments=@()}
            $request = @{Mode='diffuse'; Samples='1'; Tier='realtime'; Mask=$mask; Gather=$true
                         SurfaceMode=$mode; Path='direct'}
            if ((Resolve-SceneGISampling @request -Timing $false) -ne $flags -or
                (Resolve-SceneGISampling @request -Timing $true -Profiled $true) -ne $flags -or
                (@(Get-SceneGISamplingArguments $flags $mode) -join '|') -cne ($extra -join '|')) {
                throw "Wrong SceneGI surface request $mode"
            }
            foreach ($output in '--screenshot','--showcase-gpu-pass-report') {
                $launch.arguments = $argsList + @($output,'result')
                Assert-SceneGISamplingLaunch $launch $flags $mode
            }
            $tokens = @("scene-gi-sampling=$flags","scene-gi-surface=$mode")
            $launch.arguments = $argsList + @('--benchmark-frame-series','output')
            if ($mode -ceq 'verify') {
                Assert-Rejected { Resolve-SceneGISampling @request -Timing $true } 'verification requires'
                Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags $mode } 'verification requires'
                Assert-Rejected { Assert-SceneGISamplingFingerprint $tokens $flags $mode } 'fingerprint'
                $launch.arguments = $argsList + @('--screenshot','result','--showcase-gpu-pass-report','profile')
                Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags $mode } 'verification requires'
                $launch.arguments = $argsList + @('--screenshot','result','--startup-report','startup')
                Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags $mode } 'verification requires'
            } else {
                if ((Resolve-SceneGISampling @request -Timing $true) -ne $flags) { throw 'Wrong surface timing flags' }
                Assert-SceneGISamplingLaunch $launch $flags $mode
                Assert-SceneGISamplingFingerprint $tokens $flags $mode
                Assert-Rejected { Assert-SceneGISamplingFingerprint @($tokens[0]) $flags $mode } 'fingerprint'
                Assert-Rejected { Assert-SceneGISamplingFingerprint @($tokens[1],$tokens[0]) $flags $mode } 'fingerprint'
                Assert-Rejected { Assert-SceneGISamplingFingerprint ($tokens + $tokens[1]) $flags $mode } 'fingerprint'
            }
            $launch.arguments = $argsList + @('--screenshot','result','--scene-gi-surface',$mode)
            Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags $mode } 'sampling options'
            $launch.sceneGISurfaceMode = $null
            Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags $mode } 'surface mode'
        }
    }
    Assert-Rejected { Get-SceneGISamplingArguments 192 } 'surface mode'
    Assert-Rejected { Get-SceneGISamplingArguments 65 reuse } 'surface mode'
    Assert-Rejected { Get-SceneGISamplingArguments 193 invalid } 'surface mode'
    Assert-Rejected { Get-SceneGISamplingArguments 195 source } 'sampling flags'
    Assert-Rejected { Assert-SceneGISamplingFingerprint @('scene-gi-sampling=64','scene-gi-surface=fill') 64 } 'fingerprint'
    foreach ($entry in 'CaptureRealScenes.ps1','MeasureShowcasePerformance.ps1') {
        $file = Join-Path $PSScriptRoot "../../Samples/RenderVerseSamples/Tools/$entry"
        $request = @{RunId='invalid-surface'; SceneGI='diffuse'; SceneGISurface='reuse'; BuildDir='__no_surface_build__'}
        Assert-Rejected { & $file @request } 'requires SceneGIGather'
        Assert-Rejected { & $file @request -SceneGIGather -SceneGIScreen trace } 'gather requires'
        Assert-Rejected { & $file @request -SceneGIGather -SceneGIMaskAudit } 'gather requires'
        Assert-Rejected { & $file @request -SceneGIGather -SceneGIProbes } 'gather requires'
        if ($entry -eq 'MeasureShowcasePerformance.ps1') {
            $request.SceneGISurface = 'verify'
            Assert-Rejected { & $file @request -SceneGIGather } 'verification requires'
        }
    }
}
Test-SceneGISurfaceRequests

function Test-SceneGIRadianceRequests {
    $base = @('--showcase-profile','realtime','--pipeline','deferred','--render-path','direct','--quality','high',
              '--width','2560','--height','1440','--scene-gi','diffuse','--scene-gi-samples','1')
    foreach ($mode in 'source','fill','verify','reuse') {
        foreach ($mask in '','alpha') {
            $flags = if ($mask) { 321 } else { 320 }
            $extra = @()
            if ($mask) { $extra += @('--scene-gi-mask','alpha') }
            $extra += @('--scene-gi-gather','--scene-gi-radiance',$mode)
            $request = @{Mode='diffuse'; Samples='1'; Tier='realtime'; Mask=$mask; Gather=$true
                         RadianceMode=$mode; Path='direct'}
            if ((Resolve-SceneGISampling @request -Timing $false) -ne $flags -or
                (Resolve-SceneGISampling @request -Timing $true -Profiled $true) -ne $flags -or
                (@(Get-SceneGISamplingArguments $flags '' $mode) -join '|') -cne ($extra -join '|')) {
                throw "Wrong SceneGI radiance request $mode"
            }
            $launch = [pscustomobject]@{sceneGISamplingFlags=[long]$flags; sceneGIRadianceMode=$mode; arguments=@()}
            $profile = [pscustomobject]@{sceneGI='diffuse'; sceneGISamplingFlags=[long]$flags; sceneGIRadianceMode=$mode}
            Assert-SceneGISamplingField $profile $flags '' $mode
            $profile.sceneGIRadianceMode = if ($mode -ceq 'source') { 'fill' } else { 'source' }
            Assert-Rejected { Assert-SceneGISamplingField $profile $flags '' $mode } 'radiance mode'
            $profile.sceneGIRadianceMode = $mode
            $profile.sceneGISamplingFlags = [long]($flags -band 255)
            Assert-Rejected { Assert-SceneGISamplingField $profile $flags '' $mode } 'sampling flags'
            foreach ($output in '--screenshot','--showcase-gpu-pass-report') {
                $launch.arguments = $base + $extra + @($output,'result')
                Assert-SceneGISamplingLaunch $launch $flags '' $mode
                $launch.arguments[9] = '1280'
                Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags '' $mode } 'launch option'
            }
            $tokens = @("scene-gi-sampling=$flags","scene-gi-radiance=$mode")
            $launch.arguments = $base + $extra + @('--benchmark-frame-series','output')
            if ($mode -ceq 'verify') {
                Assert-Rejected { Resolve-SceneGISampling @request -Timing $true } 'verification requires'
                Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags '' $mode } 'verification requires'
                Assert-Rejected { Assert-SceneGISamplingFingerprint $tokens $flags '' $mode } 'fingerprint'
                $launch.arguments = $base + $extra + @('--screenshot','out','--startup-report','timing')
                Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags '' $mode } 'verification requires'
            } else {
                if ((Resolve-SceneGISampling @request -Timing $true) -ne $flags) { throw 'Wrong radiance timing flags' }
                Assert-SceneGISamplingLaunch $launch $flags '' $mode
                Assert-SceneGISamplingFingerprint $tokens $flags '' $mode
                Assert-Rejected { Assert-SceneGISamplingFingerprint @($tokens[1],$tokens[0]) $flags '' $mode } 'fingerprint'
                Assert-Rejected { Assert-SceneGISamplingFingerprint ($tokens + 'scene-gi-surface=fill') $flags '' $mode } 'fingerprint'
            }
            $launch.arguments = $base + $extra + @('--screenshot','out','--scene-gi-surface','reuse')
            Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags '' $mode } 'sampling options'
            $launch.sceneGISamplingFlags = [long]($flags -band 255)
            Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags '' $mode } 'sampling flags'
            $launch.sceneGIRadianceMode = $null
            Assert-Rejected { Assert-SceneGICacheModes $flags '' $mode $launch } 'radiance mode'
        }
    }
    Assert-Rejected { Get-SceneGISamplingArguments 320 } 'radiance mode'
    Assert-Rejected { Get-SceneGISamplingArguments 321 fill reuse } 'surface mode'
    Assert-Rejected { Get-SceneGISamplingArguments 65 '' fill } 'radiance mode'
    Assert-Rejected { Get-SceneGISamplingArguments 193 fill reuse } 'radiance mode'
    foreach ($invalid in 256,257,322,324,336,448,449) {
        Assert-Rejected { Get-SceneGISamplingArguments $invalid '' reuse } 'sampling flags'
    }
    foreach ($entry in 'CaptureRealScenes.ps1','MeasureShowcasePerformance.ps1') {
        $file = Join-Path $PSScriptRoot "../../Samples/RenderVerseSamples/Tools/$entry"
        $request = @{RunId='invalid-radiance'; SceneGI='diffuse'; SceneGIRadiance='reuse'; BuildDir='__no_radiance_build__'}
        Assert-Rejected { & $file @request } 'requires SceneGIGather'
        Assert-Rejected { & $file @request -SceneGIGather -SceneGISurface fill } 'without surface'
        Assert-Rejected { & $file @request -SceneGIGather -SceneGIScreen trace } 'gather requires'
        Assert-Rejected { & $file @request -SceneGIGather -SceneGIMask compare } 'gather requires'
        Assert-Rejected { & $file @request -SceneGIGather -SceneGIMaskAudit } 'gather requires'
        Assert-Rejected { & $file @request -SceneGIGather -SceneGIProbes } 'gather requires'
        if ($entry -eq 'MeasureShowcasePerformance.ps1') {
            $request.SceneGIRadiance = 'verify'
            Assert-Rejected { & $file @request -SceneGIGather } 'verification requires'
        } else {
            Assert-Rejected { & $file @request -SceneGIGather -Height 720 } '2560x1440'
        }
    }
}
Test-SceneGIRadianceRequests

function Test-SceneGIAdaptiveRequests {
    $base = @('--showcase-profile','realtime','--pipeline','deferred','--render-path','direct','--quality','high',
              '--width','2560','--height','1440','--scene-gi','diffuse','--scene-gi-samples','1')
    foreach ($mode in 'observe','reuse') {
        foreach ($mask in '','alpha') {
            $flags = if ($mask) { 577 } else { 576 }
            $extra = @()
            if ($mask) { $extra += @('--scene-gi-mask','alpha') }
            $extra += @('--scene-gi-gather','--scene-gi-adaptive',$mode)
            $request = @{Mode='diffuse'; Samples='1'; Tier='realtime'; Mask=$mask; Gather=$true
                         AdaptiveMode=$mode; Path='direct'}
            if ((Resolve-SceneGISampling @request -Timing $false) -ne $flags -or
                (Resolve-SceneGISampling @request -Timing $true -Profiled $true) -ne $flags -or
                (@(Get-SceneGISamplingArguments $flags -AdaptiveMode $mode) -join '|') -cne ($extra -join '|')) {
                throw "Wrong SceneGI adaptive request $mode"
            }
            $launch = [pscustomobject]@{sceneGISamplingFlags=[long]$flags; sceneGIAdaptiveMode=$mode; arguments=@()}
            foreach ($output in '--screenshot','--showcase-gpu-pass-report') {
                $launch.arguments = $base + $extra + @($output,'result')
                Assert-SceneGISamplingLaunch $launch $flags -AdaptiveMode $mode
                $launch.arguments[9] = '1920'
                Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags -AdaptiveMode $mode } 'launch option'
            }
            $launch.arguments = $base + $extra + @('--benchmark-frame-series','output')
            $tokens = @("scene-gi-sampling=$flags","scene-gi-adaptive=$mode")
            if ($mode -ceq 'observe') {
                Assert-Rejected { Resolve-SceneGISampling @request -Timing $true } 'observation requires'
                Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags -AdaptiveMode $mode } 'observation requires'
                Assert-Rejected { Assert-SceneGISamplingFingerprint $tokens $flags -AdaptiveMode $mode } 'fingerprint'
                $launch.arguments = $base + $extra + @('--screenshot','out','--startup-report','timing')
                Assert-Rejected { Assert-SceneGISamplingLaunch $launch $flags -AdaptiveMode $mode } 'observation requires'
            } else {
                if ((Resolve-SceneGISampling @request -Timing $true) -ne $flags) { throw 'Wrong adaptive timing flags' }
                Assert-SceneGISamplingLaunch $launch $flags -AdaptiveMode $mode
                Assert-SceneGISamplingFingerprint $tokens $flags -AdaptiveMode $mode
                Assert-Rejected { Assert-SceneGISamplingFingerprint @($tokens[1],$tokens[0]) $flags -AdaptiveMode $mode } 'fingerprint'
                Assert-Rejected { Assert-SceneGISamplingFingerprint ($tokens + 'scene-gi-surface=fill') $flags -AdaptiveMode $mode } 'fingerprint'
            }
            $launch.sceneGISamplingFlags = [long]($flags -band 255)
            Assert-Rejected { Assert-SceneGISamplingField $launch $flags -AdaptiveMode $mode } 'sampling flags'
            $launch.sceneGISamplingFlags = [long]$flags
            $launch.sceneGIAdaptiveMode = if ($mode -ceq 'observe') { 'reuse' } else { 'observe' }
            Assert-Rejected { Assert-SceneGISamplingField $launch $flags -AdaptiveMode $mode } 'adaptive mode'
        }
    }
    Assert-Rejected { Get-SceneGISamplingArguments 576 } 'adaptive mode'
    Assert-Rejected { Get-SceneGISamplingArguments 577 -AdaptiveMode verify } 'adaptive mode'
    Assert-Rejected { Get-SceneGISamplingArguments 65 -AdaptiveMode reuse } 'adaptive mode'
    foreach ($invalid in 512,513,578,580,592,704,832) {
        Assert-Rejected { Get-SceneGISamplingArguments $invalid -AdaptiveMode reuse } 'sampling flags'
    }
    foreach ($entry in 'CaptureRealScenes.ps1','MeasureShowcasePerformance.ps1') {
        $file = Join-Path $PSScriptRoot "../../Samples/RenderVerseSamples/Tools/$entry"
        $request = @{RunId='invalid-adaptive'; SceneGI='diffuse'; SceneGIAdaptive='reuse'; BuildDir='__no_adaptive_build__'}
        Assert-Rejected { & $file @request } 'requires SceneGIGather'
        Assert-Rejected { & $file @request -SceneGIGather -SceneGISurface reuse } 'without surface'
        Assert-Rejected { & $file @request -SceneGIGather -SceneGIRadiance reuse } 'without surface'
        Assert-Rejected { & $file @request -SceneGIGather -SceneGIScreen trace } 'gather requires'
        Assert-Rejected { & $file @request -SceneGIGather -SceneGIMask compare } 'gather requires'
        Assert-Rejected { & $file @request -SceneGIGather -SceneGIMaskAudit } 'gather requires'
        Assert-Rejected { & $file @request -SceneGIGather -SceneGIProbes } 'gather requires'
        if ($entry -eq 'MeasureShowcasePerformance.ps1') {
            $request.SceneGIAdaptive = 'observe'
            Assert-Rejected { & $file @request -SceneGIGather } 'observation requires'
        } else {
            Assert-Rejected { & $file @request -SceneGIGather -Height 720 } '2560x1440'
        }
    }
}
Test-SceneGIAdaptiveRequests

function Test-SceneGIAdaptiveCounters {
    # F = 40, P = 32. Eight saved directions leave 40 physical incident
    # directions, 34 traced receivers and 106 shared receivers.
    $fixture = @{
        sceneGIRequest='diffuse'; sceneGISamples=1; sceneGISamplingFlags=577; sceneGIAdaptiveMode='reuse'
        diffuseGITransmissionSegments=3
        sceneGI=@{receivers=140; litReflections=$false; lightEvaluations=20; shadowRays=6; shadowVisible=2
            lightContentKey=10; shadowTruncated=0
            sampling=@{version=5; flags=577; samples=1; segmentLimit=64; tracedReceivers=34; sharedReceivers=106
                maskCandidates=0; fastMaskCandidates=0; ignoredMaskCandidates=0
                gather=@{width=2560; height=1440; dispatchWidth=1280; dispatchHeight=180; activeProbes=2
                    probeDirections=8; fallbackReceivers=40; plannedFallback=40; gatheredReceivers=100; resolvedFallback=40
                    probeRays=8; fallbackRays=38; plannedProbes=2; plannedReceivers=140; invalidPlans=0}
                adaptive=@{mode='reuse'; sourceFrame=99; fullQuads=10; surfaceRejected=1; materialRejected=1
                    motionRejected=1; historyRejected=1; plannedQuads=6; plannedMasked=2; testedQuads=6
                    contactRejected=1; varianceRejected=1; safeQuads=4; safeMasked=1; sharedQuads=4
                    physicalFallback=32; failures=0}}}
    } | ConvertTo-Json -Depth 6
    function Assert-AdaptiveRow($Row, $Mode='reuse', $Frame=100L, $Hits=41L) {
        $traced = Get-SceneGITracedReceivers $Row $Row.sceneGISamplingFlags 2560 1440 -Frame $Frame -AdaptiveMode $Mode
        $segments = Get-SceneGITransmissionSegments $Row $Row.sceneGISamplingFlags
        $g = $Row.sceneGI.sampling.gather
        Assert-SceneGIPathCounts $Row.sceneGI ($g.probeRays + $g.fallbackRays) $Hits 0 1 2560 1440 $traced $segments
    }
    $row = ConvertFrom-Json $fixture
    Assert-AdaptiveRow $row
    $s = $row.sceneGI.sampling
    $a = $s.adaptive
    $post = @{historySampled=$true; historyResetReasons=0L; sourceSceneRevision=7L}
    $gi = @{historySampled=$true}
    $prior = @{frameSequence=99L; sourceSceneRevision=7L; sceneGI=@{lightContentKey=10L}; diffuseGI=@{historyCommitted=$true}}
    Assert-SceneGIAdaptiveHistory $row.sceneGI $gi $post $prior
    $prior.sourceSceneRevision = 6L
    Assert-Rejected { Assert-SceneGIAdaptiveHistory $row.sceneGI $gi $post $prior } 'history'
    $prior.sourceSceneRevision = 7L
    $prior.sceneGI.lightContentKey = 9L
    Assert-Rejected { Assert-SceneGIAdaptiveHistory $row.sceneGI $gi $post $prior } 'history'
    $gi.historySampled = $false
    Assert-Rejected { Assert-SceneGIAdaptiveHistory $row.sceneGI $gi $post } 'history'
    $gi.historySampled = $true
    $post.historyResetReasons = 1L
    Assert-Rejected { Assert-SceneGIAdaptiveHistory $row.sceneGI $gi $post } 'history'
    $row.sceneGISamplingFlags = $s.flags = 576L
    Assert-AdaptiveRow $row
    $s.version = 2L
    Assert-Rejected { Assert-AdaptiveRow $row } 'sampling evidence'
    $s.version = 5L
    $a.sourceFrame = [bigint]'18446744073709551614'
    Assert-AdaptiveRow $row reuse ([bigint]'18446744073709551615')
    $a.sourceFrame = 99L
    foreach ($change in @(@{sourceFrame=98L}, @{sourceFrame=100L}, @{sourceFrame=0L}, @{sourceFrame=99.0},
            @{sourceFrame='99'}, @{mode='observe'}, @{surfaceRejected=4294967295L;materialRejected=3L},
            @{fullQuads=11L;historyRejected=2L}, @{motionRejected=2L}, @{historyRejected=-1L},
            @{plannedMasked=7L}, @{testedQuads=5L}, @{contactRejected=2L}, @{varianceRejected=2L},
            @{safeQuads=5L}, @{safeMasked=3L}, @{plannedMasked=5L}, @{sharedQuads=3L},
            @{physicalFallback=40L}, @{failures=1L}, @{failures=$false})) {
        $bad = ConvertFrom-Json $fixture
        foreach ($key in $change.Keys) { $bad.sceneGI.sampling.adaptive.$key = $change[$key] }
        Assert-Rejected { Assert-AdaptiveRow $bad } 'SceneGI'
    }
    $s.gather.fallbackRays = 31L
    Assert-Rejected { Assert-AdaptiveRow $row } 'gather evidence'
    $s.gather.fallbackRays = 37L
    Assert-Rejected { Assert-AdaptiveRow $row } 'path, light'
    $s.gather.fallbackRays = 2054L
    Assert-AdaptiveRow $row -Hits 2060L
    $s.gather.fallbackRays = 2055L
    Assert-Rejected { Assert-AdaptiveRow $row -Hits 2061L } 'gather ray totals'
    $s.gather.fallbackRays = 46L
    $s.tracedReceivers = 42L
    $s.sharedReceivers = 98L
    Assert-Rejected { Assert-AdaptiveRow $row } 'gather evidence'
    $a.mode = $row.sceneGIAdaptiveMode = 'observe'
    Assert-Rejected { Assert-AdaptiveRow $row observe } 'adaptive evidence'
    $a.sharedQuads = 0L
    $a.physicalFallback = 40L
    Assert-AdaptiveRow $row observe
    $a.sourceFrame = $a.plannedQuads = $a.plannedMasked = $a.testedQuads = 0L
    $a.contactRejected = $a.varianceRejected = $a.safeQuads = $a.safeMasked = 0L
    $a.historyRejected = 7L
    Assert-AdaptiveRow $row observe
    Assert-SceneGIAdaptiveHistory $row.sceneGI $gi $post $prior
    $a.PSObject.Properties.Remove('fullQuads')
    Assert-Rejected { Assert-AdaptiveRow $row observe } 'sampling schema'
    $s.PSObject.Properties.Remove('adaptive')
    Assert-Rejected { Assert-AdaptiveRow $row observe } 'sampling schema'
    $row.sceneGISamplingFlags = $s.flags = 64L
    $s.version = 2L
    Assert-Rejected { Assert-AdaptiveRow $row '' } 'adaptive mode'
}
Test-SceneGIAdaptiveCounters

function Test-SceneGIAdaptiveLog {
    $row = @{frameSequence=1590L; requestId=1L; tick=898L
             sceneGI=@{sampling=@{adaptive=@{mode='observe';sourceFrame=1589L}}}}
    $prefix = '[10:29:29] [RENDER] [info] RVX_GI_ADAPTIVE_'
    $payload = '0a' * 2048
    $digest = 'a' * 64
    $tile = $prefix + 'TILES frame=1590 request=1 first='
    $result = $prefix + "RESULT frame=1590 request=1 tick=897 seed=3119053328 mode=observe previous=1589 raw=$digest plan=$digest map=$digest"
    function Assert-Stream([string]$Text) {
        $reader = [IO.StringReader]::new($Text)
        try { Assert-SceneGIAdaptiveStream $reader @($row) 2713L observe }
        finally { $reader.Dispose() }
    }
    $first = $tile + "0 data=$payload"
    foreach ($invalid in $result, $first, ($tile + "64 data=$payload"), ($first + "A"),
             $first.Replace('[RENDER]','[CORE]'), $first.Replace('request=1','request=2'),
             $first.Replace('frame=1590','frame=1589'), '[RENDER] [error] rejected', 'RVX_GI_SURFACE_RESULT') {
        Assert-Rejected { Assert-Stream $invalid } 'adaptive'
    }
    $log = [Text.StringBuilder]::new()
    for ($i=0; $i -lt 57600; $i+=64) {
        [void]$log.Append($tile).Append($i).Append(' data=').AppendLine($payload)
    }
    $blocks = $log.ToString()
    Assert-Stream ($blocks + $result)
    Assert-Rejected { Assert-Stream ($blocks + $result.Replace('tick=897','tick=898')) } 'result identity'
    Assert-Rejected { Assert-Stream ($blocks + $result + [Environment]::NewLine + $first) } 'Extra SceneGI'
}
Test-SceneGIAdaptiveLog

function Test-SceneGIRadianceCounters {
    $fixture = @{
        sceneGIRequest='diffuse'; sceneGISamples=1; sceneGISamplingFlags=321; sceneGIRadianceMode='reuse'
        diffuseGITransmissionSegments=2
        sceneGI=@{receivers=100; litReflections=$false; lightEvaluations=6; shadowRays=3; shadowVisible=2; shadowTruncated=0
            sampling=@{version=4; flags=321; samples=1; segmentLimit=64; tracedReceivers=4; sharedReceivers=96
                maskCandidates=0; fastMaskCandidates=0; ignoredMaskCandidates=0
                gather=@{width=2560; height=1440; dispatchWidth=1280; dispatchHeight=180; activeProbes=2
                    probeDirections=8; fallbackReceivers=2; plannedFallback=2; gatheredReceivers=98; resolvedFallback=2
                    probeRays=14; fallbackRays=3; plannedProbes=2; plannedReceivers=100; invalidPlans=0}
                radianceCache=@{mode='reuse'; generation=7; sourceFrame=92; capacity=131072; stride=32; eligible=6
                    queries=6; hits=3; written=1; collisions=1; rejected=1; overflow=1; reused=2; refreshed=1
                    verified=1; highResiduals=1; tailSegments=4; keyMisses=1; underfilled=1; poisoned=1; failures=0}}}
    } | ConvertTo-Json -Depth 6
    function Assert-RadianceRow($Row, $Mode='reuse', $Frame=100L) {
        $traced = Get-SceneGITracedReceivers $Row $Row.sceneGISamplingFlags 2560 1440 '' $Frame $Mode
        $segments = Get-SceneGITransmissionSegments $Row $Row.sceneGISamplingFlags
        $g = $Row.sceneGI.sampling.gather
        Assert-SceneGIPathCounts $Row.sceneGI ($g.probeRays + $g.fallbackRays) 10 0 1 2560 1440 $traced $segments
    }
    $row = ConvertFrom-Json $fixture
    Assert-RadianceRow $row
    $s = $row.sceneGI.sampling
    $cache = $s.radianceCache
    Assert-SceneGIRadianceSource $cache @{generation=7L;written=5L;overflow=1L}
    Assert-Rejected { Assert-SceneGIRadianceSource $cache @{generation=8L;written=5L;overflow=1L} } 'source generation'
    Assert-Rejected { Assert-SceneGIRadianceSource $cache @{generation=7L;written=4L;overflow=1L} } 'contribution count'
    Assert-Rejected { Assert-SceneGIRadianceSource $cache @{generation=7L;written=5L;overflow=0L} } 'overflow'
    $query = @{generation=7L;hits=3L;underfilled=0L;poisoned=0L}
    Assert-SceneGIRadianceSource $query @{generation=7L;written=4L;overflow=0L}
    Assert-Rejected { Assert-SceneGIRadianceSource $query @{generation=7L;written=3L;overflow=0L} } 'contribution count'
    $query.hits = 0L
    $query.underfilled = 2L
    Assert-SceneGIRadianceSource $query @{generation=7L;written=1L;overflow=0L}
    Assert-Rejected { Assert-SceneGIRadianceSource $query @{generation=7L;written=0L;overflow=0L} } 'contribution count'
    $query.underfilled = 0L
    $query.poisoned = 2L
    Assert-SceneGIRadianceSource $query @{generation=7L;written=0L;overflow=1L}
    Assert-Rejected { Assert-SceneGIRadianceSource $query @{generation=7L;written=0L;overflow=0L} } 'overflow'
    $row.sceneGISamplingFlags = $s.flags = 320L
    Assert-RadianceRow $row
    $s.version = 3L
    Assert-Rejected { Assert-RadianceRow $row } 'sampling evidence'
    $s.version = 4L
    $s.gather.width = 2559L
    Assert-Rejected { Get-SceneGITracedReceivers $row 320 2559 1440 '' 100L reuse } '2560x1440'
    $s.gather.width = 2560L
    $cache.sourceFrame = [bigint]'18446744073709551607'
    Assert-RadianceRow $row reuse ([bigint]'18446744073709551615')
    $cache.sourceFrame = 92L
    foreach ($change in @(@{generation=0L}, @{generation='7'}, @{sourceFrame=91L}, @{sourceFrame=100L},
            @{sourceFrame=101L}, @{sourceFrame=0L}, @{sourceFrame=92.0}, @{capacity=65536L}, @{stride=48L},
            @{queries=5L}, @{hits=4L}, @{written=2L}, @{collisions=2L}, @{rejected=0L}, @{overflow=0L},
            @{reused=3L}, @{refreshed=0L}, @{verified=3L}, @{highResiduals=2L}, @{tailSegments=3L},
            @{tailSegments=253L}, @{keyMisses=2L}, @{underfilled=2L}, @{poisoned=2L}, @{failures=1L},
            @{written=4294967296L}, @{poisoned=4294967295L;keyMisses=3L}, @{failures=$false}, @{mode='fill'})) {
        $bad = ConvertFrom-Json $fixture
        foreach ($key in $change.Keys) { $bad.sceneGI.sampling.radianceCache.$key = $change[$key] }
        Assert-Rejected { Assert-RadianceRow $bad } 'SceneGI'
    }
    # Physical rays must cover ten first segments, three shadows and four tails.
    $s.gather.probeRays = 13L
    Assert-Rejected { Assert-RadianceRow $row } 'radiance cache physical'
    $s.gather.probeRays = 17L
    Assert-RadianceRow $row
    $s.gather.probeRays = 18L
    Assert-Rejected { Assert-RadianceRow $row } 'radiance cache physical'
    $s.gather.probeRays = 17L
    $row.sceneGI.lightEvaluations = 5L
    $row.diffuseGITransmissionSegments = 5L
    Assert-Rejected { Assert-RadianceRow $row } 'radiance cache physical'
    $row.diffuseGITransmissionSegments = 4L
    $row.sceneGI.shadowRays = 6L
    Assert-RadianceRow $row
    $row.sceneGI.shadowRays = 7L
    $s.gather.probeRays = 18L
    Assert-Rejected { Assert-RadianceRow $row } 'radiance cache physical'

    $row = ConvertFrom-Json $fixture
    $s = $row.sceneGI.sampling
    $cache = $s.radianceCache
    $s.gather.probeRays = 16L
    $cache.mode = $row.sceneGIRadianceMode = 'verify'
    $cache.reused = $cache.refreshed = 0L
    $cache.verified = $cache.written = 3L
    $cache.tailSegments = 6L
    Assert-RadianceRow $row verify
    $cache.sourceFrame = $cache.queries = $cache.hits = $cache.keyMisses = $cache.underfilled = $cache.poisoned = 0L
    $cache.verified = $cache.highResiduals = 0L
    foreach ($mode in 'verify','reuse','fill') {
        $cache.mode = $row.sceneGIRadianceMode = $mode
        Assert-RadianceRow $row $mode
    }
    $cache.mode = $row.sceneGIRadianceMode = 'source'
    Assert-Rejected { Assert-RadianceRow $row source } 'radiance cache'
    $cache.written = $cache.collisions = $cache.rejected = $cache.overflow = 0L
    Assert-RadianceRow $row source
    $cache.eligible = $cache.tailSegments = 0L
    Assert-RadianceRow $row source
    $cache.mode = 'fill'
    $cache.eligible = $cache.written = $cache.tailSegments = 131073L
    Assert-Rejected { Assert-SceneGIRadianceCache $s fill 100L } 'radiance cache'
    $s.gather.fallbackReceivers = 131073L
    Assert-SceneGIRadianceCache $s fill 100L

    $row = ConvertFrom-Json $fixture
    $row | Add-Member -NotePropertyName sceneGISurfaceMode -NotePropertyValue $null
    Assert-Rejected { Assert-RadianceRow $row } 'surface mode'
    $row.PSObject.Properties.Remove('sceneGISurfaceMode')
    $row.sceneGI.sampling | Add-Member -NotePropertyName surfaceCache -NotePropertyValue $null
    Assert-Rejected { Assert-RadianceRow $row } 'sampling schema'
    $row.sceneGI.sampling.PSObject.Properties.Remove('surfaceCache')
    $row.sceneGI.sampling.radianceCache.PSObject.Properties.Remove('overflow')
    Assert-Rejected { Assert-RadianceRow $row } 'sampling schema'
    $row.PSObject.Properties.Remove('sceneGIRadianceMode')
    Assert-Rejected { Assert-RadianceRow $row } 'radiance mode'
}
Test-SceneGIRadianceCounters

function Test-SceneGISurfaceCounters($Fixture) {
    function Assert-SurfaceRow($Row, $Mode, $Frame = 100L) {
        $traced = Get-SceneGITracedReceivers $Row $Row.sceneGISamplingFlags 2571 1441 $Mode $Frame
        $segments = Get-SceneGITransmissionSegments $Row $Row.sceneGISamplingFlags
        Assert-SceneGIPathCounts $Row.sceneGI 6 5 0 1 2571 1441 $traced $segments
    }
    $row = ConvertFrom-Json $Fixture
    $row | Add-Member -NotePropertyName sceneGISurfaceMode -NotePropertyValue 'source'
    Assert-Rejected { Get-SceneGITracedReceivers $row 65 2571 1441 } 'surface mode'
    $s = $row.sceneGI.sampling
    $row.sceneGISamplingFlags = $s.flags = 193L
    $s.version = 3L
    Assert-Rejected { Assert-SurfaceRow $row source } 'sampling schema'
    $cache = [pscustomobject]@{mode='source'; generation=2L; sourceFrame=0L; capacity=65536L; stride=48L
        eligible=4L; queries=0L; hits=0L; written=0L; contended=0L; reused=0L; refreshed=0L; verified=0L
        mismatches=0L; failures=0L}
    $s | Add-Member -NotePropertyName surfaceCache -NotePropertyValue $cache
    Assert-SurfaceRow $row source
    $cache.written = 2L
    $cache.contended = 2L
    Assert-Rejected { Assert-SurfaceRow $row source } 'surface cache'
    foreach ($mode in 'fill','verify','reuse') {
        $cache.mode = $row.sceneGISurfaceMode = $mode
        Assert-SurfaceRow $row $mode
    }
    $cache.sourceFrame = 92L
    $cache.queries = 4L
    $cache.hits = 3L
    $cache.verified = 3L
    $cache.mode = $row.sceneGISurfaceMode = 'fill'
    Assert-Rejected { Assert-SurfaceRow $row fill } 'frame age'
    $cache.mode = $row.sceneGISurfaceMode = 'verify'
    Assert-SurfaceRow $row verify
    $cache.verified = 1L
    Assert-Rejected { Assert-SurfaceRow $row verify } 'surface cache'
    $cache.mode = $row.sceneGISurfaceMode = 'reuse'
    $cache.reused = 2L
    $cache.refreshed = 1L
    Assert-SurfaceRow $row reuse
    $row.sceneGISamplingFlags = $s.flags = 192L
    Assert-SurfaceRow $row reuse
    $s.version = 2L
    Assert-Rejected { Assert-SurfaceRow $row reuse } 'sampling evidence'
    $s.version = 3L
    $cache.generation = [bigint]'18446744073709551615'
    $cache.sourceFrame = [bigint]'18446744073709551607'
    Assert-SurfaceRow $row reuse ([bigint]'18446744073709551615')
    $cache.sourceFrame -= 1
    Assert-Rejected { Assert-SurfaceRow $row reuse ([bigint]'18446744073709551615') } 'frame age'
    $cache.generation = 2L
    $cache.sourceFrame = 92L
    foreach ($change in @(@{mode='fill'}, @{mode=4L}, @{generation=0L}, @{sourceFrame=91L}, @{sourceFrame=100L},
            @{sourceFrame=101L}, @{sourceFrame='92'}, @{generation=[bigint]'18446744073709551616'},
            @{generation=$false}, @{sourceFrame=-1L}, @{capacity=65535L}, @{stride=49L}, @{queries=3L},
            @{queries=4.0}, @{hits=5L}, @{written=3L}, @{reused=1L}, @{refreshed=0L}, @{verified=3L},
            @{failures=1L}, @{mismatches=1L}, @{contended=4294967296L}, @{contended=-1L})) {
        foreach ($key in $change.Keys) {
            $previous = $cache.$key
            $cache.$key = $change[$key]
            Assert-Rejected { Assert-SurfaceRow $row reuse } 'SceneGI'
            $cache.$key = $previous
        }
    }
    $row.sceneGI.lightEvaluations = 3L
    $row.sceneGI.shadowVisible = 0L
    $row.diffuseGITransmissionSegments = 1L
    # A single transmissive shadow hit may count in both sets.
    Assert-SurfaceRow $row reuse
    $row.diffuseGITransmissionSegments = 2L
    Assert-Rejected { Assert-SurfaceRow $row reuse } 'surface cache physical'
    $row.diffuseGITransmissionSegments = 1L
    $row.sceneGI.shadowRays = 2L
    $s.gather.probeRays = 6L
    Assert-Rejected { Assert-SceneGIPathCounts $row.sceneGI 7 5 0 1 2571 1441 2 1 } 'surface cache physical'
    $cache | Add-Member -NotePropertyName extra -NotePropertyValue 0L
    Assert-Rejected { Assert-SurfaceRow $row reuse } 'sampling schema'
    $row.PSObject.Properties.Remove('sceneGISurfaceMode')
    Assert-Rejected { Assert-SurfaceRow $row reuse } 'surface mode'
}

function Test-SceneGIGatherCounters {
    # Odd extents exercise ceiling division. One full tile and one fallback
    # produce five directions from two traced receivers and 63 shared receivers.
    $fixture = @{
        sceneGIRequest='diffuse'; sceneGISamples=1; sceneGISamplingFlags=65; diffuseGITransmissionSegments=0
        sceneGI=@{receivers=65; litReflections=$false; lightEvaluations=5; shadowRays=1; shadowVisible=1; shadowTruncated=0
            sampling=@{version=2; flags=65; samples=1; segmentLimit=64; tracedReceivers=2; sharedReceivers=63
                maskCandidates=0; fastMaskCandidates=0; ignoredMaskCandidates=0
                gather=@{width=2571; height=1441; dispatchWidth=1288; dispatchHeight=181; activeProbes=1
                    probeDirections=4; fallbackReceivers=1; plannedFallback=1; gatheredReceivers=64; resolvedFallback=1
                    probeRays=5; fallbackRays=1; plannedProbes=1; plannedReceivers=65; invalidPlans=0}}}
    } | ConvertTo-Json -Depth 6
    Test-SceneGISurfaceCounters $fixture
    function Assert-GatherRow($Row, $Rays=6L, $Hits=5L) {
        $traced = Get-SceneGITracedReceivers $Row $Row.sceneGISamplingFlags 2571 1441
        $segments = Get-SceneGITransmissionSegments $Row $Row.sceneGISamplingFlags
        Assert-SceneGIPathCounts $Row.sceneGI $Rays $Hits 0 1 2571 1441 $traced $segments
    }
    $row = ConvertFrom-Json $fixture
    Assert-GatherRow $row
    $row.sceneGISamplingFlags = $row.sceneGI.sampling.flags = 64L
    Assert-GatherRow $row
    Assert-Rejected { Assert-GatherRow $row 7 6 } 'gather ray totals'
    Assert-Rejected { Get-SceneGITracedReceivers $row 64 2572 1441 } 'gather evidence'
    $row.diffuseGITransmissionSegments = 1L
    Assert-Rejected { Assert-GatherRow $row } 'Inconsistent SceneGI'
    $row.PSObject.Properties.Remove('diffuseGITransmissionSegments')
    Assert-Rejected { Assert-GatherRow $row } 'transmission segments'
    foreach ($change in @(@{width='2571'}, @{height=1441.0}, @{dispatchWidth=1284L}, @{dispatchHeight=180L},
            @{activeProbes=2L}, @{probeDirections=3L}, @{fallbackReceivers=0L}, @{plannedFallback=2L},
            @{gatheredReceivers=65L}, @{resolvedFallback=0L}, @{plannedProbes=0L}, @{plannedReceivers=64L},
            @{invalidPlans=1L}, @{invalidPlans=$false}, @{probeRays=4294967296L}, @{fallbackRays=-1L},
            @{probeRays=3L;fallbackRays=3L}, @{probeRays=6L;fallbackRays=0L})) {
        $bad = ConvertFrom-Json $fixture
        foreach ($key in $change.Keys) { $bad.sceneGI.sampling.gather.$key = $change[$key] }
        Assert-Rejected { Assert-GatherRow $bad } 'SceneGI'
    }
    $row = ConvertFrom-Json $fixture
    $s = $row.sceneGI.sampling
    $s.version = 1L
    Assert-Rejected { Assert-GatherRow $row } 'sampling evidence'
    $s.version = 2L
    $s | Add-Member -NotePropertyName screen -NotePropertyValue $null
    Assert-Rejected { Assert-GatherRow $row } 'sampling schema'
    $s.PSObject.Properties.Remove('screen')
    $s.gather.PSObject.Properties.Remove('invalidPlans')
    Assert-Rejected { Assert-GatherRow $row } 'sampling schema'
    $s.PSObject.Properties.Remove('gather')
    Assert-Rejected { Assert-GatherRow $row } 'sampling schema'

    $row = ConvertFrom-Json $fixture
    $g = $row.sceneGI.sampling.gather
    $g.probeRays = 257L
    Assert-GatherRow $row 258 257
    $g.probeRays = 258L
    Assert-Rejected { Assert-GatherRow $row 259 258 } 'gather ray totals'
    $g.probeRays = 5L
    $g.fallbackRays = 66L
    Assert-Rejected { Assert-GatherRow $row 71 70 } 'gather ray totals'
    $row.sceneGI.shadowRays = 65L
    $row.diffuseGITransmissionSegments = 60L
    $g.fallbackRays = 128L
    Assert-GatherRow $row 133 132
    $g.fallbackRays = 129L
    Assert-Rejected { Assert-GatherRow $row 134 133 } 'gather ray totals'

    $row = ConvertFrom-Json $fixture
    $s = $row.sceneGI.sampling
    $g = $s.gather
    $g.plannedReceivers = $row.sceneGI.receivers = 64L
    $s.tracedReceivers = 1L
    $g.fallbackReceivers = $g.plannedFallback = $g.resolvedFallback = $g.fallbackRays = 0L
    $row.sceneGI.lightEvaluations = 4L
    Assert-GatherRow $row 5 4
    $g.fallbackRays = 1L
    Assert-Rejected { Assert-GatherRow $row } 'gather evidence'
    $g.plannedReceivers = $row.sceneGI.receivers = $s.tracedReceivers = 5L
    $g.fallbackReceivers = $g.plannedFallback = $g.resolvedFallback = 5L
    $g.fallbackRays = 6L
    $g.activeProbes = $g.plannedProbes = $g.probeDirections = $g.gatheredReceivers = $s.sharedReceivers = $g.probeRays = 0L
    Assert-GatherRow $row
    $g.probeRays = 1L
    Assert-Rejected { Assert-GatherRow $row 7 6 } 'gather evidence'
}
Test-SceneGIGatherCounters

function Test-SceneGITimingOwners {
    $file = Join-Path $PSScriptRoot '../../Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1'
    $errors = $null
    $ast = [Management.Automation.Language.Parser]::ParseFile($file,[ref]$null,[ref]$errors)
    if ($errors.Count) { throw ($errors.Message -join "`n") }
    foreach ($fn in $ast.FindAll({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] }, $false)) {
        if ($fn.Name -in 'Assert-SceneGIUInt','Assert-SceneGIFlags','Assert-SceneGIOwners') {
            . ([scriptblock]::Create($fn.Extent.Text))
        }
    }
    $names = @('DiffuseGICounterClear','DiffuseGIProbeSelection','RayTracedDiffuseGI','DiffuseGISpatial1',
               'DiffuseGISpatial2','DiffuseGITemporalResolve','DiffuseGIReplacement','DiffuseGIDiagnosticReadback')
    $features = foreach ($id in 13,9) {
        $passes = @()
        $phase = 'reflection'
        if ($id -eq 13) { $passes = $names; $phase = 'lighting' }
        @{featureId=$id; phase=$phase; featureSchemaVersion=1; selected=$true; requirement='required'; diagnostic=''
          graphPassNames=$passes; graphPassCount=$passes.Count; executedGraphPassCount=$passes.Count
          contractCompletedWithoutGraphWork=($id -eq 9); selectedFallbackFeatureId=0; fallbackForFeatureId=0
          fallbackUsed=$false; readiness=@{compiled=$true; hardwareSupported=$true; implementationSupported=$true
              pipelineReady=$true; inputsReady=$true; executed=$true; diagnostic=''}}
    }
    $receipt = @{features=$features;diagnostic=''} | ConvertTo-Json -Depth 6 | ConvertFrom-Json
    Assert-SceneGIOwners $receipt $false $null 360L $true
    Assert-Rejected { Assert-SceneGIOwners $receipt $false $null 360L $false } 'Wrong SceneGI execution'
    $receipt.features[0].graphPassNames[1] = 'DiffuseGICounterClear'
    Assert-Rejected { Assert-SceneGIOwners $receipt $false $null 360L $true } 'Wrong pass order'
    $captureFile = Join-Path $PSScriptRoot '../../Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1'
    $captureAst = [Management.Automation.Language.Parser]::ParseFile($captureFile,[ref]$null,[ref]$errors)
    if ($errors.Count) { throw ($errors.Message -join "`n") }
    $owner = $captureAst.Find({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and
        $n.Name -ceq 'Assert-ScenePassOwners' }, $false)
    . ([scriptblock]::Create($owner.Extent.Text))
    $features[0].graphPassNames = @('DiffuseGICounterClear','DiffuseGIProbePlan8','RayTracedDiffuseGI',
        'DiffuseGIProbeGather8','DiffuseGISpatial1','DiffuseGISpatial2','DiffuseGITemporalResolve',
        'DiffuseGIReplacement','DiffuseGIDiagnosticReadback')
    $features[0].graphPassCount = $features[0].executedGraphPassCount = 9
    $receipt = @{features=$features; diagnostic=''; schemaVersion=13; available=$true; graphComposed=$true
        executionSucceeded=$true; presented=$true; succeeded=$true} | ConvertTo-Json -Depth 6 | ConvertFrom-Json
    Assert-SceneGIOwners $receipt $false $null 360L $false $true
    Assert-ScenePassOwners $receipt $true $false gather $false $true
    Assert-Rejected { Assert-SceneGIOwners $receipt $false $null 360L $false } 'Wrong SceneGI execution'
    Assert-Rejected { Assert-ScenePassOwners $receipt $true $false missing } 'Unexpected GI'
    $passes = $receipt.features[0].graphPassNames
    $passes[1],$passes[3] = $passes[3],$passes[1]
    Assert-Rejected { Assert-SceneGIOwners $receipt $false $null 360L $false $true } 'Wrong pass order'
    Assert-Rejected { Assert-ScenePassOwners $receipt $true $false swapped $false $true } 'Wrong GI pass order'
}
Test-SceneGITimingOwners
Write-Output 'Draw submission contract checks passed.'

# These calls must fail at argument validation, before touching any build or GPU.
function Test-SceneGIComparisonRound {
    $file = Join-Path $PSScriptRoot '../../Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1'
    $base = @{ RunId='comparison-arg-test'; SceneGIComparisonRound=$true; SceneGI='diffuse'; Motion=$true
               Backend=@('dx12'); Scenes=@('rainfall-gorge'); BuildDir='__no_comparison_build__' }
    foreach ($change in @(@{SceneGI='lit'}, @{ShowcaseProfile='cinematic'}, @{SceneGISamples='2'},
                           @{Motion=$false}, @{TraceSetup=$true}, @{PrepareAhead=$true},
                           @{RenderPath='gpu-driven'}, @{Backend=@('dx12','vulkan')},
                           @{Scenes=@('rainfall-gorge','bistro-showcase')})) {
        $candidate = $base.Clone()
        foreach ($key in $change.Keys) { $candidate[$key] = $change[$key] }
        Assert-Rejected { & $file @candidate } 'SceneGIComparisonRound needs'
    }
}
Test-SceneGIComparisonRound

function Test-CinematicUHDArguments {
    $file = Join-Path $PSScriptRoot '../../Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1'
    $base = @{ RunId='cinematic-uhd-arg-test'; CinematicUHD=$true; SceneGI='lit'; SceneGISamples='2'
               ShowcaseProfile='cinematic'; Pipeline='deferred'; RenderPath='direct'; View='hero'
               Scenes=@('authored-living-room'); Backend=@('dx12'); BuildDir='__no_uhd_build__' }
    foreach ($change in @(@{ShowcaseProfile='realtime'}, @{Pipeline='forward-plus'}, @{RenderPath='gpu-driven'},
                           @{View='walkthrough'}, @{View='detail'}, @{SceneGI='diffuse'}, @{SceneGISamples='1'},
                           @{SceneGISamples='3'}, @{Motion=$true}, @{MotionEndTick=360}, @{PrepareAhead=$true},
                           @{TraceSetup=$true}, @{TraceWorker='default'}, @{TraceGpuPasses=$true},
                           @{GpuReadyMaxFrames=2400}, @{DiagnosticShaderRoot='other'}, @{DeferredInstancing=$true},
                           @{SceneGIComparisonRound=$true}, @{SceneGIMask='alpha'}, @{SceneGIProbes=$true},
                           @{SceneGIMaskAudit=$true}, @{SceneGIScreen='trace'}, @{SceneGIGather=$true},
                           @{SceneGISurface='source'}, @{SceneGIRadiance='fill'}, @{SceneGIAdaptive='reuse'})) {
        $candidate = $base.Clone()
        foreach ($key in $change.Keys) { $candidate[$key] = $change[$key] }
        Assert-Rejected { & $file @candidate } 'CinematicUHD requires'
    }
    foreach ($key in 'SceneGI','SceneGISamples','ShowcaseProfile') {
        $candidate = $base.Clone()
        $candidate.Remove($key)
        Assert-Rejected { & $file @candidate } 'CinematicUHD requires'
    }
}
Test-CinematicUHDArguments

function Test-ShowcaseTimingExtent {
    $file = Join-Path $PSScriptRoot '../../Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1'
    $errors = $null
    $ast = [Management.Automation.Language.Parser]::ParseFile($file, [ref]$null, [ref]$errors)
    if ($errors.Count) { throw ($errors.Message -join "`n") }
    $fn = @($ast.FindAll({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and
        $n.Name -ceq 'Assert-ShowcaseTimingExtent' }, $false))
    if ($fn.Count -ne 1) { throw 'Missing timing extent validator.' }
    . ([scriptblock]::Create($fn[0].Extent.Text))
    foreach ($size in @(@{w=2560; h=1440; other='3840x2160'}, @{w=3840; h=2160; other='2560x1440'})) {
        $w = $size.w
        $h = $size.h
        $report = @{width=[long]$w; height=[long]$h}
        $launch = @{pipeline='deferred'; renderPath='direct'; arguments=@('--width',"$w",'--height',"$h")}
        $config = "deferred|direct|high|${w}x${h}|view=hero"
        Assert-ShowcaseTimingExtent $report $launch $config $w $h
        Assert-Rejected { Assert-ShowcaseTimingExtent $report $launch "deferred|direct|high|$($size.other)|view=hero" $w $h } 'benchmark extent'
        foreach ($axis in 'width','height') {
            $bad = $report.Clone()
            $bad[$axis] = [string]$report[$axis]
            Assert-Rejected { Assert-ShowcaseTimingExtent $bad $launch $config $w $h } 'benchmark extent'
            $bad[$axis] = $report[$axis] - 1
            Assert-Rejected { Assert-ShowcaseTimingExtent $bad $launch $config $w $h } 'benchmark extent'
            $bad = $launch.Clone()
            $bad.arguments += @("--$axis", "$($report[$axis])")
            Assert-Rejected { Assert-ShowcaseTimingExtent $report $bad $config $w $h } 'benchmark extent'
            $bad.arguments = $launch.arguments.Clone()
            $bad.arguments[[Array]::IndexOf($bad.arguments, "--$axis")+1] = '1'
            Assert-Rejected { Assert-ShowcaseTimingExtent $report $bad $config $w $h } 'benchmark extent'
        }
    }
}
Test-ShowcaseTimingExtent

function Test-SceneGIGpuPassArguments {
    $file = Join-Path $PSScriptRoot '../../Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1'
    $request = @{ RunId='bad-profile-args'; SceneGI='diffuse'; TraceGpuPasses=$true; Backend=@('dx12')
                  Scenes=@('rainfall-gorge'); BuildDir='__no_profile_build__' }
    foreach ($change in @(@{SceneGI='lit'}, @{SceneGISamples='2'}, @{ShowcaseProfile='cinematic'},
                           @{RenderPath='gpu-driven'}, @{View='walkthrough'}, @{View='play'})) {
        $case = $request.Clone()
        foreach ($key in $change.Keys) { $case[$key] = $change[$key] }
        Assert-Rejected { & $file @case } 'SceneGI GPU pass diagnostics require'
    }
    Assert-Rejected { & $file @request -Motion } 'separate fixed-camera run'
    Assert-Rejected { & $file @request -TraceSetup } 'separate fixed-camera run'
    Assert-Rejected { & $file @request -DiagnosticShaderRoot 'other' } 'standard shader package'
    Assert-Rejected { & $file @request -SceneGIComparisonRound } 'SceneGIComparisonRound needs'

    $errors = $null
    $tree = [Management.Automation.Language.Parser]::ParseFile($file,[ref]$null,[ref]$errors)
    if ($errors.Count) { throw ($errors.Message -join "`n") }
    foreach ($fn in $tree.FindAll({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] }, $false)) {
        if ($fn.Name -in 'Get-SceneGITimingHashes','Read-SceneGITimingEvidence','Assert-SceneGIUInt','Assert-SceneGIAdaptiveProfileSource') {
            . ([scriptblock]::Create($fn.Extent.Text))
        }
    }
    $frames = @(@{sourceFrameSequence=359L;sceneRevision=7L},@{sourceFrameSequence=360L;sceneRevision=7L})
    Assert-SceneGIAdaptiveProfileSource $frames 359L
    Assert-Rejected { Assert-SceneGIAdaptiveProfileSource @($frames[-1]) 359L } 'Missing previous'
    $frames[0].sourceFrameSequence = 358L
    Assert-Rejected { Assert-SceneGIAdaptiveProfileSource $frames 359L } 'adaptive profile source'
    $frames[0].sourceFrameSequence = 359L
    $frames[0].sceneRevision = 6L
    Assert-Rejected { Assert-SceneGIAdaptiveProfileSource $frames 359L } 'adaptive profile source revision'
    Assert-SceneGIAdaptiveProfileSource $frames 0L
    $frames[0].sceneRevision = '7'
    Assert-Rejected { Assert-SceneGIAdaptiveProfileSource $frames 359L } 'adaptive profile source revision'
    Assert-Rejected { Read-SceneGITimingEvidence @{} $null @{} $null } 'Missing normal-queue'
    Assert-Rejected { Read-SceneGITimingEvidence @{} @{} @{} $null -PassTrace @{} } 'Mixed SceneGI timing protocols'
    Assert-Rejected { Read-SceneGITimingEvidence @{} $null @{} @('x') -PassTrace @{} } 'Mixed SceneGI timing protocols'
    Assert-Rejected { Get-SceneGITimingHashes $PSScriptRoot -IncludeSummary } 'Mixed SceneGI timing artifacts'
}
Test-SceneGIGpuPassArguments
