/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.lifecycle;

import android.app.Activity;
import android.content.res.TypedArray;
import android.database.sqlite.SQLiteDatabase;
import android.hardware.usb.UsbManager;
import android.os.Bundle;
import android.os.Environment;
import android.os.StatFs;
import android.os.storage.StorageManager;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructStat;
import android.util.Log;
import java.io.File;
import java.io.FileDescriptor;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.concurrent.TimeUnit;

/**
 * Reports each lifecycle callback on stdout (and in the log), and on resume what it read
 * from its resources and theme, so a test can check the manifest, the APK's resources
 * and framework-res.apk were all loaded. It sets no content view: gesher-app runs it
 * headless.
 */
public class LifecycleActivity extends Activity {
    private static final String TAG = "LifecycleActivity";

    static void report(String message) {
        System.out.println(message);
        System.out.flush();
        Log.i(TAG, message);
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        report("LifecycleActivity onCreate, savedInstanceState=" + savedInstanceState);
        report("LifecycleActivity sourceDir: " + getApplicationInfo().sourceDir);
        if (getIntent().getBooleanExtra("com.gesher.lifecycle.CHECK_USB_SERVICE", false)) {
            UsbManager usb = (UsbManager) getSystemService(USB_SERVICE);
            if (usb == null || usb.getDeviceList() == null) {
                throw new IllegalStateException("USB service unavailable in Activity.onCreate");
            }
            report("LifecycleActivity onCreate: USB service available");
        }
    }

    @Override
    protected void onStart() {
        super.onStart();
        report("LifecycleActivity onStart");
    }

    @Override
    protected void onPostCreate(Bundle savedInstanceState) {
        super.onPostCreate(savedInstanceState);
        report("LifecycleActivity onPostCreate");
    }

    @Override
    protected void onResume() {
        super.onResume();
        String marker;
        boolean actionBar;
        // In ascending order, as obtainStyledAttributes wants them.
        TypedArray a = getTheme().obtainStyledAttributes(
                new int[] {android.R.attr.windowActionBar, R.attr.gesherMarker});
        try {
            actionBar = a.getBoolean(0, true);
            marker = a.getString(1);
        } finally {
            a.recycle();
        }
        report("LifecycleActivity onResume, label=" + getTitle()
                + ", greeting=" + getString(R.string.greeting)
                + ", theme attr=" + marker
                + ", windowActionBar=" + actionBar);
        // A launch with this extra (gesher-app --ez com.gesher.lifecycle.FINISH true)
        // finishes the activity itself: the system server then pauses, stops and
        // destroys it.
        if (getIntent().getBooleanExtra("com.gesher.lifecycle.FINISH", false)) {
            report("LifecycleActivity finish()");
            finish();
        }
        // ... with com.gesher.lifecycle.REQUEST_PERMISSIONS it asks for a runtime
        // permission (the framework asks permissionmgr for its request state), and
        // finishes once the result comes.
        if (getIntent().getBooleanExtra("com.gesher.lifecycle.REQUEST_PERMISSIONS", false)) {
            requestPermissions(new String[] {android.Manifest.permission.CAMERA}, 7);
        }
        if (getIntent().getBooleanExtra("com.gesher.lifecycle.CHECK_SHARED_DIRECTORY", false)) {
            checkSharedDirectory();
        }
        if (getIntent().getBooleanExtra("com.gesher.lifecycle.RUN_NATIVE_CHILD", false)) {
            checkNativeChildren();
        }
        if (getIntent().getBooleanExtra("com.gesher.lifecycle.CHECK_ANDROID_DATA", false)) {
            checkAndroidDataCapacity();
        }
        if (getIntent().getBooleanExtra("com.gesher.lifecycle.CHECK_ART_CACHE", false)) {
            checkArtCache();
        }
        if (getIntent().getBooleanExtra("com.gesher.lifecycle.CHECK_SYSTEM_LINKER", false)) {
            checkSystemLinker();
        }
        // Test fixture only: an ordinary launch never reads this extra.
        if (getIntent().getBooleanExtra("com.gesher.lifecycle.CHECK_DATA_ANCESTORS", false)) {
            checkDataAncestors();
        }
    }

