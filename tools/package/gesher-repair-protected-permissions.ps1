# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
param([string] $DesktopSid,
    [ValidateSet('ProtectedParent','DesktopOwnerRoot','InstallationStateRoot','InstallationStateOwner','InstallationStateProfile')]
    [string] $Target = 'ProtectedParent',
    [switch] $FromStartupRecord)
# Explicit administrator recovery for the single Explorer "Continue" grant.
# Android startup keeps rejecting unexpected protected-root permissions.
# -FromStartupRecord (the Control Center's Repair permissions action) repairs
# only the directory the broker's last startup record names for that grant
# (for the broker's installation-state directories, that directory and the
# rest of the desktop user's installation-state chain, with the inherited
# copies of the grant on the files directly in them), and reports the
# outcome as one of the exit codes defined below.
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
    const uint ReadAttributes = 0x80, ReadControl = 0x20000, WriteDac = 0x40000, Synchronize = 0x100000, MaximumAllowed = 0x02000000;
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
    static SafeFileHandle Pin(string path, bool writable) {
        var handle = CreateFile(path, writable ? MaximumAllowed : ReadAttributes | ReadControl,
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
        try { return Pin(path, writable); }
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
    // Trustees a file in the installation-state chain may grant access to:
    // SYSTEM, Administrators, OWNER RIGHTS (the owner is SYSTEM or
    // Administrators), service SIDs (the protected runtime's own identity)
    // and AppContainer packages (the device's system server). None of them is
    // the desktop user or a group the desktop user belongs to.
    static bool TrustedFileTrustee(string sid) {
        return sid == "S-1-5-18" || sid == "S-1-5-32-544" || sid == "S-1-3-4" || sid.StartsWith("S-1-5-80-", StringComparison.Ordinal) || PackageSid(sid);
    }
    // A file directly in a directory of the chain that is repaired. Explorer's
    // Continue gave each file there that inherits its permissions an inherited
    // copy of the grant (INHERITED_ACE, full control), and the broker reads
    // some of these files (documents-drive, revoked.* markers) without
    // checking their permissions. Returns the DACL without that inherited
    // copy, or null when the file holds no entry for the desktop user. The
    // file must be owned by SYSTEM or Administrators (a file the desktop user
    // created is owned by that user) and grant access only to trusted
    // trustees; any other entry for the desktop user (explicit, another mask,
    // a deny) is refused.
    static RawAcl ValidatedFileAcl(RawSecurityDescriptor original, string desktop, string path) {
        if (original.Owner == null || (original.Owner.Value != "S-1-5-18" && original.Owner.Value != "S-1-5-32-544"))
            throw Refuse("Expected a SYSTEM- or Administrators-owned file: " + path + "; no repair performed");
        if (original.DiscretionaryAcl == null) throw Refuse("A file without access control: " + path + "; no repair performed");
        int removed = 0;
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
            result.InsertAce(result.Count, item.Copy());
        }
        if (removed == 0) return null;
        if ((original.ControlFlags & ControlFlags.DiscretionaryAclProtected) != 0)
            throw Refuse("An inherited entry on the protected file " + path + "; no repair performed");
        return result;
    }
    sealed class FileRepair {
        public SafeFileHandle Handle; public string Path; public int Folder;
        public RawSecurityDescriptor Original; public RawAcl Repaired;
    }
    // Inspects, before the first change, every direct entry of the held
    // directory root (path) except the chain's own directories (chain). Each
    // is opened relative to root without following links; a link or a file
    // with a second hard link is refused. A directory is left as it is unless
    // it inherited an entry for the desktop user: the broker creates every
    // directory it keeps here with a protected DACL, so such a directory is
    // not the broker's, and what is below it is not checked. Files to repair
    // are added to files, held with WRITE_DAC.
    static void InspectEntries(SafeFileHandle root, string path, int folder, Dictionary<string, bool> chain, string desktop, List<FileRepair> files) {
        int count = 0;
        foreach (string entry in Directory.EnumerateFileSystemEntries(path)) {
            if (++count > MaximumEntries) throw Refuse("Too many entries in " + path + "; no repair performed");
            string leaf = Path.GetFileName(entry);
            if (chain.ContainsKey(leaf)) continue;
            string child = Path.Combine(path, leaf);
            SafeFileHandle handle;
            try { handle = OpenRelative(root, leaf, ReadControl | ReadAttributes | Synchronize, 7, 1, 0x20 | 0x00200000, IntPtr.Zero, "Open " + child); }
            catch (Win32Exception e) {
                // ERROR_REPARSE_POINT_ENCOUNTERED: a link on the way.
                if (e.NativeErrorCode == 4395) throw new Refused("A link is at " + child + "; no repair performed", true);
                if (e.NativeErrorCode == 5) throw Refuse("Cannot read the permissions of " + child + "; no repair performed");
                throw;
            }
            try {
                FileInformation info; Check(GetFileInformationByHandle(handle, out info), "Inspect " + child);
                if ((info.Attributes & 0x400) != 0) throw new Refused("A link is at " + child + "; no repair performed", true);
                var original = Read(handle);
                if ((info.Attributes & 0x10) != 0) {
                    if (InheritsDesktop(original, desktop))
                        throw Refuse("The directory " + child + " inherited the Explorer grant; no repair performed");
                    continue;
                }
                if (info.Links != 1) throw new Refused("A file with another hard link: " + child + "; no repair performed", true);
                var repaired = ValidatedFileAcl(original, desktop, child);
                if (repaired == null) continue;
                // The same file object, now with WRITE_DAC: no second lookup by name.
                var writable = ReOpenFile(handle, ReadControl | WriteDac | ReadAttributes | Synchronize, 7, 0x00200000);
                if (writable.IsInvalid) {
                    int error = Marshal.GetLastWin32Error(); writable.Dispose();
                    if (error == 5) throw Refuse("Cannot change the permissions of " + child + "; no repair performed");
                    throw new Win32Exception(error, "Reopen " + child);
                }
                files.Add(new FileRepair { Handle=writable, Path=child, Folder=folder, Original=original, Repaired=repaired });
            } finally { handle.Dispose(); }
        }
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
    // refusal changes nothing.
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
                var names = new List<string>();
                foreach (string child in Directory.GetDirectories(owner)) {
                    string name = Path.GetFileName(child);
                    if (!ProfileName.IsMatch(name)) continue;
                    if (names.Count == MaximumProfiles) throw Refuse("Too many profile directories; no repair performed");
                    names.Add(name);
                }
                // The record names a profile directory and there is none: no
                // grant to remove (the directory it names no longer exists).
                if (level == 2 && names.Count == 0)
                    throw new Missing("No desktop profile directory exists; no repair performed: " + owner, null);
                names.Sort(StringComparer.Ordinal);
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
            for (int i=0; i<handles.Count; i++) {
                if (repaired[i] == null) continue;
                var chain = new Dictionary<string, bool>(StringComparer.OrdinalIgnoreCase);
                for (int j=0; j<paths.Count; j++)
                    if (levels[j] == levels[i] + 1) chain[Path.GetFileName(paths[j])] = true;
                InspectEntries(handles[i], paths[i], i, chain, desktop, files);
            }
            // No component above or in the chain became a link while it was
            // pinned and listed.
            for (int i=0; i<pins.Count; i++) StillReal(pins[i], pinned[i]);
            var backups = new List<string>();
            // Files first: until its directory is repaired, an unfinished repair
            // still shows the grant on that directory, so the next run (and
            // the broker's next startup record) finds it again.
            for (int f=0; f<files.Count; f++) {
                var file = files[f];
                try { backups.Add(RemoveAce(file.Handle, handles[file.Folder], paths[file.Folder], file.Path, desktop, file.Original, file.Repaired, true)); }
                catch (Exception e) {
                    if (backups.Count == 0) throw;
                    throw Unfinished(e, backups);
                }
            }
            for (int i=0; i<handles.Count; i++) {
                if (repaired[i] == null) continue;
                try { backups.Add(RemoveGrant(handles[i], paths[i], desktop, originals[i], repaired[i])); }
                catch (Exception e) {
                    if (backups.Count == 0) throw;
                    throw Unfinished(e, backups);
                }
            }
            return String.Join("; ", backups.ToArray());
        } finally {
            for (int f=files.Count-1; f>=0; f--) files[f].Handle.Dispose();
            for (int i=pins.Count-1; i>=0; i--) pins[i].Dispose();
        }
    }
    // An earlier file or directory was already repaired: an unfinished repair
    // (exit code Failed), never a refusal.
    static InvalidOperationException Unfinished(Exception e, List<string> backups) {
        return new InvalidOperationException(e.Message + " Already repaired, with backups: " + String.Join("; ", backups.ToArray()), e);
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
    [ValidateSet('ProtectedParent','DesktopOwnerRoot','InstallationStateRoot','InstallationStateOwner','InstallationStateProfile')]
    [string] $Target = 'ProtectedParent') {
    Initialize-GesherPermissionRepair
    if ($script:GesherInstallationStateLevels.ContainsKey($Target)) {
        $programFiles = Get-GesherBrokerProgramFiles
        if (-not $programFiles) { throw 'Windows Program Files location is unavailable' }
        return [GesherPermissionRepair]::RepairInstallationState($programFiles, $DesktopSid, $script:GesherInstallationStateLevels[$Target])
    }
    $anchor = [Environment]::GetFolderPath([Environment+SpecialFolder]::CommonApplicationData)
    if ([string]::IsNullOrWhiteSpace($anchor)) { throw 'Windows ProgramData location is unavailable' }
    [GesherPermissionRepair]::Repair($anchor, $DesktopSid, $Target -eq 'DesktopOwnerRoot')
}
# Exit codes of -FromStartupRecord. The Control Center shows each one; a
# cancelled administrator prompt never starts this script (ERROR_CANCELLED).
$script:GesherRepairExit = @{ Repaired = 0; Failed = 1; NotApplicable = 10; RefusedPermissions = 11
    RefusedLocation = 12; RecordUnavailable = 13 }
