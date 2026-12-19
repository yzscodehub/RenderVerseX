#Requires -Version 7.0
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
. (Join-Path $PSScriptRoot 'NativeSceneEvidence.ps1')

$diagnostics = [pscustomobject]@{
    nativeValidationAvailable = $true
    nativeValidationEnabled = $true
    nativeValidationReadComplete = $true
    nativeValidationWarningCount = 0
    nativeValidationErrorCount = 0
    nativeValidationCorruptionCount = 0
}

# Supply reports in memory without starting a sample or touching capture output.
function Get-Content([string]$LiteralPath, [switch]$Raw) {
    $script:fixture | ConvertTo-Json
}

$script:fixture = [ordered]@{
    schema = 'RVX.VulkanValidation'
    schemaVersion = 1
    validationEnabled = $true
    messengerCreated = $true
    coverage = 'warning-error-through-instance-destruction'
    available = $true
    readComplete = $true
    messageCount = 0
    warningCount = 0
    errorCount = 0
    corruptionCount = 0
    passed = $true
}

function Assert-Rejected([string]$Backend) {
    try {
        Assert-SceneValidationEvidence $Backend 'mock-native.json' $diagnostics
    } catch {
        if ($_.Exception.Message -like "Incomplete or failed $Backend native validation evidence*") {
            return
        }
        throw
    }
    throw "Rejected $Backend report was accepted."
}

if ((Get-SceneValidationReportVariable vulkan) -cne 'RVX_VULKAN_VALIDATION_REPORT_PATH' -or
    (Get-SceneValidationReportVariable dx12) -cne 'RVX_DX12_DEBUG_QUEUE_REPORT_PATH') {
    throw 'Native validation report variable changed.'
}
Assert-SceneValidationEvidence vulkan 'mock-native.json' $diagnostics
$script:fixture.messengerCreated = $false
Assert-Rejected vulkan
$script:fixture.messengerCreated = $true
$script:fixture.messageCount = 1
$script:fixture.warningCount = 1
Assert-Rejected vulkan
$script:fixture.messageCount = 0
$script:fixture.warningCount = 0
$diagnostics.nativeValidationReadComplete = $false
Assert-Rejected vulkan
$diagnostics.nativeValidationReadComplete = $true
Assert-Rejected dx12

$script:fixture.schema = 'RVX.DX12DebugQueue'
$script:fixture.debugLayerEnabled = $true
$script:fixture.criticalMessagesVisible = $true
Assert-SceneValidationEvidence dx12 'mock-native.json' $diagnostics -RequireNoWarnings
$script:fixture.criticalMessagesVisible = $false
Assert-Rejected dx12
Write-Output 'Native evidence accepted for both APIs and rejected for incomplete, incorrect or dirty diagnostics.'
