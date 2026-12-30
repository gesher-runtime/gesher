# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# The Control Center's Repair permissions action and the repair helper's
# -FromStartupRecord decision. Runs on Windows PowerShell 5.1 and PowerShell 7;
# the checks that need a Windows account or process run on Windows only. The
# repair of real ACLs is ProtectedPermissionRepairChecks.ps1 (administrator).
param([string] $PanelPath = (Join-Path $PSScriptRoot '../../../tools/package/gesher-control-panel.ps1'))
$ErrorActionPreference = 'Stop'
$package = Split-Path ([IO.Path]::GetFullPath($PanelPath))
$onWindows = $PSVersionTable.PSEdition -ne 'Core' -or $IsWindows
$script:Checks = 0
function Assert-Repair([bool] $Condition, [string] $Message) {
    if (-not $Condition) { throw $Message }
    $script:Checks++
}

# --- The helper reads the record; only its Explorer-grant stages qualify.
. (Join-Path $package 'gesher-repair-protected-permissions.ps1')
function New-StartupRecord([string] $Stage, [string] $Win32 = '5', [string] $Reason = 'ace_desktop_user', [string] $Middle = '') {
    # The broker's exact field order (RecordStartup in protected_runtime_session.cc).
    $line = "Gesher protected startup: stage=$Stage win32=$Win32 profile_cleanup_win32=0 privilege_restore_win32=0 portable_commit_win32=0 launch_stage=none$Middle"
    if ($Reason) { $line += " private_directory_reason=$Reason" }
    return $line + "`r`n"
}
Assert-Repair ((Get-GesherStartupRepairTarget (New-StartupRecord 'data.protected-parent.validate')) -ceq 'ProtectedParent') 'Container grant not recognized'
Assert-Repair ((Get-GesherStartupRepairTarget (New-StartupRecord 'data.desktop-owner-root.validate')) -ceq 'DesktopOwnerRoot') 'Desktop-owner grant not recognized'
# The desktop user's profile root (issue #868).
Assert-Repair ((Get-GesherStartupRepairTarget (New-StartupRecord 'data.desktop-private-root.validate')) -ceq 'DesktopPrivateRoot') 'Profile-root grant not recognized'
Assert-Repair ((Get-GesherStartupRepairTarget ((New-StartupRecord 'data.protected-parent.validate').TrimEnd())) -ceq 'ProtectedParent') 'A record without its line end was not recognized'
Assert-Repair ((Get-GesherStartupRepairTarget (New-StartupRecord 'data.desktop-owner-root.validate' -Middle ' broker_exit=0xc0000135 runtime_acl_phase=query-dacl runtime_acl_path=a b')) -ceq 'DesktopOwnerRoot') 'Optional fields hid the reason'
# The logs folder below a profile root (issue #868): data.protected-directories.validate names
# the folder it refused in protected_directory=<token>, just before the reason.
Assert-Repair ((Get-GesherStartupRepairTarget (New-StartupRecord 'data.protected-directories.validate' -Middle ' protected_directory=logs')) -ceq 'ProtectedLogs') 'Logs-folder grant not recognized'
Assert-Repair ((Get-GesherStartupRepairTarget (New-StartupRecord 'data.protected-directories.validate' -Middle ' broker_exit=0x00000001 protected_directory=logs')) -ceq 'ProtectedLogs') 'Optional fields hid the logs folder'
# The broker's installation-state directories (issue #944): each stage names its level of the chain.
foreach ($case in @(@{ Stage = 'data.installation-state-root'; Target = 'InstallationStateRoot'; Level = 0 },
        @{ Stage = 'data.installation-state-owner'; Target = 'InstallationStateOwner'; Level = 1 },
        @{ Stage = 'data.installation-state-profile'; Target = 'InstallationStateProfile'; Level = 2 })) {
    # Not $target: the dot-sourced helper's ValidateSet parameter is $Target.
    $mapped = Get-GesherStartupRepairTarget (New-StartupRecord $case.Stage)
    Assert-Repair ($mapped -ceq $case.Target -and $script:GesherInstallationStateLevels[$mapped] -eq $case.Level) "$($case.Stage) was not mapped to its installation-state level"
}
foreach ($case in @(
        @{ Name = 'another reason'; Record = (New-StartupRecord 'data.protected-parent.validate' -Reason 'ace_other_account') },
        @{ Name = 'a capability'; Record = (New-StartupRecord 'data.desktop-owner-root.validate' -Reason 'ace_capability') },
        @{ Name = 'no reason'; Record = (New-StartupRecord 'data.protected-parent.validate' -Reason '') },
        @{ Name = 'another error'; Record = (New-StartupRecord 'data.protected-parent.validate' -Win32 '87') },
        @{ Name = 'error 50'; Record = (New-StartupRecord 'data.protected-parent.validate' -Win32 '50') },
        @{ Name = 'the grant stage'; Record = (New-StartupRecord 'data.protected-parent.grant') },
        @{ Name = 'the private root grant stage'; Record = (New-StartupRecord 'data.desktop-private-root.grant') },
        @{ Name = 'the private root with a package'; Record = (New-StartupRecord 'data.desktop-private-root.validate' -Reason 'ace_package') },
        @{ Name = 'the private root with another error'; Record = (New-StartupRecord 'data.desktop-private-root.validate' -Win32 '2') },
        # Continue there reached the application data below them: never repaired.
        @{ Name = 'a protected directory'; Record = (New-StartupRecord 'data.protected-directories.validate') },
        @{ Name = 'the data folder'; Record = (New-StartupRecord 'data.protected-directories.validate' -Middle ' protected_directory=data') },
        @{ Name = 'the stage folder'; Record = (New-StartupRecord 'data.protected-directories.validate' -Middle ' protected_directory=stage') },
        @{ Name = 'the tmp folder'; Record = (New-StartupRecord 'data.protected-directories.validate' -Middle ' protected_directory=tmp') },
        @{ Name = 'the media folder'; Record = (New-StartupRecord 'data.protected-directories.validate' -Middle ' protected_directory=media') },
        @{ Name = 'the media-0 folder'; Record = (New-StartupRecord 'data.protected-directories.validate' -Middle ' protected_directory=media-0') },
        @{ Name = 'the data-data folder'; Record = (New-StartupRecord 'data.protected-directories.validate' -Middle ' protected_directory=data-data') },
        @{ Name = 'the user_de folder'; Record = (New-StartupRecord 'data.protected-directories.validate' -Middle ' protected_directory=user_de') },
        @{ Name = 'the user_de-0 folder'; Record = (New-StartupRecord 'data.protected-directories.validate' -Middle ' protected_directory=user_de-0') },
        @{ Name = 'the logs folder with a package'; Record = (New-StartupRecord 'data.protected-directories.validate' -Reason 'ace_package' -Middle ' protected_directory=logs') },
        @{ Name = 'the logs folder with another error'; Record = (New-StartupRecord 'data.protected-directories.validate' -Win32 '2' -Middle ' protected_directory=logs') },
        @{ Name = 'the logs folder without a reason'; Record = (New-StartupRecord 'data.protected-directories.validate' -Reason '' -Middle ' protected_directory=logs') },
        @{ Name = 'the logs folder being adopted'; Record = (New-StartupRecord 'data.protected-directories.adopt' -Middle ' protected_directory=logs') },
        @{ Name = 'the logs folder grant stage'; Record = (New-StartupRecord 'data.protected-directories.grant' -Middle ' protected_directory=logs') },
        @{ Name = 'the logs folder not before the reason'; Record = (New-StartupRecord 'data.protected-directories.validate' -Middle ' protected_directory=logs extra=1') },
        @{ Name = 'a longer folder token'; Record = (New-StartupRecord 'data.protected-directories.validate' -Middle ' protected_directory=logsx') },
        @{ Name = 'an upper-case folder token'; Record = (New-StartupRecord 'data.protected-directories.validate' -Middle ' protected_directory=LOGS') },
        @{ Name = 'a logs path'; Record = (New-StartupRecord 'data.protected-directories.validate' -Middle ' protected_directory=x\logs') },
        # Not fatal: the session removes and makes it again, or starts without it.
        @{ Name = 'the abstract transport directory'; Record = (New-StartupRecord 'data.abstract-transport.validate') },
        @{ Name = 'a protected directory being adopted'; Record = (New-StartupRecord 'data.protected-directories.adopt') },
        @{ Name = 'an installation-state folder with another reason'; Record = (New-StartupRecord 'data.installation-state-owner' -Reason 'ace_other_account') },
        @{ Name = 'an installation-state folder with a package'; Record = (New-StartupRecord 'data.installation-state-root' -Reason 'ace_package') },
        @{ Name = 'an installation-state link'; Record = (New-StartupRecord 'data.installation-state-profile' -Reason 'reparse_point') },
        @{ Name = 'an installation-state folder with another error'; Record = (New-StartupRecord 'data.installation-state-root' -Win32 '2') },
        @{ Name = 'an unknown installation-state stage'; Record = (New-StartupRecord 'data.installation-state-root.validate') },
        @{ Name = 'the profile hash stage'; Record = (New-StartupRecord 'data.desktop-profile-hash') },
        @{ Name = 'the desktop token stage'; Record = (New-StartupRecord 'data.desktop-token-user') },
        @{ Name = 'a longer reason'; Record = (New-StartupRecord 'data.protected-parent.validate' -Reason 'ace_desktop_user_x') },
        @{ Name = 'an upper-case stage'; Record = (New-StartupRecord 'DATA.PROTECTED-PARENT.VALIDATE') },
        @{ Name = 'a reason before another field'; Record = ((New-StartupRecord 'data.protected-parent.validate').TrimEnd() + " extra=1`r`n") },
        @{ Name = 'two records'; Record = ((New-StartupRecord 'data.protected-directories.validate' -Reason 'ace_other_account') + (New-StartupRecord 'data.protected-parent.validate')) },
        @{ Name = 'a prefixed line'; Record = ('x' + (New-StartupRecord 'data.protected-parent.validate')) },
        @{ Name = 'the begin record'; Record = "Gesher protected startup: stage=desktop.begin win32=0 profile_cleanup_win32=0 privilege_restore_win32=0 portable_commit_win32=0 launch_stage=none`r`n" },
        @{ Name = 'an empty record'; Record = '' },
        @{ Name = 'no record'; Record = $null })) {
    Assert-Repair ($null -eq (Get-GesherStartupRepairTarget $case.Record)) "A record with $($case.Name) selected a repair"
}
Initialize-GesherPermissionRepair
function Get-WrappedExit([Exception] $Exception) {
    return Get-GesherRepairFailureExit ([Management.Automation.MethodInvocationException]::new('wrapped', $Exception))
}
Assert-Repair ((Get-WrappedExit ([GesherPermissionRepair+Refused]::new('Unrecognized trustee; no repair performed', $false))) -eq 11) 'A permission refusal was not reported as a refusal'
Assert-Repair ((Get-WrappedExit ([GesherPermissionRepair+Refused]::new('Not a real directory', $true))) -eq 12) 'A link refusal was not reported as a location refusal'
Assert-Repair ((Get-GesherRepairFailureExit ([GesherPermissionRepair+Refused]::new('x', $false))) -eq 11) 'An unwrapped refusal was not classified'
Assert-Repair ((Get-WrappedExit ([ComponentModel.Win32Exception]::new(5, 'Write root DACL'))) -eq 1) 'A failed write was reported as a refusal'
Assert-Repair ((Get-WrappedExit ([InvalidOperationException]::new('Root ACL readback differs; export diagnostics.'))) -eq 1) 'An unverified write was reported as a refusal'
Assert-Repair ([GesherPermissionRepair+Refused]::new('x', $false) -is [InvalidOperationException]) 'Existing callers no longer see refusals as InvalidOperationException'
# The directory the record names no longer exists: nothing to repair, not a failure.
$notFound = [GesherPermissionRepair+Missing]::new('missing', [ComponentModel.Win32Exception]::new(2))
Assert-Repair ((Get-WrappedExit $notFound) -eq 10 -and (Get-GesherRepairFailureExit $notFound) -eq 10) 'A missing directory was not reported as not applicable'
Assert-Repair ((Get-WrappedExit ([ComponentModel.Win32Exception]::new(3, 'Cannot pin C:\ProgramData'))) -eq 1) 'An unclassified missing path was reported as not applicable'
$helperSource = [IO.File]::ReadAllText((Join-Path $package 'gesher-repair-protected-permissions.ps1'))
# Installation-state directories accept no runtime or package grant (the broker validates them
# with neither) and an Administrators owner (as the broker does); every directory of the chain,
# and every file and directory directly in each directory to repair, is validated before the
# first change; files lose their inherited copy of the grant before their directory loses the
# grant; and a failure after an earlier object was repaired is an unfinished repair, never a refusal.
$firstChange = $helperSource.IndexOf('backups.Add(RemoveAce(file.Handle')
Assert-Repair ($helperSource.Contains('} else if (runtime != null && (sid == runtime || PackageSid(sid))) {') -and
    $helperSource.Contains('repaired[i] = ValidatedAcl(originals[i], desktop, null, true);') -and
    $helperSource.Contains('for (int i=0; i<pins.Count; i++) StillReal(pins[i], pinned[i]);') -and
    # Twice for the installation-state chain (files, then directories), once for the profile
    # roots and twice for the logs folders (files, then folders).
    ([regex]::Matches($helperSource, [regex]::Escape('if (backups.Count == 0) throw;'))).Count -eq 5 -and
    $helperSource.IndexOf('if (!named) throw Refuse(') -ge 0 -and $firstChange -ge 0 -and
    $helperSource.IndexOf('if (!named) throw Refuse(') -lt $helperSource.IndexOf('InspectEntries(handles[i], paths[i], i, chains[i], desktop, files, true);') -and
    $helperSource.IndexOf('InspectEntries(handles[i], paths[i], i, chains[i], desktop, files, true);') -lt $firstChange -and
    $helperSource.IndexOf('for (int i=0; i<pins.Count; i++) StillReal(pins[i], pinned[i]);') -lt $firstChange -and
    $firstChange -lt $helperSource.IndexOf('backups.Add(RemoveGrant(handles[i]')) 'The installation-state chain is no longer validated whole, files included, with no runtime grant, before any change'