    private static boolean permitted(String path, int mode) {
        try {
            return Os.access(path, mode);
        } catch (ErrnoException denied) {
            if (denied.errno == OsConstants.EACCES || denied.errno == OsConstants.EPERM) return false;
            throw new AssertionError("Unexpected access(" + path + ") failure", denied);
        }
    }

    /**
     * Walks every parent of an absolute private database path, as a Unix SQLite
     * VFS does before it opens the file and as Chromium's base::CreateDirectory
     * does before it creates one (#986): lstat, stat and access(F_OK) on each
     * component from "/" through the app's own databases directory. "/" is the
     * root of the drive Gesher runs from; it is walked when the data is on that
     * drive (a path without /mnt/<drive>). The calls are android.system.Os,
     * i.e. Gesher's production POSIX layer in this installed app's
     * AppContainer. The report lists the identity every call returned so the
     * host can compare it with NTFS. A nested cache directory with spaces in
     * its names is then created as base::CreateDirectory creates one.
     *
     * The SQLite smoke at the end uses Android's ordinary SQLiteDatabase,
     * which in Gesher is SQLite's Win32 VFS. It checks that a private database
     * can be created, committed and read back; it does not run SQLCipher or a
     * Unix-VFS parent walk, and is not evidence for either.
     */
    /**
     * Chromium's POSIX base::CreateDirectoryAndGetError: every component of the
     * path from "/" is stat'ed; a missing one is made with mkdir(0700), and a
     * failed mkdir still counts when stat then finds a directory. AliExpress's
     * UC web core creates its "Code Cache/js" and "Shared Dictionary/cache"
     * this way (#986); before "/" answered stat it could create none.
     */
    private void createDirectoryWalkingFromRoot() {
        File top = new File(getCacheDir(), "gesher ancestor walk");
        File target = new File(top, "HTTP Cache/Code Cache/js");
        ArrayList<File> components = new ArrayList<>();
        for (File path = target; path != null; path = path.getParentFile()) components.add(0, path);
        if (!components.get(0).getPath().equals("/")) {
            throw new AssertionError("The walk does not start at /: " + components);
        }
        try {
            for (File component : components) {
                if (isDirectory(component)) continue;
                try {
                    Os.mkdir(component.getPath(), 0700);
                } catch (ErrnoException failed) {
                    if (!isDirectory(component)) {
                        throw new AssertionError("CreateDirectory walk failed at " + component, failed);
                    }
                }
            }
            if (!isDirectory(target)) throw new AssertionError("The walk did not create " + target);
        } finally {
            for (File path = target; path != null && !path.equals(top.getParentFile()); path = path.getParentFile()) {
                path.delete();
            }
        }
        report("LifecycleActivity CreateDirectory walk from / verified: " + components.size() + " components");
    }

    private static boolean isDirectory(File path) {
        try {
            return OsConstants.S_ISDIR(Os.stat(path.getPath()).st_mode);
        } catch (ErrnoException missing) {
            return false;
        }
    }

