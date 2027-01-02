# Exercise only the receipt validator. Never run the capture script or open a build tree.
if ($PSVersionTable.PSVersion.Major -lt 7) {
    foreach ($exe in @(Get-Command pwsh -CommandType Application -All -ErrorAction SilentlyContinue |
                       Select-Object -ExpandProperty Source -Unique)) {
        $major = & $exe -NoProfile -NonInteractive -Command '[Console]::Write($PSVersionTable.PSVersion.Major)' 2>$null
        if ($LASTEXITCODE -eq 0 -and "$major" -match '^[0-9]+$' -and [int]$major -ge 7) {
            & $exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $PSCommandPath
            exit $LASTEXITCODE
        }
    }
    throw 'PowerShell 7 or later is required for the scene pass evidence checks.'
}
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$scriptFile = Join-Path $PSScriptRoot '../../Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1'
$errors = $null
$tree = [Management.Automation.Language.Parser]::ParseFile($scriptFile, [ref]$null, [ref]$errors)
if ($errors.Count) { throw ($errors.Message -join "`n") }
$functions = $tree.FindAll({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] }, $false)
foreach ($name in 'Assert-ScenePassOwners', 'Test-SceneGIBandedCapture', 'Assert-SceneGIBandStream') {
    $fn = @($functions | Where-Object Name -ceq $name)
    if ($fn.Count -ne 1) { throw "Missing or ambiguous $name" }
    . ([scriptblock]::Create($fn[0].Extent.Text))
}

$Width = 2560
$Height = 1440
$giPasses = @('DiffuseGICounterClear', 'RayTracedDiffuseGI', 'DiffuseGISpatial1', 'DiffuseGISpatial2',
              'DiffuseGITemporalResolve', 'DiffuseGIReplacement', 'DiffuseGIDiagnosticReadback')
$ssrPasses = @('SSRHiZBase') + @('SSRHiZReduce') * 11 + @('SSRHiZTrace', 'SSRProbeIBLResolve')

function New-SceneFeature([int]$Id, [string]$Phase, [string[]]$Passes) {
    @{
        featureId=$Id; featureSchemaVersion=1; phase=$Phase; requirement='required'
        selected=$true; fallbackUsed=$false; selectedFallbackFeatureId=0; fallbackForFeatureId=0
        readiness=@{ compiled=$true; hardwareSupported=$true; implementationSupported=$true
                     pipelineReady=$true; inputsReady=$true; executed=$true; diagnostic='' }
        graphPassNames=$Passes; graphPassCount=$Passes.Count; executedGraphPassCount=$Passes.Count
        contractCompletedWithoutGraphWork=($Passes.Count -eq 0); diagnostic=''
    }
}

function New-SceneReceipt([string[]]$Lighting, [string[]]$Reflection) {
    # Use the same JSON types as CaptureRealScenes, including Int64 counts and empty arrays.
    $receipt = @{
        schemaVersion=13; available=$true; graphComposed=$true; executionSucceeded=$true
        presented=$true; succeeded=$true; diagnostic=''
        features=@(
            New-SceneFeature 4 'geometry' @('ShadowPass')
            New-SceneFeature 7 'geometry' @('GBufferPass', 'CameraVelocityPass')
            New-SceneFeature 5 'lighting' @('DeferredLightingPass')
            New-SceneFeature 13 'lighting' $Lighting
            New-SceneFeature 9 'reflection' $Reflection
            New-SceneFeature 12 'sky' @('ForwardSpecialOpaquePass')
            New-SceneFeature 6 'sky' @('SkyboxPass')
            New-SceneFeature 11 'translucency' @('TransparentSortedAndAdditive')
            New-SceneFeature 2 'hdr-post' @('TAAResolve', 'ToneMapping')
        )
    }
    $receipt | ConvertTo-Json -Depth 8 -Compress
}