# After the last change, the entries of each directory repaired are checked again (the desktop
# user could add or replace them until then); one that would not be left as it is makes an
# unfinished repair. At most 4096 entries are checked before (and at most 4096 + 64 listed in
# the desktop user's directory for its profile directories), listed through the held handle.
$lastChange = $helperSource.IndexOf('backups.Add(RemoveGrant(handles[i]')
$recheck = $helperSource.IndexOf('unrepaired.AddRange(Unrepaired(handles[i], paths[i], chains[i], desktop, MaximumEntries + written[i], true));')
Assert-Repair ($recheck -gt $lastChange -and $lastChange -ge 0 -and
    $helperSource.IndexOf('if (unrepaired.Count > 0) throw LateEntries(unrepaired, backups);', $recheck) -gt $recheck -and
    $helperSource.Contains('foreach (Entry entry in ListEntries(root, path, MaximumEntries)) {') -and
    $helperSource.Contains('const int MaximumProfiles = 64, MaximumEntries = 4096;') -and
    $helperSource.Contains('foreach (Entry child in ListEntries(owner, path, MaximumEntries + MaximumProfiles)) {') -and
    -not $helperSource.Contains('Int32.MaxValue') -and
    $helperSource.Contains('GetFileInformationByHandleEx(directory, first ? 11 : 10, buffer, (uint)buffer.Length)') -and
    -not $helperSource.Contains('Directory.EnumerateFileSystemEntries(') -and -not $helperSource.Contains('Directory.GetDirectories(')) 'The installation-state entries are no longer listed through the held directory and checked again after the repair'
