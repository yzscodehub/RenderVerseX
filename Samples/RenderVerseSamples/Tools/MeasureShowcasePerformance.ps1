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
    [ValidateSet('diffuse','lit')][string]$SceneGI,
    [ValidatePattern('\A[1-8]\z')][string]$SceneGISamples = '1',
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
    [ValidateRange(512,10000)][int]$GpuReadyMaxFrames,
    [ValidateSet('alpha','compare')][string]$SceneGIMask,
    [switch]$SceneGIProbes,
    [switch]$SceneGIMaskAudit,
    # One normal-queue launch for an externally interleaved optical study.
    # The default qualification path still runs all four repetitions.
    [switch]$SceneGIComparisonRound,
    [ValidateSet('verify','trace')][string]$SceneGIScreen,
    [switch]$SceneGIGather,
    [ValidateSet('source','fill','verify','reuse')][string]$SceneGISurface,
    [ValidateSet('source','fill','verify','reuse')][string]$SceneGIRadiance,
    [ValidateSet('observe','reuse')][string]$SceneGIAdaptive,
    # Native UHD is a separate fixed-camera Cinematic measurement.
    [switch]$CinematicUHD,
    # Explicit companion for the ordinary 2K benchmark. No GPU readback of compacted indices.
    [string]$VirtualGeometryDescriptor
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ShowcaseSubmissionEvidence.ps1')
. (Join-Path $PSScriptRoot 'SceneGIEvidence.ps1')
$mixedGeometry = $PSBoundParameters.ContainsKey('VirtualGeometryDescriptor')
if ($mixedGeometry -and (
    [string]::IsNullOrWhiteSpace($VirtualGeometryDescriptor) -or $CinematicUHD -or
    $Backend.Count -ne 1 -or $Scenes.Count -ne 1 -or $Scenes[0] -notin 'rainfall-gorge','bistro-showcase' -or
    $ShowcaseProfile -ne 'realtime' -or $Pipeline -ne 'deferred' -or $RenderPath -ne 'direct' -or
    $View -cne 'hero' -or $SceneGI -ne 'diffuse' -or $SceneGISamples -cne '1' -or
    $PSBoundParameters.ContainsKey('MotionEndTick') -or $PrepareAhead -or $TraceSetup -or $TraceWorker -or
    $TraceGpuPasses -or $PSBoundParameters.ContainsKey('GpuReadyMaxFrames') -or $DiagnosticShaderRoot -or
    $DeferredInstancing -or $SceneGIComparisonRound -or $SceneGIMask -or $SceneGIProbes -or
    $SceneGIMaskAudit -or $SceneGIScreen -or $SceneGIGather -or $SceneGISurface -or $SceneGIRadiance -or
    $SceneGIAdaptive)) {
    throw 'VirtualGeometryDescriptor requires one Gorge or Bistro backend and Realtime High Deferred Direct Hero diffuse 1 spp without diagnostics or overrides.'
}
if ($CinematicUHD -and (
    $ShowcaseProfile -ne 'cinematic' -or $Pipeline -ne 'deferred' -or $RenderPath -ne 'direct' -or
    $View -cne 'hero' -or $SceneGI -ne 'lit' -or $SceneGISamples -cne '2' -or
    $Motion -or $PSBoundParameters.ContainsKey('MotionEndTick') -or $PrepareAhead -or
    $TraceSetup -or $TraceWorker -or $TraceGpuPasses -or $PSBoundParameters.ContainsKey('GpuReadyMaxFrames') -or
    $DiagnosticShaderRoot -or $DeferredInstancing -or $SceneGIComparisonRound -or
    $SceneGIMask -or $SceneGIProbes -or $SceneGIMaskAudit -or $SceneGIScreen -or $SceneGIGather -or
    $SceneGISurface -or $SceneGIRadiance -or $SceneGIAdaptive)) {
    throw 'CinematicUHD requires static Hero, Cinematic High Deferred Direct and SceneGI lit 2 spp without diagnostics or overrides.'
}
$timingWidth = if ($CinematicUHD) { 3840 } else { 2560 }
$timingHeight = if ($CinematicUHD) { 2160 } else { 1440 }
if ($SceneGI) {
    if ($Pipeline -ne 'deferred' -or $DiagnosticShaderRoot) {
        throw 'SceneGI requires Deferred and the standard shader package.'
    }
    if ($TraceGpuPasses -and ($SceneGI -ne 'diffuse' -or $SceneGISamples -cne '1' -or
        $ShowcaseProfile -ne 'realtime' -or $RenderPath -ne 'direct' -or $View -in 'walkthrough','play')) {
        throw 'SceneGI GPU pass diagnostics require fixed-view Realtime Direct diffuse 1 spp.'
    }
    $SceneGI = $SceneGI.ToLowerInvariant()
} elseif ($PSBoundParameters.ContainsKey('SceneGISamples')) {
    throw 'SceneGISamples requires SceneGI.'
}
if ($SceneGISurface) { $SceneGISurface = $SceneGISurface.ToLowerInvariant() }
if ($SceneGIRadiance) { $SceneGIRadiance = $SceneGIRadiance.ToLowerInvariant() }
if ($SceneGIAdaptive) { $SceneGIAdaptive = $SceneGIAdaptive.ToLowerInvariant() }
$samplingFlags = Resolve-SceneGISampling $SceneGI $SceneGISamples $ShowcaseProfile $SceneGIMask `
    $SceneGIProbes.IsPresent $SceneGIMaskAudit.IsPresent $true $SceneGIScreen $RenderPath $SceneGIGather.IsPresent `
    $SceneGISurface $TraceGpuPasses.IsPresent $SceneGIRadiance $SceneGIAdaptive
if ($SceneGIComparisonRound -and
    ($SceneGI -cne 'diffuse' -or $SceneGISamples -cne '1' -or $ShowcaseProfile -ne 'realtime' -or
     $Backend.Count -ne 1 -or $Scenes.Count -ne 1 -or $RenderPath -ne 'direct' -or
     !$Motion -or $PrepareAhead -or $TraceSetup -or $TraceGpuPasses -or $DeferredInstancing -or $TraceWorker)) {
    throw 'SceneGIComparisonRound needs one normal-queue Direct Realtime diffuse 1 spp motion group.'
}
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