$paired = New-SceneReceipt $giPasses $ssrPasses
$history = New-SceneReceipt $giPasses @()
$passthrough = New-SceneReceipt @() $ssrPasses
Assert-ScenePassOwners (ConvertFrom-Json $paired) $true $true 'room-gi-ssr'
Assert-ScenePassOwners (ConvertFrom-Json $history) $true $false 'room-history'
Assert-ScenePassOwners (ConvertFrom-Json $passthrough) $false $false 'lighting-passthrough'
$sharedPasses = @('DiffuseGICounterClear','DiffuseGIProbeSelection') + $giPasses[1..6]
$sharedReceipt = New-SceneReceipt $sharedPasses @()
Assert-ScenePassOwners (ConvertFrom-Json $sharedReceipt) $true $false 'scene-probes' $true
Assert-ScenePassOwners (ConvertFrom-Json (New-SceneReceipt $sharedPasses $ssrPasses)) $true $true 'scene-probes-ssr' $true
foreach ($reductions in 0, 31) {
    $names = @('SSRHiZBase') + @('SSRHiZReduce') * $reductions + @('SSRHiZTrace', 'SSRProbeIBLResolve')
    Assert-ScenePassOwners (ConvertFrom-Json (New-SceneReceipt $giPasses $names)) $true $true "ssr-$reductions"
}

$accepted = [Collections.Generic.List[string]]::new()
function Assert-SceneRejected([string]$Case, [scriptblock]$Change, [string]$Json=$paired,
                              [bool]$GI=$true, [bool]$Screen=$true, [bool]$Shared=$false,
                              [bool]$Gather=$false, [bool]$Banded=$false) {
    $receipt = ConvertFrom-Json $Json
    & $Change $receipt
    try {
        Assert-ScenePassOwners $receipt $GI $Screen 'offline-negative' $Shared $Gather $Banded
    } catch {
        # A broken fixture or missing helper is not an intentional validation failure.
        if ($_.Exception.Message -notlike '*offline-negative*') { throw }
        return
    }
    $accepted.Add($Case)
}

