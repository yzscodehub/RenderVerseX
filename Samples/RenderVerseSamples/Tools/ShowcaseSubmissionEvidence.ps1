# Shared proof for cooked captures, frame series and matched submission comparisons.
# One count-buffer command can issue zero or one draw. Unknown counts must stay unknown.

# Default cooked studies must bind both the installed bytes and the inputs
# that generated them. Diagnostics with an explicit root have separate hashes.
function Get-VerifiedShowcaseShaderDigest {
    param([string]$SourceRoot, [string]$BuildRoot, [string]$Configuration,
          [ValidateSet('DX12','Vulkan')][string]$ShaderBackend)
    $checker = Join-Path $SourceRoot 'Tests/CMake/ShowcaseShaderFixture.cmake'
    $cooker = Join-Path $BuildRoot "Source/Programs/RVXCook/$Configuration/RVXCook.exe"
    $arguments = @('-DRVX_FIXTURE_MODE=Verify', "-DRVX_SOURCE_DIR=$SourceRoot",
        "-DRVX_BUILD_DIR=$BuildRoot", "-DRVX_COOKER=$cooker", "-DRVX_BACKEND=$ShaderBackend",
        '-P', $checker)
    $log = & cmake @arguments 2>&1
    if ($LASTEXITCODE -ne 0) {
        throw "Unverified $ShaderBackend shader inputs. Build RVXGfx25CandidateCookedShaders$ShaderBackend in $Configuration. $log"
    }
    $match = [regex]::Match(($log -join [Environment]::NewLine),
        '(?m)^-- RVX_SHADER_FIXTURE_SHA256=([0-9a-f]{64})\s*$')
    if (!$match.Success) { throw "Missing verified shader digest for $ShaderBackend." }
    return $match.Groups[1].Value
}

function Assert-DrawLane($D, [string]$Path) {
    if ($D.renderPolicySelectedTier -cne $D.renderPolicyExecutedTier -or
        $D.renderPolicyTierFallbackReason -cne 'None') {
        throw 'A fallback cannot be accepted as an exact submission route.'
    }
    if (!$D.opaqueExecutionCompleted) { throw 'Opaque execution did not complete.' }
    if ($Path -ceq 'gpu-driven') {
        # A recorded CountBuffer batch has no CPU-observed draw count.
        if ($D.renderPolicyExecutedTier -cnotin @('IndirectGrouped','GPUResidentScene') -or
            $D.gpuDrivenRequestedMode -cne 'ForceEnabled' -or !$D.gpuDrivenEnabled -or
            $D.opaqueExecutedDrawCountAvailable -isnot [bool] -or
            ($D.opaqueExecutedDrawCountAvailable -and $D.opaqueExecutedDrawCount -le 0) -or
            $D.opaqueExecutedDrawCount -gt $D.gpuDrivenOpaqueIndirectDrawUpperBound -or
            (!$D.opaqueExecutedDrawCountAvailable -and $D.opaqueExecutedDrawCount -ne 0) -or
            !$D.gpuDrivenGraphPassAdded -or !$D.gpuDrivenGraphPassRecorded -or !$D.gpuDrivenExecutionRecorded -or
            !$D.gpuDrivenOpaqueIndirectRequested -or !$D.gpuDrivenOpaqueIndirectEligible -or
            !$D.gpuDrivenOpaqueIndirectSubmitted -or $D.gpuDrivenOpaqueIndirectBatchCount -le 0 -or
            $D.gpuDrivenOpaqueIndirectDrawUpperBound -ne $D.gpuDrivenOpaqueIndirectBatchCount -or
            $D.gpuDrivenOpaqueSubmittedSourcePacketCount -lt $D.gpuDrivenOpaqueIndirectBatchCount -or
            $D.gpuDrivenOpaqueDirectDrawCount -ne 0) {
            throw 'GPU-Driven requires recorded indirect batches with no opaque Direct draws.'
        }
    } elseif ($Path -cne 'direct' -or $D.renderPolicyExecutedTier -cne 'Direct' -or
        $D.gpuDrivenRequestedMode -cne 'ForceDisabled' -or $D.gpuDrivenOpaqueDirectDrawCount -le 0 -or
        $D.gpuDrivenEnabled -or $D.gpuDrivenOpaqueIndirectRequested -or $D.gpuDrivenOpaqueIndirectEligible -or
        !$D.opaqueExecutedDrawCountAvailable -or $D.opaqueExecutedDrawCount -le 0 -or
        $D.opaqueExecutedDrawCount -ne $D.gpuDrivenOpaqueDirectDrawCount -or
        $D.gpuDrivenOpaqueSubmittedSourcePacketCount -ne 0 -or $D.gpuDrivenOpaqueIndirectDrawUpperBound -ne 0 -or
        $D.gpuDrivenOpaqueIndirectSubmitted -or $D.gpuDrivenOpaqueIndirectBatchCount -ne 0) {
        throw 'Expected an exclusively Direct opaque submission.'
    }
}

