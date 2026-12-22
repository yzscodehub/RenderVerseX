#Requires -Version 7.0
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidatePattern('^[a-zA-Z0-9-]+$')][string]$RunId,
    [string]$BuildDir = 'build/win_x64_release',
    [string]$Preset = 'win_x64_release',
    [ValidateSet('dx12','vulkan')][string[]]$Backend = @('dx12','vulkan'),
    [ValidateSet('bistro-showcase','authored-living-room','roadside-station','rainfall-gorge')]
    [string[]]$Scenes = @('bistro-showcase','authored-living-room','roadside-station','rainfall-gorge'),
    [ValidateSet('realtime','cinematic')][string]$ShowcaseProfile = 'realtime',
    [ValidateSet('deferred','forward-plus')][string]$Pipeline = 'deferred',
    [ValidateSet('direct','gpu-driven')][string]$RenderPath = 'direct',
    [ValidatePattern('^[a-z][a-z0-9-]*$')][string]$View = 'hero',
    [switch]$Motion,
    # Optional inclusive motion endpoint. The standard test stays at 60 + 300.
    [ValidateRange(360,10060)][int]$MotionEndTick = 360,
    # Prepare the next fixed camera tick while the prior renderer is busy.
    # Publication still requires exact presentation of its predecessor.
    [switch]$PrepareAhead,
    # A single attribution pair. These instrumented timings do not qualify FPS.
    [switch]$TraceSetup,
    # Windows-only CPU scheduling experiment on the dedicated render worker.
    [ValidateSet('default','normal','performance')][string]$TraceWorker,
    # Separate Graphics-only GPU query session, with no FPS qualification.
    [switch]$TraceGpuPasses,
    [string]$PythonExe = 'python',
    # Isolate an offline shader experiment from the standard performance root.
    [string]$DiagnosticShaderRoot = '',
    [switch]$BorderlessWindow,
    [switch]$DeferredInstancing,
    [ValidateRange(30,3600)][int]$ReadySeconds = 600,
    # The graphics-only diagnostic may need more pre-roll during asset loading.
    [ValidateRange(512,10000)][int]$GpuReadyMaxFrames
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ShowcaseSubmissionEvidence.ps1')
if ($PSBoundParameters.ContainsKey('MotionEndTick') -and
    (!$Motion -or $TraceSetup -or $TraceGpuPasses)) {
    throw 'MotionEndTick requires a motion benchmark without diagnostic tracing.'
}
if ($PrepareAhead -and (!$Motion -or $Backend.Count -ne 1 -or $Backend[0] -ne 'dx12' -or
    $Scenes.Count -ne 1 -or $Scenes[0] -ne 'bistro-showcase' -or $ShowcaseProfile -ne 'realtime' -or
    $RenderPath -ne 'direct' -or $Pipeline -ne 'deferred' -or $DeferredInstancing -or $TraceGpuPasses)) {
    throw 'PrepareAhead requires a single realtime DX12 Bistro motion run with Deferred Direct.'
}
if ($TraceWorker) {
    if (!$IsWindows -or !$TraceSetup -or ($Motion -and !$PrepareAhead) -or $TraceGpuPasses -or
        $Backend.Count -ne 1 -or $Scenes.Count -ne 1 -or $DeferredInstancing) {
        throw 'TraceWorker needs Windows, TraceSetup, one scene and backend, and a fixed view or a PrepareAhead tour.'
    }
    $TraceWorker = $TraceWorker.ToLowerInvariant()
    if ($TraceWorker -eq 'performance' -and ($Scenes[0] -ne 'bistro-showcase' -or
        $Backend[0] -ne 'dx12' -or $ShowcaseProfile -ne 'realtime')) {
        throw 'Performance-class worker diagnostics require the Windows DX12 realtime Bistro host.'
    }
}
if ($PSBoundParameters.ContainsKey('GpuReadyMaxFrames') -and !$TraceGpuPasses) {
    throw 'GpuReadyMaxFrames requires an isolated -TraceGpuPasses run.'
}
if ($DiagnosticShaderRoot -and (!$TraceGpuPasses -or $Backend.Count -ne 1)) {
    throw 'DiagnosticShaderRoot requires one backend and an isolated -TraceGpuPasses run.'
}
if ($TraceGpuPasses) {
    if ($TraceSetup -or $Motion -or $DeferredInstancing) {
        throw 'GPU pass timing needs a separate fixed-camera run without setup tracing or instancing overrides.'
    }
    . (Join-Path $PSScriptRoot 'ShowcaseGpuPassDiagnostics.ps1')
    $PythonExe = (Get-Command $PythonExe -CommandType Application -ErrorAction Stop | Select-Object -First 1).Source
}
$Pipeline = $Pipeline.ToLowerInvariant()
$RenderPath = $RenderPath.ToLowerInvariant()
if ($ShowcaseProfile -ne 'realtime' -and ($Pipeline -ne 'deferred' -or $RenderPath -ne 'direct')) {
    throw 'Use Realtime for submission or Forward+ comparisons. Cinematic uses Deferred Direct.'
}
if ($DeferredInstancing -and ($RenderPath -ne 'direct' -or $Pipeline -ne 'deferred' -or
                             'rainfall-gorge' -in $Scenes)) {
    throw 'DeferredInstancing requires Deferred Direct and a scene without the Nature renderer.'
}
if ($RenderPath -eq 'gpu-driven' -and 'rainfall-gorge' -in $Scenes) {
    throw 'Rainfall Gorge requires per-object wind and velocity. Select a GPU-driven comparison scene explicitly.'
}

