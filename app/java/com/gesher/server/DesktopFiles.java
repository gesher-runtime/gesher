/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.io.*;
import java.nio.file.*;
import java.util.function.BooleanSupplier;
import java.util.function.Consumer;

/** Real desktop filesystem operations through the closed WTS-user helper. */
public final class DesktopFiles {
    private DesktopFiles() {}
    // desktop_filesystem_wire.h Operation values, by the enum names (tools/test_desktop_operations.py).
    static final int STAT = 1, LIST = 2, CREATE = 3, MOVE = 4, DELETE = 5, SAME = 6;
    static final int OPEN_URL = 10, URL_HANDLER = 11, LOCATION_STATUS = 13, LOCATION_FIX = 14,
            FILE_TYPE_HANDLER = 15, OPEN_CALENDAR_EVENT = 16;
    // Interactive operations have their own natives (services_natives.cc passes the number).
    static final int CHOOSE = 17;
    // desktop_choice_wire.h's bounds: the helper refuses a question outside them.
    static final int CHOOSE_MAX_ROWS = 256, CHOOSE_MAX_LABEL = 2048, CHOOSE_MAX_REQUESTER = 1024,
            CHOOSE_MAX_TITLE = 2048;
    // One desktop request carries at most 64 KiB (binder.cc's DesktopFilesystem): the
    // question's text, rows encoded, stays under this many UTF-16 units with room to spare.
    static final int CHOOSE_MAX_UNITS = 32_000;
    // desktop_choice_wire.h's answers other than a row (IntentChooser's CANCELED, UNAVAILABLE).
    static final int CHOICE_CANCELED = -1, CHOICE_UNAVAILABLE = -3;
    static boolean enabled() {
        String value = System.getenv("GESHER_DESKTOP_RESOURCES");
        return value != null && !value.isEmpty();
    }
    static int refreshDesktopSnapshot() { return nativeRefreshDesktopSnapshot(); }
    private static native int nativeRefreshDesktopSnapshot();
    private static native String[] nativeQuery(int operation, String[] arguments, int flags) throws IOException;
    private static native int nativeOpen(String windowsPath, int parcelMode) throws IOException;
    private static native String[] nativePick(int mode, String title, String suggested, String initial,
            String filter, String extension, boolean multiple, boolean localOnly, int ownerPid,
            BooleanSupplier active) throws IOException;
    static native float[] nativeFrame(String title, String windowsPath, int frameWidth,
            int frameHeight, int ownerPid, BooleanSupplier active) throws IOException;
    private static native String[] nativeChoose(String requester, String title, String rows,
            int ownerPid, BooleanSupplier active) throws IOException;
    /** kChoose's native (services_natives.cc); tests stand in for the helper here. */
    interface ChooseNative {
        String[] choose(String requester, String title, String rows, int ownerPid,
                BooleanSupplier active) throws IOException;
    }
    static volatile ChooseNative chooseNative = DesktopFiles::nativeChoose;
    private static boolean explicitDrive(String path) {
        return path.matches("/mnt/[A-Za-z](?:/.*)?") || path.startsWith("/mnt/unc/");
    }
    private static char documentDrive() {
        String drive = System.getenv("GESHER_DOCUMENTS_DRIVE");
        if (drive == null || !drive.matches("[A-Z]"))
            throw new SecurityException("The original document namespace drive is unavailable");
        return drive.charAt(0);
    }
    static String windows(File file) {
        String result = Zygote.windowsPath(file.getPath());
        if (enabled() && file.getPath().startsWith("/") && !explicitDrive(file.getPath())) {
            if (result.length() < 3 || result.charAt(1) != ':')
                throw new SecurityException("Invalid original document namespace");
            result = documentDrive() + result.substring(1);
        }
        return result;
    }
    /** New selections always carry their drive; persisted older URI IDs keep theirs. */
    static String fromSelection(String windowsPath) {
        String path = Zygote.fromWindowsPath(windowsPath);
        if (!enabled()) return path;
        String raw = windowsPath.replace('\\', '/');
        if (raw.startsWith("//?/")) raw = raw.substring(4);
        if (raw.length() >= 3 && Character.isLetter(raw.charAt(0)) && raw.charAt(1) == ':' && !explicitDrive(path))
            return "/mnt/" + Character.toLowerCase(raw.charAt(0)) + (path.equals("/") ? "" : path);
        return path;
    }
    private static String canonical(String windowsPath, String original) {
        String result = fromSelection(windowsPath);
        if (original.startsWith("/") && !explicitDrive(original)) {
            String prefix = "/mnt/" + Character.toLowerCase(documentDrive());
            if (result.equals(prefix)) return "/";
            if (result.startsWith(prefix + "/")) return result.substring(prefix.length());
        }
        return result;
    }
    private static String[] stat(File file) throws IOException {
        String[] values = nativeQuery(STAT, new String[]{windows(file)}, 0);
        if (values == null || values.length != 8 || values[0] == null || values[7] == null ||
                !("file".equals(values[1]) || "directory".equals(values[1])))
            throw new IOException("Invalid desktop filesystem metadata");
        if (values[0].isEmpty() || values[7].isEmpty()) throw new IOException("Missing desktop identity");
        for (int i = 4; i <= 6; ++i) if (!("0".equals(values[i]) || "1".equals(values[i])))
            throw new IOException("Invalid desktop access metadata");
        try { if (Long.parseLong(values[2]) < 0) throw new NumberFormatException(); Long.parseLong(values[3]); }
        catch (RuntimeException malformed) { throw new IOException("Invalid desktop file size/time", malformed); }
        return values;
    }
    static File file(String path) { return enabled() ? new DesktopFile(path) : new File(path); }
    static boolean local(String windowsPath) throws IOException {
        String[] values = nativeQuery(STAT, new String[]{windowsPath}, 0);
        if (values == null || values.length != 8 || !("0".equals(values[6]) || "1".equals(values[6])))
            throw new IOException("Invalid desktop locality result");
        return "1".equals(values[6]);
    }
    static String[] pick(int mode, String title, String suggested, String initial, String filter,
            String extension, boolean multiple, boolean localOnly, int ownerPid, BooleanSupplier active) throws IOException {
        return nativePick(mode, title, suggested, initial, filter, extension, multiple, localOnly, ownerPid, active);
    }
    /**
     * IntentChooser's question (compat/windows/choice_dialog.h) shown by the desktop-user
     * helper (kChoose): the installed device's system server runs in an AppContainer under
     * the runtime identity and cannot show a window to the user. Returns the chosen row or
     * {@link #CHOICE_CANCELED} (also when {@code active} turns false); throws
     * IOException when the helper showed no dialog (the reason is in the message) or the
     * question does not fit one desktop request.
     */
    static int choose(String requester, String title, String[] labels, boolean[] enabled,
            int ownerPid, BooleanSupplier active) throws IOException {
        String rows = chooseRows(requester, title, labels, enabled, ownerPid);
        return chosen(chooseNative.choose(requester, title, rows, ownerPid, active), enabled);
    }
    /**
     * IntentChooser.HOST's question on the installed device: {@link #choose}, with a
     * dialog the helper did not show (or a helper that cannot be reached) logged and
     * answered as {@link #CHOICE_UNAVAILABLE}, IntentChooser's UNAVAILABLE. The caller
     * passes the log (SystemServer.log), so this class stays free of the system server.
     */
    static int chooseOrUnavailable(String requester, String title, String[] labels,
            boolean[] enabled, int ownerPid, BooleanSupplier active, Consumer<String> log) {
        try {
            return choose(requester, title, labels, enabled, ownerPid, active);
        } catch (IOException | LinkageError unavailable) {
            log.accept("intent chooser: " + requester + ": no dialog in the desktop session: "
                    + unavailable.getMessage());
            return CHOICE_UNAVAILABLE;
        }
    }
    /**
     * desktop_choice_wire.h's rows: each '1' (selectable) or '0', its length in UTF-16
     * units, ':' and its text. Checks the question as the helper does.
     */
    static String chooseRows(String requester, String title, String[] labels, boolean[] enabled,
            int ownerPid) throws IOException {
        if (labels == null || enabled == null || labels.length != enabled.length || ownerPid < 0
                || !chooseText(requester, CHOOSE_MAX_REQUESTER) || !chooseText(title, CHOOSE_MAX_TITLE)) {
            throw new IllegalArgumentException("Invalid desktop choice");
        }
        if (labels.length == 0 || labels.length > CHOOSE_MAX_ROWS) {
            throw new IllegalArgumentException("A desktop choice has 1 to " + CHOOSE_MAX_ROWS + " rows");
        }
        StringBuilder rows = new StringBuilder();
        for (int i = 0; i < labels.length; ++i) {
            if (!chooseText(labels[i], CHOOSE_MAX_LABEL)) {
                throw new IllegalArgumentException("Invalid desktop choice row");
            }
            rows.append(enabled[i] ? '1' : '0').append(labels[i].length()).append(':').append(labels[i]);
        }
        long units = (long) requester.length() + title.length() + rows.length()
                + Integer.toString(ownerPid).length();
        if (units > CHOOSE_MAX_UNITS) {
            throw new IOException("The question's " + labels.length + " rows are too long for a desktop request");
        }
        return rows.toString();
    }
    private static boolean chooseText(String text, int maximum) {
        return text != null && !text.isEmpty() && text.length() <= maximum && text.indexOf('\0') < 0;
    }
    /**
     * The helper's answer: a selectable row of {@code enabled}, a cancel, or no dialog (an
     * IOException). A row the question did not offer is no answer either.
     */
    static int chosen(String[] answer, boolean[] enabled) throws IOException {
        if (answer == null) throw new IOException("No desktop choice answer");
        if (answer.length == 0) return CHOICE_CANCELED;  // the caller ended
        if (answer.length != 2 || !answer[0].matches("-?[0-9]{1,10}") || !answer[1].matches("[0-9]{1,10}")) {
            throw new IOException("Invalid desktop choice answer");
        }
        long row = Long.parseLong(answer[0]);
        if (row >= 0 && row < enabled.length) {
            if (!enabled[(int) row]) throw new IOException("Invalid desktop choice answer: row " + row + " is disabled");
            return (int) row;
        }
        if (row == CHOICE_CANCELED) return CHOICE_CANCELED;
        if (row == CHOICE_UNAVAILABLE) {
            throw new IOException("the desktop session showed no dialog (Windows error " + answer[1] + ")");
        }
        throw new IOException("Invalid desktop choice answer");
    }
    // desktop_filesystem_wire.h. Separate status and position channels:
    // asking whether location is enabled must never request coordinates.
    static String[] locationStatus() throws IOException {
        return nativeQuery(LOCATION_STATUS, new String[0], 0);
    }
    static String[] locationFix(boolean high, long maxAgeMs, long timeoutMs) throws IOException {
        return nativeQuery(LOCATION_FIX, new String[]{Long.toString(Math.min(maxAgeMs, 86_400_000L)),
                Long.toString(timeoutMs)}, high ? 1 : 0);
    }
    private static final java.util.Set<String> WINDOWS_SETTINGS_PAGES = java.util.Set.of(
            "ms-settings:about",
            "ms-settings:batterysaver",
            "ms-settings:batterysaver-usagedetails",
            "ms-settings:bluetooth",
            "ms-settings:datausage",
            "ms-settings:dateandtime",
            "ms-settings:display",
            "ms-settings:easeofaccess",
            "ms-settings:easeofaccess-closedcaptioning",
            "ms-settings:network-airplanemode",
            "ms-settings:network-status",
            "ms-settings:network-vpn",
            "ms-settings:network-wifi",
            "ms-settings:nightlight",
            "ms-settings:notifications",
            "ms-settings:printers",
            "ms-settings:privacy",
            "ms-settings:privacy-location",
            "ms-settings:project",
            "ms-settings:quiethours",
            "ms-settings:regionlanguage",
            "ms-settings:signinoptions",
            "ms-settings:sound",
            "ms-settings:storagesense",
            "ms-settings:typing",
            "ms-settings:windowsupdate");
    static boolean openUrl(String url) throws IOException {
        if (url == null || url.length() > 32768 || url.indexOf('\0') >= 0 || url.indexOf('\r') >= 0 || url.indexOf('\n') >= 0)
            return false;
        int colon = url.indexOf(':');
        if (colon <= 0) return false;
        if (!WINDOWS_SETTINGS_PAGES.contains(url)
                && !java.util.Set.of("http", "https", "mailto", "tel", "sms", "geo")
                        .contains(url.substring(0, colon).toLowerCase(java.util.Locale.ROOT))) return false;
        return answer(nativeQuery(OPEN_URL, new String[]{url}, 0));
    }
    static boolean hasUrlHandler(String scheme) throws IOException {
        if (scheme == null || !scheme.matches("[A-Za-z][A-Za-z0-9+.-]{0,63}")) return false;
        return answer(nativeQuery(URL_HANDLER, new String[]{scheme}, 0));
    }
    /** A default app for a file extension (".ics"); desktop_filesystem_wire.h kFileTypeHandler. */
    static boolean hasFileTypeHandler(String extension) throws IOException {
        if (extension == null || !extension.matches("\\.[A-Za-z0-9]{1,16}")) return false;
        return answer(nativeQuery(FILE_TYPE_HANDLER, new String[]{extension}, 0));
    }
    /**
     * One message of the desktop bridge carries at most 64 KiB of arguments
     * (desktop_filesystem_host.inc): an event this long is not carried.
     */
    static final int MAX_CALENDAR_EVENT_CHARS = 32000;
    /** The event opened by the user's .ics app (calendar_event_win.h); kOpenCalendarEvent. */
    static boolean openCalendarEvent(String ics) throws IOException {
        if (ics == null || ics.isEmpty() || ics.length() > MAX_CALENDAR_EVENT_CHARS || ics.indexOf('\0') >= 0)
            return false;
        return answer(nativeQuery(OPEN_CALENDAR_EVENT, new String[]{ics}, 0));
    }
    private static boolean answer(String[] values) throws IOException {
        if (values == null || values.length != 1 || !("0".equals(values[0]) || "1".equals(values[0])))
            throw new IOException("Invalid desktop operation result");
        return "1".equals(values[0]);
    }
    static int open(File file, int mode) throws IOException {
        int fd = nativeOpen(windows(file), mode);
        if (fd < 0) throw new IOException("Desktop document open returned no descriptor");
        return fd;
    }
    static void create(File file, boolean directory) throws IOException {
        if (enabled()) nativeQuery(CREATE, new String[]{windows(file)}, directory ? 1 : 0);
        else if (directory) Files.createDirectory(file.toPath()); else Files.createFile(file.toPath());
    }
    static void move(File from, File to) throws IOException {
        if (enabled()) nativeQuery(MOVE, new String[]{windows(from), windows(to)}, 0);
        else Files.move(from.toPath(), to.toPath());
    }
    static void delete(File file) throws IOException {
        if (enabled()) nativeQuery(DELETE, new String[]{windows(file)}, 0); else Files.delete(file.toPath());
    }
    static Object key(File file) throws IOException {
        return enabled() ? stat(file)[7] : Files.readAttributes(file.toPath(), java.nio.file.attribute.BasicFileAttributes.class).fileKey();
    }
    static boolean same(File from, File to) throws IOException {
        if (!enabled()) return Files.isSameFile(from.toPath(), to.toPath());
        String[] result = nativeQuery(SAME, new String[]{windows(from), windows(to)}, 0);
        if (result == null || result.length != 1 || !("0".equals(result[0]) || "1".equals(result[0])))
            throw new IOException("Invalid desktop identity comparison");
        return "1".equals(result[0]);
    }
    /** Android supplies MIME extension handling; allocate its collision suffix remotely. */
    static File collision(File base, int attempt) {
        if (!enabled() || attempt == 0) return file(base.getPath());
        String name = base.getName(); int dot = name.lastIndexOf('.');
        String stem = dot > 0 ? name.substring(0, dot) : name, extension = dot > 0 ? name.substring(dot) : "";
        return file(new File(base.getParentFile(), stem + " (" + attempt + ")" + extension).getPath());
    }
    /** Metadata only; opening and mutation always revalidate the real original. */
    private static final class DesktopFile extends File {
        DesktopFile(String path) { super(path); }
        private transient String[] cached;
        private transient long cachedAt;
        private synchronized String[] metadata() throws IOException {
            long now = System.nanoTime();
            // A provider row asks for type, size, time and access repeatedly.
            // Reuse one real snapshot briefly; every native open/mutation and
            // explicit identity check still validates the original object.
            if (cached == null || now - cachedAt > 50_000_000L) {
                cached = stat(this); cachedAt = now;
            }
            return cached;
        }
        @Override public String getCanonicalPath() throws IOException { return canonical(metadata()[0], getPath()); }
        @Override public File getCanonicalFile() throws IOException { return new DesktopFile(getCanonicalPath()); }
        @Override public File getAbsoluteFile() { return new DesktopFile(getAbsolutePath()); }
        @Override public File getParentFile() { String parent = getParent(); return parent == null ? null : new DesktopFile(parent); }
        @Override public boolean exists() { try { metadata(); return true; } catch (IOException absent) { return false; } }
        @Override public boolean isFile() { try { return "file".equals(metadata()[1]); } catch (IOException absent) { return false; } }
        @Override public boolean isDirectory() { try { return "directory".equals(metadata()[1]); } catch (IOException absent) { return false; } }
        @Override public long length() { try { return Long.parseLong(metadata()[2]); } catch (IOException absent) { return 0; } }
        @Override public long lastModified() { try { return Long.parseLong(metadata()[3]); } catch (IOException absent) { return 0; } }
        @Override public boolean canRead() { try { return "1".equals(metadata()[4]); } catch (IOException absent) { return false; } }
        @Override public boolean canWrite() { try { return "1".equals(metadata()[5]); } catch (IOException absent) { return false; } }
        @Override public File[] listFiles() {
            try {
                String[] names = nativeQuery(LIST, new String[]{windows(this)}, 0);
                if (names == null || names.length > 65536) return null;
                File[] result = new File[names.length];
                for (int i = 0; i < names.length; ++i) result[i] = new DesktopFile(canonical(names[i], getPath()));
                return result;
            } catch (IOException unavailable) { return null; }
        }
    }
}
