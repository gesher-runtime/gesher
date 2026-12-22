# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
param([string] $DesktopSid,
    [ValidateSet('KeepProtected','ImportLegacy')][string] $Choice,
    [switch] $FromStartupRecord)
# The user's choice after a migration data conflict (ADR 0101). The first
# protected start found both the old desktop data folder
# (%LOCALAPPDATA%\Gesher\data) and a protected data folder that already holds
# data, without a migration journal, and refused to choose
# (stage=data.private-migration.target-conflict win32=183). The Control Center
# runs this helper elevated with -FromStartupRecord after the user chose:
#   KeepProtected  the protected data stays in use. The old desktop folder is
#                  moved into the recovery folder, after a receipt that names
#                  the protected folder by identity lets the next start adopt it.
#   ImportLegacy   the protected folder is moved into the recovery folder, and
#                  the next start migrates the old desktop data as a first start.
# Nothing is deleted: the folder that is not used is moved, whole, into
# <installation-state>\<SID>\desktop-<default profile>\data-conflict-recovery\
# <time>-<choice>\ (only SYSTEM and Administrators can open it), with a
# choice.txt record written before the move and completed after it. Every
# path component is pinned without following links; anything unexpected
# refuses before a change. Only the default desktop profile is handled.
function Initialize-GesherDataConflict {
    if ('GesherDataConflict' -as [type]) { return }
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.AccessControl;
using System.Security.Principal;
using System.Text;
using Microsoft.Win32.SafeHandles;

public static class GesherDataConflict {
    // Refused: something this helper does not expect; nothing was changed.
    // Location covers links, unsupported drives and folders on two volumes.
    public sealed class Refused : InvalidOperationException {
        public readonly bool Location;
        public Refused(string message, bool location) : base(message) { Location = location; }
    }
    // The two folders are not (or no longer) in conflict; nothing was changed.
    public sealed class NotApplicable : InvalidOperationException {
        public NotApplicable(string message) : base(message) { }
    }
    // The folder to move is open in another program; nothing was moved.
    public sealed class InUse : InvalidOperationException {
        public InUse(string message, Exception inner) : base(message, inner) { }
    }
    public const string Container = "Gesher Protected Android";
    public const string Broker = "Gesher Raw USB Broker";
    // desktop- and SHA-256 of the default (empty) desktop profile, as UTF-16LE.
    public const string DefaultRealm = "desktop-e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
    public const string KeptReceipt = "data-migration-keep-protected";
    public const string Recovery = "data-conflict-recovery";
    const uint ReadAttributes = 0x80, ReadControl = 0x20000, Synchronize = 0x100000, Delete = 0x10000;
    const uint ListDirectory = 1;
    // A directory something is created or moved into: list, add file, add
    // subdirectory, traverse. Never DELETE: Windows opens the destination of a
    // rename sharing only read and write, so a held handle with DELETE access
    // would refuse every move into it.
    const uint DirectoryWrite = ListDirectory | 2 | 4 | 0x20 | ReadAttributes | ReadControl | Synchronize;
    const uint BackupSemantics = 0x02000000, OpenReparsePoint = 0x00200000;
    const uint ShareReadWrite = 3, ShareAll = 7;
    [StructLayout(LayoutKind.Sequential)] struct FileInformation {
        public uint Attributes; public System.Runtime.InteropServices.ComTypes.FILETIME Created, Accessed, Written;
        public uint Volume, SizeHigh, SizeLow, Links, IndexHigh, IndexLow;
    }
    [StructLayout(LayoutKind.Sequential)] struct FileIdInformation {
        public ulong VolumeSerialNumber;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst=16)] public byte[] FileId;
    }
    [StructLayout(LayoutKind.Sequential)] struct UnicodeString {
        public ushort Length, MaximumLength; public IntPtr Buffer;
    }
    [StructLayout(LayoutKind.Sequential)] struct ObjectAttributes {
        public uint Length; public IntPtr RootDirectory, ObjectName; public uint Attributes;
        public IntPtr SecurityDescriptor, SecurityQualityOfService;
    }
    [StructLayout(LayoutKind.Sequential)] struct IoStatusBlock {
        public IntPtr Status; public UIntPtr Information;
    }
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern SafeFileHandle CreateFile(string path, uint access, uint share, IntPtr security, uint disposition, uint flags, IntPtr template);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool GetFileInformationByHandle(SafeFileHandle file, out FileInformation information);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool GetFileInformationByHandleEx(SafeFileHandle file, int kind, out FileIdInformation information, uint size);
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode)] static extern uint GetDriveType(string root);
    [DllImport("kernel32.dll")] static extern IntPtr LocalFree(IntPtr value);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool SetFilePointerEx(SafeFileHandle file, long distance, IntPtr position, uint method);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool WriteFile(SafeFileHandle file, byte[] buffer, uint count, out uint written, IntPtr overlapped);
    [DllImport("kernel32.dll", SetLastError=true)] static extern bool FlushFileBuffers(SafeFileHandle file);
    [DllImport("ntdll.dll")]
    static extern int NtCreateFile(out IntPtr file, uint access, ref ObjectAttributes attributes,
        out IoStatusBlock status, IntPtr allocationSize, uint fileAttributes, uint share,
        uint disposition, uint options, IntPtr ea, uint eaLength);
    [DllImport("ntdll.dll")]
    static extern int NtSetInformationFile(SafeFileHandle file, out IoStatusBlock status, byte[] information, uint length, int kind);
    [DllImport("ntdll.dll")] static extern uint RtlNtStatusToDosError(int status);
    [DllImport("advapi32.dll", SetLastError=true)]
    static extern uint GetSecurityInfo(SafeFileHandle file, uint type, uint information, out IntPtr owner, out IntPtr group, out IntPtr dacl, out IntPtr sacl, out IntPtr descriptor);
    [DllImport("advapi32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern bool ConvertStringSecurityDescriptorToSecurityDescriptor(string text, uint revision, out IntPtr descriptor, out uint size);

    // A local account or a Microsoft Entra ID account, never a group or service.
    public static string DesktopUser(string desktopSid) {
        var desktop = new SecurityIdentifier(desktopSid);
        if (!System.Text.RegularExpressions.Regex.IsMatch(desktop.Value, @"\AS-1-(?:5-21|12-1)-(?:[0-9]+-){3}[0-9]+\z"))
            throw new ArgumentException("Specify the desktop user's S-1-5-21 or S-1-12-1 SID");
        return desktop.Value;
    }
    // The receipt's exact text; MigratePrivateData compares it byte for byte
    // (KeptTargetText in private_data_migration.cc).
    public static string KeptTargetText(ulong volume, byte[] fileId) {
        if (fileId == null || fileId.Length != 16) throw new ArgumentException("A file identity has 16 bytes");
        var text = new StringBuilder("Gesher kept protected data v1 volume=");
        text.Append(volume.ToString("x16")).Append(" file=");
        foreach (byte value in fileId) text.Append(value.ToString("x2"));
        return text.Append("\r\n").ToString();
    }
    static Win32Exception Error(string operation) { return new Win32Exception(Marshal.GetLastWin32Error(), operation); }
    static bool Missing(Win32Exception e) { return e.NativeErrorCode == 2 || e.NativeErrorCode == 3; }
    static void RealDirectory(SafeFileHandle handle, string path) {
        FileInformation info;
        if (!GetFileInformationByHandle(handle, out info)) throw Error("Inspect " + path);
        if ((info.Attributes & 0x10) == 0 || (info.Attributes & 0x400) != 0)
            throw new Refused("Not a real directory: " + path, true);
    }
    static SafeFileHandle Pin(string path, uint access, uint share) {
        var handle = CreateFile(path, access, share, IntPtr.Zero, 3, BackupSemantics | OpenReparsePoint, IntPtr.Zero);
        if (handle.IsInvalid) { handle.Dispose(); throw Error("Cannot pin " + path); }
        try { RealDirectory(handle, path); return handle; } catch { handle.Dispose(); throw; }
    }
    // Every component from the drive root, held without delete sharing so
    // none can be renamed or replaced by a link while the move runs. A
    // missing component means the folders are not in conflict (any more).
    static SafeFileHandle PinChain(string path, List<SafeFileHandle> pins, uint leafAccess, uint leafShare) {
        string drive = Path.GetPathRoot(path);
        if (String.IsNullOrEmpty(drive) || drive.Length != 3 || drive[1] != ':' || GetDriveType(drive) != 3)
            throw new Refused("Only a fixed local drive is supported: " + path, true);
        string current = drive;
        pins.Add(Pin(current, ReadAttributes | ReadControl, ShareReadWrite));
        string[] parts = path.Substring(drive.Length).Split(new char[]{'\\'}, StringSplitOptions.RemoveEmptyEntries);
        for (int i = 0; i < parts.Length; i++) {
            current = Path.Combine(current, parts[i]);
            bool leaf = i == parts.Length - 1;
            try { pins.Add(Pin(current, leaf ? leafAccess : ReadAttributes | ReadControl, leaf ? leafShare : ShareReadWrite)); }
            catch (Win32Exception e) {
                if (Missing(e)) throw new NotApplicable("Not present: " + current);
                if (leaf && (e.NativeErrorCode == 5 || e.NativeErrorCode == 32)) throw new InUse("In use: " + current, e);
                throw;
            }
        }
        return pins[pins.Count - 1];
    }
    static FileIdInformation Identity(SafeFileHandle handle) {
        FileIdInformation id;
        if (!GetFileInformationByHandleEx(handle, 0x12, out id, (uint)Marshal.SizeOf(typeof(FileIdInformation))))
            throw Error("Read the folder identity");
        return id;
    }
    static bool Same(FileIdInformation a, FileIdInformation b) {
        if (a.VolumeSerialNumber != b.VolumeSerialNumber) return false;
        for (int i = 0; i < 16; i++) if (a.FileId[i] != b.FileId[i]) return false;
        return true;
    }
    static void ExpectOwner(SafeFileHandle handle, string path, bool systemOnly) {
        IntPtr owner, group, dacl, sacl, descriptor;
        uint error = GetSecurityInfo(handle, 1, 1, out owner, out group, out dacl, out sacl, out descriptor);
        if (error != 0) throw new Win32Exception((int)error, "Read the owner of " + path);
        try {
            var sid = new SecurityIdentifier(owner);
            if (sid.Value != "S-1-5-18" && (systemOnly || sid.Value != "S-1-5-32-544"))
                throw new Refused("Unexpected owner " + sid.Value + " of " + path + "; nothing was changed", false);
        } finally { LocalFree(descriptor); }
    }
    // What the recovery folder, its records and the receipt are created with:
    // owned by Administrators, readable and writable only by SYSTEM and them.
    // Fixtures without administrator rights create them with inherited security.
    const string AdministratorsOnly = "O:BAG:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
    // A new or existing directory, or a new file, named relative to a pinned
    // directory handle, never following a link (OBJ_DONT_REPARSE).
    static SafeFileHandle CreateRelative(SafeFileHandle root, string leaf, bool directory, uint disposition, uint access, string sddl) {
        if (Marshal.SizeOf(typeof(UnicodeString)) != (IntPtr.Size == 8 ? 16 : 8) ||
            Marshal.SizeOf(typeof(ObjectAttributes)) != (IntPtr.Size == 8 ? 48 : 24) ||
            Marshal.SizeOf(typeof(IoStatusBlock)) != 2*IntPtr.Size)
            throw new PlatformNotSupportedException("Native file-creation ABI differs from Windows");
        if (String.IsNullOrEmpty(leaf) || leaf.IndexOfAny(new char[]{'\\', '/', ':', '\0'}) >= 0 || leaf == "." || leaf == "..")
            throw new ArgumentException("A single leaf name is required");
        IntPtr descriptor = IntPtr.Zero; uint size;
        if (sddl != null && !ConvertStringSecurityDescriptorToSecurityDescriptor(sddl, 1, out descriptor, out size)) throw Error("Create the recovery security");
        IntPtr text = Marshal.StringToHGlobalUni(leaf), name = IntPtr.Zero;
        bool held = false;
        try {
            var unicode = new UnicodeString { Length=checked((ushort)(leaf.Length*2)), MaximumLength=checked((ushort)(leaf.Length*2+2)), Buffer=text };
            name = Marshal.AllocHGlobal(Marshal.SizeOf(typeof(UnicodeString)));
            Marshal.StructureToPtr(unicode, name, false);
            root.DangerousAddRef(ref held);
            var attributes = new ObjectAttributes { Length=(uint)Marshal.SizeOf(typeof(ObjectAttributes)),
                RootDirectory=root.DangerousGetHandle(), ObjectName=name,
                Attributes=0x40 | 0x1000, SecurityDescriptor=descriptor }; // OBJ_CASE_INSENSITIVE | OBJ_DONT_REPARSE
            IntPtr raw; IoStatusBlock status;
            // FILE_DIRECTORY_FILE or FILE_NON_DIRECTORY_FILE, FILE_SYNCHRONOUS_IO_NONALERT, FILE_OPEN_REPARSE_POINT.
            uint options = (directory ? 1u : 0x40u) | 0x20 | 0x00200000;
            int error = NtCreateFile(out raw, access | Synchronize | ReadAttributes, ref attributes, out status, IntPtr.Zero,
                0x80, directory ? ShareReadWrite : 0, disposition, options, IntPtr.Zero, 0);
            var file = new SafeFileHandle(raw, true);
            if (error < 0 || file.IsInvalid) {
                file.Dispose();
                throw new Win32Exception(error < 0 ? (int)RtlNtStatusToDosError(error) : 6, "Create " + leaf);
            }
            return file;
        } finally {
            if (held) root.DangerousRelease();
            if (name != IntPtr.Zero) Marshal.FreeHGlobal(name);
            Marshal.FreeHGlobal(text);
            if (descriptor != IntPtr.Zero) LocalFree(descriptor);
        }
    }
    // FileRenameInformation relative to a pinned destination directory handle.
    static void Rename(SafeFileHandle file, SafeFileHandle directory, string leaf, bool replace) {
        int rootOffset = IntPtr.Size, lengthOffset = 2 * IntPtr.Size, nameOffset = lengthOffset + 4;
        byte[] name = Encoding.Unicode.GetBytes(leaf);
        byte[] information = new byte[nameOffset + name.Length + 2];
        information[0] = (byte)(replace ? 1 : 0);
        bool held = false;
        try {
            directory.DangerousAddRef(ref held);
            if (IntPtr.Size == 8) Array.Copy(BitConverter.GetBytes(directory.DangerousGetHandle().ToInt64()), 0, information, rootOffset, 8);
            else Array.Copy(BitConverter.GetBytes(directory.DangerousGetHandle().ToInt32()), 0, information, rootOffset, 4);
            Array.Copy(BitConverter.GetBytes((uint)name.Length), 0, information, lengthOffset, 4);
            Array.Copy(name, 0, information, nameOffset, name.Length);
            IoStatusBlock status;
            int error = NtSetInformationFile(file, out status, information, (uint)information.Length, 10);
            if (error < 0) throw new Win32Exception((int)RtlNtStatusToDosError(error), "Move into " + leaf);
        } finally { if (held) directory.DangerousRelease(); }
    }
    // Appends and flushes; the handle stays open (a receipt is renamed after).
    static void WriteAll(SafeFileHandle file, string text) {
        byte[] bytes = new UTF8Encoding(false).GetBytes(text);
        uint written;
        if (!SetFilePointerEx(file, 0, IntPtr.Zero, 2) || !WriteFile(file, bytes, (uint)bytes.Length, out written, IntPtr.Zero) ||
            written != bytes.Length || !FlushFileBuffers(file)) throw Error("Write a recovery record");
    }
    static string Stamp(DateTime now) { return now.ToUniversalTime().ToString("yyyy-MM-dd'T'HH':'mm':'ss'.'fff'Z'", CultureInfo.InvariantCulture); }

    // The desktop user's choice: KeepProtected or ImportLegacy. Returns the
    // recovery folder that now holds the folder that is not used.
    public static string Resolve(string programData, string programFiles, string localAppData, string desktopSid, bool keepProtected) {
        using (var identity = WindowsIdentity.GetCurrent()) {
            if (!new WindowsPrincipal(identity).IsInRole(WindowsBuiltInRole.Administrator))
                throw new InvalidOperationException("Run Windows PowerShell as administrator");
        }
        return ResolveAtAnchors(programData, programFiles, localAppData, desktopSid, keepProtected, DateTime.UtcNow, true);
    }
    // The same production path for isolated fixtures: only the three anchors
    // differ. Without installed (production) the owners the broker gives its
    // folders are not required and new objects inherit their security.
    public static string ResolveAtAnchors(string programData, string programFiles, string localAppData, string desktopSid,
            bool keepProtected, DateTime now, bool installed) {
        string desktop = DesktopUser(desktopSid);
        string realm = Path.Combine(Path.Combine(Path.Combine(Path.GetFullPath(programData).TrimEnd('\\'), Container), desktop), DefaultRealm);
        string target = Path.Combine(realm, "data");
        string state = Path.Combine(Path.Combine(Path.Combine(Path.Combine(Path.GetFullPath(programFiles).TrimEnd('\\'), Broker), "installation-state"), desktop), DefaultRealm);
        string legacy = Path.Combine(Path.Combine(Path.GetFullPath(localAppData).TrimEnd('\\'), "Gesher"), "data");
        var pins = new List<SafeFileHandle>();
        try {
            // The folder that moves is held with DELETE; the other only read.
            uint moving = Delete | ReadAttributes | ReadControl | ListDirectory | Synchronize;
            uint reading = ReadAttributes | ReadControl | ListDirectory | Synchronize;
            var targetHandle = PinChain(target, pins, keepProtected ? reading : moving, keepProtected ? ShareReadWrite : ShareAll);
            var legacyHandle = PinChain(legacy, pins, keepProtected ? moving : reading, keepProtected ? ShareAll : ShareReadWrite);
            var stateHandle = PinChain(state, pins, DirectoryWrite, ShareReadWrite);
            string sddl = installed ? AdministratorsOnly : null;
            if (installed) { ExpectOwner(stateHandle, state, false); ExpectOwner(targetHandle, target, true); }
            var moved = keepProtected ? legacyHandle : targetHandle;
            string movedPath = keepProtected ? legacy : target;
            FileInformation movedInfo, stateInfo;
            if (!GetFileInformationByHandle(moved, out movedInfo) || !GetFileInformationByHandle(stateHandle, out stateInfo)) throw Error("Inspect volumes");
            if (movedInfo.Volume != stateInfo.Volume)
                throw new Refused("The folder to move is on another volume than " + state + "; nothing was changed", true);
            var movedId = Identity(moved);
            var targetId = Identity(targetHandle);

            string choice = keepProtected ? "keep-protected" : "import-legacy";
            string leaf = keepProtected ? "legacy-data" : "protected-data";
            var recoveryHandle = CreateRelative(stateHandle, Recovery, true, 3, DirectoryWrite, sddl); pins.Add(recoveryHandle); // FILE_OPEN_IF
            RealDirectory(recoveryHandle, Path.Combine(state, Recovery));
            if (installed) ExpectOwner(recoveryHandle, Path.Combine(state, Recovery), false);
            string operation = now.ToUniversalTime().ToString("yyyyMMdd'T'HHmmss'Z'", CultureInfo.InvariantCulture) + "-" + choice + "-" + Guid.NewGuid().ToString("N").Substring(0, 8);
            string folder = Path.Combine(Path.Combine(state, Recovery), operation);
            var operationHandle = CreateRelative(recoveryHandle, operation, true, 2, DirectoryWrite, sddl); pins.Add(operationHandle); // FILE_CREATE
            string destination = Path.Combine(folder, leaf);
            // The record is written and flushed before anything moves: a crash
            // leaves either the folder in place or the folder in recovery, and
            // this record says which move was started.
            using (var record = CreateRelative(operationHandle, "choice.txt", false, 2, 0x120116, sddl)) {
                WriteAll(record, "Gesher data conflict choice v1\r\nChoice: " + choice + "\r\nDesktop SID: " + desktop +
                    "\r\nProtected data folder: " + target + "\r\nOld desktop data folder: " + legacy +
                    "\r\nMoving: " + movedPath + "\r\nTo: " + destination +
                    "\r\nStarted UTC: " + Stamp(now) + "\r\n");
            }
            bool receipt = false;
            try {
                if (keepProtected) {
                    // The receipt first: if the move then fails, the old folder is
                    // still there and the next start reports the conflict again.
                    string temporary = KeptReceipt + "." + Guid.NewGuid().ToString("N") + ".tmp";
                    using (var file = CreateRelative(stateHandle, temporary, false, 2, 0x130116, sddl)) { // + DELETE
                        WriteAll(file, KeptTargetText(targetId.VolumeSerialNumber, targetId.FileId));
                        Rename(file, stateHandle, KeptReceipt, true);
                    }
                    receipt = true;
                }
                Rename(moved, operationHandle, leaf, false);
            } catch (Win32Exception e) {
                if (receipt) RemoveReceipt(stateHandle);
                using (var record = CreateRelative(operationHandle, "choice.txt", false, 1, 0x120116, null))
                    WriteAll(record, "Not moved UTC: " + Stamp(DateTime.UtcNow) + " (Windows error " + e.NativeErrorCode + ")\r\n");
                if (e.NativeErrorCode == 5 || e.NativeErrorCode == 32 || e.NativeErrorCode == 33)
                    throw new InUse("The folder to move is in use; nothing was moved: " + movedPath, e);
                if (e.NativeErrorCode == 17) throw new Refused("The folder to move is on another volume; nothing was moved", true);
                throw;
            }
            // The same folder, now in recovery, and nothing left under the old name.
            using (var check = Pin(destination, ReadAttributes | ReadControl, ShareAll)) {
                if (!Same(Identity(check), movedId)) throw new InvalidOperationException("The moved folder differs; export diagnostics. Record: " + folder);
            }
            if (Directory.Exists(movedPath)) throw new InvalidOperationException("A folder is still at " + movedPath + "; export diagnostics. Record: " + folder);
            using (var record = CreateRelative(operationHandle, "choice.txt", false, 1, 0x120116, null))
                WriteAll(record, "Completed UTC: " + Stamp(DateTime.UtcNow) + "\r\n");
            return folder;
        } finally { for (int i = pins.Count - 1; i >= 0; i--) pins[i].Dispose(); }
    }
    static void RemoveReceipt(SafeFileHandle state) {
        try {
            using (var file = CreateRelative(state, KeptReceipt, false, 1, 0x10000, null)) { // FILE_OPEN, DELETE
                byte[] disposition = new byte[] { 1 };
                IoStatusBlock status;
                NtSetInformationFile(file, out status, disposition, 1, 13); // FileDispositionInformation
            }
        } catch (Win32Exception) { }
    }
}
'@
}
# Exit codes of -FromStartupRecord; the Control Center shows each one. A
# declined administrator prompt never starts this script (ERROR_CANCELLED).
$script:GesherDataConflictExit = @{ Resolved = 0; Failed = 1; NotApplicable = 10; Refused = 11
    RefusedLocation = 12; RecordUnavailable = 13; InUse = 14 }
