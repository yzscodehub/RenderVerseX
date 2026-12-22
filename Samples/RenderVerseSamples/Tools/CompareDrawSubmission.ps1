#Requires -Version 7.0
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidatePattern('^[a-zA-Z0-9-]+$')][string]$RunId,
    [string]$BuildDir = 'build/win_x64_release',
    [string]$Preset = 'win_x64_release',
    [ValidateSet('Debug', 'Release', 'RelWithDebInfo')][string]$Configuration = 'Release',
    [ValidateSet('dx12', 'vulkan')][string]$Backend = 'dx12',
    [ValidateSet('bistro-showcase', 'roadside-station', 'authored-living-room', 'rainfall-gorge',
        'gpu-driven', 'pbr-materials', 'rendering-stress')]
    [string[]]$Scenes = @('bistro-showcase'),
    [ValidateSet('deferred', 'forward-plus')][string]$Pipeline = 'deferred',
    [ValidateSet('pr', 'nightly', 'qualification')][string]$StressScale = 'pr',
    [ValidateRange(3, 30)][int]$Pairs = 4,
    [ValidateRange(60, 10000)][int]$Frames = 300,
    [ValidateRange(320, 7680)][int]$Width = 2560,
    [ValidateRange(180, 4320)][int]$Height = 1440,
    [ValidateRange(30, 1800)][int]$ReadySeconds = 1200,
    [switch]$CollectTimingOnParityFailure
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'NativeSceneEvidence.ps1')
. (Join-Path $PSScriptRoot 'ShowcaseSubmissionEvidence.ps1')
$Backend = $Backend.ToLowerInvariant()
$Pipeline = $Pipeline.ToLowerInvariant()
$Scenes = @($Scenes | ForEach-Object { $_.ToLowerInvariant() })
$nativeReportVariable = Get-SceneValidationReportVariable $Backend

function Write-Json([string]$Path, $Value) {
    $Value | ConvertTo-Json -Depth 10 | Set-Content -LiteralPath $Path -Encoding utf8
}

function Measure-Distribution([double[]]$Values) {
    if ($Values.Count -eq 0) { throw 'No timing samples were available.' }
    foreach ($value in $Values) {
        if ([double]::IsNaN($value) -or [double]::IsInfinity($value)) { throw 'Nonfinite timing sample.' }
    }
    $sorted = @($Values | Sort-Object)
    $upper = [int][Math]::Floor($sorted.Count / 2)
    $median = $sorted[$upper]
    if ($sorted.Count % 2 -eq 0) {
        $median = ($median + $sorted[$upper - 1]) / 2
    }
    $p95Index = [int][Math]::Ceiling($sorted.Count * 0.95) - 1
    return [ordered]@{
        count = $sorted.Count
        minimum = $sorted[0]
        mean = ($Values | Measure-Object -Average).Average
        median = $median
        p95 = $sorted[$p95Index]
        maximum = $sorted[-1]
    }
}

function Get-DrawScene([string]$Name, [string]$Scale) {
    switch ($Name) {
        'bistro-showcase' { return @{ package='BistroCooked'; view='hero'; tick=24; quality='high'; spots=3 } }
        'roadside-station' { return @{ package='RoadsideStationCooked'; view='hero'; tick=120; quality='high'; spots=2 } }
        'authored-living-room' { return @{ package='AuthoredLivingRoomCooked'; view='hero'; tick=120; quality='high'; spots=0 } }
        'rainfall-gorge' { throw 'Rainfall Gorge requires per-object wind deformation. GPU-Driven comparison is unsupported.' }
        'gpu-driven' { return @{ package=$null; view='benchmark'; tick=120; quality='low' } }
        'pbr-materials' { return @{ package=$null; view='hero'; tick=120; quality='high' } }
        'rendering-stress' { return @{ package=$null; view="benchmark-$Scale"; tick=600; quality='low' } }
        default { throw "Unknown comparison scene: $Name" }
    }
}

if ($Scenes.Count -eq 0 -or @($Scenes | Select-Object -Unique).Count -ne $Scenes.Count) {
    throw 'Select one or more distinct scenes.'
}
$requests = @{}
foreach ($scene in $Scenes) { $requests[$scene] = Get-DrawScene $scene $StressScale }
$real = [bool]$requests[$Scenes[0]].package
if (@($Scenes | Where-Object { [bool]$requests[$_].package -ne $real }).Count) {
    throw 'Compare cooked scenes and synthetic fixtures in separate runs. They use different executables.'
}
if (!$real) {
    # Preserve the development-host defaults for callers explicitly selecting fixtures.
    if (!$PSBoundParameters.ContainsKey('BuildDir')) { $BuildDir = 'build/win_x64_debug' }
    if (!$PSBoundParameters.ContainsKey('Preset')) { $Preset = 'win_x64_debug' }
    if (!$PSBoundParameters.ContainsKey('Configuration')) { $Configuration = 'Debug' }
    if (!$PSBoundParameters.ContainsKey('ReadySeconds')) { $ReadySeconds = 180 }
    if (!$PSBoundParameters.ContainsKey('Pipeline')) { $Pipeline = 'forward-plus' }
    if ($Pipeline -ne 'forward-plus') { throw 'Synthetic comparisons require forward-plus.' }
}