# Every full path given to a Win32 call is opened in its extended-length form (Windows
# PowerShell 5.1 is not long-path aware); messages and backups keep the DOS path.
Assert-Repair ($helperSource.Contains('var handle = CreateFile(Win32Path(path), access,') -and
    ([regex]::Matches($helperSource, '(?<!Nt)CreateFile\(')).Count -eq 2) 'A path is opened without its extended-length form'
# A directory listed through its handle is pinned with FILE_LIST_DIRECTORY (a
# READ_ATTRIBUTES | READ_CONTROL pin is refused the listing), and the desktop user's
# directory above the profile roots, which is only listed, is never pinned writable.
Assert-Repair ($helperSource.Contains('const uint ListDirectory = 0x1,') -and
    $helperSource.Contains('var ownerHandle = PinTargetAccess(owner, ListDirectory | ReadAttributes | ReadControl);') -and
    -not $helperSource.Contains('var ownerHandle = PinTarget(owner, false);')) 'The desktop user''s directory is pinned without the access its listing needs'
# A file directly in a directory to repair: only the inherited Explorer grant is removed; any
# other entry for the desktop user, an owner other than SYSTEM or Administrators, an untrusted
# trustee, a link or a second hard link is refused.
Assert-Repair ($helperSource.Contains('ace.AceFlags != AceFlags.Inherited || ace.AccessMask != FullControl || ++removed != 1)') -and
    $helperSource.Contains('if (original.Owner == null || (original.Owner.Value != "S-1-5-18" && original.Owner.Value != "S-1-5-32-544"))') -and
    $helperSource.Contains('if (!TrustedFileTrustee(sid)) throw Refuse(') -and
    $helperSource.Contains('if (info.Links != 1) throw new Refused(') -and
    $helperSource.Contains('if ((info.Attributes & 0x400) != 0) throw new Refused("A link is at " + child') -and
    $helperSource.Contains('if (InheritsDesktop(original, desktop))') -and
    $helperSource.Contains('throw Refuse("The directory " + child + " belongs to the desktop user;')) 'Files in the installation-state chain are no longer validated'
# A file that is changed must carry nothing but the entries it inherited for SYSTEM and
# Administrators besides the grant (Gesher creates these files with default permissions).
Assert-Repair ($helperSource.Contains('common.AceFlags != AceFlags.Inherited || (sid != "S-1-5-18" && sid != "S-1-5-32-544"))') -and
    $helperSource.IndexOf('if (!inheritedOnly)') -gt $helperSource.IndexOf('if (removed == 0) return null;')) 'A file that is changed may carry other entries'
# The record names a profile directory and none exists: not applicable, like any missing directory.
Assert-Repair ($helperSource.Contains('if (level == 2 && names.Count == 0)') -and
    $helperSource.Contains('throw new Missing("No desktop profile directory exists;')) 'A missing profile directory is no longer reported as not applicable'
# Program Files as the broker finds it, not from the process environment.
Assert-Repair ($helperSource.Contains('new Guid("6D809377-6AF0-444b-8957-A3773F02200E")') -and $helperSource.Contains("GetValue('ProgramW6432Dir')") -and
    -not $helperSource.Contains('$env:ProgramW6432')) 'Program Files is no longer the broker''s FOLDERID_ProgramFilesX64'