function Write-Json([string]$Path, [object]$Value) {
    $Value | ConvertTo-Json -Depth 12 | Set-Content -LiteralPath $Path -Encoding utf8NoBOM
}

function Get-Hash([string]$Path) {
    (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash
}

function Get-CameraRequest([string]$Scene, [string]$Bookmark, [bool]$Animate) {
    $gorge = $Scene -ceq 'rainfall-gorge'
    [ordered]@{
        view = if ($Animate -and $gorge) { 'walkthrough' } else { $Bookmark }
        mode = if ($Animate -and $gorge) { 'gorge-walkthrough' }
               elseif ($Animate) { 'showcase-tour' }
               else { 'static' }
        showcaseTour = $Animate -and -not $gorge
    }
}

function Get-InventoryHash([object[]]$Entries) {
    $json = ConvertTo-Json -InputObject $Entries -Depth 4 -Compress
    $sha256 = [Security.Cryptography.SHA256]::Create()
    try {
        [BitConverter]::ToString($sha256.ComputeHash([Text.Encoding]::UTF8.GetBytes($json))).Replace('-', '')
    } finally {
        $sha256.Dispose()
    }
}

function Test-SamePath([string]$Actual, [string]$Expected) {
    -not [string]::IsNullOrWhiteSpace($Actual) -and
        [IO.Path]::GetFullPath($Actual) -ieq [IO.Path]::GetFullPath($Expected)
}

function Measure-SeriesValues([double[]]$Values) {
    if ($Values.Count -eq 0) { throw 'No series values were available.' }
    foreach ($value in $Values) {
        if (-not [double]::IsFinite($value) -or $value -lt 0) {
            throw 'The timing series contains an invalid value.'
        }
    }
    $sorted = @($Values | Sort-Object)
    $p95Index = [int][Math]::Ceiling($sorted.Count * 0.95) - 1
    [ordered]@{
        count = $sorted.Count
        mean = ($sorted | Measure-Object -Average).Average
        p95 = $sorted[$p95Index]
        max = $sorted[-1]
    }
}

function Get-ShaderHashes([string]$Directory) {
    @(Get-ChildItem -LiteralPath $Directory -File -Recurse | Sort-Object FullName |
        ForEach-Object {
            [ordered]@{ path = [IO.Path]::GetRelativePath($Directory, $_.FullName); sha256 = Get-Hash $_.FullName }
        })
}

function Start-ShowcaseRun([string]$Executable, [string]$Directory, [object]$Launch) {
    Write-Json (Join-Path $Directory 'launch.json') $Launch
    $start = [Diagnostics.ProcessStartInfo]::new($Executable)
    $start.WorkingDirectory = Split-Path -Parent $Executable
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    [void]$start.Environment.Remove('RVX_DX12_DEBUG_QUEUE_REPORT_PATH')
    [void]$start.Environment.Remove('RVX_VULKAN_VALIDATION_REPORT_PATH')
    foreach ($entry in $Launch.environment.GetEnumerator()) { $start.Environment[$entry.Key] = $entry.Value }
    foreach ($argument in $Launch.arguments) { $start.ArgumentList.Add($argument) }
    $timer = [Diagnostics.Stopwatch]::StartNew()
    $Launch.processStartedAtUtc = [DateTimeOffset]::UtcNow.ToString('o')
    $sampleProcess = [Diagnostics.Process]::Start($start)
    try {
        $stdout = $sampleProcess.StandardOutput.ReadToEndAsync()
        $stderr = $sampleProcess.StandardError.ReadToEndAsync()
        if (-not $sampleProcess.WaitForExit(($ReadySeconds + 120) * 1000)) {
            $Launch.timedOut = $true
            $sampleProcess.Kill($true)
            $sampleProcess.WaitForExit()
        }
        $Launch.processExitedAtUtc = [DateTimeOffset]::UtcNow.ToString('o')
        $timer.Stop()
        $Launch.elapsedMs = $timer.Elapsed.TotalMilliseconds
        $Launch.exitCode = $sampleProcess.ExitCode
        $stdout.GetAwaiter().GetResult() | Set-Content -LiteralPath (Join-Path $Directory 'stdout.log')
        $stderr.GetAwaiter().GetResult() | Set-Content -LiteralPath (Join-Path $Directory 'stderr.log')
        Write-Json (Join-Path $Directory 'launch.json') $Launch
    } finally {
        $sampleProcess.Dispose()
    }
    if ($Launch.timedOut -or $Launch.exitCode -ne 0) {
        throw "Showcase run failed (exit $($Launch.exitCode), timed out $($Launch.timedOut)). See $Directory."
    }
}

function Assert-SetupCapture([object]$Trace, [object]$Row) {
    if ($Trace.sequence -ne $Row.sourceFrameSequence -or $Trace.events.Count -eq 0) {
        throw "Unexpected detailed timing sequence on frame $($Row.sourceFrameSequence)."
    }
    $render = 0
    $build = 0
    foreach ($event in $Trace.events) {
        if ($event.scope -cnotin @('phase','feature','pass','record') -or
            [string]::IsNullOrWhiteSpace($event.name) -or
            ($event.ns -isnot [long] -and $event.ns -isnot [int]) -or $event.ns -lt 0 -or
            $event.create -isnot [pscustomobject]) {
            throw 'Invalid setup event in detailed measurements.'
        }
        foreach ($property in $event.create.PSObject.Properties) {
            if ($property.Name -cnotin @('buffer','texture','textureView','sampler','descriptorSet',
                    'descriptorSetLayout','pipelineLayout','graphicsPipeline','computePipeline','shader')) {
                throw "Unexpected resource category $($property.Name)."
            }
            $record = $property.Value
            foreach ($number in @($record.calls, $record.ns, $record.requestedBytes)) {
                if (($number -isnot [long] -and $number -isnot [int]) -or $number -lt 0) {
                    throw 'Invalid resource counters in detailed measurements.'
                }
            }
            if ($record.calls -eq 0 -or ($property.Name -cne 'buffer' -and $record.requestedBytes -ne 0)) {
                throw 'Invalid creation count or requested bytes.'
            }
        }
        if ($event.scope -ceq 'phase' -and $event.name -ceq 'BuildRenderGraph') {
            if ($build -gt 0 -or $event.ns -le 0) { throw 'Expected one active graph build.' }
            $build = $event.ns
        }
        if ($event.scope -ceq 'phase' -and $event.name -ceq 'RenderAcceptedFrame') {
            if ($render -gt 0 -or $event.ns -le 0) { throw 'Expected one active renderer.' }
            $render = $event.ns
        }
    }
    if ($build -eq 0 -or $build -gt $Row.cpuNs.graphBuild -or $render -lt $build -or
        $render -gt $Row.cpuNs.accepted) {
        throw 'Inconsistent render setup scopes.'
    }
}

function Read-FrameTiming([object]$Series, [object]$Report, [object]$Launch) {
    $expectedRunId = $Launch.environment.RVX_VALIDATION_RUN_ID
    if ($Series.schema -cne 'RVX.SampleBenchmarkFrameSeries' -or $Series.schemaVersion -ne 1 -or
        $Series.runId -cne $expectedRunId -or $Series.sample -cne $Launch.scene -or
        $Series.view -cne $Launch.camera.view -or $Series.renderPath -cne $Launch.renderPath -or
        $Series.showcaseProfile -cne $Launch.showcaseProfile -or
        $Series.presentIntervalClock -cne 'render-steady-clock-present-return' -or
        $Series.surfaceGeneration -le 0 -or $Series.warmupFrames -ne $warmupFrames -or
        $Series.requestedMeasuredFrames -ne $measuredFrames -or
        $Series.cpuSampleCount -ne $measuredFrames -or $Series.gpuSampleCount -ne $measuredFrames -or
        $Series.rows.Count -ne $measuredFrames -or
        $Series.rows[-1].sourceFrameSequence -gt $Report.presentedFrameSequence) {
        throw "Incomplete or mismatched frame timings: $expectedRunId."
    }

    $presentValues = [Collections.Generic.List[double]]::new()
    $gpuValues = [Collections.Generic.List[double]]::new()
    $cpuPhases = [ordered]@{}
    foreach ($phase in @('accepted','frameApply','frameBeginAcquire','visibility','prepare','policy','graphBuild','graphCompile',
                         'graphRecord','submit','present')) {
        $cpuPhases[$phase] = [Collections.Generic.List[double]]::new()
    }
    $workloads = [ordered]@{}
    foreach ($counter in @('visibleObjects','opaqueDraws','directionalShadowDraws','localShadowDraws',
                           'gpuSceneAllocationBytes','gpuSceneUploadBytes')) {
        $workloads[$counter] = [Collections.Generic.List[double]]::new()
    }
    $memoryUsage = [Collections.Generic.List[double]]::new()
    $memoryBudget = [Collections.Generic.List[double]]::new()
    $memoryTime = [Collections.Generic.List[double]]::new()
    $memorySupported = $Series.rows[0].memoryQuerySupported
    if ($memorySupported -isnot [bool]) { throw 'Missing memory-budget capability.' }
    $firstSequence = $Series.rows[0].sourceFrameSequence
    $previousCompletion = 0
    $frequency = $Series.rows[0].gpu.timestampFrequency
    $validBits = $Series.rows[0].gpu.timestampValidBits
    if ($firstSequence -le 0 -or $frequency -le 0 -or $validBits -notin (1..64)) {
        throw "Invalid frame or GPU clock identity: $expectedRunId."
    }
    for ($index = 0; $index -lt $measuredFrames; ++$index) {
        $row = $Series.rows[$index]
        $ahead = $row.PSObject.Properties['preparedAhead']
        if (($PrepareAhead -and (!$ahead -or $ahead.Value -isnot [bool] -or !$ahead.Value)) -or
            (!$PrepareAhead -and $null -ne $ahead)) {
            throw "Mismatched preparation path at row $index."
        }
        if ($row.tick -ne ($warmupFrames + 1 + $index) -or
            $row.sourceFrameSequence -ne ($firstSequence + $index) -or
            ($row.presentIntervalNs -isnot [long] -and $row.presentIntervalNs -isnot [int]) -or
            $row.presentIntervalNs -le 0 -or $row.cpuNs.accepted -le 0 -or
            $null -eq $row.gpu -or $row.gpu.completionValue -le $previousCompletion -or
            $row.gpu.timestampFrequency -ne $frequency -or $row.gpu.timestampValidBits -ne $validBits -or
            $row.gpu.elapsedTimestampTicks -le 0 -or $row.gpu.terminalCriticalPathMs -le 0 -or
            -not [double]::IsFinite($row.gpu.terminalCriticalPathMs) -or
            [Math]::Abs($row.gpu.elapsedTimestampTicks * 1000.0 / $frequency -
                $row.gpu.terminalCriticalPathMs) -gt 0.000001) {
            throw "Invalid or discontinuous timing for $expectedRunId at row $index."
        }
        foreach ($phase in $cpuPhases.Keys) {
            $property = $row.cpuNs.PSObject.Properties[$phase]
            if ($null -eq $property -or
                ($property.Value -isnot [long] -and $property.Value -isnot [int]) -or
                $property.Value -lt 0) {
                throw "Invalid CPU phase '$phase' for $expectedRunId at row $index."
            }
            $cpuPhases[$phase].Add($property.Value / 1000000.0)
        }
        $setup = $row.PSObject.Properties['graphSetup']
        if (($null -ne $setup) -ne $Launch.traceSetup) {
            throw "Inconsistent graph setup instrumentation for $expectedRunId at row $index."
        }
        if ($null -ne $setup) { Assert-SetupCapture $setup.Value $row }
        if ($TraceWorker) {
            $worker = $setup.Value.worker
            if ($worker.requested -cne $TraceWorker) { throw 'Worker policy was not applied.' }
            $expectedPriority = if ($TraceWorker -ceq 'default') { -1 } else { 0 }
            [long]$cycles = 0
            foreach ($name in @('apply','prepare','policy','build','record','end')) {
                $point = $worker.points.$name
                if ($point.available -isnot [bool] -or !$point.available -or
                    $point.priority -ne $expectedPriority -or $point.threadCycles -lt $cycles -or
                    $point.group -lt 0 -or $point.processor -lt 0 -or
                    $point.efficiencyClass -lt -1 -or $point.efficiencyClass -gt 255 -or
                    ($TraceWorker -eq 'performance' -and $point.efficiencyClass -lt 0)) {
                    throw "Invalid render worker observation in $expectedRunId at frame $index, $name."
                }
                $cycles = $point.threadCycles
            }
        }
        Assert-DrawSeriesLane $row $Report.renderDiagnostics.renderPolicyExecutedTier
        if ($DeferredInstancing) {
            $work = $row.deferredInstancing
            if (!$work.requested -or !$work.preflightSucceeded -or
                $work.frameSequence -ne $row.sourceFrameSequence -or $work.fallbackBatches -ne 0 -or
                $work.batches -le 0 -or $work.plannedBatches -ne $work.batches -or
                $work.draws -le 0 -or $work.draws -ge $work.instances -or
                $work.instances -ne $work.executedPackets -or $work.plannedPackets -ne $work.executedPackets) {
                throw "Incomplete Deferred Direct batch at row $index in $expectedRunId."
            }
        }
        foreach ($counter in $workloads.Keys) {
            $value = $row.work.$counter
            if ($counter -eq 'opaqueDraws' -and $null -eq $value) { continue }
            if (($value -isnot [long] -and $value -isnot [int]) -or $value -lt 0) {
                throw "Invalid $counter in $expectedRunId at row $index."
            }
            $workloads[$counter].Add($value)
        }
        $memory = $row.PSObject.Properties['deviceLocalMemory']
        if ($row.memoryQuerySupported -isnot [bool] -or $row.memoryQuerySupported -ne $memorySupported -or
            ($null -ne $memory) -ne ($memorySupported -and ($row.sourceFrameSequence % 30) -eq 0)) {
            throw "Missing or unexpected memory observation at row $index."
        }
        if ($null -ne $memory) {
            foreach ($number in @($memory.Value.budgetBytes, $memory.Value.usageBytes, $memory.Value.queryNs)) {
                if (($number -isnot [long] -and $number -isnot [int]) -or $number -lt 0) {
                    throw "Invalid device memory observation at row $index."
                }
            }
            if ($memory.Value.budgetBytes -eq 0) { throw "Memory query failed at row $index." }
            $memoryUsage.Add($memory.Value.usageBytes)
            $memoryBudget.Add($memory.Value.budgetBytes)
            $memoryTime.Add($memory.Value.queryNs / 1000000.0)
        }
        $previousCompletion = $row.gpu.completionValue
        $presentValues.Add($row.presentIntervalNs / 1000000.0)
        $gpuValues.Add($row.gpu.terminalCriticalPathMs)
    }
    $cpuTiming = [ordered]@{}
    foreach ($phase in $cpuPhases.Keys) {
        $cpuTiming[$phase] = Measure-SeriesValues $cpuPhases[$phase].ToArray()
    }
    $present = Measure-SeriesValues $presentValues.ToArray()
    $work = [ordered]@{}
    foreach ($counter in $workloads.Keys) {
        $values = $workloads[$counter]
        $work[$counter] = if ($values.Count) { Measure-SeriesValues $values.ToArray() } else { $null }
    }
    # A longer route may start or end between two 30-frame memory queries.
    $expectedSamples = if ($memorySupported) {
        [Math]::Floor(((($firstSequence - 1) % 30) + $measuredFrames) / 30)
    } else { 0 }
    if ($memoryUsage.Count -ne $expectedSamples) {
        throw "Intermittent memory budget observations for $expectedRunId."
    }
    [ordered]@{
        work = $work
        memoryQuerySupported = $memorySupported
        memoryQueryMs = if ($memoryTime.Count) { Measure-SeriesValues $memoryTime.ToArray() } else { $null }
        deviceLocalUsageBytes = if ($memoryUsage.Count) { Measure-SeriesValues $memoryUsage.ToArray() } else { $null }
        deviceLocalBudgetBytes = if ($memoryBudget.Count) { Measure-SeriesValues $memoryBudget.ToArray() } else { $null }
        presentReturnIntervalMs = $present
        meanFps = 1000.0 / $present.mean
        cpuAcceptedMs = $cpuTiming.accepted
        cpuPhaseMs = $cpuTiming
        gpuTerminalCriticalPathMs = Measure-SeriesValues $gpuValues.ToArray()
        firstMeasuredFrame = $firstSequence
        lastMeasuredFrame = $Series.rows[-1].sourceFrameSequence
    }
}

$Backend = @($Backend | ForEach-Object { $_.ToLowerInvariant() })
$Scenes = @($Scenes | ForEach-Object { $_.ToLowerInvariant() })
$ShowcaseProfile = $ShowcaseProfile.ToLowerInvariant()
if ($Scenes.Count -eq 0 -or $Backend.Count -eq 0 -or
    @($Scenes | Select-Object -Unique).Count -ne $Scenes.Count -or
    @($Backend | Select-Object -Unique).Count -ne $Backend.Count) {
    throw 'Select nonempty, distinct scenes and backends.'
}
if ($View -in @('play','walkthrough')) {
    throw 'Select a static bookmark with -View. Use -Motion for the deterministic tours.'
}
$root = (Resolve-Path (Join-Path $PSScriptRoot '../../..')).Path
$buildPath = if ([IO.Path]::IsPathRooted($BuildDir)) { $BuildDir } else { Join-Path $root $BuildDir }
$build = (Resolve-Path -LiteralPath $buildPath).Path
$cache = Join-Path $build 'CMakeCache.txt'
$exe = Join-Path $build 'Samples/RenderVerseSamples/Release/RenderVerseSamplesCooked.exe'
if (-not (Test-Path -LiteralPath $cache -PathType Leaf) -or -not (Test-Path -LiteralPath $exe -PathType Leaf)) {
    throw 'Build RenderVerseSamplesCooked in a configured Release build tree first.'
}
$commit = & git -c "safe.directory=$($root.Replace('\','/'))" -C $root rev-parse HEAD
if ($LASTEXITCODE -ne 0 -or $commit -cnotmatch '^[0-9a-f]{40}$') { throw 'Cannot identify the repository HEAD.' }
$exeHash = Get-Hash $exe
$shaderRoots = @{}
$shaderHashes = [ordered]@{}
$shaderInventoryHashes = [ordered]@{}
$fixtureDigests = [ordered]@{}
foreach ($api in $Backend) {
    $folder = if ($api -eq 'dx12') { 'DX12' } else { 'Vulkan' }
    $shaderRoots[$api] = if ($DiagnosticShaderRoot) {
        $candidate = if ([IO.Path]::IsPathRooted($DiagnosticShaderRoot)) { $DiagnosticShaderRoot }
                     else { Join-Path $root $DiagnosticShaderRoot }
        (Resolve-Path -LiteralPath $candidate).Path
    } else { Join-Path $build "Tests/Fixtures/Gfx25CandidateShaders/$folder" }
    if (-not (Test-Path -LiteralPath $shaderRoots[$api] -PathType Container)) {
        throw "Build RVXGfx25CandidateCookedShaders$folder first."
    }
    if (!$DiagnosticShaderRoot) {
        $fixtureDigests[$api] = Get-VerifiedShowcaseShaderDigest $root $build 'Release' $folder
    }
    $shaderHashes[$api] = @(Get-ShaderHashes $shaderRoots[$api])
    if ($shaderHashes[$api].Count -eq 0) { throw "No cooked shaders for $api." }
    $shaderInventoryHashes[$api] = Get-InventoryHash $shaderHashes[$api]
}
$packageByScene = @{
    'bistro-showcase' = 'BistroCooked'
    'authored-living-room' = 'AuthoredLivingRoomCooked'
    'roadside-station' = 'RoadsideStationCooked'
    'rainfall-gorge' = 'RainfallGorgeCooked'
}
$catalogHashes = [ordered]@{}
$cameras = [ordered]@{}
$traceContracts = @{}
foreach ($scene in $Scenes) {
    $package = Join-Path (Split-Path -Parent $exe) "Assets/$($packageByScene[$scene])"
    $catalogHashes[$scene] = [ordered]@{
        root = $package
        path = Join-Path $package 'catalog.json'
        sha256 = Get-Hash (Join-Path $package 'catalog.json')
        manifest = Join-Path $package 'renderverse-samples.json'
        manifestSha256 = Get-Hash (Join-Path $package 'renderverse-samples.json')
    }
    $cameras[$scene] = Get-CameraRequest $scene $View $Motion.IsPresent
    $manifest = Get-Content -LiteralPath $catalogHashes[$scene].manifest -Raw | ConvertFrom-Json
    $manifestScene = @($manifest.samples | Where-Object id -CEQ $scene)
    if ($TraceGpuPasses -and $manifestScene.Count -eq 1) {
        $traceContracts[$scene] = $manifestScene[0]
    }
    if ($manifestScene.Count -ne 1 -or $cameras[$scene].view -cnotin $manifestScene[0].cameraBookmarks.id) {
        throw "The staged manifest has no requested bookmark '$($cameras[$scene].view)' for $scene."
    }
}

$studyRoot = if ($TraceGpuPasses) { 'ShowcaseGpuPasses' } else { 'ShowcasePerformance' }
$output = Join-Path $build "$studyRoot/$RunId"
if (Test-Path -LiteralPath $output) { throw "Evidence already exists: $output" }
New-Item -ItemType Directory -Path $output | Out-Null
$warmupFrames = 60
$measuredFrames = $MotionEndTick - $warmupFrames
$readyFrameLimit = if ($PSBoundParameters.ContainsKey('GpuReadyMaxFrames')) {
    $GpuReadyMaxFrames
} else {
    [Math]::Max(2400, $measuredFrames)
}
$pairs = if ($TraceSetup -or $TraceGpuPasses) { 1 } else { 4 }
$summary = [ordered]@{
    schema = 'RVX.ShowcasePerformance'
    schemaVersion = 1
    runId = $RunId
    sourceCommit = $commit
    executableSha256 = $exeHash
    preset = $Preset
    configuration = 'Release'
    showcaseProfile = $ShowcaseProfile
    pipeline = $Pipeline
    renderPath = $RenderPath
    backends = $Backend
    view = $View
    motion = $Motion.IsPresent
    prepareAhead = $PrepareAhead.IsPresent
    cameras = $cameras
    extent = @(2560,1440)
    warmupFrames = $warmupFrames
    measuredFrames = $measuredFrames
    measuredTickRange = @(($warmupFrames + 1),($warmupFrames + $measuredFrames))
    sampleScope = "First $measuredFrames measurements after $warmupFrames warmup frames. Motion results cover only those ticks."
    pairs = $pairs
    traceSetup = $TraceSetup.IsPresent
    workerObservation = $TraceWorker
    deferredInstancing = $DeferredInstancing.IsPresent
    evaluatesRealtimeBudget = !$TraceSetup -and !$TraceGpuPasses -and $ShowcaseProfile -ceq 'realtime'
    presentClock = 'render-steady-clock-present-return'
    memoryScope = 'Device-local driver query every 30th source frame after Present, included in host timing.'
    frameBudgetMs = if ($ShowcaseProfile -eq 'realtime') { 16.67 } else { $null }
    minimumFps = if ($ShowcaseProfile -eq 'realtime') { 60 } else { $null }
    runs = [Collections.Generic.List[object]]::new()
    errors = [Collections.Generic.List[string]]::new()
    shaderHashes = $shaderHashes
    shaderInventoryHashes = $shaderInventoryHashes
    catalogs = $catalogHashes
}

if (!$DiagnosticShaderRoot) { $summary.shaderFixtureSha256 = $fixtureDigests }
if ($TraceGpuPasses) {
    $summary.schema = 'RVX.ShowcaseGpuPassStudy'
    $summary.diagnosticOnly = $true
    $summary.shaderRootOverride = [bool]$DiagnosticShaderRoot
    $summary.queueMode = 'GraphicsOnly'
    $summary.readyLimits = [ordered]@{ maxFrames = $readyFrameLimit; timeoutMs = $ReadySeconds * 1000 }
    $summary.sampleScope = 'GPU timestamps on an isolated graphics queue after each manifest start tick.'
    foreach ($key in @('measuredTickRange','presentClock','memoryScope','frameBudgetMs','minimumFps')) {
        $summary.Remove($key)
    }
}
$identities = @{}
try {
    foreach ($scene in $Scenes) {
        for ($pair = 1; $pair -le $pairs; ++$pair) {
            $order = [string[]]($Backend.Clone())
            if ($pair % 2 -eq 0) { [Array]::Reverse($order) }
            foreach ($api in $order) {
                $label = "$scene-pair-$pair-$api"
                $id = "$RunId-$label"
                $dir = Join-Path $output $label
                New-Item -ItemType Directory -Path $dir | Out-Null
                $reportPath = Join-Path $dir 'sample.json'
                $assessmentPath = Join-Path $dir 'assessment.json'
                $seriesPath = Join-Path $dir 'frames.json'
                $camera = $cameras[$scene]
                $arguments = @('--sample',$scene,'--backend',$api,'--pipeline',$Pipeline,
                    '--showcase-profile',$ShowcaseProfile,'--quality','high','--render-path',$RenderPath,
                    '--width','2560','--height','1440','--view',$camera.view,'--cooked-shader-root',$shaderRoots[$api],
                    '--smoke','--no-validation','--wait-ready','--report',$reportPath,
                    '--ready-timeout-ms',"$($ReadySeconds * 1000)",'--ready-max-frames',"$readyFrameLimit")
                if ($TraceGpuPasses) {
                    $startTick = $traceContracts[$scene].captureTicks[0]
                    $arguments += @('--capture-tick',"$startTick",'--frames',"$startTick",
                        '--showcase-gpu-pass-report',(Join-Path $dir 'gpu-passes.json'))
                } else {
                    $arguments += @('--frames',"$measuredFrames",
                        '--assessment-profile','benchmark','--assessment-report',$assessmentPath,
                        '--benchmark-frame-series',$seriesPath)
                }
                if ($camera.showcaseTour) { $arguments += '--showcase-tour' }
                if ($BorderlessWindow) { $arguments += '--borderless-window' }
                if ($DeferredInstancing) { $arguments += '--deferred-instancing' }
                $launch = [ordered]@{
                    executable = $exe
                    executableSha256 = $exeHash
                    scene = $scene
                    backend = $api
                    camera = $camera
                    showcaseProfile = $ShowcaseProfile
                    pipeline = $Pipeline
                    renderPath = $RenderPath
                    traceSetup = $TraceSetup.IsPresent
                    measuredTickRange = if ($TraceGpuPasses) {
                        @(($startTick + $warmupFrames + 1),($startTick + $warmupFrames + $measuredFrames))
                    } else { $summary.measuredTickRange }
                    shaderRoot = $shaderRoots[$api]
                    shaderInventorySha256 = $shaderInventoryHashes[$api]
                    catalogSha256 = $catalogHashes[$scene].sha256
                    manifestSha256 = $catalogHashes[$scene].manifestSha256
                    arguments = $arguments
                    environment = [ordered]@{
                        RVX_SHOWCASE_PREPARE_AHEAD = if ($PrepareAhead) { '1' } else { '0' }
                        RVX_SHOWCASE_SETUP_TIMING = if ($TraceSetup) { '1' } else { '0' }
                        RVX_SHOWCASE_WORKER_OBSERVATION = if ($TraceWorker) { $TraceWorker } else { '' }
                        RVX_VALIDATION_RUN_ID = $id
                        RVX_VALIDATION_SOURCE_COMMIT = $commit
                        RVX_VALIDATION_PRESET = $Preset
                    }
                    startedAtUtc = [DateTimeOffset]::UtcNow.ToString('o')
                    elapsedMs = $null
                    exitCode = $null
                    timedOut = $false
                }
                try {
                    if ((Get-Hash $exe) -cne $exeHash) { throw 'The Release executable changed during the study.' }
                    Start-ShowcaseRun $exe $dir $launch
                    if (Select-String -LiteralPath @((Join-Path $dir 'stdout.log'), (Join-Path $dir 'stderr.log')) `
                            -Pattern '\[(RHI|CORE|RENDER)\]\s+\[(error|critical)\]' -Quiet) {
                        throw 'Runtime errors invalidate this timing series. See the host logs.'
                    }
                    $report = Get-Content -LiteralPath $reportPath -Raw | ConvertFrom-Json
                    if ($TraceGpuPasses) {
                        if ($report.readiness.waitRequested -isnot [bool] -or
                            !$report.readiness.waitRequested -or
                            $report.readiness.maximumFrames -isnot [long] -or
                            $report.readiness.maximumFrames -ne $summary.readyLimits.maxFrames -or
                            $report.readiness.timeoutMs -isnot [long] -or
                            $report.readiness.timeoutMs -ne $summary.readyLimits.timeoutMs) {
                            throw "Effective GPU readiness limits differ from the requested values for $id."
                        }
                        $run = Read-ShowcaseGpuPassTrace -Directory $dir -Launch $launch -Report $report `
                            -Catalog $catalogHashes[$scene] -Manifest $traceContracts[$scene] `
                            -Python $PythonExe -Profile $ShowcaseProfile -PresetName $Preset
                        $summary.runs.Add($run)
                        continue
                    }
                    $assessment = Get-Content -LiteralPath $assessmentPath -Raw | ConvertFrom-Json
                    $series = Get-Content -LiteralPath $seriesPath -Raw | ConvertFrom-Json
                    $fingerprint = $assessment.metadata.fingerprint
                    $configurationTokens = $fingerprint.renderConfiguration.Split('|')
                    if (('deferred-instancing=on' -cin $configurationTokens) -ne $DeferredInstancing.IsPresent) {
                        throw "Requested Direct instancing mode did not match the launch: $id."
                    }
                    $tourProperty = $report.PSObject.Properties['showcaseTour']
                    $reportedShowcaseTour = $null -ne $tourProperty -and
                        $tourProperty.Value -is [bool] -and $tourProperty.Value
                    if ($report.schemaId -cne 'RVX.SampleReport' -or
                        -not $report.pass -or -not $report.assessment.pass -or -not $report.readiness.ready -or
                        $reportedShowcaseTour -ne $camera.showcaseTour -or
                        -not (Test-SamePath $report.assessment.reportPath $assessmentPath) -or
                        $report.validationRunId -cne $id -or $report.sampleName -cne $scene -or
                        $report.requestedBackend -cne $api -or $report.backend -cne $api -or
                        $report.width -ne 2560 -or $report.height -ne 1440 -or $report.quality -cne 'high' -or
                        $report.showcaseProfile -cne $ShowcaseProfile -or
                        $report.requestedRenderPath -cne $RenderPath -or $report.actualRenderPath -cne $RenderPath -or
                        -not $report.runtimeComposition.runtimeOnlyComposition -or
                        -not $report.runtimeComposition.qualifiedCookedShaderProvider -or
                        -not $report.runtimeComposition.cookedResourcePolicy -or
                        $report.runtimeComposition.sourceShaderFallbackEnabled -or
                        -not (Test-SamePath $report.runtimeComposition.cookedShaderRoot $launch.shaderRoot) -or
                        -not (Test-SamePath $report.runtimeComposition.cookedResourceRoot $catalogHashes[$scene].root) -or
                        $report.frameCount -lt ($warmupFrames + $measuredFrames) -or
                        @($report.fallbackReasons).Count -ne 0 -or
                        $assessment.schema -cne 'RVX.FrameworkAssessmentReport' -or
                        $assessment.schemaVersion -ne 2 -or
                        $fingerprint.sampleId -cne $scene -or $fingerprint.backend -cne $api -or
                        $fingerprint.device -notmatch '^NVIDIA GeForce RTX 4070 Ti\|[^\s|].*$' -or
                        $fingerprint.device -match '\|driver-unavailable$' -or
                        -not $fingerprint.renderConfiguration.StartsWith("$Pipeline|$RenderPath|high|2560x1440|", [StringComparison]::Ordinal) -or
                        "view=$($camera.view)" -cnotin $configurationTokens -or
                        'validation=off' -cnotin $configurationTokens -or
                        'assessment-profile=benchmark' -cnotin $configurationTokens -or
                        "sample-manifest-sha256=$($launch.manifestSha256.ToLowerInvariant())" -cnotin $configurationTokens -or
                        -not (Test-SamePath $report.catalogPath $catalogHashes[$scene].path) -or
                        (Get-Hash $report.catalogPath) -cne $launch.catalogSha256 -or
                        (Get-Hash $catalogHashes[$scene].manifest) -cne $launch.manifestSha256) {
                        throw 'The sample report did not confirm the requested device, settings and execution.'
                    }
                    if ($camera.mode -ceq 'gorge-walkthrough') {
                        $tourProgress = @($report.resourceDiagnostics | Where-Object {
                            $_ -cmatch '^Gorge tour elapsed seconds=[0-9]+(?:\.[0-9]+)?$'
                        })
                        if ($tourProgress.Count -ne 1 -or
                            [double]::Parse(($tourProgress[0] -csplit '=', 2)[1],
                                [Globalization.CultureInfo]::InvariantCulture) -le 0) {
                            throw 'The Gorge report did not confirm walkthrough camera movement.'
                        }
                    }
                    $diag = $report.renderDiagnostics
                    Assert-DrawLane $diag $RenderPath
                    Assert-DrawLighting $diag.ambientOcclusionActualExecution $diag.postProcessActualExecution
                    $key = "$scene/$api"
                    $identity = @($fingerprint.sampleRevision, $fingerprint.engineBuild,
                        $fingerprint.device, $fingerprint.assetSet, $fingerprint.renderConfiguration,
                        $camera.mode, $ShowcaseProfile, $diag.renderPolicyExecutedTier) -join '|'
                    if ($identities.ContainsKey($key) -and $identity -cne $identities[$key]) {
                        throw 'The sample configuration or driver changed between repetitions.'
                    }
                    $identities[$key] = $identity
                    $timing = Read-FrameTiming $series $report $launch
                    $meetsBudget = if ($summary.evaluatesRealtimeBudget) {
                        $timing.meanFps -ge $summary.minimumFps -and
                        $timing.presentReturnIntervalMs.p95 -le $summary.frameBudgetMs
                    } else { $null }
                    $summary.runs.Add([ordered]@{
                        scene = $scene
                        pair = $pair
                        backend = $api
                        pipeline = $Pipeline
                        renderPath = $RenderPath
                        executedTier = $diag.renderPolicyExecutedTier
                        finalIndirectOpaqueBatches = $diag.gpuDrivenOpaqueIndirectBatchCount
                        device = $fingerprint.device
                        camera = $camera
                        measuredTickRange = $launch.measuredTickRange
                        artifacts = $label
                        launchSha256 = Get-Hash (Join-Path $dir 'launch.json')
                        reportSha256 = Get-Hash $reportPath
                        assessmentSha256 = Get-Hash $assessmentPath
                        frameSeriesSha256 = Get-Hash $seriesPath
                        timings = $timing
                        finalVisibleObjects = $diag.visibleObjectCount
                        finalOpaqueDraws = if ($diag.opaqueExecutedDrawCountAvailable) { $diag.opaqueExecutedDrawCount } else { $null }
                        finalGpuSceneAllocationBytes = $diag.gpuSceneAllocationBytes
                        finalGpuSceneUploadBytes = $diag.gpuSceneFrameUploadBytes
                        meetsBudget = $meetsBudget
                    })
                    if ($summary.evaluatesRealtimeBudget -and -not $meetsBudget) {
                        $summary.errors.Add("$label missed the real-time FPS or P95 presentation budget.")
                    }
                } catch {
                    $summary.errors.Add("$label failed: $($_.Exception.Message)")
                    # Repeating a broken run cannot make a complete pair.
                    # Retain the failed launch and all completed series. A
                    # measured budget miss still collects all four pairs.
                    throw "Stopped after an invalid run: $label."
                }
            }
        }
    }
    if ((Get-Hash $exe) -cne $exeHash) { throw 'The Release executable changed during the study.' }
    foreach ($api in $Backend) {
        if (!$DiagnosticShaderRoot) {
            $folder = if ($api -eq 'dx12') { 'DX12' } else { 'Vulkan' }
            if ((Get-VerifiedShowcaseShaderDigest $root $build 'Release' $folder) -cne $fixtureDigests[$api]) {
                throw "Shader inputs changed for $api during the study."
            }
        }
        $before = ConvertTo-Json -InputObject $shaderHashes[$api] -Depth 4 -Compress
        $after = ConvertTo-Json -InputObject @(Get-ShaderHashes $shaderRoots[$api]) -Depth 4 -Compress
        if ($before -cne $after) { throw "The $api shaders changed during the study." }
    }
    foreach ($entry in $catalogHashes.Values) {
        if ((Get-Hash $entry.path) -cne $entry.sha256 -or
            (Get-Hash $entry.manifest) -cne $entry.manifestSha256) {
            throw 'A staged asset catalog or scene manifest changed during the study.'
        }
    }
} catch {
    $summary.errors.Add($_.Exception.Message)
} finally {
    $summary.passed = $summary.errors.Count -eq 0 -and $summary.runs.Count -eq ($Scenes.Count * $Backend.Count * $pairs)
    $summaryPath = Join-Path $output 'summary.json'
    Write-Json $summaryPath $summary
}
if (-not $summary.passed) { throw "Showcase performance criteria were unmet. See $summaryPath." }
Write-Output $summaryPath