Assert-SceneRejected 'parent schema 2' { param($r) $r.schemaVersion = 2L }
Assert-SceneRejected 'parent schema string' { param($r) $r.schemaVersion = '13' }
foreach ($index in 3, 4) {
    $id = if ($index -eq 3) { 13 } else { 9 }
    foreach ($field in 'compiled', 'hardwareSupported', 'implementationSupported', 'pipelineReady', 'inputsReady', 'executed') {
        Assert-SceneRejected "#$id readiness.$field false" { param($r) $r.features[$index].readiness.$field = $false }
        Assert-SceneRejected "#$id readiness.$field numeric" { param($r) $r.features[$index].readiness.$field = 1L }
    }
    foreach ($field in 'selected', 'fallbackUsed', 'contractCompletedWithoutGraphWork') {
        Assert-SceneRejected "#$id $field inverted" { param($r) $r.features[$index].$field = !$r.features[$index].$field }
        Assert-SceneRejected "#$id $field numeric" { param($r) $r.features[$index].$field = [long]$r.features[$index].$field }
    }
    foreach ($field in 'selectedFallbackFeatureId', 'fallbackForFeatureId') {
        Assert-SceneRejected "#$id $field nonzero" { param($r) $r.features[$index].$field = 5L }
        Assert-SceneRejected "#$id $field string" { param($r) $r.features[$index].$field = '0' }
    }
    foreach ($field in 'graphPassCount', 'executedGraphPassCount') {
        Assert-SceneRejected "#$id $field mismatch" { param($r) $r.features[$index].$field-- }
        Assert-SceneRejected "#$id $field string" { param($r) $r.features[$index].$field = [string]$r.features[$index].$field }
    }
    Assert-SceneRejected "#$id schema string" { param($r) $r.features[$index].featureSchemaVersion = '1' }
    Assert-SceneRejected "#$id optional" { param($r) $r.features[$index].requirement = 'optional' }
    Assert-SceneRejected "#$id diagnostic" { param($r) $r.features[$index].diagnostic = 'fallback' }
    Assert-SceneRejected "#$id readiness diagnostic" { param($r) $r.features[$index].readiness.diagnostic = 'unavailable' }
    Assert-SceneRejected "#$id duplicate" { param($r) $r.features += $r.features[$index] }
    Assert-SceneRejected "#$id missing" { param($r) $r.features = @($r.features | Where-Object featureId -ne $id) }
    Assert-SceneRejected "#$id omitted pass" { param($r) $r.features[$index].graphPassNames = $r.features[$index].graphPassNames[1..2] }
    Assert-SceneRejected "#$id nested empty array" { param($r) $r.features[$index].graphPassNames[-2] = @() }
    Assert-SceneRejected "#$id empty name" { param($r) $r.features[$index].graphPassNames[0] = '  ' }
    Assert-SceneRejected "#$id nested phase" { param($r) $r.features[$index].phase = @() }
    Assert-SceneRejected "#$id reversed pass order" { param($r) [array]::Reverse($r.features[$index].graphPassNames) }
}
Assert-SceneRejected 'wrong GI owner phase' { param($r) $r.features[3].phase = 'reflection' }
Assert-SceneRejected 'wrong SSR owner phase' { param($r) $r.features[4].phase = 'lighting' }
Assert-SceneRejected 'GI pass on geometry' { param($r) $r.features[0].graphPassNames[0] = 'RayTracedDiffuseGI' }
Assert-SceneRejected 'SSR pass on geometry' { param($r) $r.features[0].graphPassNames[0] = 'SSRHiZTrace' }
Assert-SceneRejected 'wrong GI pass name' { param($r) $r.features[3].graphPassNames[2] = 'DiffuseGISpatial2' }
Assert-SceneRejected 'wrong SSR pass name' { param($r) $r.features[4].graphPassNames[1] = 'SSRHiZTrace' }
Assert-SceneRejected 'missing GI resolve with consistent counts' {} (New-SceneReceipt $giPasses[0..4] $ssrPasses)
Assert-SceneRejected 'missing SSR trace with consistent counts' {} (New-SceneReceipt $giPasses @('SSRHiZBase','SSRProbeIBLResolve'))
$tooLong = @('SSRHiZBase') + @('SSRHiZReduce') * 32 + @('SSRHiZTrace', 'SSRProbeIBLResolve')
Assert-SceneRejected 'more than 32 Hi-Z levels' {} (New-SceneReceipt $giPasses $tooLong)
Assert-SceneRejected 'passthrough with graph work' {} $paired $false $false
Assert-SceneRejected 'passthrough completion missing' { param($r) $r.features[3].contractCompletedWithoutGraphWork = $false } $passthrough $false $false
Assert-SceneRejected 'passthrough execution missing' { param($r) $r.features[3].readiness.executed = $false } $passthrough $false $false
Assert-SceneRejected 'history with reflection work' {} $paired $true $false
Assert-SceneRejected 'requested reflections absent' {} $history $true $true
Assert-SceneRejected 'probe without request' {} $sharedReceipt $true $false
Assert-SceneRejected 'missing requested probe' {} $history $true $false $true
Assert-SceneRejected 'probe selection moved after trace' {
    param($r)
    $p = $r.features[3].graphPassNames
    $p[1],$p[2] = $p[2],$p[1]
} $sharedReceipt $true $false $true
Assert-SceneRejected 'duplicate probe on another owner' {
    param($r)
    $r.features[0].graphPassNames[0] = 'DiffuseGIProbeSelection'
} $sharedReceipt $true $false $true
Assert-SceneRejected 'probe with no GI owner work' {} $passthrough $false $true $true
$bandPasses = $giPasses[0..1] +
    @(1..7 | ForEach-Object { "RayTracedDiffuseGIBand$_" }) +
    $giPasses[2..6]
$bandReceipt = New-SceneReceipt $bandPasses @()
Assert-ScenePassOwners (ConvertFrom-Json $bandReceipt) $true $false 'vulkan-admitted-lit' -Banded $true
Assert-SceneRejected 'legacy pass list for banded GI' {} $history -Screen $false -Banded $true
Assert-SceneRejected 'unexpected bands on the legacy path' {} $bandReceipt -Screen $false
Assert-SceneRejected 'bands without GI' {} $bandReceipt -GI $false -Screen $false -Banded $true
Assert-SceneRejected 'bands in a probe selection' {} $bandReceipt -Screen $false -Shared $true -Banded $true
Assert-SceneRejected 'bands in a gather' {} $bandReceipt -Screen $false -Gather $true -Banded $true
Assert-SceneRejected 'bands with SSR' {} (New-SceneReceipt $bandPasses $ssrPasses) -Banded $true
Assert-SceneRejected 'missing band with otherwise consistent counts' {} (
    New-SceneReceipt ($bandPasses[0..7] + $bandPasses[9..13]) @()) -Screen $false -Banded $true
