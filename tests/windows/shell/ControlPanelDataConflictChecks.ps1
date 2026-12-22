# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# The Control Center's Choose data action after a migration data conflict
# (ADR 0101) and gesher-resolve-data-conflict.ps1: its startup-record decision,
# exit codes and, on Windows, the move of the folder that is not used into the
# recovery folder in isolated fixtures. Runs on Windows PowerShell 5.1 and
# PowerShell 7; the checks that need Windows file APIs run on Windows only.
param([string] $PanelPath = (Join-Path $PSScriptRoot '../../../tools/package/gesher-control-panel.ps1'))
$ErrorActionPreference = 'Stop'
$package = Split-Path ([IO.Path]::GetFullPath($PanelPath))
$onWindows = $PSVersionTable.PSEdition -ne 'Core' -or $IsWindows
$script:Checks = 0
function Assert-Conflict([bool] $Condition, [string] $Message) {
    if (-not $Condition) { throw $Message }
    $script:Checks++
}

# --- The helper continues only for the broker's target-conflict record.
. (Join-Path $package 'gesher-resolve-data-conflict.ps1')
function New-StartupRecord([string] $Stage, [string] $Win32 = '183', [string] $Tail = ' profile_cleanup_win32=0 privilege_restore_win32=0 portable_commit_win32=0 launch_stage=none') {
    # The broker's exact field order (RecordStartup in protected_runtime_session.cc).
    return "Gesher protected startup: stage=$Stage win32=$Win32$Tail`r`n"
}
Assert-Conflict (Test-GesherDataConflictRecord (New-StartupRecord 'data.private-migration.target-conflict')) 'The conflict record was not recognized'
Assert-Conflict (Test-GesherDataConflictRecord (New-StartupRecord 'data.private-migration.target-conflict').TrimEnd()) 'A record without its line end was not recognized'
Assert-Conflict (Test-GesherDataConflictRecord (New-StartupRecord 'data.private-migration.target-conflict' -Tail '')) 'A record without optional fields was not recognized'
foreach ($case in @(
        @{ Name = 'the reported 0.4.3 stage'; Record = (New-StartupRecord 'data.private-migration.source-authorization') },
        @{ Name = 'the empty-start stage'; Record = (New-StartupRecord 'data.private-migration.empty-intent') },
        @{ Name = 'an untrusted empty target'; Record = (New-StartupRecord 'data.private-migration.target-existing-security' -Win32 '5') },
        @{ Name = 'another error'; Record = (New-StartupRecord 'data.private-migration.target-conflict' -Win32 '5') },
        @{ Name = 'error 1830'; Record = (New-StartupRecord 'data.private-migration.target-conflict' -Win32 '1830') },
        @{ Name = 'an upper-case stage'; Record = (New-StartupRecord 'DATA.PRIVATE-MIGRATION.TARGET-CONFLICT') },
        @{ Name = 'a longer stage'; Record = (New-StartupRecord 'data.private-migration.target-conflict-x') },
        @{ Name = 'a prefixed line'; Record = ('x' + (New-StartupRecord 'data.private-migration.target-conflict')) },
        @{ Name = 'two records'; Record = ((New-StartupRecord 'data.protected-parent.validate' -Win32 '5') + (New-StartupRecord 'data.private-migration.target-conflict')) },
        @{ Name = 'the begin record'; Record = (New-StartupRecord 'desktop.begin' -Win32 '0') },
        @{ Name = 'an empty record'; Record = '' },
        @{ Name = 'no record'; Record = $null })) {
    Assert-Conflict (-not (Test-GesherDataConflictRecord $case.Record)) "A record with $($case.Name) selected a data choice"
}
Initialize-GesherDataConflict
function Get-WrappedExit([Exception] $Exception) {
    return Get-GesherDataConflictFailureExit ([Management.Automation.MethodInvocationException]::new('wrapped', $Exception))
}
Assert-Conflict ((Get-WrappedExit ([GesherDataConflict+NotApplicable]::new('Not present'))) -eq 10) 'A missing folder was not reported as not applicable'
Assert-Conflict ((Get-WrappedExit ([GesherDataConflict+Refused]::new('owner', $false))) -eq 11) 'A refusal was not reported as a refusal'
Assert-Conflict ((Get-WrappedExit ([GesherDataConflict+Refused]::new('link', $true))) -eq 12) 'A location refusal was not reported as one'
Assert-Conflict ((Get-WrappedExit ([GesherDataConflict+InUse]::new('open', [ComponentModel.Win32Exception]::new(32)))) -eq 14) 'A folder in use was not reported as in use'
Assert-Conflict ((Get-GesherDataConflictFailureExit ([GesherDataConflict+InUse]::new('open', $null))) -eq 14) 'An unwrapped in-use failure was not classified'
Assert-Conflict ((Get-WrappedExit ([ComponentModel.Win32Exception]::new(5, 'Move'))) -eq 1) 'An unclassified failure was reported as a refusal'
Assert-Conflict ((Get-WrappedExit ([InvalidOperationException]::new('The moved folder differs'))) -eq 1) 'An unverified move was reported as a refusal'
Assert-Conflict ($script:GesherDataConflictExit.Resolved -eq 0 -and $script:GesherDataConflictExit.Failed -eq 1 -and $script:GesherDataConflictExit.NotApplicable -eq 10 -and
    $script:GesherDataConflictExit.Refused -eq 11 -and $script:GesherDataConflictExit.RefusedLocation -eq 12 -and
    $script:GesherDataConflictExit.RecordUnavailable -eq 13 -and $script:GesherDataConflictExit.InUse -eq 14) 'Helper exit codes changed without the Control Center texts'