$root = (Resolve-Path (Join-Path $PSScriptRoot '../../..')).Path
$buildPath = if ([IO.Path]::IsPathRooted($BuildDir)) { $BuildDir } else { Join-Path $root $BuildDir }
$build = (Resolve-Path -LiteralPath $buildPath).Path
$hostName = if ($real) { 'RenderVerseSamplesCooked.exe' } else { 'RenderVerseSamples.exe' }
$exe = Join-Path $build "Samples/RenderVerseSamples/$Configuration/$hostName"
$imageValidator = Join-Path $build "Tests/$Configuration/ImageContentValidation.exe"
$diffValidator = Join-Path $build "Tests/$Configuration/VisualGoldenValidation.exe"
if (-not (Test-Path -LiteralPath (Join-Path $build 'CMakeCache.txt') -PathType Leaf) -or
    -not (Test-Path -LiteralPath $exe -PathType Leaf) -or
    -not (Test-Path -LiteralPath $imageValidator -PathType Leaf) -or
    -not (Test-Path -LiteralPath $diffValidator -PathType Leaf)) {
    throw "Build $hostName, ImageContentValidation and VisualGoldenValidation in $build ($Configuration) first."
}
$commit = & git -c "safe.directory=$($root.Replace('\','/'))" -C $root rev-parse HEAD
if ($LASTEXITCODE -ne 0) { throw 'Cannot identify the repository HEAD.' }
$commit = $commit.Trim()
$exeSha256 = (Get-FileHash -LiteralPath $exe -Algorithm SHA256).Hash
function Get-DrawHash([string]$File) {
    (Get-FileHash -LiteralPath $File -Algorithm SHA256).Hash.ToLowerInvariant()
}

function Get-DrawShaderHash([string]$Directory) {
    $files = @(Get-ChildItem -LiteralPath $Directory -Recurse -File -Force | Sort-Object FullName)
    if (!@($files | Where-Object Extension -eq '.rvxshader').Count) { throw "No cooked shaders under $Directory." }
    $inventory = foreach ($file in $files) {
        [ordered]@{ path=[IO.Path]::GetRelativePath($Directory, $file.FullName); sha256=Get-DrawHash $file.FullName }
    }
    $sha = [Security.Cryptography.SHA256]::Create()
    try {
        $json = ConvertTo-Json -InputObject @($inventory) -Compress
        [BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($json))).Replace('-', '')
    } finally { $sha.Dispose() }
}