Assert-SceneRejected 'duplicate band in GI pass list' {
    param($r)
    $r.features[3].graphPassNames[4] = $r.features[3].graphPassNames[3]
} $bandReceipt -Screen $false -Banded $true
Assert-SceneRejected 'band moved outside the ray trace range' {
    param($r)
    $passes = $r.features[3].graphPassNames
    $passes[8],$passes[9] = $passes[9],$passes[8]
} $bandReceipt -Screen $false -Banded $true
Assert-SceneRejected 'extra band on the geometry owner' {
    param($r)
    $r.features[0].graphPassNames[0] = 'RayTracedDiffuseGIBand1'
} $bandReceipt -Screen $false -Banded $true
if ($accepted.Count) {
    throw "Invalid scene pass evidence accepted ($($accepted.Count)): $($accepted -join ', ')"
}
Write-Output 'Scene pass owner contract checks passed.'

foreach ($case in @(
    @{api='vulkan'; mode='lit'; flags=0; width=3840; height=2160; spp=4; expected=$true},
    @{api='vulkan'; mode='lit'; flags=0; width=3840; height=2160; spp=3; expected=$true},
    @{api='vulkan'; mode='lit'; flags=0; width=2560; height=1440; spp=8; expected=$true},
    @{api='dx12'; mode='lit'; flags=0; width=3840; height=2160; spp=4; expected=$false},
    @{api='vulkan'; mode='diffuse'; flags=0; width=3840; height=2160; spp=4; expected=$false},
    @{api='vulkan'; mode=''; flags=0; width=3840; height=2160; spp=4; expected=$false},
    @{api='vulkan'; mode='lit'; flags=1; width=3840; height=2160; spp=4; expected=$false},
    @{api='vulkan'; mode='lit'; flags=0; width=3840; height=2160; spp=8; expected=$false},
    @{api='vulkan'; mode='lit'; flags=0; width=3840; height=2160; spp=2; expected=$false},
    @{api='vulkan'; mode='lit'; flags=0; width=2560; height=1440; spp=1; expected=$false},
    @{api='vulkan'; mode='lit'; flags=0; width=2560; height=1440; spp=2; expected=$false},
    @{api='vulkan'; mode='lit'; flags=0; width=0; height=2160; spp=4; expected=$false},
    @{api='vulkan'; mode='lit'; flags=0; width=3840; height=2160; spp=9; expected=$false}
)) {
    $actual = Test-SceneGIBandedCapture $case.api $case.mode $case.flags $case.width $case.height $case.spp
    if ($actual -ne $case.expected) { throw "Wrong GI band eligibility: $($case | ConvertTo-Json -Compress)" }
}

function Assert-SceneBandLogCase {
    param([string]$Content, [bool]$Expected, [bool]$Required=$true, [long[]]$Frame=@(120L),
          [int]$Width=3840, [int]$Height=2160, [int]$Samples=4)
    $reader = [IO.StringReader]::new($Content)
    try {
        Assert-SceneGIBandStream $reader $Required $Frame $Width $Height $Samples 'offline-band-log'
    } catch {
        if ($Expected -or $_.Exception.Message -notlike '*offline-band-log*') { throw }
        return
    } finally {
        $reader.Dispose()
    }
    if (!$Expected) { throw "Invalid SceneGI band log accepted: $Content" }
}