    private void checkDataAncestors() {
        File database = getDatabasePath("ancestor-fixture.db");
        if (!database.isAbsolute()) throw new AssertionError("Database path is not absolute: " + database);
        ArrayList<String> ancestors = new ArrayList<>();
        boolean onRuntimeDrive = !database.getPath().startsWith("/mnt/");
        for (File parent = database.getParentFile(); parent != null
                && (onRuntimeDrive || parent.getParent() != null); parent = parent.getParentFile()) {
            ancestors.add(0, parent.getPath());
        }
        for (String path : ancestors) {
            for (String part : path.split("/")) {
                if (part.equals("..") || part.equals(".")) {
                    throw new AssertionError("Database path is not canonical: " + path);
                }
            }
        }
        if (ancestors.size() < 4) throw new AssertionError("Too few database ancestors: " + ancestors);
        if (!new File(ancestors.get(ancestors.size() - 1)).isDirectory()) {
            throw new AssertionError("The databases directory is not an ordinary directory");
        }
        ArrayList<String> failures = new ArrayList<>();
        HashSet<String> identities = new HashSet<>();
        long now = System.currentTimeMillis() / 1000;
        for (String path : ancestors) {
            try {
                StructStat link = Os.lstat(path);
                StructStat target = Os.stat(path);
                if (!Os.access(path, OsConstants.F_OK)) throw new AssertionError("F_OK is false");
                if (!OsConstants.S_ISDIR(link.st_mode) || !OsConstants.S_ISDIR(target.st_mode)) {
                    throw new AssertionError("not reported as a directory");
                }
                if (link.st_ino != target.st_ino || link.st_dev != target.st_dev) {
                    throw new AssertionError("lstat and stat identify different directories");
                }
                // A made-up answer would repeat or be empty. NTFS gives each
                // directory its own file index, a volume serial and real times.
                if (link.st_ino == 0 || link.st_dev == 0 || link.st_nlink < 1
                        || link.st_mtime < 946684800L || link.st_mtime > now + 86400L
                        || link.st_ctime < 946684800L || link.st_ctime > now + 86400L) {
                    throw new AssertionError("implausible identity or times");
                }
                if (!identities.add(link.st_dev + ":" + link.st_ino)) {
                    throw new AssertionError("same device and inode as another ancestor");
                }
                report("LifecycleActivity ancestor path=" + path + " dev=" + Long.toUnsignedString(link.st_dev)
                        + " ino=" + Long.toUnsignedString(link.st_ino) + " nlink=" + link.st_nlink);
            } catch (ErrnoException | AssertionError failure) {
                failures.add(path + ": " + failure);
            }
        }
        if (!failures.isEmpty()) {
            throw new AssertionError("Data ancestor metadata failed: " + failures);
        }
        if (onRuntimeDrive) createDirectoryWalkingFromRoot();
        // The metadata query is not a grant: the CE parent holding every
        // package's directory stays unlistable and unreadable.
        String credentialParent = new File(getDataDir().getPath()).getParent();
        if (credentialParent == null || !ancestors.contains(credentialParent)) {
            throw new AssertionError("The CE data parent is not an ancestor of the database");
        }
        if (new File(credentialParent).list() != null || permitted(credentialParent, OsConstants.R_OK)
                || permitted(credentialParent, OsConstants.W_OK)) {
            throw new AssertionError("Ancestor metadata exposed the CE data parent: " + credentialParent);
        }
        try {
            Os.close(Os.open(credentialParent, OsConstants.O_RDONLY, 0));
            throw new AssertionError("Opened the CE data parent");
        } catch (ErrnoException denied) {
            if (denied.errno != OsConstants.EACCES && denied.errno != OsConstants.EPERM) throw new AssertionError(denied);
        }
        // Ordinary Win32-VFS smoke for the private database directory.
        deleteDatabase("ancestor-fixture.db");
        SQLiteDatabase db = openOrCreateDatabase("ancestor-fixture.db", MODE_PRIVATE, null);
        try {
            db.execSQL("CREATE TABLE sample(id INTEGER PRIMARY KEY, value TEXT)");
            db.execSQL("INSERT INTO sample(value) VALUES ('committed')");
            android.database.Cursor cursor = db.rawQuery("SELECT value FROM sample", null);
            try {
                if (!cursor.moveToFirst() || !"committed".equals(cursor.getString(0)) || cursor.getCount() != 1) {
                    throw new AssertionError("SQLite did not read back the committed row");
                }
            } finally {
                cursor.close();
            }
        } finally {
            db.close();
        }
        try {
            StructStat file = Os.lstat(database.getPath());
            if (!OsConstants.S_ISREG(file.st_mode) || file.st_size <= 0) {
                throw new AssertionError("The committed database is not a regular file");
            }
        } catch (ErrnoException failure) {
            throw new AssertionError("The committed database is missing", failure);
        }
        if (!deleteDatabase("ancestor-fixture.db")) throw new AssertionError("Database cleanup failed");
        report("LifecycleActivity data ancestors verified: " + ancestors.size()
                + " directories, win32 sqlite smoke only");
    }

