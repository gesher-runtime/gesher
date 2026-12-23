# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# The Control Center's Install protected runtime card (issue #947,
# gesher-panel-protected-runtime.ps1): when it is offered, the exact elevated
# command it runs (the standard Setup's arguments for protected-runtime-setup.exe,
# with the runas verb), the outcome of each exit code (a declined administrator
# prompt only in the status line), and that the runtime's Setup starts only from
# the card's button, never on its own. Runs on Windows PowerShell 5.1 and
# PowerShell 7, on Windows and elsewhere; nothing is elevated or started.
param([string] $PanelPath = (Join-Path $PSScriptRoot '../../../tools/package/gesher-control-panel.ps1'))
$ErrorActionPreference = 'Stop'
$package = Split-Path ([IO.Path]::GetFullPath($PanelPath))
$repo = [IO.Path]::GetFullPath((Join-Path $package '../..'))
. (Join-Path $PSScriptRoot 'ControlCenterSource.ps1')
$script:Checks = 0
function Assert-Runtime([bool] $Condition, [string] $Message) {
    if (-not $Condition) { throw "FAIL: $Message" }
    $script:Checks++
}

$savedLanguage = $env:GESHER_PANEL_UI_LANGUAGE
$env:GESHER_PANEL_UI_LANGUAGE = 'en'
try { . (Join-Path $package 'gesher-ui.ps1') }
finally { $env:GESHER_PANEL_UI_LANGUAGE = $savedLanguage }
. (Join-Path $package 'gesher-runtime-files.ps1')
. (Join-Path $package 'gesher-panel-repair.ps1')
. (Join-Path $package 'gesher-panel-protected-runtime.ps1')

