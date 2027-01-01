# Keep the public default free of experimental arguments and evidence fields.
function Resolve-SceneGISampling {
    param([string]$Mode, [string]$Samples, [string]$Tier, [string]$Mask,
          [bool]$Probes, [bool]$Audit, [bool]$Timing, [string]$Screen, [string]$Path, [bool]$Gather = $false,
          [string]$SurfaceMode = '', [bool]$Profiled = $false, [string]$RadianceMode = '', [string]$AdaptiveMode = '')
    if (!$Mask -and !$Probes -and !$Audit -and !$Screen -and !$Gather -and !$SurfaceMode -and !$RadianceMode -and !$AdaptiveMode) {
        return 0
    }
    if ($Mode -cne 'diffuse' -or $Samples -cne '1' -or $Tier -ne 'realtime' -or
        ($Mask -and $Mask -notin 'alpha','compare')) {
        throw 'SceneGI sampling requires Realtime diffuse SceneGI at one sample per pixel.'
    }
    if ($AdaptiveMode -and (!$Gather -or $SurfaceMode -or $RadianceMode -or $AdaptiveMode -cnotin 'observe','reuse')) {
        throw 'SceneGI adaptive mode requires SceneGIGather without surface or radiance caching.'
    }
    if ($AdaptiveMode -ceq 'observe' -and $Timing -and !$Profiled) {
        throw 'SceneGI adaptive observation requires a screenshot or a GPU pass profile.'
    }
    if ($SurfaceMode -and (!$Gather -or $SurfaceMode -cnotin 'source','fill','verify','reuse')) {
        throw 'SceneGI surface mode requires SceneGIGather and source, fill, verify or reuse.'
    }
    if ($RadianceMode -and (!$Gather -or $SurfaceMode -or $RadianceMode -cnotin 'source','fill','verify','reuse')) {
        throw 'SceneGI radiance mode requires SceneGIGather without surface caching.'
    }
    if (($SurfaceMode -ceq 'verify' -or $RadianceMode -ceq 'verify') -and $Timing -and !$Profiled) {
        throw 'SceneGI cache verification requires a screenshot or a GPU pass profile.'
    }
    if ($Gather -and ($Path -ne 'direct' -or $Probes -or $Screen -or $Audit -or $Mask -eq 'compare')) {
        throw 'SceneGI gather requires Direct and permits only the optional alpha mask.'
    }
    if ($Timing -and ($Audit -or $Mask -eq 'compare')) {
        throw 'SceneGI mask auditing and comparison require a screenshot.'
    }
    if ($Audit -and $Mask -eq 'compare') { throw 'SceneGI compare already includes mask auditing.' }
    if ($Screen -and ($Screen -notin 'verify','trace' -or $Path -ne 'direct' -or $Audit -or $Mask -eq 'compare')) {
        throw 'SceneGI screen tracing requires Direct without mask auditing or comparison.'
    }
    if ($Timing -and $Screen -eq 'verify') { throw 'SceneGI screen verification requires a screenshot without timing.' }
    $flags = if ($Mask -eq 'compare') { 13 } elseif ($Mask) { 1 } else { 0 }
    if ($Probes) { $flags = $flags -bor 2 }
    if ($Audit) { $flags = $flags -bor 4 }
    if ($Screen) { $flags = $flags -bor 16 }
    if ($Screen -eq 'verify') { $flags = $flags -bor 32 }
    if ($Gather) { $flags = $flags -bor 64 }
    if ($SurfaceMode) { $flags = $flags -bor 128 }
    if ($RadianceMode) { $flags = $flags -bor 256 }
    if ($AdaptiveMode) { $flags = $flags -bor 512 }
    return $flags
}

function Test-SceneGISamplingFlags([int]$Flags, [switch]$Timing) {
    if ($Flags -in 0,1,2,3,16,17,18,19,64,65,192,193,320,321,576,577) { return $true }
    return !$Timing -and $Flags -in 4,5,6,7,13,15,48,49,50,51
}

function Test-SceneGIExtendedDiagnostics([int]$Flags) {
    return [bool]($Flags -band (16 -bor 64))
}

function Assert-SceneGICacheModes([int]$Flags, [string]$SurfaceMode, [string]$RadianceMode, $Data = $null,
                                  [string]$AdaptiveMode = '') {
    foreach ($kind in 'Surface','Radiance','Adaptive') {
        switch ($kind) {
            'Surface'  { $mode = $SurfaceMode;  $required = $Flags -in 192,193 }
            'Radiance' { $mode = $RadianceMode; $required = $Flags -in 320,321 }
            'Adaptive' { $mode = $AdaptiveMode; $required = $Flags -in 576,577 }
        }
        $allowed = if ($kind -ceq 'Adaptive') { 'observe','reuse' } else { 'source','fill','verify','reuse' }
        if ($required -ne [bool]$mode -or ($mode -and $mode -cnotin $allowed)) {
            throw "Invalid SceneGI $kind mode or sampling flags."
        }
        if ($null -ne $Data) {
            $name = "sceneGI${kind}Mode"
            $field = $Data.PSObject.Properties[$name]
            if (($null -ne $field) -ne $required -or
                ($required -and ($field.Name -cne $name -or $field.Value -isnot [string] -or $field.Value -cne $mode))) {
                throw "Missing, unexpected or incorrect SceneGI $kind mode."
            }
        }
    }
}

