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
Write-Output 'Draw submission contract checks passed.'