function Get-GeometryTimingInput([string]$Path, [string]$Scene) {
    $descriptor = (Get-Item -LiteralPath $Path -Force -ErrorAction Stop)
    if ($descriptor -isnot [IO.FileInfo] -or !$descriptor.Length -or $descriptor.Length -gt 4096) {
        throw 'Invalid virtual geometry descriptor size.'
    }
    $text = [IO.File]::ReadAllText($descriptor.FullName)
    $doc = [System.Text.Json.JsonDocument]::Parse($text, [System.Text.Json.JsonDocumentOptions]::new())
    try {
        $data = $doc.RootElement
        $names = @($data.EnumerateObject() | ForEach-Object Name)
        $index = if ($Scene -ceq 'rainfall-gorge') { 214 } elseif ($Scene -ceq 'bistro-showcase') { 239 }
        if ($names.Count -ne 8 -or $null -eq $index -or $data.GetProperty('scene').GetString() -cne $Scene -or
            $data.GetProperty('meshIndex').GetInt32() -ne $index -or
            $data.GetProperty('maxResidentPages').GetInt32() -ne 12 -or
            $data.GetProperty('maxInFlight').GetInt32() -ne 4) {
            throw 'Wrong virtual geometry scene, selection or page limits.'
        }
        foreach ($key in 'modelDigest','meshDigest','directoryDigest','pagesSha256') {
            $value = $data.GetProperty($key).GetString()
            if ($value -cnotmatch '\A[0-9a-f]{64}\z' -or $value -ceq ('0'*64)) {
                throw "Invalid virtual geometry digest: $key"
            }
        }
        $pages = Join-Path $descriptor.DirectoryName 'geometry.rvpages'
        $selection = [ordered]@{
            descriptor = $descriptor.FullName
            descriptorSha256 = (Get-Hash $descriptor.FullName).ToLowerInvariant()
            pages = $pages
            pagesSha256 = $data.GetProperty('pagesSha256').GetString()
            meshIndex = $index
            renderBudgetMiB = 4096
        }
        if ($text -cne [IO.File]::ReadAllText($descriptor.FullName)) { throw 'Changed virtual geometry descriptor.' }
        Assert-GeometryTimingInput $selection
        return $selection
    } finally { $doc.Dispose() }
}

