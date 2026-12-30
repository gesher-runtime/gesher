# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
param([string] $DesktopSid,
    [ValidateSet('ProtectedParent','DesktopOwnerRoot','DesktopPrivateRoot','ProtectedLogs','InstallationStateRoot','InstallationStateOwner','InstallationStateProfile')]
    [string] $Target = 'ProtectedParent',
    [switch] $FromStartupRecord)
# Explicit administrator recovery for the single Explorer "Continue" grant.
# Android startup keeps rejecting unexpected protected-root permissions.
# -FromStartupRecord (the Control Center's Repair permissions action) repairs
# only the directory the broker's last startup record names for that grant
# (for the broker's installation-state directories, that directory and the
# rest of the desktop user's installation-state chain, with the inherited
# copies of the grant on the files directly in them; for a desktop profile
# root, each of the desktop user's profile roots that carries it; for the
# logs folder below a profile root, each of the desktop user's logs folders
# that carries it, with the inherited copies of the grant on the files
# directly in them), and reports the outcome as one of the exit codes defined
# below.
function Initialize-GesherPermissionRepair {
    if ('GesherPermissionRepair' -as [type]) { return }
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.AccessControl;
using System.Security.Principal;
using System.Text;
using Microsoft.Win32.SafeHandles;

public static class GesherPermissionRepair {
    // A refusal: the helper recognized something it does not repair and
    // changed nothing. Location covers links and unsupported drives.
    public sealed class Refused : InvalidOperationException {
        public readonly bool Location;
        public Refused(string message, bool location) : base(message) { Location = location; }
    }
    static Refused Refuse(string message) { return new Refused(message, false); }
    // The directory to repair does not exist (any more): there is no grant to
    // remove, and nothing was changed or created.
    public sealed class Missing : InvalidOperationException {
        public Missing(string message, Exception inner) : base(message, inner) { }
    }
    const uint ListDirectory = 0x1, ReadAttributes = 0x80, ReadControl = 0x20000, WriteDac = 0x40000, Synchronize = 0x100000, MaximumAllowed = 0x02000000;
    const uint DirectoryFlags = 0x02000000 | 0x00200000, ShareReadWrite = 3;
    const uint OwnerInformation = 1, DaclInformation = 4;
    const int FullControl = 0x1f01ff, Traverse = 0x1000a0;
    const string Container = "Gesher Protected Android";
    [StructLayout(LayoutKind.Sequential)] struct FileInformation {
        public uint Attributes; public System.Runtime.InteropServices.ComTypes.FILETIME Created, Accessed, Written;
        public uint Volume, SizeHigh, SizeLow, Links, IndexHigh, IndexLow;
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
    [DllImport("ntdll.dll")]
    static extern int NtCreateFile(out IntPtr file, uint access, ref ObjectAttributes attributes,
        out IoStatusBlock status, IntPtr allocationSize, uint fileAttributes, uint share,
        uint disposition, uint options, IntPtr ea, uint eaLength);
    [DllImport("ntdll.dll")] static extern uint RtlNtStatusToDosError(int status);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool GetFileInformationByHandle(SafeFileHandle file, out FileInformation information);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool GetFileInformationByHandleEx(SafeFileHandle file, int informationClass, [Out] byte[] buffer, uint size);
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode)] static extern uint GetDriveType(string root);
    [DllImport("kernel32.dll")] static extern IntPtr LocalFree(IntPtr value);
    [DllImport("advapi32.dll", SetLastError=true)]
    static extern uint GetSecurityInfo(SafeFileHandle file, uint type, uint information, out IntPtr owner, out IntPtr group, out IntPtr dacl, out IntPtr sacl, out IntPtr descriptor);
    [DllImport("advapi32.dll", SetLastError=true)]
    static extern uint GetSecurityDescriptorLength(IntPtr descriptor);
    [DllImport("ntdll.dll")]
    static extern int NtSetSecurityObject(SafeFileHandle file, uint information, byte[] descriptor);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern SafeFileHandle ReOpenFile(SafeFileHandle original, uint access, uint share, uint flags);
    [DllImport("shell32.dll")]
    static extern int SHGetKnownFolderPath([MarshalAs(UnmanagedType.LPStruct)] Guid id, uint flags, IntPtr token, out IntPtr path);
    [DllImport("ole32.dll")] static extern void CoTaskMemFree(IntPtr value);
    [DllImport("advapi32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern bool ConvertStringSecurityDescriptorToSecurityDescriptor(string text, uint revision, out IntPtr descriptor, out uint size);

    static void Check(bool success, string operation) {
        if (!success) throw new Win32Exception(Marshal.GetLastWin32Error(), operation);
    }
    // The extended-length form of a full path, as gesher-resolve-data-conflict
    // opens its folders: a path longer than MAX_PATH (an installation-state
    // file below a long SID and profile name) opens whether or not the host
    // process is long-path aware, instead of looking missing. Only the Win32
    // call gets this form; messages and backups keep the DOS path.
    static string Win32Path(string path) {
        if (path.StartsWith(@"\\?\", StringComparison.Ordinal) || path.StartsWith(@"\\.\", StringComparison.Ordinal)) return path;
        if (path.Length >= 3 && path[1] == ':' && path[2] == '\\') return @"\\?\" + path;
        if (path.StartsWith(@"\\", StringComparison.Ordinal)) return @"\\?\UNC\" + path.Substring(2);
        return path;
    }
    static SafeFileHandle Pin(string path, bool writable) {
        return PinAccess(path, writable ? MaximumAllowed : ReadAttributes | ReadControl);
    }
    // Overloads would make the name ambiguous to the Windows fixtures, which
    // find Pin by name through reflection.
    static SafeFileHandle PinAccess(string path, uint access) {
        var handle = CreateFile(Win32Path(path), access,
            ShareReadWrite, IntPtr.Zero, 3, DirectoryFlags, IntPtr.Zero);
        if (handle.IsInvalid) { handle.Dispose(); throw new Win32Exception(Marshal.GetLastWin32Error(), "Cannot pin " + path); }
        try {
            FileInformation info; Check(GetFileInformationByHandle(handle, out info), "Inspect " + path);
            if ((info.Attributes & 0x10) == 0 || (info.Attributes & 0x400) != 0)
                throw new Refused("Not a real directory: " + path, true);
            return handle;
        } catch { handle.Dispose(); throw; }
    }
    // ERROR_FILE_NOT_FOUND or ERROR_PATH_NOT_FOUND while pinning the directory
    // to repair (or, for the desktop user's directory, the container above it).
    static SafeFileHandle PinTarget(string path, bool writable) {
        return PinTargetAccess(path, writable ? MaximumAllowed : ReadAttributes | ReadControl);
    }
    static SafeFileHandle PinTargetAccess(string path, uint access) {
        try { return PinAccess(path, access); }
        catch (Win32Exception e) {
            if (e.NativeErrorCode == 2 || e.NativeErrorCode == 3)
                throw new Missing("The directory to repair does not exist; no repair performed: " + path, e);
            throw;
        }
    }
    static RawSecurityDescriptor Read(SafeFileHandle handle) {
        IntPtr owner, group, dacl, sacl, descriptor;
        uint error = GetSecurityInfo(handle, 1, OwnerInformation | DaclInformation,
            out owner, out group, out dacl, out sacl, out descriptor);
        if (error != 0) throw new Win32Exception((int)error, "Read pinned root security");
        try {
            int length = checked((int)GetSecurityDescriptorLength(descriptor));
            if (length <= 0 || length > 65536) throw new InvalidOperationException("Unbounded security descriptor");
            byte[] bytes = new byte[length]; Marshal.Copy(descriptor, bytes, 0, length);
            return new RawSecurityDescriptor(bytes, 0);
        } finally { LocalFree(descriptor); }
    }
    static byte[] Bytes(GenericAcl acl) {
        byte[] bytes = new byte[acl.BinaryLength]; acl.GetBinaryForm(bytes, 0); return bytes;
    }
    static bool Equal(byte[] first, byte[] second) {
        if (first.Length != second.Length) return false;
        for (int i=0; i<first.Length; i++) if (first[i] != second[i]) return false;
        return true;
    }
    static bool PackageSid(string sid) {
        string[] fields = sid.Split('-');
        return fields.Length == 11 && fields[0] == "S" && fields[1] == "1" && fields[2] == "15" && fields[3] == "2";
    }
    // runtime null: a directory the broker validates with no runtime user and
    // no AppContainer packages (its installation-state directories), where
    // only SYSTEM, Administrators and OWNER RIGHTS limited to READ_CONTROL
    // remain besides the Explorer grant.
    static RawAcl ValidatedAcl(RawSecurityDescriptor original, string desktop, string runtime) {
        return ValidatedAcl(original, desktop, runtime, false);
    }
    // administratorsOwner: an Administrators owner is accepted too, as the
    // broker's PrivateDirectory accepts it (it makes SYSTEM the owner only
    // after validating the DACL). The repair leaves the owner as it is.
    static RawAcl ValidatedAcl(RawSecurityDescriptor original, string desktop, string runtime, bool administratorsOwner) {
        if (original.Owner == null || (original.Owner.Value != "S-1-5-18" && (!administratorsOwner || original.Owner.Value != "S-1-5-32-544")) ||
            original.DiscretionaryAcl == null || (original.ControlFlags & ControlFlags.DiscretionaryAclProtected) == 0)
            throw Refuse(administratorsOwner ? "Expected a SYSTEM- or Administrators-owned protected DACL; no repair performed" :
                "Expected a SYSTEM-owned protected DACL; no repair performed");
        bool system = false, administrators = false; int removed = 0;
        var result = new RawAcl(original.DiscretionaryAcl.Revision, original.DiscretionaryAcl.Count);
        foreach (GenericAce item in original.DiscretionaryAcl) {
            var ace = item as CommonAce;
            if (ace == null || ace.IsCallback || ace.AceQualifier != AceQualifier.AccessAllowed)
                throw Refuse("Unsupported ACE; no repair performed");
            string sid = ace.SecurityIdentifier.Value;
            if (sid == desktop) {
                if (ace.AceFlags != (AceFlags.ObjectInherit | AceFlags.ContainerInherit) || ace.AccessMask != FullControl || ++removed != 1)
                    throw Refuse("Desktop grant differs from Explorer Continue; no repair performed");
                continue;
            }
            if (sid == "S-1-5-18" || sid == "S-1-5-32-544") {
                if (ace.AccessMask != FullControl || ace.AceFlags != (AceFlags.ObjectInherit | AceFlags.ContainerInherit))
                    throw Refuse("Unexpected administrator/system grant; no repair performed");
                if (sid == "S-1-5-18") system = true; else administrators = true;
            } else if (runtime != null && (sid == runtime || PackageSid(sid))) {
                if (ace.AccessMask != Traverse || ace.AceFlags != AceFlags.None)
                    throw Refuse("Unexpected runtime/package grant; no repair performed");
            } else if (sid == "S-1-3-4") {
                if (ace.AccessMask != ReadControl || ace.AceFlags != AceFlags.None)
                    throw Refuse("Unexpected OWNER RIGHTS grant; no repair performed");
            } else throw Refuse("Unrecognized trustee " + sid + "; no repair performed");
            result.InsertAce(result.Count, item.Copy());
        }
        if (!system || !administrators || removed != 1)
            throw Refuse("Expected exactly one Explorer grant and full SYSTEM/Administrators grants; no repair performed");
        return result;
    }
    sealed class HeldBackup : IDisposable {
        public string Path; public FileStream Stream;
        public void Dispose() { Stream.Dispose(); }
    }
    // Opens or creates leaf relative to the held directory root with NtCreateFile:
    // only the single leaf is resolved, starting at the pinned directory object
    // rather than its mutable DOS path, and OBJ_DONT_REPARSE refuses any reparse
    // point met on the way.
    static SafeFileHandle OpenRelative(SafeFileHandle root, string leaf, uint access, uint share, uint disposition,
            uint options, IntPtr descriptor, string operation) {
        if (Marshal.SizeOf(typeof(UnicodeString)) != (IntPtr.Size == 8 ? 16 : 8) ||
            Marshal.SizeOf(typeof(ObjectAttributes)) != (IntPtr.Size == 8 ? 48 : 24) ||
            Marshal.SizeOf(typeof(IoStatusBlock)) != 2*IntPtr.Size)
            throw new PlatformNotSupportedException("Native file-creation ABI differs from Windows");
        if (String.IsNullOrEmpty(leaf) || leaf.IndexOfAny(new char[]{'\\', '/', ':', '\0'}) >= 0 || leaf == "." || leaf == "..")
            throw new ArgumentException("The name must be a single leaf");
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
            int error = NtCreateFile(out raw, access, ref attributes, out status, IntPtr.Zero,
                0x80, share, disposition, options, IntPtr.Zero, 0);
            var file = new SafeFileHandle(raw, true);
            if (error < 0 || file.IsInvalid) {
                file.Dispose();
                throw new Win32Exception(error < 0 ? (int)RtlNtStatusToDosError(error) : 6, operation);
            }
            return file;
        } finally {
            if (held) root.DangerousRelease();
            if (name != IntPtr.Zero) Marshal.FreeHGlobal(name);
            Marshal.FreeHGlobal(text);
        }
    }
    static SafeFileHandle CreateBackupFile(SafeFileHandle root, string leaf, IntPtr descriptor) {
        // FILE_CREATE cannot replace an existing object. Any reparse
        // encountered during that relative native lookup is refused; no DOS
        // path is resolved if a writer changes the root after Pin().
        return OpenRelative(root, leaf, 0x120116, 1, 2, 0x20 | 0x40 | 0x00200000, descriptor, "Create root-relative ACL backup");
    }
    static HeldBackup Backup(SafeFileHandle root, string path, string desktop, RawSecurityDescriptor original) {
        return BackupObject(root, path, path, desktop, original, false);
    }
    // The backup of the security of objectPath: the directory itself, or (file)
    // one of its files. It is written into the held directory root.
    static HeldBackup BackupObject(SafeFileHandle root, string path, string objectPath, string desktop,
            RawSecurityDescriptor original, bool file) {
        // Only the single random leaf is resolved against the pinned root handle.
        // The DOS path is retained for reporting only. The restricted backup is
        // held without delete sharing across mutation and security readback.
        string leaf = (file ? ".gesher-file-dacl-" : ".gesher-root-dacl-") + Guid.NewGuid().ToString("N") + ".txt";
        string destination = Path.Combine(path, leaf);
        IntPtr descriptor; uint size;
        // Owned by Administrators whatever the administrator's default owner,
        // so a later repair finds an administrator's file here, never one of
        // the desktop user's.
        Check(ConvertStringSecurityDescriptorToSecurityDescriptor("O:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;RC;;;OW)", 1, out descriptor, out size), "Create backup security");
        try {
            var handle = CreateBackupFile(root, leaf, descriptor);
            FileStream stream = null;
            try {
                stream = new FileStream(handle, FileAccess.Write);
                string text = (file ? "Gesher protected file DACL backup v1" : "Gesher protected root DACL backup v1") +
                    "\r\nPath: " + objectPath + "\r\nDesktop SID: " + desktop +
                    "\r\nCreated UTC: " + DateTime.UtcNow.ToString("o") + "\r\nOriginal owner/DACL SDDL: " +
                    original.GetSddlForm(AccessControlSections.Owner | AccessControlSections.Access) +
                    "\r\nOriginal DACL base64: " + Convert.ToBase64String(Bytes(original.DiscretionaryAcl)) + "\r\n";
                byte[] content = new UTF8Encoding(false).GetBytes(text); stream.Write(content, 0, content.Length); stream.Flush(true);
                return new HeldBackup { Path=destination, Stream=stream };
            } catch { if (stream != null) stream.Dispose(); else handle.Dispose(); throw; }
        } finally { LocalFree(descriptor); }
    }
    // A local account or a Microsoft Entra ID account: the desktop users the
    // broker names its per-user directory after. Never a group or service.
    public static string DesktopUser(string desktopSid) {
        var desktop = new SecurityIdentifier(desktopSid);
        if (!System.Text.RegularExpressions.Regex.IsMatch(desktop.Value, @"\AS-1-(?:5-21|12-1)-(?:[0-9]+-){3}[0-9]+\z"))
            throw new ArgumentException("Specify the original desktop user's S-1-5-21 or S-1-12-1 SID");
        return desktop.Value;
    }
    public static string Repair(string programData, string desktopSid) { return Repair(programData, desktopSid, false); }
    // ownerRoot: the desktop user's own directory below the container
    // (startup stage data.desktop-owner-root.validate), which the broker
    // creates with the same SYSTEM-owned protected DACL and runtime traverse grant.
    public static string Repair(string programData, string desktopSid, bool ownerRoot) {
        using (var identity = WindowsIdentity.GetCurrent()) {
            var principal = new WindowsPrincipal(identity);
            if (!principal.IsInRole(WindowsBuiltInRole.Administrator)) throw new InvalidOperationException("Run Windows PowerShell as administrator");
        }
        string desktop = DesktopUser(desktopSid);
        string runtime = ((SecurityIdentifier)new NTAccount("NT SERVICE", "GesherProtectedRuntime").Translate(typeof(SecurityIdentifier))).Value;
        return ownerRoot ? RepairOwnerRootAtAnchor(programData, desktop, runtime) : RepairAtAnchor(programData, desktop, runtime);
    }
    // Same production path used by isolated Windows fixtures; only the anchor and
    // exact runtime SID differ. No arbitrary target child path can be supplied.
    public static string RepairAtAnchor(string anchor, string desktop, string runtime) {
        return RepairPinned(anchor, desktop, runtime, false);
    }
    // The desktop user's directory, named by that user's validated SID: the only
    // name below the container this helper ever opens.
    public static string RepairOwnerRootAtAnchor(string anchor, string desktop, string runtime) {
        return RepairPinned(anchor, DesktopUser(desktop), runtime, true);
    }
    static string RepairPinned(string anchor, string desktop, string runtime, bool ownerRoot) {
        anchor = Path.GetFullPath(anchor).TrimEnd('\\');
        string drive = Path.GetPathRoot(anchor);
        if (String.IsNullOrEmpty(drive) || drive.Length != 3 || drive[1] != ':' || GetDriveType(drive) != 3)
            throw new Refused("Only a fixed local drive is supported", true);
        string container = Path.Combine(anchor, Container);
        string path = ownerRoot ? Path.Combine(container, desktop) : container;
        var pins = new List<SafeFileHandle>();
        try {
            // Every component is opened without following reparse points and held
            // without FILE_SHARE_DELETE until security verification is complete.
            string current = drive;
            pins.Add(Pin(current, false));
            foreach (string part in anchor.Substring(drive.Length).Split(new char[]{'\\'}, StringSplitOptions.RemoveEmptyEntries)) {
                current = Path.Combine(current, part); pins.Add(Pin(current, false));
            }
            if (ownerRoot) pins.Add(PinTarget(container, false));
            var root = PinTarget(path, true); pins.Add(root);
            var original = Read(root); var repaired = ValidatedAcl(original, desktop, runtime);
            return RemoveGrant(root, path, desktop, original, repaired);
        } finally { for (int i=pins.Count-1; i>=0; i--) pins[i].Dispose(); }
    }
    // Backs up, then removes the validated Explorer grant from this one held
    // directory, and verifies the result on the same object.
    static string RemoveGrant(SafeFileHandle root, string path, string desktop, RawSecurityDescriptor original, RawAcl repaired) {
        return RemoveAce(root, root, path, path, desktop, original, repaired, false);
    }
    // Backs up the security of target (the held directory root itself, or with
    // file one of its files) into root, removes the validated entry from
    // target's DACL alone, and verifies the result on the same object.
    static string RemoveAce(SafeFileHandle target, SafeFileHandle root, string path, string objectPath, string desktop,
            RawSecurityDescriptor original, RawAcl repaired, bool file) {
        string noun = file ? "File" : "Root";
        using (var heldBackup = BackupObject(root, path, objectPath, desktop, original, file)) {
            string backup = heldBackup.Path;
            var before = Read(target);
            if (before.Owner.Value != original.Owner.Value || before.ControlFlags != original.ControlFlags ||
                !Equal(Bytes(before.DiscretionaryAcl), Bytes(original.DiscretionaryAcl)) || (file && !SingleFile(target)))
                // Not a refusal: a backup was already written, so this is an
                // unfinished repair (exit code Failed), not "nothing changed".
                throw new InvalidOperationException(noun + " security changed during backup; no repair performed. Backup: " + backup);
            byte[] bytes = Bytes(repaired);
            // SetSecurityInfo performs user-mode automatic inheritance over
            // existing descendants on supported Windows hosts, even though its
            // handle was requested with MAXIMUM_ALLOWED. The native operation
            // targets this held object only. No child is opened or rewritten.
            // Only DACL_SECURITY_INFORMATION is supplied: owner/group/SACL are
            // not part of this mutation. Retain the original DACL control bits.
            var controls = ControlFlags.SelfRelative | ControlFlags.DiscretionaryAclPresent |
                (original.ControlFlags & (ControlFlags.DiscretionaryAclProtected |
                ControlFlags.DiscretionaryAclAutoInherited | ControlFlags.DiscretionaryAclAutoInheritRequired));
            var replacement = new RawSecurityDescriptor(controls, original.Owner, original.Group, null, repaired);
            byte[] descriptor = new byte[replacement.BinaryLength]; replacement.GetBinaryForm(descriptor, 0);
            int error = NtSetSecurityObject(target, DaclInformation, descriptor);
            if (error < 0) throw new Win32Exception((int)RtlNtStatusToDosError(error), "Write " + noun.ToLowerInvariant() + " DACL. Backup: " + backup);
            var after = Read(target);
            if (after.Owner.Value != original.Owner.Value ||
                (after.ControlFlags & ControlFlags.DiscretionaryAclProtected) != (original.ControlFlags & ControlFlags.DiscretionaryAclProtected) ||
                !Equal(Bytes(after.DiscretionaryAcl), bytes))
                throw new InvalidOperationException(noun + " ACL readback differs; export diagnostics. Backup: " + backup);
            return backup;
        }
    }
    // Whether the DACL names the desktop user at all. A directory without such
    // an entry is not this repair's concern and is left exactly as it is.
    static bool NamesDesktop(RawSecurityDescriptor descriptor, string desktop) {
        if (descriptor.DiscretionaryAcl == null) return false;
        foreach (GenericAce item in descriptor.DiscretionaryAcl) {
            var known = item as KnownAce;
            if (known != null && known.SecurityIdentifier.Value == desktop) return true;
        }
        return false;
    }
    // Whether the DACL holds an entry for the desktop user that it inherited.
    static bool InheritsDesktop(RawSecurityDescriptor descriptor, string desktop) {
        if (descriptor.DiscretionaryAcl == null) return false;
        foreach (GenericAce item in descriptor.DiscretionaryAcl) {
            var known = item as KnownAce;
            if (known != null && known.SecurityIdentifier.Value == desktop && (item.AceFlags & AceFlags.Inherited) != 0) return true;
        }
        return false;
    }
    static void StillReal(SafeFileHandle handle, string path) {
        FileInformation info; Check(GetFileInformationByHandle(handle, out info), "Inspect " + path);
        if ((info.Attributes & 0x10) == 0 || (info.Attributes & 0x400) != 0)
            throw new Refused("Not a real directory: " + path, true);
    }
    // A plain file with one name: not a directory, not a reparse point, no
    // second hard link.
    static bool SingleFile(SafeFileHandle handle) {
        FileInformation info;
        if (!GetFileInformationByHandle(handle, out info)) return false;
        return (info.Attributes & (0x10 | 0x400)) == 0 && info.Links == 1;
    }
    const string Broker = "Gesher Raw USB Broker", InstallationState = "installation-state";
    const int MaximumProfiles = 64, MaximumEntries = 4096;
    static readonly System.Text.RegularExpressions.Regex ProfileName =
        new System.Text.RegularExpressions.Regex(@"\Adesktop-[0-9a-f]{64}\z");
    // Trustees a file in the installation-state chain that this repair leaves
    // as it is may grant access to: SYSTEM, Administrators, OWNER RIGHTS (the
    // owner is SYSTEM or Administrators), service SIDs (the protected
    // runtime's own identity) and AppContainer packages (the device's system
    // server), as on the broker's protected journals. None of them is the
    // desktop user or a group the desktop user belongs to.
    static bool TrustedFileTrustee(string sid) {
        return sid == "S-1-5-18" || sid == "S-1-5-32-544" || sid == "S-1-3-4" || sid.StartsWith("S-1-5-80-", StringComparison.Ordinal) || PackageSid(sid);
    }
    // A file directly in a directory of the chain that is repaired. Explorer's
    // Continue gave each file there that inherits its permissions an inherited
    // copy of the grant (INHERITED_ACE, full control), and the broker reads
    // some of these files (documents-drive, revoked.* markers) without
    // checking their permissions. Returns the DACL without that inherited
    // copy, or null when the file holds no entry for the desktop user (it is
    // then left as it is). The file must be owned by SYSTEM or Administrators
    // (a file the desktop user created is owned by that user) and grant
    // access only to trusted trustees; any other entry for the desktop user
    // (explicit, another mask, a deny) is refused. A file that is changed must
    // hold nothing but what it inherited from its directory: the broker
    // creates documents-drive, its .pending copies and the revoked.* markers
    // with default security, so they carry only the directory's inherited
    // SYSTEM and Administrators entries besides the grant. Any other entry
    // there (explicit, or for another trustee, a deny included) is refused.
    static RawAcl ValidatedFileAcl(RawSecurityDescriptor original, string desktop, string path) {
        if (original.Owner == null || (original.Owner.Value != "S-1-5-18" && original.Owner.Value != "S-1-5-32-544"))
            throw Refuse("Expected a SYSTEM- or Administrators-owned file: " + path + "; no repair performed");
        if (original.DiscretionaryAcl == null) throw Refuse("A file without access control: " + path + "; no repair performed");
        int removed = 0; bool inheritedOnly = true;
        var result = new RawAcl(original.DiscretionaryAcl.Revision, original.DiscretionaryAcl.Count);
        foreach (GenericAce item in original.DiscretionaryAcl) {
            var qualified = item as QualifiedAce;
            if (qualified == null) throw Refuse("Unsupported ACE on " + path + "; no repair performed");
            string sid = qualified.SecurityIdentifier.Value;
            if (sid == desktop) {
                var ace = item as CommonAce;
                if (ace == null || ace.IsCallback || ace.AceQualifier != AceQualifier.AccessAllowed ||
                    ace.AceFlags != AceFlags.Inherited || ace.AccessMask != FullControl || ++removed != 1)
                    throw Refuse("The desktop user's entry on " + path + " is not the inherited Explorer grant; no repair performed");
                continue;
            }
            if (qualified.AceQualifier == AceQualifier.AccessAllowed) {
                if (!TrustedFileTrustee(sid)) throw Refuse("Unrecognized trustee " + sid + " on " + path + "; no repair performed");
            } else if (qualified.AceQualifier != AceQualifier.AccessDenied)
                throw Refuse("Unsupported ACE on " + path + "; no repair performed");
            var common = item as CommonAce;
            if (common == null || common.IsCallback || common.AceQualifier != AceQualifier.AccessAllowed ||
                common.AceFlags != AceFlags.Inherited || (sid != "S-1-5-18" && sid != "S-1-5-32-544"))
                inheritedOnly = false;
            result.InsertAce(result.Count, item.Copy());
        }
        if (removed == 0) return null;
        if ((original.ControlFlags & ControlFlags.DiscretionaryAclProtected) != 0)
            throw Refuse("An inherited entry on the protected file " + path + "; no repair performed");
        if (!inheritedOnly)
            throw Refuse("The file " + path + " has entries besides the ones it inherited for SYSTEM, Administrators and the desktop user; no repair performed");
        return result;
    }
    // A file directly in a desktop profile root (InspectEntry without
    // repairFiles). Gesher keeps no file there, and Explorer's Continue on the
    // profile root gave each file there that inherits its permissions an
    // inherited copy of the grant, so a file that names the desktop user at
    // all, that the desktop user owns, or that is owned by or gives access to
    // anyone but trusted trustees (TrustedFileTrustee, OWNER RIGHTS not as
    // the owner) is refused; it is never changed.
    static void CheckKeptFile(RawSecurityDescriptor original, string desktop, string path) {
        if (original.Owner == null || original.Owner.Value == "S-1-3-4" || !TrustedFileTrustee(original.Owner.Value))
            throw Refuse("The file " + path + " is not owned by SYSTEM, Administrators or a service; no repair performed");
        if (original.DiscretionaryAcl == null) throw Refuse("A file without access control: " + path + "; no repair performed");
        if (NamesDesktop(original, desktop))
            throw Refuse("The file " + path + " has an entry for the desktop user, and Gesher keeps no file there; no repair performed");
        foreach (GenericAce item in original.DiscretionaryAcl) {
            var qualified = item as QualifiedAce;
            if (qualified == null) throw Refuse("Unsupported ACE on " + path + "; no repair performed");
            if (qualified.AceQualifier == AceQualifier.AccessAllowed) {
                if (!TrustedFileTrustee(qualified.SecurityIdentifier.Value))
                    throw Refuse("Unrecognized trustee " + qualified.SecurityIdentifier.Value + " on " + path + "; no repair performed");
            } else if (qualified.AceQualifier != AceQualifier.AccessDenied)
                throw Refuse("Unsupported ACE on " + path + "; no repair performed");
        }
    }
    sealed class FileRepair {
        public SafeFileHandle Handle; public string Path; public int Folder;
        public RawSecurityDescriptor Original; public RawAcl Repaired;
    }
    struct Entry { public string Name; public uint Attributes; }
    // The direct entries of the held directory (at most limit), listed through
    // the handle itself (FileIdBothDirectoryInfo), so the listing is of the
    // pinned directory, never of whatever its path names now, and no path
    // length limit applies. path is for messages only.
    static List<Entry> ListEntries(SafeFileHandle directory, string path, int limit) {
        var entries = new List<Entry>();
        byte[] buffer = new byte[65536];
        bool first = true;
        while (true) {
            // FileIdBothDirectoryRestartInfo (11) starts again at the first
            // entry; FileIdBothDirectoryInfo (10) continues the listing.
            if (!GetFileInformationByHandleEx(directory, first ? 11 : 10, buffer, (uint)buffer.Length)) {
                int error = Marshal.GetLastWin32Error();
                if (error == 18) break; // ERROR_NO_MORE_FILES
                if (error == 5) throw Refuse("Cannot list " + path + "; no repair performed");
                throw new Win32Exception(error, "List " + path);
            }
            first = false;
            int offset = 0;
            while (true) {
                // FILE_ID_BOTH_DIR_INFO: NextEntryOffset at 0, FileAttributes at
                // 56, FileNameLength (bytes) at 60, FileName at 104.
                if (offset < 0 || offset > buffer.Length - 104) throw new InvalidOperationException("Malformed listing of " + path);
                int next = BitConverter.ToInt32(buffer, offset);
                uint attributes = BitConverter.ToUInt32(buffer, offset + 56);
                int length = BitConverter.ToInt32(buffer, offset + 60);
                if (length <= 0 || (length & 1) != 0 || length > buffer.Length - offset - 104)
                    throw new InvalidOperationException("Malformed listing of " + path);
                string name = Encoding.Unicode.GetString(buffer, offset + 104, length);
                if (name != "." && name != "..") {
                    if (entries.Count >= limit) throw Refuse("Too many entries in " + path + "; no repair performed");
                    entries.Add(new Entry { Name=name, Attributes=attributes });
                }
                if (next == 0) break;
                if (next < 104 || next > buffer.Length - offset) throw new InvalidOperationException("Malformed listing of " + path);
                offset += next;
            }
        }
        return entries;
    }
    // Opens one direct entry of the held directory root (path) relative to
    // root without following links, and checks it. A link or a file with a
    // second hard link is refused as a link. A directory is left as it is
    // unless the desktop user owns it or it inherited an entry for the
    // desktop user: Gesher creates every directory it keeps here with a
    // protected DACL, so such a directory is not Gesher's (and only the
    // desktop user, while the grant was there, could have created one the
    // desktop user owns); what is below it is not checked. Returns the file
    // to repair, held with READ_CONTROL, or null when the entry is left as it
    // is. Without repairFiles (a desktop profile root, where Gesher keeps no
    // files) no file is repaired: a file there that the desktop user owns,
    // that names the desktop user at all or that gives access to anyone but
    // trusted trustees is refused, and any other file is left as it is.
    static FileRepair InspectEntry(SafeFileHandle root, string path, string leaf, string desktop, bool repairFiles) {
        string child = Path.Combine(path, leaf);
        SafeFileHandle handle;
        try { handle = OpenRelative(root, leaf, ReadControl | ReadAttributes | Synchronize, 7, 1, 0x20 | 0x00200000, IntPtr.Zero, "Open " + child); }
        catch (Win32Exception e) {
            // ERROR_REPARSE_POINT_ENCOUNTERED: a link on the way.
            if (e.NativeErrorCode == 4395) throw new Refused("A link is at " + child + "; no repair performed", true);
            if (e.NativeErrorCode == 5) throw Refuse("Cannot read the permissions of " + child + "; no repair performed");
            throw;
        }
        bool kept = false;
        try {
            FileInformation info; Check(GetFileInformationByHandle(handle, out info), "Inspect " + child);
            if ((info.Attributes & 0x400) != 0) throw new Refused("A link is at " + child + "; no repair performed", true);
            var original = Read(handle);
            if ((info.Attributes & 0x10) != 0) {
                if (original.Owner != null && original.Owner.Value == desktop)
                    throw Refuse("The directory " + child + " belongs to the desktop user; no repair performed");
                if (InheritsDesktop(original, desktop))
                    throw Refuse("The directory " + child + " inherited the Explorer grant; no repair performed");
                return null;
            }
            if (info.Links != 1) throw new Refused("A file with another hard link: " + child + "; no repair performed", true);
            if (!repairFiles) { CheckKeptFile(original, desktop, child); return null; }
            var repaired = ValidatedFileAcl(original, desktop, child);
            if (repaired == null) return null;
            kept = true;
            return new FileRepair { Handle=handle, Path=child, Original=original, Repaired=repaired };
        } finally { if (!kept) handle.Dispose(); }
    }
    // Inspects, before the first change, every direct entry (at most 4096) of
    // the held directory root (path) except the chain's own directories
    // (chain), with InspectEntry. Files to repair are added to files, held
    // with WRITE_DAC.
    static void InspectEntries(SafeFileHandle root, string path, int folder, Dictionary<string, bool> chain, string desktop,
            List<FileRepair> files, bool repairFiles) {
        foreach (Entry entry in ListEntries(root, path, MaximumEntries)) {
            if (chain.ContainsKey(entry.Name)) continue;
            var file = InspectEntry(root, path, entry.Name, desktop, repairFiles);
            if (file != null) files.Add(Writable(file, folder));
        }
    }
    // The same file object as file (held with READ_CONTROL, which is
    // closed), now with WRITE_DAC: no second lookup by name.
    static FileRepair Writable(FileRepair file, int folder) {
        try {
            var writable = ReOpenFile(file.Handle, ReadControl | WriteDac | ReadAttributes | Synchronize, 7, 0x00200000);
            if (writable.IsInvalid) {
                int error = Marshal.GetLastWin32Error(); writable.Dispose();
                if (error == 5) throw Refuse("Cannot change the permissions of " + file.Path + "; no repair performed");
                throw new Win32Exception(error, "Reopen " + file.Path);
            }
            return new FileRepair { Handle=writable, Path=file.Path, Folder=folder, Original=file.Original, Repaired=file.Repaired };
        } finally { file.Handle.Dispose(); }
    }
    // After the held directory root (path) was repaired: its direct entries
    // (except the chain's own directories) that InspectEntries would not leave
    // as they are now. While the grant was on the directory, until the
    // repair removed it, the desktop user could still create, replace or
    // relink entries there after they were checked. Any entry that the check
    // before the first change would refuse or change (for example one owned by
    // the desktop user, carrying the inherited grant, granting access to
    // another trustee, a link or a file with a second hard link), or more
    // entries than that check allows, is returned, and the repair is reported
    // unfinished. An entry that disappeared meanwhile is skipped. limit is
    // the number of entries checked before plus the backups written here since.
    static List<string> Unrepaired(SafeFileHandle root, string path, Dictionary<string, bool> chain, string desktop, int limit, bool repairFiles) {
        var found = new List<string>();
        List<Entry> entries;
        try { entries = ListEntries(root, path, limit); }
        catch (Refused e) { found.Add(e.Message); return found; }
        foreach (Entry entry in entries) {
            if (chain.ContainsKey(entry.Name)) continue;
            string child = Path.Combine(path, entry.Name);
            try {
                var file = InspectEntry(root, path, entry.Name, desktop, repairFiles);
                if (file != null) { file.Handle.Dispose(); found.Add(child); }
            } catch (Refused) { found.Add(child); }
            catch (Win32Exception e) {
                if (e.NativeErrorCode == 2 || e.NativeErrorCode == 3) continue;
                found.Add(child);
            }
        }
        return found;
    }
    // The names of the desktop-<profile hash> directories (at most 64) in
    // the held desktop user's directory (path), in ordinal order. Listed
    // through the held directory: neither a path length limit nor a change
    // of what the path names applies. At most as many entries as a directory
    // to repair may hold, besides the profile directories; more are refused
    // before anything changes. No other name is ever opened.
    static List<string> ProfileNames(SafeFileHandle owner, string path) {
        var names = new List<string>();
        foreach (Entry child in ListEntries(owner, path, MaximumEntries + MaximumProfiles)) {
            string name = child.Name;
            if ((child.Attributes & 0x10) == 0 || !ProfileName.IsMatch(name)) continue;
            if (names.Count == MaximumProfiles) throw Refuse("Too many profile directories; no repair performed");
            names.Add(name);
        }
        names.Sort(StringComparer.Ordinal);
        return names;
    }
    // The broker's installation-state chain for one desktop user, below its
    // installation directory: installation-state (startup stage
    // data.installation-state-root, level 0), its <desktop SID> directory
    // (data.installation-state-owner, level 1) and that directory's
    // desktop-<profile hash> directories (data.installation-state-profile,
    // level 2). The broker creates each with a SYSTEM-owned protected DACL of
    // SYSTEM and Administrators only, and validates it with no runtime user and
    // no packages. Every directory of the chain that names the desktop user is
    // repaired when its only deviation is the Explorer grant; the others are
    // left as they are. The directory at level (any profile directory, for
    // level 2) must carry that grant. The files directly in each directory
    // repaired lose the inherited copy of the grant too (ValidatedFileAcl).
    // Everything is pinned and validated before the first change, so a
    // refusal changes nothing. After the last change the entries of each
    // directory repaired are checked again (Unrepaired).
    public static string RepairInstallationState(string programFiles, string desktopSid, int level) {
        using (var identity = WindowsIdentity.GetCurrent()) {
            var principal = new WindowsPrincipal(identity);
            if (!principal.IsInRole(WindowsBuiltInRole.Administrator)) throw new InvalidOperationException("Run Windows PowerShell as administrator");
        }
        return RepairInstallationStateAtAnchor(programFiles, desktopSid, level);
    }
    // Same production path used by isolated Windows fixtures: only the anchor
    // (the Program Files directory) differs.
    public static string RepairInstallationStateAtAnchor(string anchor, string desktopSid, int level) {
        if (level < 0 || level > 2) throw new ArgumentOutOfRangeException("level");
        string desktop = DesktopUser(desktopSid);
        anchor = Path.GetFullPath(anchor).TrimEnd('\\');
        string drive = Path.GetPathRoot(anchor);
        if (String.IsNullOrEmpty(drive) || drive.Length != 3 || drive[1] != ':' || GetDriveType(drive) != 3)
            throw new Refused("Only a fixed local drive is supported", true);
        string state = Path.Combine(Path.Combine(anchor, Broker), InstallationState);
        string owner = Path.Combine(state, desktop);
        var pins = new List<SafeFileHandle>(); var pinned = new List<string>();
        var files = new List<FileRepair>();
        try {
            string current = drive;
            pins.Add(Pin(current, false)); pinned.Add(current);
            foreach (string part in anchor.Substring(drive.Length).Split(new char[]{'\\'}, StringSplitOptions.RemoveEmptyEntries)) {
                current = Path.Combine(current, part); pins.Add(Pin(current, false)); pinned.Add(current);
            }
            pins.Add(PinTarget(Path.Combine(anchor, Broker), false)); pinned.Add(Path.Combine(anchor, Broker));
            var paths = new List<string>(); var handles = new List<SafeFileHandle>();
            var levels = new List<int>();
            var stateHandle = PinTarget(state, true); pins.Add(stateHandle); pinned.Add(state);
            paths.Add(state); handles.Add(stateHandle); levels.Add(0);
            SafeFileHandle ownerHandle = null;
            try { ownerHandle = PinTarget(owner, true); }
            catch (Missing) { if (level >= 1) throw; }
            if (ownerHandle != null) {
                pins.Add(ownerHandle); pinned.Add(owner); paths.Add(owner); handles.Add(ownerHandle); levels.Add(1);
                var names = ProfileNames(ownerHandle, owner);
                // The record names a profile directory and there is none: no
                // grant to remove (the directory it names no longer exists).
                if (level == 2 && names.Count == 0)
                    throw new Missing("No desktop profile directory exists; no repair performed: " + owner, null);
                foreach (string name in names) {
                    string profile = Path.Combine(owner, name);
                    var handle = PinTarget(profile, true); pins.Add(handle); pinned.Add(profile);
                    paths.Add(profile); handles.Add(handle); levels.Add(2);
                }
            }
            var originals = new RawSecurityDescriptor[handles.Count];
            var repaired = new RawAcl[handles.Count];
            bool named = false;
            for (int i=0; i<handles.Count; i++) {
                originals[i] = Read(handles[i]);
                // The directory the record names is validated whether or not it
                // names the desktop user: without the grant there is nothing to repair.
                if (levels[i] == level && level < 2) { repaired[i] = ValidatedAcl(originals[i], desktop, null, true); named = true; }
                else if (NamesDesktop(originals[i], desktop)) {
                    repaired[i] = ValidatedAcl(originals[i], desktop, null, true);
                    if (levels[i] == level) named = true;
                }
            }
            if (!named) throw Refuse("No desktop profile directory carries the Explorer grant; no repair performed");
            // The files directly in each directory to repair carry an inherited
            // copy of the grant, which removing the directory's entry does not
            // undo: they are validated too, still before the first change.
            var chains = new Dictionary<string, bool>[handles.Count];
            for (int i=0; i<handles.Count; i++) {
                if (repaired[i] == null) continue;
                chains[i] = new Dictionary<string, bool>(StringComparer.OrdinalIgnoreCase);
                for (int j=0; j<paths.Count; j++)
                    if (levels[j] == levels[i] + 1) chains[i][Path.GetFileName(paths[j])] = true;
                InspectEntries(handles[i], paths[i], i, chains[i], desktop, files, true);
            }
            // No component above or in the chain became a link while it was
            // pinned and listed.
            for (int i=0; i<pins.Count; i++) StillReal(pins[i], pinned[i]);
            var backups = new List<string>();
            var written = new int[handles.Count];
            // Files first: until its directory is repaired, an unfinished repair
            // still shows the grant on that directory, so the next run (and
            // the broker's next startup record) finds it again.
            for (int f=0; f<files.Count; f++) {
                var file = files[f];
                try { backups.Add(RemoveAce(file.Handle, handles[file.Folder], paths[file.Folder], file.Path, desktop, file.Original, file.Repaired, true)); written[file.Folder]++; }
                catch (Exception e) {
                    if (backups.Count == 0) throw;
                    throw Unfinished(e, backups);
                }
            }
            for (int i=0; i<handles.Count; i++) {
                if (repaired[i] == null) continue;
                try { backups.Add(RemoveGrant(handles[i], paths[i], desktop, originals[i], repaired[i])); written[i]++; }
                catch (Exception e) {
                    if (backups.Count == 0) throw;
                    throw Unfinished(e, backups);
                }
            }
            // The directories no longer give the desktop user access. Until
            // they were repaired, the desktop user could still add or replace
            // entries in them after they were checked: the repair is
            // unfinished if any entry is found that the check would not have
            // left as it is.
            var unrepaired = new List<string>();
            try {
                for (int i=0; i<handles.Count; i++) {
                    if (repaired[i] == null) continue;
                    unrepaired.AddRange(Unrepaired(handles[i], paths[i], chains[i], desktop, MaximumEntries + written[i], true));
                }
            } catch (Exception e) { throw Unfinished(e, backups); }
            if (unrepaired.Count > 0) throw LateEntries(unrepaired, backups);
            return String.Join("; ", backups.ToArray());
        } finally {
            for (int f=files.Count-1; f>=0; f--) files[f].Handle.Dispose();
            for (int i=pins.Count-1; i>=0; i--) pins[i].Dispose();
        }
    }
    // A desktop profile root (startup stage data.desktop-private-root.validate):
    // Gesher Protected Android\<desktop SID>\desktop-<profile hash>. The broker
    // creates it with a protected DACL of SYSTEM and Administrators full
    // control, then gives the protected runtime and the device's system server
    // (an AppContainer package) inheritable full control there, and validates
    // it accepting only those, other AppContainer packages and OWNER RIGHTS
    // limited to read control (PrivateDirectory with the runtime user and
    // packages). Returns the DACL without exactly one Explorer grant; every
    // other entry is kept as it is. The owner (SYSTEM or, as the broker
    // accepts it, Administrators) is left as it is.
    static RawAcl ValidatedPrivateRootAcl(RawSecurityDescriptor original, string desktop, string runtime) {
        if (original.Owner == null || (original.Owner.Value != "S-1-5-18" && original.Owner.Value != "S-1-5-32-544") ||
            original.DiscretionaryAcl == null || (original.ControlFlags & ControlFlags.DiscretionaryAclProtected) == 0)
            throw Refuse("Expected a SYSTEM- or Administrators-owned protected DACL; no repair performed");
        const AceFlags inheritable = AceFlags.ObjectInherit | AceFlags.ContainerInherit;
        bool system = false, administrators = false; int removed = 0;
        var result = new RawAcl(original.DiscretionaryAcl.Revision, original.DiscretionaryAcl.Count);
        foreach (GenericAce item in original.DiscretionaryAcl) {
            var ace = item as CommonAce;
            if (ace == null || ace.IsCallback || ace.AceQualifier != AceQualifier.AccessAllowed)
                throw Refuse("Unsupported ACE; no repair performed");
            string sid = ace.SecurityIdentifier.Value;
            if (sid == desktop) {
                if (ace.AceFlags != inheritable || ace.AccessMask != FullControl || ++removed != 1)
                    throw Refuse("Desktop grant differs from Explorer Continue; no repair performed");
                continue;
            }
            if (sid == "S-1-5-18" || sid == "S-1-5-32-544") {
                if (ace.AccessMask != FullControl || ace.AceFlags != inheritable)
                    throw Refuse("Unexpected administrator/system grant; no repair performed");
                if (sid == "S-1-5-18") system = true; else administrators = true;
            } else if (sid == runtime || PackageSid(sid)) {
                // Whatever access the broker gave them, but its own entries:
                // never inherited, never inherit-only.
                if (ace.AceFlags != inheritable && ace.AceFlags != AceFlags.None)
                    throw Refuse("Unexpected runtime/package grant; no repair performed");
            } else if (sid == "S-1-3-4") {
                if (ace.AccessMask != ReadControl || (ace.AceFlags != inheritable && ace.AceFlags != AceFlags.None))
                    throw Refuse("Unexpected OWNER RIGHTS grant; no repair performed");
            } else throw Refuse("Unrecognized trustee " + sid + "; no repair performed");
            result.InsertAce(result.Count, item.Copy());
        }
        if (!system || !administrators || removed != 1)
            throw Refuse("Expected exactly one Explorer grant and full SYSTEM/Administrators grants; no repair performed");
        return result;
    }
    // The desktop user's profile roots (startup stage
    // data.desktop-private-root.validate): each desktop-<profile hash>
    // directory (at most 64) in Gesher Protected Android\<desktop SID> that
    // names the desktop user loses its Explorer grant, in one run; at least
    // one must carry it. Continue there also gave every entry directly in it
    // that inherits its permissions an inherited copy of the grant, and their
    // own entries in turn. Gesher creates every directory it keeps there
    // (data, stage, logs, tmp, retired-app-state and the portable profile's
    // imported and previous data) with a protected DACL, where Windows stops
    // that propagation, so the application data below them never got it, and
    // keeps no file there. So every entry directly in a profile root to repair
    // is checked before the first change and none is changed: a directory
    // that inherited the grant or that the desktop user owns, a file that
    // names the desktop user or grants anyone but trusted trustees, a link or
    // a file with a second hard link is refused (InspectEntry without
    // repairFiles), since removing the root's entry would not undo Continue
    // below it. Nothing below the profile roots is opened or changed. After
    // the last change the entries are checked again (Unrepaired).
    public static string RepairPrivateRoot(string programData, string desktopSid) {
        using (var identity = WindowsIdentity.GetCurrent()) {
            var principal = new WindowsPrincipal(identity);
            if (!principal.IsInRole(WindowsBuiltInRole.Administrator)) throw new InvalidOperationException("Run Windows PowerShell as administrator");
        }
        string runtime = ((SecurityIdentifier)new NTAccount("NT SERVICE", "GesherProtectedRuntime").Translate(typeof(SecurityIdentifier))).Value;
        return RepairPrivateRootAtAnchor(programData, desktopSid, runtime);
    }
    // Same production path used by isolated Windows fixtures: only the anchor
    // (the ProgramData directory) and the exact runtime SID differ.
    public static string RepairPrivateRootAtAnchor(string anchor, string desktopSid, string runtime) {
        string desktop = DesktopUser(desktopSid);
        anchor = Path.GetFullPath(anchor).TrimEnd('\\');
        string drive = Path.GetPathRoot(anchor);
        if (String.IsNullOrEmpty(drive) || drive.Length != 3 || drive[1] != ':' || GetDriveType(drive) != 3)
            throw new Refused("Only a fixed local drive is supported", true);
        string container = Path.Combine(anchor, Container);
        string owner = Path.Combine(container, desktop);
        var pins = new List<SafeFileHandle>(); var pinned = new List<string>();
        try {
            string current = drive;
            pins.Add(Pin(current, false)); pinned.Add(current);
            foreach (string part in anchor.Substring(drive.Length).Split(new char[]{'\\'}, StringSplitOptions.RemoveEmptyEntries)) {
                current = Path.Combine(current, part); pins.Add(Pin(current, false)); pinned.Add(current);
            }
            pins.Add(PinTarget(container, false)); pinned.Add(container);
            // Listed through the handle (ProfileNames), which needs
            // FILE_LIST_DIRECTORY: a READ_ATTRIBUTES | READ_CONTROL pin is
            // refused the listing (ERROR_ACCESS_DENIED). The broker creates
            // this directory SYSTEM-owned with a protected DACL giving
            // Administrators full control, so an elevated administrator gets
            // it from the DACL; no privilege is enabled. It is not repaired
            // here, so it is never pinned with MAXIMUM_ALLOWED.
            var ownerHandle = PinTargetAccess(owner, ListDirectory | ReadAttributes | ReadControl); pins.Add(ownerHandle); pinned.Add(owner);
            var names = ProfileNames(ownerHandle, owner);
            // No profile root: no grant to remove (the directory the record
            // names no longer exists).
            if (names.Count == 0) throw new Missing("No desktop profile directory exists; no repair performed: " + owner, null);
            var paths = new List<string>(); var handles = new List<SafeFileHandle>();
            foreach (string name in names) {
                string profile = Path.Combine(owner, name);
                var handle = PinTarget(profile, true); pins.Add(handle); pinned.Add(profile);
                paths.Add(profile); handles.Add(handle);
            }
            var originals = new RawSecurityDescriptor[handles.Count];
            var repaired = new RawAcl[handles.Count];
            bool named = false;
            for (int i=0; i<handles.Count; i++) {
                originals[i] = Read(handles[i]);
                if (NamesDesktop(originals[i], desktop)) { repaired[i] = ValidatedPrivateRootAcl(originals[i], desktop, runtime); named = true; }
            }
            if (!named) throw Refuse("No desktop profile directory carries the Explorer grant; no repair performed");
            // What is directly in each profile root to repair is checked too,
            // still before the first change; nothing there is changed.
            var none = new Dictionary<string, bool>();
            var kept = new List<FileRepair>();
            for (int i=0; i<handles.Count; i++)
                if (repaired[i] != null) InspectEntries(handles[i], paths[i], i, none, desktop, kept, false);
            if (kept.Count != 0) throw new InvalidOperationException("A file in a desktop profile root was selected for repair");
            for (int i=0; i<pins.Count; i++) StillReal(pins[i], pinned[i]);
            var backups = new List<string>();
            var written = new int[handles.Count];
            for (int i=0; i<handles.Count; i++) {
                if (repaired[i] == null) continue;
                try { backups.Add(RemoveGrant(handles[i], paths[i], desktop, originals[i], repaired[i])); written[i]++; }
                catch (Exception e) {
                    if (backups.Count == 0) throw;
                    throw Unfinished(e, backups);
                }
            }
            // Until a profile root was repaired, the desktop user could still
            // add or replace entries in it after they were checked.
            var unrepaired = new List<string>();
            try {
                for (int i=0; i<handles.Count; i++) {
                    if (repaired[i] == null) continue;
                    unrepaired.AddRange(Unrepaired(handles[i], paths[i], none, desktop, MaximumEntries + written[i], false));
                }
            } catch (Exception e) { throw Unfinished(e, backups); }
            if (unrepaired.Count > 0) throw LateEntries(unrepaired, backups);
            return String.Join("; ", backups.ToArray());
        } finally { for (int i=pins.Count-1; i>=0; i--) pins[i].Dispose(); }
    }
    // Entries found by the check after the last change: an unfinished repair.
    static InvalidOperationException LateEntries(List<string> unrepaired, List<string> backups) {
        int shown = Math.Min(unrepaired.Count, 8);
        return Unfinished(new InvalidOperationException("Entries were added or changed during the repair that the check before it would refuse or change: " +
            String.Join("; ", unrepaired.GetRange(0, shown).ToArray()) +
            (unrepaired.Count > shown ? " and " + (unrepaired.Count - shown) + " more" : "") + "."), backups);
    }
    // An earlier file or directory was already repaired: an unfinished repair
    // (exit code Failed), never a refusal.
    static InvalidOperationException Unfinished(Exception e, List<string> backups) {
        return new InvalidOperationException(e.Message + " Already repaired, with backups: " + String.Join("; ", backups.ToArray()), e);
    }
    // The logs folder of a desktop profile, Gesher Protected Android\<desktop
    // SID>\desktop-<profile hash>\logs (startup stage
    // data.protected-directories.validate with protected_directory=logs).
    // The broker validates it as it validates the profile root (PrivateDirectory
    // with the runtime user and packages) and gives the protected runtime and
    // the device's system server the same inheritable full control there, so
    // the folder itself is validated as a profile root is
    // (ValidatedPrivateRootAcl). The broker and
    // the device keep only log files there, which inherit the folder's
    // permissions; the broker also gives each process's .logcat an explicit
    // read/write entry for that process's AppContainer package (MakeLogs), and
    // a grant the broker adds to the folder gives the files already there an
    // explicit entry of their own (container::Grant). For an app that runs
    // without isolation the broker also gives the desktop user an explicit
    // read/write entry on that app's .logcat on each start (StartEntry), never
    // on system_server.logcat. Explorer's Continue on logs gave every file
    // there that inherits its permissions an inherited copy of the grant
    // (INHERITED_ACE, full control). Returns that file's DACL without the
    // copy, or null when the file holds no entry for the desktop user (it is
    // then left as it is). The file must be owned by SYSTEM, Administrators or
    // exactly the protected runtime (runtime: a file the device created),
    // never by the desktop user, and grant access only to trusted trustees
    // (TrustedFileTrustee), whether the entry is explicit or inherited. Beside
    // the inherited copy, one explicit allow entry for the desktop user with
    // exactly the broker's read/write mask on an app's .logcat (leaf) is
    // removed with it: the helper cannot tell the broker's entry from one
    // planted there, and the broker gives it again on the app's next start.
    // Any other entry for the desktop user (another explicit entry, another
    // mask, a second copy, a deny, or that entry without the inherited copy)
    // is refused.
    static RawAcl ValidatedLogFileAcl(RawSecurityDescriptor original, string desktop, string runtime, string leaf, string path) {
        if (original.Owner == null || (original.Owner.Value != "S-1-5-18" && original.Owner.Value != "S-1-5-32-544" && original.Owner.Value != runtime))
            throw Refuse("The file " + path + " is not owned by SYSTEM, Administrators or the protected runtime; no repair performed");
        if (original.DiscretionaryAcl == null) throw Refuse("A file without access control: " + path + "; no repair performed");
        int removed = 0, broker = 0;
        var result = new RawAcl(original.DiscretionaryAcl.Revision, original.DiscretionaryAcl.Count);
        foreach (GenericAce item in original.DiscretionaryAcl) {
            var qualified = item as QualifiedAce;
            if (qualified == null) throw Refuse("Unsupported ACE on " + path + "; no repair performed");
            string sid = qualified.SecurityIdentifier.Value;
            if (sid == desktop) {
                var ace = item as CommonAce;
                if (ace != null && !ace.IsCallback && ace.AceQualifier == AceQualifier.AccessAllowed) {
                    if (ace.AceFlags == AceFlags.Inherited && ace.AccessMask == FullControl && ++removed == 1) continue;
                    if (ace.AceFlags == AceFlags.None && ace.AccessMask == LogcatReadWrite && UnisolatedLogcat(leaf) && ++broker == 1) continue;
                }
                throw Refuse("The desktop user's entry on " + path + " is not the inherited Explorer grant or the broker's read/write entry on an app's .logcat; no repair performed");
            }
            if (qualified.AceQualifier == AceQualifier.AccessAllowed) {
                if (!TrustedFileTrustee(sid)) throw Refuse("Unrecognized trustee " + sid + " on " + path + "; no repair performed");
            } else if (qualified.AceQualifier != AceQualifier.AccessDenied)
                throw Refuse("Unsupported ACE on " + path + "; no repair performed");
            result.InsertAce(result.Count, item.Copy());
        }
        if (removed == 0) {
            if (broker == 0) return null;
            throw Refuse("The desktop user's read/write entry on " + path + " comes without the inherited Explorer grant; no repair performed");
        }
        if ((original.ControlFlags & ControlFlags.DiscretionaryAclProtected) != 0)
            throw Refuse("An inherited entry on the protected file " + path + "; no repair performed");
        return result;
    }
    // FILE_GENERIC_READ | FILE_GENERIC_WRITE: the desktop user's entry that
    // StartEntry gives (container::Grant, no inheritance) on the .logcat of
    // an app that runs without isolation.
    const int LogcatReadWrite = 0x12019f;
    // A .logcat the broker gives the desktop user that entry on:
    // <package>.<installation>.logcat, never the system server's.
    static bool UnisolatedLogcat(string leaf) {
        return leaf.Length > ".logcat".Length && leaf.EndsWith(".logcat", StringComparison.Ordinal) &&
            !String.Equals(leaf, "system_server.logcat", StringComparison.OrdinalIgnoreCase);
    }
    // Opens one direct entry of the held logs folder root (path) relative to
    // root without following links, and checks it (ValidatedLogFileAcl).
    // Gesher keeps no folder in logs, so any folder there is refused, as is a
    // link or a file with a second hard link (as a link). Returns the file to
    // repair, held with READ_CONTROL, or null when the file is left as it is.
    static FileRepair InspectLogEntry(SafeFileHandle root, string path, string leaf, string desktop, string runtime) {
        string child = Path.Combine(path, leaf);
        SafeFileHandle handle;
        try { handle = OpenRelative(root, leaf, ReadControl | ReadAttributes | Synchronize, 7, 1, 0x20 | 0x00200000, IntPtr.Zero, "Open " + child); }
        catch (Win32Exception e) {
            // ERROR_REPARSE_POINT_ENCOUNTERED: a link on the way.
            if (e.NativeErrorCode == 4395) throw new Refused("A link is at " + child + "; no repair performed", true);
            if (e.NativeErrorCode == 5) throw Refuse("Cannot read the permissions of " + child + "; no repair performed");
            throw;
        }
        bool kept = false;
        try {
            FileInformation info; Check(GetFileInformationByHandle(handle, out info), "Inspect " + child);
            if ((info.Attributes & 0x400) != 0) throw new Refused("A link is at " + child + "; no repair performed", true);
            if ((info.Attributes & 0x10) != 0)
                throw Refuse("The folder " + child + " is in a logs folder, where Gesher keeps no folder; no repair performed");
            if (info.Links != 1) throw new Refused("A file with another hard link: " + child + "; no repair performed", true);
            var original = Read(handle);
            var repaired = ValidatedLogFileAcl(original, desktop, runtime, leaf, child);
            if (repaired == null) return null;
            kept = true;
            return new FileRepair { Handle=handle, Path=child, Original=original, Repaired=repaired };
        } finally { if (!kept) handle.Dispose(); }
    }
    // Inspects, before the first change, every direct entry (at most 4096) of
    // the held logs folder root (path) with InspectLogEntry. Files to repair
    // are added to files, held with WRITE_DAC.
    static void InspectLogEntries(SafeFileHandle root, string path, int folder, string desktop, string runtime, List<FileRepair> files) {
        foreach (Entry entry in ListEntries(root, path, MaximumEntries)) {
            var file = InspectLogEntry(root, path, entry.Name, desktop, runtime);
            if (file != null) files.Add(Writable(file, folder));
        }
    }
    // After the held logs folder root (path) was repaired: its direct entries
    // that InspectLogEntries would not leave as they are now (see Unrepaired).
    // An entry that disappeared meanwhile is skipped. limit is the number of
    // entries checked before plus the backups written here since.
    static List<string> UnrepairedLogs(SafeFileHandle root, string path, string desktop, string runtime, int limit) {
        var found = new List<string>();
        List<Entry> entries;
        try { entries = ListEntries(root, path, limit); }
        catch (Refused e) { found.Add(e.Message); return found; }
        foreach (Entry entry in entries) {
            string child = Path.Combine(path, entry.Name);
            try {
                var file = InspectLogEntry(root, path, entry.Name, desktop, runtime);
                if (file != null) { file.Handle.Dispose(); found.Add(child); }
            } catch (Refused) { found.Add(child); }
            catch (Win32Exception e) {
                if (e.NativeErrorCode == 2 || e.NativeErrorCode == 3) continue;
                found.Add(child);
            }
        }
        return found;
    }
    const string Logs = "logs";
    // The desktop user's logs folders (startup stage
    // data.protected-directories.validate with protected_directory=logs): the
    // logs folder of each desktop-<profile hash> directory (at most 64) in
    // Gesher Protected Android\<desktop SID> that names the desktop user loses
    // its Explorer grant, in one run; at least one must carry it. Continue on
    // logs also gave every file directly in it that inherits its permissions
    // an inherited copy of the grant, which removing the folder's entry does
    // not undo: those copies are removed too, files first, with the broker's
    // own read/write entry for the desktop user on an unisolated app's
    // .logcat (ValidatedLogFileAcl). Gesher keeps no folder in logs, so a folder there
    // is refused, as is a link or a file with a second hard link. Nothing below
    // logs exists to change, and nothing outside the logs folders (the
    // profile roots and the other folders the broker validates there) is
    // changed: the record names logs alone. Everything is pinned and
    // validated before the first change, so a refusal changes nothing. After
    // the last change the entries of each logs folder repaired are checked
    // again (UnrepairedLogs).
    public static string RepairLogs(string programData, string desktopSid) {
        using (var identity = WindowsIdentity.GetCurrent()) {
            var principal = new WindowsPrincipal(identity);
            if (!principal.IsInRole(WindowsBuiltInRole.Administrator)) throw new InvalidOperationException("Run Windows PowerShell as administrator");
        }
        string runtime = ((SecurityIdentifier)new NTAccount("NT SERVICE", "GesherProtectedRuntime").Translate(typeof(SecurityIdentifier))).Value;
        return RepairLogsAtAnchor(programData, desktopSid, runtime);
    }
    // Same production path used by isolated Windows fixtures: only the anchor
    // (the ProgramData directory) and the exact runtime SID differ.
    public static string RepairLogsAtAnchor(string anchor, string desktopSid, string runtime) {
        string desktop = DesktopUser(desktopSid);
        anchor = Path.GetFullPath(anchor).TrimEnd('\\');
        string drive = Path.GetPathRoot(anchor);
        if (String.IsNullOrEmpty(drive) || drive.Length != 3 || drive[1] != ':' || GetDriveType(drive) != 3)
            throw new Refused("Only a fixed local drive is supported", true);
        string container = Path.Combine(anchor, Container);
        string owner = Path.Combine(container, desktop);
        var pins = new List<SafeFileHandle>(); var pinned = new List<string>();
        var files = new List<FileRepair>();
        try {
            string current = drive;
            pins.Add(Pin(current, false)); pinned.Add(current);
            foreach (string part in anchor.Substring(drive.Length).Split(new char[]{'\\'}, StringSplitOptions.RemoveEmptyEntries)) {
                current = Path.Combine(current, part); pins.Add(Pin(current, false)); pinned.Add(current);
            }
            pins.Add(PinTarget(container, false)); pinned.Add(container);
            // Listed through the handle, as for the profile roots: never pinned writable.
            var ownerHandle = PinTargetAccess(owner, ListDirectory | ReadAttributes | ReadControl); pins.Add(ownerHandle); pinned.Add(owner);
            var names = ProfileNames(ownerHandle, owner);
            if (names.Count == 0) throw new Missing("No desktop profile directory exists; no repair performed: " + owner, null);
            var paths = new List<string>(); var handles = new List<SafeFileHandle>();
            foreach (string name in names) {
                // The profile root is only traversed: pinned without write access.
                string profile = Path.Combine(owner, name);
                pins.Add(PinTarget(profile, false)); pinned.Add(profile);
                string logs = Path.Combine(profile, Logs);
                SafeFileHandle handle;
                // A profile without a logs folder has no grant there; startup makes the folder.
                try { handle = PinTarget(logs, true); }
                catch (Missing) { continue; }
                pins.Add(handle); pinned.Add(logs); paths.Add(logs); handles.Add(handle);
            }
            // No logs folder: no grant to remove (the folder the record names no longer exists).
            if (handles.Count == 0) throw new Missing("No logs folder exists; no repair performed: " + owner, null);
            var originals = new RawSecurityDescriptor[handles.Count];
            var repaired = new RawAcl[handles.Count];
            bool named = false;
            for (int i=0; i<handles.Count; i++) {
                originals[i] = Read(handles[i]);
                if (NamesDesktop(originals[i], desktop)) { repaired[i] = ValidatedPrivateRootAcl(originals[i], desktop, runtime); named = true; }
            }
            if (!named) throw Refuse("No logs folder carries the Explorer grant; no repair performed");
            // The files directly in each logs folder to repair carry an
            // inherited copy of the grant: they are validated too, still
            // before the first change.
            for (int i=0; i<handles.Count; i++)
                if (repaired[i] != null) InspectLogEntries(handles[i], paths[i], i, desktop, runtime, files);
            for (int i=0; i<pins.Count; i++) StillReal(pins[i], pinned[i]);
            var backups = new List<string>();
            var written = new int[handles.Count];
            // Files first: until its folder is repaired, an unfinished repair
            // still shows the grant on that folder, so the next run (and the
            // broker's next startup record) finds it again.
            for (int f=0; f<files.Count; f++) {
                var file = files[f];
                try { backups.Add(RemoveAce(file.Handle, handles[file.Folder], paths[file.Folder], file.Path, desktop, file.Original, file.Repaired, true)); written[file.Folder]++; }
                catch (Exception e) {
                    if (backups.Count == 0) throw;
                    throw Unfinished(e, backups);
                }
            }
            for (int i=0; i<handles.Count; i++) {
                if (repaired[i] == null) continue;
                try { backups.Add(RemoveGrant(handles[i], paths[i], desktop, originals[i], repaired[i])); written[i]++; }
                catch (Exception e) {
                    if (backups.Count == 0) throw;
                    throw Unfinished(e, backups);
                }
            }
            // Until a logs folder was repaired, the desktop user could still
            // add or replace entries in it after they were checked.
            var unrepaired = new List<string>();
            try {
                for (int i=0; i<handles.Count; i++) {
                    if (repaired[i] == null) continue;
                    unrepaired.AddRange(UnrepairedLogs(handles[i], paths[i], desktop, runtime, MaximumEntries + written[i]));
                }
            } catch (Exception e) { throw Unfinished(e, backups); }
            if (unrepaired.Count > 0) throw LateEntries(unrepaired, backups);
            return String.Join("; ", backups.ToArray());
        } finally {
            for (int f=files.Count-1; f>=0; f--) files[f].Handle.Dispose();
            for (int i=pins.Count-1; i>=0; i--) pins[i].Dispose();
        }
    }
    // The 64-bit Program Files directory, as the broker finds it
    // (FOLDERID_ProgramFilesX64), or null where it is unavailable (a 32-bit
    // process).
    public static string ProgramFilesX64() {
        IntPtr raw = IntPtr.Zero;
        try {
            if (SHGetKnownFolderPath(new Guid("6D809377-6AF0-444b-8957-A3773F02200E"), 0x4000, IntPtr.Zero, out raw) < 0 || raw == IntPtr.Zero)
                return null; // KF_FLAG_DONT_VERIFY
            string path = Marshal.PtrToStringUni(raw);
            return String.IsNullOrEmpty(path) ? null : path;
        } finally { if (raw != IntPtr.Zero) CoTaskMemFree(raw); }
    }
}
'@
}
# The 64-bit Program Files directory the broker is installed in, or $null:
# the broker's own FOLDERID_ProgramFilesX64, never the process environment.
# A 32-bit process cannot use that known folder; it reads the same folder from
# the 64-bit registry view instead.
function Get-GesherBrokerProgramFiles {
    Initialize-GesherPermissionRepair
    $programFiles = [GesherPermissionRepair]::ProgramFilesX64()
    if ([string]::IsNullOrWhiteSpace($programFiles)) {
        $hive = [Microsoft.Win32.RegistryKey]::OpenBaseKey([Microsoft.Win32.RegistryHive]::LocalMachine, [Microsoft.Win32.RegistryView]::Registry64)
        try {
            $key = $hive.OpenSubKey('SOFTWARE\Microsoft\Windows\CurrentVersion')
            if ($key) { try { $programFiles = [string]$key.GetValue('ProgramW6432Dir') } finally { $key.Dispose() } }
        } finally { $hive.Dispose() }
    }
    if ([string]::IsNullOrWhiteSpace($programFiles)) { return $null }
    return $programFiles
}
# The installation-state level each InstallationState* target names (see
# RepairInstallationState above).
$script:GesherInstallationStateLevels = @{ InstallationStateRoot = 0; InstallationStateOwner = 1; InstallationStateProfile = 2 }
function Repair-GesherProtectedRootPermissions([string] $DesktopSid,
    [ValidateSet('ProtectedParent','DesktopOwnerRoot','DesktopPrivateRoot','ProtectedLogs','InstallationStateRoot','InstallationStateOwner','InstallationStateProfile')]
    [string] $Target = 'ProtectedParent') {
    Initialize-GesherPermissionRepair
    if ($script:GesherInstallationStateLevels.ContainsKey($Target)) {
        $programFiles = Get-GesherBrokerProgramFiles
        if (-not $programFiles) { throw 'Windows Program Files location is unavailable' }
        return [GesherPermissionRepair]::RepairInstallationState($programFiles, $DesktopSid, $script:GesherInstallationStateLevels[$Target])
    }
    $anchor = [Environment]::GetFolderPath([Environment+SpecialFolder]::CommonApplicationData)
    if ([string]::IsNullOrWhiteSpace($anchor)) { throw 'Windows ProgramData location is unavailable' }
    if ($Target -eq 'DesktopPrivateRoot') { return [GesherPermissionRepair]::RepairPrivateRoot($anchor, $DesktopSid) }
    if ($Target -eq 'ProtectedLogs') { return [GesherPermissionRepair]::RepairLogs($anchor, $DesktopSid) }
    [GesherPermissionRepair]::Repair($anchor, $DesktopSid, $Target -eq 'DesktopOwnerRoot')
}
# Exit codes of -FromStartupRecord. The Control Center shows each one; a
# cancelled administrator prompt never starts this script (ERROR_CANCELLED).
$script:GesherRepairExit = @{ Repaired = 0; Failed = 1; NotApplicable = 10; RefusedPermissions = 11
    RefusedLocation = 12; RecordUnavailable = 13 }
# The directory whose validation the broker's last startup record reports as
# failing with ERROR_ACCESS_DENIED because of an allow entry for the desktop
# user (private_directory_reason=ace_desktop_user), or $null. The record is
# one fixed-format line; its reason code is always its last field. At
# data.protected-directories.validate the field before it,
# protected_directory=<token>, names which of the folders below a profile
# root failed; only logs is repaired.
function Get-GesherStartupRepairTarget([AllowNull()][string] $Record) {
    if ([string]::IsNullOrEmpty($Record)) { return $null }
    $line = $Record.TrimEnd("`r", "`n")
    if ($line.Contains("`n") -or $line.Contains("`r")) { return $null }
    $match = [regex]::Match($line, '\AGesher protected startup: stage=(?<stage>[a-z0-9.-]+) win32=(?<win32>[0-9]+) (?:[^ ]+ )*?(?:protected_directory=(?<directory>[a-z0-9_-]+) )?private_directory_reason=(?<reason>[a-z_]+)\z')
    if (-not $match.Success -or $match.Groups['win32'].Value -cne '5' -or $match.Groups['reason'].Value -cne 'ace_desktop_user') {
        return $null
    }
    switch -CaseSensitive ($match.Groups['stage'].Value) {
        'data.protected-parent.validate' { return 'ProtectedParent' }
        'data.desktop-owner-root.validate' { return 'DesktopOwnerRoot' }
        'data.desktop-private-root.validate' { return 'DesktopPrivateRoot' }
        # The other folders there hold application data, which inherits the grant at any depth.
        'data.protected-directories.validate' { if ($match.Groups['directory'].Value -ceq 'logs') { return 'ProtectedLogs' } }
        'data.installation-state-root' { return 'InstallationStateRoot' }
        'data.installation-state-owner' { return 'InstallationStateOwner' }
        'data.installation-state-profile' { return 'InstallationStateProfile' }
    }
    return $null
}
# The installed broker's last startup record. Only SYSTEM and Administrators
# can read or write it; this helper reads it elevated and never follows a link.
function Read-GesherProtectedStartupRecord {
    $programFiles = Get-GesherBrokerProgramFiles
    if (-not $programFiles) { return $null }
    $path = Join-Path $programFiles 'Gesher Raw USB Broker\protected-startup.log'
    $item = Get-Item -LiteralPath $path -Force -ErrorAction SilentlyContinue
    if (-not $item -or $item.PSIsContainer -or ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -or $item.Length -gt 4096) {
        return $null
    }
    return [IO.File]::ReadAllText($path, [Text.Encoding]::ASCII)
}
# Classifies a repair failure for -FromStartupRecord: a refusal changed nothing,
# and a directory that no longer exists has no grant to remove.
function Get-GesherRepairFailureExit([Exception] $Failure) {
    $cause = $Failure
    while ($cause -is [Management.Automation.MethodInvocationException] -and $null -ne $cause.InnerException) { $cause = $cause.InnerException }
    if ($cause.GetType().FullName -eq 'GesherPermissionRepair+Missing') { return $script:GesherRepairExit.NotApplicable }
    if ($cause.GetType().FullName -eq 'GesherPermissionRepair+Refused') {
        if ($cause.Location) { return $script:GesherRepairExit.RefusedLocation }
        return $script:GesherRepairExit.RefusedPermissions
    }
    return $script:GesherRepairExit.Failed
}
if ($MyInvocation.InvocationName -ne '.') {
    $ErrorActionPreference = 'Stop'
    if ([string]::IsNullOrWhiteSpace($DesktopSid)) { throw 'Specify -DesktopSid with the original desktop user SID from diagnostics.' }
    if ($FromStartupRecord) {
        $record = $null
        try { $record = Read-GesherProtectedStartupRecord } catch { }
        if ($null -eq $record) {
            Write-Output 'The protected startup record could not be read. Nothing was changed.'
            exit $script:GesherRepairExit.RecordUnavailable
        }
        # A separate variable: $Target's ValidateSet would reject $null.
        $recordTarget = Get-GesherStartupRepairTarget $record
        if (-not $recordTarget) {
            Write-Output 'The last protected startup did not fail because of a grant for the desktop user. Nothing was changed.'
            exit $script:GesherRepairExit.NotApplicable
        }
        try { $backup = Repair-GesherProtectedRootPermissions $DesktopSid $recordTarget }
        catch {
            Write-Output $_.Exception.Message
            exit (Get-GesherRepairFailureExit $_.Exception)
        }
        if ($script:GesherInstallationStateLevels.ContainsKey($recordTarget)) {
            Write-Output "Removed only the matching Explorer grants (and their inherited copies on the files directly in them) from the desktop user's installation-state directories ($recordTarget). DACL backups: $backup"
        } elseif ($recordTarget -eq 'DesktopPrivateRoot') {
            Write-Output "Removed only the matching Explorer grants from the desktop user's profile roots ($recordTarget). DACL backups: $backup"
        } elseif ($recordTarget -eq 'ProtectedLogs') {
            Write-Output "Removed only the matching Explorer grants (and their inherited copies on the files directly in them, with the desktop user's read/write entry on an app's .logcat) from the desktop user's logs folders ($recordTarget). DACL backups: $backup"
        } else { Write-Output "Removed the matching Explorer grant ($recordTarget) only. DACL backup: $backup" }
        exit $script:GesherRepairExit.Repaired
    }
    $backup = Repair-GesherProtectedRootPermissions $DesktopSid $Target
    $what = if ($Target -eq 'DesktopOwnerRoot') { "the desktop user's directory in the protected container" }
        elseif ($Target -eq 'DesktopPrivateRoot') { "the desktop user's profile roots that carried it" }
        elseif ($Target -eq 'ProtectedLogs') { "the desktop user's logs folders that carried it" }
        elseif ($script:GesherInstallationStateLevels.ContainsKey($Target)) { "the desktop user's installation-state directories that carried it" }
        else { 'the protected container' }
    Write-Output "Removed the matching Explorer grant from $what only. DACL backup: $backup"
    if ($Target -eq 'ProtectedLogs') {
        Write-Output "Only the inherited copies of that grant, and on an app's .logcat the desktop user's read/write entry that Gesher gives again when the app starts, were removed from the files directly in those folders; no application files were changed. Sign out of Windows or restart, then try starting Gesher again; export diagnostics if another failure remains."
    } elseif ($script:GesherInstallationStateLevels.ContainsKey($Target)) {
        Write-Output "Only the inherited copies of that grant were removed from the files directly in those directories; no application files were changed. Try starting Gesher again; export diagnostics if another failure remains."
    } else { Write-Output 'No application files or descendant permissions were changed. Try starting Gesher again; export diagnostics if another failure remains.' }
}