function Get-SceneGISamplingArguments([int]$Flags, [string]$SurfaceMode = '', [string]$RadianceMode = '',
                                      [string]$AdaptiveMode = '') {
    if (!(Test-SceneGISamplingFlags $Flags)) { throw 'Invalid SceneGI sampling flags.' }
    Assert-SceneGICacheModes $Flags $SurfaceMode $RadianceMode -AdaptiveMode $AdaptiveMode
    if ($Flags -band 1) {
        '--scene-gi-mask'
        if ($Flags -band 8) { 'compare' } else { 'alpha' }
    }
    if ($Flags -band 64) { '--scene-gi-gather' }
    if ($SurfaceMode) { '--scene-gi-surface'; $SurfaceMode }
    if ($RadianceMode) { '--scene-gi-radiance'; $RadianceMode }
    if ($AdaptiveMode) { '--scene-gi-adaptive'; $AdaptiveMode }
    if ($Flags -band 2) { '--scene-gi-probes' }
    if ($Flags -band 16) {
        '--scene-gi-screen'
        if ($Flags -band 32) { 'verify' } else { 'trace' }
    }
    if (($Flags -band 4) -and !($Flags -band 8)) { '--scene-gi-mask-audit' }
}

function Assert-SceneGISamplingField($Data, [int]$Flags, [string]$SurfaceMode = '', [string]$RadianceMode = '',
                                     [string]$AdaptiveMode = '') {
    Assert-SceneGICacheModes $Flags $SurfaceMode $RadianceMode $Data $AdaptiveMode
    $field = $Data.PSObject.Properties['sceneGISamplingFlags']
    if (!(Test-SceneGISamplingFlags $Flags) -or
        ($null -ne $field) -ne ($Flags -ne 0) -or
        ($Flags -and ($field.Name -cne 'sceneGISamplingFlags' -or $field.Value -isnot [long] -or
                      $field.Value -ne $Flags))) {
        throw 'Missing, unexpected or incorrect SceneGI sampling flags.'
    }
    # Check nested evidence even when no SceneGI request was made and the
    # caller consequently has no reason to read the transport counters.
    $scene = $Data.PSObject.Properties['sceneGI']
    if (!$Flags -and $null -ne $scene -and $null -ne $scene.Value -and
        $null -ne $scene.Value.PSObject.Properties['sampling']) {
        throw 'Unexpected SceneGI sampling evidence.'
    }
    $gi = $Data.PSObject.Properties['diffuseGI']
    if (!(Test-SceneGIExtendedDiagnostics $Flags) -and ($Data.PSObject.Properties['diffuseGITransmissionSegments'] -or
        ($null -ne $gi -and $null -ne $gi.Value -and $gi.Value.PSObject.Properties['transmissionSegments']))) {
        throw 'Unexpected SceneGI transmission segments.'
    }
}

# The sample and temporal row store the same physical count under different names.
function Get-SceneGITransmissionSegments($Data, [int]$Flags, [switch]$Window) {
    $key = if ($Window) { 'transmissionSegments' } else { 'diffuseGITransmissionSegments' }
    $field = $Data.PSObject.Properties[$key]
    if (!(Test-SceneGIExtendedDiagnostics $Flags)) {
        if ($null -ne $field) { throw 'Unexpected SceneGI transmission segments.' }
        return 0L
    }
    if ($null -eq $field -or $field.Name -cne $key -or $field.Value -isnot [long] -or
        $field.Value -lt 0 -or $field.Value -gt [uint32]::MaxValue) {
        throw 'Missing or invalid SceneGI transmission segments.'
    }
    return $field.Value
}

function Assert-SceneGISamplingLaunch($Launch, [int]$Flags, [string]$SurfaceMode = '', [string]$RadianceMode = '',
                                      [string]$AdaptiveMode = '') {
    Assert-SceneGISamplingField $Launch $Flags $SurfaceMode $RadianceMode $AdaptiveMode
    $expected = @(Get-SceneGISamplingArguments $Flags $SurfaceMode $RadianceMode $AdaptiveMode)
    $argsList = $Launch.arguments
    $observed = @($argsList -like '--scene-gi-*' | Where-Object { $_ -cne '--scene-gi-samples' })
    if ($observed.Count -ne @($expected -clike '--*').Count) { throw 'Unexpected SceneGI sampling options.' }
    if (Test-SceneGIExtendedDiagnostics $Flags) {
        $experiment = if ($Flags -band 64) { 'gather' } else { 'screen' }
        $required = @{'--showcase-profile'='realtime'; '--quality'='high'; '--pipeline'='deferred'; '--render-path'='direct'}
        if ($RadianceMode -or $AdaptiveMode) { $required += @{'--width'='2560'; '--height'='1440'} }
        foreach ($key in $required.Keys) {
            $index = [Array]::IndexOf($argsList, $key)
            if ($index -lt 0 -or $index + 1 -ge $argsList.Count -or @($argsList -eq $key).Count -ne 1 -or
                $argsList[$index+1] -isnot [string] -or $argsList[$index+1] -cne $required[$key]) {
                throw "Wrong SceneGI $experiment launch option $key."
            }
        }
        if ('--pixel-probe' -in $argsList) { throw "SceneGI $experiment excludes pixel probes." }
        if (@($argsList -like '--qualification-*').Count -or 'qualification' -in $argsList -or
            @($argsList -like '--lifetime-*').Count -or @($argsList -like '--*-qualification-probe').Count -or
            '--gpu-scene-culling-qualification' -in $argsList -or '--direct-opaque-raster-readback-qualification' -in $argsList -or
            '--require-hiz-reflection-execution' -in $argsList) {
            throw "SceneGI $experiment excludes qualification."
        }
        $verifyCache = $SurfaceMode -ceq 'verify' -or $RadianceMode -ceq 'verify'
        $diagnostic = $verifyCache -or $AdaptiveMode -ceq 'observe'
        if (($Flags -band 32) -or $diagnostic) {
            $output = if ($diagnostic -and '--showcase-gpu-pass-report' -in $argsList) {
                '--showcase-gpu-pass-report'
            } else { '--screenshot' }
            $index = [Array]::IndexOf($argsList, $output)
            $timing = @('--assessment-profile','--assessment-report','--benchmark-frame-series','--startup-report')
            if ($index -lt 0 -or $index + 1 -ge $argsList.Count -or
                @($argsList | Where-Object { $_ -in '--screenshot','--showcase-gpu-pass-report' }).Count -ne 1 -or
                $argsList[$index+1] -isnot [string] -or !$argsList[$index+1] -or $argsList[$index+1] -like '--*' -or
                @($argsList | Where-Object { $_ -in $timing }).Count) {
                if ($verifyCache) { throw 'SceneGI cache verification requires a screenshot or a GPU pass profile.' }
                if ($AdaptiveMode) { throw 'SceneGI adaptive observation requires a screenshot or a GPU pass profile.' }
                throw 'SceneGI screen verification requires a screenshot without timing.'
            }
        }
    }
    if ($Flags) {
        $first = [Array]::IndexOf($argsList, '--scene-gi')
        $sequence = @('--scene-gi','diffuse','--scene-gi-samples','1') + $expected
        if ($first -lt 0 -or $first + $sequence.Count -gt $argsList.Count -or
            @($argsList -eq '--scene-gi').Count -ne 1 -or @($argsList -eq '--scene-gi-samples').Count -ne 1) {
            throw 'Missing or repeated SceneGI sampling request.'
        }
        for ($i=0; $i -lt $sequence.Count; ++$i) {
            if ($argsList[$first+$i] -isnot [string] -or $argsList[$first+$i] -cne $sequence[$i]) {
                throw 'Wrong SceneGI sampling arguments.'
            }
        }
        $next = $first + $sequence.Count
        if (($Flags -band 64) -and $next -lt $argsList.Count -and
            ($argsList[$next] -isnot [string] -or $argsList[$next] -cnotlike '--*')) {
            throw 'SceneGI gather does not take a value.'
        }
    }
}