Assert-Repair ($helperSource.Contains('@"\Adesktop-[0-9a-f]{64}\z"') -and $helperSource.Contains('const string Broker = "Gesher Raw USB Broker", InstallationState = "installation-state";')) 'The installation-state chain names other directories'
# The desktop user's profile roots (issue #868): the broker accepts the runtime, AppContainer
# packages and OWNER RIGHTS limited to read control there, which are kept as they are; every
# profile root that names the desktop user, and every entry directly in each one to repair, is
# validated before the first change. Nothing directly in a profile root is ever changed (Gesher
# keeps only protected directories there, where Continue's inherited copies stop): a file that
# names the desktop user, a directory that inherited the grant or one the desktop user owns is
# refused, and the entries are checked again after the last change.
$privateRoot = $helperSource.IndexOf('public static string RepairPrivateRootAtAnchor(')
$privateEnd = $helperSource.IndexOf('static InvalidOperationException LateEntries(', $privateRoot)
Assert-Repair ($privateRoot -ge 0 -and $privateEnd -gt $privateRoot) 'The profile-root repair is missing'
$privateSource = $helperSource.Substring($privateRoot, $privateEnd - $privateRoot)
$privateFirstChange = $privateSource.IndexOf('backups.Add(RemoveGrant(handles[i]')
Assert-Repair ($privateFirstChange -ge 0 -and
    $privateSource.IndexOf('repaired[i] = ValidatedPrivateRootAcl(originals[i], desktop, runtime); named = true;') -ge 0 -and
    $privateSource.IndexOf('if (!named) throw Refuse(') -lt $privateSource.IndexOf('InspectEntries(handles[i], paths[i], i, none, desktop, kept, false);') -and
    $privateSource.IndexOf('InspectEntries(handles[i], paths[i], i, none, desktop, kept, false);') -lt $privateFirstChange -and
    $privateSource.IndexOf('for (int i=0; i<pins.Count; i++) StillReal(pins[i], pinned[i]);') -lt $privateFirstChange -and
    $privateSource.IndexOf('unrepaired.AddRange(Unrepaired(handles[i], paths[i], none, desktop, MaximumEntries + written[i], false));') -gt $privateFirstChange -and
    $privateSource.Contains('if (unrepaired.Count > 0) throw LateEntries(unrepaired, backups);') -and
    $privateSource.Contains('if (backups.Count == 0) throw;') -and
    $privateSource.Contains('var names = ProfileNames(ownerHandle, owner);') -and
    $privateSource.Contains('if (names.Count == 0) throw new Missing(') -and
    -not $privateSource.Contains('RemoveAce(') -and -not [regex]::IsMatch($privateSource, '(?:InspectEntries|Unrepaired)\([^;]*, true\)')) 'The profile roots are no longer validated whole, with what is directly in them, before any change, or something in them is changed'
Assert-Repair ($helperSource.Contains('} else if (sid == runtime || PackageSid(sid)) {') -and
    $helperSource.Contains('if (ace.AceFlags != inheritable && ace.AceFlags != AceFlags.None)') -and
    $helperSource.Contains('if (ace.AceFlags != inheritable || ace.AccessMask != FullControl || ++removed != 1)') -and
    $helperSource.Contains('if (!repairFiles) { CheckKeptFile(original, desktop, child); return null; }') -and
    $helperSource.IndexOf('if (!repairFiles) { CheckKeptFile(original, desktop, child); return null; }') -lt $helperSource.IndexOf('var repaired = ValidatedFileAcl(original, desktop, child);') -and
    $helperSource.Contains('if (NamesDesktop(original, desktop))') -and
    $helperSource.Contains('if (original.Owner == null || original.Owner.Value == "S-1-3-4" || !TrustedFileTrustee(original.Owner.Value))')) 'A profile root or a file in it is no longer validated as the broker creates them'
# The logs folders below the profile roots (issue #868): validated as the broker validates them
# (as a profile root); every logs folder that names the desktop user, and every entry directly
# in each one to repair, is validated before the first change; the log files lose their
# inherited copy of the grant before their folder loses the grant; any folder in logs is
# refused; and the entries are checked again after the last change. Nothing outside the logs
# folders is changed.
$logsStart = $helperSource.IndexOf('public static string RepairLogsAtAnchor(')
$logsEnd = $helperSource.IndexOf('public static string ProgramFilesX64(', $logsStart)
Assert-Repair ($logsStart -ge 0 -and $logsEnd -gt $logsStart) 'The logs repair is missing'
$logsSource = $helperSource.Substring($logsStart, $logsEnd - $logsStart)
$logsFirstChange = $logsSource.IndexOf('backups.Add(RemoveAce(file.Handle')
$logsLastChange = $logsSource.IndexOf('backups.Add(RemoveGrant(handles[i]')
Assert-Repair ($logsFirstChange -ge 0 -and $logsLastChange -gt $logsFirstChange -and
    $logsSource.Contains('repaired[i] = ValidatedPrivateRootAcl(originals[i], desktop, runtime); named = true;') -and
    $logsSource.IndexOf('if (!named) throw Refuse(') -lt $logsSource.IndexOf('InspectLogEntries(handles[i], paths[i], i, desktop, runtime, files);') -and
    $logsSource.IndexOf('InspectLogEntries(handles[i], paths[i], i, desktop, runtime, files);') -lt $logsFirstChange -and
    $logsSource.IndexOf('for (int i=0; i<pins.Count; i++) StillReal(pins[i], pinned[i]);') -lt $logsFirstChange -and
    $logsSource.IndexOf('unrepaired.AddRange(UnrepairedLogs(handles[i], paths[i], desktop, runtime, MaximumEntries + written[i]));') -gt $logsLastChange -and
    $logsSource.Contains('if (unrepaired.Count > 0) throw LateEntries(unrepaired, backups);') -and
    $logsSource.Contains('var ownerHandle = PinTargetAccess(owner, ListDirectory | ReadAttributes | ReadControl);') -and
    $logsSource.Contains('pins.Add(PinTarget(profile, false)); pinned.Add(profile);') -and
    $logsSource.Contains('string logs = Path.Combine(profile, Logs);') -and
    $logsSource.Contains('if (handles.Count == 0) throw new Missing(') -and
    -not $logsSource.Contains('InspectEntries(') -and -not $logsSource.Contains('Unrepaired(')) 'The logs folders are no longer validated whole, with what is directly in them, before any change'