$fixture = Join-Path ([IO.Path]::GetTempPath()) ('gesher-protected-runtime-' + [guid]::NewGuid().ToString('N'))
try {
    # --- When the card is offered: a portable runtime directory (the ZIP's App
    # beside portable.marker, or a flat portable Setup directory) with its
    # protected-runtime-setup.exe, and a status that said the runtime is missing.
    $zipRoot = Join-Path $fixture 'GesherPortable'
    $zipApp = Join-Path $zipRoot 'App'
    $flat = Join-Path $fixture 'flat'
    $standard = Join-Path $fixture 'standard'
    $noSetup = Join-Path (Join-Path $fixture 'no-setup') 'App'
    foreach ($directory in $zipApp, $flat, $standard, $noSetup) { [void][IO.Directory]::CreateDirectory($directory) }
    [IO.File]::WriteAllText((Join-Path $zipRoot 'portable.marker'), '')
    [IO.File]::WriteAllText((Join-Path $flat 'portable.marker'), '')
    [IO.File]::WriteAllText((Join-Path (Split-Path -Parent $noSetup) 'portable.marker'), '')
    foreach ($directory in $zipApp, $flat, $standard) { [IO.File]::WriteAllText((Join-Path $directory 'protected-runtime-setup.exe'), 'setup') }
    Assert-Runtime (Test-PanelProtectedRuntimeSetupOffered $zipApp $true) 'A portable App directory with the runtime missing was not offered the button'
    Assert-Runtime (Test-PanelProtectedRuntimeSetupOffered $flat $true) 'A flat portable directory with the runtime missing was not offered the button'
    Assert-Runtime (-not (Test-PanelProtectedRuntimeSetupOffered $zipApp $false)) 'The button was offered with the runtime installed or the status unknown'
    Assert-Runtime (-not (Test-PanelProtectedRuntimeSetupOffered $standard $true)) 'A standard installation was offered the button'
    Assert-Runtime (-not (Test-PanelProtectedRuntimeSetupOffered $noSetup $true)) 'The button was offered without protected-runtime-setup.exe beside the runtime files'
    Assert-Runtime (-not (Test-PanelProtectedRuntimeSetupOffered '' $true)) 'The button was offered without a runtime directory'
    # A folder named protected-runtime-setup.exe is not the runtime's Setup.
    $folderSetup = Join-Path (Join-Path $fixture 'folder') 'App'
    [void][IO.Directory]::CreateDirectory((Join-Path $folderSetup 'protected-runtime-setup.exe'))
    [IO.File]::WriteAllText((Join-Path (Split-Path -Parent $folderSetup) 'portable.marker'), '')
    Assert-Runtime (-not (Test-PanelProtectedRuntimeSetupOffered $folderSetup $true)) 'A folder was taken for the runtime Setup'

    # The card follows the offer on every refresh, and its button starts the
    # runtime Setup only while offered.
    $script:ProtectedRuntimeView = @{ Card = [PSCustomObject]@{ Visibility = 'Collapsed' }; Button = [PSCustomObject]@{ IsEnabled = $true } }
    $here = $zipApp
    $root = Join-Path $zipRoot 'Data'
    $script:ProtectedRuntimeMissing = $true
    Update-ProtectedRuntimeView
    Assert-Runtime ([string]$script:ProtectedRuntimeView.Card.Visibility -ceq 'Visible') 'The card was not shown for a missing runtime'
    $script:ProtectedRuntimeMissing = $false
    Update-ProtectedRuntimeView
    Assert-Runtime ([string]$script:ProtectedRuntimeView.Card.Visibility -ceq 'Collapsed') 'The card stayed after the runtime was installed'
    $here = $standard
    $script:ProtectedRuntimeMissing = $true
    Update-ProtectedRuntimeView
    Assert-Runtime ([string]$script:ProtectedRuntimeView.Card.Visibility -ceq 'Collapsed') 'The card was shown in a standard installation'
    $script:ProtectedRuntimeView = $null
    Update-ProtectedRuntimeView

    # --- The elevated command: the runtime's own Setup, the runas verb and the
    # standard Setup's exact arguments (gesher.iss).
    $log = Join-Path $root 'logs/protected-runtime-setup.log'
    Assert-Runtime ((Get-PanelProtectedRuntimeSetupLog $root) -ceq (Join-Path (Join-Path $root 'logs') 'protected-runtime-setup.log')) 'The runtime Setup log is not in the profile logs folder a diagnostics export collects'
    $expected = '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /LOG="' + $log + '"'
    Assert-Runtime ((Get-PanelProtectedRuntimeSetupArguments $log) -ceq $expected) "Unexpected runtime Setup arguments: $(Get-PanelProtectedRuntimeSetupArguments $log)"
    $setupIss = [IO.File]::ReadAllText((Join-Path $package 'gesher.iss'))
    Assert-Runtime ($setupIss.Contains("RuntimeInstalled := ShellExec('runas', RuntimeSetup,") -and
        $setupIss.Contains("'/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /LOG=""' + RuntimeLog + '""',")) 'The standard Setup no longer runs the runtime Setup with these arguments'
    foreach ($invalid in @($null, '', 'protected-runtime-setup.log', ($log + '" /DIR="x'))) {
        $refused = $false
        try { [void](Get-PanelProtectedRuntimeSetupArguments $invalid) } catch { $refused = $true }
        Assert-Runtime $refused "Arguments were built for the log path '$invalid'"
    }
    $setup = Join-Path $zipApp 'protected-runtime-setup.exe'
    $owned = New-PanelProtectedRuntimeSetupStartInfo $setup $log 4242
    Assert-Runtime ($owned.FileName -ceq $setup -and $owned.Arguments -ceq $expected -and $owned.UseShellExecute -and $owned.Verb -ceq 'runas' -and
        $owned.WindowStyle -eq [Diagnostics.ProcessWindowStyle]::Hidden -and $owned.WorkingDirectory -ceq $zipApp -and
        $owned.ErrorDialog -and $owned.ErrorDialogParentHandle -eq [IntPtr]4242) 'The elevated start is not the runtime Setup with runas, owned by the Control Center window'
    $unowned = New-PanelProtectedRuntimeSetupStartInfo $setup $log
    Assert-Runtime ($unowned.FileName -ceq $setup -and $unowned.Verb -ceq 'runas' -and $unowned.UseShellExecute -and -not $unowned.ErrorDialog -and
        $unowned.ErrorDialogParentHandle -eq [IntPtr]::Zero) 'Without a window handle the elevated start changed'
    $refused = $false
    try { [void](New-PanelProtectedRuntimeSetupStartInfo 'protected-runtime-setup.exe' $log) } catch { $refused = $true }
    Assert-Runtime $refused 'A relative runtime Setup path was started'
    # Invoke-PanelProtectedRuntimeSetup starts exactly what the builder returns from the
    # runtime directory, and reports a declined administrator prompt as 1223.
    $invokeSource = (Get-Command Invoke-PanelProtectedRuntimeSetup).Definition
    Assert-Runtime ($invokeSource.Contains('$setup = Join-Path $Here $script:PanelProtectedRuntimeSetupName') -and
        $invokeSource.Contains('$start = New-PanelProtectedRuntimeSetupStartInfo $setup $Log $WindowHandle') -and
        $invokeSource.Contains('[Diagnostics.Process]::Start($start)') -and
        $invokeSource.Contains('$cause -is [ComponentModel.Win32Exception] -and $cause.NativeErrorCode -eq 1223) { return 1223 }') -and
        $invokeSource.Contains('$process.WaitForExit(); return [int]$process.ExitCode')) 'The elevated start no longer runs the builder''s command, waits for it, or reports a declined prompt as 1223'
    Assert-Runtime ($script:PanelProtectedRuntimeSetupName -ceq 'protected-runtime-setup.exe') 'The runtime Setup has another name'
    # No runtime Setup beside the runtime files: nothing is started, and no log folder is made.
    $missingLog = Join-Path $fixture 'missing-profile/logs/protected-runtime-setup.log'
    Assert-Runtime ((Invoke-PanelProtectedRuntimeSetup $noSetup $missingLog) -eq 2 -and
        -not (Test-Path -LiteralPath (Split-Path -Parent $missingLog))) 'A missing runtime Setup did not report code 2 without starting anything'

    # --- Outcomes, in both languages.
    $webViewLog = Join-Path $fixture 'webview2.log'
    $brokerIss = [IO.File]::ReadAllText((Join-Path $package 'gesher-usb-broker.iss'))
    Assert-Runtime ($brokerIss.Contains("Result := '" + $script:PanelProtectedRuntimeWebView2Reason + " ' +")) 'The runtime Setup no longer gives this WebView2 reason'
    [IO.File]::WriteAllText($webViewLog, "2026-12-23 10:00:00.000   Log opened.`r`n2026-12-23 10:00:01.000   PrepareToInstall failed: " +
        $script:PanelProtectedRuntimeWebView2Reason + " Run Microsoft's Evergreen Runtime installer as administrator, then retry Setup.`r`n")
    $otherLog = Join-Path $fixture 'other.log'
    [IO.File]::WriteAllText($otherLog, "2026-12-23 10:00:01.000   PrepareToInstall failed: Setup requires its fixed, protected Program Files destination.`r`n")
    Assert-Runtime (Test-PanelProtectedRuntimeSetupNeedsWebView2 $webViewLog) 'The WebView2 reason was not read from the log'
    Assert-Runtime (-not (Test-PanelProtectedRuntimeSetupNeedsWebView2 $otherLog)) 'Another reason was read as WebView2'
    Assert-Runtime (-not (Test-PanelProtectedRuntimeSetupNeedsWebView2 (Join-Path $fixture 'no-such.log'))) 'A missing log was read as WebView2'
    foreach ($language in 'en', 'he') {
        $script:GesherUiLanguage = $language
        Assert-Runtime ((Get-PanelProtectedRuntimeSetupMessage 0) -ceq (Get-GesherText 'cp_protected_runtime_setup_done')) "Success lost its text ($language)"
        Assert-Runtime ((Get-PanelProtectedRuntimeSetupMessage 1223) -ceq (Get-GesherText 'cp_protected_runtime_setup_cancelled')) "A declined prompt lost its text ($language)"
        Assert-Runtime ((Get-PanelProtectedRuntimeSetupMessage 7 $true) -ceq (Get-GesherText 'cp_protected_runtime_setup_webview2')) "A missing WebView2 lost its text ($language)"
        foreach ($code in 1, 2, 5, 7, 20) {
            $text = Get-PanelProtectedRuntimeSetupMessage $code
            Assert-Runtime ($text -ceq (Get-GesherText 'cp_protected_runtime_setup_failed' @($code)) -and $text.Contains([string]$code)) "Exit code $code was not reported with its code ($language)"
        }
        foreach ($key in 'cp_protected_runtime_setup_title', 'cp_protected_runtime_setup_heading', 'cp_protected_runtime_setup_note',
                'cp_protected_runtime_setup_button', 'cp_protected_runtime_setup_running') {
            $text = Get-GesherText $key
            Assert-Runtime (-not [string]::IsNullOrWhiteSpace($text) -and $text -cne $key) "$key has no $language text"
        }
        $distinct = @(0, 1223, 1 | ForEach-Object { Get-PanelProtectedRuntimeSetupMessage $_ }) + @(Get-PanelProtectedRuntimeSetupMessage 7 $true) | Select-Object -Unique
        Assert-Runtime (@($distinct).Count -eq 4) "Two outcomes share one text ($language)"
    }
    $script:GesherUiLanguage = 'en'

    # The result dialogs, with the panel's own dialogs, status line and action starter replaced.
    function Show-ModernConfirmDialog {
        param([Parameter(Mandatory)][string] $Title, [Parameter(Mandatory)][string] $Message, [string] $Detail = $null,
            [string] $ConfirmText = '', [string] $CancelText = '', [switch] $IsDanger, [switch] $IsWarning, $IconImage = $null,
            [string] $SubTitle = $null, [switch] $CancelIsDefault, [string] $SpecialAccessPackage = $null, [switch] $CloseOnly,
            [string] $AlternativeText = $null, $OwnerWindow = $null)
        $script:Shown.Add([PSCustomObject]@{ Kind = 'confirm'; Title = $Title; Message = $Message; Confirm = $ConfirmText; Cancel = $CancelText })
        return $script:Answer
    }
    function Show-ModernMessageDialog([string] $Title, [string] $Message, [bool] $IsError, [switch] $OfferPermissionRepair) {
        $script:Shown.Add([PSCustomObject]@{ Kind = 'message'; Title = $Title; Message = $Message; IsError = $IsError })
    }
    function Start-PanelAction([string] $operation, $request, [string] $message = '') {
        $script:Actions.Add([PSCustomObject]@{ Operation = $operation; Request = $request; Message = $message })
        return $true
    }
    function Reset-Dialogs([bool] $Answer) {
        $script:Shown = [Collections.Generic.List[object]]::new()
        $script:Actions = [Collections.Generic.List[object]]::new()
        $script:Answer = $Answer
        $script:statusMessage = [PSCustomObject]@{ Text = 'Ready' }
    }
    $title = Get-GesherText 'cp_protected_runtime_setup_title'
    Reset-Dialogs $true
    Assert-Runtime (Show-PanelProtectedRuntimeSetupResult 0 $log) 'An installed runtime did not start the device after the user agreed'
    Assert-Runtime ($script:Shown.Count -eq 1 -and $script:Shown[0].Kind -eq 'confirm' -and $script:Shown[0].Title -ceq $title -and
        $script:Shown[0].Message -ceq (Get-GesherText 'cp_protected_runtime_setup_done') -and $script:Shown[0].Confirm -ceq (Get-GesherText 'cp_btn_start') -and
        $script:Shown[0].Cancel -ceq (Get-GesherText 'cp_permission_repair_later')) 'An installed runtime did not offer Start Device or Not now'
    Assert-Runtime ($script:Actions.Count -eq 1 -and $script:Actions[0].Operation -ceq 'Device' -and $script:Actions[0].Request.Command -ceq 'start') 'Start Device did not start the device'
    Reset-Dialogs $false
    Assert-Runtime (-not (Show-PanelProtectedRuntimeSetupResult 0 $log) -and $script:Actions.Count -eq 0) 'Not now started the device'
    # A declined administrator prompt: no dialog, only the status line.
    Reset-Dialogs $true
    Assert-Runtime (-not (Show-PanelProtectedRuntimeSetupResult 1223 $log)) 'A declined prompt started something'
    Assert-Runtime ($script:Shown.Count -eq 0 -and $script:Actions.Count -eq 0 -and
        $script:statusMessage.Text -ceq (Get-GesherText 'cp_protected_runtime_setup_cancelled')) 'A declined prompt was not reported quietly in the status line'
    foreach ($case in @(@{ Code = 7; Log = $webViewLog; Text = (Get-GesherText 'cp_protected_runtime_setup_webview2') },
            @{ Code = 7; Log = $otherLog; Text = (Get-GesherText 'cp_protected_runtime_setup_failed' @(7)) },
            @{ Code = 20; Log = $null; Text = (Get-GesherText 'cp_protected_runtime_setup_failed' @(20)) },
            @{ Code = 2; Log = $missingLog; Text = (Get-GesherText 'cp_protected_runtime_setup_failed' @(2)) })) {
        Reset-Dialogs $true
        Assert-Runtime (-not (Show-PanelProtectedRuntimeSetupResult $case.Code $case.Log)) "Exit code $($case.Code) started something"
        Assert-Runtime ($script:Shown.Count -eq 1 -and $script:Shown[0].Kind -eq 'message' -and $script:Shown[0].IsError -and $script:Shown[0].Title -ceq $title -and
            $script:Shown[0].Message -ceq $case.Text -and $script:Actions.Count -eq 0) "Exit code $($case.Code) was not reported as an error with its reason"
    }

    # The button's action: the runtime Setup, its log in the profile and the
    # Control Center window's handle, while offered; nothing otherwise.
    $here = $zipApp
    $root = Join-Path $zipRoot 'Data'
    $script:ProtectedRuntimeMissing = $true
    Reset-Dialogs $true
    Assert-Runtime (Start-PanelProtectedRuntimeSetup) 'The button did not start the runtime Setup'
    Assert-Runtime ($script:Actions.Count -eq 1 -and $script:Actions[0].Operation -ceq 'ProtectedRuntimeSetup' -and
        $script:Actions[0].Request.Log -ceq (Get-PanelProtectedRuntimeSetupLog $root) -and $script:Actions[0].Request.WindowHandle -eq 0 -and
        $script:Actions[0].Message -ceq (Get-GesherText 'cp_protected_runtime_setup_running') -and $script:Shown.Count -eq 0) 'The button started something else, or asked first'
    $script:ProtectedRuntimeMissing = $false
    Reset-Dialogs $true
    Assert-Runtime (-not (Start-PanelProtectedRuntimeSetup) -and $script:Actions.Count -eq 0) 'The runtime Setup started with the runtime installed'
    $here = $standard
    $script:ProtectedRuntimeMissing = $true
    Assert-Runtime (-not (Start-PanelProtectedRuntimeSetup) -and $script:Actions.Count -eq 0) 'The runtime Setup started from a standard installation'
} finally {
    Remove-Item -LiteralPath $fixture -Recurse -Force -ErrorAction SilentlyContinue
}