function Assert-SceneGISamplingFingerprint($Tokens, [int]$Flags, [string]$SurfaceMode = '', [string]$RadianceMode = '',
                                           [string]$AdaptiveMode = '') {
    Assert-SceneGICacheModes $Flags $SurfaceMode $RadianceMode -AdaptiveMode $AdaptiveMode
    $modes = @($Tokens -match '^scene-gi-(surface|radiance|adaptive)')
    $expected = if ($AdaptiveMode) { "scene-gi-adaptive=$AdaptiveMode" }
        elseif ($RadianceMode) { "scene-gi-radiance=$RadianceMode" } elseif ($SurfaceMode) { "scene-gi-surface=$SurfaceMode" }
    if ($SurfaceMode -ceq 'verify' -or $RadianceMode -ceq 'verify' -or $AdaptiveMode -ceq 'observe' -or
        $modes.Count -ne [int][bool]$expected -or
        ($expected -and ($modes[0] -cne $expected -or
            [Array]::IndexOf($Tokens, $modes[0]) -ne [Array]::IndexOf($Tokens, "scene-gi-sampling=$Flags") + 1))) {
        throw 'Wrong SceneGI cache timing fingerprint.'
    }
    $found = @($Tokens -like 'scene-gi-sampling*')
    if (!(Test-SceneGISamplingFlags $Flags -Timing) -or $found.Count -ne [int]($Flags -ne 0) -or
        ($Flags -and $found[0] -cne "scene-gi-sampling=$Flags")) {
        throw 'Wrong SceneGI sampling timing fingerprint.'
    }
}

function Get-SceneGISegmentLimit([int]$Width, [int]$Height, [int]$Samples, [bool]$Lit) {
    if ($Width -le 0 -or $Height -le 0) { throw 'Missing SceneGI extent.' }
    if ($Samples -lt 1 -or $Samples -gt 8) { throw 'Unsupported SceneGI sample count.' }
    # Keep the combined-counter admission domain. Only an already admitted
    # full-density lit launch may spend 64 segments on each independent lobe.
    $directions = if ($Lit) { 2L } else { 1L }
    $legacy = [long][Math]::Min(64.0, [Math]::Floor(
        [double][uint32]::MaxValue / $Width / $Height / $Samples / $directions / 2))
    if ($legacy -lt 32) { throw 'Unsupported SceneGI path budget.' }
    if (!$Lit) { return $legacy }
    if (2L * 64 * $Width * $Height * $Samples -gt [uint32]::MaxValue) {
        throw 'Unsupported SceneGI lobe budget.'
    }
    return 64L
}

# Counters are decoded from JSON. Reject type coercion and missing or extra
# fields, including null placeholders on the unchanged full-density path.
function Assert-SceneGISamplingCounters($Object, [string[]]$Names, [int]$Nested = 0) {
    if ($null -eq $Object -or $Object.GetType() -ne [System.Management.Automation.PSCustomObject] -or
        @($Object.PSObject.Properties).Count -ne $Names.Count + $Nested) {
        throw 'Wrong SceneGI sampling schema.'
    }
    foreach ($name in $Names) {
        $property = $Object.PSObject.Properties[$name]
        if ($null -eq $property -or $property.Name -cne $name -or $property.Value -isnot [long] -or
            $property.Value -lt 0 -or $property.Value -gt [uint32]::MaxValue) {
            throw "Invalid SceneGI sampling counter $name."
        }
    }
}