Assert-Repair ($helperSource.Contains('throw Refuse("The folder " + child + " is in a logs folder, where Gesher keeps no folder; no repair performed");') -and
    $helperSource.Contains('foreach (Entry entry in ListEntries(root, path, MaximumEntries)) {') -and
    $helperSource.Contains('var repaired = ValidatedLogFileAcl(original, desktop, runtime, leaf, child);') -and
    $helperSource.Contains('var file = InspectLogEntry(root, path, entry.Name, desktop, runtime);')) 'A file or folder in a logs folder is no longer validated'
# A log file is owned by SYSTEM, Administrators or exactly the protected runtime (no other service
# or package). Beside the inherited copy of the grant, only one explicit allow entry for the desktop
# user, with exactly the broker's read/write mask, on an app's .logcat (never system_server.logcat)
# is removed with it; that entry alone, a second copy or any other entry for the desktop user is refused.
$logFileStart = $helperSource.IndexOf('static RawAcl ValidatedLogFileAcl(RawSecurityDescriptor original, string desktop, string runtime, string leaf, string path) {')
$logFileEnd = $helperSource.IndexOf('static FileRepair InspectLogEntry(', [Math]::Max($logFileStart, 0))
Assert-Repair ($logFileStart -ge 0 -and $logFileEnd -gt $logFileStart) 'The log file check is missing'
$logFileSource = $helperSource.Substring($logFileStart, $logFileEnd - $logFileStart)
Assert-Repair ($logFileSource.Contains('if (original.Owner == null || (original.Owner.Value != "S-1-5-18" && original.Owner.Value != "S-1-5-32-544" && original.Owner.Value != runtime))') -and
    -not $logFileSource.Contains('TrustedFileTrustee(original.Owner.Value)') -and -not $logFileSource.Contains('PackageSid(original.Owner') -and
    $logFileSource.Contains('if (ace.AceFlags == AceFlags.Inherited && ace.AccessMask == FullControl && ++removed == 1) continue;') -and
    $logFileSource.Contains('if (ace.AceFlags == AceFlags.None && ace.AccessMask == LogcatReadWrite && UnisolatedLogcat(leaf) && ++broker == 1) continue;') -and
    $logFileSource.Contains('const int LogcatReadWrite = 0x12019f;') -and
    $logFileSource.Contains('return leaf.Length > ".logcat".Length && leaf.EndsWith(".logcat", StringComparison.Ordinal) &&') -and
    $logFileSource.Contains('!String.Equals(leaf, "system_server.logcat", StringComparison.OrdinalIgnoreCase);') -and
    $logFileSource.Contains('if (broker == 0) return null;') -and
    $logFileSource.IndexOf('if (broker == 0) return null;') -lt $logFileSource.IndexOf('if ((original.ControlFlags & ControlFlags.DiscretionaryAclProtected) != 0)')) 'A log file''s owner or the desktop user''s entries on it are no longer checked as the broker makes them'
# -FromStartupRecord dispatches ProtectedLogs to the logs repair, and both of the helper's
# ValidateSets (the script's and Repair-GesherProtectedRootPermissions') accept it.
Assert-Repair ($helperSource.Contains("    if (`$Target -eq 'ProtectedLogs') { return [GesherPermissionRepair]::RepairLogs(`$anchor, `$DesktopSid) }") -and
    $helperSource.IndexOf("if (`$Target -eq 'ProtectedLogs') { return [GesherPermissionRepair]::RepairLogs(") -gt $helperSource.IndexOf('function Repair-GesherProtectedRootPermissions(')) 'ProtectedLogs is no longer dispatched to the logs repair'
$validateSets = @([regex]::Matches($helperSource, '\[ValidateSet\((?<values>[^)]*)\)\]') | ForEach-Object { $_.Groups['values'].Value })
Assert-Repair ($validateSets.Count -eq 2 -and @($validateSets | Where-Object { $_.Split(',') -ccontains "'ProtectedLogs'" }).Count -eq 2) "A ValidateSet of the helper does not accept ProtectedLogs: $($validateSets -join ' | ')"
$helperAst = [Management.Automation.Language.Parser]::ParseInput($helperSource, [ref]$null, [ref]$null)
$scriptTarget = @($helperAst.ParamBlock.Parameters | Where-Object { $_.Name.VariablePath.UserPath -ceq 'Target' })
$scriptSet = @($scriptTarget | ForEach-Object { $_.Attributes } | Where-Object { $_.TypeName.Name -ceq 'ValidateSet' } |
    ForEach-Object { $_.PositionalArguments } | ForEach-Object { $_.Value })
$functionSet = (Get-Command Repair-GesherProtectedRootPermissions).Parameters['Target'].Attributes |
    Where-Object { $_ -is [Management.Automation.ValidateSetAttribute] } | ForEach-Object { $_.ValidValues }
Assert-Repair ($scriptSet -ccontains 'ProtectedLogs' -and @($functionSet) -ccontains 'ProtectedLogs') 'The script or Repair-GesherProtectedRootPermissions no longer accepts -Target ProtectedLogs'
# The broker names the folder in its record with a fixed token, never a path, just before the
# reason (the helper above reads it there): the nine folders of PrepareData's loop, logs among them.
$session = [IO.File]::ReadAllText((Join-Path $package '../../compat/usb_storage/protected_runtime_session.cc'))
$loopStart = $session.IndexOf('protected_directories[] = {')
$loop = if ($loopStart -ge 0) { $session.Substring($loopStart, $session.IndexOf('};', $loopStart) - $loopStart) } else { '' }
$tokens = @([regex]::Matches($loop, '\{[^{}]*?, "(?<token>[a-z0-9_-]+)"\}') | ForEach-Object { $_.Groups['token'].Value })
Assert-Repair (($tokens -join ',') -ceq 'data,stage,logs,tmp,media,media-0,data-data,user_de,user_de-0') "The protected folders' record tokens changed: $($tokens -join ',')"
Assert-Repair ($session.Contains('protected_directory ? " protected_directory=" : "", protected_directory ? protected_directory : "",') -and
    $session.IndexOf('protected_directory ? " protected_directory=" : ""') -lt $session.IndexOf('private_directory_reason ? " private_directory_reason=" : ""') -and
    $session.Contains('startup_stage_ = protected_directory_stage_ = "data.protected-directories.validate";') -and
    $session.Contains('protected_directory_stage_ = protected_directory_ = nullptr;')) 'The record no longer names the protected folder just before the reason'