# The receipt MigratePrivateData compares byte for byte (KeptTargetText; the
# same literal is checked in tests/native/private_data_migration_test.cc).
Assert-Conflict ([GesherDataConflict]::KeptTargetText([uint64]0x0123456789abcdef, [byte[]](0..15)) -ceq
    "Gesher kept protected data v1 volume=0123456789abcdef file=000102030405060708090a0b0c0d0e0f`r`n") 'The kept-target receipt differs from the native one'
Assert-Conflict ([GesherDataConflict]::KeptTargetText([uint64]::MaxValue, [byte[]](@(255) * 16)) -ceq
    ("Gesher kept protected data v1 volume=ffffffffffffffff file=" + ('ff' * 16) + "`r`n")) 'The receipt is not fixed-width lower-case hex'
foreach ($bad in @($null, [byte[]](0..14), [byte[]](0..16))) {
    $refused = $false
    try { [void][GesherDataConflict]::KeptTargetText(1, $bad) } catch { $refused = $true }
    Assert-Conflict $refused 'A receipt was written for an identity that is not 16 bytes'
}
Assert-Conflict ([GesherDataConflict]::DefaultRealm -ceq 'desktop-e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855') 'The default profile realm changed'
$sha = [Security.Cryptography.SHA256]::Create()
try { $empty = -join ($sha.ComputeHash([byte[]]@()) | ForEach-Object { $_.ToString('x2') }) } finally { $sha.Dispose() }
Assert-Conflict ([GesherDataConflict]::DefaultRealm -ceq "desktop-$empty") 'The default realm is not the hash of the empty profile'
$helperSource = [IO.File]::ReadAllText((Join-Path $package 'gesher-resolve-data-conflict.ps1'))
# The order that keeps a crash consistent: record, receipt, move; no delete of data.
$recordAt = $helperSource.IndexOf('using (var record = CreateRelative(operationHandle, "choice.txt", false, 2,')
$receiptAt = $helperSource.IndexOf('WriteAll(file, KeptTargetText(targetId.VolumeSerialNumber, targetId.FileId));')
$moveAt = $helperSource.IndexOf('Rename(moved, operationHandle, leaf, false);')
Assert-Conflict ($recordAt -gt 0 -and $receiptAt -gt $recordAt -and $moveAt -gt $receiptAt) 'The record, the receipt and the move are no longer in crash-safe order'
Assert-Conflict (-not $helperSource.Contains('Directory.Delete') -and -not $helperSource.Contains('Remove-Item')) 'The helper deletes a folder'
if ($onWindows) {
    Assert-Conflict ([GesherDataConflict]::DesktopUser('S-1-5-21-1-2-3-1001') -ceq 'S-1-5-21-1-2-3-1001') 'A local account was not accepted'
    Assert-Conflict ([GesherDataConflict]::DesktopUser('S-1-12-1-1-2-3-4') -ceq 'S-1-12-1-1-2-3-4') 'A Microsoft Entra ID account was not accepted'
    foreach ($sid in 'S-1-5-32-544', 'S-1-5-18', 'S-1-1-0', 'S-1-5-21-1-2-3', 'S-1-15-2-1-2-3-4-5-6-7', '..\S-1-5-21-1-2-3-4') {
        $refused = $false
        try { [void][GesherDataConflict]::ResolveAtAnchors($env:TEMP, $env:TEMP, $env:TEMP, $sid, $true, [DateTime]::UtcNow, $false) } catch { $refused = $true }
        Assert-Conflict $refused "A data choice accepted the SID $sid"
    }
}