function Get-DrawProduct([string]$Name, $Request, [string]$Directory, $Source) {
    $catalog = Join-Path $Directory 'catalog.json'
    $manifest = Join-Path $Directory 'renderverse-samples.json'
    $doc = Get-Content -LiteralPath $manifest -Raw | ConvertFrom-Json
    $index = Get-Content -LiteralPath $catalog -Raw | ConvertFrom-Json
    $entry = @($doc.samples | Where-Object id -ceq $Name)
    $expected = @($Source.samples | Where-Object id -ceq $Name)
    if ($doc.schema -cne 'RVX.SampleManifest' -or $doc.schemaVersion -ne 1 -or
        $index.schemaId -cne 'RVX.SampleAssetCatalog' -or $index.schemaVersion -ne 4 -or
        $entry.Count -ne 1 -or $expected.Count -ne 1 -or
        ($entry[0] | ConvertTo-Json -Depth 30 -Compress) -cne ($expected[0] | ConvertTo-Json -Depth 30 -Compress) -or
        $Request.view -cnotin $entry[0].cameraBookmarks.id -or $Request.tick -notin $entry[0].captureTicks -or
        $entry[0].defaultQualityProfile -cne $Request.quality -or
        $entry[0].fixedTime.numerator -ne 1 -or $entry[0].fixedTime.denominator -ne 60 -or
        $entry[0].fixedTime.deterministicSeed -le 0) {
        throw "Missing or stale staged scene contract for $Name."
    }
    $assets = [ordered]@{}
    foreach ($id in $entry[0].cookedAssetIds) {
        $asset = @($index.assets | Where-Object id -ceq $id)
        if ($asset.Count -ne 1 -or $asset[0].contentIdentity.domain -cne 'cooked-artifact' -or
            $asset[0].contentIdentity.algorithm -cne 'sha256') { throw "Missing cooked identity for $id." }
        $item = $asset[0]
        $file = [IO.Path]::GetFullPath((Join-Path $Directory $item.path))
        if (![IO.Path]::GetRelativePath($Directory, $file).Replace('\','/').Equals($item.path) -or
            $item.path.StartsWith('../') -or (Get-DrawHash $file) -cne $item.contentIdentity.digest) {
            throw "Cooked artifact changed: $id"
        }
        $assets[$id] = [ordered]@{ path=$file; kind=$item.kind; digest=$item.contentIdentity.digest
            packageDigest=$item.assetContentId.digest }
    }
    return [ordered]@{ root=$Directory; catalog=$catalog; catalogSha256=Get-DrawHash $catalog
        manifest=$manifest; manifestSha256=Get-DrawHash $manifest; version=$entry[0].visualContractVersion
        seed=$entry[0].fixedTime.deterministicSeed; assets=$assets }
}

$products = [ordered]@{}
if ($real) {
    $shaderFolder = if ($Backend -eq 'dx12') { 'DX12' } else { 'Vulkan' }
    $shaders = Join-Path $build "Tests/Fixtures/Gfx25CandidateShaders/$shaderFolder"
    $fixtureDigest = Get-VerifiedShowcaseShaderDigest $root $build $Configuration $shaderFolder
    $shaderHash = Get-DrawShaderHash $shaders
    $sourceManifest = Join-Path $root 'Samples/RenderVerseSamples/Manifests/renderverse-samples.json'
    $source = Get-Content -LiteralPath $sourceManifest -Raw | ConvertFrom-Json
    foreach ($scene in $Scenes) {
        $package = Join-Path (Split-Path -Parent $exe) "Assets/$($requests[$scene].package)"
        $products[$scene] = Get-DrawProduct $scene $requests[$scene] $package $source
    }
}

function Assert-DrawInputs($Product) {
    if ((Get-DrawHash $exe) -ne $exeSha256 -or (Get-DrawShaderHash $shaders) -cne $shaderHash -or
        (Get-DrawHash $Product.catalog) -cne $Product.catalogSha256 -or
        (Get-DrawHash $Product.manifest) -cne $Product.manifestSha256) {
        throw 'The executable, shaders, catalog or staged manifest changed during comparison.'
    }
    foreach ($asset in $Product.assets.Values) {
        if ((Get-DrawHash $asset.path) -cne $asset.digest) { throw "Cooked artifact changed: $($asset.path)" }
    }
    $head = & git -c "safe.directory=$($root.Replace('\','/'))" -C $root rev-parse HEAD
    if ($LASTEXITCODE -ne 0 -or $head -cne $commit) { throw 'Source commit changed during comparison.' }
}

$output = Join-Path $build "DrawSubmission/$RunId"
if (Test-Path -LiteralPath $output) { throw "Run output already exists: $output" }
New-Item -ItemType Directory -Path $output | Out-Null

function Measure-DrawPresentation($Series) {
    if ($Series.presentIntervalClock -cne 'render-steady-clock-present-return') {
        throw 'Expected a steady presentation clock.'
    }
    $durations = foreach ($frame in $Series.rows) {
        if (($frame.presentIntervalNs -isnot [long] -and $frame.presentIntervalNs -isnot [int]) -or
            $frame.presentIntervalNs -le 0) {
            throw 'Incomplete presentation interval.'
        }
        $frame.presentIntervalNs / 1000000.0
    }
    Measure-Distribution @($durations)
}

function Assert-DrawProductReport($Report, $Product, $Request, [string]$Path, [bool]$Visual) {
    $runtime = $Report.runtimeComposition
    $d = $Report.renderDiagnostics
    $frame = $Report.presentedFrameSequence
    if ($Report.schemaId -cne 'RVX.SampleReport' -or $Report.showcaseProfile -cne 'realtime' -or
        !$runtime.runtimeOnlyComposition -or !$runtime.qualifiedCookedShaderProvider -or
        !$runtime.cookedShaderProvider -or !$runtime.cookedResourcePolicy -or $runtime.sourceShaderFallbackEnabled -or
        [IO.Path]::GetFullPath($runtime.cookedShaderRoot) -ine $shaders -or
        [IO.Path]::GetFullPath($runtime.cookedResourceRoot) -ine $Product.root -or
        [IO.Path]::GetFullPath($Report.catalogPath) -ine $Product.catalog -or
        $Report.assets.Count -ne $Product.assets.Count -or $Report.diagnostics -ne $Visual -or
        $d.nativeValidationEnabled -ne $Visual -or $frame -le 0 -or $d.completedPresentedFrameSequence -ne $frame -or
        !$d.textureIBLEnabled -or !$d.ambientOcclusionActualExecution.presentedFrameAligned -or
        $d.ambientOcclusionActualExecution.receiptFrameSequence -ne $frame) {
        throw 'Staged runtime, profile, validation state or presented frame mismatch.'
    }
    foreach ($id in $Product.assets.Keys) {
        $asset = @($Report.assets | Where-Object id -ceq $id)
        $expected = $Product.assets[$id]
        if ($asset.Count -ne 1 -or !$asset[0].loaded -or !$asset[0].verified -or
            !$asset[0].cook.accepted -or !$asset[0].cook.packageOnly -or
            $asset[0].cook.actualLoadDomain -cne 'CookedArtifact' -or $asset[0].kind -cne $expected.kind -or
            [IO.Path]::GetFullPath($asset[0].path) -ine $expected.path -or
            $asset[0].observedContentIdentity.digest -cne $expected.digest -or
            $asset[0].expectedContentIdentity.digest -cne $expected.digest -or
            $asset[0].packageContentId.digest -cne $expected.packageDigest) {
            throw "Incomplete or wrong cooked asset: $id"
        }
    }
    Assert-DrawLane $d $Path
    Assert-DrawLighting $d.ambientOcclusionActualExecution $d.postProcessActualExecution
    if ($Request.spots -gt 0 -and ($d.spotShadowRequestedCount -ne $Request.spots -or
        $d.localShadowRequestCount -ne $Request.spots -or !$d.localShadowAtlasReady -or
        $d.localShadowCasterDrawCount -le 0 -or $d.localShadowFallbackReason)) {
        throw 'Local shadow receiver evidence is missing.'
    }
    if ($Report.sampleName -ceq 'bistro-showcase' -and ('BistroFullyResident' -cnotin $Report.enabledFeatures -or
        $d.pointLightAdmittedCount -ne 14 -or $d.spotLightAdmittedCount -ne 3 -or
        $d.renderSceneObjectCount -ne 2909 -or $d.visibleObjectCount -le 1)) { throw 'Incomplete Bistro workload.' }
    if ($Report.sampleName -ceq 'roadside-station' -and
        'RoadsideStationInspectionLightsOn' -cnotin $Report.enabledFeatures) { throw 'Northline inspection lights are off.' }
    if ($Report.sampleName -ceq 'authored-living-room' -and $Pipeline -eq 'deferred') {
        $local = $d.localIrradiance
        if (!$local.requested -or !$local.inputsReady -or $local.executedFrame -ne $frame -or
            $local.presentedFrame -ne $frame -or $d.diffuseGIRequested) { throw 'Missing presented room irradiance.' }
    }
}

function Assert-DrawAssessment($Assessment, $Product, [string]$Scene, [string]$Path) {
    $fp = $Assessment.metadata.fingerprint
    $tokens = $fp.renderConfiguration -csplit '\|'
    if ($Assessment.schema -cne 'RVX.FrameworkAssessmentReport' -or $Assessment.schemaVersion -ne 2 -or
        $Assessment.blocked -or $fp.sampleId -cne $Scene -or $fp.backend -cne $Backend -or
        !$fp.device -or !$fp.engineBuild -or !$fp.sampleRevision -or !$fp.assetSet -or
        $Assessment.metadata.values.'assetContent.assetSetStatus' -cne 'verified' -or
        !$fp.renderConfiguration.StartsWith("$Pipeline|$Path|high|$($Width)x$Height|", [StringComparison]::Ordinal)) {
        throw 'Invalid cooked benchmark fingerprint.'
    }
    foreach ($token in @('view=hero','fixed-time=1/60',"deterministic-seed=$($Product.seed)",
        'capture-tick=0','validation=off','assessment-profile=benchmark','sample-manifest-v=1',
        "sample-manifest-sha256=$($Product.manifestSha256)")) {
        if ($token -cnotin $tokens) { throw "Missing benchmark identity: $token" }
    }
    foreach ($id in $Product.assets.Keys) {
        if (!$fp.assetSet.Contains(":$($id)@cooked-artifact:self-contained-artifact:sha256:$($Product.assets[$id].digest):")) {
            throw "Benchmark asset identity mismatch: $id"
        }
    }
}

function Invoke-Sample([string]$Scene, [string]$Quality, [string]$Path, [string]$Label, [string[]]$Extra) {
    $directory = Join-Path $output $Label
    New-Item -ItemType Directory -Path $directory | Out-Null
    $reportPath = Join-Path $directory 'sample.json'
    $runIdentity = "$RunId-$Label"
    $visual = $Extra -contains '--validation'
    $readyLimit = if ($real) { [Math]::Min(10000, [Math]::Max(2400, $Frames + 300)) } else { [Math]::Max($Frames + 300, 1500) }
    $argsForSample = @('--sample', $Scene, '--backend', $Backend, '--pipeline', $Pipeline,
        '--quality', $Quality, '--width', "$Width", '--height', "$Height", '--render-path', $Path,
        '--smoke', '--wait-ready', '--ready-timeout-ms', "$($ReadySeconds * 1000)",
        '--ready-max-frames', "$readyLimit", '--report', $reportPath)
    if ($real) {
        $product = $products[$Scene]
        Assert-DrawInputs $product
        $argsForSample += @('--cooked-shader-root', $shaders, '--showcase-profile', 'realtime')
        if ($visual) { $argsForSample += @('--fixed-delta', '0.0166666666666667', '--diagnostics') }
    }
    if ($Scene -eq 'rendering-stress') { $argsForSample += @('--workload-scale', $StressScale) }
    $argsForSample += $Extra
    $launch = [ordered]@{
        executable = $exe
        workingDirectory = Split-Path -Parent $exe
        arguments = $argsForSample
        environment = [ordered]@{
            RVX_VALIDATION_SOURCE_COMMIT = $commit
            RVX_VALIDATION_PRESET = $Preset
            RVX_VALIDATION_RUN_ID = $runIdentity
        }
        startedAtUtc = [DateTimeOffset]::UtcNow.ToString('o')
        elapsedMs = $null
        exitCode = $null
        timedOut = $false
    }
    if ($real) {
        $launch.executableSha256 = $exeSha256
        $launch.shaderInventorySha256 = $shaderHash
        $launch.catalogSha256 = $product.catalogSha256
        $launch.manifestSha256 = $product.manifestSha256
        $launch.environment.RVX_SHOWCASE_SETUP_TIMING = '0'
    }
    if ($visual) {
        $launch.environment[$nativeReportVariable] = Join-Path $directory 'native.json'
    }
    Write-Json (Join-Path $directory 'launch.json') $launch
    Write-Host "$Label ($Path)"
    $start = [Diagnostics.ProcessStartInfo]::new($exe)
    $start.WorkingDirectory = $launch.workingDirectory
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    [void]$start.Environment.Remove('RVX_DX12_DEBUG_QUEUE_REPORT_PATH')
    [void]$start.Environment.Remove('RVX_VULKAN_VALIDATION_REPORT_PATH')
    foreach ($key in $launch.environment.Keys) { $start.Environment[$key] = $launch.environment[$key] }
    foreach ($argument in $argsForSample) { $start.ArgumentList.Add($argument) }
    $timer = [Diagnostics.Stopwatch]::StartNew()
    $process = [Diagnostics.Process]::Start($start)
    try {
        $stdout = $process.StandardOutput.ReadToEndAsync()
        $stderr = $process.StandardError.ReadToEndAsync()
        if (-not $process.WaitForExit(($ReadySeconds + 120) * 1000)) {
            $launch.timedOut = $true
            $process.Kill($true)
            $process.WaitForExit()
        }
        $timer.Stop()
        $launch.elapsedMs = $timer.Elapsed.TotalMilliseconds
        $launch.exitCode = $process.ExitCode
        $stdout.GetAwaiter().GetResult() | Set-Content -LiteralPath (Join-Path $directory 'stdout.log')
        $stderr.GetAwaiter().GetResult() | Set-Content -LiteralPath (Join-Path $directory 'stderr.log')
        Write-Json (Join-Path $directory 'launch.json') $launch
    } finally {
        $process.Dispose()
    }
    if ($launch.timedOut -or $launch.exitCode -ne 0) {
        throw "$Label failed (exit $($launch.exitCode), timedOut=$($launch.timedOut)). See $directory."
    }

    $report = Get-Content -LiteralPath $reportPath -Raw | ConvertFrom-Json
    if (-not $report.pass -or $report.validationRunId -cne $runIdentity -or
        $report.sampleName -ne $Scene -or $report.requestedBackend -ne $Backend -or
        $report.backend -ne $Backend -or @($report.fallbackReasons).Count -ne 0 -or
        $report.requestedRenderPath -ne $Path -or $report.actualRenderPath -ne $Path -or
        $report.width -ne $Width -or $report.height -ne $Height -or $report.quality -ne $Quality -or
        -not $report.readiness.ready) {
        throw "$Label did not confirm the requested scene, backend, settings and executed path. See $reportPath."
    }
    if ($real) {
        Assert-DrawInputs $product
        Assert-DrawProductReport $report $product $requests[$Scene] $Path $visual
    }
    return @{ report = $report; elapsedMs = $launch.elapsedMs }
}

$cpuPhases = @('accepted', 'visibility', 'prepare', 'policy', 'graphBuild',
    'graphCompile', 'graphRecord', 'submit', 'present')
$summary = [ordered]@{
    schema = 'RVX.DrawSubmissionComparison'
    schemaVersion = 2
    runId = $RunId
    sourceCommit = $commit
    preset = $Preset
    executableSha256 = $exeSha256
    configuration = $Configuration
    backend = $Backend
    pipeline = $Pipeline
    extent = @($Width, $Height)
    pairsPerScene = $Pairs
    warmupFrames = 60
    measuredFramesPerProcess = $Frames
    timingScope = 'Each process reports a distribution over its post-warmup presented frames. GPU elapsed is the completion-owned Graphics terminal span. GPU comparisons require complete frame coverage in both paths of every pair. Incomplete GPU distributions describe only the observed subset.'
    workloads = [Collections.Generic.List[object]]::new()
}

if ($real) {
    $summary.showcaseProfile = 'realtime'
    $summary.shaderRoot = $shaders
    $summary.shaderInventorySha256 = $shaderHash
    $summary.shaderFixtureSha256 = $fixtureDigest
    $summary.products = $products
}
foreach ($scene in $Scenes) {
    $tick = $requests[$scene].tick
    $view = $requests[$scene].view
    $quality = $requests[$scene].quality
    $workload = [ordered]@{
        scene = $scene
        view = $view
        quality = $quality
        stressScale = if ($scene -eq 'rendering-stress') { $StressScale } else { $null }
        parity = [ordered]@{ captureTick = $tick; sha256 = [ordered]@{}; executedTier = [ordered]@{}; imageContentValidated = [ordered]@{}; exact = $false; difference = $null }
        measurements = [Collections.Generic.List[object]]::new()
        statistics = $null
        error = $null
    }
    $summary.workloads.Add($workload)
    try {
        foreach ($path in @('direct', 'gpu-driven')) {
            $label = "$scene-visual-$path"
            $image = Join-Path $output "$label/frame.ppm"
            $run = Invoke-Sample $scene $quality $path $label @('--frames', "$tick", '--validation',
                '--view', $view, '--capture-tick', "$tick", '--screenshot', $image)
            $receipt = $run.report.visualContractReceipt
            $execution = $receipt.renderExecutionReceipt
            $diagnostics = $run.report.renderDiagnostics
            Assert-SceneValidationEvidence $Backend (Join-Path $output "$label/native.json") $diagnostics -RequireNoWarnings:$real
            if (-not $receipt.satisfied -or $receipt.captureTick -ne $tick -or
                $receipt.observedPipeline -ne $Pipeline -or $receipt.cameraBookmarkId -ne $view -or
                $run.report.frameCount -lt $tick -or
                -not $execution.succeeded -or -not $execution.presented -or $execution.backend -ne $Backend -or
                $execution.build.sourceCommit -ne $commit -or $execution.build.preset -ne $Preset -or
                $receipt.captureCarryingFrameSequence -le 0 -or
                $execution.frameIdentity.frameSequence -ne $receipt.captureCarryingFrameSequence -or
                $execution.frameIdentity.sceneRevision -ne $receipt.captureSceneRevision -or
                $execution.frameIdentity.surfaceGeneration -ne $receipt.captureSurfaceGeneration -or
                $execution.frameIdentity.configurationRevision -ne $receipt.captureConfigurationRevision -or
                $execution.viewIdentity.sceneRuntimeId -ne $receipt.captureSceneRuntimeId -or
                $execution.viewIdentity.cameraEntityPacked -ne $receipt.captureCameraEntityPacked) {
                throw "$label has incomplete capture provenance or native-validation errors."
            }
            if ($real) {
                $product = $products[$scene]
                if ($receipt.requestedPipeline -cne $Pipeline -or $execution.resolvedRecipe -cne $Pipeline -or
                    $receipt.quality -cne $quality -or $receipt.manifestContentSha256 -cne $product.manifestSha256 -or
                    $receipt.visualContractVersion -ne $product.version -or $receipt.deterministicSeed -ne $product.seed -or
                    $receipt.fixedTimeNumerator -ne 1 -or $receipt.fixedTimeDenominator -ne 60 -or
                    $receipt.captureCarryingFrameSequence -ne $run.report.presentedFrameSequence -or
                    $execution.viewIdentity.role -cne 'main' -or $execution.viewIdentity.subViewIndex -ne 0 -or
                    !$execution.lighting.iblExecutionReady -or @($execution.features | Where-Object fallbackUsed).Count -or
                    $run.report.screenshotPath -ine $image) { throw "$label has mismatched capture identity or lighting." }
                Assert-DrawLighting $execution.ambientOcclusion $execution.postProcess
                $header = [Text.Encoding]::ASCII.GetBytes("P6`n$Width $Height`n255`n")
                $ppm = [IO.File]::OpenRead($image)
                try {
                    if ($ppm.Length -ne $header.Length + [long]$Width * $Height * 3) { throw "$label truncated capture." }
                    foreach ($byte in $header) { if ($ppm.ReadByte() -ne $byte) { throw "$label wrong P6 extent." } }
                } finally { $ppm.Dispose() }
            }
            $imageLog = Join-Path $output "$label/image-content.log"
            & $imageValidator --image $image --min-width $Width --min-height $Height `
                --min-unique-colors 16 --min-luma-range 8 --near-black-threshold 8 `
                --max-near-black-ratio 0.95 --sample-step 2 *> $imageLog
            if ($LASTEXITCODE -ne 0) { throw "$label failed image content validation. See $imageLog." }
            $workload.parity.imageContentValidated[$path] = $true
            $workload.parity.executedTier[$path] = $diagnostics.renderPolicyExecutedTier
            $workload.parity.sha256[$path] = (Get-FileHash -LiteralPath $image -Algorithm SHA256).Hash
        }
        $workload.parity.exact = $workload.parity.sha256['direct'] -eq $workload.parity.sha256['gpu-driven']
        if (-not $workload.parity.exact) {
            $diffReport = Join-Path $output "$scene-image-difference.json"
            & $diffValidator --expected (Join-Path $output "$scene-visual-direct/frame.ppm") `
                --actual (Join-Path $output "$scene-visual-gpu-driven/frame.ppm") `
                --diff (Join-Path $output "$scene-image-difference.ppm") --report $diffReport `
                --tolerance 0.0 --max-different-pixels 0 *> (Join-Path $output "$scene-image-difference.log")
            $workload.parity.difference = Get-Content -LiteralPath $diffReport -Raw | ConvertFrom-Json
            $workload.error = "$scene produced different Direct and GPU-Driven captures."
            if ($real -or -not $CollectTimingOnParityFailure) { throw $workload.error }
            Write-Warning "$($workload.error) Subsequent timing is diagnostic only."
        }

        $referenceIdentity = $null
        for ($pair = 1; $pair -le $Pairs; ++$pair) {
            $order = if ($pair % 2 -eq 1) { @('direct', 'gpu-driven') } else { @('gpu-driven', 'direct') }
            foreach ($path in $order) {
                $label = "$scene-pair-$pair-$path"
                $assessmentPath = Join-Path $output "$label/assessment.json"
                $seriesPath = Join-Path $output "$label/benchmark-frames.json"
                $run = Invoke-Sample $scene $quality $path $label @('--frames', "$Frames", '--no-validation', '--view', $view,
                    '--assessment-profile', 'benchmark', '--assessment-report', $assessmentPath,
                    '--benchmark-frame-series', $seriesPath)
                if ($run.report.frameCount -lt $Frames -or -not $run.report.assessment.pass) {
                    throw "$label did not complete the requested frame count and benchmark assessment."
                }
                $assessment = Get-Content -LiteralPath $assessmentPath -Raw | ConvertFrom-Json
                $fingerprint = $assessment.metadata.fingerprint
                if ($real) {
                    if ($run.report.assessment.reportPath -ine $assessmentPath -or
                        $run.report.frameCount -lt $Frames + $summary.warmupFrames) { throw "$label benchmark frame or assessment mismatch." }
                    Assert-DrawAssessment $assessment $products[$scene] $scene $path
                    if ($run.report.renderDiagnostics.renderPolicyExecutedTier -cne $workload.parity.executedTier[$path]) {
                        throw "$label used a different submission tier from the verified visual pair."
                    }
                }
                $identity = @($fingerprint.sampleId, $fingerprint.sampleRevision,
                    $fingerprint.engineBuild, $fingerprint.backend, $fingerprint.device, $fingerprint.assetSet,
                    ($fingerprint.renderConfiguration.Replace("|$path|", '|submission-path|'))) -join "`n"
                if ($null -eq $referenceIdentity) { $referenceIdentity = $identity }
                if ($identity -cne $referenceIdentity) {
                    throw "$label has a different asset, device or render configuration fingerprint."
                }
                $series = Get-Content -LiteralPath $seriesPath -Raw | ConvertFrom-Json
                if ($real -and ($series.showcaseProfile -cne 'realtime' -or $series.surfaceGeneration -le 0 -or
                    $series.runId -cne $run.report.validationRunId)) { throw "$label benchmark series identity mismatch." }
                $gpuRows = @($series.rows | Where-Object { $null -ne $_.gpu })
                if ($series.schema -ne 'RVX.SampleBenchmarkFrameSeries' -or $series.schemaVersion -ne 1 -or
                    $series.runId -ne $run.report.validationRunId -or $series.sample -ne $scene -or
                    $series.view -ne $view -or $series.renderPath -ne $path -or
                    $series.warmupFrames -ne $summary.warmupFrames -or $series.requestedMeasuredFrames -ne $Frames -or
                    $series.cpuSampleCount -ne $Frames -or $series.rows.Count -ne $Frames -or
                    $series.gpuSampleCount -ne $gpuRows.Count -or $gpuRows.Count * 100 -lt $Frames * 95 -or
                    $null -eq $series.rows[-1].gpu -or $series.rows[-1].sourceFrameSequence -gt $run.report.presentedFrameSequence) {
                    throw "$label has insufficient frame-series identity, coverage or provenance."
                }
                $lastCompletion = 0
                $timingFrequency = $gpuRows[0].gpu.timestampFrequency
                $validBits = $gpuRows[0].gpu.timestampValidBits
                for ($index = 0; $index -lt $Frames; ++$index) {
                    $sampleFrame = $series.rows[$index]
                    if ($real) { Assert-DrawSeriesLane $sampleFrame $workload.parity.executedTier[$path] }
                    if ($sampleFrame.tick -ne ($series.warmupFrames + 1 + $index) -or
                        $sampleFrame.sourceFrameSequence -ne ($series.rows[0].sourceFrameSequence + $index) -or
                        $sampleFrame.sourceFrameSequence -le 0 -or $sampleFrame.cpuNs.accepted -le 0) {
                        throw "$label has a discontinuity in its measured frame series."
                    }
                    foreach ($phase in $cpuPhases) {
                        if ($null -eq $sampleFrame.cpuNs.$phase -or $sampleFrame.cpuNs.$phase -lt 0) {
                            throw "$label has invalid CPU timing at frame $($sampleFrame.sourceFrameSequence)."
                        }
                    }
                    if ($null -ne $sampleFrame.gpu) {
                        $gpuSample = $sampleFrame.gpu
                        if ($gpuSample.completionValue -le $lastCompletion -or $timingFrequency -le 0 -or
                            $gpuSample.timestampFrequency -ne $timingFrequency -or
                            $validBits -le 0 -or $validBits -gt 64 -or $gpuSample.timestampValidBits -ne $validBits -or
                            $gpuSample.elapsedTimestampTicks -lt 0 -or $gpuSample.terminalCriticalPathMs -lt 0 -or
                            [Math]::Abs($gpuSample.elapsedTimestampTicks * 1000.0 / $timingFrequency -
                                $gpuSample.terminalCriticalPathMs) -gt 0.000001) {
                            throw "$label has invalid GPU completion or timestamp provenance at frame $($sampleFrame.sourceFrameSequence)."
                        }
                        $lastCompletion = $gpuSample.completionValue
                    }
                }
                $gpuDistribution = Measure-Distribution @($gpuRows | ForEach-Object { $_.gpu.terminalCriticalPathMs })
                $diagnostics = $run.report.renderDiagnostics
                $row = [ordered]@{
                    pair = $pair
                    path = $path
                    artifacts = $label
                    device = $fingerprint.device
                    frameCount = $run.report.frameCount
                    processElapsedMs = $run.elapsedMs
                    executedTier = $diagnostics.renderPolicyExecutedTier
                    indirectBatchCount = $diagnostics.gpuDrivenOpaqueIndirectBatchCount
                    gpuCullingInputDrawItems = $diagnostics.gpuDrivenGraphInputDrawItemCount
                    firstMeasuredFrame = $series.rows[0].sourceFrameSequence
                    lastMeasuredFrame = $series.rows[-1].sourceFrameSequence
                    cpuSampleCount = $series.cpuSampleCount
                    gpuSampleCount = $series.gpuSampleCount
                    cpuTimingMs = [ordered]@{}
                    gpuCriticalPathMs = if ($gpuRows.Count -eq $Frames) { $gpuDistribution } else { $null }
                    observedGpuSubsetCriticalPathMs = if ($gpuRows.Count -lt $Frames) { $gpuDistribution } else { $null }
                }
                if ($real) {
                    $row.presentReturnIntervalMs = Measure-DrawPresentation $series
                    $row.meanFps = 1000.0 / $row.presentReturnIntervalMs.mean
                    $row.reportedOpaqueExecutedDrawCountAvailable = $diagnostics.opaqueExecutedDrawCountAvailable
                    $row.reportedOpaqueExecutedDrawCount = if ($diagnostics.opaqueExecutedDrawCountAvailable) { $diagnostics.opaqueExecutedDrawCount } else { $null }
                    $row.opaqueDirectDrawCount = $diagnostics.gpuDrivenOpaqueDirectDrawCount
                    $row.assessmentSha256 = Get-DrawHash $assessmentPath
                    $row.seriesSha256 = Get-DrawHash $seriesPath
                }
                foreach ($phase in $cpuPhases) {
                    $row.cpuTimingMs[$phase] = Measure-Distribution @($series.rows | ForEach-Object {
                        $_.cpuNs.$phase / 1000000
                    })
                }
                $workload.measurements.Add($row)
            }
        }

        $workload.statistics = [ordered]@{}
        $direct = @($workload.measurements | Where-Object { $_.path -eq 'direct' })
        $gpu = @($workload.measurements | Where-Object { $_.path -eq 'gpu-driven' })
        $completeGpuPairs = @(for ($index = 0; $index -lt $Pairs; ++$index) {
            if ($null -ne $direct[$index].gpuCriticalPathMs -and $null -ne $gpu[$index].gpuCriticalPathMs) { $index }
        }).Count
        $metrics = $cpuPhases + @('gpuCriticalPathMs')
        if ($real) { $metrics += 'presentReturnIntervalMs' }
        foreach ($metric in $metrics) {
            if ($metric -eq 'gpuCriticalPathMs' -and $completeGpuPairs -ne $Pairs) {
                $workload.statistics[$metric] = [ordered]@{
                    median = $null
                    p95 = $null
                    completePairs = $completeGpuPairs
                    totalPairs = $Pairs
                    reason = 'At least one pair has incomplete GPU frame coverage.'
                }
                continue
            }
            $directMetric = if ($metric -in $cpuPhases) { @($direct | ForEach-Object { $_.cpuTimingMs[$metric] }) } else { @($direct | ForEach-Object { $_[$metric] }) }
            $gpuMetric = if ($metric -in $cpuPhases) { @($gpu | ForEach-Object { $_.cpuTimingMs[$metric] }) } else { @($gpu | ForEach-Object { $_[$metric] }) }
            $workload.statistics[$metric] = [ordered]@{}
            foreach ($stat in @('median', 'p95')) {
                $workload.statistics[$metric][$stat] = [ordered]@{
                    directAcrossRuns = Measure-Distribution @($directMetric | ForEach-Object { $_[$stat] })
                    gpuDrivenAcrossRuns = Measure-Distribution @($gpuMetric | ForEach-Object { $_[$stat] })
                    pairedGpuMinusDirect = Measure-Distribution @(for ($index = 0; $index -lt $Pairs; ++$index) {
                        $gpuMetric[$index][$stat] - $directMetric[$index][$stat]
                    })
                }
            }
        }
    } catch {
        $workload.error = $_.Exception.Message
        Write-Warning "$scene failed. $($workload.error)"
    }
}

if ($real -and (Get-VerifiedShowcaseShaderDigest $root $build $Configuration $shaderFolder) -cne $fixtureDigest) {
    throw 'Shader inputs changed during submission comparison.'
}
$summaryPath = Join-Path $output 'summary.json'
Write-Json $summaryPath $summary
if (@($summary.workloads | Where-Object { $_.error }).Count -ne 0) {
    throw "One or more workloads failed. See $summaryPath."
}
Write-Output $summaryPath
