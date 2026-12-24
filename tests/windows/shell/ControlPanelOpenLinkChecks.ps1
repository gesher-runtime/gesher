# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Open a link in an app (issue #958; docs/app-links.md): run the production functions that
# check a pasted link, read `gesher-app view-targets` and open the link through
# `gesher-app view`. The device's side (ViewTargets.java over PackageManagerService) has its
# own contracts (AppLinksResolutionFixture); here the launcher is a stand-in, and on Windows
# the launcher's process boundary and the WPF dialog run with scripted answers.
param(
    [string] $PanelPath = (Join-Path $PSScriptRoot '../../../tools/package/gesher-control-panel.ps1'),
    [string] $UiMessagesPath = (Join-Path $PSScriptRoot '../../../tools/package/ui-messages.json')
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ControlCenterSource.ps1')
Set-StrictMode -Version 2
$script:Checks = 0
function Assert-OpenLink([bool] $value, [string] $message) {
    if (-not $value) { throw "FAIL: $message" }
    $script:Checks++
}

$tokens = $null; $parseErrors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseInput(
    (Get-ControlCenterSource $PanelPath), [ref]$tokens, [ref]$parseErrors)
if ($parseErrors.Count) { throw ($parseErrors | Out-String) }
foreach ($name in 'ConvertTo-PanelViewUrl', 'ConvertFrom-ViewTargetsOutput', 'Read-ViewTargetsResult',
        'Get-PanelViewArguments', 'Show-OpenLinkDialog', 'Get-PanelAppLabel', 'Test-PanelPackageName',
        'Write-PanelLog', 'Invoke-PanelSpecialAccess') {
    $functions = @($ast.FindAll({
        param($node)
        $node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq $name
    }, $true))
    if ($functions.Count -ne 1) { throw "Expected one production function: $name" }
    . ([scriptblock]::Create($functions[0].Extent.Text))
}
$catalog = Get-Content -LiteralPath $UiMessagesPath -Raw -Encoding UTF8 | ConvertFrom-Json
foreach ($key in 'android_open_link', 'android_open_link_summary', 'cp_open_link_title', 'cp_open_link_intro',
        'cp_open_link_find', 'cp_open_link_open', 'cp_open_link_invalid', 'cp_open_link_loading', 'cp_open_link_none',
        'cp_open_link_choose', 'cp_open_link_unavailable', 'cp_open_link_opening', 'cp_open_link_failed',
        'cp_open_link_note') {
    $entry = $catalog.messages.$key
    Assert-OpenLink ($null -ne $entry -and $entry.en -and $entry.he -and $entry.en -ne $entry.he) "Both languages have $key"
}
# The Settings > Apps entry opens the dialog.
Assert-OpenLink ((Get-ControlCenterSource $PanelPath) -match "FindName\('AndroidAppsOpenLink'\)\)\.Add_Click\(\{\s*if \(-not \`$script:IsBusy\) \{ Show-OpenLinkDialog \}") 'Settings > Apps opens the dialog'

# A pasted link becomes one plain argument, or nothing.
$cases = [ordered]@{
    '  https://bit.example/confirm?token=a b&x="1"#done  ' = 'https://bit.example/confirm?token=a%20b&x=%221%22#done'
    'HTTPS://Bit.Example/Path' = 'https://bit.example/Path'
    ('https://' + [string][char]0x05E9 + '.example/a') = 'https://xn--ueb.example/a'
    'http://[::1]:8080/x' = 'http://[::1]:8080/x'
    'https://host:443/x' = 'https://host/x'
    "https://bit.example/a`r`n" = 'https://bit.example/a'
    'https://a.example/{x}|^`' = 'https://a.example/%7Bx%7D%7C%5E%60'
}
foreach ($text in $cases.Keys) {
    $url = ConvertTo-PanelViewUrl $text
    Assert-OpenLink ($url -ceq $cases[$text]) "The link is encoded: '$text' -> '$url'"
    Assert-OpenLink ((ConvertTo-PanelViewUrl $url) -ceq $url) "An encoded link stays as it is: $url"
    Assert-OpenLink ((Get-PanelViewArguments $url) -join '|' -ceq $url) "The query passes the link alone: $url"
}
foreach ($bad in '', '   ', 'bit.example/confirm', 'ftp://bit.example/', 'file:///C:/Windows', 'javascript:alert(1)',
        'mailto:a@example.com', 'intent://x#Intent;end', 'https://user:secret@bit.example/', 'bitapp://confirm',
        ('https://bit.example/' + ('a' * 2030))) {
    Assert-OpenLink ($null -eq (ConvertTo-PanelViewUrl $bad)) "Not a link to open in an app: '$($bad.Substring(0, [Math]::Min(40, $bad.Length)))'"
}
Assert-OpenLink ($null -ne (ConvertTo-PanelViewUrl ('https://bit.example/' + ('a' * 2020)))) 'A long link within the limit is kept'
foreach ($unsafe in 'https://bit.example/a b', 'https://bit.example/"', 'bit.example', 'https://bit.example/a;calc') {
    if ((ConvertTo-PanelViewUrl $unsafe) -cne $unsafe) {
        Assert-OpenLink ($null -eq (Get-PanelViewArguments $unsafe)) "Only an encoded link is passed on: $unsafe"
    }
}
foreach ($pkg in 'com', 'bad name.app', 'com.example.app;calc', '-Command', 'com.example.app https://x') {
    Assert-OpenLink ($null -eq (Get-PanelViewArguments 'https://bit.example/' $pkg)) "An invalid package is refused: '$pkg'"
}
Assert-OpenLink ((Get-PanelViewArguments 'https://bit.example/c?t=1' 'com.bit.app') -join '|' -ceq 'com.bit.app|https://bit.example/c?t=1') 'Opening passes the package, then the link'

# The device's rows among the launcher's other output (ViewTargets.run).
$tab = "`t"
$apps = ConvertFrom-ViewTargetsOutput @('gesher-app: starting the device', "view-targets${tab}count${tab}2`r",
    "view-targets${tab}app${tab}com.bit.app", "view-targets${tab}app${tab}org.mozilla.firefox", '')
Assert-OpenLink ($null -ne $apps -and ($apps -join ',') -ceq 'com.bit.app,org.mozilla.firefox') 'The listed apps are read'
$none = ConvertFrom-ViewTargetsOutput @("view-targets${tab}count${tab}0")
Assert-OpenLink ($null -ne $none -and @($none).Count -eq 0) 'No app opening the link is an answer, not a failure'
Assert-OpenLink ($null -eq (ConvertFrom-ViewTargetsOutput @("view-targets${tab}app${tab}com.bit.app"))) 'Without the count row there is no answer'
Assert-OpenLink ($null -eq (ConvertFrom-ViewTargetsOutput @("view-targets${tab}count${tab}2", "view-targets${tab}app${tab}com.bit.app"))) 'A cut answer is no answer'
Assert-OpenLink ($null -eq (ConvertFrom-ViewTargetsOutput @("view-targets${tab}count${tab}1", "view-targets${tab}app${tab}not a package"))) 'A malformed package row is not read'
Assert-OpenLink ($null -eq (Read-ViewTargetsResult ([PSCustomObject]@{ ExitCode = 1; Lines = @("view-targets${tab}count${tab}0") }))) 'A failed launcher is not read as an answer'
$none = Read-ViewTargetsResult ([PSCustomObject]@{ ExitCode = 0; Lines = @("view-targets${tab}count${tab}0") })
Assert-OpenLink ($null -ne $none -and @($none).Count -eq 0) 'The launcher''s empty answer stays an answer'

# The production process boundary (Windows PowerShell runs the launcher script): the link
# reaches gesher-app as one argument, with every character as it was given.
if ($env:OS -eq 'Windows_NT') {
    $here = Join-Path ([IO.Path]::GetTempPath()) ('gesher-open-link-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $here | Out-Null
    $script:SpecialAccessTimeoutMs = 120000
    try {
        [IO.File]::WriteAllText((Join-Path $here 'gesher-app.ps1'), @'
param([Parameter(ValueFromRemainingArguments)] [string[]] $Arguments = @())
[IO.File]::AppendAllText((Join-Path $PSScriptRoot 'open-link.log'), ($Arguments -join '|') + [Environment]::NewLine)
if ($Arguments[0] -ceq 'view-targets') { Write-Output "view-targets`tcount`t1"; Write-Output "view-targets`tapp`tcom.bit.app"; exit 0 }
if ($Arguments[0] -ceq 'view') { exit 0 }
exit 1
'@)
        $link = ConvertTo-PanelViewUrl "https://bit.example/c?a=1&b='x'&c=`$(calc)&d=%41,e;f#g h"
        $result = Invoke-PanelSpecialAccess (Get-PanelViewArguments $link) 'view-targets'
        $listed = Read-ViewTargetsResult $result
        Assert-OpenLink ($null -ne $listed -and ($listed -join ',') -ceq 'com.bit.app') 'The launcher''s rows reach the panel'
        $result = Invoke-PanelSpecialAccess (Get-PanelViewArguments $link 'com.bit.app') 'view'
        Assert-OpenLink ($result.ExitCode -eq 0) 'Opening reports the launcher''s exit status'
        $calls = [IO.File]::ReadAllLines((Join-Path $here 'open-link.log'))
        Assert-OpenLink (($calls -join ',') -ceq "view-targets|$link,view|com.bit.app|$link") "The link crosses the process boundary unchanged: $($calls -join ',')"
    } finally {
        Start-Sleep -Milliseconds 200
        Remove-Item -LiteralPath $here -Recurse -Force -ErrorAction SilentlyContinue
    }
}

# The dialog in actual WPF: a refused link never reaches the device, the found apps are
# listed by label, Open waits for a choice, a failure says so, and success closes it.
if ($env:OS -eq 'Windows_NT' -and [Threading.Thread]::CurrentThread.ApartmentState -eq 'STA') {
    Add-Type -AssemblyName PresentationFramework, PresentationCore, WindowsBase
    $uiAst = [System.Management.Automation.Language.Parser]::ParseFile([IO.Path]::GetFullPath(
        (Join-Path (Split-Path -Parent $PanelPath) 'gesher-ui.ps1')), [ref]$tokens, [ref]$parseErrors)
    $definition = $uiAst.Find({ param($node)
        $node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq 'Get-GesherText'
    }, $false)
    . ([scriptblock]::Create($definition.Extent.Text))
    $script:GesherUiCatalog = $catalog
    $script:GesherUiLanguage = 'en'
    $flowDirection = 'LeftToRight'
    $script:OrphanSpecialAccessWorkers = [Collections.Generic.List[object]]::new()
    $script:ViewState = @{ AppItems = @(
        [PSCustomObject]@{ Package = 'org.mozilla.firefox'; Label = 'Firefox' },
        [PSCustomObject]@{ Package = 'com.bit.app'; Label = 'Bit' }) }
    $script:Started = [Collections.Generic.List[string]]::new()
    $script:Answers = @{}
    function Start-PanelSpecialAccess([string[]] $arguments, [string] $command = 'special-access') {
        $script:Started.Add($command + ' ' + ($arguments -join ' '))
        return [PSCustomObject]@{ Polls = 0; Result = $script:Answers[$command] }
    }
    function Test-PanelSpecialAccessDone($worker) { $worker.Polls++; return $worker.Polls -ge 3 }
    function Receive-PanelSpecialAccess($worker) { return $worker.Result }
    function New-OwnerWindow {
        $script:window = [System.Windows.Window]::new()
        $window.ShowInTaskbar = $false; $window.ShowActivated = $false; $window.Opacity = 0
        $window.Width = 80; $window.Height = 80
        $window.Show()
    }
    function Invoke-DialogProbe([scriptblock] $step) {
        $script:Probe = @{ Step = 0; Ticks = 0; Failure = $null; ProbeClosed = $false }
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
            if ($done) { $script:ProbeTimer.Stop(); $script:Probe.ProbeClosed = $true; $dialog.Close() }
        })
        $script:ProbeTimer.Start()
    }
    function Invoke-Click($button) {
        $button.RaiseEvent([System.Windows.RoutedEventArgs]::new([System.Windows.Controls.Primitives.ButtonBase]::ClickEvent))
    }
    function Get-ChoiceText($choice) {
        return @($choice.Content.Children | ForEach-Object { $_.Children } | ForEach-Object { [string]$_.Text }) -join '|'
    }

    # Two apps: listed by label, Open after a choice, success closes the dialog.
    $script:Answers['view-targets'] = [PSCustomObject]@{ ExitCode = 0; Lines = @(
        "view-targets${tab}count${tab}2", "view-targets${tab}app${tab}com.bit.app", "view-targets${tab}app${tab}org.mozilla.firefox") }
    $script:Answers['view'] = [PSCustomObject]@{ ExitCode = 0; Lines = @() }
    $script:Seen = @{}
    New-OwnerWindow
    Invoke-DialogProbe {
        param($dialog)
        $box = $dialog.FindName('LinkUrl'); $find = $dialog.FindName('BtnFind'); $open = $dialog.FindName('BtnOpen')
        $choices = @($dialog.FindName('LinkApps').Children)
        switch ($script:Probe.Step) {
            0 {
                $script:Seen.OpenAtStart = $open.IsEnabled
                $box.Text = 'bit.example/confirm'
                Invoke-Click $find
                $script:Seen.InvalidError = $dialog.FindName('LinkError').Text
                $script:Seen.StartedAfterInvalid = $script:Started.Count
                $box.Text = ' https://bit.example/confirm?t=1 '
                Invoke-Click $find
                $script:Seen.Busy = -not $find.IsEnabled -and $box.IsReadOnly
                $script:Seen.Loading = $dialog.FindName('LinkStatus').Text
                $script:Probe.Step = 1
            }
            1 {
                if ($choices.Count -lt 2) { return $false }
                $script:Seen.Choices = @($choices | ForEach-Object { Get-ChoiceText $_ })
                $script:Seen.OpenBeforeChoice = $open.IsEnabled
                $script:Seen.Choose = $dialog.FindName('LinkStatus').Text
                $choices[0].IsChecked = $true
                $script:Seen.OpenAfterChoice = $open.IsEnabled
                Invoke-Click $open
                $script:Seen.Opening = $dialog.FindName('LinkStatus').Text
                $script:Probe.Step = 2
            }
            2 { return $false }
        }
        return $false
    }
    Show-OpenLinkDialog
    $script:ProbeTimer.Stop()
    $window.Close()
    Assert-OpenLink ($null -eq $script:Probe.Failure) "The dialog probe ran: $($script:Probe.Failure)"
    Assert-OpenLink ($script:Probe.Step -eq 2 -and -not $script:Probe.ProbeClosed) 'The dialog closes itself once the app has the link'
    Assert-OpenLink (-not $script:Seen.OpenAtStart) 'Open waits for an app'
    Assert-OpenLink ($script:Seen.InvalidError -eq (Get-GesherText 'cp_open_link_invalid') -and $script:Seen.StartedAfterInvalid -eq 0) 'A link without its scheme is refused before the device is asked'
    Assert-OpenLink ($script:Seen.Busy -and $script:Seen.Loading -eq (Get-GesherText 'cp_open_link_loading')) 'The dialog waits for the device''s answer'
    Assert-OpenLink (($script:Seen.Choices -join ',') -ceq 'Bit|com.bit.app,Firefox|org.mozilla.firefox') "The apps are listed by label: $($script:Seen.Choices -join ',')"
    Assert-OpenLink (-not $script:Seen.OpenBeforeChoice -and $script:Seen.OpenAfterChoice) 'Open needs a chosen app'
    Assert-OpenLink ($script:Seen.Choose -eq (Get-GesherText 'cp_open_link_choose')) 'The dialog asks for a choice'
    Assert-OpenLink ($script:Seen.Opening -eq (Get-GesherText 'cp_open_link_opening' @('Bit'))) 'Opening names the app'
    Assert-OpenLink (($script:Started -join ',') -ceq 'view-targets https://bit.example/confirm?t=1,view com.bit.app https://bit.example/confirm?t=1') "The device is asked once, then the chosen app opens the link: $($script:Started -join ',')"

    # No app, an unreadable device, and a failed open.
    foreach ($case in @(
            @{ Targets = [PSCustomObject]@{ ExitCode = 0; Lines = @("view-targets${tab}count${tab}0") }; View = $null; Expect = 'none' },
            @{ Targets = [PSCustomObject]@{ ExitCode = 3; Lines = @() }; View = $null; Expect = 'unavailable' },
            @{ Targets = [PSCustomObject]@{ ExitCode = 0; Lines = @("view-targets${tab}count${tab}1", "view-targets${tab}app${tab}com.bit.app") }
               View = [PSCustomObject]@{ ExitCode = 1223; Lines = @() }; Expect = 'failed' })) {
        $script:Answers['view-targets'] = $case.Targets
        $script:Answers['view'] = $case.View
        $script:Started.Clear()
        $script:Seen = @{}
        New-OwnerWindow
        Invoke-DialogProbe {
            param($dialog)
            $find = $dialog.FindName('BtnFind'); $open = $dialog.FindName('BtnOpen')
            switch ($script:Probe.Step) {
                0 {
                    $dialog.FindName('LinkUrl').Text = 'https://bit.example/confirm'
                    Invoke-Click $find
                    $script:Probe.Step = 1
                }
                1 {
                    if (-not $find.IsEnabled) { return $false }
                    $script:Seen.Status = $dialog.FindName('LinkStatus').Text
                    $script:Seen.Error = $dialog.FindName('LinkError').Text
                    $script:Seen.Choices = @($dialog.FindName('LinkApps').Children).Count
                    $script:Seen.OpenEnabled = $open.IsEnabled
                    if ($script:Seen.Choices -ne 1) { return $true }
                    Invoke-Click $open
                    $script:Probe.Step = 2
                }
                2 {
                    if (-not $find.IsEnabled) { return $false }
                    $script:Seen.Error = $dialog.FindName('LinkError').Text
                    $script:Seen.OpenAgain = $open.IsEnabled
                    return $true
                }
            }
            return $false
        }
        Show-OpenLinkDialog
        $script:ProbeTimer.Stop()
        $window.Close()
        Assert-OpenLink ($null -eq $script:Probe.Failure) "Probe ($($case.Expect)): $($script:Probe.Failure)"
        switch ($case.Expect) {
            'none' {
                Assert-OpenLink ($script:Seen.Status -eq (Get-GesherText 'cp_open_link_none') -and $script:Seen.Choices -eq 0 -and
                    -not $script:Seen.OpenEnabled) 'No app opening the link says so, with nothing to open'
            }
            'unavailable' {
                Assert-OpenLink ($script:Seen.Error -eq (Get-GesherText 'cp_open_link_unavailable') -and $script:Seen.Choices -eq 0) 'An unreadable device says why'
            }
            'failed' {
                Assert-OpenLink ($script:Seen.OpenEnabled) 'A single app is chosen at once'
                Assert-OpenLink ($script:Seen.Error -eq (Get-GesherText 'cp_open_link_failed' @('Bit')) -and $script:Seen.OpenAgain) 'A failed open says so and can be tried again'
                Assert-OpenLink ($script:Probe.ProbeClosed) 'A failed open keeps the dialog'
            }
        }
    }
} else {
    Write-Host 'SKIP: the launcher boundary and WPF Open a link checks need Windows and an STA thread.'
}

Write-Host "PASS: $script:Checks control panel Open a link in an app checks"