# --- The move itself, in isolated fixtures on Windows (no installed broker).
if ($onWindows) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;
public static class DataConflictFixture {
    [StructLayout(LayoutKind.Sequential)] struct FileIdInformation {
        public ulong VolumeSerialNumber;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst=16)] public byte[] FileId;
    }
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern SafeFileHandle CreateFile(string path, uint access, uint share, IntPtr security, uint disposition, uint flags, IntPtr template);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool GetFileInformationByHandleEx(SafeFileHandle file, int kind, out FileIdInformation information, uint size);
    public static SafeFileHandle OpenDirectory(string path, uint share) {
        var handle = CreateFile(path, 0x80, share, IntPtr.Zero, 3, 0x02200000, IntPtr.Zero);
        if (handle.IsInvalid) { int error = Marshal.GetLastWin32Error(); handle.Dispose(); throw new Win32Exception(error, "Open " + path); }
        return handle;
    }
    public sealed class Identity { public ulong Volume; public byte[] FileId; }
    public static Identity Of(string path) {
        using (var handle = OpenDirectory(path, 7)) {
            FileIdInformation id;
            if (!GetFileInformationByHandleEx(handle, 0x12, out id, 24)) throw new Win32Exception(Marshal.GetLastWin32Error(), "Identity of " + path);
            return new Identity { Volume = id.VolumeSerialNumber, FileId = id.FileId };
        }
    }
}
'@
    function Get-FixtureReceipt([string] $Path) {
        $identity = [DataConflictFixture]::Of($Path)
        return [GesherDataConflict]::KeptTargetText($identity.Volume, $identity.FileId)
    }
    $sid = 'S-1-5-21-1004336348-1177238915-682003330-1001'
    $realm = [GesherDataConflict]::DefaultRealm
    # Path.GetFullPath expands 8.3 short names (hosted runners set TEMP to
    # C:\Users\RUNNER~1\...), as the helper does with its anchors.
    $root = [IO.Path]::GetFullPath((Join-Path $env:TEMP ('gesher-data-conflict-' + [guid]::NewGuid().ToString('N'))))
    function New-ConflictFixture([string] $Name) {
        $fixture = @{ ProgramData = (Join-Path $root "$Name\ProgramData"); ProgramFiles = (Join-Path $root "$Name\Program Files");
            LocalAppData = (Join-Path $root "$Name\Users\O'Brien\AppData\Local") }
        $fixture.Target = Join-Path $fixture.ProgramData "Gesher Protected Android\$sid\$realm\data"
        $fixture.State = Join-Path $fixture.ProgramFiles "Gesher Raw USB Broker\installation-state\$sid\$realm"
        $fixture.Legacy = Join-Path $fixture.LocalAppData 'Gesher\data'
        foreach ($folder in (Join-Path $fixture.Target 'data\com.example'), $fixture.State, (Join-Path $fixture.Legacy 'data\com.example')) {
            [void][IO.Directory]::CreateDirectory($folder)
        }
        [IO.File]::WriteAllText((Join-Path $fixture.Target 'data\com.example\new.txt'), 'protected data')
        [IO.File]::WriteAllText((Join-Path $fixture.Legacy 'data\com.example\old.txt'), 'older data')
        return $fixture
    }
    function Invoke-Choice($Fixture, [bool] $Keep) {
        try {
            return [GesherDataConflict]::ResolveAtAnchors($Fixture.ProgramData, $Fixture.ProgramFiles, $Fixture.LocalAppData, $sid, $Keep,
                [DateTime]::new(2026, 12, 22, 10, 11, 12, [DateTimeKind]::Utc), $false)
        } catch { return [int](Get-GesherDataConflictFailureExit $_.Exception) }
    }
    $recoveryName = [GesherDataConflict]::Recovery
    $receiptName = [GesherDataConflict]::KeptReceipt
    try {
        # Keep the current protected data: the older folder moves, whole, into
        # recovery; the receipt names exactly the protected folder.
        $fixture = New-ConflictFixture 'keep'
        $expectedReceipt = (Get-FixtureReceipt $fixture.Target)
        $folder = Invoke-Choice $fixture $true
        Assert-Conflict ($folder -is [string] -and $folder.StartsWith((Join-Path $fixture.State $recoveryName) + '\20261222T101112Z-keep-protected-')) "Unexpected recovery folder: $folder"
        Assert-Conflict (-not (Test-Path -LiteralPath $fixture.Legacy) -and (Test-Path -LiteralPath (Split-Path $fixture.Legacy))) 'The older folder is still in place, or its parent was moved'
        Assert-Conflict ([IO.File]::ReadAllText((Join-Path $folder 'legacy-data\data\com.example\old.txt')) -ceq 'older data') 'The older data was not kept whole in recovery'
        Assert-Conflict ([IO.File]::ReadAllText((Join-Path $fixture.Target 'data\com.example\new.txt')) -ceq 'protected data') 'The protected data changed'
        $receipt = [IO.File]::ReadAllText((Join-Path $fixture.State $receiptName))
        Assert-Conflict ($receipt -ceq $expectedReceipt -and $receipt -ceq (Get-FixtureReceipt $fixture.Target)) 'The receipt does not name exactly the protected folder'
        $record = [IO.File]::ReadAllText((Join-Path $folder 'choice.txt'))
        Assert-Conflict ($record.StartsWith("Gesher data conflict choice v1`r`nChoice: keep-protected`r`nDesktop SID: $sid`r`n") -and
            $record.Contains("Moving: $($fixture.Legacy)`r`n") -and $record.Contains("To: $(Join-Path $folder 'legacy-data')`r`n") -and
            $record.Contains("Started UTC: 2026-12-22T10:11:12.000Z`r`n") -and $record.Contains('Completed UTC: ') -and -not $record.Contains('Not moved')) "The recovery record is incomplete: $record"
        Assert-Conflict (@(Get-ChildItem -LiteralPath $fixture.State -Force | Where-Object { $_.Name -like '*.tmp' }).Count -eq 0) 'A temporary receipt was left behind'
        # A second answer is a separate operation and never replaces the first recovery.
        [void][IO.Directory]::CreateDirectory((Join-Path $fixture.Legacy 'again'))
        $second = Invoke-Choice $fixture $true
        Assert-Conflict ($second -is [string] -and $second -cne $folder -and (Test-Path -LiteralPath (Join-Path $folder 'legacy-data\data\com.example\old.txt')) -and
            (Test-Path -LiteralPath (Join-Path $second 'legacy-data\again'))) 'A second choice replaced the first recovery folder'

        # Import the older data: the protected folder moves, whole, into recovery
        # and no receipt is written.
        $fixture = New-ConflictFixture 'import'
        $folder = Invoke-Choice $fixture $false
        Assert-Conflict ($folder -is [string] -and (Split-Path -Leaf $folder).StartsWith('20261222T101112Z-import-legacy-')) "Unexpected recovery folder: $folder"
        Assert-Conflict (-not (Test-Path -LiteralPath $fixture.Target) -and (Test-Path -LiteralPath (Split-Path $fixture.Target))) 'The protected folder is still in place, or its parent was moved'
        Assert-Conflict ([IO.File]::ReadAllText((Join-Path $folder 'protected-data\data\com.example\new.txt')) -ceq 'protected data') 'The protected data was not kept whole in recovery'
        Assert-Conflict ([IO.File]::ReadAllText((Join-Path $fixture.Legacy 'data\com.example\old.txt')) -ceq 'older data') 'The older data changed'
        Assert-Conflict (-not (Test-Path -LiteralPath (Join-Path $fixture.State $receiptName))) 'Importing the older data wrote a keep receipt'
        Assert-Conflict ([IO.File]::ReadAllText((Join-Path $folder 'choice.txt')).Contains("Choice: import-legacy`r`nDesktop SID: $sid`r`n")) 'The import record is wrong'

        # Not (or no longer) a conflict: nothing is created or moved.
        foreach ($missing in 'Target', 'Legacy', 'State') {
            $fixture = New-ConflictFixture "missing-$missing"
            [IO.Directory]::Delete($fixture[$missing], $true)
            foreach ($keep in $true, $false) {
                Assert-Conflict ((Invoke-Choice $fixture $keep) -eq 10) "A missing $missing folder was not reported as not applicable"
            }
            Assert-Conflict (-not (Test-Path -LiteralPath (Join-Path $fixture.State $recoveryName)) -and -not (Test-Path -LiteralPath (Join-Path $fixture.State $receiptName))) "A missing $missing folder still created recovery"
            foreach ($other in 'Target', 'Legacy') {
                if ($other -ne $missing) { Assert-Conflict (Test-Path -LiteralPath $fixture[$other]) "A missing $missing folder moved the $other folder" }
            }
        }

        # A link where a data folder should be: refused, the linked folder untouched.
        $fixture = New-ConflictFixture 'link'
        $elsewhere = Join-Path $root 'link\elsewhere'
        [IO.Directory]::Move($fixture.Legacy, $elsewhere)
        & cmd.exe /d /c "mklink /J `"$($fixture.Legacy)`" `"$elsewhere`"" | Out-Null
        Assert-Conflict ($LASTEXITCODE -eq 0) 'Fixture junction was not created'
        Assert-Conflict ((Invoke-Choice $fixture $true) -eq 12) 'A linked older folder was not refused as a location'
        Assert-Conflict ((Invoke-Choice $fixture $false) -eq 12) 'A linked older folder was not refused for the import either'
        Assert-Conflict ((Test-Path -LiteralPath (Join-Path $elsewhere 'data\com.example\old.txt')) -and (Test-Path -LiteralPath $fixture.Target) -and
            -not (Test-Path -LiteralPath (Join-Path $fixture.State $recoveryName))) 'A refused link changed a folder'
        [IO.Directory]::Delete($fixture.Legacy)

        # A folder held open without delete sharing: in use, nothing moved.
        $fixture = New-ConflictFixture 'in-use'
        $held = [DataConflictFixture]::OpenDirectory($fixture.Legacy, 3)
        try { Assert-Conflict ((Invoke-Choice $fixture $true) -eq 14) 'An older folder in use was not reported as in use' }
        finally { $held.Dispose() }
        Assert-Conflict ((Test-Path -LiteralPath $fixture.Legacy) -and -not (Test-Path -LiteralPath (Join-Path $fixture.State $receiptName))) 'An older folder in use was moved or left a receipt'
        $held = [DataConflictFixture]::OpenDirectory($fixture.Target, 3)
        try { Assert-Conflict ((Invoke-Choice $fixture $false) -eq 14) 'A protected folder in use was not reported as in use' }
        finally { $held.Dispose() }
        Assert-Conflict (Test-Path -LiteralPath $fixture.Target) 'A protected folder in use was moved'
    } finally { if (Test-Path -LiteralPath $root) { cmd.exe /d /c "rmdir /s /q `"$root`"" | Out-Null } }
}

# --- The Control Center side, in the panel's chosen language (no host lookup).
$savedLanguage = $env:GESHER_PANEL_UI_LANGUAGE
$env:GESHER_PANEL_UI_LANGUAGE = 'en'
try { . (Join-Path $package 'gesher-ui.ps1') }
finally { $env:GESHER_PANEL_UI_LANGUAGE = $savedLanguage }
. (Join-Path $package 'gesher-panel-repair.ps1')
. (Join-Path $package 'gesher-panel-data-conflict.ps1')
$sid = 'S-1-5-21-1004336348-1177238915-682003330-1001'
$helperPath = if ($onWindows) { "C:\Users\O'Brien Test\AppData\Local\Programs\Gesher " + [char]0x05e9 + '\gesher-resolve-data-conflict.ps1' }
    else { "/tmp/O'Brien Test/Gesher " + [char]0x05e9 + '/gesher-resolve-data-conflict.ps1' }
foreach ($choice in 'KeepProtected', 'ImportLegacy') {
    $arguments = Get-PanelDataConflictArguments $helperPath $sid $choice
    Assert-Conflict ($arguments -ceq ('-NoProfile -NonInteractive -ExecutionPolicy Bypass -File "' + $helperPath + '" -DesktopSid ' + $sid + ' -Choice ' + $choice + ' -FromStartupRecord')) "Unexpected helper command line: $arguments"
    $owned = New-PanelDataConflictStartInfo $helperPath $sid $choice 4242
    Assert-Conflict ($owned.ErrorDialog -and $owned.ErrorDialogParentHandle -eq [IntPtr]4242 -and $owned.UseShellExecute -and $owned.Verb -ceq 'runas' -and
        $owned.Arguments -ceq $arguments) 'The administrator prompt is not owned by the Control Center window'
    $unowned = New-PanelDataConflictStartInfo $helperPath $sid $choice 0
    Assert-Conflict (-not $unowned.ErrorDialog -and $unowned.ErrorDialogParentHandle -eq [IntPtr]::Zero -and $unowned.Verb -ceq 'runas') 'Without a window handle the elevated start changed'
}
foreach ($case in @(
        @{ Script = $helperPath; Sid = $sid; Choice = 'keepprotected' },
        @{ Script = $helperPath; Sid = $sid; Choice = 'KeepProtected -Choice ImportLegacy' },
        @{ Script = $helperPath; Sid = $sid; Choice = '' },
        @{ Script = $helperPath; Sid = 'S-1-5-32-544'; Choice = 'KeepProtected' },
        @{ Script = $helperPath; Sid = "$sid -Choice ImportLegacy"; Choice = 'KeepProtected' },
        @{ Script = 'gesher-resolve-data-conflict.ps1'; Sid = $sid; Choice = 'KeepProtected' },
        @{ Script = ($helperPath + '" -Command "x'); Sid = $sid; Choice = 'ImportLegacy' })) {
    $refused = $false
    try { [void](Get-PanelDataConflictArguments $case.Script $case.Sid $case.Choice) } catch { $refused = $true }
    Assert-Conflict $refused "A command line was built for script '$($case.Script)', SID '$($case.Sid)' and choice '$($case.Choice)'"
}
$invokeSource = (Get-Command Invoke-PanelDataConflict).Definition
Assert-Conflict ($invokeSource.Contains('$start = New-PanelDataConflictStartInfo $script $Sid $Choice $WindowHandle') -and
    $invokeSource.Contains('[Diagnostics.Process]::Start($start)')) 'The elevated start no longer uses the arguments it was given'
# No helper installed: nothing is started and the result is an unfinished move.
$missing = Join-Path ([IO.Path]::GetTempPath()) ('gesher-no-conflict-helper-' + [guid]::NewGuid().ToString('N'))
Assert-Conflict ((Invoke-PanelDataConflict $missing $sid 'KeepProtected' 4242) -eq 2) 'A missing helper did not report an unfinished move'

foreach ($language in 'en', 'he') {
    $script:GesherUiLanguage = $language
    foreach ($code in 0, 10, 11, 12, 13, 14, 1223) {
        Assert-Conflict ((Get-PanelDataConflictMessage $code) -ceq (Get-GesherText $script:PanelDataConflictTexts[$code])) "Exit code $code lost its text ($language)"
    }
    foreach ($code in 1, 2, 5, 183) {
        Assert-Conflict ((Get-PanelDataConflictMessage $code) -ceq (Get-GesherText 'cp_data_conflict_failed' @($code))) "Exit code $code was not reported as unfinished ($language)"
    }
    $distinct = @(0, 10, 11, 12, 13, 14, 1223, 1 | ForEach-Object { Get-PanelDataConflictMessage $_ } | Select-Object -Unique)
    Assert-Conflict ($distinct.Count -eq 8) "Two outcomes share one text ($language)"
    $keep = Get-GesherText 'cp_data_conflict_keep'; $import = Get-GesherText 'cp_data_conflict_import'
    $detail = Get-GesherText 'cp_data_conflict_choose_detail'
    Assert-Conflict ($keep -cne $import -and $detail.StartsWith($keep + ':') -and $detail.Contains("`n" + $import + ':')) "The explanation does not name both answers as the buttons do ($language)"
}
$script:GesherUiLanguage = 'en'

# The dialogs, with the panel's own dialogs and action starter replaced.
function Show-ModernConfirmDialog {
    param([Parameter(Mandatory)][string] $Title, [Parameter(Mandatory)][string] $Message, [string] $Detail = $null,
        [string] $ConfirmText = '', [string] $CancelText = '', [switch] $IsDanger, [switch] $IsWarning, $IconImage = $null,
        [string] $SubTitle = $null, [switch] $CancelIsDefault, [string] $SpecialAccessPackage = $null, [switch] $CloseOnly,
        [string] $AlternativeText = $null, $OwnerWindow = $null)
    $script:Shown.Add([PSCustomObject]@{ Kind = 'confirm'; Title = $Title; Message = $Message; Detail = $Detail; Confirm = $ConfirmText
        Alternative = $AlternativeText; Cancel = $CancelText })
    return $script:Answer
}
function Show-ModernMessageDialog([string] $Title, [string] $Message, [bool] $IsError, [switch] $OfferPermissionRepair, [switch] $OfferDataConflict) {
    $script:Shown.Add([PSCustomObject]@{ Kind = 'message'; Title = $Title; Message = $Message; IsError = $IsError })
}
function Start-PanelAction([string] $operation, $request, [string] $message = '') {
    $script:Actions.Add([PSCustomObject]@{ Operation = $operation; Request = $request; Message = $message })
    return $true
}
function Reset-Dialogs($Answer) {
    $script:Shown = [Collections.Generic.List[object]]::new()
    $script:Actions = [Collections.Generic.List[object]]::new()
    $script:Answer = $Answer
}
$script:FixtureSid = $sid
function Get-PanelDesktopSid { return $script:FixtureSid }
$script:FixtureHandle = [int64]0x1234567
function Get-PanelWindowHandle { return $script:FixtureHandle }
Reset-Dialogs $null
Assert-Conflict (-not (Start-PanelDataConflict)) 'A cancelled choice reported an action'
Assert-Conflict ($script:Actions.Count -eq 0 -and $script:Shown.Count -eq 1 -and $script:Shown[0].Message -ceq (Get-GesherText 'cp_data_conflict_choose') -and
    $script:Shown[0].Detail -ceq (Get-GesherText 'cp_data_conflict_choose_detail') -and $script:Shown[0].Confirm -ceq (Get-GesherText 'cp_data_conflict_keep') -and
    $script:Shown[0].Alternative -ceq (Get-GesherText 'cp_data_conflict_import') -and $script:Shown[0].Cancel -ceq (Get-GesherText 'cp_update_cancel')) 'The choice was not explained with both answers and Cancel'
foreach ($case in @(@{ Answer = 'confirm'; Choice = 'KeepProtected' }, @{ Answer = 'alternative'; Choice = 'ImportLegacy' })) {
    Reset-Dialogs $case.Answer
    Assert-Conflict (Start-PanelDataConflict) "Answer $($case.Answer) did not start the move"
    Assert-Conflict ($script:Actions.Count -eq 1 -and $script:Actions[0].Operation -ceq 'DataConflict' -and $script:Actions[0].Request.DesktopSid -ceq $sid -and
        $script:Actions[0].Request.Choice -ceq $case.Choice -and $script:Actions[0].Request.WindowHandle -eq $script:FixtureHandle -and
        $script:Actions[0].Request.Count -eq 3 -and $script:Actions[0].Message -ceq (Get-GesherText 'cp_data_conflict_running')) "Answer $($case.Answer) did not run exactly $($case.Choice) for the desktop SID"
    $sent = ($script:Actions[0].Request | ConvertTo-Json | ConvertFrom-Json)
    Assert-Conflict ([string]$sent.Choice -ceq $case.Choice -and [int64]$sent.WindowHandle -eq $script:FixtureHandle) 'The choice did not survive the worker request'
}
function Get-PanelDesktopSid { throw 'not a desktop user' }
Reset-Dialogs 'confirm'
Assert-Conflict (-not (Start-PanelDataConflict)) 'A choice started without a desktop user SID'
Assert-Conflict ($script:Actions.Count -eq 0 -and $script:Shown.Count -eq 1 -and $script:Shown[0].Message -ceq (Get-GesherText 'cp_data_conflict_unavailable')) 'A missing desktop SID was not explained'
Reset-Dialogs $true
Assert-Conflict (Show-PanelDataConflictResult 0) 'A completed choice did not start the device after the user agreed'
Assert-Conflict ($script:Shown.Count -eq 1 -and $script:Shown[0].Message -ceq (Get-GesherText 'cp_data_conflict_done') -and
    $script:Shown[0].Confirm -ceq (Get-GesherText 'cp_btn_start') -and $script:Actions.Count -eq 1 -and $script:Actions[0].Operation -ceq 'Device' -and
    $script:Actions[0].Request.Command -ceq 'start') 'The result did not offer to start the device'
Reset-Dialogs $false
Assert-Conflict (-not (Show-PanelDataConflictResult 0) -and $script:Actions.Count -eq 0) 'The device started without the user''s answer'
foreach ($case in @(@{ Code = 1223; Error = $false }, @{ Code = 10; Error = $true }, @{ Code = 11; Error = $true }, @{ Code = 12; Error = $true },
        @{ Code = 13; Error = $true }, @{ Code = 14; Error = $true }, @{ Code = 1; Error = $true })) {
    Reset-Dialogs $true
    [void](Show-PanelDataConflictResult $case.Code)
    Assert-Conflict ($script:Actions.Count -eq 0 -and $script:Shown.Count -eq 1 -and $script:Shown[0].Kind -eq 'message' -and
        $script:Shown[0].IsError -eq $case.Error -and $script:Shown[0].Message -ceq (Get-PanelDataConflictMessage $case.Code)) "Exit code $($case.Code) was not reported as is"
}
. (Join-Path $package 'gesher-panel-repair.ps1')
. (Join-Path $package 'gesher-panel-data-conflict.ps1')

if ($onWindows) {
    # Windows splits the command line into exactly the helper's parameters.
    $fixture = Join-Path ([IO.Path]::GetTempPath()) ("gesher conflict O'Brien " + [char]0x05e9 + ' ' + [guid]::NewGuid().ToString('N'))
    [void][IO.Directory]::CreateDirectory($fixture)
    try {
        $script = Join-Path $fixture 'gesher-resolve-data-conflict.ps1'
        [IO.File]::WriteAllText($script, @'
param([string] $DesktopSid, [string] $Choice, [switch] $FromStartupRecord)
[IO.File]::WriteAllText((Join-Path $PSScriptRoot 'received.json'), (@{ Sid = $DesktopSid; Choice = $Choice; FromRecord = [bool]$FromStartupRecord; Extra = @($args).Count } | ConvertTo-Json))
exit 14
'@, [Text.UTF8Encoding]::new($true))
        $start = [Diagnostics.ProcessStartInfo]::new((Join-Path ([Environment]::GetFolderPath('System')) 'WindowsPowerShell\v1.0\powershell.exe'))
        $start.Arguments = Get-PanelDataConflictArguments $script $sid 'ImportLegacy'
        $start.UseShellExecute = $false
        $start.CreateNoWindow = $true
        $process = [Diagnostics.Process]::Start($start)
        try { $process.WaitForExit(); $code = $process.ExitCode } finally { $process.Dispose() }
        $seen = [IO.File]::ReadAllText((Join-Path $fixture 'received.json')) | ConvertFrom-Json
        Assert-Conflict ($code -eq 14 -and $seen.Sid -ceq $sid -and $seen.Choice -ceq 'ImportLegacy' -and $seen.FromRecord -and $seen.Extra -eq 0) 'The helper did not receive exactly the SID, the choice and -FromStartupRecord, or its exit code was lost'
    } finally { Remove-Item -LiteralPath $fixture -Recurse -Force -ErrorAction SilentlyContinue }
}

# The worker offers the choice only for a start that found the conflict's
# error, and runs the helper in its own operation.
$actions = [IO.File]::ReadAllText((Join-Path $package 'gesher-panel-actions.ps1'))
Assert-Conflict ($actions.Contains('if ($LASTEXITCODE -eq 183 -and $arguments.Count -eq 1 -and $arguments[0] -eq ''start'') {')) 'The choice is no longer limited to a start that found two copies of the data'
Assert-Conflict ($actions.Contains('$outcome.DataConflictResult = Invoke-PanelDataConflict $here ([string]$request.DesktopSid) ([string]$request.Choice) ([int64]$request.WindowHandle)')) 'The choice no longer runs the installed helper with the user''s answer and the window handle'
Write-Output "Control Center data conflict choice: $($script:Checks) checks passed."