$validBand = '[0:00:00] [RENDER] [info] RVX_GI_BANDS frame=120 width=3840 height=2160 spp=4 count=8 mask=255 rows=2160 pixels=8294400'
Assert-SceneBandLogCase "pre-roll`n$validBand`nshutdown" $true
Assert-SceneBandLogCase ('RVX_GI_BANDS frame=128 width=2560 height=1440 spp=8 count=8 mask=255 rows=1440 pixels=3686400') $true -Frame 128 -Width 2560 -Height 1440 -Samples 8
Assert-SceneBandLogCase 'ordinary unbanded render' $true -Required $false
Assert-SceneBandLogCase 'missing marker' $false
Assert-SceneBandLogCase $validBand $false -Required $false
Assert-SceneBandLogCase "$validBand`n$validBand" $false
Assert-SceneBandLogCase ($validBand.Replace('frame=120', 'frame=0')) $false -Frame 0
foreach ($replacement in @(
    @('RVX_GI_BANDS', 'rvx_gi_bands'), @('frame=120', 'frame=121'), @('width=3840', 'width=3839'),
    @('height=2160', 'height=2161'), @('spp=4', 'spp=2'), @('count=8', 'count=7'),
    @('mask=255', 'mask=0xff'), @('mask=255', 'mask=127'), @('rows=2160', 'rows=2159'),
    @('pixels=8294400', 'pixels=8294399'), @(' pixels=8294400', ''),
    @('pixels=8294400', 'pixels=8294400 extra=1')
)) {
    Assert-SceneBandLogCase ($validBand.Replace($replacement[0], $replacement[1])) $false
}
$windowBand = 'RVX_GI_BANDS frame={0} width=2560 height=1440 spp=8 count=8 mask=255 rows=1440 pixels=3686400'
$windowFrames = @(126L,127L,128L)
$windowRows = @($windowFrames | ForEach-Object { $windowBand -f $_ })
Assert-SceneBandLogCase (($windowRows[2],$windowRows[0],$windowRows[1]) -join "`n") $true `
    -Frame $windowFrames -Width 2560 -Height 1440 -Samples 8
foreach ($badWindow in @(
    $windowRows[-1],
    (($windowRows[0],$windowRows[2]) -join "`n"),
    (($windowRows[0],$windowRows[1],$windowRows[1],$windowRows[2]) -join "`n"),
    (($windowRows + ($windowBand -f 129L)) -join "`n"),
    (($windowRows[0],("other_" + $windowRows[1]),$windowRows[2]) -join "`n"),
    (($windowRows[0],$windowRows[1].Replace('rows=1440', 'rows=1439'),$windowRows[2]) -join "`n")
)) {
    Assert-SceneBandLogCase $badWindow $false -Frame $windowFrames -Width 2560 -Height 1440 -Samples 8
}
Assert-SceneBandLogCase ($windowRows -join "`n") $false -Required $false `
    -Frame $windowFrames -Width 2560 -Height 1440 -Samples 8
Assert-SceneBandLogCase ($windowRows -join "`n") $false -Frame @(126L,127L,127L) -Width 2560 -Height 1440 -Samples 8
Write-Output 'SceneGI band selection, execution ownership and screenshot marker checks passed.'

. (Join-Path $PSScriptRoot '../../Samples/RenderVerseSamples/Tools/SceneGIEvidence.ps1')
if ((Get-SceneGIBudgetRole 'dx12') -cne 'hard' -or (Get-SceneGIBudgetRole 'vulkan') -cne 'reference') {
    throw 'Wrong SceneGI budget role.'
}
$valid = @{ receivers=150L; lightEvaluations=120L; shadowRays=40L; shadowVisible=30L
            shadowTruncated=0L; litReflections=$false }