# --- Never on its own: the runtime Setup starts only from the card's button. The
# Control Center calls Start-PanelProtectedRuntimeSetup only in that button's Click
# handler; only that function starts the ProtectedRuntimeSetup action; only the
# action worker runs the elevated Setup; and the device's status is read with the
# status query alone, which never starts or installs anything.
$tokens = $null; $parseErrors = $null
$panelSource = Get-ControlCenterSource $PanelPath
$ast = [Management.Automation.Language.Parser]::ParseInput($panelSource, [ref]$tokens, [ref]$parseErrors)
if ($parseErrors.Count) { throw ($parseErrors | Out-String) }
$calls = @($ast.FindAll({ param($node)
    $node -is [Management.Automation.Language.CommandAst] -and $node.GetCommandName() -ceq 'Start-PanelProtectedRuntimeSetup' }, $true))
Assert-Runtime ($calls.Count -eq 1) "Start-PanelProtectedRuntimeSetup is called $($calls.Count) times"
$handler = $calls[0].Parent
while ($handler -and -not ($handler -is [Management.Automation.Language.InvokeMemberExpressionAst])) { $handler = $handler.Parent }
Assert-Runtime ($handler -and $handler.Member.Value -ceq 'Add_Click' -and $handler.Expression.Extent.Text -ceq '$script:ProtectedRuntimeView.Button') 'Start-PanelProtectedRuntimeSetup is not called from the button''s Click handler alone'
Assert-Runtime ($panelSource.Contains("`$script:ProtectedRuntimeView = @{ Card = `$window.FindName('ProtectedRuntimeCard'); Button = `$window.FindName('BtnInstallProtectedRuntime') }")) 'The Control Center does not bind the home screen card and button'
$operations = @($ast.FindAll({ param($node)
    $node -is [Management.Automation.Language.StringConstantExpressionAst] -and $node.Value -ceq 'ProtectedRuntimeSetup' }, $true))