function Assert-SceneGIAdaptive($Sampling, [string]$AdaptiveMode, $Frame) {
    $field = $Sampling.PSObject.Properties['adaptive']
    if ($null -eq $field -or $field.Name -cne 'adaptive') { throw 'Missing SceneGI adaptive evidence.' }
    $a = $field.Value
    Assert-SceneGISamplingCounters $a @('fullQuads','surfaceRejected','materialRejected','motionRejected',
        'historyRejected','plannedQuads','plannedMasked','testedQuads','contactRejected','varianceRejected',
        'safeQuads','safeMasked','sharedQuads','physicalFallback','failures') 2
    $mode = $a.PSObject.Properties['mode']
    $source = $a.PSObject.Properties['sourceFrame']
    if ($null -eq $mode -or $mode.Name -cne 'mode' -or $mode.Value -isnot [string] -or $mode.Value -cne $AdaptiveMode -or
        $null -eq $source -or $source.Name -cne 'sourceFrame' -or
        ($source.Value -isnot [long] -and $source.Value -isnot [uint64] -and $source.Value -isnot [bigint]) -or
        ($Frame -isnot [long] -and $Frame -isnot [uint64] -and $Frame -isnot [bigint]) -or
        $Frame -le 0 -or [bigint]$Frame -gt [uint64]::MaxValue -or
        ($source.Value -ne 0 -and [bigint]$source.Value + 1 -ne [bigint]$Frame) -or
        ($source.Value -eq 0 -and $a.plannedQuads)) {
        throw 'Invalid SceneGI adaptive mode or history source.'
    }
    $g = $Sampling.gather
    $shared = if ($AdaptiveMode -ceq 'reuse') { $a.safeQuads } else { 0L }
    $rejected = $a.surfaceRejected + $a.materialRejected + $a.motionRejected + $a.historyRejected
    if ($g.width -ne 2560 -or $g.height -ne 1440 -or $a.failures -or
        4L * $a.fullQuads -gt $g.fallbackReceivers -or $a.fullQuads -gt 320L * 180L * 16L -or
        $a.fullQuads -ne $rejected + $a.plannedQuads -or $a.plannedMasked -gt $a.plannedQuads -or
        $a.testedQuads -ne $a.plannedQuads -or $a.contactRejected + $a.varianceRejected + $a.safeQuads -ne $a.testedQuads -or
        $a.safeMasked -gt $a.safeQuads -or $a.safeMasked -gt $a.plannedMasked -or
        $a.safeQuads - $a.safeMasked -gt $a.plannedQuads - $a.plannedMasked -or
        $a.sharedQuads -ne $shared -or $g.fallbackReceivers -ne $a.physicalFallback + 2L * $shared -or
        $a.physicalFallback -lt 2L * $a.plannedQuads) {
        throw 'Inconsistent SceneGI adaptive evidence.'
    }
}

function Assert-SceneGIAdaptiveHistory($Stats, $GI, $Post, $Prior = $null) {
    if ($Stats.sampling.adaptive.sourceFrame -eq 0) { return }
    if ($GI.historySampled -isnot [bool] -or !$GI.historySampled -or
        $Post.historySampled -isnot [bool] -or !$Post.historySampled -or
        $Post.historyResetReasons -isnot [long] -or $Post.historyResetReasons -ne 0 -or
        ($null -ne $Prior -and ($Prior.frameSequence -ne $Stats.sampling.adaptive.sourceFrame -or
            $Prior.diffuseGI.historyCommitted -isnot [bool] -or !$Prior.diffuseGI.historyCommitted -or
            $Prior.sourceSceneRevision -ne $Post.sourceSceneRevision -or
            $Prior.sceneGI.lightContentKey -ne $Stats.lightContentKey))) {
        throw 'SceneGI adaptive history crossed a reset or lighting change.'
    }
}

# One pass over the log. At native 2K each request has exactly 900 blocks
# of 64 tiles, followed by the result. The delivery decoder independently
# checks the packed fields and recomputes the map and plan digests.
function Assert-SceneGIAdaptiveStream([IO.TextReader]$Reader, [object[]]$Rows, $Seed, [string]$Mode) {
    if ($Rows.Count -lt 1 -or $Rows.Count -gt 32 -or $Mode -cnotin 'observe','reuse' -or
        $Seed -isnot [long] -or $Seed -lt 0 -or $Seed -gt [uint32]::MaxValue) {
        throw 'Invalid SceneGI adaptive capture identity.'
    }
    $seedPhase = [long](([bigint]$Seed * 2654435769L) % 4294967296L)
    $prefix = '\A\[(?:[01][0-9]|2[0-3]):[0-5][0-9]:[0-5][0-9]\] \[RENDER\] \[info\] RVX_GI_ADAPTIVE_'
    $tiles = [regex]::new($prefix + 'TILES frame=([0-9]+) request=([0-9]+) first=([0-9]+) data=[0-9a-f]{4096}\z')
    $result = [regex]::new($prefix + 'RESULT frame=([0-9]+) request=([0-9]+) tick=([0-9]+) seed=([0-9]+)' +
        ' mode=(observe|reuse) previous=([0-9]+) raw=[0-9a-f]{64} plan=[0-9a-f]{64} map=[0-9a-f]{64}\z')
    $index = 0
    $first = 0
    while ($null -ne ($line = $Reader.ReadLine())) {
        if (!$line.Contains('RVX_GI_ADAPTIVE_')) {
            if ($line -match '\[(RHI|CORE|RENDER)\]\s+\[(error|critical)\]|RVX_GI_(SURFACE_RESULT|RADIANCE_RESULT|GATHER_REJECTIONS)') {
                throw 'Engine error or mixed SceneGI adaptive capture evidence.'
            }
            continue
        }
        if ($index -ge $Rows.Count) { throw 'Extra SceneGI adaptive capture data.' }
        $row = $Rows[$index]
        $block = $first -lt 57600
        $record = if ($block) { $tiles.Match($line) } else { $result.Match($line) }
        if (!$record.Success -or $record.Groups[1].Value -cne "$($row.frameSequence)" -or
            $record.Groups[2].Value -cne "$($index+1)" -or $row.requestId -ne $index+1) {
            throw "Malformed or misplaced SceneGI adaptive evidence at request $($index+1), tile $first."
        }
        if ($block) {
            if ($record.Groups[3].Value -cne "$first") { throw 'Wrong SceneGI adaptive tile order.' }
            $first += 64
            continue
        }
        # Logical capture ticks are one-based. Shader time starts at zero.
        $tick = [long]$row.tick - 1L
        $phase = $tick -bxor $seedPhase
        $adaptive = $row.sceneGI.sampling.adaptive
        if ($record.Groups[3].Value -cne "$tick" -or $record.Groups[4].Value -cne "$phase" -or
            $record.Groups[5].Value -cne $Mode -or $adaptive.mode -cne $Mode -or
            $record.Groups[6].Value -cne "$($adaptive.sourceFrame)") {
            throw "Wrong SceneGI adaptive result identity at tick $tick."
        }
        ++$index
        $first = 0
    }
    if ($index -ne $Rows.Count) { throw 'Incomplete SceneGI adaptive capture log.' }
}