function Assert-DrawSeriesLane($Frame, [string]$ReferenceTier) {
    $lane = $Frame.submission
    if ($lane.selectedTier -cne $ReferenceTier -or $lane.executedTier -cne $ReferenceTier -or
        $lane.tierFallbackReason -cne 'None') {
        throw "The measured submission tier at tick $($Frame.tick) differs from the image comparison."
    }
    foreach ($value in @($lane.directOpaqueDraws,$lane.indirectOpaqueBatches,$lane.indirectSourcePackets)) {
        if (($value -isnot [long] -and $value -isnot [int]) -or $value -lt 0) {
            throw 'Invalid opaque submission counts.'
        }
    }
    $known = $Frame.work.opaqueDraws
    if ($null -ne $known -and (($known -isnot [long] -and $known -isnot [int]) -or $known -le 0)) {
        throw 'Invalid observed opaque draw count.'
    }
    if ($ReferenceTier -ceq 'Direct') {
        if ($lane.directOpaqueDraws -le 0 -or $lane.directOpaqueDraws -ne $known -or
            $lane.indirectOpaqueBatches -ne 0 -or $lane.indirectSourcePackets -ne 0) {
            throw 'Direct frame has mixed or missing submissions.'
        }
    } elseif ($ReferenceTier -cnotin @('IndirectGrouped','GPUResidentScene') -or
              $lane.directOpaqueDraws -ne 0 -or $lane.indirectOpaqueBatches -le 0 -or
              $lane.indirectSourcePackets -lt $lane.indirectOpaqueBatches -or
              ($null -ne $known -and $known -gt $lane.indirectOpaqueBatches)) {
        throw 'GPU frame has mixed or missing submissions.'
    }
}

function Assert-DrawLighting($AO, $Post) {
    if (!$AO.executed -or !$AO.lightingConsumerExecuted -or $AO.fallbackUsed -or
        !$AO.outputPublished -or $AO.aoFieldContentHash -eq 0 -or
        $AO.aoFieldContentHash -ne $AO.lightingAOFieldContentHash -or
        !$Post.taaExecuted -or $Post.fallbackUsed) { throw 'Missing exact AO consumption or TAA execution.' }
}