# Each of the three places that write a failed startup's record passes the folder on, and the
# getter names it only while one of the loop's stages is still the reported stage.
Assert-Repair ($session.Contains('session_->private_directory_reason(), session_->protected_directory());') -and
    $session.Contains('const char* failed_directory = session_->protected_directory();  // Static literal.') -and
    $session.Contains('{}, nullptr, LifecycleLog::kStartup, failed_reason, failed_directory);') -and
    $session.Contains('protected_directory = session.protected_directory();') -and
    $session.Contains('LifecycleLog::kStartup, private_directory_reason, protected_directory);') -and
    $session.Contains('startup_stage_ = protected_directory_stage_ = "data.protected-directories.adopt";') -and
    $session.Contains('startup_stage_ = protected_directory_stage_ = "data.protected-directories.grant";') -and
    $session.Contains("  const char* protected_directory() const {`n    return protected_directory_stage_ && protected_directory_stage_ == startup_stage_ ? protected_directory_ : nullptr;`n  }")) 'A startup record no longer receives the protected folder, or the folder outlives its stage'
$partial = [InvalidOperationException]::new('Write root DACL. Already repaired, with backups: a', [ComponentModel.Win32Exception]::new(5))
Assert-Repair ((Get-WrappedExit $partial) -eq 1) 'A partly repaired chain was not reported as an unfinished repair'
Assert-Repair ($helperSource.Contains('if (ownerRoot) pins.Add(PinTarget(container, false));') -and $helperSource.Contains('var root = PinTarget(path, true); pins.Add(root);') -and
    $helperSource.Contains('if (e.NativeErrorCode == 2 || e.NativeErrorCode == 3)')) 'Only the directory to repair reports a missing path as not applicable'
# A backup already exists when the root changes during it: an unfinished repair, never "refused, nothing changed".
Assert-Repair ($helperSource.Contains('throw new InvalidOperationException(noun + " security changed during backup;') -and
    -not $helperSource.Contains('Refuse("Root security changed during backup')) 'A change during the backup is no longer reported as an unfinished repair'
Assert-Repair ($script:GesherRepairExit.Repaired -eq 0 -and $script:GesherRepairExit.Failed -eq 1 -and $script:GesherRepairExit.NotApplicable -eq 10 -and
    $script:GesherRepairExit.RefusedPermissions -eq 11 -and $script:GesherRepairExit.RefusedLocation -eq 12 -and $script:GesherRepairExit.RecordUnavailable -eq 13) 'Helper exit codes changed without the Control Center texts'
if ($onWindows) {
    Assert-Repair ([GesherPermissionRepair]::DesktopUser('S-1-5-21-1-2-3-1001') -ceq 'S-1-5-21-1-2-3-1001') 'A local account was not accepted'
    Assert-Repair ([GesherPermissionRepair]::DesktopUser('S-1-12-1-1-2-3-4') -ceq 'S-1-12-1-1-2-3-4') 'A Microsoft Entra ID account was not accepted'
    foreach ($sid in 'S-1-5-32-544', 'S-1-5-18', 'S-1-1-0', 'S-1-5-21-1-2-3', 'S-1-15-2-1-2-3-4-5-6-7', '..\S-1-5-21-1-2-3-4', 'S-1-5-21-1-2-3-4\..') {
        $refused = $false
        try { [void][GesherPermissionRepair]::DesktopUser($sid) } catch { $refused = $true }
        Assert-Repair $refused "A non-user SID was accepted as the desktop user: $sid"
        $refused = $false
        # The owner-root name is the SID itself: a malformed one must never become a path.
        try { [void][GesherPermissionRepair]::RepairOwnerRootAtAnchor([IO.Path]::GetTempPath(), $sid, 'S-1-5-18') } catch { $refused = $true }
        Assert-Repair $refused "An owner-root repair accepted the SID $sid"
        $refused = $false
        # So is the profile roots' directory.
        try { [void][GesherPermissionRepair]::RepairPrivateRootAtAnchor([IO.Path]::GetTempPath(), $sid, 'S-1-5-18') } catch { $refused = $true }
        Assert-Repair $refused "A profile-root repair accepted the SID $sid"
        $refused = $false
        # And the one above the logs folders.
        try { [void][GesherPermissionRepair]::RepairLogsAtAnchor([IO.Path]::GetTempPath(), $sid, 'S-1-5-18') } catch { $refused = $true }
        Assert-Repair $refused "A logs repair accepted the SID $sid"
        $refused = $false
        # The installation-state owner directory is named by the SID too.
        try { [void][GesherPermissionRepair]::RepairInstallationStateAtAnchor([IO.Path]::GetTempPath(), $sid, 1) } catch { $refused = $true }
        Assert-Repair $refused "An installation-state repair accepted the SID $sid"
    }
    foreach ($level in -1, 3) {
        $refused = $false
        try { [void][GesherPermissionRepair]::RepairInstallationStateAtAnchor([IO.Path]::GetTempPath(), 'S-1-5-21-1-2-3-1001', $level) }
        catch { $refused = $_.Exception.InnerException -is [ArgumentOutOfRangeException] }
        Assert-Repair $refused "An installation-state repair accepted level $level"
    }
}

# --- The Control Center side, in the panel's chosen language (no host lookup).
$savedLanguage = $env:GESHER_PANEL_UI_LANGUAGE
$env:GESHER_PANEL_UI_LANGUAGE = 'en'
try { . (Join-Path $package 'gesher-ui.ps1') }
finally { $env:GESHER_PANEL_UI_LANGUAGE = $savedLanguage }
. (Join-Path $package 'gesher-panel-repair.ps1')
$sid = 'S-1-5-21-1004336348-1177238915-682003330-1001'
foreach ($valid in $sid, 'S-1-12-1-3355550393-1111111111-2222222222-3333333333') {
    Assert-Repair (Test-PanelDesktopSid $valid) "A desktop user SID was rejected: $valid"
}
foreach ($invalid in @($null, '', 'S-1-5-18', 'S-1-5-32-544', 's-1-5-21-1-2-3-4', 'S-1-5-21-1-2-3', 'S-1-5-21-1-2-3-4-5',
        "S-1-5-21-1-2-3-4`n", 'S-1-5-21-1-2-3-4 -Target DesktopOwnerRoot', 'S-1-5-21-1-2-3-4" -X "', 'S-1-5-21-a-2-3-4')) {
    Assert-Repair (-not (Test-PanelDesktopSid $invalid)) "An invalid SID was accepted: $invalid"
}
$helperPath = if ($onWindows) { "C:\Users\O'Brien Test\AppData\Local\Programs\Gesher " + [char]0x05e9 + '\gesher-repair-protected-permissions.ps1' }
    else { "/tmp/O'Brien Test/Gesher " + [char]0x05e9 + '/gesher-repair-protected-permissions.ps1' }