function Assert-SceneGIAdaptiveLog([string]$Path, [object[]]$Rows, $Seed, [string]$Mode) {
    $reader = [IO.File]::OpenText($Path)
    try { Assert-SceneGIAdaptiveStream $reader $Rows $Seed $Mode }
    finally { $reader.Dispose() }
}

function Assert-SceneGIGather($Sampling, [long]$Receivers, [long]$Width, [long]$Height,
                              [string]$AdaptiveMode = '', $Frame = $null) {
    $field = $Sampling.PSObject.Properties['gather']
    if ($null -eq $field -or $field.Name -cne 'gather') { throw 'Missing SceneGI gather evidence.' }
    $g = $field.Value
    Assert-SceneGISamplingCounters $g @('width','height','dispatchWidth','dispatchHeight','activeProbes',
        'probeDirections','fallbackReceivers','plannedFallback','gatheredReceivers','resolvedFallback',
        'probeRays','fallbackRays','plannedProbes','plannedReceivers','invalidPlans')
    $tilesX = ($Width + 7L) -shr 3
    $tilesY = ($Height + 7L) -shr 3
    $active = $g.activeProbes
    $fallback = $g.fallbackReceivers
    $physical = $fallback
    if ($AdaptiveMode) {
        Assert-SceneGIAdaptive $Sampling $AdaptiveMode $Frame
        $physical = $Sampling.adaptive.physicalFallback
    }
    $gathered = $g.gatheredReceivers
    # Zero active probes is a valid all-fallback frame. It does not establish
    # that any probe was actually used in the captured view.
    if ($Width -lt 1 -or $Height -lt 1 -or $g.width -ne $Width -or $g.height -ne $Height -or
        $g.dispatchWidth -ne 4L * $tilesX -or $g.dispatchHeight -ne $tilesY -or
        $g.invalidPlans -or $active -ne $g.plannedProbes -or $active -gt ($Width -shr 3) * ($Height -shr 3) -or
        $g.probeDirections -ne 4L * $active -or $gathered -lt $g.probeDirections -or $gathered -gt 64L * $active -or
        $fallback -ne $g.plannedFallback -or $fallback -ne $g.resolvedFallback -or
        $Receivers -ne $g.plannedReceivers -or $Receivers -ne $gathered + $fallback -or
        $Receivers -gt $Width * $Height -or $Sampling.tracedReceivers -ne $active + $physical -or
        $Sampling.sharedReceivers -ne $gathered - $active + $fallback - $physical -or
        (!$active -and $g.probeRays) -or $g.probeRays -lt $g.probeDirections -or
        (!$physical -and $g.fallbackRays) -or $g.fallbackRays -lt $physical) {
        throw 'Inconsistent SceneGI gather evidence.'
    }
}

function Assert-SceneGICacheIdentity($Cache, [string]$Kind, [string]$ExpectedMode, $Frame) {
    $mode = $cache.PSObject.Properties['mode']
    if ($null -eq $mode -or $mode.Name -cne 'mode' -or $mode.Value -isnot [string] -or $mode.Value -cne $ExpectedMode) {
        throw "Unexpected SceneGI $Kind cache mode."
    }
    foreach ($key in 'generation','sourceFrame') {
        $identity = $cache.PSObject.Properties[$key]
        if ($null -eq $identity -or $identity.Name -cne $key -or
            ($identity.Value -isnot [long] -and $identity.Value -isnot [bigint] -and $identity.Value -isnot [uint64]) -or
            $identity.Value -lt 0 -or [bigint]$identity.Value -gt [uint64]::MaxValue) {
            throw "Invalid SceneGI $Kind cache $key."
        }
    }
    # JSON numbers above Int64.MaxValue are decoded as BigInteger. Avoid
    # rounding an eight-frame age comparison through floating point.
    if (($Frame -isnot [long] -and $Frame -isnot [bigint] -and $Frame -isnot [uint64]) -or
        $Frame -le 0 -or [bigint]$Frame -gt [uint64]::MaxValue -or $cache.generation -eq 0 -or
        ($cache.sourceFrame -gt 0 -and ($ExpectedMode -cin 'source','fill' -or
            [bigint]$cache.sourceFrame -ge [bigint]$Frame -or [bigint]$Frame - [bigint]$cache.sourceFrame -gt 8))) {
        throw "Invalid SceneGI $Kind cache generation or frame age."
    }
}