# Diagnostic only. Counters come from the completed GPU copy for the
# selected presentation. Never request a readback during the timed series.
function Read-ShowcaseCullingEvidence($Diagnostics, [long]$Frame) {
    if ($Frame -le 0 -or $Diagnostics.gpuSceneQualificationTargetFrameSequence -ne $Frame -or
        $Diagnostics.gpuSceneQualificationTargetPublishedSequence -ne $Frame -or
        $Diagnostics.gpuSceneQualificationTargetSubmittedSequence -ne $Frame -or
        $Diagnostics.gpuSceneQualificationTargetPresentedSequence -ne $Frame) {
        throw 'GPU culling comparison belongs to a different presentation.'
    }
    $result = [ordered]@{}
    foreach ($name in @('Opaque','Depth')) {
        $lane = $Diagnostics."gpuScene${name}Qualification"
        if ($lane.required -isnot [bool]) { throw "No qualification status for $name." }
        if (!$lane.required -and $name -ceq 'Depth') { continue }
        $checks = @('required','requested','readbackAllocated','copyRecorded','submissionAccepted',
            'completionObserved','compared','matched','inputCoverageCompared','inputCoverageMatched',
            'directVisibilityCoverageCompared','directVisibilityCoverageMatched','cullOutputsCompared',
            'cullOutputsMatched','indirectArgumentsCompared','indirectArgumentsMatched')
        if ($lane.capturedTier -ceq 'IndirectGrouped') {
            if ($lane.gpuSceneLeaseVersion -ne 0 -or $lane.candidateVersion -ne 0) {
                throw "Unexpected GPU scene lease for $name."
            }
            $checks += @('rasterPayloadCompared','rasterPayloadMatched',
                         'tierOneRasterTranscriptCompared','tierOneRasterTranscriptMatched')
        # The lease identifies the acquired resident scene. Candidate and active-row
        # generations belong to the culler and advance independently of uploads.
        } elseif ($lane.capturedTier -cne 'GPUResidentScene' -or $lane.gpuSceneLeaseVersion -le 0 -or
                  $lane.gpuSceneLeaseVersion -ne $Diagnostics.gpuSceneResidentVersion -or
                  $lane.candidateVersion -le 0) {
            throw "Invalid GPU scene lease for $name."
        }
        foreach ($key in $checks) {
            if ($lane.$key -isnot [bool] -or !$lane.$key) { throw "Missing $name GPU proof $key." }
        }
        if ($lane.frameSequence -ne $Frame -or $lane.completionValue -le 0 -or $lane.recordEpoch -le 0 -or
            $lane.activeRowVersion -le 0 -or $lane.mismatch -cne 'None' -or
            $lane.capturedTier -cne $Diagnostics.renderPolicyExecutedTier -or
            $lane.observedGPUInputPacketCount -ne $lane.expectedGPUInputPacketCount -or
            $lane.missingDirectVisiblePacketCount -ne 0 -or
            $lane.expectedVisibleInstanceCount -ne $lane.observedVisibleInstanceCount -or
            $lane.expectedSubmittedDrawCount -ne $lane.observedSubmittedDrawCount -or
            $lane.observedSubmittedDrawCount -gt $lane.drawGroupCount -or
            ($name -ceq 'Opaque' -and ($lane.observedSubmittedDrawCount -le 0 -or
             $lane.drawGroupCount -ne $Diagnostics.gpuDrivenOpaqueIndirectBatchCount -or
             $lane.observedGPUInputPacketCount -ne $Diagnostics.gpuDrivenOpaqueSubmittedSourcePacketCount))) {
            throw "Mismatched count, coverage or completion identity for $name."
        }
        if ($name -ceq 'Depth' -and
            ($lane.recordEpoch -ne $result.Opaque.recordEpoch -or
             $lane.completionValue -ne $result.Opaque.completion)) {
            throw 'Depth and Opaque must share one recording and completion.'
        }
        $result[$name] = [ordered]@{
            tier = $lane.capturedTier
            frame = $lane.frameSequence
            recordEpoch = $lane.recordEpoch
            completion = $lane.completionValue
            leaseVersion = $lane.gpuSceneLeaseVersion
            candidateVersion = $lane.candidateVersion
            activeRowVersion = $lane.activeRowVersion
            commands = $lane.observedSubmittedDrawCount
            groups = $lane.drawGroupCount
            visibleInstances = $lane.observedVisibleInstanceCount
            sourcePackets = $lane.observedGPUInputPacketCount
            gpuOnlyVisiblePackets = $lane.gpuOnlyVisiblePacketCount
        }
    }
    return $result
}
