// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// CI-only automation of the production password dialog. No production bypass.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

public sealed class PortablePasswordAutomation : IDisposable {
    private readonly Process root;
    private readonly string prefix, response;
    private readonly long created;
    private readonly Thread thread;
    private volatile bool stop;
    public int Prompts;
    public string Error;
    // Synthetic fixture password. Never used for any user's profile or data.
    private const string Password = "Gesher CI portable fixture 2026!";
    private delegate bool EnumProc(IntPtr hwnd, IntPtr ignored);
    [DllImport("user32.dll")] private static extern bool EnumWindows(EnumProc callback, IntPtr ignored);
    [DllImport("user32.dll")] private static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint pid);
    [DllImport("user32.dll")] private static extern IntPtr GetDlgItem(IntPtr hwnd, int id);
    [DllImport("user32.dll")] private static extern bool IsWindowVisible(IntPtr hwnd);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] private static extern int GetClassNameW(IntPtr hwnd, StringBuilder text, int count);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] private static extern int GetWindowTextLengthW(IntPtr hwnd);
    [DllImport("user32.dll")] private static extern int GetWindowLongW(IntPtr hwnd, int index);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] private static extern IntPtr SendMessageTimeoutW(IntPtr hwnd, uint message, IntPtr w, string text, uint flags, uint timeout, out IntPtr result);
    [DllImport("user32.dll")] private static extern bool PostMessageW(IntPtr hwnd, uint message, IntPtr w, IntPtr l);
    [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)] private struct Entry {
        public uint size, usage, pid; public IntPtr heap; public uint module, threads, parent; public int priority; public uint flags;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst=260)] public string exe;
    }
    [DllImport("kernel32.dll")] private static extern IntPtr CreateToolhelp32Snapshot(uint flags, uint pid);
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode)] private static extern bool Process32FirstW(IntPtr snapshot, ref Entry entry);
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode)] private static extern bool Process32NextW(IntPtr snapshot, ref Entry entry);
    [DllImport("kernel32.dll")] private static extern bool CloseHandle(IntPtr handle);

    public PortablePasswordAutomation(Process process, string workspace, string answer) {
        if (answer != "correct" && answer != "wrong" && answer != "cancel") throw new ArgumentException("Invalid test response");
        root = process; created = root.StartTime.ToFileTimeUtc();
        prefix = Path.GetFullPath(workspace).TrimEnd('\\') + "\\"; response = answer;
        thread = new Thread(Run); thread.IsBackground = true; thread.Start();
    }
    private HashSet<uint> Descendants() {
        var parents = new Dictionary<uint, uint>();
        IntPtr snapshot = CreateToolhelp32Snapshot(2, 0);
        if (snapshot == new IntPtr(-1)) throw new InvalidOperationException("Cannot inspect fixture process tree");
        try {
            Entry entry = new Entry(); entry.size = (uint)Marshal.SizeOf(typeof(Entry));
            if (Process32FirstW(snapshot, ref entry)) do { parents[entry.pid] = entry.parent; } while (Process32NextW(snapshot, ref entry));
        } finally { CloseHandle(snapshot); }
        var result = new HashSet<uint>(); result.Add((uint)root.Id);
        bool changed;
        do { changed = false; foreach (var entry in parents) if (result.Contains(entry.Value) && result.Add(entry.Key)) changed = true; } while (changed);
        return result;
    }
    private static void Fill(IntPtr control, string value) {
        IntPtr result;
        if (SendMessageTimeoutW(control, 0x000c, IntPtr.Zero, value, 2, 1000, out result) == IntPtr.Zero)
            throw new InvalidOperationException("Production password control did not accept fixture input");
    }
    private void Run() {
        try {
            while (!stop && !root.HasExited) {
                if (root.StartTime.ToFileTimeUtc() != created) throw new InvalidOperationException("Fixture process identity changed");
                var owned = Descendants();
                EnumWindows((window, ignored) => {
                    uint pid; GetWindowThreadProcessId(window, out pid);
                    if (!owned.Contains(pid) || !IsWindowVisible(window)) return true;
                    var kind = new StringBuilder(32); GetClassNameW(window, kind, kind.Capacity);
                    if (kind.ToString() != "#32770") return true;
                    IntPtr edit = GetDlgItem(window, 100);
                    if (edit == IntPtr.Zero || (GetWindowLongW(edit, -16) & 0x20) == 0 || GetWindowTextLengthW(edit) != 0) return true;
                    try {
                        using (Process candidate = Process.GetProcessById((int)pid)) {
                            string path = candidate.MainModule.FileName, leaf = Path.GetFileName(path);
                            if (!Path.GetFullPath(path).StartsWith(prefix, StringComparison.OrdinalIgnoreCase)
                                || candidate.StartTime.ToFileTimeUtc() < created
                                || (leaf != "gesher-launch.exe" && leaf != "Gesher.exe")) return true;
                            if (++Prompts > 4) throw new InvalidOperationException("Unexpected password prompt loop");
                            if (response == "cancel") {
                                // Fill a synthetic value to avoid counting this window twice.
                                Fill(edit, "cancelled fixture"); PostMessageW(window, 0x111, new IntPtr(2), IntPtr.Zero);
                            } else {
                                string value = response == "wrong" ? "deliberately incorrect fixture" : Password;
                                Fill(edit, value);
                                IntPtr confirm = GetDlgItem(window, 101);
                                if (confirm != IntPtr.Zero) Fill(confirm, value);
                                PostMessageW(window, 0x111, new IntPtr(1), IntPtr.Zero);
                            }
                        }
                    } catch (ArgumentException) { /* An owned process exited during enumeration. */ }
                    return true;
                }, IntPtr.Zero);
                Thread.Sleep(50);
            }
        } catch (Exception error) { Error = error.GetType().Name + ": " + error.Message; }
    }
    public void Dispose() { stop = true; if (!thread.Join(3000)) throw new InvalidOperationException("Password automation did not stop"); }
}