function Assert-SceneGISurfaceCache($Sampling, [string]$SurfaceMode, $Frame) {
    $field = $Sampling.PSObject.Properties['surfaceCache']
    if ($null -eq $field -or $field.Name -cne 'surfaceCache') { throw 'Missing SceneGI surface cache.' }
    $cache = $field.Value
    Assert-SceneGISamplingCounters $cache @('capacity','stride','eligible','queries','hits','written',
        'contended','reused','refreshed','verified','mismatches','failures') 3
    Assert-SceneGICacheIdentity $cache surface $SurfaceMode $Frame
    $queries = if ($cache.sourceFrame -gt 0) { $cache.eligible } else { 0L }
    $candidates = if ($SurfaceMode -ceq 'source') { 0L } else { $cache.eligible }
    $reuseHits = if ($SurfaceMode -ceq 'reuse') { $cache.hits } else { 0L }
    $verified = if ($SurfaceMode -ceq 'verify') { $cache.hits } else { $cache.refreshed }
    if ($cache.capacity -ne 65536 -or $cache.stride -ne 48 -or $cache.written -gt $cache.capacity -or
        $cache.queries -ne $queries -or $cache.hits -gt $queries -or $cache.written + $cache.contended -ne $candidates -or
        $cache.reused + $cache.refreshed -ne $reuseHits -or $cache.verified -ne $verified -or
        $cache.mismatches -or $cache.failures) {
        throw 'Inconsistent SceneGI surface cache counters.'
    }
}

function Assert-SceneGIRadianceCache($Sampling, [string]$RadianceMode, $Frame) {
    $field = $Sampling.PSObject.Properties['radianceCache']
    if ($null -eq $field -or $field.Name -cne 'radianceCache') { throw 'Missing SceneGI radiance cache.' }
    $cache = $field.Value
    Assert-SceneGISamplingCounters $cache @('capacity','stride','eligible','queries','hits','written',
        'collisions','rejected','overflow','reused','refreshed','verified','highResiduals','tailSegments',
        'keyMisses','underfilled','poisoned','failures') 3
    Assert-SceneGICacheIdentity $cache radiance $RadianceMode $Frame
    $directions = $Sampling.gather.probeDirections + $Sampling.gather.fallbackReceivers
    $queries = if ($cache.sourceFrame -gt 0) { $cache.eligible } else { 0L }
    $reuseHits = if ($RadianceMode -ceq 'reuse') { $cache.hits } else { 0L }
    $verified = if ($RadianceMode -ceq 'verify') { $cache.hits } else { $cache.refreshed }
    $candidates = if ($RadianceMode -ceq 'source') { 0L } else { $cache.eligible }
    # Written counts contributions, including multiple samples in one cell.
    $published = $cache.written + $cache.collisions + $cache.rejected + $cache.overflow
    $tracedTails = $cache.eligible - $cache.reused
    if ($cache.capacity -ne 131072 -or $cache.stride -ne 32 -or $cache.failures -or
        $cache.eligible -gt $directions -or $cache.queries -ne $queries -or
        $cache.hits + $cache.keyMisses + $cache.underfilled + $cache.poisoned -ne $queries -or
        $cache.reused + $cache.refreshed -ne $reuseHits -or $cache.verified -ne $verified -or
        $cache.highResiduals -gt $verified -or $cache.reused + $published -ne $candidates -or
        $cache.tailSegments -lt $tracedTails -or $cache.tailSegments -gt $tracedTails * ($Sampling.segmentLimit - 1L)) {
        throw 'Inconsistent SceneGI radiance cache counters.'
    }
}

function Assert-SceneGIRadianceSource($Cache, $Prior) {
    # Repeated queries can share a cell. A hit and an underfilled cell must
    # come from distinct cells in the freshly cleared source table.
    $minimumWritten = 4L * [long]($Cache.hits -gt 0) + [long]($Cache.underfilled -gt 0)
    if ([bigint]$Cache.generation -ne [bigint]$Prior.generation -or $Prior.written -lt $minimumWritten -or
        ($Cache.poisoned -gt 0 -and $Prior.overflow -eq 0)) {
        throw 'Inconsistent SceneGI radiance cache source generation, contribution count or overflow.'
    }
}

