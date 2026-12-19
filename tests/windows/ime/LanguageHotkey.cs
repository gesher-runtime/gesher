// Windows' input-language hotkey (Left Alt+Shift) on real windows
// (tests/windows/tracks/35-language-hotkey.ps1, docs/input.md "Legacy
// input-language hotkey in installed protected apps"): one key at a time with
// SendInput (left and right keys told apart by their scan codes and the
// extended flag, as a keyboard sends them), the keys held now, the session's
// loaded input languages (GetKeyboardLayoutList, LoadKeyboardLayout,
// UnloadKeyboardLayout), Windows re-reading HKCU\Keyboard Layout\Toggle
// (SPI_SETLANGTOGGLE) and a plain Win32 window on a thread of its own, to
// compare Windows' own handling with a Gesher window's.
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Threading;

public static class LanguageHotkey {
  [StructLayout(LayoutKind.Sequential)] struct KEYBDINPUT { public ushort vk, scan; public uint flags, time; public IntPtr extra; }
  [StructLayout(LayoutKind.Explicit)] struct INPUT {
    [FieldOffset(0)] public uint type; [FieldOffset(8)] public KEYBDINPUT ki;
    [FieldOffset(8)] public long pad0; [FieldOffset(16)] public long pad1; [FieldOffset(24)] public long pad2; [FieldOffset(32)] public long pad3; }
  [StructLayout(LayoutKind.Sequential)] struct POINT { public int X, Y; }
  [StructLayout(LayoutKind.Sequential)] struct MSG { public IntPtr hwnd; public uint message; public IntPtr wParam, lParam; public uint time; public POINT pt; public uint priv; }
  [DllImport("user32.dll", SetLastError = true)] static extern uint SendInput(uint n, INPUT[] inputs, int size);
  [DllImport("user32.dll")] static extern uint MapVirtualKeyW(uint code, uint type);
  [DllImport("user32.dll")] static extern short GetAsyncKeyState(int vk);
  [DllImport("user32.dll")] static extern int GetKeyboardLayoutList(int n, IntPtr[] list);
  [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern IntPtr LoadKeyboardLayoutW(string id, uint flags);
  [DllImport("user32.dll", SetLastError = true)] static extern bool UnloadKeyboardLayout(IntPtr hkl);
  [DllImport("user32.dll", SetLastError = true)] static extern IntPtr ActivateKeyboardLayout(IntPtr hkl, uint flags);
  [DllImport("user32.dll")] static extern IntPtr GetKeyboardLayout(uint thread);
  [DllImport("user32.dll", SetLastError = true)] static extern bool SystemParametersInfoW(uint action, uint param, IntPtr value, uint flags);
  [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
  static extern IntPtr CreateWindowExW(uint exStyle, string cls, string title, uint style, int x, int y, int w, int h,
                                       IntPtr parent, IntPtr menu, IntPtr instance, IntPtr param);
  [DllImport("user32.dll")] static extern int GetMessageW(out MSG msg, IntPtr hwnd, uint min, uint max);
  [DllImport("user32.dll")] static extern bool TranslateMessage(ref MSG msg);
  [DllImport("user32.dll")] static extern IntPtr DispatchMessageW(ref MSG msg);
  [DllImport("user32.dll")] static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] static extern bool PostThreadMessageW(uint thread, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);

  // Virtual keys of the chord's keys.
  public const ushort LAlt = 0xA4, RAlt = 0xA5, LShift = 0xA0, RShift = 0xA1, LCtrl = 0xA2, RCtrl = 0xA3, Tab = 0x09;

  // One key down or up, as the keyboard sends it: the key's scan code, and
  // the extended flag for the right Alt and Ctrl (E0 38, E0 1D), so that the
  // window's WM_(SYS)KEY messages tell left from right as for a real key.
  public static bool Key(ushort vk, bool up) {
    bool extended = vk == RAlt || vk == RCtrl;
    var input = new INPUT { type = 1 /* INPUT_KEYBOARD */ };
    input.ki.vk = vk;
    input.ki.scan = (ushort) MapVirtualKeyW(vk, 0 /* MAPVK_VK_TO_VSC */);
    input.ki.flags = (up ? 2u /* KEYEVENTF_KEYUP */ : 0u) | (extended ? 1u /* KEYEVENTF_EXTENDEDKEY */ : 0u);
    return SendInput(1, new[] { input }, Marshal.SizeOf(typeof(INPUT))) == 1;
  }

  public static bool IsDown(ushort vk) {
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
  }

  // Releases any of the chord's keys still held (a failed earlier step), so
  // that one case's keys never leak into the next.
  public static string ReleaseHeld() {
    var released = new List<string>();
    foreach (ushort vk in new[] { Tab, LShift, RShift, LCtrl, RCtrl, LAlt, RAlt }) {
      if (IsDown(vk)) { Key(vk, true); released.Add(vk.ToString("x2")); }
    }
    return string.Join(",", released);
  }

  // The session's loaded input languages (HKLs), in the order Windows cycles them.
  public static long[] Layouts() {
    int n = GetKeyboardLayoutList(0, null);
    var list = new IntPtr[Math.Max(n, 1)];
    n = GetKeyboardLayoutList(list.Length, list);
    var result = new long[Math.Max(n, 0)];
    for (int i = 0; i < result.Length; i++) result[i] = list[i].ToInt64();
    return result;
  }

  // LoadKeyboardLayout, as ImeInput.SwitchLayout loads one: loaded for the
  // session, not activated here. The HKL, 0 on failure.
  public static long Load(string klid) {
    return LoadKeyboardLayoutW(klid, 0).ToInt64();
  }

  public static bool Unload(long hkl) {
    return UnloadKeyboardLayout(new IntPtr(hkl));
  }

  // The calling thread's input language.
  public static long Current() {
    return GetKeyboardLayout(0).ToInt64();
  }

  // Activates `hkl` for the calling thread (so that it can be unloaded later).
  public static long Activate(long hkl) {
    return ActivateKeyboardLayout(new IntPtr(hkl), 0).ToInt64();
  }

  // SPI_SETLANGTOGGLE (0x5B): Windows reads HKCU\Keyboard Layout\Toggle
  // again, as the Control Panel's "Advanced key settings" do after writing it;
  // SPIF_SENDCHANGE (2) tells the shell's input switcher.
  public static bool RefreshToggle() {
    return SystemParametersInfoW(0x005B, 0, IntPtr.Zero, 2);
  }

  static readonly Dictionary<long, Thread> plain = new Dictionary<long, Thread>();

  // A plain top-level Win32 window (the system EDIT class, no Gesher code),
  // shown, with a message loop on a thread of its own. Zero on failure.
  public static IntPtr OpenPlainWindow(string title) {
    IntPtr hwnd = IntPtr.Zero;
    var ready = new ManualResetEventSlim(false);
    var thread = new Thread(() => {
      hwnd = CreateWindowExW(0, "EDIT", title, 0x10CF0000 /* WS_OVERLAPPEDWINDOW | WS_VISIBLE */,
                             120, 120, 420, 160, IntPtr.Zero, IntPtr.Zero, IntPtr.Zero, IntPtr.Zero);
      ready.Set();
      if (hwnd == IntPtr.Zero) return;
      MSG msg;
      while (GetMessageW(out msg, IntPtr.Zero, 0, 0) > 0) {
        TranslateMessage(ref msg);
        DispatchMessageW(ref msg);
      }
    });
    thread.IsBackground = true;
    thread.SetApartmentState(ApartmentState.STA);
    thread.Start();
    if (!ready.Wait(10000) || hwnd == IntPtr.Zero) return IntPtr.Zero;
    lock (plain) plain[hwnd.ToInt64()] = thread;
    return hwnd;
  }

  // Closes a window OpenPlainWindow made and ends its thread. False if the
  // thread did not end in time.
  public static bool ClosePlainWindow(IntPtr hwnd) {
    Thread thread;
    lock (plain) {
      if (!plain.TryGetValue(hwnd.ToInt64(), out thread)) return true;
      plain.Remove(hwnd.ToInt64());
    }
    uint pid;
    uint tid = GetWindowThreadProcessId(hwnd, out pid);
    PostMessageW(hwnd, 0x0010 /* WM_CLOSE */, IntPtr.Zero, IntPtr.Zero);
    if (tid != 0) PostThreadMessageW(tid, 0x0012 /* WM_QUIT */, IntPtr.Zero, IntPtr.Zero);
    return thread.Join(10000);
  }
}