Assert-Runtime ($operations.Count -eq 1) "The ProtectedRuntimeSetup action is named $($operations.Count) times in the Control Center"
$starter = $operations[0].Parent
while ($starter -and -not ($starter -is [Management.Automation.Language.FunctionDefinitionAst])) { $starter = $starter.Parent }
Assert-Runtime ($starter -and $starter.Name -ceq 'Start-PanelProtectedRuntimeSetup') 'The ProtectedRuntimeSetup action is started outside the button''s function'
$invokers = @($ast.FindAll({ param($node)
    $node -is [Management.Automation.Language.CommandAst] -and $node.GetCommandName() -ceq 'Invoke-PanelProtectedRuntimeSetup' }, $true))
Assert-Runtime ($invokers.Count -eq 0) 'The Control Center runs the elevated runtime Setup on its UI thread'
$actions = [IO.File]::ReadAllText((Join-Path $package 'gesher-panel-actions.ps1'))
Assert-Runtime (([regex]::Matches($actions, 'Invoke-PanelProtectedRuntimeSetup ')).Count -eq 1 -and
    $actions.Contains("'ProtectedRuntimeSetup' {") -and
    $actions.Contains('$outcome.RuntimeSetupResult = Invoke-PanelProtectedRuntimeSetup $here ([string]$request.Log) ([int64]$request.WindowHandle)')) 'The action worker no longer runs the runtime Setup for the ProtectedRuntimeSetup action alone'
