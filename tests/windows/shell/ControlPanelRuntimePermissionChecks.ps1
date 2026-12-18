# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Runtime permission center: protocol parsing and safe read-only presentation.
param(
    [string] $PanelPath = (Join-Path $PSScriptRoot '../../../tools/package/gesher-control-panel.ps1')
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ControlCenterSource.ps1')
Set-StrictMode -Version 2
$script:Checks = 0
function Assert-Runtime([bool] $value, [string] $message) {
    if (-not $value) { throw "FAIL: $message" }
    $script:Checks++
}
$source = Get-ControlCenterSource $PanelPath
$tokens = $null; $errors = $null
$null = [System.Management.Automation.Language.Parser]::ParseInput($source,[ref]$tokens,[ref]$errors)
if ($errors.Count) { throw ($errors | Out-String) }
Assert-Runtime ($source.Contains("RuntimePermissionPackage")) 'App info does not pass the runtime permission package'
Assert-Runtime ($source.Contains("Start-PanelSpecialAccess") -and $source.Contains("'runtime-permissions'")) 'Runtime permission command is not connected to the host launcher'
Assert-Runtime ($source.Contains('Editable') -and $source.Contains('RuntimePermissionPanel')) 'Read-only runtime permission presentation is missing'
$xamlPath = Join-Path (Split-Path $PanelPath) 'gesher-panel-confirm.xaml'
[xml]$dialogXaml = [IO.File]::ReadAllText($xamlPath)
foreach ($name in 'RuntimePermissionPanel','RuntimePermissionList','SwitchPanel','SwitchList') {
    Assert-Runtime ($null -ne $dialogXaml.SelectSingleNode("//*[@Name='$name']")) "Missing permission dialog control: $name"
}

$accessPath = Join-Path (Split-Path $PanelPath) 'gesher-panel-access.ps1'
. $accessPath
$hebrewCamera = Get-PanelRuntimePermissionLabel 'android.permission.CAMERA' $true
$englishCamera = Get-PanelRuntimePermissionLabel 'android.permission.CAMERA' $false
Assert-Runtime ($hebrewCamera -eq 'מצלמה' -and $englishCamera -eq 'Camera') 'Known permissions must have readable Hebrew and English labels'
Assert-Runtime ((Get-PanelRuntimePermissionGroupLabel 'android.permission-group.LOCATION' $true) -eq 'מיקום') 'Permission groups must have localized labels'
$name = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes('android.permission.CAMERA'))
$group = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes('android.permission-group.CAMERA'))
$rows = @(
    "permission`t$name`t$group`tgranted`teditable`t0",
    "permission`t$([Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes('android.permission.INTERNET')))`t`tgranted`treadonly`t0"
)
$parsed = @(ConvertFrom-RuntimePermissionsOutput $rows)
Assert-Runtime ($parsed.Count -eq 2) 'Runtime permission rows were not parsed'
Assert-Runtime ($parsed[0].Permission -ceq 'android.permission.CAMERA' -and $parsed[0].Group -ceq 'android.permission-group.CAMERA') 'UTF-8/base64 fields were decoded incorrectly'
Assert-Runtime ($parsed[0].Granted -and $parsed[0].Editable) 'Granted editable state was lost'
Assert-Runtime (-not $parsed[1].Editable -and $parsed[1].Granted) 'Read-only permissions must remain non-editable'
Assert-Runtime (@(ConvertFrom-RuntimePermissionsOutput @('permission`tbad`tbad`tunknown`teditable`t0')).Count -eq 0) 'Malformed rows must be ignored'
$setPermission = [PSCustomObject]@{ ExitCode = 0; Lines = @("permission`t$name`tgranted`tok") }
Assert-Runtime ((Read-SetRuntimePermissionResult $setPermission 'android.permission.CAMERA') -eq $true) 'A confirmed grant must be reported as granted'
$denyPermission = [PSCustomObject]@{ ExitCode = 0; Lines = @("permission`t$name`tdenied`tok") }
Assert-Runtime ((Read-SetRuntimePermissionResult $denyPermission 'android.permission.CAMERA') -eq $false) 'A confirmed denial must be reported as denied'
$notApplied = [PSCustomObject]@{ ExitCode = 0; Lines = @("permission`t$name`tdenied`tchanged") }
Assert-Runtime ($null -eq (Read-SetRuntimePermissionResult $notApplied 'android.permission.CAMERA')) 'A change that did not reach the requested state must be treated as failure'
Write-Output "ControlPanelRuntimePermissionChecks: $script:Checks checks passed"