    private void checkArtCache() {
        System.loadLibrary("art_cache_probe");
        try {
            String cache = new File(getCodeCacheDir(), "gesher-art").getCanonicalPath() + "/";
            int layers = 0;
            java.util.List<String> mappings = java.nio.file.Files.readAllLines(
                    java.nio.file.Path.of("/proc/self/maps"));
            for (String line : mappings) {
                String[] fields = line.split("\\s+", 6);
                if (fields.length != 6 || !fields[5].endsWith("/libart.so")) continue;
                // ADR 0086's real hook resolver consumes the pathname with
                // sscanf %s. The path must fit that token, not just Java's
                // six-field split that preserves spaces in the tail.
                String[] resolverFields = line.split("\\s+");
                if (resolverFields.length != 6 || !resolverFields[5].endsWith("/libart.so")) {
                    report("ART cache resolver mapping diagnostic: " + line);
                    throw new AssertionError("ART layer pathname is not a single resolver token");
                }
                String path = new File(fields[5]).getCanonicalPath();
                if (!path.startsWith(cache)) {
                    throw new AssertionError("ART layer is outside this app's private code cache");
                }
                if (!new File(path).isFile()) throw new AssertionError("ART layer has no backing file");
                requireMappedInode(fields, path);
                // The resolver opens the token it read, not its canonical
                // form: that name itself must reach the same ELF file.
                requireMappedInode(fields, fields[5]);
                byte[] magic = new byte[4];
                try (java.io.FileInputStream input = new java.io.FileInputStream(fields[5])) {
                    if (input.read(magic) != 4 || magic[0] != 0x7f || magic[1] != 'E'
                            || magic[2] != 'L' || magic[3] != 'F') {
                        throw new AssertionError("ART layer pathname does not open its ELF file");
                    }
                }
                layers++;
            }
            // The ELF loader may copy an app library into anonymous memory;
            // its load is the trigger, not evidence of a named file mapping.
            // The boot oat file is a real file mapping on the runtime volume.
            int bootFiles = 0;
            for (String line : mappings) {
                String[] fields = line.split("\\s+", 6);
                if (fields.length != 6 || !fields[5].endsWith("/boot-core-libart.oat")) continue;
                if (!fields[5].startsWith("/") || fields[5].indexOf('\\') >= 0) {
                    throw new AssertionError("Boot oat mapping is not named by a Linux path");
                }
                String path = new File(fields[5]).getCanonicalPath();
                if (!new File(path).isFile()) throw new AssertionError("Boot oat mapping has no backing file");
                requireMappedInode(fields, path);
                bootFiles++;
            }
            if (bootFiles == 0) throw new AssertionError("The installed boot oat has no named mapping");
            if (layers == 0) {
                // Preserve the actual kernel-backed names on a failing installed run:
                // the native load log alone does not establish visibility in maps.
                int named = 0;
                for (String line : mappings) {
                    if (line.toLowerCase(java.util.Locale.ROOT).contains("libart")) {
                        report("ART cache mapping diagnostic: " + line);
                    }
                    String[] fields = line.split("\\s+", 6);
                    if (fields.length == 6 && named++ < 12) {
                        report("ART cache named mapping sample: " + fields[5]);
                    }
                }
                report("ART cache mapping counts: total=" + mappings.size() + " named=" + named);
                throw new AssertionError("Loading an ELF did not map the ART layer");
            }
            report("LifecycleActivity private ART cache mapped and verified");
        } catch (IOException failure) {
            throw new AssertionError("Private ART cache unavailable", failure);
        }
    }