$arguments = Get-PanelPermissionRepairArguments $helperPath $sid
Assert-Repair ($arguments -ceq ('-NoProfile -NonInteractive -ExecutionPolicy Bypass -File "' + $helperPath + '" -DesktopSid ' + $sid + ' -FromStartupRecord')) "Unexpected helper command line: $arguments"
foreach ($case in @(
        @{ Script = $helperPath; Sid = 'S-1-5-21-1-2-3-4 -Target DesktopOwnerRoot' },
        @{ Script = $helperPath; Sid = 'S-1-5-32-544' },
        @{ Script = 'gesher-repair-protected-permissions.ps1'; Sid = $sid },
        @{ Script = ($helperPath + '" -Command "x'); Sid = $sid },
        @{ Script = ''; Sid = $sid })) {
    $refused = $false
    try { [void](Get-PanelPermissionRepairArguments $case.Script $case.Sid) } catch { $refused = $true }
    Assert-Repair $refused "A command line was built for script '$($case.Script)' and SID '$($case.Sid)'"
}
# The administrator prompt is owned by the Control Center window when its handle
# is known (ShellExecuteEx receives the hwnd only with ErrorDialog set), and
# still opens, unowned, without one.
$owned = New-PanelPermissionRepairStartInfo $helperPath $sid 4242
Assert-Repair ($owned.ErrorDialog -and $owned.ErrorDialogParentHandle -eq [IntPtr]4242 -and $owned.UseShellExecute -and $owned.Verb -ceq 'runas' -and
    $owned.Arguments -ceq $arguments) 'The administrator prompt is not owned by the Control Center window'
$unowned = New-PanelPermissionRepairStartInfo $helperPath $sid 0
Assert-Repair (-not $unowned.ErrorDialog -and $unowned.ErrorDialogParentHandle -eq [IntPtr]::Zero -and $unowned.UseShellExecute -and $unowned.Verb -ceq 'runas' -and
    $unowned.Arguments -ceq $arguments) 'Without a window handle the elevated start changed'
Assert-Repair (-not (New-PanelPermissionRepairStartInfo $helperPath $sid).ErrorDialog) 'A missing window handle was used'
# No window (or no WPF): the handle is 0, never an error.
Assert-Repair ((Get-PanelWindowHandle) -eq 0) 'A missing Control Center window produced a handle'
# Invoke-PanelPermissionRepair starts exactly what the builder returns, with the handle it was given.
$invokeSource = (Get-Command Invoke-PanelPermissionRepair).Definition
Assert-Repair ($invokeSource.Contains('$start = New-PanelPermissionRepairStartInfo $script $Sid $WindowHandle') -and
    $invokeSource.Contains('[Diagnostics.Process]::Start($start)')) 'The elevated start no longer uses the window handle it was given'
# No helper installed: nothing is started and the result is an unfinished repair.
$missing = Join-Path ([IO.Path]::GetTempPath()) ('gesher-no-repair-' + [guid]::NewGuid().ToString('N'))
Assert-Repair ((Invoke-PanelPermissionRepair $missing $sid) -eq 2) 'A missing helper did not report an unfinished repair'
Assert-Repair ((Invoke-PanelPermissionRepair $missing $sid 4242) -eq 2) 'A missing helper with a window handle did not report an unfinished repair'

foreach ($language in 'en', 'he') {
    $script:GesherUiLanguage = $language
    foreach ($code in 0, 10, 11, 12, 13, 1223) {
        $text = Get-PanelPermissionRepairMessage $code
        Assert-Repair ($text -ceq (Get-GesherText $script:PanelPermissionRepairTexts[$code])) "Exit code $code lost its text ($language)"
    }
    foreach ($code in 1, 2, 5, 87) {
        Assert-Repair ((Get-PanelPermissionRepairMessage $code) -ceq (Get-GesherText 'cp_permission_repair_failed' @($code))) "Exit code $code was not reported as unfinished ($language)"
    }
    $distinct = @(0, 10, 11, 12, 13, 1223, 1 | ForEach-Object { Get-PanelPermissionRepairMessage $_ } | Select-Object -Unique)
    Assert-Repair ($distinct.Count -eq 7) "Two outcomes share one text ($language)"
}
$script:GesherUiLanguage = 'en'

# The dialogs, with the panel's own dialogs and action starter replaced.
function Show-ModernConfirmDialog {
    param([Parameter(Mandatory)][string] $Title, [Parameter(Mandatory)][string] $Message, [string] $Detail = $null,
        [string] $ConfirmText = '', [string] $CancelText = '', [switch] $IsDanger, [switch] $IsWarning, $IconImage = $null,
        [string] $SubTitle = $null, [switch] $CancelIsDefault, [string] $SpecialAccessPackage = $null, [switch] $CloseOnly,
        [string] $AlternativeText = $null, $OwnerWindow = $null)
    $script:Shown.Add([PSCustomObject]@{ Kind = 'confirm'; Title = $Title; Message = $Message; Detail = $Detail; Confirm = $ConfirmText; Cancel = $CancelText })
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
}
Reset-Dialogs $true
Assert-Repair (Show-PanelPermissionRepairResult 0) 'A repaired folder did not start the device after the user agreed'
Assert-Repair ($script:Shown.Count -eq 1 -and $script:Shown[0].Kind -eq 'confirm' -and $script:Shown[0].Message -ceq (Get-GesherText 'cp_permission_repair_done') -and
    $script:Shown[0].Confirm -ceq (Get-GesherText 'cp_btn_start')) 'The repair result did not offer to start the device'
