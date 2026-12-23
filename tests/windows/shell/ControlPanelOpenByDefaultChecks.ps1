# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# The app's Open by default screen (issue #887; docs/app-links.md): run the production
# functions that read and change it through `gesher-app open-by-default`. The device's side
# (OpenByDefault.java over DomainVerifications) has its own host contracts
# (tools/test_app_links_contracts.py); here the launcher is a stand-in, and on Windows the
# WPF dialog runs with a scripted launcher.
param(
    [string] $PanelPath = (Join-Path $PSScriptRoot '../../../tools/package/gesher-control-panel.ps1'),
    [string] $UiMessagesPath = (Join-Path $PSScriptRoot '../../../tools/package/ui-messages.json')
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ControlCenterSource.ps1')
Set-StrictMode -Version 2
$script:Checks = 0
function Assert-Links([bool] $value, [string] $message) {
    if (-not $value) { throw "FAIL: $message" }
    $script:Checks++
}

$tokens = $null; $parseErrors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseInput(
    (Get-ControlCenterSource $PanelPath), [ref]$tokens, [ref]$parseErrors)
if ($parseErrors.Count) { throw ($parseErrors | Out-String) }
foreach ($name in 'Test-PanelLinkDomain', 'ConvertFrom-OpenByDefaultOutput', 'Read-OpenByDefaultResult',
        'Get-OpenByDefaultArguments', 'Get-AppOpenByDefault', 'Set-AppOpenByDefault', 'Get-PanelAppLabel',
        'Set-PanelOpenByDefaultVisible', 'Add-PanelVisitMutations', 'Initialize-PanelOpenByDefaultControls',
        'Test-PanelPackageName', 'Write-PanelLog', 'Invoke-PanelSpecialAccess') {
    $functions = @($ast.FindAll({
        param($node)
        $node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq $name
    }, $true))
    if ($functions.Count -ne 1) { throw "Expected one production function: $name" }
    . ([scriptblock]::Create($functions[0].Extent.Text))
}
$catalog = Get-Content -LiteralPath $UiMessagesPath -Raw -Encoding UTF8 | ConvertFrom-Json
foreach ($key in 'cp_links_title', 'cp_links_intro', 'cp_links_footer', 'cp_links_open_supported', 'cp_links_category',
        'cp_links_verified', 'cp_links_verified_note', 'cp_links_supported', 'cp_links_opens_in', 'cp_links_none',
        'cp_links_loading', 'cp_links_unavailable', 'cp_links_failed') {
    $entry = $catalog.messages.$key
    Assert-Links ($null -ne $entry -and $entry.en -and $entry.he -and $entry.en -ne $entry.he) "Both languages have $key"
}

# The device's rows among the launcher's other output (OpenByDefault.rows).
$tab = "`t"
$parsed = ConvertFrom-OpenByDefaultOutput @(
    'gesher-app: the device is running',
    "open-by-default${tab}links${tab}disallowed`r",
    "open-by-default${tab}link${tab}example.com${tab}verified",
    "open-by-default${tab}link${tab}*.example.org${tab}selected",
    "open-by-default${tab}link${tab}plain.example.net${tab}none${tab}com.example.other${tab}selected",
    "open-by-default${tab}link${tab}%d7%a9.example${tab}none${tab}com.example.other${tab}verified",
    "open-by-default${tab}link${tab}bad name.example${tab}none",
    "open-by-default${tab}link${tab}x.example${tab}approved",
    "open-by-default${tab}link${tab}y.example${tab}none${tab}not a package${tab}verified",
    "open-by-default${tab}link${tab}z.example${tab}none${tab}com.example.other",
    "Open-By-Default${tab}link${tab}w.example${tab}none",
    "special-access${tab}link${tab}v.example${tab}none",
    '')
Assert-Links ($null -ne $parsed -and -not $parsed.Allowed) 'Open supported links reads off (CRLF)'
Assert-Links (@($parsed.Links).Count -eq 4) "Only well-formed link rows are read ($(@($parsed.Links).Count))"
Assert-Links ($parsed.Links[0].Domain -ceq 'example.com' -and $parsed.Links[0].State -ceq 'verified' -and $null -eq $parsed.Links[0].Owner) 'A verified link reads verified'
Assert-Links ($parsed.Links[1].Name -ceq '*.example.org' -and $parsed.Links[1].State -ceq 'selected') 'A wildcard link keeps its name'
Assert-Links ($parsed.Links[2].Owner -ceq 'com.example.other' -and $parsed.Links[2].OwnerState -ceq 'selected') 'Another app''s selection is read'
Assert-Links ($parsed.Links[3].Domain -ceq '%d7%a9.example' -and $parsed.Links[3].Name -ceq ([string][char]0x05E9 + '.example') -and
    $parsed.Links[3].OwnerState -ceq 'verified') 'An internationalized link is shown decoded and passed back encoded'
Assert-Links ($null -eq (ConvertFrom-OpenByDefaultOutput @("open-by-default${tab}link${tab}example.com${tab}verified"))) 'Without the switch row there is no answer'
$empty = ConvertFrom-OpenByDefaultOutput @("open-by-default${tab}links${tab}allowed")
Assert-Links ($null -ne $empty -and $empty.Allowed -and @($empty.Links).Count -eq 0) 'An app declaring no links has an empty list, not a failure'
Assert-Links ($null -eq (Read-OpenByDefaultResult ([PSCustomObject]@{ ExitCode = 1; Lines = @("open-by-default${tab}links${tab}allowed") }))) 'A failed launcher is not read as an answer'

# The production process boundary (Windows PowerShell runs the launcher script): a protected
# device runs a choice elevated, which returns only its exit code, so a successful choice
# with no output is followed by one read of the state, never by a repeated choice.
if ($env:OS -eq 'Windows_NT') {
    $here = Join-Path ([IO.Path]::GetTempPath()) ('gesher-open-by-default-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $here | Out-Null
    $script:SpecialAccessTimeoutMs = 120000
    try {
        [IO.File]::WriteAllText((Join-Path $here 'gesher-app.ps1'), @'
param([Parameter(ValueFromRemainingArguments)] [string[]] $Arguments = @())
[IO.File]::AppendAllText((Join-Path $PSScriptRoot 'links.log'), ($Arguments -join '|') + [Environment]::NewLine)
switch ($Arguments -join '|') {
    'open-by-default|com.example.app|select|example.com' { exit 0 }
    'open-by-default|com.example.app' { Write-Output "open-by-default`tlinks`tallowed"; Write-Output "open-by-default`tlink`texample.com`tselected"; exit 0 }
    default { exit 1 }
}
'@)
        $result = Invoke-PanelSpecialAccess @('com.example.app', 'select', 'example.com') 'open-by-default'
        $answer = Read-OpenByDefaultResult $result
        Assert-Links ($null -ne $answer -and $answer.Links[0].State -ceq 'selected') 'A silent elevated choice is followed by the state'
        $result = Invoke-PanelSpecialAccess @('com.example.app', 'deny') 'open-by-default'
        Assert-Links ($result.ExitCode -eq 1) 'A failed choice keeps its exit status'
        $calls = [IO.File]::ReadAllLines((Join-Path $here 'links.log'))
        Assert-Links (($calls -join ',') -ceq 'open-by-default|com.example.app|select|example.com,open-by-default|com.example.app,open-by-default|com.example.app|deny') "Only a successful silent choice triggers one read: $($calls -join ',')"
    } finally {
        Start-Sleep -Milliseconds 200
        Remove-Item -LiteralPath $here -Recurse -Force -ErrorAction SilentlyContinue
    }
}

# The launcher boundary: answers scripted per call, every call recorded.
$script:Calls = [Collections.Generic.List[string]]::new()
$script:Answer = $null
function Invoke-PanelSpecialAccess([string[]] $arguments, [string] $command) {
    $script:Calls.Add($command + ' ' + ($arguments -join ' '))
    return $script:Answer
}
foreach ($bad in '', 'a', 'com', 'bad name.app', 'com.example.app;calc', 'com.example.app -Command x', '1com.example',
        'com..example', "com.example`tapp", ('a.' + ('b' * 260))) {
    Assert-Links ($null -eq (Get-AppOpenByDefault $bad)) "An invalid package is refused: $bad"
    Assert-Links ($null -eq (Set-AppOpenByDefault $bad 'allow')) "An invalid package is not changed: $bad"
}
foreach ($operation in '', 'status', 'Allow', 'DENY', 'grant', 'select ', 'allow;calc') {
    Assert-Links ($null -eq (Set-AppOpenByDefault 'com.example.app' $operation 'example.com')) "An unknown change is refused: '$operation'"
}
foreach ($domain in '', 'a b.example', 'example.com"', 'example.com;calc', '$(calc).example', "example.com`t", 'ex/ample.com',
        ('a' * 4097)) {
    Assert-Links ($null -eq (Set-AppOpenByDefault 'com.example.app' 'select' $domain)) "An unsafe link argument is refused: '$domain'"
}
Assert-Links ($script:Calls.Count -eq 0) "Refused input never reaches the launcher: $($script:Calls -join ' / ')"
$script:Answer = [PSCustomObject]@{ ExitCode = 0; Lines = @("open-by-default${tab}links${tab}allowed",
    "open-by-default${tab}link${tab}example.com${tab}selected") }
$state = Get-AppOpenByDefault 'com.example.app'
Assert-Links ($script:Calls[-1] -ceq 'open-by-default com.example.app') 'Reading asks the device about the package only'
Assert-Links ($state.Allowed -and $state.Links[0].State -ceq 'selected') 'The state is the device''s answer'
$null = Set-AppOpenByDefault 'com.example.app' 'deny'
Assert-Links ($script:Calls[-1] -ceq 'open-by-default com.example.app deny') 'Turning links off asks the device to deny'
$null = Set-AppOpenByDefault 'com.example.app' 'allow' 'ignored.example'
Assert-Links ($script:Calls[-1] -ceq 'open-by-default com.example.app allow') 'Turning links on carries no link'
$null = Set-AppOpenByDefault 'com.example.app' 'select' '%d7%a9.example'
Assert-Links ($script:Calls[-1] -ceq 'open-by-default com.example.app select %d7%a9.example') 'Selecting passes the encoded link'
$null = Set-AppOpenByDefault 'com.example.app' 'unselect' '*.example.org'
Assert-Links ($script:Calls[-1] -ceq 'open-by-default com.example.app unselect *.example.org') 'Unselecting passes the link'
$script:Answer = [PSCustomObject]@{ ExitCode = 1; Lines = @() }
Assert-Links ($null -eq (Set-AppOpenByDefault 'com.example.app' 'select' 'example.com')) 'A refused change is a failure'

# Labels of other apps come from the app list.
$script:ViewState = @{ AppItems = @([PSCustomObject]@{ Package = 'com.example.other'; Label = 'Other App' }) }
Assert-Links ((Get-PanelAppLabel 'com.example.other') -ceq 'Other App') 'Another app is named by its label'
Assert-Links ((Get-PanelAppLabel 'com.example.gone') -ceq 'com.example.gone') 'An unknown app is named by its package'

# A request's visit becomes visible once, and a change running at close holds its report.
$script:Shown = [Collections.Generic.List[string]]::new()
function Send-PanelSettingsShown([string[]] $tokens) { $script:Shown.Add(($tokens -join ',')) }
$script:ShowingPackage = 'com.example.app'
$script:ShowingTokens = [Collections.Generic.List[string]]::new()
$script:ShowingTokens.Add('0123456789abcdef0123456789abcdef')
$script:SettingsVisitVisible = $false
$script:SettingsVisitMutations = @()
$script:OrphanSpecialAccessWorkers = [Collections.Generic.List[object]]::new()
Set-PanelOpenByDefaultVisible 'com.example.other'
Assert-Links (-not $script:SettingsVisitVisible -and $script:Shown.Count -eq 0) 'Another app''s screen is not the visit'
Set-PanelOpenByDefaultVisible 'com.example.app'
Set-PanelOpenByDefaultVisible 'com.example.app'
Assert-Links ($script:SettingsVisitVisible -and $script:Shown.Count -eq 1 -and $script:Shown[0] -ceq '0123456789abcdef0123456789abcdef') 'The visit is shown once'
$first = @{ Done = $false }; $second = @{ Done = $false }
$script:SettingsVisitMutations = @($first)
Add-PanelVisitMutations @($second)
Assert-Links (@($script:SettingsVisitMutations).Count -eq 2 -and $script:OrphanSpecialAccessWorkers.Count -eq 1) 'A change running at close joins the visit''s writes and the cleanup'
$script:ShowingPackage = $null
$script:SettingsVisitVisible = $false
$script:SettingsVisitMutations = @()
$script:OrphanSpecialAccessWorkers.Clear()

# The dialog in actual WPF, through the production background polling: loading at once,
# verified links fixed, another app's verified link disabled, a change disabling the
# screen until the device answers, a failed change keeping the last answer with its message.
if ($env:OS -eq 'Windows_NT' -and [Threading.Thread]::CurrentThread.ApartmentState -eq 'STA') {
    Add-Type -AssemblyName PresentationFramework, PresentationCore, WindowsBase
    $uiAst = [System.Management.Automation.Language.Parser]::ParseFile([IO.Path]::GetFullPath(
        (Join-Path (Split-Path -Parent $PanelPath) 'gesher-ui.ps1')), [ref]$tokens, [ref]$parseErrors)
    foreach ($pair in @(@($uiAst, 'Get-GesherText'), @($ast, 'Show-ModernConfirmDialog'))) {
        $definition = $pair[0].Find({ param($node)
            $node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq $pair[1]
        }, $false)
        . ([scriptblock]::Create($definition.Extent.Text))
    }
    . (Join-Path (Split-Path -Parent $PanelPath) 'gesher-panel-view.ps1')
    $script:GesherUiCatalog = $catalog
    $script:GesherUiLanguage = 'en'
    $flowDirection = 'LeftToRight'
    $script:Started = [Collections.Generic.List[string]]::new()
    $query = @("open-by-default${tab}links${tab}allowed",
        "open-by-default${tab}link${tab}example.com${tab}verified",
        "open-by-default${tab}link${tab}plain.example.net${tab}none${tab}com.example.other${tab}selected",
        "open-by-default${tab}link${tab}taken.example.org${tab}none${tab}com.example.other${tab}verified",
        "open-by-default${tab}link${tab}mine.example.org${tab}selected")
    $script:QueryAnswer = [PSCustomObject]@{ ExitCode = 0; Lines = $query }
    function Start-PanelSpecialAccess([string[]] $arguments, [string] $command = 'special-access') {
        $script:Started.Add($command + ' ' + ($arguments -join ' '))
        $result = if ($arguments.Count -eq 1) { $script:QueryAnswer }
            elseif ($arguments[1] -ceq 'select' -and $arguments[2] -ceq 'plain.example.net') {
                [PSCustomObject]@{ ExitCode = 0; Lines = @($query[0], $query[1],
                    "open-by-default${tab}link${tab}plain.example.net${tab}selected", $query[3], $query[4]) }
            } else { [PSCustomObject]@{ ExitCode = 1; Lines = @() } }
        return [PSCustomObject]@{ Polls = 0; Result = $result }
    }
    function Test-PanelSpecialAccessDone($worker) { $worker.Polls++; return $worker.Polls -ge 4 }
    function Receive-PanelSpecialAccess($worker) { return $worker.Result }

    function New-OwnerWindow {
        $script:window = [System.Windows.Window]::new()
        $window.ShowInTaskbar = $false; $window.ShowActivated = $false; $window.Opacity = 0
        $window.Width = 80; $window.Height = 80
        $window.Show()
    }
    function Invoke-DialogProbe([scriptblock] $step) {
        $script:Probe = @{ Step = 0; Ticks = 0; Failure = $null }
        $script:ProbeStep = $step
        $script:ProbeTimer = [System.Windows.Threading.DispatcherTimer]::new()
        $script:ProbeTimer.Interval = [TimeSpan]::FromMilliseconds(50)
        $script:ProbeTimer.Add_Tick({
            $dialog = @($window.OwnedWindows)[0]
            if (-not $dialog -or -not $dialog.IsLoaded) { return }
            $script:Probe.Ticks++
            try {
                $done = & $script:ProbeStep $dialog
                if ($script:Probe.Ticks -gt 400) { $script:Probe.Failure = "timed out at step $($script:Probe.Step)"; $done = $true }
            } catch { $script:Probe.Failure = $_.Exception.Message; $done = $true }
            if ($done) { $script:ProbeTimer.Stop(); $dialog.Close() }
        })
        $script:ProbeTimer.Start()
    }
    $script:OnClick = [System.Windows.Controls.Primitives.ToggleButton].GetMethod('OnClick', [Reflection.BindingFlags]'Instance, NonPublic')
    function Get-LinkText($box) { return @($box.Content.Children | ForEach-Object { [string]$_.Text }) -join '|' }

    $script:Seen = @{}
    New-OwnerWindow
    Invoke-DialogProbe {
        param($dialog)
        $allowed = $dialog.FindName('LinksAllowed')
        $content = $dialog.FindName('LinksContent')
        $verified = @($dialog.FindName('LinksVerifiedList').Children)
        $supported = @($dialog.FindName('LinksSupportedList').Children)
        switch ($script:Probe.Step) {
            0 {
                $script:Seen.Loading = [string]$dialog.FindName('LinksStatus').Visibility
                $script:Seen.LoadingText = $dialog.FindName('LinksStatus').Text
                $script:Seen.SwitchWhileLoading = [string]$allowed.Visibility
                $script:Probe.Step = 1
            }
            1 {
                if ($supported.Count -lt 3) { return $false }
                $script:Seen.Status = [string]$dialog.FindName('LinksStatus').Visibility
                $script:Seen.Allowed = [bool]$allowed.IsChecked
                $script:Seen.SwitchText = [string]$allowed.Content
                $script:Seen.VerifiedTitle = $dialog.FindName('LinksVerifiedTitle').Text
                $script:Seen.SupportedTitle = $dialog.FindName('LinksSupportedTitle').Text
                $script:Seen.Verified = @($verified | ForEach-Object { "$(Get-LinkText $_):$([bool]$_.IsChecked):$($_.IsEnabled)" })
                $script:Seen.Supported = @($supported | ForEach-Object { "$(Get-LinkText $_):$([bool]$_.IsChecked):$($_.IsEnabled)" })
                $null = $script:OnClick.Invoke($supported[0], @())
                $script:Seen.PendingDisabled = -not $content.IsEnabled -and -not $allowed.IsEnabled
                $script:Probe.Step = 2
            }
            2 {
                if (-not $content.IsEnabled) { return $false }
                $script:Seen.AfterSelect = @($supported | ForEach-Object { "$(Get-LinkText $_):$([bool]$_.IsChecked)" })
                $null = $script:OnClick.Invoke($allowed, @())
                $script:Probe.Step = 3
            }
            3 {
                if (-not $allowed.IsEnabled) { return $false }
                $script:Seen.AllowedAfterFailure = [bool]$allowed.IsChecked
                $script:Seen.Error = $dialog.FindName('LinksError').Text
                $script:Seen.ErrorVisible = [string]$dialog.FindName('LinksError').Visibility
                return $true
            }
        }
        return $false
    }
    $answer = Show-ModernConfirmDialog -Title 'Open by default' -Message 'Intro' -CancelText 'Close' `
        -OpenByDefaultPackage 'com.example.app' -CancelIsDefault -CloseOnly
    $window.Close()
    Assert-Links ($null -eq $script:Probe.Failure) "The dialog probe ran: $($script:Probe.Failure)"
    Assert-Links (@($answer).Count -eq 1 -and $answer -eq $false) 'Closing Open by default confirms nothing'
    Assert-Links ($script:Seen.Loading -eq 'Visible' -and $script:Seen.LoadingText -eq (Get-GesherText 'cp_links_loading') -and
        $script:Seen.SwitchWhileLoading -eq 'Collapsed') 'The dialog opens at once, loading'
    Assert-Links ($script:Seen.Status -eq 'Collapsed' -and $script:Seen.Allowed -and
        $script:Seen.SwitchText -eq (Get-GesherText 'cp_links_open_supported')) 'Open supported links shows the device''s answer'
    Assert-Links ($script:Seen.VerifiedTitle -eq (Get-GesherText 'cp_links_verified' @(1)) -and
        $script:Seen.SupportedTitle -eq (Get-GesherText 'cp_links_supported' @(3))) 'The links are counted per group'
    Assert-Links (($script:Seen.Verified -join ',') -eq 'example.com:True:False') "A verified link is fixed on: $($script:Seen.Verified -join ',')"
    $opens = Get-GesherText 'cp_links_opens_in' @('Other App')
    $expected = "plain.example.net|${opens}:False:True", "taken.example.org|${opens}:False:False", 'mine.example.org:True:True'
    Assert-Links (($script:Seen.Supported -join ',') -eq ($expected -join ',')) "Selections, owners and locks: $($script:Seen.Supported -join ',')"
    Assert-Links ($script:Seen.PendingDisabled) 'The screen waits for the device during a change'
    Assert-Links ((($script:Seen.AfterSelect | Select-Object -First 1)) -eq 'plain.example.net:True') "The selection shows the device's answer: $($script:Seen.AfterSelect -join ',')"
    Assert-Links (($script:Started -join ',') -ceq 'open-by-default com.example.app,open-by-default com.example.app select plain.example.net,open-by-default com.example.app deny') "Each click asks once: $($script:Started -join ',')"
    Assert-Links ($script:Seen.AllowedAfterFailure -and $script:Seen.ErrorVisible -eq 'Visible' -and
        $script:Seen.Error -eq (Get-GesherText 'cp_links_failed' @((Get-GesherText 'cp_links_open_supported')))) 'A failed change keeps the last answer and says what failed'

    # Links follow the switch, an app declaring none says so, and an unreadable device says why.
    foreach ($case in @(
            @{ Lines = @("open-by-default${tab}links${tab}disallowed", $query[1]); Exit = 0; Expect = 'off' },
            @{ Lines = @("open-by-default${tab}links${tab}allowed"); Exit = 0; Expect = 'none' },
            @{ Lines = @(); Exit = 3; Expect = 'unavailable' })) {
        $script:QueryAnswer = [PSCustomObject]@{ ExitCode = $case.Exit; Lines = $case.Lines }
        $script:Seen = @{}
        New-OwnerWindow
        Invoke-DialogProbe {
            param($dialog)
            if ($script:Probe.Ticks -lt 12) { return $false }
            $script:Seen.Content = [bool]$dialog.FindName('LinksContent').IsEnabled
            $script:Seen.None = [string]$dialog.FindName('LinksNone').Visibility
            $script:Seen.Error = $dialog.FindName('LinksError').Text
            $script:Seen.Switch = [string]$dialog.FindName('LinksAllowed').Visibility
            return $true
        }
        $null = Show-ModernConfirmDialog -Title 'Open by default' -Message 'Intro' -OpenByDefaultPackage 'com.example.app' -CloseOnly
        $window.Close()
        Assert-Links ($null -eq $script:Probe.Failure) "Probe ($($case.Expect)): $($script:Probe.Failure)"
        switch ($case.Expect) {
            'off' { Assert-Links (-not $script:Seen.Content) 'With Open supported links off the links cannot be changed' }
            'none' { Assert-Links ($script:Seen.None -eq 'Visible' -and $script:Seen.Content) 'An app declaring no links says so' }
            'unavailable' { Assert-Links ($script:Seen.Switch -eq 'Collapsed' -and $script:Seen.Error -eq (Get-GesherText 'cp_links_unavailable')) 'An unreadable device shows why, with no switch' }
        }
    }
} else {
    Write-Host 'SKIP: the WPF Open by default checks need Windows and an STA thread.'
}

Write-Host "PASS: $script:Checks control panel Open by default checks"