    // A maps line's inode is the file's, as stat reports it; it is 0 when the
    // mapping was not named by a path the process can stat.
    private void requireMappedInode(String[] fields, String path) {
        try {
            long inode = Long.parseUnsignedLong(fields[4]);
            if (inode == 0 || inode != Os.stat(path).st_ino) {
                throw new AssertionError("Mapping inode does not match its file: " + fields[4] + " " + path);
            }
        } catch (ErrnoException failure) {
            throw new AssertionError("Mapped file cannot be stat'ed: " + path, failure);
        }
    }

    private void checkSystemLinker() {
        String path = "/system/bin/linker64";
        try {
            FileDescriptor fd = Os.open(path, OsConstants.O_RDONLY, 0);
            android.system.StructStat stat;
            try {
                byte[] elf = new byte[64];
                stat = Os.fstat(fd);
                String name = Os.readlink("/proc/self/fd/" + fd.getInt$());
                if (Os.read(fd, elf, 0, elf.length) != elf.length || stat.st_size < elf.length
                        || !path.equals(name) || elf[0] != 127 || elf[1] != 'E' || elf[2] != 'L'
                        || elf[3] != 'F' || elf[4] != 2 || elf[5] != 1 || elf[18] != 62 || elf[19] != 0) {
                    throw new AssertionError("Wrong x86-64 system linker identity");
                }
            } finally { Os.close(fd); }
            int maps = 0;
            for (String line : java.nio.file.Files.readAllLines(java.nio.file.Path.of("/proc/self/maps"))) {
                if (line.endsWith(" " + path)) {
                    String[] fields = line.split("\\s+", 6);
                    if (Long.parseUnsignedLong(fields[4]) != stat.st_ino || fields[1].charAt(1) == 'w') {
                        throw new AssertionError("System linker mapping does not match the read-only file");
                    }
                    ++maps;
                }
            }
            if (maps != 1) throw new AssertionError("Expected one system linker mapping, found " + maps);
            try {
                Os.close(Os.open(path, OsConstants.O_WRONLY, 0));
                throw new AssertionError("Opened the system linker for writing");
            } catch (ErrnoException denied) {
                if (denied.errno != OsConstants.EROFS) throw denied;
            }
            report("LifecycleActivity verified the read-only x86-64 system linker file and mapping");
        } catch (IOException | ErrnoException failure) {
            throw new AssertionError("System linker identity unavailable", failure);
        }
    }

    private void checkAndroidDataCapacity() {
        StatFs filesystem = new StatFs("/data");
        if (filesystem.getBlockSizeLong() <= 0 || filesystem.getBlockCountLong() <= 0
                || filesystem.getAvailableBlocksLong() > filesystem.getBlockCountLong()) {
            throw new AssertionError("Invalid Android data filesystem capacity");
        }
        // Exercise the app-facing storage service, not just the literal /data
        // shortcut. This fixture uses the default low-space reserve (<= 500 MiB).
        File cache = getCacheDir();
        StorageManager storage = getSystemService(StorageManager.class);
        try {
            long available = storage.getAllocatableBytes(storage.getUuidForPath(cache));
            long usable = cache.getUsableSpace();
            if (available < 0 || available > filesystem.getTotalBytes()
                    || (filesystem.getAvailableBytes() > 1024L * 1024 * 1024
                        && (available == 0 || usable == 0))) {
                throw new AssertionError("Unexpected private storage capacity: allocatable="
                        + available + ", usable=" + usable);
            }
        } catch (IOException failure) {
            throw new AssertionError("Cannot query app cache volume", failure);
        }
        String statePath = new File(Environment.getDataDirectory(), "system/gesher-device").getPath();
        try {
            Os.close(Os.open(statePath, OsConstants.O_RDONLY, 0));
            throw new AssertionError("Installed app read the protected device state");
        } catch (ErrnoException e) {
            if (e.errno != OsConstants.EACCES && e.errno != OsConstants.EPERM) {
                throw new AssertionError("Expected the installed app's access to device state to be denied", e);
            }
        }
        report("LifecycleActivity Android data capacity and device-state isolation verified");
    }