Assert-Repair ($script:Actions.Count -eq 1 -and $script:Actions[0].Operation -ceq 'Device' -and $script:Actions[0].Request.Command -ceq 'start') 'Starting again did not start the device'
Reset-Dialogs $false
Assert-Repair (-not (Show-PanelPermissionRepairResult 0)) 'Declining the start reported an action'
Assert-Repair ($script:Actions.Count -eq 0) 'The device started without the user''s answer'
foreach ($case in @(@{ Code = 1223; Error = $false }, @{ Code = 10; Error = $true }, @{ Code = 11; Error = $true },
        @{ Code = 12; Error = $true }, @{ Code = 13; Error = $true }, @{ Code = 1; Error = $true })) {
    Reset-Dialogs $true
    [void](Show-PanelPermissionRepairResult $case.Code)
    Assert-Repair ($script:Actions.Count -eq 0 -and $script:Shown.Count -eq 1 -and $script:Shown[0].Kind -eq 'message' -and
        $script:Shown[0].IsError -eq $case.Error -and $script:Shown[0].Message -ceq (Get-PanelPermissionRepairMessage $case.Code)) "Exit code $($case.Code) was not reported as is"
}
# The confirmation precedes elevation; the SID is the panel user's, read unelevated.
$script:FixtureSid = $sid
function Get-PanelDesktopSid { return $script:FixtureSid }
$script:FixtureHandle = [int64]0x1234567
function Get-PanelWindowHandle { return $script:FixtureHandle }
Reset-Dialogs $false
Assert-Repair (-not (Start-PanelPermissionRepair)) 'A declined confirmation reported an action'
Assert-Repair ($script:Actions.Count -eq 0 -and $script:Shown.Count -eq 1 -and $script:Shown[0].Message -ceq (Get-GesherText 'cp_permission_repair_confirm') -and
    $script:Shown[0].Detail -ceq (Get-GesherText 'cp_permission_repair_confirm_detail')) 'The repair ran without its explanation'
Reset-Dialogs $true
Assert-Repair (Start-PanelPermissionRepair) 'A confirmed repair did not start'
Assert-Repair ($script:Actions.Count -eq 1 -and $script:Actions[0].Operation -ceq 'PermissionRepair' -and $script:Actions[0].Request.DesktopSid -ceq $sid -and
    $script:Actions[0].Request.WindowHandle -is [int64] -and $script:Actions[0].Request.WindowHandle -eq $script:FixtureHandle -and
    $script:Actions[0].Request.Count -eq 2 -and $script:Actions[0].Message -ceq (Get-GesherText 'cp_permission_repair_running')) 'The repair did not receive exactly the desktop SID and the Control Center window handle'
# The worker receives the request as JSON in another process: the handle survives as a number.
$sent = ($script:Actions[0].Request | ConvertTo-Json | ConvertFrom-Json)
Assert-Repair ([int64]$sent.WindowHandle -eq $script:FixtureHandle -and [int64]([PSCustomObject]@{ DesktopSid = $sid }).WindowHandle -eq 0) 'The window handle did not survive the worker request'
$script:FixtureHandle = [int64]0
Reset-Dialogs $true
Assert-Repair ((Start-PanelPermissionRepair) -and $script:Actions[0].Request.WindowHandle -eq 0) 'A repair without a window handle did not start'
function Get-PanelDesktopSid { throw 'not a desktop user' }
Reset-Dialogs $true
Assert-Repair (-not (Start-PanelPermissionRepair)) 'A repair started without a desktop user SID'
Assert-Repair ($script:Actions.Count -eq 0 -and $script:Shown.Count -eq 1 -and $script:Shown[0].Message -ceq (Get-GesherText 'cp_permission_repair_unavailable')) 'A missing desktop SID was not explained'
. (Join-Path $package 'gesher-panel-repair.ps1')

if ($onWindows) {
    # The real reader: this process's own account.
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    try { $current = $identity.User.Value } finally { $identity.Dispose() }
    if (Test-PanelDesktopSid $current) { Assert-Repair ((Get-PanelDesktopSid) -ceq $current) 'The desktop SID is not this process user''s' }
    # Windows splits the command line into exactly the helper's parameters.
    $fixture = Join-Path ([IO.Path]::GetTempPath()) ("gesher repair O'Brien " + [char]0x05e9 + ' ' + [guid]::NewGuid().ToString('N'))
    [void][IO.Directory]::CreateDirectory($fixture)
    try {
        $script = Join-Path $fixture 'gesher-repair-protected-permissions.ps1'
        $received = Join-Path $fixture 'received.json'
        [IO.File]::WriteAllText($script, @'
param([string] $DesktopSid, [string] $Target = 'unset', [switch] $FromStartupRecord)
[IO.File]::WriteAllText((Join-Path $PSScriptRoot 'received.json'), (@{ Sid = $DesktopSid; Target = $Target; FromRecord = [bool]$FromStartupRecord; Extra = @($args).Count } | ConvertTo-Json))
exit 11
'@, [Text.UTF8Encoding]::new($true))
        $start = [Diagnostics.ProcessStartInfo]::new((Join-Path ([Environment]::GetFolderPath('System')) 'WindowsPowerShell\v1.0\powershell.exe'))
        $start.Arguments = Get-PanelPermissionRepairArguments $script $sid
        $start.UseShellExecute = $false
        $start.CreateNoWindow = $true
        $process = [Diagnostics.Process]::Start($start)
        try { $process.WaitForExit(); $code = $process.ExitCode } finally { $process.Dispose() }
        $seen = [IO.File]::ReadAllText($received) | ConvertFrom-Json
        Assert-Repair ($code -eq 11 -and $seen.Sid -ceq $sid -and $seen.Target -ceq 'unset' -and $seen.FromRecord -and $seen.Extra -eq 0) 'The helper did not receive exactly the SID and -FromStartupRecord, or its exit code was lost'
    } finally { Remove-Item -LiteralPath $fixture -Recurse -Force -ErrorAction SilentlyContinue }
}

# The worker offers the repair only for a refused start, and runs the helper in its own operation.
$actions = [IO.File]::ReadAllText((Join-Path $package 'gesher-panel-actions.ps1'))
Assert-Repair ($actions.Contains('if ($LASTEXITCODE -eq 5 -and $arguments.Count -eq 1 -and $arguments[0] -eq ''start'') {')) 'The repair offer is no longer limited to a start refused access'
Assert-Repair ($actions.Contains('$outcome.RepairResult = Invoke-PanelPermissionRepair $here ([string]$request.DesktopSid) ([int64]$request.WindowHandle)')) 'The repair operation no longer runs the installed helper with the Control Center window handle'
Write-Output "Control Center permission repair: $($script:Checks) checks passed."