# Whether the broker's last startup record is this conflict: one fixed-format
# line whose stage and error come first.
function Test-GesherDataConflictRecord([AllowNull()][string] $Record) {
    if ([string]::IsNullOrEmpty($Record)) { return $false }
    $line = $Record.TrimEnd("`r", "`n")
    if ($line.Contains("`n") -or $line.Contains("`r")) { return $false }
    return [regex]::IsMatch($line, '\AGesher protected startup: stage=data\.private-migration\.target-conflict win32=183(?: [^ ]+)*\z')
}
# The installed broker's last startup record. Only SYSTEM and Administrators
# can read it; this helper reads it elevated and never follows a link.
function Read-GesherDataConflictRecord {
    $programFiles = if ($env:ProgramW6432) { $env:ProgramW6432 } else { [Environment]::GetFolderPath('ProgramFiles') }
    if ([string]::IsNullOrWhiteSpace($programFiles)) { return $null }
    $path = Join-Path $programFiles 'Gesher Raw USB Broker\protected-startup.log'
    $item = Get-Item -LiteralPath $path -Force -ErrorAction SilentlyContinue
    if (-not $item -or $item.PSIsContainer -or ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -or $item.Length -gt 4096) {
        return $null
    }
    return [IO.File]::ReadAllText($path, [Text.Encoding]::ASCII)
}
# The desktop user's local application data folder, which the broker reads
# with the user's own token (FOLDERID_LocalAppData): the user's shell folder
# setting, relative to the profile Windows lists for the SID. An administrator
# who approves from another account never substitutes their own.
function Get-GesherDesktopLocalAppData([string] $Sid) {
    $sid = [GesherDataConflict]::DesktopUser($Sid)
    $profiles = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey("SOFTWARE\Microsoft\Windows NT\CurrentVersion\ProfileList\$sid")
    if (-not $profiles) { throw [GesherDataConflict+NotApplicable]::new('No Windows profile for this account') }
    try { $profilePath = [string]$profiles.GetValue('ProfileImagePath', $null, 'DoNotExpandEnvironmentNames') } finally { $profiles.Dispose() }
    if ([string]::IsNullOrWhiteSpace($profilePath)) { throw [GesherDataConflict+NotApplicable]::new('No Windows profile path for this account') }
    $profilePath = [Environment]::ExpandEnvironmentVariables($profilePath)
    $local = Join-Path $profilePath 'AppData\Local'
    $folders = [Microsoft.Win32.Registry]::Users.OpenSubKey("$sid\Software\Microsoft\Windows\CurrentVersion\Explorer\User Shell Folders")
    if ($folders) {
        try { $setting = [string]$folders.GetValue('Local AppData', $null, 'DoNotExpandEnvironmentNames') } finally { $folders.Dispose() }
        if (-not [string]::IsNullOrWhiteSpace($setting)) {
            if ($setting.StartsWith('%USERPROFILE%', [StringComparison]::OrdinalIgnoreCase)) { $setting = $profilePath + $setting.Substring(13) }
            if ($setting.Contains('%') -or -not [IO.Path]::IsPathRooted($setting)) {
                throw [GesherDataConflict+Refused]::new('The local application data folder is not a plain path', $true)
            }
            $local = $setting
        }
    }
    return $local
}
function Resolve-GesherDataConflict([string] $DesktopSid, [ValidateSet('KeepProtected','ImportLegacy')][string] $Choice) {
    Initialize-GesherDataConflict
    $programData = [Environment]::GetFolderPath([Environment+SpecialFolder]::CommonApplicationData)
    $programFiles = if ($env:ProgramW6432) { $env:ProgramW6432 } else { [Environment]::GetFolderPath('ProgramFiles') }
    if ([string]::IsNullOrWhiteSpace($programData) -or [string]::IsNullOrWhiteSpace($programFiles)) { throw 'Windows ProgramData or Program Files location is unavailable' }
    $local = Get-GesherDesktopLocalAppData $DesktopSid
    [GesherDataConflict]::Resolve($programData, $programFiles, $local, $DesktopSid, $Choice -eq 'KeepProtected')
}
# Classifies a failure: refusals and a missing conflict changed nothing.
function Get-GesherDataConflictFailureExit([Exception] $Failure) {
    $cause = $Failure
    while ($cause -is [Management.Automation.MethodInvocationException] -and $null -ne $cause.InnerException) { $cause = $cause.InnerException }
    switch ($cause.GetType().FullName) {
        'GesherDataConflict+NotApplicable' { return $script:GesherDataConflictExit.NotApplicable }
        'GesherDataConflict+InUse' { return $script:GesherDataConflictExit.InUse }
        'GesherDataConflict+Refused' {
            if ($cause.Location) { return $script:GesherDataConflictExit.RefusedLocation }
            return $script:GesherDataConflictExit.Refused
        }
    }
    return $script:GesherDataConflictExit.Failed
}
if ($MyInvocation.InvocationName -ne '.') {
    $ErrorActionPreference = 'Stop'
    if ([string]::IsNullOrWhiteSpace($DesktopSid) -or [string]::IsNullOrWhiteSpace($Choice)) {
        throw 'Specify -DesktopSid and -Choice KeepProtected or ImportLegacy.'
    }
    if (-not $FromStartupRecord) { throw 'Run from the Control Center, or add -FromStartupRecord.' }
    $record = $null
    try { $record = Read-GesherDataConflictRecord } catch { }
    if ($null -eq $record) {
        Write-Output 'The protected startup record could not be read. Nothing was changed.'
        exit $script:GesherDataConflictExit.RecordUnavailable
    }
    if (-not (Test-GesherDataConflictRecord $record)) {
        Write-Output 'The last protected startup did not stop at a data conflict. Nothing was changed.'
        exit $script:GesherDataConflictExit.NotApplicable
    }
    try { $folder = Resolve-GesherDataConflict $DesktopSid $Choice }
    catch {
        Write-Output $_.Exception.Message
        exit (Get-GesherDataConflictFailureExit $_.Exception)
    }
    Write-Output "Moved the folder that is not used into $folder"
    exit $script:GesherDataConflictExit.Resolved
}