Assert-SceneGIPathCounts $valid 1500 1400 0 1 2560 1440
$invalid = @(
    @{rays=1500; hits=1500},
    @{rays=1500; hits=1200},
    @{rays=189; hits=156},
    @{rays=1500; hits=1400; field='shadowTruncated'; value=1L},
    @{rays=1500; hits=1400; field='lightEvaluations'; value=29L},
    @{rays=1500; hits=1400; field='shadowRays'; value=1350L},
    @{rays=9641; hits=9600}
)
foreach ($case in $invalid) {
    $stats = $valid.Clone()
    if ($case.ContainsKey('field')) { $stats[$case.field] = $case.value }
    $rejected = $false
    try { Assert-SceneGIPathCounts $stats $case.rays $case.hits 0 1 2560 1440 }
    catch { if ($_.Exception.Message -notlike 'Inconsistent SceneGI*') { throw }; $rejected = $true }
    if (!$rejected) { throw "Contradictory SceneGI counts accepted: $($case | ConvertTo-Json -Compress)" }
}
# Keep all historical admission boundaries, including diffuse-only launches.
# The same 4K grid at eight samples fits the diffuse protocol but not lit.
function Test-SceneGILobeAdmission {
    foreach ($spp in 1, 2, 4) {
        if ((Get-SceneGISegmentLimit 3840 2160 $spp $true) -ne 64) {
            throw "Expected 64 lit segments at UHD $spp spp."
        }
    }
    if ((Get-SceneGISegmentLimit 2560 1440 8 $true) -ne 64 -or
        (Get-SceneGISegmentLimit 3840 2160 8 $false) -ne 32 -or
        (Get-SceneGISegmentLimit 2560 1440 1 $false) -ne 64) {
        throw 'SceneGI changed an independent lobe or diffuse budget.'
    }
    foreach ($case in @(@{w=3840; h=2160; spp=8}, @{w=4096; h=2048; spp=4},
                        @{w=2560; h=1440; spp=9}, @{w=2560; h=1440; spp=0})) {
        # 4096 x 2048 x 4 x 128 is exactly one greater than UINT32_MAX.
        try { $null = Get-SceneGISegmentLimit $case.w $case.h $case.spp $true }
        catch {
            if ($_.Exception.Message -notlike 'Unsupported SceneGI*') { throw }
            continue
        }
        throw "Previously unsupported SceneGI launch admitted: $($case | ConvertTo-Json -Compress)"
    }
    # One receiver, four long diffuse paths and a single reflected ray.
    # With no visibility connections, 256 is the exact diffuse ceiling.
    $lit = [pscustomobject]@{receivers=1L; lightEvaluations=0L; shadowRays=0L
                             shadowVisible=0L; shadowTruncated=0L; litReflections=$true}
    Assert-SceneGIPathCounts $lit 257L 256L 1L 4 3840 2160
    try { Assert-SceneGIPathCounts $lit 258L 257L 1L 4 3840 2160 }
    catch {
        if ($_.Exception.Message -notlike 'Inconsistent SceneGI*') { throw }
        return
    }
    throw 'SceneGI accepted one extra diffuse segment.'
}
Test-SceneGILobeAdmission

# The arguments are validated by the actual parser, isolated from the native host.
foreach ($entry in 'CaptureRealScenes.ps1','MeasureShowcasePerformance.ps1') {
    $file = Join-Path $PSScriptRoot "../../Samples/RenderVerseSamples/Tools/$entry"
    $errors = $null
    $ast = [Management.Automation.Language.Parser]::ParseFile($file,[ref]$null,[ref]$errors)
    if ($errors.Count) { throw ($errors.Message -join "`n") }
    $arg = @($ast.ParamBlock.Parameters | Where-Object { $_.Name.VariablePath.UserPath -ceq 'SceneGISamples' })
    if ($arg.Count -ne 1) { throw "Missing SceneGISamples in $entry" }
    $check = [scriptblock]::Create('param(' + $arg[0].Extent.Text + ') [int]$SceneGISamples')
    foreach ($spp in 1..8) {
        if ((& $check $spp) -ne $spp) { throw "Wrong valid sampling budget in $entry" }
    }
    foreach ($bad in 0,9,1.5,'+2','2.0','02',' 2',"2`n") {
        $rejected = $false
        try { $null = & $check $bad } catch [Management.Automation.ParameterBindingException] { $rejected=$true }
        if (!$rejected) { throw "Malformed sampling budget accepted by $entry" }
    }
}
Write-Output 'SceneGI branch counters, budgets and input types passed.'