function Assert-GeometryTimingInput($Selection) {
    foreach ($key in 'descriptor','pages') {
        $item = Get-Item -LiteralPath $Selection.$key -Force -ErrorAction Stop
        if ($item -isnot [IO.FileInfo] -or !$item.Length -or
            ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -or
            (Get-Hash $item.FullName).ToLowerInvariant() -cne $Selection.($key+'Sha256')) {
            throw "Changed virtual geometry input: $key"
        }
    }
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

function Assert-ShowcaseTimingExtent($Report, $Launch, $Configuration, [int]$Width, [int]$Height) {
    $prefix = "$($Launch.pipeline)|$($Launch.renderPath)|high|${Width}x${Height}|"
    if ($Configuration -isnot [string] -or !$Configuration.StartsWith($prefix, [StringComparison]::Ordinal)) {
        throw 'Unexpected benchmark extent or render configuration.'
    }
    foreach ($axis in 'width','height') {
        $expected = if ($axis -ceq 'width') { $Width } else { $Height }
        $option = "--$axis"
        $index = [Array]::IndexOf($Launch.arguments, $option)
        if ($index -lt 0 -or $index + 1 -ge $Launch.arguments.Count -or
            @($Launch.arguments -eq $option).Count -ne 1 -or
            $Launch.arguments[$index+1] -cne "$expected" -or
            ($Report.$axis -isnot [long] -and $Report.$axis -isnot [int]) -or $Report.$axis -ne $expected) {
            throw "Unexpected benchmark extent for $axis."
        }
    }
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
    if ($Launch.Contains('sceneGI')) {
        # The explicit launch record is the sole source of experimental controls.
        foreach ($key in @($start.Environment.Keys)) {
            if ($key -like 'RVX_*') { [void]$start.Environment.Remove($key) }
        }
    }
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

function Get-SceneGITimingHashes([string]$Directory, [switch]$GraphicsOnly, [switch]$IncludeSummary) {
    $hashes = [ordered]@{}
    $names = @('launch.json','sample.json','stdout.log','stderr.log')
    if ($GraphicsOnly) {
        foreach ($other in 'assessment.json','frames.json') {
            if (Test-Path -LiteralPath (Join-Path $Directory $other)) { throw 'Mixed SceneGI timing artifacts.' }
        }
        $names += 'gpu-passes.json'
        if ($IncludeSummary) { $names += 'gpu-summary.json' }
    } else {
        if ($IncludeSummary -or (Test-Path -LiteralPath (Join-Path $Directory 'gpu-passes.json'))) {
            throw 'Mixed SceneGI timing artifacts.'
        }
        $names += @('assessment.json','frames.json')
    }
    foreach ($name in $names) {
        $path = Join-Path $Directory $name
        $item = Get-Item -LiteralPath $path -ErrorAction Stop
        if ($item.PSIsContainer -or ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw "Missing or redirected SceneGI artifact $path"
        }
        $hashes[$name] = Get-Hash $path
    }
    return $hashes
}

function Assert-SceneGIFlags($Record, [bool]$Expected, [string[]]$Keys) {
    foreach ($key in $Keys) {
        if ($Record.$key -isnot [bool] -or $Record.$key -ne $Expected) { throw "Invalid SceneGI flag $key" }
    }
}

function Assert-SceneGIUInt($Value, [string]$Name, [uint64]$Minimum = 0, [uint64]$Maximum = [uint32]::MaxValue) {
    if (($Value -isnot [long] -and $Value -isnot [bigint] -and $Value -isnot [uint64]) -or
        $Value -lt $Minimum -or $Value -gt $Maximum) { throw "SceneGI integer out of range: $Name" }
}

function Assert-MixedGeometryFrame($Row) {
    $lane = $Row.submission
    if ($lane.selectedTier -cne 'Direct' -or $lane.executedTier -cne 'Direct' -or
        $lane.tierFallbackReason -cne 'None' -or $null -ne $Row.work.opaqueDraws) {
        throw 'Mixed geometry needs the Direct tier and an unknown total opaque draw count.'
    }
    Assert-SceneGIUInt $lane.directOpaqueDraws 'directOpaqueDraws' 1
    Assert-SceneGIUInt $lane.indirectOpaqueBatches 'indirectOpaqueBatches' 0 0
    Assert-SceneGIUInt $lane.indirectSourcePackets 'indirectSourcePackets' 0 0
    Assert-SceneGIUInt $lane.virtualGeometryBatches 'virtualGeometryBatches' 1 1
    Assert-SceneGIUInt $lane.virtualGeometryCommands 'virtualGeometryCommands' 1
}

function Assert-MixedGeometryBudget($Diagnostics) {
    $capacity = 4096L * 1MB
    $metrics = 'io','decoded','queued','staging','resident','retiring'
    $classes = 'geometry','lighting','shadow','texture'
    $counters = 'estimatedDeviceUploads','queriedDeviceUploads','deferredUploads','poolReserveSkips'
    $live = $Diagnostics.workBudget
    foreach ($phase in 'workBudget','shutdownWorkBudget') {
        $budget = $Diagnostics.$phase
        $shutdown = $phase -ceq 'shutdownWorkBudget'
        Assert-SceneGIFlags $budget $true @('enabled')
        Assert-SceneGIUInt $budget.schemaVersion 'work schema' 1 1
        Assert-SceneGIUInt $budget.epoch 'work epoch' 1 ([uint64]::MaxValue)
        Assert-SceneGIUInt $budget.peakDevice 'peakDevice' 1 $capacity
        Assert-SceneGIUInt $budget.activeLeases 'activeLeases' 0 ([uint64]::MaxValue)
        foreach ($k in 'io','decoded','queued','staging','device') {
            Assert-SceneGIUInt $budget.limits.$k "limits.$k" $capacity $capacity
        }
        foreach ($k in 'deniedUploads','poolRejections') { Assert-SceneGIUInt $budget.$k $k 0 0 }
        foreach ($k in $counters) { Assert-SceneGIUInt $budget.$k $k $live.$k ([uint64]::MaxValue) }
        foreach ($k in 'poolRequirementBytes','poolEstimatedBytes') { Assert-SceneGIUInt $budget.$k $k 0 $capacity }
        $pool = $budget.poolRequirementBytes + $budget.poolEstimatedBytes
        $used = $budget.used
        $peak = $budget.peak
        $byClass = $budget.byClass
        if (@($byClass.PSObject.Properties).Count -ne $classes.Count) { throw 'Wrong render budget classes.' }
        $total = 0L
        $charged = @{}
        foreach ($k in $metrics) {
            Assert-SceneGIUInt $used.$k "used.$k" 0 $capacity
            Assert-SceneGIUInt $peak.$k "peak.$k" $used.$k $capacity
            $sum = 0L
            foreach ($group in $classes) {
                Assert-SceneGIUInt $byClass.$group.$k "$group.$k" 0 $used.$k
                $sum += $byClass.$group.$k
                if ($byClass.$group.$k) { $charged[$group] = $true }
            }
            if ($sum -ne $used.$k -or $peak.$k -lt $live.peak.$k) { throw "Inconsistent render budget for $k." }
            $total += $used.$k
        }
        if ($budget.epoch -ne $live.epoch -or $budget.peakDevice -lt $live.peakDevice -or
            $budget.activeLeases -lt $charged.Count -or $budget.activeLeases -gt $total -or
            $used.staging + $used.resident + $used.retiring -gt $budget.peakDevice -or
            $peak.staging + $peak.resident + $peak.retiring -lt $budget.peakDevice -or
            $peak.staging -gt $budget.peakDevice -or $peak.resident -gt $budget.peakDevice -or
            $peak.retiring -gt $budget.peakDevice -or $pool -gt $used.resident -or
            $byClass.lighting.resident + $byClass.shadow.resident -gt $pool) {
            throw "Inconsistent device accounting in $phase."
        }
        # The transient page-index and command buffers are themselves charged to Geometry.
        # Do not add all Geometry bytes to the pool a second time.
        if ($shutdown) {
            if ($total -or $budget.activeLeases -or $pool) { throw 'Render work reservations survived shutdown.' }
        } elseif (!$budget.activeLeases -or !$pool -or $pool -ge $used.resident -or !$peak.queued -or !$peak.staging -or
                  !($budget.estimatedDeviceUploads + $budget.queriedDeviceUploads) -or
                  !$byClass.geometry.resident) {
            throw 'Missing live geometry, pool or upload accounting.'
        }
    }
    $tables = $Diagnostics.gpuSceneBudget
    foreach ($k in 'residentBytes','stagingBytes','estimatedResidentBytes','estimatedStagingBytes') {
        Assert-SceneGIUInt $tables.$k $k 0 $capacity
    }
    Assert-SceneGIUInt $tables.rejections 'GPUScene rejections' 0 0
    if (!$tables.residentBytes -or $tables.residentBytes -lt $Diagnostics.gpuSceneAllocationBytes -or
        $tables.residentBytes -gt $live.byClass.geometry.resident -or $tables.stagingBytes -gt $live.byClass.geometry.staging -or
        $tables.estimatedResidentBytes -gt $tables.residentBytes -or $tables.estimatedStagingBytes -gt $tables.stagingBytes) {
        throw 'Inconsistent GPUScene geometry accounting.'
    }
}

function Assert-MixedGeometryReport($Report, $Last, $Selection) {
    $d = $Report.renderDiagnostics
    Assert-MixedGeometryFrame $Last
    Assert-SceneGIFlags $d $true @('virtualGeometryRequested','opaqueExecutionCompleted','opaqueMaterialBindingsAvailable',
        'renderPolicyRequestAvailable','renderPolicyPlanAvailable','renderPolicyReportAvailable')
    Assert-SceneGIFlags $d $false @('gpuDrivenEnabled','gpuDrivenOpaqueIndirectRequested','gpuDrivenOpaqueIndirectEligible',
        'gpuDrivenOpaqueIndirectSubmitted','opaqueExecutedDrawCountAvailable','materialUsedFallback')
    foreach ($k in 'gpuDrivenOpaqueIndirectBatchCount','gpuDrivenOpaqueSubmittedSourcePacketCount',
                   'gpuDrivenOpaqueIndirectDrawUpperBound','opaqueExecutedDrawCount','opaqueMaterialFallbackBindingCount') {
        Assert-SceneGIUInt $d.$k $k 0 0
    }
    foreach ($k in 'renderPolicyRequestFrameSequence','renderPolicyPlanFrameSequence','renderPolicyReportFrameSequence') {
        Assert-SceneGIUInt $d.$k $k $Last.sourceFrameSequence $Last.sourceFrameSequence
    }
    $direct = $Last.submission.directOpaqueDraws
    $commands = $Last.submission.virtualGeometryCommands
    Assert-SceneGIUInt $d.gpuDrivenOpaqueDirectDrawCount 'Direct subset' $direct $direct
    Assert-SceneGIUInt $d.virtualGeometryBatchCount 'geometry batches' 1 1
    Assert-SceneGIUInt $d.virtualGeometryCommandCount 'geometry commands' $commands $commands
    if ($d.renderPolicyExecutionStatus -cne 'Completed' -or $d.renderPolicyTierFallbackReason -cne 'None' -or
        $d.renderPolicySelectedTier -cne 'Direct' -or $d.renderPolicyExecutedTier -cne 'Direct' -or
        $d.renderPolicyRequestedMode -cne 'ForceDisabled' -or $d.gpuDrivenRequestedMode -cne 'ForceDisabled' -or
        $d.virtualGeometryDiagnostic -isnot [string] -or $d.virtualGeometryDiagnostic -or $null -ne $d.virtualGeometry -or
        $d.PSObject.Properties['virtualGeometryBinding'] -or $d.PSObject.Properties['geometrySurfaces']) {
        throw 'Wrong mixed geometry policy, fallback or capture-only evidence.'
    }
    $model = @($Report.assets | Where-Object id -CEQ $Report.assetId)
    $source = Get-Content -LiteralPath $Selection.descriptor -Raw | ConvertFrom-Json
    if ($model.Count -ne 1 -or $model[0].observedContentIdentity.digest -cne $source.modelDigest) {
        throw 'Virtual geometry descriptor is not for the loaded cooked model.'
    }
    # The last receipt binds the two compute passes. No capture passes belong in this series.
    $owners = $d.sceneGIExecutionReceipt.features
    $geometry = @($owners | Where-Object featureId -EQ 4)
    if ($geometry.Count -ne 1 -or $geometry[0].phase -cne 'geometry') {
        throw 'Missing geometry pass owner.'
    }
    $names = $geometry[0].graphPassNames
    $cull = [Array]::IndexOf($names, 'VirtualGeometryCullLeaves')
    $compact = [Array]::IndexOf($names, 'VirtualGeometryCompactTriangles')
    $gbuffer = [Array]::IndexOf($names, 'GBufferPass')
    if ($cull -lt 0 -or $compact -le $cull -or $gbuffer -le $compact -or
        @($names -ceq 'GBufferPass').Count -ne 1 -or
        @($owners.graphPassNames -clike 'VirtualGeometry*').Count -ne 2) {
        throw 'Missing, reordered or instrumented virtual geometry passes.'
    }
    Assert-MixedGeometryBudget $d
}

function Assert-SceneGIOwners($Receipt, [bool]$Screen, $Trace, [long]$Frame, [bool]$Shared = $false, [bool]$Gather = $false) {
    if ($Receipt.features -isnot [array] -or $Receipt.diagnostic -isnot [string] -or $Receipt.diagnostic) {
        throw 'Invalid SceneGI feature inventory'
    }
    $expected = @{
        13 = @('DiffuseGICounterClear','RayTracedDiffuseGI','DiffuseGISpatial1','DiffuseGISpatial2',
               'DiffuseGITemporalResolve','DiffuseGIReplacement','DiffuseGIDiagnosticReadback')
        9 = @()
    }
    if ($Gather) {
        if ($Shared) { throw 'Unexpected SceneGI gather request with probe selection' }
        $expected[13] = @('DiffuseGICounterClear','DiffuseGIProbePlan8','RayTracedDiffuseGI',
                          'DiffuseGIProbeGather8') + $expected[13][2..6]
    } elseif ($Shared) {
        $expected[13] = @('DiffuseGICounterClear','DiffuseGIProbeSelection') + $expected[13][1..6]
    }
    if ($Screen -ne ($null -ne $Trace)) { throw 'Unexpected SceneGI SSR state' }
    if ($Screen) {
        Assert-SceneGIFlags $Trace $true @('presented','graphExecutionFinalized','executed','hiZBuilt','traceScheduled')
        Assert-SceneGIUInt $Trace.frameSequence 'SSR frame' $Frame $Frame
        Assert-SceneGIUInt $Trace.hiZMipCount 'native 2K SSR mips' 12 12
        Assert-SceneGIUInt $Trace.hiZPassCount 'Hi-Z passes' $Trace.hiZMipCount $Trace.hiZMipCount
        Assert-SceneGIUInt $Trace.tracePassCount 'SSR trace' 1 1
        Assert-SceneGIUInt $Trace.resolvePassCount 'SSR resolve' 1 1
        $expected[9] = @('SSRHiZBase') + @('SSRHiZReduce') * ($Trace.hiZMipCount - 1) +
            @('SSRHiZTrace','SSRProbeIBLResolve')
    }
    $seen = @{}
    foreach ($item in $Receipt.features) {
        Assert-SceneGIUInt $item.featureId 'feature' 1
        $owner = [int]$item.featureId
        if ($seen.ContainsKey($owner) -or $item.graphPassNames -isnot [array] -or $item.phase -isnot [string] -or
            ($item.phase -ceq 'reflection' -and $owner -ne 9)) { throw 'Ambiguous SceneGI feature owner' }
        $seen[$owner] = $true
        foreach ($name in $item.graphPassNames) {
            if ($name -isnot [string] -or !$name -or ($owner -ne 13 -and $name -cmatch '^(DiffuseGI|RayTracedDiffuseGI)') -or
                ($owner -ne 9 -and $name -clike 'SSR*')) { throw 'Misplaced SceneGI or SSR pass' }
        }
        Assert-SceneGIFlags $item $false @('fallbackUsed')
        if (!$expected.ContainsKey($owner)) { continue }
        $names = $expected[$owner]
        $phase = if ($owner -eq 13) { 'lighting' } else { 'reflection' }
        if ($item.phase -cne $phase -or $item.requirement -isnot [string] -or $item.requirement -cne 'required' -or
            $item.diagnostic -isnot [string] -or $item.diagnostic -or
            $item.readiness.diagnostic -isnot [string] -or $item.readiness.diagnostic -or
            $item.graphPassNames.Count -ne $names.Count) { throw "Wrong SceneGI execution for owner $owner" }
        Assert-SceneGIFlags $item $true @('selected')
        Assert-SceneGIFlags $item $false @('fallbackUsed')
        Assert-SceneGIFlags $item ($names.Count -eq 0) @('contractCompletedWithoutGraphWork')
        Assert-SceneGIFlags $item.readiness $true @('compiled','hardwareSupported','implementationSupported',
                                                    'pipelineReady','inputsReady','executed')
        Assert-SceneGIUInt $item.featureSchemaVersion 'feature schema' 1 1
        Assert-SceneGIUInt $item.selectedFallbackFeatureId 'fallback' 0 0
        Assert-SceneGIUInt $item.fallbackForFeatureId 'fallback owner' 0 0
        Assert-SceneGIUInt $item.graphPassCount 'planned passes' $names.Count $names.Count
        Assert-SceneGIUInt $item.executedGraphPassCount 'executed passes' $names.Count $names.Count
        for ($i = 0; $i -lt $names.Count; ++$i) {
            if ($names[$i] -cne $item.graphPassNames[$i]) { throw "Wrong pass order for owner $owner" }
        }
    }
    if (!$seen.ContainsKey(13) -or !$seen.ContainsKey(9)) { throw 'Missing SceneGI or reflection owner' }
}

function Assert-SceneGIAdaptiveProfileSource($Frames, $SourceFrame) {
    if ($SourceFrame -eq 0) { return }
    if ($Frames -isnot [array] -or $Frames.Count -lt 2) {
        throw 'Missing previous SceneGI adaptive profile frame.'
    }
    $prior = $Frames[-2]
    $last = $Frames[-1]
    Assert-SceneGIUInt $prior.sourceFrameSequence 'adaptive profile source' $SourceFrame $SourceFrame
    Assert-SceneGIUInt $last.sceneRevision 'adaptive profile revision' 1 ([uint64]::MaxValue)
    Assert-SceneGIUInt $prior.sceneRevision 'adaptive profile source revision' $last.sceneRevision $last.sceneRevision
}

function Read-SceneGITimingEvidence($Report, $Series, $Launch, $Tokens, $PassTrace = $null, [switch]$MixedGeometry) {
    $profiled = $null -ne $PassTrace
    if (!$profiled) {
        if ($null -eq $Series -or $null -eq $Tokens) { throw 'Missing normal-queue SceneGI evidence.' }
        Assert-SceneGISamplingFingerprint $Tokens $samplingFlags $SceneGISurface $SceneGIRadiance $SceneGIAdaptive
    } elseif ($null -ne $Series -or $null -ne $Tokens) {
        throw 'Mixed SceneGI timing protocols.'
    }
    $d = $Report.renderDiagnostics
    $scene = $d.sceneGI
    $receipt = $d.sceneGIExecutionReceipt
    $mode = $Launch.sceneGI
    $samples = $Launch.sceneGISamples
    $lit = $mode -ceq 'lit'
    if ($profiled) {
        $last = $PassTrace.frames[-1]
        $frame = $last.sourceFrameSequence
        $surface = $last.surfaceGeneration
        Assert-SceneGIFlags $last $true @('sceneGIExecuted')
        Assert-SceneGIUInt $surface 'profile surface generation' 1 ([uint64]::MaxValue)
        if ($mode -cne 'diffuse' -or $samples -ne 1 -or $Launch.renderPath -cne 'direct' -or
            $Launch.showcaseProfile -cne 'realtime' -or !(Test-SceneGISamplingFlags $samplingFlags -Timing) -or
            $last.configurationRevision -ne $receipt.frameIdentity.configurationRevision -or
            $last.sceneRevision -ne $receipt.frameIdentity.sceneRevision -or
            $last.directOpaqueDraws -ne $d.opaqueExecutedDrawCount -or
            $last.indirectOpaqueBatches -ne 0 -or $last.indirectSourcePackets -ne 0) {
            throw 'Invalid last SceneGI pass sample.'
        }
        Assert-SceneGIFlags $Report.assessment $false @('enabled')
    } else {
        $frame = $Series.rows[-1].sourceFrameSequence
        $surface = $Series.surfaceGeneration
        $last = $Series.rows[-1].work
        Assert-SceneGIFlags $Report.assessment $true @('enabled','pass')
    }
    Assert-SceneGIUInt $frame 'last measured sequence' 1 ([uint64]::MaxValue)
    Assert-SceneGIFlags $Report $true @('pass')
    Assert-SceneGIFlags $Report.readiness $true @('ready')
    if ($mode -cnotin @('lit','diffuse') -or $d.sceneGIRequest -isnot [string] -or $d.sceneGIRequest -cne $mode -or
        $null -ne $Report.visualContractReceipt -or $Report.screenshotPath -or
        $receipt.backend -cne $Launch.backend -or $receipt.requestedRecipe -cne 'deferred' -or
        $receipt.resolvedRecipe -cne 'deferred' -or $receipt.quality -cne 'high' -or
        $receipt.build.preset -cne $Launch.environment.RVX_VALIDATION_PRESET -or
        $receipt.build.sourceCommit -cne $Launch.environment.RVX_VALIDATION_SOURCE_COMMIT -or
        $receipt.viewIdentity.role -cne 'main' -or $receipt.viewIdentity.subViewIndex -ne 0 -or
        $receipt.viewIdentity.cameraEntityPacked -ne $d.activeCameraIdentity -or
        $receipt.frameIdentity.surfaceGeneration -ne $surface -or
        $receipt.frameIdentity.sceneRevision -ne $d.renderSceneRequiredRevision -or
        $receipt.frameIdentity.sceneRevision -ne $d.engineRequiredSceneRevision) { throw 'Wrong SceneGI frame or launch' }
    Assert-SceneGIUInt $d.sceneGISamples 'samples' $samples $samples
    foreach ($key in 'scene-gi','scene-gi-samples') {
        $value = if ($key -ceq 'scene-gi') { $mode } else { "$samples" }
        if ((!$profiled -and (@($Tokens -clike "$key=*").Count -ne 1 -or "$key=$value" -cnotin $Tokens)) -or
            @($Launch.arguments -ceq "--$key").Count -ne 1 -or
            $Launch.arguments[[Array]::IndexOf($Launch.arguments,"--$key")+1] -cne $value) {
            throw "Wrong SceneGI fingerprint or argument: $key"
        }
    }
    if ((!$profiled -and @($Tokens -clike 'room-*').Count) -or @($Launch.arguments -clike '--room-*').Count -or
        $Report.PSObject.Properties['roomGlobalIBL'] -or $d.PSObject.Properties['pointBounce'] -or
        $d.PSObject.Properties['pointLightsEnabled'] -or
        (!$MixedGeometry -and ($d.PSObject.Properties['workBudget'] -or $d.PSObject.Properties['gpuSceneBudget'] -or
                               $d.PSObject.Properties['shutdownWorkBudget'])) -or
        $d.PSObject.Properties['diffuseGIEnvironmentHistoryFrameSequence']) { throw 'Unexpected timing override' }
    foreach ($observed in $Report.presentedFrameSequence,$Report.submittedFrameSequence,
             $d.completedPresentedFrameSequence,$d.renderSceneFrameSequence,$d.engineRequiredSceneFrameSequence,
             $d.diffuseGIFrameSequence,$d.diffuseGIHistoryFrameSequence,$receipt.frameIdentity.frameSequence) {
        Assert-SceneGIUInt $observed 'presentation' $frame $frame
    }
    Assert-SceneGIUInt $receipt.schemaVersion 'execution schema' 13 13
    if ($last.visibleObjects -ne $d.visibleObjectCount -or
        $last.directionalShadowDraws -ne $d.directionalShadowDrawCount -or
        $last.localShadowDraws -ne $d.localShadowCasterDrawCount) {
        throw 'Last SceneGI presentation disagrees with recorded visibility or shadow draws.'
    }
    if (!$profiled -and ($last.gpuSceneAllocationBytes -ne $d.gpuSceneAllocationBytes -or
        $last.gpuSceneUploadBytes -ne $d.gpuSceneFrameUploadBytes -or
        ($null -ne $last.opaqueDraws) -ne $d.opaqueExecutedDrawCountAvailable -or
        ($null -ne $last.opaqueDraws -and $last.opaqueDraws -ne $d.opaqueExecutedDrawCount))) {
        throw 'Final SceneGI draw work disagrees with the last measured row'
    }
    Assert-SceneGIFlags $receipt $true @('available','graphComposed','executionSucceeded','presented','succeeded')
    Assert-SceneGIFlags $d $true @('diffuseGIRequested','diffuseGICompleted','diffuseGIHistoryCommitted','textureIBLEnabled')
    Assert-SceneGIFlags $scene $lit @('litReflections')
    if ($scene.tablesReused -isnot [bool] -or $d.diffuseGIHistorySampled -isnot [bool]) {
        throw 'Missing SceneGI table or history state'
    }
    $post = $receipt.postProcess
    Assert-SceneGIFlags $post $true @('taaExecuted','historyCandidateProduced','historyCommitted','exposureExecuted')
    Assert-SceneGIFlags $post $false @('historyAbandoned','fallbackUsed')
    Assert-SceneGIFlags $receipt.ambientOcclusion $true @('executed','lightingConsumerExecuted')
    Assert-SceneGIFlags $receipt.ambientOcclusion $false @('fallbackUsed')
    $lights = $receipt.lighting
    Assert-SceneGIFlags $lights $true @('iblExecutionReady')
    foreach ($hash in $post.exposureStateContentHash,$scene.lightContentKey,$lights.lightingPlanIdentity) {
        Assert-SceneGIUInt $hash 'lighting or exposure hash' 1 ([uint64]::MaxValue)
    }
    if ($post.exposureStateContentHash -ne $post.taaExposureStateHash -or
        $post.exposureStateContentHash -ne $post.toneMapExposureStateHash) { throw 'Unpaired SceneGI exposure' }
    Assert-SceneGIUInt $lights.primaryDirectionalLightId 'sun identity' 0 ([uint64]::MaxValue)
    $sun = [int]($lights.primaryDirectionalLightId -ne 0)
    Assert-SceneGIUInt $scene.directionalCount 'directional lights' $sun $sun
    foreach ($kind in 'point','spot') {
        $count = $scene.($kind+'Count')
        Assert-SceneGIUInt $count $kind 0 $(if ($kind -eq 'point') { 256 } else { 128 })
        foreach ($source in $d,$lights) {
            Assert-SceneGIUInt $source.($kind+'LightRequestedCount') 'requested lights' $count $count
            Assert-SceneGIUInt $source.($kind+'LightAdmittedCount') 'admitted lights' $count $count
            Assert-SceneGIUInt $source.($kind+'LightOverflowCount') 'light overflow' 0 0
        }
    }
    $selectedCount = $sun + $scene.pointCount + $scene.spotCount
    Assert-SceneGIUInt $d.renderSceneLightCount 'scene lights' $selectedCount $selectedCount
    $hasLights = $selectedCount -gt 0
    Assert-SceneGIUInt $d.diffuseGIRays 'rays' 0
    Assert-SceneGIUInt $d.diffuseGIHits 'hits' 0 $d.diffuseGIRays
    Assert-SceneGIUInt $d.diffuseGIInvalidSamples 'invalid samples' 0 0
    Assert-SceneGIUInt $d.diffuseGIFailureMask 'failure mask' 0 0
    Assert-SceneGIUInt $d.litReflectionRays 'reflections' 0 $d.diffuseGIRays
    Assert-SceneGIUInt $scene.receivers 'receivers' 1 ($timingWidth * $timingHeight)
    Assert-SceneGIUInt $scene.shadowRays 'shadow rays' 0 $d.diffuseGIRays
    Assert-SceneGIUInt $scene.shadowVisible 'visible shadows' 0 $scene.shadowRays
    Assert-SceneGIUInt $scene.shadowTruncated 'truncated shadows' 0 0
    $traced = Get-SceneGITracedReceivers $d $samplingFlags $timingWidth $timingHeight $SceneGISurface $frame $SceneGIRadiance $SceneGIAdaptive
    if ($SceneGIAdaptive) {
        Assert-SceneGIAdaptiveHistory $scene @{historySampled=$d.diffuseGIHistorySampled} $post
        if ($profiled) { Assert-SceneGIAdaptiveProfileSource $PassTrace.frames $scene.sampling.adaptive.sourceFrame }
    }
    # Assert-SceneGIPathCounts applies the direction limit, including four directions per active gather probe.
    Assert-SceneGIUInt $scene.lightEvaluations 'light evaluations'
    $segments = Get-SceneGITransmissionSegments $d $samplingFlags
    Assert-SceneGIPathCounts $scene $d.diffuseGIRays $d.diffuseGIHits $d.litReflectionRays $samples $timingWidth $timingHeight $traced $segments
    if (($d.litReflectionRays -gt 0) -ne $lit -or ($scene.lightEvaluations -gt 0) -ne $hasLights -or
        (!$hasLights -and $scene.shadowRays)) { throw 'Unexpected SceneGI reflection or light work' }
    Assert-SceneGIUInt $scene.materials 'materials' 1
    foreach ($key in 'textures','indexBuffers','normalBuffers','tangentBuffers','uvBuffers') {
        Assert-SceneGIUInt $scene.$key $key ([int]($key -in 'indexBuffers','normalBuffers')) 640
    }
    $screen = !$lit -and ($Launch.scene -cne 'rainfall-gorge' -or $Launch.showcaseProfile -ceq 'cinematic')
    $trace = if ($d.PSObject.Properties['presentedSSRTrace']) { $d.presentedSSRTrace } else { $null }
    Assert-SceneGIOwners $receipt $screen $trace $frame ([bool]($samplingFlags -band 2)) ([bool]($samplingFlags -band 64))
    $evidence = [ordered]@{
        frameSequence=$frame; mode=$mode; samples=$samples; diffuseGIFeatureId=13
        rays=$d.diffuseGIRays; hits=$d.diffuseGIHits; reflectedRays=$d.litReflectionRays
        historySampled=$d.diffuseGIHistorySampled; historyCommitted=$d.diffuseGIHistoryCommitted
        exposureStateContentHash=$post.exposureStateContentHash; lighting=$lights
        sceneGI=$scene; presentedSSRTrace=$trace
    }
    if ($samplingFlags) { $evidence.sceneGISamplingFlags = $samplingFlags }
    if ($SceneGISurface) { $evidence.sceneGISurfaceMode = $SceneGISurface }
    if ($SceneGIRadiance) { $evidence.sceneGIRadianceMode = $SceneGIRadiance }
    if ($SceneGIAdaptive) { $evidence.sceneGIAdaptiveMode = $SceneGIAdaptive }
    if (Test-SceneGIExtendedDiagnostics $samplingFlags) { $evidence.transmissionSegments = $segments }
    return $evidence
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

function Test-PresentationBudget([object]$Timing, [int]$MinimumFps, [decimal]$FrameBudgetMs) {
    # Compare the recorded clock ticks, including both exact boundaries.
    $Timing.presentReturnIntervalMs.count * 1000000000L -ge $MinimumFps * [decimal]$Timing.totalPresentIntervalNs -and
        $Timing.p95PresentIntervalNs -le ($FrameBudgetMs * 1000000)
}

function Read-FrameTiming([object]$Series, [object]$Report, [object]$Launch, [switch]$MixedGeometry) {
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

    $intervals = [Collections.Generic.List[long]]::new()
    [decimal]$totalNs = 0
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
        if ($MixedGeometry) {
            Assert-MixedGeometryFrame $row
        } else {
            if ($row.submission.PSObject.Properties['virtualGeometryBatches'] -or
                $row.submission.PSObject.Properties['virtualGeometryCommands']) {
                throw 'Unexpected virtual geometry in an ordinary timing series.'
            }
            Assert-DrawSeriesLane $row $Report.renderDiagnostics.renderPolicyExecutedTier
        }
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
        $intervals.Add($row.presentIntervalNs)
        $totalNs += $row.presentIntervalNs
        $gpuValues.Add($row.gpu.terminalCriticalPathMs)
    }
    $cpuTiming = [ordered]@{}
    foreach ($phase in $cpuPhases.Keys) {
        $cpuTiming[$phase] = Measure-SeriesValues $cpuPhases[$phase].ToArray()
    }
    $intervals.Sort()
    $p95Ns = $intervals[[int][Math]::Ceiling($intervals.Count * 0.95) - 1]
    $p99Ns = $intervals[[int][Math]::Ceiling($intervals.Count * 0.99) - 1]
    $overBudgetFrames = 0
    foreach ($value in $intervals) { if ($value -gt 16670000L) { ++$overBudgetFrames } }
    $present = [ordered]@{
        count = $intervals.Count
        mean = [double]$totalNs / $intervals.Count / 1000000.0
        p95 = $p95Ns / 1000000.0
        p99 = $p99Ns / 1000000.0
        max = $intervals[-1] / 1000000.0
    }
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
        totalPresentIntervalNs = [long]$totalNs
        p95PresentIntervalNs = $p95Ns
        p99PresentIntervalNs = $p99Ns
        overRealtimeBudgetFrames = $overBudgetFrames
        meanFps = $intervals.Count * 1000000000.0 / [double]$totalNs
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
if ($mixedGeometry) {
    $path = if ([IO.Path]::IsPathRooted($VirtualGeometryDescriptor)) { $VirtualGeometryDescriptor }
            else { Join-Path $root $VirtualGeometryDescriptor }
    $geometryInput = Get-GeometryTimingInput $path $Scenes[0]
    $actualPath = 'direct+virtual-geometry'
} else {
    $actualPath = $RenderPath
}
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
$pairs = if ($TraceSetup -or $TraceGpuPasses -or $SceneGIComparisonRound) { 1 } else { 4 }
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
    extent = @($timingWidth,$timingHeight)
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

if ($mixedGeometry) { $summary.virtualGeometryInput = $geometryInput }
if (!$DiagnosticShaderRoot) { $summary.shaderFixtureSha256 = $fixtureDigests }
if ($SceneGI) {
    $summary.sceneGI = $SceneGI
    $summary.sceneGISamples = [int]$SceneGISamples
    if ($samplingFlags) { $summary.sceneGISamplingFlags = $samplingFlags }
    if ($SceneGISurface) { $summary.sceneGISurfaceMode = $SceneGISurface }
    if ($SceneGIRadiance) { $summary.sceneGIRadianceMode = $SceneGIRadiance }
    if ($SceneGIAdaptive) { $summary.sceneGIAdaptiveMode = $SceneGIAdaptive }
    $summary.sceneGIDiagnosticReadbackBytesPerFrame = if ($SceneGISurface -or $SceneGIRadiance -or $SceneGIAdaptive) { 320 }
        elseif (Test-SceneGIExtendedDiagnostics $samplingFlags) { 192 } else { 128 }
    if ($SceneGIComparisonRound) {
        $summary.sceneGIComparisonRound = $true
        $summary.performanceQualification = $false
    }
    if ($summary.evaluatesRealtimeBudget) {
        $summary.sceneGIBudgetPolicy = 'dx12-hard-vulkan-reference-v1'
        $summary.referenceMisses = [Collections.Generic.List[string]]::new()
    }
    $summary.sceneGIScope = "Includes a $($summary.sceneGIDiagnosticReadbackBytesPerFrame)-byte GPU diagnostic readback every frame. Only the final measured presentation explicitly waits for SceneGI completion. Counters describe that frame."
}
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
                    '--width',"$timingWidth",'--height',"$timingHeight",'--view',$camera.view,'--cooked-shader-root',$shaderRoots[$api],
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
                if ($SceneGI) { $arguments += @('--scene-gi',$SceneGI,'--scene-gi-samples',$SceneGISamples) }
                if ($samplingFlags) { $arguments += @(Get-SceneGISamplingArguments $samplingFlags $SceneGISurface $SceneGIRadiance $SceneGIAdaptive) }
                if ($BorderlessWindow) { $arguments += '--borderless-window' }
                if ($DeferredInstancing) { $arguments += '--deferred-instancing' }
                if ($mixedGeometry) {
                    $arguments += @('--virtual-geometry',$geometryInput.descriptor,'--render-budget-mib','4096')
                }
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
                if ($mixedGeometry) { $launch.virtualGeometryInput = $geometryInput }
                if ($SceneGI) {
                    $launch.sceneGI = $SceneGI
                    $launch.sceneGISamples = [int]$SceneGISamples
                    if ($samplingFlags) { $launch.sceneGISamplingFlags = $samplingFlags }
                    if ($SceneGISurface) { $launch.sceneGISurfaceMode = $SceneGISurface }
                    if ($SceneGIRadiance) { $launch.sceneGIRadianceMode = $SceneGIRadiance }
                    if ($SceneGIAdaptive) { $launch.sceneGIAdaptiveMode = $SceneGIAdaptive }
                    $launch.shaderFixtureSha256 = $fixtureDigests[$api]
                }
                try {
                    if ((Get-Hash $exe) -cne $exeHash) { throw 'The Release executable changed during the study.' }
                    if ($mixedGeometry) { Assert-GeometryTimingInput $geometryInput }
                    Start-ShowcaseRun $exe $dir $launch
                    if ($mixedGeometry) { Assert-GeometryTimingInput $geometryInput }
                    if ($SceneGI) {
                        $pins = Get-SceneGITimingHashes $dir -GraphicsOnly:$TraceGpuPasses
                        $selection = @(Select-String -LiteralPath (Join-Path $dir 'stdout.log') -Pattern 'Selected GPU: (.+)$')
                        if ($selection.Count -ne 1 -or $selection[0].Matches[0].Groups[1].Value -cne 'NVIDIA GeForce RTX 4070 Ti') {
                            throw 'Missing or unexpected selected GPU in the SceneGI host log.'
                        }
                        $recorded = Get-Content -LiteralPath (Join-Path $dir 'launch.json') -Raw | ConvertFrom-Json
                        if ($mixedGeometry -and (ConvertTo-Json $recorded.virtualGeometryInput -Compress) -cne
                            (ConvertTo-Json $geometryInput -Compress)) {
                            throw 'Mismatched virtual geometry launch identity.'
                        }
                        Assert-SceneGISamplingLaunch $recorded $samplingFlags $SceneGISurface $SceneGIRadiance $SceneGIAdaptive
                        if ($recorded.executableSha256 -cne $exeHash -or
                            $recorded.shaderInventorySha256 -cne $shaderInventoryHashes[$api] -or
                            $recorded.shaderFixtureSha256 -cne $fixtureDigests[$api] -or
                            $recorded.catalogSha256 -cne $catalogHashes[$scene].sha256 -or
                            $recorded.manifestSha256 -cne $catalogHashes[$scene].manifestSha256 -or
                            $recorded.environment.RVX_VALIDATION_RUN_ID -cne $id -or
                            $recorded.sceneGI -cne $SceneGI -or $recorded.sceneGISamples -ne [int]$SceneGISamples -or
                            (ConvertTo-Json -InputObject $recorded.arguments -Compress) -cne
                            (ConvertTo-Json -InputObject $arguments -Compress)) {
                            throw 'Mismatched SceneGI launch identity.'
                        }
                    }
                    if (Select-String -LiteralPath @((Join-Path $dir 'stdout.log'), (Join-Path $dir 'stderr.log')) `
                            -Pattern '\[(RHI|CORE|RENDER)\]\s+\[(error|critical)\]|RVX_GI_(ADAPTIVE|QUAD)_' -Quiet) {
                        throw 'Runtime errors invalidate this timing series. See the host logs.'
                    }
                    $report = Get-Content -LiteralPath $reportPath -Raw | ConvertFrom-Json
                    if (!$SceneGI) { Assert-SceneGISamplingField $report.renderDiagnostics 0 }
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
                        if ($SceneGI) {
                            $sealed = Get-SceneGITimingHashes $dir -GraphicsOnly -IncludeSummary
                            foreach ($file in $pins.Keys) {
                                if ($sealed[$file] -cne $pins[$file]) { throw "Changed SceneGI pass evidence: $file" }
                            }
                            if ($run.passSummarySha256 -cne $sealed['gpu-summary.json'] -or
                                $run.passReportSha256 -cne $sealed['gpu-passes.json'] -or
                                $run.launchSha256 -cne $sealed['launch.json'] -or
                                $run.reportSha256 -cne $sealed['sample.json']) { throw 'Unbound SceneGI pass artifact.' }
                            $run.evidenceSha256 = $sealed
                        }
                        $summary.runs.Add($run)
                        continue
                    }
                    $assessment = Get-Content -LiteralPath $assessmentPath -Raw | ConvertFrom-Json
                    $series = Get-Content -LiteralPath $seriesPath -Raw | ConvertFrom-Json
                    $fingerprint = $assessment.metadata.fingerprint
                    Assert-ShowcaseTimingExtent $report $launch $fingerprint.renderConfiguration $timingWidth $timingHeight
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
                        $report.quality -cne 'high' -or
                        $report.showcaseProfile -cne $ShowcaseProfile -or
                        $report.requestedRenderPath -cne $RenderPath -or $report.actualRenderPath -cne $actualPath -or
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
                    if ($mixedGeometry) {
                        Assert-MixedGeometryReport $report $series.rows[-1] $geometryInput
                    } else {
                        if (@($diag.PSObject.Properties.Name -like 'virtualGeometry*').Count -or
                            $diag.PSObject.Properties['geometrySurfaces']) {
                            throw 'Unexpected virtual geometry in an ordinary timing report.'
                        }
                        Assert-DrawLane $diag $RenderPath
                    }
                    Assert-DrawLighting $diag.ambientOcclusionActualExecution $diag.postProcessActualExecution
                    $key = "$scene/$api"
                    $identity = @($fingerprint.sampleRevision, $fingerprint.engineBuild,
                        $fingerprint.device, $fingerprint.assetSet, $fingerprint.renderConfiguration,
                        $camera.mode, $ShowcaseProfile, $diag.renderPolicyExecutedTier) -join '|'
                    if ($identities.ContainsKey($key) -and $identity -cne $identities[$key]) {
                        throw 'The sample configuration or driver changed between repetitions.'
                    }
                    $identities[$key] = $identity
                    $timing = Read-FrameTiming $series $report $launch -MixedGeometry:$mixedGeometry
                    if ($SceneGI) {
                        $giEvidence = Read-SceneGITimingEvidence $report $series $launch $configurationTokens -MixedGeometry:$mixedGeometry
                        $afterPins = Get-SceneGITimingHashes $dir
                        foreach ($file in $pins.Keys) {
                            if ($afterPins[$file] -cne $pins[$file]) { throw "Changed SceneGI evidence: $file" }
                        }
                    }
                    $meetsBudget = if ($summary.evaluatesRealtimeBudget) {
                        Test-PresentationBudget $timing $summary.minimumFps $summary.frameBudgetMs
                    } else { $null }
                    $run = [ordered]@{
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
                    }
                    if ($mixedGeometry) {
                        $run.actualRenderPath = $report.actualRenderPath
                        $run.finalVirtualGeometryBatches = $diag.virtualGeometryBatchCount
                        $run.finalVirtualGeometryCommands = $diag.virtualGeometryCommandCount
                    }
                    if ($SceneGI) {
                        $run.sceneGI = $giEvidence
                        if ($summary.evaluatesRealtimeBudget) {
                            $run.budgetRole = Get-SceneGIBudgetRole $api
                            $run.budgetMissReasons = @(
                                if (1000000000L * $timing.presentReturnIntervalMs.count -lt
                                    [decimal]$summary.minimumFps * $timing.totalPresentIntervalNs) { 'meanFps' }
                                if ($timing.p95PresentIntervalNs -gt 16670000L) { 'presentP95' }
                            )
                        }
                        $run.evidenceSha256 = $pins
                        if ($run.launchSha256 -cne $pins['launch.json'] -or $run.reportSha256 -cne $pins['sample.json'] -or
                            $run.assessmentSha256 -cne $pins['assessment.json'] -or $run.frameSeriesSha256 -cne $pins['frames.json']) {
                            throw 'SceneGI file hashes no longer match the validated timing inputs.'
                        }
                    }
                    $summary.runs.Add($run)
                    if ($summary.evaluatesRealtimeBudget -and -not $meetsBudget) {
                        if ($SceneGI -and $run.budgetRole -ceq 'reference') {
                            $summary.referenceMisses.Add($label)
                        } else {
                            $summary.errors.Add("$label missed the real-time FPS or P95 presentation budget.")
                        }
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
    if ($mixedGeometry) { Assert-GeometryTimingInput $geometryInput }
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
    if ($SceneGI) {
        foreach ($run in $summary.runs) {
            $sealed = Get-SceneGITimingHashes (Join-Path $output $run.artifacts) -GraphicsOnly:$TraceGpuPasses -IncludeSummary:$TraceGpuPasses
            foreach ($file in $sealed.Keys) {
                if ($sealed[$file] -cne $run.evidenceSha256[$file]) {
                    throw "SceneGI evidence changed before study completion: $($run.artifacts)/$file"
                }
            }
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
