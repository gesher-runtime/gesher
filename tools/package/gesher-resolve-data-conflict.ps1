# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
param([string] $DesktopSid,
    [ValidateSet('KeepProtected','ImportLegacy')][string] $Choice,
    [switch] $FromStartupRecord)
# The user's choice after a migration data conflict (ADR 0101). The first
# protected start found both the old desktop data folder
# (%LOCALAPPDATA%\Gesher\data), with files in it, and a protected data folder
# that already holds data, without a migration journal, and refused to choose
# (stage=data.private-migration.target-conflict win32=183). The Control Center
# runs this helper elevated with -FromStartupRecord after the user chose:
#   KeepProtected  the protected data stays in use. A receipt that names the
#                  protected folder by identity lets the next start keep it;
#                  then the old desktop folder is moved into a backup folder
#                  in the user's own %LOCALAPPDATA%\Gesher\data-conflict-backup\
#                  (same volume; the user can move it back without an
#                  administrator).
#   ImportLegacy   any earlier keep receipt is removed, and the protected folder
#                  is moved into <installation-state>\<SID>\desktop-<default
#                  profile>\data-conflict-recovery\ (only SYSTEM and
#                  Administrators can list it; the moved folder keeps its own
#                  permissions). The next start migrates the old desktop data as
#                  a first start.
# Nothing is deleted: the folder that is not used is moved, whole, into a new
# <time>-<choice>-<id>\ folder, with a choice.txt record written before the move
# and completed after it. Every path component is pinned without following
# links; anything unexpected refuses before a change: a migration journal for
# the account (it no longer has a first migration), an old folder outside the
# account's Windows profile or not owned by the account (or by SYSTEM, for a
# remnant an earlier migration sealed, or by Administrators, for one an
# elevated administrator created). Only the default desktop profile is
# handled.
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
    // Beside the old desktop data folder, in %LOCALAPPDATA%\Gesher.
    public const string Backup = "data-conflict-backup";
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
    // The extended-length form of a full drive path: a path longer than
    // MAX_PATH (a recovery folder under a long SID, a long profile) opens
    // whether or not the host process is long-path aware, instead of looking
    // missing. Paths here are already full and normalized.
    static string Win32Path(string path) {
        return path.Length >= 3 && path[1] == ':' && path[2] == '\\' ? @"\\?\" + path : path;
    }
    static SafeFileHandle Pin(string path, uint access, uint share) {
        var handle = CreateFile(Win32Path(path), access, share, IntPtr.Zero, 3, BackupSemantics | OpenReparsePoint, IntPtr.Zero);
        if (handle.IsInvalid) { handle.Dispose(); throw Error("Cannot pin " + path); }
        try { RealDirectory(handle, path); return handle; } catch { handle.Dispose(); throw; }
    }
    // Every component from the drive root, held without delete sharing so
    // none can be renamed or replaced by a link while the move runs. A
    // missing component means the folders are not in conflict (any more).
    static SafeFileHandle PinChain(string path, List<SafeFileHandle> pins, uint leafAccess, uint leafShare) {
        return PinChain(path, pins, leafAccess, leafShare, ReadAttributes | ReadControl);
    }
    // parentAccess: the access the leaf's parent is held with, for a folder
    // created beside the leaf.
    static SafeFileHandle PinChain(string path, List<SafeFileHandle> pins, uint leafAccess, uint leafShare, uint parentAccess) {
        string drive = Path.GetPathRoot(path);
        if (String.IsNullOrEmpty(drive) || drive.Length != 3 || drive[1] != ':' || GetDriveType(drive) != 3)
            throw new Refused("Only a fixed local drive is supported: " + path, true);
        string current = drive;
        pins.Add(Pin(current, ReadAttributes | ReadControl, ShareReadWrite));
        string[] parts = path.Substring(drive.Length).Split(new char[]{'\\'}, StringSplitOptions.RemoveEmptyEntries);
        for (int i = 0; i < parts.Length; i++) {
            current = Path.Combine(current, parts[i]);
            bool leaf = i == parts.Length - 1;
            uint access = leaf ? leafAccess : i == parts.Length - 2 ? parentAccess : ReadAttributes | ReadControl;
            try { pins.Add(Pin(current, access, leaf ? leafShare : ShareReadWrite)); }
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
    static string Owner(SafeFileHandle handle, string path) {
        IntPtr owner, group, dacl, sacl, descriptor;
        uint error = GetSecurityInfo(handle, 1, 1, out owner, out group, out dacl, out sacl, out descriptor);
        if (error != 0) throw new Win32Exception((int)error, "Read the owner of " + path);
        try { return new SecurityIdentifier(owner).Value; } finally { LocalFree(descriptor); }
    }
    static void ExpectOwner(SafeFileHandle handle, string path, bool systemOnly) {
        string sid = Owner(handle, path);
        if (sid != "S-1-5-18" && (systemOnly || sid != "S-1-5-32-544"))
            throw new Refused("Unexpected owner " + sid + " of " + path + "; nothing was changed", false);
    }
    // The old desktop data folder and its Gesher parent belong to the desktop
    // user, to SYSTEM where an earlier migration sealed a remnant, or to the
    // local Administrators group, which Windows makes the owner of what an
    // elevated administrator creates (Gesher run as administrator, or an
    // installer). Only a process with the Administrators group enabled, or
    // SYSTEM, can make that group an owner; a standard user, or the desktop
    // user's own unelevated token, cannot, so it vouches for the folder as
    // much as SYSTEM does. Anything else (another account, a group the user
    // belongs to) is not this user's data, whatever the user's registry names.
    // The receipts and the recovery folder already accept the same two owners.
    public static bool DesktopOwnerAccepted(string owner, string desktopSid) {
        return owner == "S-1-5-18" || owner == "S-1-5-32-544" || String.Equals(owner, DesktopUser(desktopSid), StringComparison.Ordinal);
    }
    static void ExpectDesktopOwner(SafeFileHandle handle, string path, string desktopSid) {
        string sid = Owner(handle, path);
        if (!DesktopOwnerAccepted(sid, desktopSid))
            throw new Refused("Unexpected owner " + sid + " of " + path + "; nothing was changed", false);
    }
    // Whether path is profile or inside it, after normalization. The profile
    // comes from ProfileList (HKLM), which the user cannot change; the local
    // application data setting the path came from is the user's own.
    public static bool InProfile(string path, string profile) {
        string inner = Path.GetFullPath(path).TrimEnd('\\'), outer = Path.GetFullPath(profile).TrimEnd('\\');
        if (outer.Length < 3) return false;
        return inner.Length >= outer.Length && String.Compare(inner, 0, outer, 0, outer.Length, StringComparison.OrdinalIgnoreCase) == 0 &&
            (inner.Length == outer.Length || inner[outer.Length] == '\\');
    }
    // A non-empty migration journal for this account and profile: the
    // broker has begun (or finished) a migration, so the account no longer
    // has the first-migration conflict this helper resolves. An empty journal
    // is one interrupted before its first durable phase, as the broker treats
    // it. The installation-state directory is pinned while it is listed.
    public static bool MigrationJournalPresent(string state) {
        foreach (FileSystemInfo entry in new DirectoryInfo(state).GetFileSystemInfos("data-migration-*")) {
            if (!entry.Name.StartsWith("data-migration-", StringComparison.OrdinalIgnoreCase) ||
                !entry.Name.EndsWith(".journal", StringComparison.OrdinalIgnoreCase)) continue;
            if ((entry.Attributes & (FileAttributes.Directory | FileAttributes.ReparsePoint)) != 0) return true;
            if (((FileInfo)entry).Length != 0) return true;
        }
        return false;
    }
    // For fixtures: whether the folder at other is the object at path.
    public static bool SameFolderAt(string path, string other) {
        using (var pinned = Pin(other, ReadAttributes, ShareAll)) return StillAt(path, Identity(pinned));
    }
    // Whether the object with this identity is still at path (a folder Gesher
    // created there again since is another object).
    static bool StillAt(string path, FileIdInformation moved) {
        var handle = CreateFile(Win32Path(path), ReadAttributes, ShareAll, IntPtr.Zero, 3, BackupSemantics | OpenReparsePoint, IntPtr.Zero);
        if (handle.IsInvalid) {
            int error = Marshal.GetLastWin32Error(); handle.Dispose();
            if (error == 2 || error == 3) return false;
            throw new Win32Exception(error, "Inspect " + path);
        }
        using (handle) return Same(Identity(handle), moved);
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
    // Appends and flushes; the handle stays open (a receipt is renamed after,
    // and the record gets its later lines through the same handle).
    static void WriteAll(SafeFileHandle file, string text) {
        byte[] bytes = new UTF8Encoding(false).GetBytes(text);
        uint written;
        if (!SetFilePointerEx(file, 0, IntPtr.Zero, 2) || !WriteFile(file, bytes, (uint)bytes.Length, out written, IntPtr.Zero) ||
            written != bytes.Length || !FlushFileBuffers(file)) throw Error("Write a recovery record");
    }
    static string Stamp(DateTime now) { return now.ToUniversalTime().ToString("yyyy-MM-dd'T'HH':'mm':'ss'.'fff'Z'", CultureInfo.InvariantCulture); }

    // The desktop user's choice: KeepProtected or ImportLegacy. Returns the
    // folder that now holds the folder that is not used.
    public static string Resolve(string programData, string programFiles, string localAppData, string profile, string desktopSid, bool keepProtected) {
        using (var identity = WindowsIdentity.GetCurrent()) {
            if (!new WindowsPrincipal(identity).IsInRole(WindowsBuiltInRole.Administrator))
                throw new InvalidOperationException("Run Windows PowerShell as administrator");
        }
        return ResolveAtAnchors(programData, programFiles, localAppData, profile, desktopSid, keepProtected, DateTime.UtcNow, true);
    }
    // The same production path for isolated fixtures: only the anchors
    // differ. Without installed (production) the owners the broker and the
    // desktop user give their folders are not required and new objects
    // inherit their security.
    public static string ResolveAtAnchors(string programData, string programFiles, string localAppData, string profile, string desktopSid,
            bool keepProtected, DateTime now, bool installed) {
        string desktop = DesktopUser(desktopSid);
        string realm = Path.Combine(Path.Combine(Path.Combine(Path.GetFullPath(programData).TrimEnd('\\'), Container), desktop), DefaultRealm);
        string target = Path.Combine(realm, "data");
        string state = Path.Combine(Path.Combine(Path.Combine(Path.Combine(Path.GetFullPath(programFiles).TrimEnd('\\'), Broker), "installation-state"), desktop), DefaultRealm);
        string gesher = Path.Combine(Path.GetFullPath(localAppData).TrimEnd('\\'), "Gesher");
        string legacy = Path.Combine(gesher, "data");
        if (String.IsNullOrEmpty(profile) || !InProfile(legacy, profile))
            throw new Refused("The old desktop data folder " + legacy + " is not in the account's Windows profile; nothing was changed", false);
        var pins = new List<SafeFileHandle>();
        try {
            // The folder that moves is held with DELETE; the other only read.
            uint moving = Delete | ReadAttributes | ReadControl | ListDirectory | Synchronize;
            uint reading = ReadAttributes | ReadControl | ListDirectory | Synchronize;
            var targetHandle = PinChain(target, pins, keepProtected ? reading : moving, keepProtected ? ShareReadWrite : ShareAll);
            // Keep: the backup folder is created beside the old folder, in Gesher.
            var legacyHandle = PinChain(legacy, pins, keepProtected ? moving : reading, keepProtected ? ShareAll : ShareReadWrite,
                keepProtected ? DirectoryWrite : ReadAttributes | ReadControl);
            var gesherHandle = pins[pins.Count - 2];
            var stateHandle = PinChain(state, pins, DirectoryWrite, ShareReadWrite);
            if (MigrationJournalPresent(state))
                throw new NotApplicable("A migration journal exists for this account; nothing was changed");
            if (installed) {
                ExpectOwner(stateHandle, state, false); ExpectOwner(targetHandle, target, true);
                ExpectDesktopOwner(gesherHandle, gesher, desktop); ExpectDesktopOwner(legacyHandle, legacy, desktop);
            }
            var moved = keepProtected ? legacyHandle : targetHandle;
            string movedPath = keepProtected ? legacy : target;
            // Keep: the user's own backup folder, inheriting the Gesher folder's
            // permissions. Import: the recovery folder only administrators can list.
            var container = keepProtected ? gesherHandle : stateHandle;
            string containerPath = keepProtected ? gesher : state;
            string rootLeaf = keepProtected ? Backup : Recovery;
            string sddl = installed && !keepProtected ? AdministratorsOnly : null;
            FileInformation movedInfo, containerInfo;
            if (!GetFileInformationByHandle(moved, out movedInfo) || !GetFileInformationByHandle(container, out containerInfo)) throw Error("Inspect volumes");
            if (movedInfo.Volume != containerInfo.Volume)
                throw new Refused("The folder to move is on another volume than " + containerPath + "; nothing was changed", true);
            var movedId = Identity(moved);
            var targetId = Identity(targetHandle);

            string choice = keepProtected ? "keep-protected" : "import-legacy";
            string leaf = keepProtected ? "legacy-data" : "protected-data";
            string root = Path.Combine(containerPath, rootLeaf);
            SafeFileHandle recoveryHandle;
            try { recoveryHandle = CreateRelative(container, rootLeaf, true, 3, DirectoryWrite, sddl); } // FILE_OPEN_IF
            catch (Win32Exception e) {
                // ERROR_REPARSE_POINT_ENCOUNTERED: a link where the folder should be.
                if (e.NativeErrorCode == 4395) throw new Refused("A link is at " + root + "; nothing was changed", true);
                throw;
            }
            pins.Add(recoveryHandle);
            RealDirectory(recoveryHandle, root);
            if (installed && !keepProtected) ExpectOwner(recoveryHandle, root, false);
            string operation = now.ToUniversalTime().ToString("yyyyMMdd'T'HHmmss'Z'", CultureInfo.InvariantCulture) + "-" + choice + "-" + Guid.NewGuid().ToString("N").Substring(0, 8);
            string folder = Path.Combine(root, operation);
            var operationHandle = CreateRelative(recoveryHandle, operation, true, 2, DirectoryWrite, sddl); pins.Add(operationHandle); // FILE_CREATE
            string destination = Path.Combine(folder, leaf);
            // The record is written and flushed before anything moves: a crash
            // leaves either the folder in place or the folder in recovery, and
            // this record says which move was started. It is created once and
            // held, unshared, until the helper ends: every later line goes
            // through this handle, never by its name again, so nothing put
            // under that name meanwhile (a link to another file, in a backup
            // folder the desktop user can change) is ever written to.
            var record = CreateRelative(operationHandle, "choice.txt", false, 2, 0x120116, sddl); pins.Add(record); // FILE_CREATE
            WriteAll(record, "Gesher data conflict choice v1\r\nChoice: " + choice + "\r\nDesktop SID: " + desktop +
                "\r\nProtected data folder: " + target + "\r\nOld desktop data folder: " + legacy +
                "\r\nMoving: " + movedPath + "\r\nTo: " + destination +
                "\r\nStarted UTC: " + Stamp(now) + "\r\n");
            if (!keepProtected) {
                // An earlier Keep current data must not keep a protected folder
                // that this answer moves away: nothing moves while it stays.
                int removed = RemoveReceipt(stateHandle);
                if (removed != 0 && removed != 2) {
                    WriteAll(record, "Not moved UTC: " + Stamp(DateTime.UtcNow) + " (earlier keep receipt not removed, Windows error " + removed + ")\r\n");
                    throw new InvalidOperationException("An earlier keep receipt could not be removed (Windows error " + removed + "); nothing was moved. Record: " + folder);
                }
                if (removed == 0) WriteAll(record, "Removed earlier keep receipt UTC: " + Stamp(DateTime.UtcNow) + "\r\n");
            }
            bool receipt = false;
            try {
                if (keepProtected) {
                    // The receipt first: if the move then fails, the old folder is
                    // still there and the receipt is removed (the record says if not).
                    string temporary = KeptReceipt + "." + Guid.NewGuid().ToString("N") + ".tmp";
                    using (var file = CreateRelative(stateHandle, temporary, false, 2, 0x130116, installed ? AdministratorsOnly : null)) { // + DELETE
                        WriteAll(file, KeptTargetText(targetId.VolumeSerialNumber, targetId.FileId));
                        Rename(file, stateHandle, KeptReceipt, true);
                    }
                    receipt = true;
                }
                Rename(moved, operationHandle, leaf, false);
            } catch (Win32Exception e) {
                string line = "Not moved UTC: " + Stamp(DateTime.UtcNow) + " (Windows error " + e.NativeErrorCode + ")\r\n";
                if (receipt) {
                    int removed = RemoveReceipt(stateHandle);
                    line += removed == 0 ? "Keep receipt removed\r\n" : "Keep receipt not removed (Windows error " + removed + ")\r\n";
                }
                WriteAll(record, line);
                if (e.NativeErrorCode == 5 || e.NativeErrorCode == 32 || e.NativeErrorCode == 33)
                    throw new InUse("The folder to move is in use; nothing was moved: " + movedPath, e);
                if (e.NativeErrorCode == 17) throw new Refused("The folder to move is on another volume; nothing was moved", true);
                throw;
            }
            // The same folder, now in the backup, and nothing with its identity
            // left under the old name (commands Gesher runs itself may already
            // have created a new, empty old folder there).
            using (var check = Pin(destination, ReadAttributes | ReadControl, ShareAll)) {
                if (!Same(Identity(check), movedId)) throw new InvalidOperationException("The moved folder differs; export diagnostics. Record: " + folder);
            }
            if (StillAt(movedPath, movedId)) throw new InvalidOperationException("The folder is still at " + movedPath + "; export diagnostics. Record: " + folder);
            WriteAll(record, "Completed UTC: " + Stamp(DateTime.UtcNow) + "\r\n");
            return folder;
        } finally { for (int i = pins.Count - 1; i >= 0; i--) pins[i].Dispose(); }
    }
    // Deletes the keep receipt: 0, or the Windows error (2 when there is none).
    static int RemoveReceipt(SafeFileHandle state) {
        SafeFileHandle file;
        try { file = CreateRelative(state, KeptReceipt, false, 1, 0x10000, null); } // FILE_OPEN, DELETE
        catch (Win32Exception e) { return e.NativeErrorCode; }
        using (file) {
            byte[] disposition = new byte[] { 1 };
            IoStatusBlock status;
            int error = NtSetInformationFile(file, out status, disposition, 1, 13); // FileDispositionInformation
            return error < 0 ? (int)RtlNtStatusToDosError(error) : 0;
        }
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
# The profile Windows lists for the SID (HKLM ProfileList, which the user
# cannot change).
function Get-GesherDesktopProfile([string] $Sid) {
    $sid = [GesherDataConflict]::DesktopUser($Sid)
    $profiles = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey("SOFTWARE\Microsoft\Windows NT\CurrentVersion\ProfileList\$sid")
    if (-not $profiles) { throw [GesherDataConflict+NotApplicable]::new('No Windows profile for this account') }
    try { $profilePath = [string]$profiles.GetValue('ProfileImagePath', $null, 'DoNotExpandEnvironmentNames') } finally { $profiles.Dispose() }
    if ([string]::IsNullOrWhiteSpace($profilePath)) { throw [GesherDataConflict+NotApplicable]::new('No Windows profile path for this account') }
    return [Environment]::ExpandEnvironmentVariables($profilePath)
}
# The desktop user's local application data folder, which the broker reads
# with the user's own token (FOLDERID_LocalAppData): the user's shell folder
# setting, relative to the profile Windows lists for the SID. An administrator
# who approves from another account never substitutes their own. The setting is
# the user's to change, so the folder must also be inside that profile, and the
# old data folder the user's own (ResolveAtAnchors).
function Get-GesherDesktopLocalAppData([string] $Sid, [string] $ProfilePath) {
    $sid = [GesherDataConflict]::DesktopUser($Sid)
    $profilePath = $ProfilePath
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
    $profilePath = Get-GesherDesktopProfile $DesktopSid
    $local = Get-GesherDesktopLocalAppData $DesktopSid $profilePath
    [GesherDataConflict]::Resolve($programData, $programFiles, $local, $profilePath, $DesktopSid, $Choice -eq 'KeepProtected')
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