$fn = @($functions | Where-Object Name -ceq 'Assert-SceneGIReadback')
if ($fn.Count -ne 1) { throw 'Missing SceneGI capture validator.' }
. ([scriptblock]::Create($fn[0].Extent.Text))
$SceneGI = 'diffuse'
$SceneGISamples = '1'
$samplingFlags = 15
$fixture = @{
    sceneGIRequest='diffuse'; sceneGISamples=1; sceneGISamplingFlags=15
    diffuseGI=@{featureId=13; requested=$true; completed=$true; frameSequence=899; historyFrameSequence=899
                historySampled=$true; historyCommitted=$true; rays=25; hits=17; invalidSamples=0
                reflectedRays=0; failureMask=0; exposureStateContentHash=17}
    sceneGI=@{lightContentKey=12; directionalCount=1; pointCount=0; spotCount=0; receivers=160
              lightEvaluations=10; shadowRays=5; shadowVisible=3; shadowTruncated=0; materials=4
              textures=3; indexBuffers=4; normalBuffers=4; tangentBuffers=4; uvBuffers=4
              tablesReused=$true; litReflections=$false
              sampling=@{version=1; flags=15; samples=1; segmentLimit=64; tracedReceivers=10; sharedReceivers=150
                         maskCandidates=13; fastMaskCandidates=10; ignoredMaskCandidates=11}}
} | ConvertTo-Json -Depth 5 -Compress
$row = ConvertFrom-Json $fixture
Assert-SceneGIReadback $row $row.diffuseGI 899L 'shared'
function Assert-SamplingRejected([scriptblock]$Mutation, [int]$Expected=15) {
    $samplingFlags = $Expected
    $row = ConvertFrom-Json $fixture
    $row.sceneGISamplingFlags = [long]$Expected
    $row.sceneGI.sampling.flags = [long]$Expected
    & $Mutation $row $row.sceneGI.sampling
    try { Assert-SceneGIReadback $row $row.diffuseGI 899L 'negative' } catch {
        if ($_.Exception.Message -notmatch 'SceneGI') { throw }
        return
    }
    throw "Unexpected SceneGI sampling acceptance: $Mutation"
}
Assert-SamplingRejected { param($r,$s) $r.sceneGISamplingFlags='15' }
Assert-SamplingRejected { param($r,$s) $r.PSObject.Properties.Remove('sceneGISamplingFlags') }
Assert-SamplingRejected { param($r,$s) $r.sceneGI.PSObject.Properties.Remove('sampling') }
Assert-SamplingRejected { param($r,$s) $s.PSObject.Properties.Remove('version') }
Assert-SamplingRejected { param($r,$s) $s | Add-Member -NotePropertyName extra -NotePropertyValue 1L }
Assert-SamplingRejected { param($r,$s) $s.version=2L }
Assert-SamplingRejected { param($r,$s) $s.flags=7L }
Assert-SamplingRejected { param($r,$s) $s.samples=$true }
Assert-SamplingRejected { param($r,$s) $s.samples=2L }
Assert-SamplingRejected { param($r,$s) $s.segmentLimit=32L }
Assert-SamplingRejected { param($r,$s) $s.maskCandidates=4294967296L }
Assert-SamplingRejected { param($r,$s) $s.ignoredMaskCandidates=-1L }
Assert-SamplingRejected { param($r,$s) $s.ignoredMaskCandidates=14L }
Assert-SamplingRejected { param($r,$s) $s.fastMaskCandidates=14L }
Assert-SamplingRejected { param($r,$s) $s.sharedReceivers=149L }
Assert-SamplingRejected { param($r,$s) $s.sharedReceivers=151L; $r.sceneGI.receivers=161L }
Assert-SamplingRejected { param($r,$s) $r.sceneGI.lightEvaluations=11L }
Assert-SamplingRejected { param($r,$s) $r.diffuseGI.historyFrameSequence=898L }
Assert-SamplingRejected { } 13
Assert-SamplingRejected { } 6
Assert-SamplingRejected { } 3
Assert-SamplingRejected { } 14
Assert-SamplingRejected { param($r,$s) $r.PSObject.Properties.Remove('sceneGISamplingFlags') } 0
# A capture can have no eligible neighbours or masked intersections.
$row.sceneGI.sampling.tracedReceivers=160L
$row.sceneGI.sampling.sharedReceivers=0L
$row.sceneGI.sampling.fastMaskCandidates=0L
$row.sceneGI.sampling.ignoredMaskCandidates=0L
$row.sceneGI.sampling.maskCandidates=0L
$row.diffuseGI.rays=170L
Assert-SceneGIReadback $row $row.diffuseGI 899L 'no-eligible-candidates'
$samplingFlags=0
$row.PSObject.Properties.Remove('sceneGISamplingFlags')
$row.sceneGI.PSObject.Properties.Remove('sampling')
Assert-SceneGIReadback $row $row.diffuseGI 899L 'original-shape'
Write-Output 'SceneGI capture sampling validation passed.'
