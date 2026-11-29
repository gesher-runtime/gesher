#!/usr/bin/env python3
"""Run the production battery saver event logic with a controlled Windows status source."""

from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SERVER = ROOT / "app/java/com/gesher/server"


def main():
    service = (SERVER / "PowerManagerService.java").read_text(encoding="utf-8")
    host = (SERVER / "WindowsHost.java").read_text(encoding="utf-8")

    def method(signature):
        start = service.index("    " + signature)
        end = service.index("\n    }", start) + len("\n    }")
        return service[start:end]

    def event(name):
        start = host.index("int " + name + " =")
        return "    static final " + host[start:host.index(";", start) + 1]

    source = """
class Intent {
    static final int FLAG_RECEIVER_REGISTERED_ONLY = 0x40000000;
    final String action;
    int flags;
    Intent(String action) { this.action = action; }
    Intent addFlags(int value) { flags |= value; return this; }
}
class PowerManager {
    static final String ACTION_POWER_SAVE_MODE_CHANGED = "android.os.action.POWER_SAVE_MODE_CHANGED";
    static int invalidations;
    static void invalidatePowerSaveModeCaches() { invalidations++; }
}
class ActivityManagerService {
    int broadcasts;
    void attachShortcutPower(java.util.function.BooleanSupplier interactive) {}
    void sendBroadcastFor(String sender, Intent intent, String resolvedType) {
        if (!"android".equals(sender) || !PowerManager.ACTION_POWER_SAVE_MODE_CHANGED.equals(intent.action)
                || intent.flags != Intent.FLAG_RECEIVER_REGISTERED_ONLY || resolvedType != null) {
            throw new AssertionError("Incorrect Android broadcast");
        }
        if (PowerManager.invalidations <= broadcasts) {
            throw new AssertionError("Broadcast happened before cache invalidation");
        }
        broadcasts++;
    }
}
class WindowsHost {
""" + "\n".join(event(name) for name in (
        "EVENT_POWER_STATUS", "EVENT_BATTERY_SAVER", "EVENT_RESUMED", "EVENT_SUSPENDING",
        "EVENT_DISPLAY_STATE",
    )) + """
    static int[] status;
    static boolean inSystemServer() { return true; }
    static void addListener(PowerManagerService listener) {}
    static int[] powerStatus() { return status; }
}
class PowerManagerService {
    private int mBatterySaverState = -1;
    private final ActivityManagerService mActivity;
    private boolean isInteractive() { return true; }
    private void setInteractive(boolean ignored) {}
""" + "\n".join(method(signature) for signature in (
        "PowerManagerService(ActivityManagerService activity)",
        "public void onWindowsEvents(int events)",
        "private static int readBatterySaverState()",
        "private Intent pollBatterySaverChange()",
        "public boolean isPowerSaveMode()",
    )) + """
}
class PowerSaverContract {
    private static void expect(ActivityManagerService activity, int count, int invalidations) {
        if (activity.broadcasts != count || PowerManager.invalidations != invalidations) {
            throw new AssertionError("Unexpected broadcast/cache counts: "
                    + activity.broadcasts + "/" + PowerManager.invalidations);
        }
    }

    public static void main(String[] args) {
        ActivityManagerService activity = new ActivityManagerService();
        PowerManagerService service = new PowerManagerService(activity);
        service.onWindowsEvents(WindowsHost.EVENT_BATTERY_SAVER);
        expect(activity, 0, 0);

        WindowsHost.status = new int[] {1, 128, 255, 0};
        service.onWindowsEvents(WindowsHost.EVENT_POWER_STATUS);
        expect(activity, 0, 1);
        WindowsHost.status[3] = 1;
        service.onWindowsEvents(WindowsHost.EVENT_DISPLAY_STATE);
        expect(activity, 0, 1);
        service.onWindowsEvents(WindowsHost.EVENT_BATTERY_SAVER | WindowsHost.EVENT_POWER_STATUS);
        expect(activity, 1, 2);
        if (!service.isPowerSaveMode()) throw new AssertionError("Enabled state was not readable");
        service.onWindowsEvents(WindowsHost.EVENT_BATTERY_SAVER);
        expect(activity, 1, 2);

        WindowsHost.status[3] = 255;
        service.onWindowsEvents(WindowsHost.EVENT_POWER_STATUS);
        expect(activity, 1, 2);
        WindowsHost.status = null;
        service.onWindowsEvents(WindowsHost.EVENT_RESUMED);
        expect(activity, 1, 2);
        WindowsHost.status = new int[] {1, 128, 255, 0};
        service.onWindowsEvents(WindowsHost.EVENT_RESUMED);
        expect(activity, 2, 3);
        if (service.isPowerSaveMode()) throw new AssertionError("Disabled state was not readable");
        service.onWindowsEvents(WindowsHost.EVENT_RESUMED);
        expect(activity, 2, 3);

        service = new PowerManagerService(activity);
        service.onWindowsEvents(WindowsHost.EVENT_BATTERY_SAVER);
        expect(activity, 2, 3);
        System.out.println("Battery saver host contract passed (controlled Windows and Android boundaries)");
    }
}
"""
    with tempfile.TemporaryDirectory(prefix="gesher-power-saver-") as temp:
        path = Path(temp) / "PowerSaverContract.java"
        path.write_text(source, encoding="utf-8")
        javac = shutil.which("javac")
        if javac is None:
            raise RuntimeError("A JDK with javac on PATH is required")
        java = Path(javac).with_name("java.exe" if Path(javac).suffix == ".exe" else "java")
        subprocess.run([javac, "-encoding", "UTF-8", str(path)], check=True, timeout=30)
        subprocess.run([str(java), "-cp", temp, "PowerSaverContract"], check=True, timeout=30)


if __name__ == "__main__":
    main()