foreach ($name in 'Update-ProtectedRuntimeView', 'Refresh-Dashboard', 'Invoke-LiveRefreshTick', 'Get-PrivateDeviceStatus', 'Get-StateStamp', 'Invoke-PanelHeartbeat') {
    $definition = @($ast.FindAll({ param($node)
        $node -is [Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -ceq $name }, $true))
    Assert-Runtime ($definition.Count -eq 1) "Expected one production function: $name"
    $text = $definition[0].Extent.Text
    Assert-Runtime (-not $text.Contains('Start-PanelProtectedRuntimeSetup') -and -not $text.Contains('ProtectedRuntimeSetup''') -and
        -not $text.Contains('protected-runtime-setup')) "$name starts the runtime Setup on its own"
}
$refresh = @($ast.FindAll({ param($node)
    $node -is [Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -ceq 'Refresh-Dashboard' }, $true))[0].Extent.Text
$deviceAt = $refresh.IndexOf('Update-DeviceView (Get-DeviceStatus)'); $cardAt = $refresh.IndexOf('Update-ProtectedRuntimeView')
Assert-Runtime ($deviceAt -ge 0 -and $cardAt -gt $deviceAt) 'Refresh-Dashboard no longer updates the card after reading the device status'
$status = @($ast.FindAll({ param($node)
    $node -is [Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -ceq 'Get-PrivateDeviceStatus' }, $true))[0].Extent.Text
Assert-Runtime ($status.Contains('if ($LASTEXITCODE -eq 1060) { $script:ProtectedRuntimeMissing = $true }') -and
    $status.Contains('$reply = (& $native status 2>$null | Out-String).Trim()')) 'The device status no longer reads a missing runtime from the status query'
# The home screen's card: hidden until offered, with the button the Control Center binds.
[xml]$homePage = [IO.File]::ReadAllText((Join-Path $package 'gesher-panel-page-home.xaml'))
$namespaces = [Xml.XmlNamespaceManager]::new($homePage.NameTable)
$namespaces.AddNamespace('wpf', 'http://schemas.microsoft.com/winfx/2006/xaml/presentation')
$card = $homePage.SelectSingleNode("//wpf:Border[@Name='ProtectedRuntimeCard']", $namespaces)
Assert-Runtime ($card -and $card.GetAttribute('Visibility') -ceq 'Collapsed') 'The home screen card is not hidden until offered'
$button = $card.SelectSingleNode(".//wpf:Button[@Name='BtnInstallProtectedRuntime']", $namespaces)
Assert-Runtime ($button -and $button.GetAttribute('Content') -ceq '{DynamicResource Text_cp_protected_runtime_setup_button}') 'The card has no Install protected runtime button'
Assert-Runtime ($card.OuterXml.Contains('{DynamicResource Text_cp_protected_runtime_setup_note}')) 'The card does not explain the button'
Write-Host "Control Center protected runtime installation: $script:Checks checks passed"