    private void checkSharedDirectory() {
        // Exercise the installed app bootstrap and shared-storage broker
        // without requesting access to anyone else's files.
        File parent = getExternalFilesDir(null);
        if (parent == null) throw new AssertionError("External files directory unavailable");
        File child = new File(parent, "listing-" + java.util.UUID.randomUUID());
        if (!child.mkdir()) throw new AssertionError("Shared directory creation failed");
        try {
            for (int pass = 0; pass < 2; ++pass) {
                File[] entries = parent.listFiles();
                if (entries == null || !java.util.Arrays.asList(entries).contains(child)) {
                    throw new AssertionError("Missing shared directory on listing " + pass);
                }
            }
        } finally {
            if (!child.delete()) throw new AssertionError("Shared directory cleanup failed");
        }
        report("LifecycleActivity shared directory enumeration verified");
    }

    private String command(String... command) throws IOException, InterruptedException {
        ProcessBuilder builder = new ProcessBuilder(command)
                .redirectError(ProcessBuilder.Redirect.INHERIT);
        builder.environment().remove("GESHER_UID");
        Process child = builder.start();
        try {
            if (!child.waitFor(8, TimeUnit.SECONDS)) throw new IOException("child timed out");
            String output = new String(child.getInputStream().readAllBytes(), StandardCharsets.UTF_8);
            if (child.exitValue() != 0) {
                throw new IOException(command[0] + " returned " + child.exitValue() + ": " + output);
            }
            return output;
        } finally {
            child.destroy();
        }
    }

    private void checkNativeChildren() {
        try {
            FileDescriptor nul = Os.open("/dev/null", OsConstants.O_RDWR | OsConstants.O_CLOEXEC, 0);
            try {
                byte[] byteValue = {42};
                if (Os.read(nul, byteValue, 0, 1) != 0 || Os.write(nul, byteValue, 0, 1) != 1
                        || !OsConstants.S_ISCHR(Os.fstat(nul).st_mode)) {
                    throw new IOException("Invalid /dev/null behavior");
                }
            } finally {
                Os.close(nul);
            }
            command("/system/bin/sleep", "2"); // Observe the actual token from the host.
            int uid = android.os.Process.myUid();
            String id = command("/system/bin/id");
            if (!id.startsWith("uid=" + uid + "(")) throw new IOException(id);
            String packages = command("/system/bin/pm", "list", "packages", getPackageName());
            if (!packages.strip().equals("package:" + getPackageName())) {
                throw new IOException(packages);
            }
            report("LifecycleActivity native child UID " + uid + " and Binder verified");
            finish();
        } catch (IOException | InterruptedException | ErrnoException failure) {
            throw new IllegalStateException("Contained native child did not complete", failure);
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions,
            int[] grantResults) {
        StringBuilder s = new StringBuilder("LifecycleActivity onRequestPermissionsResult ")
                .append(requestCode).append(':');
        for (int i = 0; i < permissions.length; i++) {
            s.append(' ').append(permissions[i]).append('=').append(grantResults[i]);
        }
        report(s.toString());
        finish();
    }

    @Override
    protected void onPause() {
        super.onPause();
        report("LifecycleActivity onPause");
    }

    @Override
    protected void onStop() {
        super.onStop();
        report("LifecycleActivity onStop");
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        report("LifecycleActivity onDestroy");
    }
}
