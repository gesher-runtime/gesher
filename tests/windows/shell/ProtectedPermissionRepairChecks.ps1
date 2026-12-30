# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../../../tools/package/gesher-repair-protected-permissions.ps1')
Initialize-GesherPermissionRepair
Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Reflection;
using System.Security.AccessControl;
using System.Text;
using Microsoft.Win32.SafeHandles;
public static class PermissionRepairFixture {
    // Typed CLR entry points let PowerShell unwrap pipeline PSObjects before
    // MethodInfo.Invoke sees its object[] arguments. Reflection's default binder
    // does not perform PowerShell's normal parameter conversions itself.
    public static SafeFileHandle Pin(Type repairType, string path, bool writable) {
        return (SafeFileHandle)repairType.GetMethod("Pin", BindingFlags.NonPublic | BindingFlags.Static)
            .Invoke(null, new object[]{path, writable});
    }
    public static RawSecurityDescriptor Read(Type repairType, SafeFileHandle root) {
        return (RawSecurityDescriptor)repairType.GetMethod("Read", BindingFlags.NonPublic | BindingFlags.Static)
            .Invoke(null, new object[]{root});
    }
    public static IDisposable Backup(Type repairType, SafeFileHandle root, string path, string desktop, RawSecurityDescriptor original) {
        return (IDisposable)repairType.GetMethod("Backup", BindingFlags.NonPublic | BindingFlags.Static)
            .Invoke(null, new object[]{root, path, desktop, original});
    }
    // The helper's check after the last change, for one held directory
    // (none of its entries is a chain directory): with repairFiles, of an
    // installation-state directory, and without it, of a desktop profile root.
    public static string[] Unrepaired(Type repairType, SafeFileHandle root, string path, string desktop, int limit, bool repairFiles) {
        var found = (List<string>)repairType.GetMethod("Unrepaired", BindingFlags.NonPublic | BindingFlags.Static)
            .Invoke(null, new object[]{root, path, new Dictionary<string, bool>(), desktop, limit, repairFiles});
        return found.ToArray();
    }
    // The same check for one held logs folder (issue #868).
    public static string[] UnrepairedLogs(Type repairType, SafeFileHandle root, string path, string desktop, string runtime, int limit) {
        var found = (List<string>)repairType.GetMethod("UnrepairedLogs", BindingFlags.NonPublic | BindingFlags.Static)
            .Invoke(null, new object[]{root, path, desktop, runtime, limit});
        return found.ToArray();
    }
    // The extended-length form of a full drive path, as the helper opens it,
    // so a fixture path longer than MAX_PATH opens on a host process that is
    // not long-path aware (Windows PowerShell 5.1).
    static string Win32Path(string path) {
        return path.Length >= 3 && path[1] == ':' && path[2] == '\\' ? @"\\?\" + path : path;
    }
    public sealed class SecuritySnapshot {
        public string Bytes;
        public string Sddl;
        public string DaclBytes;
        public string Flags;
    }
    [DllImport("kernel32.dll", EntryPoint="CreateFileW", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern SafeFileHandle OpenSecurityHandle(string path, uint access, uint share, IntPtr security,
        uint creation, uint flags, IntPtr template);
    [DllImport("ntdll.dll")] static extern int NtQuerySecurityObject(SafeFileHandle file, uint information,
        [Out] byte[] descriptor, uint length, out uint required);
    [DllImport("ntdll.dll")] static extern uint RtlNtStatusToDosError(int status);
    public static SafeFileHandle Observe(string path) {
        SafeFileHandle file = OpenSecurityHandle(Win32Path(path), 0x20000, 7, IntPtr.Zero, 3, 0x02200000, IntPtr.Zero);
        if (file.IsInvalid) { int error = Marshal.GetLastWin32Error(); file.Dispose(); throw new Win32Exception(error, "Open fixture security observer"); }
        return file;
    }
    public static SecuritySnapshot Snapshot(SafeFileHandle file) {
        uint required;
        int status = NtQuerySecurityObject(file, 7, null, 0, out required);
        if ((status != unchecked((int)0xc0000023) && status != unchecked((int)0x80000005)) || required < 20 || required > 65536)
            throw new InvalidOperationException("Unexpected native security sizing result: " + status + "/" + required);
        byte[] bytes = new byte[required];
        status = NtQuerySecurityObject(file, 7, bytes, (uint)bytes.Length, out required);
        if (status < 0) throw new Win32Exception((int)RtlNtStatusToDosError(status), "Query fixture raw security");
        if (required > bytes.Length || required < 20) throw new InvalidOperationException("Invalid native descriptor length");
        Array.Resize(ref bytes, (int)required);
        RawSecurityDescriptor descriptor = new RawSecurityDescriptor(bytes, 0);
        byte[] dacl = new byte[descriptor.DiscretionaryAcl.BinaryLength];
        descriptor.DiscretionaryAcl.GetBinaryForm(dacl, 0);
        return new SecuritySnapshot {
            Bytes = Convert.ToBase64String(bytes), DaclBytes = Convert.ToBase64String(dacl),
            Sddl = descriptor.GetSddlForm(AccessControlSections.Owner | AccessControlSections.Group | AccessControlSections.Access),
            Flags = descriptor.ControlFlags.ToString()
        };
    }
    [StructLayout(LayoutKind.Sequential, Pack=4)] struct Privilege { public uint Count; public long Luid; public uint Attributes; }
    [StructLayout(LayoutKind.Sequential)] struct Security { public int Length; public IntPtr Descriptor; public int Inherit; }
    [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr handle);
    [DllImport("kernel32.dll")] static extern IntPtr LocalFree(IntPtr value);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool OpenProcessToken(IntPtr process, uint access, out IntPtr token);
    [DllImport("advapi32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool LookupPrivilegeValue(string system, string name, out long luid);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool AdjustTokenPrivileges(IntPtr token, bool disable, ref Privilege state, uint length, out Privilege previous, out uint returned);
    [DllImport("advapi32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool ConvertStringSecurityDescriptorToSecurityDescriptor(string text, uint revision, out IntPtr descriptor, out uint length);
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool CreateDirectory(string path, ref Security security);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool DeviceIoControl(SafeFileHandle file, uint control, byte[] input, uint inputBytes,
        IntPtr output, uint outputBytes, out uint returned, IntPtr overlapped);
    public static void SetJunction(SafeFileHandle directory, string target) {
        string substitute = @"\??\" + target;
        byte[] substituteBytes = Encoding.Unicode.GetBytes(substitute), printBytes = Encoding.Unicode.GetBytes(target);
        byte[] buffer = new byte[16 + substituteBytes.Length + 2 + printBytes.Length + 2];
        Buffer.BlockCopy(BitConverter.GetBytes(0xa0000003u), 0, buffer, 0, 4);
        Buffer.BlockCopy(BitConverter.GetBytes(checked((ushort)(buffer.Length-8))), 0, buffer, 4, 2);
        Buffer.BlockCopy(BitConverter.GetBytes(checked((ushort)substituteBytes.Length)), 0, buffer, 10, 2);
        Buffer.BlockCopy(BitConverter.GetBytes(checked((ushort)(substituteBytes.Length+2))), 0, buffer, 12, 2);
        Buffer.BlockCopy(BitConverter.GetBytes(checked((ushort)printBytes.Length)), 0, buffer, 14, 2);
        Buffer.BlockCopy(substituteBytes, 0, buffer, 16, substituteBytes.Length);
        Buffer.BlockCopy(printBytes, 0, buffer, 18+substituteBytes.Length, printBytes.Length);
        uint returned;
        if (!DeviceIoControl(directory, 0x900a4, buffer, (uint)buffer.Length, IntPtr.Zero, 0, out returned, IntPtr.Zero))
            throw new Win32Exception(Marshal.GetLastWin32Error(), "Convert pinned fixture root into mountpoint");
    }
    public static void RemoveJunction(SafeFileHandle directory) {
        byte[] buffer = new byte[8];
        Buffer.BlockCopy(BitConverter.GetBytes(0xa0000003u), 0, buffer, 0, 4);
        uint returned;
        if (!DeviceIoControl(directory, 0x900ac, buffer, (uint)buffer.Length, IntPtr.Zero, 0, out returned, IntPtr.Zero))
            throw new Win32Exception(Marshal.GetLastWin32Error(), "Remove fixture mountpoint through held root");
    }
    // Runs action with SeRestorePrivilege enabled: a fixture may then set any
    // owner (SYSTEM, Administrators or the desktop user) and any DACL.
    static void WithRestore(Action action) {
        if (Marshal.SizeOf(typeof(Privilege)) != 16 || Marshal.OffsetOf(typeof(Privilege), "Luid").ToInt32() != 4)
            throw new InvalidOperationException("TOKEN_PRIVILEGES fixture layout differs from Windows ABI");
        IntPtr token; if (!OpenProcessToken(GetCurrentProcess(), 0x28, out token)) throw new Win32Exception();
        Privilege previous = new Privilege(); bool changed = false;
        try {
            long luid; if (!LookupPrivilegeValue(null, "SeRestorePrivilege", out luid)) throw new Win32Exception();
            var requested = new Privilege { Count=1, Luid=luid, Attributes=2 }; uint returned;
            if (!AdjustTokenPrivileges(token, false, ref requested, (uint)Marshal.SizeOf(typeof(Privilege)), out previous, out returned) || Marshal.GetLastWin32Error() != 0) throw new Win32Exception();
            changed = true;
            action();
        } finally {
            if (changed) { Privilege ignored; uint size; AdjustTokenPrivileges(token, false, ref previous, 0, out ignored, out size); }
            CloseHandle(token);
        }
    }
    public static void Directory(string path, string sddl) {
        WithRestore(delegate {
            IntPtr descriptor; uint length;
            if (!ConvertStringSecurityDescriptorToSecurityDescriptor(sddl, 1, out descriptor, out length)) throw new Win32Exception();
            try {
                var security = new Security { Length=Marshal.SizeOf(typeof(Security)), Descriptor=descriptor };
                if (!CreateDirectory(Win32Path(path), ref security)) throw new Win32Exception();
            } finally { LocalFree(descriptor); }
        });
    }
    [DllImport("kernel32.dll", EntryPoint="CreateFileW", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern SafeFileHandle CreateSecuredFile(string path, uint access, uint share, ref Security security,
        uint creation, uint flags, IntPtr template);
    // Creates count new empty files named 000, 001, ... (hexadecimal) in
    // directory, each with exactly this owner and DACL, whatever the
    // administrator's default owner.
    public static void Files(string directory, int count, string sddl) {
        WithRestore(delegate {
            IntPtr descriptor; uint length;
            if (!ConvertStringSecurityDescriptorToSecurityDescriptor(sddl, 1, out descriptor, out length)) throw new Win32Exception();
            try {
                var security = new Security { Length=Marshal.SizeOf(typeof(Security)), Descriptor=descriptor };
                for (int i=0; i<count; i++) {
                    // GENERIC_WRITE, CREATE_NEW, FILE_ATTRIBUTE_NORMAL.
                    using (SafeFileHandle file = CreateSecuredFile(Win32Path(directory + "\\" + i.ToString("x3")), 0x40000000, 0, ref security, 1, 0x80, IntPtr.Zero)) {
                        if (file.IsInvalid) throw new Win32Exception(Marshal.GetLastWin32Error(), "Create fixture file");
                    }
                }
            } finally { LocalFree(descriptor); }
        });
    }
    [DllImport("ntdll.dll")] static extern int NtSetSecurityObject(SafeFileHandle file, uint information, IntPtr descriptor);
    // Writes exactly this owner and DACL (inherited-entry flags included) on an
    // existing file or directory, with no inheritance computed: the state
    // File Explorer's Continue leaves on the files it propagates its grant to.
    public static void Secure(string path, string sddl) {
        WithRestore(delegate {
            IntPtr descriptor; uint length;
            if (!ConvertStringSecurityDescriptorToSecurityDescriptor(sddl, 1, out descriptor, out length)) throw new Win32Exception();
            try {
                // READ_CONTROL | WRITE_DAC | WRITE_OWNER; backup semantics, no reparse.
                SafeFileHandle file = OpenSecurityHandle(Win32Path(path), 0xe0000, 7, IntPtr.Zero, 3, 0x02200000, IntPtr.Zero);
                if (file.IsInvalid) { int error = Marshal.GetLastWin32Error(); file.Dispose(); throw new Win32Exception(error, "Open fixture to secure"); }
                using (file) {
                    int status = NtSetSecurityObject(file, 5, descriptor); // OWNER | DACL
                    if (status < 0) throw new Win32Exception((int)RtlNtStatusToDosError(status), "Secure fixture");
                }
            } finally { LocalFree(descriptor); }
        });
    }
    // Creates a new file (default security) holding content, reads a file and
    // deletes one, through the extended-length form of its path, so a path
    // longer than MAX_PATH works in Windows PowerShell 5.1 too.
    public static void Write(string path, byte[] content) {
        // GENERIC_WRITE, no sharing, CREATE_NEW, FILE_ATTRIBUTE_NORMAL.
        SafeFileHandle file = OpenSecurityHandle(Win32Path(path), 0x40000000, 0, IntPtr.Zero, 1, 0x80, IntPtr.Zero);
        if (file.IsInvalid) { int error = Marshal.GetLastWin32Error(); file.Dispose(); throw new Win32Exception(error, "Create fixture file"); }
        using (var stream = new System.IO.FileStream(file, System.IO.FileAccess.Write)) stream.Write(content, 0, content.Length);
    }
    public static byte[] ReadBytes(string path) {
        // GENERIC_READ, share all, OPEN_EXISTING.
        SafeFileHandle file = OpenSecurityHandle(Win32Path(path), 0x80000000, 7, IntPtr.Zero, 3, 0x80, IntPtr.Zero);
        if (file.IsInvalid) { int error = Marshal.GetLastWin32Error(); file.Dispose(); throw new Win32Exception(error, "Open fixture file"); }
        using (var stream = new System.IO.FileStream(file, System.IO.FileAccess.Read))
        using (var copy = new System.IO.MemoryStream()) { stream.CopyTo(copy); return copy.ToArray(); }
    }
    [DllImport("kernel32.dll", EntryPoint="DeleteFileW", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern bool DeleteFileNative(string path);
    // A file that is already gone is not an error.
    public static void Delete(string path) {
        if (DeleteFileNative(Win32Path(path))) return;
        int error = Marshal.GetLastWin32Error();
        if (error != 2 && error != 3) throw new Win32Exception(error, "Delete fixture file");
    }
}
'@
function Assert-Repair([bool] $Condition, [string] $Message) { if (-not $Condition) { throw $Message } }
function Assert-RawUnchanged($Before, $After, [string] $Stage) {
    Write-Output ("{0}: native SDDL before: {1}; after: {2}; flags before/after: {3}/{4}" -f $Stage, $Before.Sddl, $After.Sddl, $Before.Flags, $After.Flags)
    Assert-Repair ($Before.DaclBytes -ceq $After.DaclBytes) "$Stage changed raw DACL bytes. Before: $($Before.Sddl) After: $($After.Sddl)"
    Assert-Repair ($Before.Bytes -ceq $After.Bytes) "$Stage changed raw owner/group/control/descriptor bytes. Before: $($Before.Sddl) After: $($After.Sddl)"
}
$desktop = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
# SDDL text that Windows writes names some SIDs by an alias: the built-in
# Administrator account (RID 500, the hosted runners' account) is LA, for
# example. So a SID is never searched for in SDDL text: descriptors are
# parsed and their entries compared by SecurityIdentifier.
function ConvertTo-Descriptor($Security) {
    if ($Security -is [Security.AccessControl.RawSecurityDescriptor]) { return $Security }
    return New-Object Security.AccessControl.RawSecurityDescriptor ([string] $Security)
}
function Get-DesktopEntries($Security) {
    $acl = (ConvertTo-Descriptor $Security).DiscretionaryAcl
    if ($null -eq $acl) { return @() }
    return @($acl | Where-Object { $_ -is [Security.AccessControl.KnownAce] -and $_.SecurityIdentifier.Value -eq $desktop })
}
# Exactly one entry for the desktop user: the inherited copy of the Explorer
# grant (full control) that a file directly in a granted directory carries.
function Test-InheritedGrant($Security) {
    $entries = @(Get-DesktopEntries $Security)
    return ($entries.Count -eq 1 -and $entries[0] -is [Security.AccessControl.CommonAce] -and
        $entries[0].AceQualifier -eq [Security.AccessControl.AceQualifier]::AccessAllowed -and
        $entries[0].AceFlags -eq [Security.AccessControl.AceFlags]::Inherited -and $entries[0].AccessMask -eq 0x1f01ff)
}
# The previous owner and DACL a backup holds, as the helper wrote them.
function Get-BackupSddl([string] $Path) {
    $match = [regex]::Match([IO.File]::ReadAllText($Path), 'Original owner/DACL SDDL: ([^\r\n]+)')
    if (-not $match.Success) { throw "No previous owner and DACL in the backup $Path" }
    return $match.Groups[1].Value
}
# The descriptor a fixture snapshot read, from its exact bytes.
function Get-SnapshotDescriptor($Snapshot) {
    return New-Object Security.AccessControl.RawSecurityDescriptor -ArgumentList ([Convert]::FromBase64String($Snapshot.Bytes)), 0
}
# The native descriptor of a path, read as the helper reads it. Get-Acl's Sddl
# is not: it passes through CommonSecurityDescriptor, whose CommonAcl sorts a
# canonical DACL's explicit entries by SecurityIdentifier (authority, then
# subauthority count), so SY, BA, runtime (S-1-5-80, six subauthorities),
# package (S-1-15-2) and desktop user (S-1-5-21, five) come back as SY, BA,
# desktop user, runtime, package. The helper records the entries in their
# native order.
function Get-NativeSecurity([string] $Path) {
    $observer = [PermissionRepairFixture]::Observe($Path)
    try { return [PermissionRepairFixture]::Snapshot($observer) } finally { $observer.Dispose() }
}
# A directory backup: in $Root itself, and recording the owner, DACL and DACL
# bytes that $Before (Get-NativeSecurity $Root before the repair) read. Each
# condition fails on its own, with both values.
function Assert-RootBackup([string] $Backup, [string] $Root, $Before, [string] $What) {
    $parent = Split-Path -Parent $Backup
    Assert-Repair ($parent -ceq $Root) "The $What backup $Backup is in $parent, not in $Root"
    $text = [IO.File]::ReadAllText($Backup)
    $expected = (Get-SnapshotDescriptor $Before).GetSddlForm(
        [Security.AccessControl.AccessControlSections]::Owner -bor [Security.AccessControl.AccessControlSections]::Access)
    $recorded = Get-BackupSddl $Backup
    Assert-Repair ($recorded -ceq $expected) "The $What backup $Backup records owner/DACL $recorded; the native descriptor before the repair was $expected"
    $dacl = [regex]::Match($text, 'Original DACL base64: ([^\r\n]+)')
    Assert-Repair ($dacl.Success -and $dacl.Groups[1].Value -ceq $Before.DaclBytes) "The $What backup $Backup records DACL bytes $($dacl.Groups[1].Value); the native DACL before the repair was $($Before.DaclBytes)"
}
$runtime = 'S-1-5-80-3431330174-1621160175-1968007349-1032732374-2992540973'
$package = 'S-1-15-2-1244526261-198042309-1900378226-2254857800-999549565-4158126535-3692790379'
$basic = '(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)'
$explorer = "(A;OICI;FA;;;$desktop)"
$runtimeAce = "(A;;0x1000a0;;;$runtime)(A;;0x1000a0;;;$package)"
$fixture = Join-Path $env:TEMP ('gesher-permission-repair-' + [guid]::NewGuid().ToString('N'))
[void][IO.Directory]::CreateDirectory($fixture)
# The helper canonicalizes its anchor with Path.GetFullPath, which expands 8.3
# short names (hosted runners set TEMP to C:\Users\RUNNER~1\...). Spell the
# fixture the same way so the paths the helper returns compare exactly.
$fixture = [IO.Path]::GetFullPath($fixture)
# The installation-state fixtures need short paths: a profile directory there
# is <anchor>\Gesher Raw USB Broker\installation-state\<SID>\desktop-<64 hex>,
# and Get-Acl, Get-ChildItem and .NET Framework's file methods on Windows
# PowerShell 5.1, which is not long-path aware, refuse a path from MAX_PATH
# (260) on. Below the hosted runners' TEMP (C:\Users\runneradmin\AppData\
# Local\Temp) a backup or journal in a profile directory would pass it, so
# they sit in a short directory at the root of the same drive (hard links
# need the same volume), with three-character anchors.
$stateBase = Join-Path ([IO.Path]::GetPathRoot($fixture)) ('gs' + [guid]::NewGuid().ToString('N').Substring(0, 8))
function New-RepairRoot([string] $Name, [string] $Sddl) {
    $anchor = Join-Path $fixture $Name
    [void][IO.Directory]::CreateDirectory($anchor)
    [PermissionRepairFixture]::Directory((Join-Path $anchor 'Gesher Protected Android'), $Sddl)
    return $anchor
}
function Assert-Refused([string] $Anchor, [string] $Sid = $desktop) {
    $root = Join-Path $Anchor 'Gesher Protected Android'
    $before = (Get-Acl -LiteralPath $root).Sddl
    $filesBefore = @(Get-ChildItem -LiteralPath $root -Force).Count
    $failed = $false
    try { [void][GesherPermissionRepair]::RepairAtAnchor($Anchor, $Sid, $runtime) } catch { $failed = $true }
    Assert-Repair $failed 'Unsafe fixture was not refused'
    Assert-Repair ((Get-Acl -LiteralPath $root).Sddl -ceq $before) 'Refused repair changed root security'
    Assert-Repair (@(Get-ChildItem -LiteralPath $root -Force).Count -eq $filesBefore) 'Refused repair created files'
}
$childObserver = $null
$fileObserver = $null
$rootObserver = $null
$script:LongFile = $null
try {
    $anchor = New-RepairRoot success "O:SYG:SYD:PAI$basic$explorer$runtimeAce"
    $root = Join-Path $anchor 'Gesher Protected Android'
    $child = Join-Path $root 'unprotected-child'
    [void][IO.Directory]::CreateDirectory($child)
    $document = Join-Path $child 'user-data.bin'
    [IO.File]::WriteAllBytes($document, [byte[]](0..255))
    # Query the same held objects through ntdll before any named/.NET getter.
    $childObserver = [PermissionRepairFixture]::Observe($child)
    $fileObserver = [PermissionRepairFixture]::Observe($document)
    $rootObserver = [PermissionRepairFixture]::Observe($root)
    $childRawBefore = [PermissionRepairFixture]::Snapshot($childObserver)
    $fileRawBefore = [PermissionRepairFixture]::Snapshot($fileObserver)
    $rootRawBefore = [PermissionRepairFixture]::Snapshot($rootObserver)
    $childBefore = (Get-Acl -LiteralPath $child).Sddl
    $fileBefore = (Get-Acl -LiteralPath $document).Sddl
    $rootBefore = (Get-Acl -LiteralPath $root).Sddl
    Assert-RawUnchanged $childRawBefore ([PermissionRepairFixture]::Snapshot($childObserver)) 'Initial directory Get-Acl'
    Assert-RawUnchanged $fileRawBefore ([PermissionRepairFixture]::Snapshot($fileObserver)) 'Initial file Get-Acl'
    $beforeDescriptor = [Security.AccessControl.RawSecurityDescriptor]::new($rootBefore)
    $beforeOwnerDacl = $beforeDescriptor.GetSddlForm([Security.AccessControl.AccessControlSections]::Owner -bor [Security.AccessControl.AccessControlSections]::Access)
    # Exercise backup creation independently before the DACL mutation so an
    # inheritance regression identifies which production operation changed it.
    $backupRoot = [PermissionRepairFixture]::Pin([GesherPermissionRepair], $root, $true)
    $probeBackup = $null
    try {
        $probeOriginal = [PermissionRepairFixture]::Read([GesherPermissionRepair], $backupRoot)
        $probeBackup = [PermissionRepairFixture]::Backup([GesherPermissionRepair], $backupRoot, $root, $desktop, $probeOriginal)
        Assert-RawUnchanged $childRawBefore ([PermissionRepairFixture]::Snapshot($childObserver)) 'Backup directory before Get-Acl'
        Assert-RawUnchanged $fileRawBefore ([PermissionRepairFixture]::Snapshot($fileObserver)) 'Backup file before Get-Acl'
        $childAfterBackup = (Get-Acl -LiteralPath $child).Sddl
        $fileAfterBackup = (Get-Acl -LiteralPath $document).Sddl
        Assert-RawUnchanged $childRawBefore ([PermissionRepairFixture]::Snapshot($childObserver)) 'Backup directory after Get-Acl'
        Assert-RawUnchanged $fileRawBefore ([PermissionRepairFixture]::Snapshot($fileObserver)) 'Backup file after Get-Acl'
        Assert-Repair ($childAfterBackup -ceq $childBefore) "Backup creation changed descendant directory DACL. Before: $childBefore After: $childAfterBackup"
        Assert-Repair ($fileAfterBackup -ceq $fileBefore) "Backup creation changed descendant file DACL. Before: $fileBefore After: $fileAfterBackup"
    } finally {
        if ($null -ne $probeBackup) { ([IDisposable]$probeBackup).Dispose() }
        $backupRoot.Dispose()
    }
    $backup = [GesherPermissionRepair]::RepairAtAnchor($anchor, $desktop, $runtime)
    $childRawAfter = [PermissionRepairFixture]::Snapshot($childObserver)
    $fileRawAfter = [PermissionRepairFixture]::Snapshot($fileObserver)
    $rootRawAfter = [PermissionRepairFixture]::Snapshot($rootObserver)
    Write-Output ("Native root flags before/after: {0}/{1}; native root SDDL before: {2}; after: {3}" -f $rootRawBefore.Flags, $rootRawAfter.Flags, $rootRawBefore.Sddl, $rootRawAfter.Sddl)
    Assert-RawUnchanged $childRawBefore $childRawAfter 'Repair directory before Get-Acl'
    Assert-RawUnchanged $fileRawBefore $fileRawAfter 'Repair file before Get-Acl'
    $after = Get-Acl -LiteralPath $root
    Assert-Repair ($after.Owner -eq 'NT AUTHORITY\SYSTEM' -or $after.GetOwner([Security.Principal.SecurityIdentifier]).Value -eq 'S-1-5-18') 'SYSTEM owner changed'
    $aces = @($after.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier]))
    Assert-Repair (@($aces | Where-Object { $_.IdentityReference.Value -eq $desktop }).Count -eq 0) 'Explorer grant remains'
    Assert-Repair (@($aces | Where-Object { $_.IdentityReference.Value -eq $runtime -or $_.IdentityReference.Value -eq $package }).Count -eq 2) 'Runtime or package grant changed'
    Assert-Repair $after.AreAccessRulesProtected 'Protected DACL changed'
    $childAfter = (Get-Acl -LiteralPath $child).Sddl
    $fileAfter = (Get-Acl -LiteralPath $document).Sddl
    Assert-RawUnchanged $childRawBefore ([PermissionRepairFixture]::Snapshot($childObserver)) 'Repair directory after Get-Acl'
    Assert-RawUnchanged $fileRawBefore ([PermissionRepairFixture]::Snapshot($fileObserver)) 'Repair file after Get-Acl'
    # Only accept a named getter presentation difference after proving that the
    # actual held objects stayed byte-exact through both the repair and getter.
    Write-Output ("Directory Get-Acl presentation before: {0}; after: {1}" -f $childBefore, $childAfter)
    Write-Output ("File Get-Acl presentation before: {0}; after: {1}" -f $fileBefore, $fileAfter)
    Assert-Repair ([Convert]::ToBase64String([IO.File]::ReadAllBytes($document)) -ceq [Convert]::ToBase64String([byte[]](0..255))) 'Application content changed'
    Assert-Repair ([IO.File]::ReadAllText($backup).Contains($beforeOwnerDacl)) 'Exact previous security missing from durable backup'
    $backupAcl = Get-Acl -LiteralPath $backup
    Assert-Repair $backupAcl.AreAccessRulesProtected 'Backup permissions inherit from the damaged root'
    foreach ($ace in $backupAcl.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier])) {
        Assert-Repair ($ace.IdentityReference.Value -in @('S-1-5-18','S-1-5-32-544','S-1-3-4')) 'Backup has an untrusted grant'
    }
    $plain = New-RepairRoot 'protected-without-auto-inherited-flag' "O:SYG:SYD:P$basic$explorer$runtimeAce"
    $plainBackup = [GesherPermissionRepair]::RepairAtAnchor($plain, $desktop, $runtime)
    Assert-Repair ([IO.File]::Exists($plainBackup)) 'Protected-DACL repair did not retain a backup'
    Assert-Repair (Get-Acl -LiteralPath (Join-Path $plain 'Gesher Protected Android')).AreAccessRulesProtected 'Protected-DACL fixture lost its boundary'
    Write-Output ("Root DACL auto-inherited metadata before/after: {0}/{1}; protected boundary preserved" -f
        [bool]($beforeDescriptor.ControlFlags -band [Security.AccessControl.ControlFlags]::DiscretionaryAclAutoInherited),
        [bool]([Security.AccessControl.RawSecurityDescriptor]::new($after.Sddl).ControlFlags -band [Security.AccessControl.ControlFlags]::DiscretionaryAclAutoInherited))
    Assert-Refused $anchor # A second invocation must not reset a healthy root.
    Assert-Refused (New-RepairRoot 'wrong-sid' "O:SYG:SYD:P$basic$explorer$runtimeAce") 'S-1-5-21-1-2-3-1001'
    Assert-Refused (New-RepairRoot 'unknown-trustee' "O:SYG:SYD:P$basic$explorer$runtimeAce(A;;FR;;;BU)")
    Assert-Refused (New-RepairRoot 'unexpected-rights' "O:SYG:SYD:P$basic(A;OICI;FR;;;$desktop)$runtimeAce")
    Assert-Refused (New-RepairRoot 'unexpected-flags' "O:SYG:SYD:P$basic(A;;FA;;;$desktop)$runtimeAce")
    Assert-Refused (New-RepairRoot 'broad-package' "O:SYG:SYD:P$basic$explorer(A;;FA;;;$package)")
    Assert-Refused (New-RepairRoot 'wrong-owner' "O:BAG:SYD:P$basic$explorer$runtimeAce")
    Assert-Refused (New-RepairRoot 'unprotected' "O:SYG:SYD:$basic$explorer$runtimeAce")
    $junctionTarget = New-RepairRoot 'junction-target' "O:SYG:SYD:P$basic$explorer$runtimeAce"
    $linkedAnchor = Join-Path $fixture 'linked-anchor'
    $null = New-Item -ItemType Junction -Path $linkedAnchor -Target $junctionTarget
    try {
        Assert-Refused $linkedAnchor
    } finally { (Get-Item -LiteralPath $linkedAnchor -Force).Delete() }
    $containerAnchor = Join-Path $fixture 'linked-container'
    [void][IO.Directory]::CreateDirectory($containerAnchor)
    $containerLink = Join-Path $containerAnchor 'Gesher Protected Android'
    $null = New-Item -ItemType Junction -Path $containerLink -Target (Join-Path $junctionTarget 'Gesher Protected Android')
    try {
        Assert-Refused $containerAnchor
    } finally { (Get-Item -LiteralPath $containerLink -Force).Delete() }
    # Deterministically reproduce an in-place reparse mutation after Pin(),
    # without a production test hook. Invoke the actual backup primitive on its
    # held root handle; an absolute CreateFile path would write into $outside.
    $mutableAnchor = New-RepairRoot 'mutated-after-pin' "O:SYG:SYD:P$basic$explorer$runtimeAce"
    $mutableRoot = Join-Path $mutableAnchor 'Gesher Protected Android'
    $outside = Join-Path $fixture 'outside-redirection-target'
    [void][IO.Directory]::CreateDirectory($outside)
    $outsideMarker = Join-Path $outside 'untouched.txt'
    [IO.File]::WriteAllText($outsideMarker, 'Unrelated outside content')
    $outsideAcl = (Get-Acl -LiteralPath $outside).Sddl
    $heldRoot = [PermissionRepairFixture]::Pin([GesherPermissionRepair], $mutableRoot, $true)
    $heldBackup = $null
    $converted = $false
    try {
        $original = [PermissionRepairFixture]::Read([GesherPermissionRepair], $heldRoot)
        [PermissionRepairFixture]::SetJunction($heldRoot, $outside)
        $converted = $true
        Assert-Repair ([IO.File]::ReadAllText((Join-Path $mutableRoot 'untouched.txt')) -ceq 'Unrelated outside content') 'Fixture reparse mutation did not redirect absolute path lookup'
        try {
            $heldBackup = [PermissionRepairFixture]::Backup([GesherPermissionRepair], $heldRoot, $mutableRoot, $desktop, $original)
        } catch {
            $cause = $_.Exception
            while ($null -ne $cause.InnerException) { $cause = $cause.InnerException }
            if ($cause -isnot [ComponentModel.Win32Exception]) { throw }
            # OBJ_DONT_REPARSE may refuse the converted root entirely. Success
            # is also safe if native relative lookup remains on the held object.
        }
        Assert-Repair (@(Get-ChildItem -LiteralPath $outside -Force).Count -eq 1) 'Backup escaped the held root after an in-place reparse mutation'
        Assert-Repair ([IO.File]::ReadAllText($outsideMarker) -ceq 'Unrelated outside content') 'Outside file bytes changed'
        Assert-Repair ((Get-Acl -LiteralPath $outside).Sddl -ceq $outsideAcl) 'Outside directory permissions changed'
    } finally {
        if ($null -ne $heldBackup) { ([IDisposable]$heldBackup).Dispose() }
        try { if ($converted) { [PermissionRepairFixture]::RemoveJunction($heldRoot) } }
        finally { $heldRoot.Dispose() }
    }
    Write-Output 'Root-relative backup: in-place post-pin reparse mutation did not write outside the pinned directory.'
    # The desktop user's own directory below the container (startup stage
    # data.desktop-owner-root.validate): the same single grant is removed there,
    # and neither the container above it nor the profile root below it changes.
    $ownerAnchor = New-RepairRoot 'owner-root' "O:SYG:SYD:P$basic$runtimeAce"
    $ownerContainer = Join-Path $ownerAnchor 'Gesher Protected Android'
    $ownerRoot = Join-Path $ownerContainer $desktop
    [PermissionRepairFixture]::Directory($ownerRoot, "O:SYG:SYD:P$basic$explorer(A;;0x1000a0;;;$runtime)")
    $profileRoot = Join-Path $ownerRoot 'desktop-0123'
    [PermissionRepairFixture]::Directory($profileRoot, "O:SYG:SYD:P$basic(A;OICI;FA;;;$runtime)")
    $containerBefore = (Get-Acl -LiteralPath $ownerContainer).Sddl
    $profileBefore = (Get-Acl -LiteralPath $profileRoot).Sddl
    $ownerBefore = Get-NativeSecurity $ownerRoot
    $ownerBackup = [GesherPermissionRepair]::RepairOwnerRootAtAnchor($ownerAnchor, $desktop, $runtime)
    $ownerAfter = Get-Acl -LiteralPath $ownerRoot
    $ownerAces = @($ownerAfter.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier]))
    Assert-Repair (@($ownerAces | Where-Object { $_.IdentityReference.Value -eq $desktop }).Count -eq 0) 'Explorer grant remains on the desktop-owner directory'
    Assert-Repair (@($ownerAces | Where-Object { $_.IdentityReference.Value -eq $runtime }).Count -eq 1) 'Runtime traversal grant changed on the desktop-owner directory'
    Assert-Repair ($ownerAfter.AreAccessRulesProtected -and $ownerAfter.GetOwner([Security.Principal.SecurityIdentifier]).Value -eq 'S-1-5-18') 'Desktop-owner directory boundary or owner changed'
    Assert-Repair ((Get-Acl -LiteralPath $ownerContainer).Sddl -ceq $containerBefore) 'Desktop-owner repair changed the container'
    Assert-Repair ((Get-Acl -LiteralPath $profileRoot).Sddl -ceq $profileBefore) 'Desktop-owner repair changed the profile root below it'
    Assert-RootBackup $ownerBackup $ownerRoot $ownerBefore 'desktop-owner'
    function Assert-OwnerRefused([string] $Anchor, [string] $Sid = $desktop, [int] $Exit = 11) {
        $root = Join-Path (Join-Path $Anchor 'Gesher Protected Android') $Sid
        $before = if (Test-Path -LiteralPath $root) { (Get-Acl -LiteralPath $root).Sddl } else { $null }
        $filesBefore = if ($before) { @(Get-ChildItem -LiteralPath $root -Force).Count } else { 0 }
        $code = $null
        try { [void][GesherPermissionRepair]::RepairOwnerRootAtAnchor($Anchor, $Sid, $runtime) }
        catch { $code = Get-GesherRepairFailureExit $_.Exception }
        Assert-Repair ($code -eq $Exit) "Unsafe desktop-owner fixture was not refused as $Exit (got $code)"
        if ($before) {
            Assert-Repair ((Get-Acl -LiteralPath $root).Sddl -ceq $before) 'Refused desktop-owner repair changed its security'
            Assert-Repair (@(Get-ChildItem -LiteralPath $root -Force).Count -eq $filesBefore) 'Refused desktop-owner repair created files'
        }
    }
    Assert-OwnerRefused $ownerAnchor # A second invocation must not reset a healthy directory.
    Assert-OwnerRefused $ownerAnchor 'S-1-5-21-1-2-3-1001' 10 # Another user's directory does not exist: not applicable, nothing is created.
    Assert-Repair (-not (Test-Path -LiteralPath (Join-Path $ownerContainer 'S-1-5-21-1-2-3-1001'))) 'A refused desktop-owner repair created a directory'
    function New-OwnerRoot([string] $Name, [string] $Sddl) {
        $anchor = New-RepairRoot $Name "O:SYG:SYD:P$basic$runtimeAce"
        [PermissionRepairFixture]::Directory((Join-Path (Join-Path $anchor 'Gesher Protected Android') $desktop), $Sddl)
        return $anchor
    }
    Assert-OwnerRefused (New-OwnerRoot 'owner-unknown-trustee' "O:SYG:SYD:P$basic$explorer(A;;0x1000a0;;;$runtime)(A;;FR;;;BU)")
    Assert-OwnerRefused (New-OwnerRoot 'owner-unexpected-flags' "O:SYG:SYD:P$basic(A;;FA;;;$desktop)(A;;0x1000a0;;;$runtime)")
    Assert-OwnerRefused (New-OwnerRoot 'owner-unexpected-rights' "O:SYG:SYD:P$basic(A;OICI;0x1301bf;;;$desktop)(A;;0x1000a0;;;$runtime)")
    Assert-OwnerRefused (New-OwnerRoot 'owner-unprotected' "O:SYG:SYD:$basic$explorer(A;;0x1000a0;;;$runtime)")
    Assert-OwnerRefused (New-OwnerRoot 'owner-wrong-owner' "O:BAG:SYD:P$basic$explorer(A;;0x1000a0;;;$runtime)")
    $ownerTarget = New-OwnerRoot 'owner-junction-target' "O:SYG:SYD:P$basic$explorer(A;;0x1000a0;;;$runtime)"
    $linkedOwnerAnchor = New-RepairRoot 'owner-junction' "O:SYG:SYD:P$basic$runtimeAce"
    $linkedOwner = Join-Path (Join-Path $linkedOwnerAnchor 'Gesher Protected Android') $desktop
    $null = New-Item -ItemType Junction -Path $linkedOwner -Target (Join-Path (Join-Path $ownerTarget 'Gesher Protected Android') $desktop)
    try {
        Assert-OwnerRefused $linkedOwnerAnchor $desktop 12
    } finally { (Get-Item -LiteralPath $linkedOwner -Force).Delete() }
    # The broker's abstract AF_UNIX transport directory sits in the container
    # beside the <SID> directories (#733, abstract_transport.h). It is never a
    # desktop user's directory: its name is refused as a SID before anything is
    # opened, and a grant on it is the session's to fix (it removes and makes
    # the directory again), never the repair's.
    $transportAnchor = New-OwnerRoot 'owner-abstract-transport' "O:SYG:SYD:P$basic$explorer(A;;0x1000a0;;;$runtime)"
    $transportDirectory = Join-Path (Join-Path $transportAnchor 'Gesher Protected Android') 'abstract-0123456789abcdef'
    [PermissionRepairFixture]::Directory($transportDirectory, "O:SYG:SYD:P$basic$explorer(A;OICI;FA;;;$runtime)")
    $transportBefore = (Get-Acl -LiteralPath $transportDirectory).Sddl
    Assert-OwnerRefused $transportAnchor 'abstract-0123456789abcdef' 1
    $transportCode = $null
    try { [void][GesherPermissionRepair]::RepairPrivateRootAtAnchor($transportAnchor, 'abstract-0123456789abcdef', $runtime) }
    catch { $transportCode = Get-GesherRepairFailureExit $_.Exception }
    Assert-Repair ($transportCode -eq 1) "The abstract transport directory was accepted as a desktop user's directory (got $transportCode)"
    Assert-Repair ((Get-Acl -LiteralPath $transportDirectory).Sddl -ceq $transportBefore) 'A desktop-owner repair changed the abstract transport directory'
    Write-Output 'Desktop-owner directory repair: exact grant removed below an unchanged container; refusals and links passed.'
    # The broker's installation-state chain below Program Files (startup stages
    # data.installation-state-root, -owner and -profile, issue #944). The broker
    # creates each directory with SYSTEM and Administrators only and validates it
    # with no runtime user and no packages; one run removes the Explorer grant
    # from every directory of the chain that carries it, validating all of them
    # before the first change.
    $stateHealthy = "O:SYG:SYD:P$basic"
    $stateGranted = "O:SYG:SYD:P$basic$explorer"
    $profileA = 'desktop-' + ('0' * 63) + 'a'
    $profileB = 'desktop-e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855'
    function Get-StatePath([string] $Anchor, [string[]] $Leaves = @()) {
        $path = Join-Path (Join-Path $Anchor 'Gesher Raw USB Broker') 'installation-state'
        foreach ($leaf in $Leaves) { $path = Join-Path $path $leaf }
        return $path
    }
    [void][IO.Directory]::CreateDirectory($stateBase)
    $script:StateAnchors = 0
    $script:StateNames = @{}
    # $Name only names the case in failure messages; the anchor is a short
    # counter below $stateBase.
    function New-StateChain([string] $Name, [string] $Root, [string] $Owner = $null, [hashtable] $Profiles = @{}) {
        $script:StateAnchors++
        $anchor = Join-Path $stateBase ('{0:x3}' -f $script:StateAnchors)
        $script:StateNames[$anchor] = $Name
        [void][IO.Directory]::CreateDirectory((Join-Path $anchor 'Gesher Raw USB Broker'))
        [PermissionRepairFixture]::Directory((Get-StatePath $anchor), $Root)
        if ($Owner) {
            [PermissionRepairFixture]::Directory((Get-StatePath $anchor $desktop), $Owner)
            foreach ($leaf in $Profiles.Keys) { [PermissionRepairFixture]::Directory((Get-StatePath $anchor $desktop, $leaf), $Profiles[$leaf]) }
        }
        return $anchor
    }
    function Get-StateState([string[]] $Paths) {
        return (@($Paths | ForEach-Object { $_ + '|' + (Get-Acl -LiteralPath $_).Sddl + '|' + @(Get-ChildItem -LiteralPath $_ -Force).Count }) -join "`n")
    }
    # $Reason, when given, is a part of the refusal's message: the fixture is
    # refused for that reason, not for another one that gives the same exit.
    function Assert-StateRefused([string] $Anchor, [int] $Level, [int] $Exit, [string[]] $Paths, [string] $Reason = $null) {
        $before = Get-StateState $Paths
        $code = $null
        $message = $null
        try { [void][GesherPermissionRepair]::RepairInstallationStateAtAnchor($Anchor, $desktop, $Level) }
        catch { $code = Get-GesherRepairFailureExit $_.Exception; $message = $_.Exception.GetBaseException().Message }
        $case = $script:StateNames[$Anchor]
        Assert-Repair ($code -eq $Exit) "Unsafe installation-state fixture $case was not refused as $Exit (got $code); before: $before"
        if ($Reason) { Assert-Repair ($message -like "*$Reason*") "Installation-state fixture $case was refused for another reason: $message" }
        Assert-Repair ((Get-StateState $Paths) -ceq $before) "A refused installation-state repair ($case) changed security or created files"
    }
    # Files directly in a repaired directory: File Explorer's Continue gave each
    # file there that inherits its permissions an inherited copy of the grant.
    $inheritedAces = "(A;ID;FA;;;SY)(A;ID;FA;;;BA)(A;ID;FA;;;$desktop)"
    $fileInherited = "O:SYG:SYD:AI$inheritedAces"
    function New-StateFile([string] $Path, [string] $Sddl, [string] $Text = '') {
        [IO.File]::WriteAllText($Path, $Text)
        [PermissionRepairFixture]::Secure($Path, $Sddl)
    }
    function Assert-FileRepaired([string] $Path, [string] $Text, [string[]] $Backups, [string] $Owner = 'S-1-5-18') {
        $acl = Get-Acl -LiteralPath $Path
        $aces = @($acl.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier]))
        Assert-Repair ($aces.Count -eq 2 -and @($aces | Where-Object { $_.IsInherited -and $_.IdentityReference.Value -in @('S-1-5-18', 'S-1-5-32-544') }).Count -eq 2) "The inherited Explorer grant remains, or another entry changed, on $Path"
        Assert-Repair (-not $acl.AreAccessRulesProtected -and $acl.GetOwner([Security.Principal.SecurityIdentifier]).Value -eq $Owner) "File owner or inheritance changed on $Path"
        Assert-Repair ([IO.File]::ReadAllText($Path) -ceq $Text) "File content changed: $Path"
        $backup = @($Backups | Where-Object { (Split-Path -Leaf $_).StartsWith('.gesher-file-dacl-') -and [IO.File]::ReadAllText($_).Contains("Path: $Path`r`n") })
        Assert-Repair ($backup.Count -eq 1 -and (Split-Path -Parent $backup[0]) -ceq (Split-Path -Parent $Path) -and
            (Test-InheritedGrant (Get-BackupSddl $backup[0]))) "File backup missing or outside the directory of $Path, or without the inherited grant"
    }
    $chainAnchor = New-StateChain 'state-chain' $stateGranted $stateGranted @{ $profileA = $stateGranted; $profileB = $stateHealthy }
    $chainRoot = Get-StatePath $chainAnchor
    $chainOwner = Get-StatePath $chainAnchor $desktop
    $chainProfile = Get-StatePath $chainAnchor $desktop, $profileA
    $chainHealthy = Get-StatePath $chainAnchor $desktop, $profileB
    # Not a profile name: never repaired; its own explicit grant is not an inherited one.
    $chainOther = Get-StatePath $chainAnchor $desktop, 'desktop-not-a-profile'
    [PermissionRepairFixture]::Directory($chainOther, $stateGranted)
    # The broker's own files: documents-drive in the profile directory, a
    # revocation marker in the desktop user's directory (a device without a
    # persistent profile keeps its state there), both created with inherited
    # permissions; a journal with its own protected DACL; and a protected
    # directory an elevated administrator created (data-conflict-recovery).
    $chainFile = Join-Path $chainProfile 'documents-drive'
    New-StateFile $chainFile $fileInherited "C`n"
    $chainMarker = Join-Path $chainOwner 'revoked.0123abcd-0123-4567-89ab-0123456789ab.com.example.app'
    New-StateFile $chainMarker $fileInherited
    # One an elevated administrator created (owned by Administrators), and a
    # file directly in installation-state itself.
    $chainAdminMarker = Join-Path $chainOwner 'revoked.4567cdef-0123-4567-89ab-0123456789ab.com.example.app'
    New-StateFile $chainAdminMarker "O:BAG:SYD:AI$inheritedAces"
    $chainRootFile = Join-Path $chainRoot 'state.pending'
    New-StateFile $chainRootFile $fileInherited 'R'
    $chainJournal = Join-Path $chainProfile 'package-identity-0123456789abcdef0123456789abcdef.journal'
    # The longest fixture path: this journal (a backup's name is shorter).
    Assert-Repair ($chainJournal.Length -lt 260) "Fixture paths reach MAX_PATH, which Windows PowerShell 5.1 refuses: $chainJournal"
    New-StateFile $chainJournal "O:SYG:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;$runtime)(A;;FA;;;$package)(A;;RC;;;OW)" 'J'
    $chainRecovery = Join-Path $chainProfile 'data-conflict-recovery'
    [PermissionRepairFixture]::Directory($chainRecovery, 'O:BAG:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)')
    $chainJournalObserver = [PermissionRepairFixture]::Observe($chainJournal)
    $chainRecoveryObserver = [PermissionRepairFixture]::Observe($chainRecovery)
    try {
        $chainJournalBefore = [PermissionRepairFixture]::Snapshot($chainJournalObserver)
        $chainRecoveryBefore = [PermissionRepairFixture]::Snapshot($chainRecoveryObserver)
        $chainBefore = @{}
        foreach ($path in $chainRoot, $chainOwner, $chainProfile) { $chainBefore[$path] = Get-NativeSecurity $path }
        $healthyBefore = (Get-Acl -LiteralPath $chainHealthy).Sddl
        $otherBefore = (Get-Acl -LiteralPath $chainOther).Sddl
        $chainBackups = @(([GesherPermissionRepair]::RepairInstallationStateAtAnchor($chainAnchor, $desktop, 0)) -split '; ')
        $folderBackups = @($chainBackups | Where-Object { (Split-Path -Leaf $_).StartsWith('.gesher-root-dacl-') })
        Assert-Repair ($folderBackups.Count -eq 3 -and $chainBackups.Count -eq 7) "Expected one backup for each repaired installation-state directory and file, got $($chainBackups -join ', ')"
        foreach ($path in $chainRoot, $chainOwner, $chainProfile) {
            $acl = Get-Acl -LiteralPath $path
            $aces = @($acl.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier]))
            Assert-Repair ($aces.Count -eq 2 -and @($aces | Where-Object { $_.IdentityReference.Value -in @('S-1-5-18', 'S-1-5-32-544') }).Count -eq 2) "Explorer grant remains, or another grant changed, on $path"
            Assert-Repair ($acl.AreAccessRulesProtected -and $acl.GetOwner([Security.Principal.SecurityIdentifier]).Value -eq 'S-1-5-18') "Installation-state boundary or owner changed on $path"
            $backup = @($folderBackups | Where-Object { (Split-Path -Parent $_) -ceq $path })
            Assert-Repair ($backup.Count -eq 1) "Expected one installation-state backup in $path, got $($backup.Count) of $($folderBackups -join ', ')"
            Assert-RootBackup $backup[0] $path $chainBefore[$path] 'installation-state'
            # A later repair must find an administrator's backup here, never one of the desktop user's.
            Assert-Repair ((Get-Acl -LiteralPath $backup[0]).GetOwner([Security.Principal.SecurityIdentifier]).Value -eq 'S-1-5-32-544') "The backup in $path is not owned by Administrators"
        }
        Assert-FileRepaired $chainFile "C`n" $chainBackups
        Assert-FileRepaired $chainMarker '' $chainBackups
        Assert-FileRepaired $chainAdminMarker '' $chainBackups 'S-1-5-32-544'
        Assert-FileRepaired $chainRootFile 'R' $chainBackups
        Assert-Repair ((Get-Acl -LiteralPath $chainHealthy).Sddl -ceq $healthyBefore -and @(Get-ChildItem -LiteralPath $chainHealthy -Force).Count -eq 0) 'A profile directory without the grant was changed'
        Assert-Repair ((Get-Acl -LiteralPath $chainOther).Sddl -ceq $otherBefore -and @(Get-ChildItem -LiteralPath $chainOther -Force).Count -eq 0) 'A directory that is not a profile was changed'
        Assert-RawUnchanged $chainJournalBefore ([PermissionRepairFixture]::Snapshot($chainJournalObserver)) 'Installation-state protected journal'
        Assert-RawUnchanged $chainRecoveryBefore ([PermissionRepairFixture]::Snapshot($chainRecoveryObserver)) 'Installation-state protected directory'
        Assert-Repair ([IO.File]::ReadAllText($chainJournal) -ceq 'J') 'A protected file in the installation-state chain changed'
    } finally { $chainJournalObserver.Dispose(); $chainRecoveryObserver.Dispose() }
    # A second run, for any level, finds nothing to remove and changes nothing.
    foreach ($level in 0, 1, 2) { Assert-StateRefused $chainAnchor $level 11 @($chainRoot, $chainOwner, $chainProfile, $chainHealthy, $chainFile, $chainMarker, $chainAdminMarker, $chainRootFile, $chainJournal) }
    # The level the record names: the owner directory alone, below a root without the grant.
    $ownerOnly = New-StateChain 'state-owner-only' $stateHealthy $stateGranted @{ $profileB = $stateHealthy }
    $ownerOnlyRootBefore = (Get-Acl -LiteralPath (Get-StatePath $ownerOnly)).Sddl
    Assert-Repair (@(([GesherPermissionRepair]::RepairInstallationStateAtAnchor($ownerOnly, $desktop, 1)) -split '; ').Count -eq 1) 'The owner-level repair did not repair exactly one directory'
    Assert-Repair ((Get-Acl -LiteralPath (Get-StatePath $ownerOnly)).Sddl -ceq $ownerOnlyRootBefore) 'The owner-level repair changed the root without the grant'
    # The record names a profile directory: the profile level must carry the grant.
    $profileOnly = New-StateChain 'state-profile-only' $stateHealthy $stateHealthy @{ $profileA = $stateGranted }
    Assert-Repair (@(([GesherPermissionRepair]::RepairInstallationStateAtAnchor($profileOnly, $desktop, 2)) -split '; ').Count -eq 1) 'The profile-level repair did not repair exactly one directory'
    # The desktop user's directory carries the grant, but no profile directory does: nothing changes.
    $missingGrant = New-StateChain 'state-profile-missing-grant' $stateHealthy $stateGranted @{ $profileA = $stateHealthy }
    Assert-StateRefused $missingGrant 2 11 @((Get-StatePath $missingGrant), (Get-StatePath $missingGrant $desktop), (Get-StatePath $missingGrant $desktop, $profileA))
    # The record names a profile directory and none exists: not applicable, nothing changes.
    $noProfile = New-StateChain 'state-no-profile' $stateHealthy $stateGranted
    Assert-StateRefused $noProfile 2 10 @((Get-StatePath $noProfile), (Get-StatePath $noProfile $desktop))
    # The root alone, before the desktop user's directory exists; the owner and
    # profile levels then have nothing to repair.
    $rootOnly = New-StateChain 'state-root-only' $stateGranted
    Assert-StateRefused $rootOnly 1 10 @((Get-StatePath $rootOnly))
    Assert-StateRefused $rootOnly 2 10 @((Get-StatePath $rootOnly))
    Assert-Repair (@(([GesherPermissionRepair]::RepairInstallationStateAtAnchor($rootOnly, $desktop, 0)) -split '; ').Count -eq 1) 'The root-level repair did not repair the root alone'
    Assert-Repair (-not (Test-Path -LiteralPath (Get-StatePath $rootOnly $desktop))) 'The installation-state repair created a directory'
    # An Administrators owner is accepted, as the broker accepts it, and stays the owner.
    $adminOwned = New-StateChain 'state-admin-owner' "O:BAG:SYD:P$basic$explorer" $stateHealthy @{ $profileA = $stateHealthy }
    Assert-Repair (@(Get-DesktopEntries (Get-Acl -LiteralPath (Get-StatePath $adminOwned)).Sddl).Count -eq 1) 'The Administrators-owned fixture root does not carry the grant'
    Assert-Repair (@(([GesherPermissionRepair]::RepairInstallationStateAtAnchor($adminOwned, $desktop, 0)) -split '; ').Count -eq 1) 'An Administrators-owned root was not repaired'
    $adminAcl = Get-Acl -LiteralPath (Get-StatePath $adminOwned)
    Assert-Repair ($adminAcl.GetOwner([Security.Principal.SecurityIdentifier]).Value -eq 'S-1-5-32-544' -and @(Get-DesktopEntries $adminAcl.Sddl).Count -eq 0) 'An Administrators-owned root kept the grant or changed owner'
    # Profile directories: at most 64 are opened; names other than desktop-
    # and 64 lower-case hexadecimal digits are never opened or repaired.
    $profiles = @{}
    for ($i = 0; $i -lt 64; $i++) { $profiles['desktop-' + $i.ToString('x64')] = $stateHealthy }
    $manyProfiles = New-StateChain 'state-64-profiles' $stateHealthy $stateGranted $profiles
    Assert-Repair (@(([GesherPermissionRepair]::RepairInstallationStateAtAnchor($manyProfiles, $desktop, 1)) -split '; ').Count -eq 1) 'The owner directory with 64 profile directories was not repaired'
    $profiles['desktop-' + (64).ToString('x64')] = $stateHealthy
    $tooManyProfiles = New-StateChain 'state-65-profiles' $stateHealthy $stateGranted $profiles
    Assert-StateRefused $tooManyProfiles 1 11 @((Get-StatePath $tooManyProfiles), (Get-StatePath $tooManyProfiles $desktop))
    # The desktop user's directory is listed for its profile directories with
    # at most 4096 + 64 entries, whether or not it is repaired itself: one more
    # is refused before anything changes.
    $crowded = New-StateChain 'state-4161-owner-entries' $stateHealthy $stateHealthy @{ $profileA = $stateGranted }
    $crowdedOwner = Get-StatePath $crowded $desktop
    [PermissionRepairFixture]::Files($crowdedOwner, 4160, 'O:SYG:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)')
    Assert-StateRefused $crowded 2 11 @((Get-StatePath $crowded), $crowdedOwner, (Get-StatePath $crowded $desktop, $profileA))
    [IO.File]::Delete((Join-Path $crowdedOwner '000'))
    Assert-Repair (@(([GesherPermissionRepair]::RepairInstallationStateAtAnchor($crowded, $desktop, 2)) -split '; ').Count -eq 1) 'The profile directory beside 4159 files was not repaired'
    Assert-Repair (@(Get-DesktopEntries (Get-Acl -LiteralPath (Get-StatePath $crowded $desktop, $profileA)).Sddl).Count -eq 0) 'The profile directory beside 4159 files kept the grant'
    $upper = 'desktop-' + ('A' * 64)
    $short = 'desktop-' + ('0' * 63)
    $ignored = New-StateChain 'state-ignored-names' $stateHealthy $stateGranted @{ $upper = $stateGranted; $short = $stateGranted }
    $ignoredBefore = @{}
    foreach ($leaf in $upper, $short) { $ignoredBefore[$leaf] = (Get-Acl -LiteralPath (Get-StatePath $ignored $desktop, $leaf)).Sddl }
    Assert-Repair (@(([GesherPermissionRepair]::RepairInstallationStateAtAnchor($ignored, $desktop, 1)) -split '; ').Count -eq 1) 'The owner directory beside ignored names was not repaired alone'
    foreach ($leaf in $upper, $short) {
        $path = Get-StatePath $ignored $desktop, $leaf
        Assert-Repair ((Get-Acl -LiteralPath $path).Sddl -ceq $ignoredBefore[$leaf] -and @(Get-ChildItem -LiteralPath $path -Force).Count -eq 0) "A directory named $leaf was opened as a profile directory"
    }
    $onlyIgnored = New-StateChain 'state-only-ignored-names' $stateHealthy $stateHealthy @{ $upper = $stateGranted; $short = $stateGranted }
    Assert-StateRefused $onlyIgnored 2 10 (@((Get-StatePath $onlyIgnored), (Get-StatePath $onlyIgnored $desktop)) + @($upper, $short | ForEach-Object { Get-StatePath $onlyIgnored $desktop, $_ }))
    # Refusals: every directory of the chain is validated before the first change.
    function Get-ChainPaths([string] $Anchor) {
        return @((Get-StatePath $Anchor), (Get-StatePath $Anchor $desktop), (Get-StatePath $Anchor $desktop, $profileA))
    }
    $refusals = @(
        @{ Name = 'state-unknown-trustee'; Root = "$stateGranted(A;;FR;;;BU)"; Owner = $stateHealthy; Profile = $stateHealthy; Level = 0 },
        @{ Name = 'state-other-user'; Root = $stateHealthy; Owner = "$stateGranted(A;OICI;FA;;;S-1-5-21-1-2-3-1001)"; Profile = $stateHealthy; Level = 1 },
        @{ Name = 'state-only-other-user'; Root = "O:SYG:SYD:P$basic(A;OICI;FA;;;S-1-5-21-1-2-3-1001)"; Owner = $stateHealthy; Profile = $stateHealthy; Level = 0 },
        @{ Name = 'state-runtime'; Root = $stateHealthy; Owner = $stateHealthy; Profile = "$stateGranted(A;;0x1000a0;;;$runtime)"; Level = 2 },
        @{ Name = 'state-package'; Root = "$stateGranted(A;;0x1000a0;;;$package)"; Owner = $stateHealthy; Profile = $stateHealthy; Level = 0 },
        @{ Name = 'state-unexpected-rights'; Root = $stateHealthy; Owner = "O:SYG:SYD:P$basic(A;OICI;FR;;;$desktop)"; Profile = $stateHealthy; Level = 1 },
        @{ Name = 'state-unexpected-flags'; Root = "O:SYG:SYD:P$basic(A;;FA;;;$desktop)"; Owner = $stateHealthy; Profile = $stateHealthy; Level = 0 },
        @{ Name = 'state-two-grants'; Root = "$stateGranted(A;;FR;;;$desktop)"; Owner = $stateHealthy; Profile = $stateHealthy; Level = 0 },
        @{ Name = 'state-deny'; Root = "$stateGranted(D;;FA;;;S-1-5-21-1-2-3-1001)"; Owner = $stateHealthy; Profile = $stateHealthy; Level = 0 },
        # Neither SYSTEM nor Administrators: the desktop user owns it.
        @{ Name = 'state-wrong-owner'; Root = "O:${desktop}G:SYD:P$basic$explorer"; Owner = $stateHealthy; Profile = $stateHealthy; Level = 0 },
        # Inheritance turned back on after creation, as File Explorer's "Enable
        # inheritance" does: a directory created with an explicit DACL that has
        # neither P nor AI is presented by GetSecurityInfo as protected, and so is
        # one written AI with no inherited entry, so neither would test the refusal.
        @{ Name = 'state-unprotected'; Root = $stateGranted; Unprotect = $true; Owner = $stateHealthy; Profile = $stateHealthy; Level = 0 },
        # Valid grants above a profile directory that must be refused: nothing above it changes either.
        @{ Name = 'state-refused-below'; Root = $stateGranted; Owner = $stateGranted; Profile = "$stateGranted(A;;FR;;;BU)"; Level = 0 })
    foreach ($case in $refusals) {
        $refusedAnchor = New-StateChain $case.Name $case.Root $case.Owner @{ $profileA = $case.Profile }
        if ($case.ContainsKey('Unprotect')) {
            # A descriptor with no owner or group: Set-Acl writes the DACL alone,
            # with UNPROTECTED_DACL_SECURITY_INFORMATION, so the parent's
            # inheritable entries are added as inherited ones.
            $setAcl = [Security.AccessControl.DirectorySecurity]::new()
            $setAcl.SetAccessRuleProtection($false, $false)
            foreach ($sid in 'S-1-5-18', 'S-1-5-32-544', $desktop) {
                $setAcl.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new(
                    [Security.Principal.SecurityIdentifier]::new($sid), 'FullControl',
                    'ContainerInherit,ObjectInherit', 'None', 'Allow'))
            }
            Set-Acl -LiteralPath (Get-StatePath $refusedAnchor) -AclObject $setAcl
            $setAcl = Get-Acl -LiteralPath (Get-StatePath $refusedAnchor)
            Assert-Repair (-not $setAcl.AreAccessRulesProtected -and @(Get-DesktopEntries $setAcl.Sddl).Count -eq 1 -and
                @('S-1-5-18', 'S-1-5-32-544') -contains $setAcl.GetOwner([Security.Principal.SecurityIdentifier]).Value) "Fixture $($case.Name) is not an unprotected root with the grant: $($setAcl.Sddl)"
        }
        $reason = $null
        if ($case.ContainsKey('Unprotect')) { $reason = 'owned protected DACL' }
        Assert-StateRefused $refusedAnchor $case.Level 11 (Get-ChainPaths $refusedAnchor) $reason
    }
    # Refusals for a file in a directory to repair (the profile directory, the
    # root and the desktop user's directory carry the grant too, so nothing
    # above it may change): any entry for the desktop user but the inherited
    # copy of the grant, an owner other than SYSTEM or Administrators, or
    # access for another trustee.
    $fileRefusals = @(
        @{ Name = 'state-file-explicit'; Sddl = "O:SYG:SYD:AI(A;;FA;;;$desktop)(A;ID;FA;;;SY)(A;ID;FA;;;BA)" },
        @{ Name = 'state-file-explicit-and-inherited'; Sddl = "O:SYG:SYD:AI(A;;FR;;;$desktop)$inheritedAces" },
        @{ Name = 'state-file-other-mask'; Sddl = "O:SYG:SYD:AI(A;ID;FA;;;SY)(A;ID;FA;;;BA)(A;ID;FR;;;$desktop)" },
        @{ Name = 'state-file-deny'; Sddl = "O:SYG:SYD:AI(D;;FA;;;$desktop)$inheritedAces" },
        @{ Name = 'state-file-user-owner'; Sddl = "O:${desktop}G:SYD:AI(A;ID;FA;;;SY)(A;ID;FA;;;BA)(A;ID;FA;;;$desktop)" },
        @{ Name = 'state-file-user-owner-only'; Sddl = "O:${desktop}G:SYD:AI(A;ID;FA;;;SY)(A;ID;FA;;;BA)" },
        @{ Name = 'state-file-other-trustee'; Sddl = "O:SYG:SYD:AI(A;;FA;;;BU)$inheritedAces" },
        @{ Name = 'state-file-protected-everyone'; Sddl = 'O:SYG:SYD:P(A;;FA;;;SY)(A;;FA;;;WD)' },
        # Inheritance turned off with the inherited entries kept, as File
        # Explorer does: a protected copy of the grant as an explicit entry.
        # (Windows does not keep a second inherited copy of the grant written
        # raw: the stored DACL holds one, so that case is the single-grant
        # repair checked by state-long-path.)
        @{ Name = 'state-file-protected-copy'; Sddl = "O:SYG:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;$desktop)" },
        # Inherited entries under P, written raw: refused whether Windows
        # presents the inherited flags or not.
        @{ Name = 'state-file-protected-inherited'; Sddl = "O:SYG:SYD:P(A;ID;FA;;;SY)(A;ID;FA;;;BA)(A;ID;FA;;;$desktop)" },
        # A file that is changed holds nothing but what it inherited for SYSTEM,
        # Administrators and the desktop user (as the broker creates its files),
        # though a file that is left as it is may grant a service or a package.
        @{ Name = 'state-file-service'; Sddl = "O:SYG:SYD:AI(A;;FA;;;$runtime)$inheritedAces" },
        @{ Name = 'state-file-package'; Sddl = "O:SYG:SYD:AI(A;;0x1200a9;;;$package)$inheritedAces" },
        @{ Name = 'state-file-inherited-service'; Sddl = "O:SYG:SYD:AI$inheritedAces(A;ID;FA;;;$runtime)" },
        @{ Name = 'state-file-explicit-system'; Sddl = "O:SYG:SYD:AI(A;;FA;;;SY)$inheritedAces" },
        @{ Name = 'state-file-owner-rights'; Sddl = "O:SYG:SYD:AI(A;;RC;;;OW)$inheritedAces" },
        @{ Name = 'state-file-other-deny'; Sddl = "O:SYG:SYD:AI(D;;FA;;;S-1-5-21-1-2-3-1001)$inheritedAces" })
    foreach ($case in $fileRefusals) {
        $fileAnchor = New-StateChain $case.Name $stateGranted $stateGranted @{ $profileA = $stateGranted }
        $file = Get-StatePath $fileAnchor $desktop, $profileA, 'documents-drive'
        New-StateFile $file $case.Sddl "C`n"
        # A healthy file beside it, in the desktop user's directory: not changed either.
        $beside = Get-StatePath $fileAnchor $desktop, 'revoked.0123abcd-0123-4567-89ab-0123456789ab.com.example.app'
        New-StateFile $beside $fileInherited
        Assert-StateRefused $fileAnchor 2 11 ((Get-ChainPaths $fileAnchor) + @($file, $beside))
    }
    # A file whose full path is longer than MAX_PATH (260) in a profile
    # directory to repair: the helper lists and opens it through held handles,
    # removes its inherited copy of the grant and backs it up beside it.
    # Windows PowerShell 5.1 is not long-path aware, so the fixture creates,
    # observes, reads and deletes it only through its extended-length form
    # (never Get-Acl, Get-ChildItem or Remove-Item).
    $longChain = New-StateChain 'state-long-path' $stateHealthy $stateHealthy @{ $profileA = $stateGranted }
    $longProfile = Get-StatePath $longChain $desktop, $profileA
    $longLeaf = 'long-' + ('l' * 150)
    $script:LongFile = $longProfile + '\' + $longLeaf
    Assert-Repair ($script:LongFile.Length -gt 260 -and $longLeaf.Length -lt 256) "The long-path fixture is not longer than MAX_PATH: $($script:LongFile.Length)"
    [PermissionRepairFixture]::Write($script:LongFile, [Text.Encoding]::ASCII.GetBytes("L`n"))
    [PermissionRepairFixture]::Secure($script:LongFile, $fileInherited)
    $longObserver = [PermissionRepairFixture]::Observe($script:LongFile)
    try {
        Assert-Repair (Test-InheritedGrant (Get-SnapshotDescriptor ([PermissionRepairFixture]::Snapshot($longObserver)))) 'The long-path fixture file does not carry the inherited grant'
        $longBackups = @(([GesherPermissionRepair]::RepairInstallationStateAtAnchor($longChain, $desktop, 2)) -split '; ')
        Assert-Repair ($longBackups.Count -eq 2) "Expected one backup for the long-path file and one for its directory, got $($longBackups -join ', ')"
        $longAfter = Get-SnapshotDescriptor ([PermissionRepairFixture]::Snapshot($longObserver))
        $longAces = @($longAfter.DiscretionaryAcl)
        Assert-Repair ($longAces.Count -eq 2 -and @($longAces | Where-Object { $_ -is [Security.AccessControl.CommonAce] -and
            $_.AceQualifier -eq [Security.AccessControl.AceQualifier]::AccessAllowed -and $_.AceFlags -eq [Security.AccessControl.AceFlags]::Inherited -and
            $_.SecurityIdentifier.Value -in @('S-1-5-18', 'S-1-5-32-544') }).Count -eq 2) 'The inherited Explorer grant remains, or another entry changed, on the long-path file'
        Assert-Repair ($longAfter.Owner.Value -eq 'S-1-5-18' -and
            [int]($longAfter.ControlFlags -band [Security.AccessControl.ControlFlags]::DiscretionaryAclProtected) -eq 0) 'The long-path file''s owner or inheritance changed'
        Assert-Repair ([Text.Encoding]::ASCII.GetString([PermissionRepairFixture]::ReadBytes($script:LongFile)) -ceq "L`n") 'The long-path file''s content changed'
        $longBackup = @($longBackups | Where-Object { (Split-Path -Leaf $_).StartsWith('.gesher-file-dacl-') })
        Assert-Repair ($longBackup.Count -eq 1 -and (Split-Path -Parent $longBackup[0]) -ceq $longProfile -and
            [IO.File]::ReadAllText($longBackup[0]).Contains("Path: $($script:LongFile)`r`n") -and (Test-InheritedGrant (Get-BackupSddl $longBackup[0]))) 'The long-path file''s backup is missing, outside its directory or without its path and grant'
        Assert-Repair (@(Get-DesktopEntries (Get-Acl -LiteralPath $longProfile).Sddl).Count -eq 0) 'The profile directory holding the long-path file kept the grant'
    } finally { $longObserver.Dispose() }
    [PermissionRepairFixture]::Delete($script:LongFile)
    # A directory directly in a directory to repair that inherited the grant
    # (one the broker did not create: the broker's own are protected).
    $inheritedChild = New-StateChain 'state-inherited-child' $stateHealthy $stateHealthy @{ $profileA = $stateGranted }
    $inheritedChildPath = Get-StatePath $inheritedChild $desktop, $profileA, 'data-conflict-recovery'
    [void][IO.Directory]::CreateDirectory($inheritedChildPath)
    Assert-Repair (@(Get-DesktopEntries (Get-Acl -LiteralPath $inheritedChildPath).Sddl | Where-Object {
        # AceFlags is a byte enum: -band on it throws in Windows PowerShell 5.1.
        ([int]$_.AceFlags -band [int][Security.AccessControl.AceFlags]::Inherited) -ne 0 -and $_.AccessMask -eq 0x1f01ff }).Count -eq 1) 'The fixture directory did not inherit the grant'
    Assert-StateRefused $inheritedChild 2 11 ((Get-ChainPaths $inheritedChild) + @($inheritedChildPath))
    # A directory there that the desktop user owns (only the desktop user,
    # while the grant was there, could have created it), whatever its DACL.
    $userChild = New-StateChain 'state-user-child' $stateHealthy $stateHealthy @{ $profileA = $stateGranted }
    $userChildPath = Get-StatePath $userChild $desktop, $profileA, 'cache'
    [PermissionRepairFixture]::Directory($userChildPath, "O:${desktop}G:SYD:P$basic")
    Assert-StateRefused $userChild 2 11 ((Get-ChainPaths $userChild) + @($userChildPath))
    # At most 4096 entries directly in a directory to repair: 4097 are
    # refused before anything changes, and 4096 are checked and kept (their
    # own protected permissions give the desktop user nothing).
    $manyEntries = New-StateChain 'state-4097-entries' $stateGranted
    $manyRoot = Get-StatePath $manyEntries
    [PermissionRepairFixture]::Files($manyRoot, 4097, 'O:SYG:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)')
    Assert-StateRefused $manyEntries 0 11 @($manyRoot)
    [IO.File]::Delete((Join-Path $manyRoot '000'))
    Assert-Repair (@(Get-DesktopEntries (Get-Acl -LiteralPath $manyRoot).Sddl).Count -eq 1) 'The fixture directory with 4096 entries does not carry the grant'
    Assert-Repair (@(([GesherPermissionRepair]::RepairInstallationStateAtAnchor($manyEntries, $desktop, 0)) -split '; ').Count -eq 1) 'A directory with 4096 entries was not repaired'
    Assert-Repair (@(Get-DesktopEntries (Get-Acl -LiteralPath $manyRoot).Sddl).Count -eq 0 -and @(Get-ChildItem -LiteralPath $manyRoot -Force).Count -eq 4097) 'The directory with 4096 entries kept the grant or lost an entry'
    # The check after the last change: any entry that the check before the
    # first change would refuse or change (the desktop user could still add or
    # replace entries until its directory was repaired) is found, and the
    # repair is then reported unfinished; Gesher's own entries are not.
    $verify = New-StateChain 'state-verify' $stateHealthy
    $verifyRoot = Get-StatePath $verify
    New-StateFile (Join-Path $verifyRoot 'documents-drive') "O:SYG:SYD:AI(A;ID;FA;;;SY)(A;ID;FA;;;BA)"
    # As the broker protects its journals (Administrators included: the
    # helper opens each entry for READ_CONTROL without backup intent).
    New-StateFile (Join-Path $verifyRoot 'journal') "O:SYG:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;$runtime)(A;;FA;;;$package)(A;;RC;;;OW)"
    [PermissionRepairFixture]::Directory((Join-Path $verifyRoot 'data-conflict-recovery'), 'O:BAG:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)')
    function Get-Unrepaired([int] $Limit = 4096) {
        $held = [PermissionRepairFixture]::Pin([GesherPermissionRepair], $verifyRoot, $true)
        try { return @([PermissionRepairFixture]::Unrepaired([GesherPermissionRepair], $held, $verifyRoot, $desktop, $Limit, $true)) }
        finally { $held.Dispose() }
    }
    $own = @(Get-Unrepaired)
    Assert-Repair ($own.Count -eq 0) ("The check after the repair found one of Gesher's own entries: " + (@($own | ForEach-Object {
        if (Test-Path -LiteralPath $_) { $_ + ' ' + (Get-Acl -LiteralPath $_).Sddl } else { $_ } }) -join '; '))
    $lateFile = Join-Path $verifyRoot 'revoked.late'
    New-StateFile $lateFile $fileInherited
    $lateOwned = Join-Path $verifyRoot 'owned'
    New-StateFile $lateOwned "O:${desktop}G:SYD:P(A;;FA;;;$desktop)"
    $lateDirectory = Join-Path $verifyRoot 'late-directory'
    [PermissionRepairFixture]::Directory($lateDirectory, "O:${desktop}G:SYD:P$basic")
    # No entry for the desktop user, but access for another trustee.
    $lateOther = Join-Path $verifyRoot 'late-other'
    New-StateFile $lateOther "O:SYG:SYD:AI(A;;FR;;;BU)(A;ID;FA;;;SY)(A;ID;FA;;;BA)"
    $lateLink = Join-Path $verifyRoot 'late-link'
    $null = New-Item -ItemType Junction -Path $lateLink -Target $fixture
    try {
        $late = Get-Unrepaired
        Assert-Repair ($late.Count -eq 5 -and @($lateFile, $lateOwned, $lateDirectory, $lateOther, $lateLink | Where-Object { $late -ccontains $_ }).Count -eq 5) "The check after the repair did not find each late entry: $($late -join ', ')"
        Assert-Repair (@(Get-Unrepaired 3).Count -eq 1) 'The check after the repair accepted more entries than its limit'
    } finally { (Get-Item -LiteralPath $lateLink -Force).Delete() }
    # A file with a second hard link, and a file or directory that is a link: refused as a link.
    $linkSource = Join-Path $stateBase 'ls.txt'
    [IO.File]::WriteAllText($linkSource, 'outside')
    $hardLinked = New-StateChain 'state-file-hard-link' $stateHealthy $stateHealthy @{ $profileA = $stateGranted }
    $hardLinkedFile = Get-StatePath $hardLinked $desktop, $profileA, 'documents-drive'
    New-StateFile $hardLinkedFile $fileInherited "C`n"
    $null = New-Item -ItemType HardLink -Path (Join-Path $stateBase 'sn') -Target $hardLinkedFile
    Assert-StateRefused $hardLinked 2 12 ((Get-ChainPaths $hardLinked) + @($hardLinkedFile))
    $symbolic = New-StateChain 'state-file-symbolic-link' $stateHealthy $stateHealthy @{ $profileA = $stateGranted }
    $symbolicLink = Get-StatePath $symbolic $desktop, $profileA, 'documents-drive'
    $null = New-Item -ItemType SymbolicLink -Path $symbolicLink -Target $linkSource
    $linkSourceBefore = (Get-Acl -LiteralPath $linkSource).Sddl
    Assert-StateRefused $symbolic 2 12 ((Get-ChainPaths $symbolic) + @($linkSource))
    Assert-Repair ((Get-Acl -LiteralPath $linkSource).Sddl -ceq $linkSourceBefore -and [IO.File]::ReadAllText($linkSource) -ceq 'outside') 'A file was changed through a link'
    $junctioned = New-StateChain 'state-child-junction' $stateHealthy $stateHealthy @{ $profileA = $stateGranted }
    $junctionTarget = Join-Path $stateBase 'jt'
    [void][IO.Directory]::CreateDirectory($junctionTarget)
    $childJunction = Get-StatePath $junctioned $desktop, $profileA, 'data-conflict-recovery'
    $null = New-Item -ItemType Junction -Path $childJunction -Target $junctionTarget
    try {
        Assert-StateRefused $junctioned 2 12 ((Get-ChainPaths $junctioned) + @($junctionTarget))
    } finally { (Get-Item -LiteralPath $childJunction -Force).Delete() }
    # Links: a profile directory, the desktop user's directory or installation-state itself.
    $linkTarget = New-StateChain 'state-link-target' $stateGranted $stateGranted @{ $profileA = $stateGranted }
    $linkedProfile = New-StateChain 'state-linked-profile' $stateGranted $stateGranted
    $profileLink = Get-StatePath $linkedProfile $desktop, $profileA
    $null = New-Item -ItemType Junction -Path $profileLink -Target (Get-StatePath $linkTarget $desktop, $profileA)
    try {
        Assert-StateRefused $linkedProfile 0 12 @((Get-StatePath $linkedProfile), (Get-StatePath $linkedProfile $desktop), (Get-StatePath $linkTarget $desktop, $profileA))
    } finally { (Get-Item -LiteralPath $profileLink -Force).Delete() }
    $linkedOwner = New-StateChain 'state-linked-owner' $stateGranted
    $ownerLink = Get-StatePath $linkedOwner $desktop
    $null = New-Item -ItemType Junction -Path $ownerLink -Target (Get-StatePath $linkTarget $desktop)
    try {
        Assert-StateRefused $linkedOwner 0 12 @((Get-StatePath $linkedOwner), (Get-StatePath $linkTarget $desktop))
    } finally { (Get-Item -LiteralPath $ownerLink -Force).Delete() }
    $linkedState = Join-Path $stateBase 'lr'
    [void][IO.Directory]::CreateDirectory((Join-Path $linkedState 'Gesher Raw USB Broker'))
    $stateLink = Get-StatePath $linkedState
    $null = New-Item -ItemType Junction -Path $stateLink -Target (Get-StatePath $linkTarget)
    try {
        Assert-StateRefused $linkedState 0 12 @((Get-StatePath $linkTarget), (Get-StatePath $linkTarget $desktop))
    } finally { (Get-Item -LiteralPath $stateLink -Force).Delete() }
    Assert-Repair (@(Get-DesktopEntries (Get-Acl -LiteralPath (Get-StatePath $linkTarget)).Sddl).Count -eq 1) 'A linked installation-state chain was repaired through its link'
    Write-Output 'Installation-state repair: the chain''s exact grants and their inherited copies on files removed in one run; healthy and unrelated directories, protected files, owners, profile names, refusals and links passed.'
    # The desktop user's profile roots (Gesher Protected Android\<SID>\desktop-<hash>,
    # startup stage data.desktop-private-root.validate, issue #868). The broker
    # creates each with SYSTEM and Administrators, gives the runtime and the
    # device's system server inheritable full control there, and keeps only
    # protected directories in it (data, stage, logs, tmp, retired-app-state),
    # where the inherited copies Continue propagates stop. One run removes the
    # Explorer grant from every profile root that carries it, keeps every other
    # entry, and changes nothing directly in or below them. These sit in the
    # short directory too: a backup in a profile root would pass MAX_PATH below TEMP.
    $privateHealthy = "O:SYG:SYD:P$basic(A;OICI;FA;;;$runtime)(A;OICI;FA;;;$package)"
    $privateGranted = "$privateHealthy$explorer"
    function Get-PrivatePath([string] $Anchor, [string[]] $Leaves = @()) {
        $path = Join-Path (Join-Path $Anchor 'Gesher Protected Android') $desktop
        foreach ($leaf in $Leaves) { $path = Join-Path $path $leaf }
        return $path
    }
    $script:PrivateAnchors = 0
    function New-PrivateRoots([string] $Name, [hashtable] $Profiles = @{}, [switch] $NoOwner) {
        $script:PrivateAnchors++
        $anchor = Join-Path $stateBase ('p{0:x2}' -f $script:PrivateAnchors)
        $script:StateNames[$anchor] = $Name
        [void][IO.Directory]::CreateDirectory($anchor)
        [PermissionRepairFixture]::Directory((Join-Path $anchor 'Gesher Protected Android'), "O:SYG:SYD:P$basic$runtimeAce")
        if (-not $NoOwner) {
            # As the broker leaves the desktop user's directory: SYSTEM-owned, protected,
            # SYSTEM and Administrators full control, the runtime's traverse grant (no
            # listing for anyone else). The helper lists it with FILE_LIST_DIRECTORY,
            # which only that Administrators entry grants it.
            [PermissionRepairFixture]::Directory((Get-PrivatePath $anchor), "O:SYG:SYD:P$basic(A;;0x1000a0;;;$runtime)")
            foreach ($leaf in $Profiles.Keys) { [PermissionRepairFixture]::Directory((Get-PrivatePath $anchor $leaf), $Profiles[$leaf]) }
        }
        return $anchor
    }
    function Assert-PrivateRefused([string] $Anchor, [int] $Exit, [string[]] $Paths, [string] $Reason = $null) {
        $before = Get-StateState $Paths
        $code = $null
        $message = $null
        try { [void][GesherPermissionRepair]::RepairPrivateRootAtAnchor($Anchor, $desktop, $runtime) }
        catch { $code = Get-GesherRepairFailureExit $_.Exception; $message = $_.Exception.GetBaseException().Message }
        $case = $script:StateNames[$Anchor]
        Assert-Repair ($code -eq $Exit) "Unsafe profile-root fixture $case was not refused as $Exit (got $($code): $message); before: $before"
        if ($Reason) { Assert-Repair ($message -like "*$Reason*") "Profile-root fixture $case was refused for another reason: $message" }
        Assert-Repair ((Get-StateState $Paths) -ceq $before) "A refused profile-root repair ($case) changed security or created files"
    }
    $privateAnchor = New-PrivateRoots 'private-roots' @{ $profileA = $privateGranted; $profileB = $privateHealthy }
    $privateRoot = Get-PrivatePath $privateAnchor $profileA
    $privateOther = Get-PrivatePath $privateAnchor $profileB
    $privateKept = @{}
    foreach ($leaf in 'data', 'stage', 'tmp') {
        $privateKept[$leaf] = Join-Path $privateRoot $leaf
        [PermissionRepairFixture]::Directory($privateKept[$leaf], $privateHealthy)
    }
    # Continue on logs itself: its own explicit grant is left for its own startup stage.
    $privateKept['logs'] = Join-Path $privateRoot 'logs'
    [PermissionRepairFixture]::Directory($privateKept['logs'], "$privateHealthy$explorer")
    $privateKept['retired-app-state'] = Join-Path $privateRoot 'retired-app-state'
    [PermissionRepairFixture]::Directory($privateKept['retired-app-state'], "O:SYG:SYD:P$basic")
    # Application data below data inherits data's permissions, never the profile root's.
    $privateKept['app'] = Join-Path $privateKept['data'] 'app'
    [void][IO.Directory]::CreateDirectory($privateKept['app'])
    $privateKept['apk'] = Join-Path $privateKept['app'] 'base.apk'
    [IO.File]::WriteAllText($privateKept['apk'], 'APK')
    # A backup an earlier repair left (owned by Administrators, protected).
    $privateKept['note'] = Join-Path $privateRoot '.gesher-root-dacl-0123.txt'
    New-StateFile $privateKept['note'] 'O:BAG:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;RC;;;OW)' 'B'
    $privateObservers = @{}
    $privateBefore = @{}
    try {
        foreach ($key in $privateKept.Keys) {
            $privateObservers[$key] = [PermissionRepairFixture]::Observe($privateKept[$key])
            $privateBefore[$key] = [PermissionRepairFixture]::Snapshot($privateObservers[$key])
        }
        Assert-Repair (@(Get-DesktopEntries (Get-Acl -LiteralPath $privateKept['apk']).Sddl).Count -eq 0) 'The application file fixture inherited the grant'
        $privateRootBefore = Get-NativeSecurity $privateRoot
        $privateOtherBefore = Get-StateState @($privateOther)
        $privateBackups = @(([GesherPermissionRepair]::RepairPrivateRootAtAnchor($privateAnchor, $desktop, $runtime)) -split '; ')
        Assert-Repair ($privateBackups.Count -eq 1) "Expected one backup in the repaired profile root, got $($privateBackups.Count): $($privateBackups -join ', ')"
        Assert-RootBackup $privateBackups[0] $privateRoot $privateRootBefore 'profile-root'
        Assert-Repair ((Get-Acl -LiteralPath $privateBackups[0]).GetOwner([Security.Principal.SecurityIdentifier]).Value -eq 'S-1-5-32-544') 'The profile-root backup is not owned by Administrators'
        $privateAcl = Get-Acl -LiteralPath $privateRoot
        $privateAces = @(([Security.AccessControl.RawSecurityDescriptor]::new($privateAcl.Sddl)).DiscretionaryAcl)
        Assert-Repair ($privateAces.Count -eq 4 -and @($privateAces | Where-Object { $_ -is [Security.AccessControl.CommonAce] -and
            $_.AceQualifier -eq [Security.AccessControl.AceQualifier]::AccessAllowed -and $_.AccessMask -eq 0x1f01ff -and
            # AceFlags is a byte enum: -bor on it throws in Windows PowerShell 5.1.
            [int]$_.AceFlags -eq ([int][Security.AccessControl.AceFlags]::ObjectInherit + [int][Security.AccessControl.AceFlags]::ContainerInherit) -and
            $_.SecurityIdentifier.Value -in @('S-1-5-18', 'S-1-5-32-544', $runtime, $package) }).Count -eq 4) "The Explorer grant remains, or another entry changed, on the profile root: $($privateAcl.Sddl)"
        Assert-Repair ($privateAcl.AreAccessRulesProtected -and $privateAcl.GetOwner([Security.Principal.SecurityIdentifier]).Value -eq 'S-1-5-18') 'The profile root''s boundary or owner changed'
        Assert-Repair ((Get-StateState @($privateOther)) -ceq $privateOtherBefore) 'A profile root without the grant was changed'
        foreach ($key in $privateKept.Keys) {
            Assert-RawUnchanged $privateBefore[$key] ([PermissionRepairFixture]::Snapshot($privateObservers[$key])) "Profile-root entry $key"
        }
        Assert-Repair ([IO.File]::ReadAllText($privateKept['apk']) -ceq 'APK') 'Application data changed'
    } finally { foreach ($observer in $privateObservers.Values) { $observer.Dispose() } }
    # A second run finds no profile root with the grant and changes nothing.
    Assert-PrivateRefused $privateAnchor 11 @($privateRoot, $privateOther, $privateKept['data'], $privateKept['logs']) 'No desktop profile directory carries'
    # An Administrators owner is accepted, as the broker accepts it, and stays the owner;
    # OWNER RIGHTS limited to read control and an entry without inheritance are kept.
    $privateAdmin = New-PrivateRoots 'private-admin-owner' @{ $profileA = "O:BAG:SYD:P$basic(A;OICI;FA;;;$runtime)(A;;0x1200a9;;;$package)(A;OICI;RC;;;OW)$explorer" }
    Assert-Repair (@(([GesherPermissionRepair]::RepairPrivateRootAtAnchor($privateAdmin, $desktop, $runtime)) -split '; ').Count -eq 1) 'An Administrators-owned profile root was not repaired'
    $privateAdminAcl = Get-Acl -LiteralPath (Get-PrivatePath $privateAdmin $profileA)
    Assert-Repair ($privateAdminAcl.GetOwner([Security.Principal.SecurityIdentifier]).Value -eq 'S-1-5-32-544' -and @(Get-DesktopEntries $privateAdminAcl.Sddl).Count -eq 0 -and
        @(([Security.AccessControl.RawSecurityDescriptor]::new($privateAdminAcl.Sddl)).DiscretionaryAcl).Count -eq 5) "An Administrators-owned profile root kept the grant, lost an entry or changed owner: $($privateAdminAcl.Sddl)"
    # Not applicable: no profile root, no desktop user's directory, or only names that are not profile names.
    $privateNone = New-PrivateRoots 'private-no-profile'
    Assert-PrivateRefused $privateNone 10 @((Get-PrivatePath $privateNone))
    $privateNoOwner = New-PrivateRoots 'private-no-owner' -NoOwner
    Assert-PrivateRefused $privateNoOwner 10 @((Join-Path $privateNoOwner 'Gesher Protected Android'))
    Assert-Repair (-not (Test-Path -LiteralPath (Get-PrivatePath $privateNoOwner))) 'The profile-root repair created a directory'
    $privateIgnored = New-PrivateRoots 'private-ignored-names' @{ ('desktop-' + ('A' * 64)) = $privateGranted; ('desktop-' + ('0' * 63)) = $privateGranted }
    Assert-PrivateRefused $privateIgnored 10 @((Get-PrivatePath $privateIgnored), (Get-PrivatePath $privateIgnored ('desktop-' + ('A' * 64))), (Get-PrivatePath $privateIgnored ('desktop-' + ('0' * 63))))
    # Refusals of a profile root: every profile root is validated before the first change,
    # so a refused one beside one to repair leaves both as they are.
    $privateRefusals = @(
        @{ Name = 'private-unknown-trustee'; Sddl = "$privateGranted(A;;FR;;;BU)" },
        @{ Name = 'private-capability'; Sddl = "$privateGranted(A;OICI;FA;;;S-1-15-3-1)" },
        @{ Name = 'private-other-user'; Sddl = "$privateGranted(A;OICI;FA;;;S-1-5-21-1-2-3-1001)" },
        @{ Name = 'private-unexpected-rights'; Sddl = "$privateHealthy(A;OICI;FR;;;$desktop)" },
        @{ Name = 'private-unexpected-flags'; Sddl = "$privateHealthy(A;;FA;;;$desktop)" },
        @{ Name = 'private-two-grants'; Sddl = "$privateGranted(A;;FR;;;$desktop)" },
        @{ Name = 'private-deny'; Sddl = "$privateGranted(D;;FA;;;S-1-5-21-1-2-3-1001)" },
        @{ Name = 'private-inherit-only-runtime'; Sddl = "O:SYG:SYD:P$basic(A;OICIIO;FA;;;$runtime)$explorer" },
        @{ Name = 'private-broad-owner-rights'; Sddl = "$privateGranted(A;;FA;;;OW)" },
        @{ Name = 'private-no-administrators'; Sddl = "O:SYG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;$runtime)$explorer" },
        @{ Name = 'private-wrong-owner'; Sddl = "O:${desktop}G:SYD:P$basic(A;OICI;FA;;;$runtime)$explorer" })
    foreach ($case in $privateRefusals) {
        $refusedAnchor = New-PrivateRoots $case.Name @{ $profileA = $privateGranted; $profileB = $case.Sddl }
        Assert-PrivateRefused $refusedAnchor 11 @((Get-PrivatePath $refusedAnchor $profileA), (Get-PrivatePath $refusedAnchor $profileB))
    }
    # Inheritance turned back on, as File Explorer's "Enable inheritance" does
    # (see state-unprotected): refused for its unprotected DACL.
    $privateUnprotected = New-PrivateRoots 'private-unprotected' @{ $profileA = $privateGranted }
    $setAcl = [Security.AccessControl.DirectorySecurity]::new()
    $setAcl.SetAccessRuleProtection($false, $false)
    foreach ($sid in 'S-1-5-18', 'S-1-5-32-544', $runtime, $desktop) {
        $setAcl.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new(
            [Security.Principal.SecurityIdentifier]::new($sid), 'FullControl', 'ContainerInherit,ObjectInherit', 'None', 'Allow'))
    }
    Set-Acl -LiteralPath (Get-PrivatePath $privateUnprotected $profileA) -AclObject $setAcl
    $setAcl = Get-Acl -LiteralPath (Get-PrivatePath $privateUnprotected $profileA)
    Assert-Repair (-not $setAcl.AreAccessRulesProtected -and @(Get-DesktopEntries $setAcl.Sddl).Count -eq 1) "Fixture private-unprotected is not an unprotected profile root with the grant: $($setAcl.Sddl)"
    Assert-PrivateRefused $privateUnprotected 11 @((Get-PrivatePath $privateUnprotected $profileA)) 'owned protected DACL'
    # Refusals for what is directly in a profile root to repair: Continue's
    # inherited copies below it would not be undone, so nothing changes.
    $privateEntryRefusals = @(
        # A directory without a protected DACL (not one Gesher creates there) inherited the grant.
        @{ Name = 'private-inherited-directory'; Leaf = 'data'; Directory = $true; Sddl = $null },
        @{ Name = 'private-user-directory'; Leaf = 'cache'; Directory = $true; Sddl = "O:${desktop}G:SYD:P$basic" },
        @{ Name = 'private-inherited-file'; Leaf = 'note'; Directory = $false;
            Sddl = "O:SYG:SYD:AI(A;ID;FA;;;SY)(A;ID;FA;;;BA)(A;ID;FA;;;$runtime)(A;ID;FA;;;$package)(A;ID;FA;;;$desktop)" },
        @{ Name = 'private-explicit-file'; Leaf = 'note'; Directory = $false; Sddl = "O:SYG:SYD:P(A;;FA;;;SY)(A;;FR;;;$desktop)" },
        @{ Name = 'private-user-file'; Leaf = 'note'; Directory = $false; Sddl = "O:${desktop}G:SYD:P(A;;FA;;;SY)" },
        @{ Name = 'private-other-file'; Leaf = 'note'; Directory = $false; Sddl = 'O:SYG:SYD:P(A;;FA;;;SY)(A;;FR;;;BU)' })
    foreach ($case in $privateEntryRefusals) {
        $entryAnchor = New-PrivateRoots $case.Name @{ $profileA = $privateGranted }
        $entry = Get-PrivatePath $entryAnchor $profileA, $case.Leaf
        if ($case.Directory -and $null -eq $case.Sddl) {
            [void][IO.Directory]::CreateDirectory($entry)
            Assert-Repair (@(Get-DesktopEntries (Get-Acl -LiteralPath $entry).Sddl | Where-Object {
                ([int]$_.AceFlags -band [int][Security.AccessControl.AceFlags]::Inherited) -ne 0 }).Count -eq 1) "Fixture $($case.Name) did not inherit the grant"
        } elseif ($case.Directory) { [PermissionRepairFixture]::Directory($entry, $case.Sddl) }
        else { New-StateFile $entry $case.Sddl 'N' }
        Assert-PrivateRefused $entryAnchor 11 @((Get-PrivatePath $entryAnchor $profileA), $entry)
    }
    # Links: in a profile root (a junction, a file with a second hard link), a profile root and the desktop user's directory.
    $privateJunction = New-PrivateRoots 'private-child-junction' @{ $profileA = $privateGranted }
    $privateJunctionTarget = Join-Path $stateBase 'pj'
    [void][IO.Directory]::CreateDirectory($privateJunctionTarget)
    $privateChildJunction = Get-PrivatePath $privateJunction $profileA, 'data'
    $null = New-Item -ItemType Junction -Path $privateChildJunction -Target $privateJunctionTarget
    try { Assert-PrivateRefused $privateJunction 12 @((Get-PrivatePath $privateJunction $profileA), $privateJunctionTarget) }
    finally { (Get-Item -LiteralPath $privateChildJunction -Force).Delete() }
    $privateHardLinked = New-PrivateRoots 'private-hard-link' @{ $profileA = $privateGranted }
    $privateHardFile = Get-PrivatePath $privateHardLinked $profileA, 'note'
    New-StateFile $privateHardFile 'O:SYG:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)' 'N'
    $null = New-Item -ItemType HardLink -Path (Join-Path $stateBase 'ph') -Target $privateHardFile
    Assert-PrivateRefused $privateHardLinked 12 @((Get-PrivatePath $privateHardLinked $profileA), $privateHardFile)
    $privateLinkTarget = New-PrivateRoots 'private-link-target' @{ $profileA = $privateGranted }
    $privateLinkedProfile = New-PrivateRoots 'private-linked-profile'
    $privateProfileLink = Get-PrivatePath $privateLinkedProfile $profileA
    $null = New-Item -ItemType Junction -Path $privateProfileLink -Target (Get-PrivatePath $privateLinkTarget $profileA)
    try { Assert-PrivateRefused $privateLinkedProfile 12 @((Get-PrivatePath $privateLinkTarget $profileA)) }
    finally { (Get-Item -LiteralPath $privateProfileLink -Force).Delete() }
    $privateLinkedOwner = New-PrivateRoots 'private-linked-owner' -NoOwner
    $privateOwnerLink = Get-PrivatePath $privateLinkedOwner
    $null = New-Item -ItemType Junction -Path $privateOwnerLink -Target (Get-PrivatePath $privateLinkTarget)
    try { Assert-PrivateRefused $privateLinkedOwner 12 @((Get-PrivatePath $privateLinkTarget $profileA)) }
    finally { (Get-Item -LiteralPath $privateOwnerLink -Force).Delete() }
    Assert-Repair (@(Get-DesktopEntries (Get-Acl -LiteralPath (Get-PrivatePath $privateLinkTarget $profileA)).Sddl).Count -eq 1) 'A linked profile root was repaired through its link'
    # The check after the last change, without repairFiles: Gesher's own
    # entries are kept; an entry the desktop user added or replaced meanwhile is found.
    $privateVerify = New-PrivateRoots 'private-verify' @{ $profileA = $privateHealthy }
    $privateVerifyRoot = Get-PrivatePath $privateVerify $profileA
    [PermissionRepairFixture]::Directory((Join-Path $privateVerifyRoot 'data'), $privateHealthy)
    New-StateFile (Join-Path $privateVerifyRoot '.gesher-root-dacl-0123.txt') 'O:BAG:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;RC;;;OW)'
    function Get-PrivateUnrepaired {
        $held = [PermissionRepairFixture]::Pin([GesherPermissionRepair], $privateVerifyRoot, $true)
        try { return @([PermissionRepairFixture]::Unrepaired([GesherPermissionRepair], $held, $privateVerifyRoot, $desktop, 4096, $false)) }
        finally { $held.Dispose() }
    }
    $privateOwn = @(Get-PrivateUnrepaired)
    Assert-Repair ($privateOwn.Count -eq 0) "The check after the profile-root repair found one of Gesher's own entries: $($privateOwn -join ', ')"
    $privateLateFile = Join-Path $privateVerifyRoot 'late-file'
    New-StateFile $privateLateFile "O:SYG:SYD:AI(A;ID;FA;;;SY)(A;ID;FA;;;BA)(A;ID;FA;;;$desktop)"
    $privateLateDirectory = Join-Path $privateVerifyRoot 'late-directory'
    [PermissionRepairFixture]::Directory($privateLateDirectory, "O:${desktop}G:SYD:P$basic")
    $privateLate = @(Get-PrivateUnrepaired)
    Assert-Repair ($privateLate.Count -eq 2 -and $privateLate -ccontains $privateLateFile -and $privateLate -ccontains $privateLateDirectory) "The check after the profile-root repair did not find each late entry: $($privateLate -join ', ')"
    Write-Output 'Profile-root repair: the exact grants removed in one run; the runtime and package entries, the protected directories in them, application data, other profile roots, refusals and links passed.'
    # The logs folder below a profile root (data.protected-directories.validate
    # with protected_directory=logs, issue #868): File Explorer's Continue there,
    # as when the device's logs are opened in Explorer level by level. The broker
    # validates it as it validates the profile root, and the log files in it
    # inherit its permissions, so each one got an inherited copy of the grant.
    # One run removes the grant from every logs folder that carries it and that
    # copy from the files directly in it, keeping every other entry.
    $logInherited = "(A;ID;FA;;;SY)(A;ID;FA;;;BA)(A;ID;FA;;;$runtime)(A;ID;FA;;;$package)"
    $logGrant = "(A;ID;FA;;;$desktop)"
    $script:LogsAnchors = 0
    # $Logs maps each profile directory to its logs folder's SDDL ('' for a profile without logs).
    function New-LogsRoots([string] $Name, [hashtable] $Logs = @{}) {
        $script:LogsAnchors++
        $anchor = Join-Path $stateBase ('l{0:x2}' -f $script:LogsAnchors)
        $script:StateNames[$anchor] = $Name
        [void][IO.Directory]::CreateDirectory($anchor)
        [PermissionRepairFixture]::Directory((Join-Path $anchor 'Gesher Protected Android'), "O:SYG:SYD:P$basic$runtimeAce")
        [PermissionRepairFixture]::Directory((Get-PrivatePath $anchor), "O:SYG:SYD:P$basic(A;;0x1000a0;;;$runtime)")
        foreach ($leaf in $Logs.Keys) {
            [PermissionRepairFixture]::Directory((Get-PrivatePath $anchor $leaf), $privateHealthy)
            if ($Logs[$leaf]) { [PermissionRepairFixture]::Directory((Get-PrivatePath $anchor $leaf, 'logs'), $Logs[$leaf]) }
        }
        return $anchor
    }
    function Assert-LogsRefused([string] $Anchor, [int] $Exit, [string[]] $Paths, [string] $Reason = $null) {
        $before = Get-StateState $Paths
        $code = $null
        $message = $null
        try { [void][GesherPermissionRepair]::RepairLogsAtAnchor($Anchor, $desktop, $runtime) }
        catch { $code = Get-GesherRepairFailureExit $_.Exception; $message = $_.Exception.GetBaseException().Message }
        $case = $script:StateNames[$Anchor]
        Assert-Repair ($code -eq $Exit) "Unsafe logs fixture $case was not refused as $Exit (got $($code): $message); before: $before"
        if ($Reason) { Assert-Repair ($message -like "*$Reason*") "Logs fixture $case was refused for another reason: $message" }
        Assert-Repair ((Get-StateState $Paths) -ceq $before) "A refused logs repair ($case) changed security or created files"
    }
    # Each entry's binary form, in native order, without the desktop user's entries.
    function Get-OtherAceForms($Security) {
        $acl = (ConvertTo-Descriptor $Security).DiscretionaryAcl
        return @($acl | Where-Object { -not ($_ -is [Security.AccessControl.KnownAce] -and $_.SecurityIdentifier.Value -eq $desktop) } | ForEach-Object {
            $bytes = [byte[]]::new($_.BinaryLength); $_.GetBinaryForm($bytes, 0); [Convert]::ToBase64String($bytes) })
    }
    $logsAnchor = New-LogsRoots 'logs' @{ $profileA = $privateGranted; $profileB = $privateHealthy }
    $logsRoot = Get-PrivatePath $logsAnchor $profileA, 'logs'
    # The device's own logs, created with the folder's inherited permissions: one
    # the broker created, the .logcat with the broker's explicit read/write entry
    # for its process's package (MakeLogs), one the device created (owned by the
    # protected runtime), one an earlier grant on the folder gave explicit
    # entries (container::Grant), owned by Administrators, and the .logcat of an
    # app that runs without isolation, with the broker's explicit read/write
    # entry for the desktop user (StartEntry), which goes with the grant's copy.
    $logcatDesktop = "(A;;0x12019f;;;$desktop)"
    $unisolatedLogcat = 'com.example.app.0.logcat'
    $logsFiles = [ordered]@{
        'system_server.log' = "O:SYG:SYD:AI$logInherited$logGrant"
        'system_server.logcat' = "O:SYG:SYD:AI(A;;0x12019f;;;$package)$logInherited$logGrant"
        'ready' = "O:${runtime}G:SYD:AI$logInherited$logGrant"
        'dexopt.log' = "O:BAG:SYD:AI(A;;FA;;;$runtime)(A;;FA;;;$package)$logInherited$logGrant"
        $unisolatedLogcat = "O:SYG:SYD:AI$logcatDesktop$logInherited$logGrant" }
    foreach ($leaf in $logsFiles.Keys) { New-StateFile (Join-Path $logsRoot $leaf) $logsFiles[$leaf] $leaf }
    # Left as they are: the protected transport note, a log without the grant,
    # the profile root above and another profile's logs folder without the grant.
    $logsKept = @{ 'transport' = (Join-Path $logsRoot 'abstract-transport.log'); 'plain' = (Join-Path $logsRoot 'com.example.app.log')
        'profile' = (Get-PrivatePath $logsAnchor $profileA); 'other' = (Get-PrivatePath $logsAnchor $profileB, 'logs') }
    New-StateFile $logsKept['transport'] 'O:SYG:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)' 'T'
    New-StateFile $logsKept['plain'] "O:SYG:SYD:AI$logInherited" 'P'
    $logsObservers = @{}
    $logsKeptBefore = @{}
    try {
        foreach ($key in $logsKept.Keys) {
            $logsObservers[$key] = [PermissionRepairFixture]::Observe($logsKept[$key])
            $logsKeptBefore[$key] = [PermissionRepairFixture]::Snapshot($logsObservers[$key])
        }
        $logsRootBefore = Get-NativeSecurity $logsRoot
        $logsFilesBefore = @{}
        foreach ($leaf in $logsFiles.Keys) { $logsFilesBefore[$leaf] = Get-NativeSecurity (Join-Path $logsRoot $leaf) }
        $logsBackups = @(([GesherPermissionRepair]::RepairLogsAtAnchor($logsAnchor, $desktop, $runtime)) -split '; ')
        $logsRootBackups = @($logsBackups | Where-Object { (Split-Path -Leaf $_).StartsWith('.gesher-root-dacl-') })
        Assert-Repair ($logsRootBackups.Count -eq 1 -and $logsBackups.Count -eq 1 + $logsFiles.Count) "Expected one backup for the logs folder and one for each log file, got $($logsBackups -join ', ')"
        Assert-RootBackup $logsRootBackups[0] $logsRoot $logsRootBefore 'logs'
        $logsAcl = Get-Acl -LiteralPath $logsRoot
        Assert-Repair (@(Get-DesktopEntries $logsAcl.Sddl).Count -eq 0 -and
            (@(Get-OtherAceForms (Get-SnapshotDescriptor (Get-NativeSecurity $logsRoot))) -join ',') -ceq (@(Get-OtherAceForms (Get-SnapshotDescriptor $logsRootBefore)) -join ',')) "The Explorer grant remains, or another entry changed, on the logs folder: $($logsAcl.Sddl)"
        Assert-Repair ($logsAcl.AreAccessRulesProtected -and $logsAcl.GetOwner([Security.Principal.SecurityIdentifier]).Value -eq 'S-1-5-18') 'The logs folder''s boundary or owner changed'
        foreach ($leaf in $logsFiles.Keys) {
            $path = Join-Path $logsRoot $leaf
            $before = Get-SnapshotDescriptor $logsFilesBefore[$leaf]
            $after = Get-SnapshotDescriptor (Get-NativeSecurity $path)
            Assert-Repair (@(Get-DesktopEntries $after).Count -eq 0 -and (@(Get-OtherAceForms $after) -join ',') -ceq (@(Get-OtherAceForms $before) -join ',')) "The inherited Explorer grant remains, or another entry changed, on $path"
            Assert-Repair ($after.Owner.Value -eq $before.Owner.Value -and
                ($after.ControlFlags -band [Security.AccessControl.ControlFlags]::DiscretionaryAclProtected) -eq 0) "File owner or inheritance changed on $path"
            Assert-Repair ([IO.File]::ReadAllText($path) -ceq $leaf) "File content changed: $path"
            $backup = @($logsBackups | Where-Object { (Split-Path -Leaf $_).StartsWith('.gesher-file-dacl-') -and [IO.File]::ReadAllText($_).Contains("Path: $path`r`n") })
            Assert-Repair ($backup.Count -eq 1 -and (Split-Path -Parent $backup[0]) -ceq $logsRoot) "File backup missing or outside the logs folder for $path"
            $backupSddl = Get-BackupSddl $backup[0]
            if ($leaf -ceq $unisolatedLogcat) {
                # The backup keeps both of the desktop user's entries that were removed.
                $saved = @(Get-DesktopEntries $backupSddl)
                Assert-Repair ($saved.Count -eq 2 -and @($saved | Where-Object { $_ -is [Security.AccessControl.CommonAce] -and
                        $_.AceQualifier -eq [Security.AccessControl.AceQualifier]::AccessAllowed -and $_.AceFlags -eq [Security.AccessControl.AceFlags]::None -and
                        $_.AccessMask -eq 0x12019f }).Count -eq 1 -and @($saved | Where-Object { $_.AceFlags -eq [Security.AccessControl.AceFlags]::Inherited -and
                        $_.AccessMask -eq 0x1f01ff }).Count -eq 1) "The backup of $path does not hold the broker's read/write entry and the inherited grant"
            } else { Assert-Repair (Test-InheritedGrant $backupSddl) "The file backup for $path is without the inherited grant" }
        }
        foreach ($key in $logsKept.Keys) {
            Assert-RawUnchanged $logsKeptBefore[$key] ([PermissionRepairFixture]::Snapshot($logsObservers[$key])) "Logs entry $key"
        }
    } finally { foreach ($observer in $logsObservers.Values) { $observer.Dispose() } }
    # A second run finds no logs folder with the grant and changes nothing; the backups it finds there are the helper's own.
    Assert-LogsRefused $logsAnchor 11 @($logsRoot, $logsKept['other'], (Join-Path $logsRoot 'system_server.log')) 'No logs folder carries'
    # Not applicable: no profile directory, or no logs folder.
    $logsNone = New-LogsRoots 'logs-no-profile'
    Assert-LogsRefused $logsNone 10 @((Get-PrivatePath $logsNone))
    $logsAbsent = New-LogsRoots 'logs-no-folder' @{ $profileA = '' }
    Assert-LogsRefused $logsAbsent 10 @((Get-PrivatePath $logsAbsent $profileA))
    Assert-Repair (-not (Test-Path -LiteralPath (Get-PrivatePath $logsAbsent $profileA, 'logs'))) 'The logs repair created a logs folder'
    # Refusals of a logs folder: every logs folder is validated before the first
    # change, so a refused one beside one to repair leaves both as they are.
    foreach ($case in @(
            @{ Name = 'logs-unknown-trustee'; Sddl = "$privateGranted(A;;FR;;;BU)" },
            @{ Name = 'logs-other-user'; Sddl = "$privateGranted(A;OICI;FA;;;S-1-5-21-1-2-3-1001)" },
            @{ Name = 'logs-unexpected-flags'; Sddl = "$privateHealthy(A;;FA;;;$desktop)" },
            @{ Name = 'logs-two-grants'; Sddl = "$privateGranted(A;;FR;;;$desktop)" },
            @{ Name = 'logs-wrong-owner'; Sddl = "O:${desktop}G:SYD:P$basic(A;OICI;FA;;;$runtime)$explorer" })) {
        $refusedAnchor = New-LogsRoots $case.Name @{ $profileA = $privateGranted; $profileB = $case.Sddl }
        Assert-LogsRefused $refusedAnchor 11 @((Get-PrivatePath $refusedAnchor $profileA, 'logs'), (Get-PrivatePath $refusedAnchor $profileB, 'logs'))
    }
    # Refusals for what is directly in a logs folder to repair: a file the desktop
    # user owns, or that is owned by anyone but SYSTEM, Administrators or the
    # protected runtime itself (another service, a package); any other entry for
    # the desktop user: the broker's read/write entry on system_server.logcat or
    # on a file that is not a .logcat, two copies of it, another mask, an
    # explicit full-control entry, that entry without the grant's inherited
    # copy, an inherited entry with another mask, two inherited copies, a deny;
    # another trustee, an inherited entry on a protected file, and any folder.
    $notGrant = 'is not the inherited Explorer grant'
    foreach ($case in @(
            @{ Name = 'logs-user-file'; Leaf = 'note.log'; Sddl = "O:${desktop}G:SYD:AI$logInherited$logGrant"; Reason = 'is not owned by' },
            @{ Name = 'logs-service-owner'; Leaf = 'note.log'; Sddl = "O:S-1-5-80-1-2-3-4-5G:SYD:AI$logInherited$logGrant"; Reason = 'is not owned by' },
            @{ Name = 'logs-package-owner'; Leaf = 'note.log'; Sddl = "O:${package}G:SYD:AI$logInherited$logGrant"; Reason = 'is not owned by' },
            @{ Name = 'logs-desktop-system-logcat'; Leaf = 'system_server.logcat'; Sddl = "O:SYG:SYD:AI$logcatDesktop(A;;0x12019f;;;$package)$logInherited$logGrant"; Reason = $notGrant },
            @{ Name = 'logs-desktop-system-logcat-case'; Leaf = 'System_Server.logcat'; Sddl = "O:SYG:SYD:AI$logcatDesktop$logInherited$logGrant"; Reason = $notGrant },
            @{ Name = 'logs-desktop-log'; Leaf = 'com.example.app.0.log'; Sddl = "O:SYG:SYD:AI$logcatDesktop$logInherited$logGrant"; Reason = $notGrant },
            @{ Name = 'logs-desktop-logcat-twice'; Leaf = $unisolatedLogcat; Sddl = "O:SYG:SYD:AI$logcatDesktop$logcatDesktop$logInherited$logGrant"; Reason = $notGrant },
            @{ Name = 'logs-desktop-logcat-mask'; Leaf = $unisolatedLogcat; Sddl = "O:SYG:SYD:AI(A;;FR;;;$desktop)$logInherited$logGrant"; Reason = $notGrant },
            @{ Name = 'logs-desktop-logcat-inheritable'; Leaf = $unisolatedLogcat; Sddl = "O:SYG:SYD:AI(A;OI;0x12019f;;;$desktop)$logInherited$logGrant"; Reason = $notGrant },
            @{ Name = 'logs-desktop-logcat-alone'; Leaf = $unisolatedLogcat; Sddl = "O:SYG:SYD:AI$logcatDesktop$logInherited"; Reason = 'comes without the inherited Explorer grant' },
            @{ Name = 'logs-desktop-explicit-fa'; Leaf = $unisolatedLogcat; Sddl = "O:SYG:SYD:AI$logInherited(A;;FA;;;$desktop)"; Reason = $notGrant },
            @{ Name = 'logs-desktop-inherited-fr'; Leaf = 'note.log'; Sddl = "O:SYG:SYD:AI$logInherited(A;ID;FR;;;$desktop)"; Reason = $notGrant },
            @{ Name = 'logs-desktop-two-grants'; Leaf = 'note.log'; Sddl = "O:SYG:SYD:AI$logInherited$logGrant$logGrant"; Reason = $notGrant },
            @{ Name = 'logs-desktop-deny'; Leaf = 'note.log'; Sddl = "O:SYG:SYD:AI(D;;FW;;;$desktop)$logInherited$logGrant"; Reason = $notGrant },
            @{ Name = 'logs-other-trustee'; Leaf = 'note.log'; Sddl = "O:SYG:SYD:AI$logInherited$logGrant(A;;FR;;;BU)"; Reason = 'Unrecognized trustee' },
            @{ Name = 'logs-other-trustee-kept'; Leaf = 'note.log'; Sddl = "O:SYG:SYD:AI$logInherited(A;;FR;;;BU)"; Reason = 'Unrecognized trustee' },
            @{ Name = 'logs-protected-file'; Leaf = 'note.log'; Sddl = "O:SYG:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)$logGrant"; Reason = 'protected file' },
            @{ Name = 'logs-folder'; Leaf = 'cohost-owner'; Directory = $true; Sddl = "O:SYG:SYD:P$basic"; Reason = 'keeps no folder' })) {
        $entryAnchor = New-LogsRoots $case.Name @{ $profileA = $privateGranted }
        $entryLogs = Get-PrivatePath $entryAnchor $profileA, 'logs'
        $granted = Join-Path $entryLogs 'system_server.log'
        New-StateFile $granted "O:SYG:SYD:AI$logInherited$logGrant" 'S'
        $entry = Join-Path $entryLogs $case.Leaf
        if ($case.Directory) { [PermissionRepairFixture]::Directory($entry, $case.Sddl) } else { New-StateFile $entry $case.Sddl 'N' }
        Assert-LogsRefused $entryAnchor 11 @($entryLogs, $granted, $entry) $case.Reason
    }
    # Links: a junction and a file with a second hard link in a logs folder, and a
    # logs folder that is a junction itself.
    $logsJunction = New-LogsRoots 'logs-child-junction' @{ $profileA = $privateGranted }
    $logsJunctionTarget = Join-Path $stateBase 'lj'
    [void][IO.Directory]::CreateDirectory($logsJunctionTarget)
    $logsChildJunction = Get-PrivatePath $logsJunction $profileA, 'logs', 'linked'
    $null = New-Item -ItemType Junction -Path $logsChildJunction -Target $logsJunctionTarget
    try { Assert-LogsRefused $logsJunction 12 @((Get-PrivatePath $logsJunction $profileA, 'logs'), $logsJunctionTarget) }
    finally { (Get-Item -LiteralPath $logsChildJunction -Force).Delete() }
    $logsHardLinked = New-LogsRoots 'logs-hard-link' @{ $profileA = $privateGranted }
    $logsHardFile = Get-PrivatePath $logsHardLinked $profileA, 'logs', 'system_server.log'
    New-StateFile $logsHardFile "O:SYG:SYD:AI$logInherited$logGrant" 'S'
    $null = New-Item -ItemType HardLink -Path (Join-Path $stateBase 'lh') -Target $logsHardFile
    Assert-LogsRefused $logsHardLinked 12 @((Get-PrivatePath $logsHardLinked $profileA, 'logs'), $logsHardFile)
    $logsLinkTarget = New-LogsRoots 'logs-link-target' @{ $profileA = $privateGranted }
    $logsLinked = New-LogsRoots 'logs-linked-folder' @{ $profileA = '' }
    $logsFolderLink = Get-PrivatePath $logsLinked $profileA, 'logs'
    $null = New-Item -ItemType Junction -Path $logsFolderLink -Target (Get-PrivatePath $logsLinkTarget $profileA, 'logs')
    try { Assert-LogsRefused $logsLinked 12 @((Get-PrivatePath $logsLinkTarget $profileA, 'logs')) }
    finally { (Get-Item -LiteralPath $logsFolderLink -Force).Delete() }
    Assert-Repair (@(Get-DesktopEntries (Get-Acl -LiteralPath (Get-PrivatePath $logsLinkTarget $profileA, 'logs')).Sddl).Count -eq 1) 'A linked logs folder was repaired through its link'
    # The check after the last change: the device's own logs and the helper's
    # backups are kept; an entry the desktop user added or replaced meanwhile is found.
    $logsVerify = New-LogsRoots 'logs-verify' @{ $profileA = $privateHealthy }
    $logsVerifyRoot = Get-PrivatePath $logsVerify $profileA, 'logs'
    New-StateFile (Join-Path $logsVerifyRoot 'system_server.logcat') "O:SYG:SYD:AI(A;;0x12019f;;;$package)$logInherited" 'L'
    New-StateFile (Join-Path $logsVerifyRoot 'abstract-transport.log') 'O:SYG:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)' 'T'
    New-StateFile (Join-Path $logsVerifyRoot '.gesher-file-dacl-0123.txt') 'O:BAG:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;RC;;;OW)' 'B'
    function Get-LogsUnrepaired {
        $held = [PermissionRepairFixture]::Pin([GesherPermissionRepair], $logsVerifyRoot, $true)
        try { return @([PermissionRepairFixture]::UnrepairedLogs([GesherPermissionRepair], $held, $logsVerifyRoot, $desktop, $runtime, 4096)) }
        finally { $held.Dispose() }
    }
    $logsOwn = @(Get-LogsUnrepaired)
    Assert-Repair ($logsOwn.Count -eq 0) "The check after the logs repair found one of Gesher's own entries: $($logsOwn -join ', ')"
    $logsLateFile = Join-Path $logsVerifyRoot 'late.log'
    New-StateFile $logsLateFile "O:SYG:SYD:AI$logInherited$logGrant"
    $logsLateDirectory = Join-Path $logsVerifyRoot 'late-directory'
    [PermissionRepairFixture]::Directory($logsLateDirectory, "O:SYG:SYD:P$basic")
    $logsLate = @(Get-LogsUnrepaired)
    Assert-Repair ($logsLate.Count -eq 2 -and $logsLate -ccontains $logsLateFile -and $logsLate -ccontains $logsLateDirectory) "The check after the logs repair did not find each late entry: $($logsLate -join ', ')"
    Write-Output 'Logs repair: the exact grants and their inherited copies on the log files (with the broker''s read/write entry for the desktop user on an unisolated app''s .logcat) removed in one run; the runtime and package entries, the protected transport note, the profile roots, other logs folders, refusals and links passed.'
    Write-Output 'Protected permission repair: exact grant removed; backup, data, descendant ACLs, trust boundaries and reparse refusal passed.'
} finally {
    if ($null -ne $childObserver) { $childObserver.Dispose() }
    if ($null -ne $fileObserver) { $fileObserver.Dispose() }
    if ($null -ne $rootObserver) { $rootObserver.Dispose() }
    # Remove-Item cannot remove a path from MAX_PATH on in Windows PowerShell 5.1.
    if ($script:LongFile) { try { [PermissionRepairFixture]::Delete($script:LongFile) } catch { } }
    Remove-Item -LiteralPath $fixture -Recurse -Force -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath $stateBase -Recurse -Force -ErrorAction SilentlyContinue
}