function Get-SceneGITracedReceivers($Data, [int]$Flags, [int]$Width, [int]$Height,
                                    [string]$SurfaceMode = '', $Frame = $null, [string]$RadianceMode = '',
                                    [string]$AdaptiveMode = '') {
    Assert-SceneGISamplingField $Data $Flags $SurfaceMode $RadianceMode $AdaptiveMode
    $stats = $Data.sceneGI
    if (!$Flags) { return $stats.receivers }
    $field = $stats.PSObject.Properties['sampling']
    if ($null -eq $field -or $field.Name -cne 'sampling' -or
        $Data.sceneGIRequest -isnot [string] -or $Data.sceneGIRequest -cne 'diffuse' -or
        $Data.sceneGISamples -isnot [long] -or $Data.sceneGISamples -ne 1 -or
        $stats.litReflections -isnot [bool] -or $stats.litReflections) {
        throw 'Missing or incompatible SceneGI sampling evidence.'
    }
    $s = $field.Value
    $names = @('version','flags','samples','segmentLimit','tracedReceivers','sharedReceivers',
               'maskCandidates','fastMaskCandidates','ignoredMaskCandidates')
    $screen = [bool]($Flags -band 16)
    $gather = [bool]($Flags -band 64)
    Assert-SceneGISamplingCounters $s $names ([int]($screen -or $gather) + [int]($SurfaceMode -or $RadianceMode -or $AdaptiveMode))
    if ($gather) { Assert-SceneGIGather $s $stats.receivers $Width $Height $AdaptiveMode $Frame }
    if ($SurfaceMode) { Assert-SceneGISurfaceCache $s $SurfaceMode $Frame }
    if ($RadianceMode) {
        if ($Width -ne 2560 -or $Height -ne 1440) { throw 'SceneGI radiance requires native 2560x1440.' }
        Assert-SceneGIRadianceCache $s $RadianceMode $Frame
    }
    if ($screen) {
        $nested = $s.PSObject.Properties['screen']
        if ($null -eq $nested -or $nested.Name -cne 'screen') { throw 'Missing SceneGI screen evidence.' }
        $q = $nested.Value
        Assert-SceneGISamplingCounters $q @('attempted','proposed','reused','hardwareFirst','matched',
            'differentMaterial','differentPosition','differentNormal','differentTransport','eligibleSlots','sceneBlocked')
        $verify = [bool]($Flags -band 32)
        $classified = $q.matched + $q.differentMaterial + $q.differentPosition + $q.differentNormal + $q.differentTransport
        if ($q.attempted -ne $s.tracedReceivers -or $q.proposed -gt $q.attempted -or
            $q.hardwareFirst + $q.reused -ne $q.attempted -or
            ($verify -and ($q.reused -or $classified -ne $q.proposed)) -or
            (!$verify -and ($q.reused -ne $q.proposed -or $classified)) -or
            $q.sceneBlocked -gt 1 -or ($q.sceneBlocked -and $q.eligibleSlots) -or
            (!$q.eligibleSlots -and $q.proposed) -or $q.eligibleSlots -gt $stats.materials) {
            throw 'Inconsistent SceneGI screen evidence.'
        }
    }
    $limit = Get-SceneGISegmentLimit $Width $Height 1 $false
    $version = if ($AdaptiveMode) { 5 } elseif ($RadianceMode) { 4 } elseif ($SurfaceMode) { 3 } elseif ($gather) { 2 } else { 1 }
    if ($s.version -ne $version -or $s.flags -ne $Flags -or $s.samples -ne 1 -or $s.segmentLimit -ne $limit -or
        $s.tracedReceivers -lt 1 -or $s.tracedReceivers + $s.sharedReceivers -ne $stats.receivers -or
        (!$gather -and ($s.sharedReceivers -gt 15L * $s.tracedReceivers -or (!($Flags -band 2) -and $s.sharedReceivers))) -or
        $s.fastMaskCandidates -gt $s.maskCandidates -or $s.ignoredMaskCandidates -gt $s.maskCandidates -or
        (!($Flags -band 4) -and $s.maskCandidates) -or (!($Flags -band 1) -and $s.fastMaskCandidates)) {
        throw 'Inconsistent SceneGI sampling evidence.'
    }
    return $s.tracedReceivers
}

