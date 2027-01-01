# Loaded by MeasureShowcasePerformance.ps1 only for the independent graphics probe.
function Read-ShowcaseGpuPassTrace {
    param(
        [string]$Directory,
        [object]$Launch,
        [object]$Report,
        [object]$Catalog,
        [object]$Manifest,
        [string]$Python,
        [string]$Profile,
        [string]$PresetName
    )
    $rawPath = Join-Path $Directory 'gpu-passes.json'
    $summaryPath = Join-Path $Directory 'gpu-summary.json'
    $runId = $Launch.environment.RVX_VALIDATION_RUN_ID
    $runtime = $Report.runtimeComposition
    if ($Report.schemaId -cne 'RVX.SampleReport' -or !$Report.pass -or !$Report.readiness.ready -or
        $Report.validationRunId -cne $runId -or $Report.sampleName -cne $Launch.scene -or
        $Report.requestedBackend -cne $Launch.backend -or $Report.backend -cne $Launch.backend -or
        $Report.showcaseProfile -cne $Profile -or $Report.quality -cne 'high' -or
        $Report.width -ne 2560 -or $Report.height -ne 1440 -or
        $Report.requestedRenderPath -cne $Launch.renderPath -or $Report.actualRenderPath -cne $Launch.renderPath -or
        !$runtime.runtimeOnlyComposition -or !$runtime.qualifiedCookedShaderProvider -or
        !$runtime.cookedResourcePolicy -or $runtime.sourceShaderFallbackEnabled -or
        !(Test-SamePath $runtime.cookedShaderRoot $Launch.shaderRoot) -or
        !(Test-SamePath $runtime.cookedResourceRoot $Catalog.root) -or
        !(Test-SamePath $Report.catalogPath $Catalog.path) -or
        (Get-Hash $Report.catalogPath) -cne $Launch.catalogSha256 -or
        (Get-Hash $Catalog.manifest) -cne $Launch.manifestSha256 -or
        @($Report.fallbackReasons).Count -ne 0) {
        throw "Showcase diagnostic host did not confirm the requested cooked scene and execution: $runId."
    }
    $diag = $Report.renderDiagnostics
    Assert-DrawLane $diag $Launch.renderPath
    Assert-DrawLighting $diag.ambientOcclusionActualExecution $diag.postProcessActualExecution

    $traceHash = Get-Hash $rawPath
    $trace = Get-Content -LiteralPath $rawPath -Raw | ConvertFrom-Json
    $time = $Manifest.fixedTime
    if ($trace.schema -cne 'RVX.ShowcaseGpuPassReport' -or $trace.schemaVersion -ne 1 -or
        !$trace.diagnosticOnly -or $trace.queueMode -cne 'GraphicsOnly' -or
        $trace.runId -cne $runId -or $trace.preset -cne $PresetName -or
        $trace.sourceCommit -cne $Launch.environment.RVX_VALIDATION_SOURCE_COMMIT -or
        $trace.backend -cne $Launch.backend -or $trace.sample -cne $Launch.scene -or
        $trace.view -cne $Launch.camera.view -or $trace.pipeline -cne $Launch.pipeline -or
        $trace.showcaseProfile -cne $Profile -or $trace.renderPath -cne $Launch.renderPath -or
        $trace.manifestSha256 -ine $Launch.manifestSha256 -or
        $trace.startTick -ne $Manifest.captureTicks[0] -or $trace.seed -ne $time.deterministicSeed -or
        $trace.fixedNumerator -ne $time.numerator -or $trace.fixedDenominator -ne $time.denominator -or
        $trace.frames[-1].sourceFrameSequence -ne $Report.presentedFrameSequence -or
        $trace.frames[-1].executedTier -cne $diag.renderPolicyExecutedTier) {
        throw "GPU timing and presentation belong to different scene, recipe or frame identities: $runId."
    }
    $tool = Join-Path $PSScriptRoot 'summarize_showcase_gpu.py'
    & $Python -B $tool $rawPath --output $summaryPath | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "Invalid GPU timing data: $runId." }
    $timing = Get-Content -LiteralPath $summaryPath -Raw | ConvertFrom-Json
    if ($timing.schema -cne 'RVX.ShowcaseGpuPassSummary' -or !$timing.diagnosticOnly -or
        $timing.sourceSha256 -ine $traceHash -or (Get-Hash $rawPath) -cne $traceHash -or
        $timing.passes.Count -ne $trace.frames[0].passes.Count) {
        throw "GPU pass summary could not be bound to the raw query data: $runId."
    }
    $record = [ordered]@{
        runId = $runId
        scene = $Launch.scene
        backend = $Launch.backend
        pipeline = $Launch.pipeline
        renderPath = $Launch.renderPath
        executedTier = $diag.renderPolicyExecutedTier
        device = "$($trace.adapterName)|$($trace.driverVersion)"
        camera = $Launch.camera
        artifacts = Split-Path -Leaf $Directory
        measuredTickRange = $Launch.measuredTickRange
        launchSha256 = Get-Hash (Join-Path $Directory 'launch.json')
        reportSha256 = Get-Hash (Join-Path $Directory 'sample.json')
        passReportSha256 = $traceHash
        passSummarySha256 = Get-Hash $summaryPath
        mostExpensivePasses = @($timing.passes | Select-Object -First 8)
    }
    foreach ($source in $trace,$timing) {
        # Both GPU documents carry an explicit zero for unsampled SceneGI.
        # Bind the full flags and mode on both raw and summarized diagnostics.
        if ($SceneGIRadiance -or $SceneGISurface -or $SceneGIAdaptive) {
            Assert-SceneGISamplingField $source $samplingFlags $SceneGISurface $SceneGIRadiance $SceneGIAdaptive
        } else {
            Assert-SceneGICacheModes $samplingFlags $SceneGISurface $SceneGIRadiance $source
        }
    }
    if ($Launch.Contains('sceneGI')) {
        if (!(Test-SceneGISamplingFlags $samplingFlags -Timing)) {
            throw "Invalid SceneGI sampling flags for a GPU timing report: $runId"
        }
        foreach ($source in $trace,$timing) {
            if ($source.sceneGI -cne $Launch.sceneGI -or $source.sceneGI -cne 'diffuse') {
                throw "Unmatched SceneGI request on the GPU pass report: $runId"
            }
            Assert-SceneGIUInt $source.sceneGISamples 'profiled samples' 1 1
            Assert-SceneGIUInt $source.sceneGISamplingFlags 'profiled mode' $samplingFlags $samplingFlags
        }
        $gather = $timing.sceneGITimings.PSObject.Properties['gather']
        if ($trace.frames.Count -ne 300 -or $trace.warmupFrames -ne 60 -or
            !$timing.sceneGITimings.trace.measured -or !$timing.sceneGITimings.total.measured -or
            $timing.sceneGITimings.selection.measured -isnot [bool] -or
            $timing.sceneGITimings.selection.measured -ne [bool]($samplingFlags -band (2 -bor 64)) -or
            ($null -ne $gather) -ne [bool]($samplingFlags -band 64) -or
            ($null -ne $gather -and ($gather.Name -cne 'gather' -or
                $gather.Value.measured -isnot [bool] -or !$gather.Value.measured))) {
            throw "No matching SceneGI timestamps in the measured window: $runId"
        }
        $record.sceneGI = Read-SceneGITimingEvidence $Report $null $Launch $null -PassTrace $trace
        $record.sceneGITimings = $timing.sceneGITimings
    } elseif ($trace.PSObject.Properties['sceneGI'] -or $timing.PSObject.Properties['sceneGITimings'] -or
              $diag.PSObject.Properties['sceneGIRequest']) {
        throw "Unexpected SceneGI pass evidence: $runId"
    }
    return $record
}