# The directory whose validation the broker's last startup record reports as
# failing with ERROR_ACCESS_DENIED because of an allow entry for the desktop
# user (private_directory_reason=ace_desktop_user), or $null. The record is
# one fixed-format line; its reason code is always its last field.
function Get-GesherStartupRepairTarget([AllowNull()][string] $Record) {
    if ([string]::IsNullOrEmpty($Record)) { return $null }
    $line = $Record.TrimEnd("`r", "`n")
    if ($line.Contains("`n") -or $line.Contains("`r")) { return $null }
    $match = [regex]::Match($line, '\AGesher protected startup: stage=(?<stage>[a-z0-9.-]+) win32=(?<win32>[0-9]+) (?:[^ ]+ )*private_directory_reason=(?<reason>[a-z_]+)\z')
    if (-not $match.Success -or $match.Groups['win32'].Value -cne '5' -or $match.Groups['reason'].Value -cne 'ace_desktop_user') {
        return $null
    }
    switch -CaseSensitive ($match.Groups['stage'].Value) {
        'data.protected-parent.validate' { return 'ProtectedParent' }
        'data.desktop-owner-root.validate' { return 'DesktopOwnerRoot' }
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
        } else { Write-Output "Removed the matching Explorer grant ($recordTarget) only. DACL backup: $backup" }
        exit $script:GesherRepairExit.Repaired
    }
    $backup = Repair-GesherProtectedRootPermissions $DesktopSid $Target
    $what = if ($Target -eq 'DesktopOwnerRoot') { "the desktop user's directory in the protected container" }
        elseif ($script:GesherInstallationStateLevels.ContainsKey($Target)) { "the desktop user's installation-state directories that carried it" }
        else { 'the protected container' }
    Write-Output "Removed the matching Explorer grant from $what only. DACL backup: $backup"
    if ($script:GesherInstallationStateLevels.ContainsKey($Target)) {
        Write-Output "Only the inherited copies of that grant were removed from the files directly in those directories; no application files were changed. Try starting Gesher again; export diagnostics if another failure remains."
    } else { Write-Output 'No application files or descendant permissions were changed. Try starting Gesher again; export diagnostics if another failure remains.' }
}
