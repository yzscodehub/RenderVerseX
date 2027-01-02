# Both scene tools require a backend-authored exit report in addition to
# the SampleRunner diagnostics snapshot.
function Get-SceneValidationReportVariable([string]$Backend) {
    switch ($Backend) {
        'dx12' { 'RVX_DX12_DEBUG_QUEUE_REPORT_PATH' }
        'vulkan' { 'RVX_VULKAN_VALIDATION_REPORT_PATH' }
        default { throw "No native validation report is defined for $Backend." }
    }
}

function Assert-SceneValidationEvidence(
    [string]$Backend,
    [string]$Path,
    [object]$Diagnostics,
    [switch]$RequireNoWarnings
) {
    $native = Get-Content -LiteralPath $Path -Raw | ConvertFrom-Json -AsHashtable
    $available = $native.available -eq $true -and $native.readComplete -eq $true
    $schemaValid = if ($Backend -eq 'dx12') {
        $native.schema -ceq 'RVX.DX12DebugQueue' -and $native.schemaVersion -eq 1 -and
        $native.debugLayerEnabled -eq $true -and $native.criticalMessagesVisible -eq $true
    } else {
        $native.schema -ceq 'RVX.VulkanValidation' -and $native.schemaVersion -eq 1 -and
        $native.validationEnabled -eq $true -and $native.messengerCreated -eq $true -and
        $native.coverage -ceq 'warning-error-through-instance-destruction' -and $native.messageCount -eq 0
    }
    if (-not $available -or -not $schemaValid -or $native.passed -ne $true -or
        $native.errorCount -ne 0 -or $native.corruptionCount -ne 0 -or
        $Diagnostics.nativeValidationAvailable -ne $true -or
        $Diagnostics.nativeValidationEnabled -ne $true -or
        $Diagnostics.nativeValidationReadComplete -ne $true -or
        $Diagnostics.nativeValidationErrorCount -ne 0 -or
        $Diagnostics.nativeValidationCorruptionCount -ne 0 -or
        (($RequireNoWarnings -or $Backend -eq 'vulkan') -and
         ($native.warningCount -ne 0 -or $Diagnostics.nativeValidationWarningCount -ne 0))) {
        throw "Incomplete or failed $Backend native validation evidence: $Path"
    }
}