# Shared conservation checks after schema, type and acquisition validation.
# A reflected direction's rays include its visibility segments. Subtracting
# all reflected rays and then all shadow rays would count some rays twice.
function Assert-SceneGIPathCounts {
    param(
        [object]$Stats, $Rays, $Hits, $Reflected,
        [ValidateRange(1,8)][int]$Samples, [int]$Width, [int]$Height,
        $TracedReceivers = $Stats.receivers, $TransmissionSegments = 0L
    )
    # Validate the original words before PowerShell can round a floating
    # argument or coerce missing data to zero. Widen before any subtraction.
    foreach ($word in @($Rays, $Hits, $Reflected, $TracedReceivers, $TransmissionSegments,
                        $Stats.receivers, $Stats.lightEvaluations, $Stats.shadowRays,
                        $Stats.shadowVisible, $Stats.shadowTruncated)) {
        if (($word -isnot [int] -and $word -isnot [long] -and
             $word -isnot [uint32] -and $word -isnot [uint64]) -or
            $word -lt 0 -or $word -gt [uint32]::MaxValue) {
            throw 'Inconsistent SceneGI UInt32 physical counters.'
        }
    }
    $Rays = [long]$Rays
    $Hits = [long]$Hits
    $Reflected = [long]$Reflected
    $TracedReceivers = [long]$TracedReceivers
    $TransmissionSegments = [long]$TransmissionSegments
    $limit = Get-SceneGISegmentLimit $Width $Height $Samples $Stats.litReflections
    $sampling = $Stats.PSObject.Properties['sampling']
    if ($Stats.litReflections -isnot [bool] -or $Stats.receivers -gt [long]$Width * $Height -or
        $Hits -gt $Rays -or $TransmissionSegments -gt $Hits -or
        (!$Stats.litReflections -and $Reflected)) {
        throw 'Inconsistent SceneGI physical work.'
    }
    if ($Stats.litReflections) {
        if ($null -ne $sampling -or ($Stats -is [System.Collections.IDictionary] -and $Stats.Contains('sampling')) -or
            $TracedReceivers -ne $Stats.receivers) {
            throw 'Inconsistent SceneGI full-density lit evidence.'
        }
        # Each lobe includes its own visibility connections. The separate
        # reflection and shadow words cannot wrap. If the sum wrapped once
        # it would be smaller than either independently bounded component.
        $bound = 2L * $limit * $TracedReceivers * $Samples
        $shadows = [long]$Stats.shadowRays
        if ($bound -gt [uint32]::MaxValue -or $Reflected -gt $bound -or $shadows -gt $bound -or
            $Rays -lt $Reflected -or $Rays -lt $shadows -or
            $Rays - $Reflected -gt $bound -or $Rays - $shadows -gt $bound) {
            throw 'Inconsistent SceneGI lobe totals or wrapped ray count.'
        }
    }
    $gather = if ($null -ne $sampling) { $sampling.Value.PSObject.Properties['gather'] }
    $diffuse = $TracedReceivers * $Samples
    if ($null -ne $gather) {
        $g = $gather.Value
        $probeLimit = $limit * $g.probeDirections
        # V5 preserves the full Plan8 bitset, but issues two fewer directions
        # per shared quad. Only the physically traced fallback enters budgets.
        $physical = if ($sampling.Value.flags -band 512) {
            $sampling.Value.adaptive.physicalFallback
        } else { $g.fallbackReceivers }
        $fallbackLimit = $limit * $physical
        if ($g.probeRays + $g.fallbackRays -ne $Rays -or
            $g.probeRays -gt [Math]::Min(2L * $probeLimit, $probeLimit + $Stats.shadowRays) -or
            $g.fallbackRays -gt [Math]::Min(2L * $fallbackLimit, $fallbackLimit + $Stats.shadowRays)) {
            throw 'Inconsistent SceneGI gather ray totals.'
        }
        # Each active probe launches four directions. Each fallback launches one.
        $diffuse = $g.probeDirections + $physical
    }
    $maximum = $diffuse + [Math]::Min($Reflected, $diffuse)
    $minimumReflections = [long][Math]::Ceiling($Reflected / (2 * $limit))
    # Reuse supplies one opaque transport hit. Visibility and verified
    # first hits still need their own physical intersections.
    $screen = if ($null -ne $sampling) { $sampling.Value.PSObject.Properties['screen'] }
    $reused = if ($null -ne $screen) { [long]$screen.Value.reused } else { 0L }
    # Only material mismatches can include misses or transmissive first hits.
    # A shadow hit may itself be a transmission, so bound each set separately.
    $confirmed = if ($null -ne $screen -and ($sampling.Value.flags -band 32)) {
        [long]$screen.Value.proposed - $screen.Value.differentMaterial
    } else { 0L }
    $hardwarePath = $Rays - $Stats.shadowRays
    $shadowHits = [long]$Stats.shadowRays - $Stats.shadowVisible
    # Cached indices and UVs change shading work only. They do not replace
    # a physical segment or exempt the hit from the transmission budget.
    $cache = if ($null -ne $sampling) { $sampling.Value.PSObject.Properties['surfaceCache'] }
    if ($null -ne $cache -and ($cache.Value.eligible + $shadowHits -gt $Hits -or
        $cache.Value.eligible + $TransmissionSegments -gt $Hits)) {
        throw 'Inconsistent SceneGI surface cache physical hit counts.'
    }
    $logicalRays = $Rays + $reused
    $logicalHits = $Hits + $reused
    $primary = $hardwarePath + $reused
    $misses = $Rays - $Hits - $Stats.shadowVisible
    # A reused tail ends at a real diffuse intersection. It replaces no
    # first segment and leaves one fewer direction available for a miss.
    $radiance = if ($null -ne $sampling) { $sampling.Value.PSObject.Properties['radianceCache'] }
    if ($null -ne $radiance) {
        $r = $radiance.Value
        if ($r.eligible + $shadowHits -gt $Hits -or $r.eligible + $TransmissionSegments -gt $Hits -or
            $misses + $r.reused -gt $diffuse -or $diffuse + $Stats.shadowRays + $r.tailSegments -gt $Rays) {
            throw 'Inconsistent SceneGI radiance cache physical counts.'
        }
    }
    if ($hardwarePath -lt 0 -or $shadowHits -lt 0 -or $confirmed + $shadowHits -gt $Hits -or
        $confirmed + $TransmissionSegments -gt $Hits -or
        $TransmissionSegments + $Stats.lightEvaluations -gt $logicalHits -or
        (($null -ne $screen -or $null -ne $gather) -and
            $Stats.shadowRays -gt $TransmissionSegments + $Stats.lightEvaluations) -or
        ($null -ne $screen -and $screen.Value.hardwareFirst -gt $hardwarePath) -or
        $Stats.shadowTruncated -or $Stats.shadowVisible -gt $Stats.lightEvaluations -or
        $Stats.lightEvaluations -gt $maximum -or $Stats.shadowRays -gt [long]$Stats.lightEvaluations * $limit -or
        $Stats.lightEvaluations + $shadowHits -gt $logicalHits -or
        $misses -lt 0 -or $misses -gt $maximum -or $primary -lt $diffuse + $minimumReflections -or
        [Math]::Max($Reflected, ($logicalRays - $Reflected)) -gt $limit * $diffuse + $Stats.shadowRays -or
        $primary -gt $limit * $maximum -or $logicalRays - $Reflected -lt $diffuse -or
        $logicalRays - $Reflected -gt 2L * $limit * $diffuse -or $Reflected -gt 2L * $limit * $diffuse) {
        throw 'Inconsistent SceneGI path, light and visibility counts.'
    }
}

# Vulkan reports the same threshold as DX12. Only the Windows DX12 rounds
# are a mandatory realtime deadline in the four-scene delivery matrix.
function Get-SceneGIBudgetRole([string]$Api) {
    if ($Api -ceq 'dx12') { return 'hard' }
    if ($Api -ceq 'vulkan') { return 'reference' }
    throw "Unknown SceneGI timing backend $Api"
}
