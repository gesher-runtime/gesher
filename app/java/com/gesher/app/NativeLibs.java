/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.app;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.file.AccessDeniedException;
import java.nio.file.DirectoryStream;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.NoSuchFileException;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.attribute.BasicFileAttributes;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Enumeration;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.function.BiPredicate;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/**
 * The APK's native libraries: what the package manager does at install time for an app
 * with {@code extractNativeLibs}. The {@code lib/x86_64/*.so} entries are copied into
 * {@code ApplicationInfo.nativeLibraryDir}, the app class loader's library search path,
 * where {@code System.loadLibrary} finds them; dalvikvm loads them with Gesher's ELF
 * loader (docs/native-libs.md).
 *
 * <p>Extracted libraries are published read-only, as the APKs beside them are: on Android
 * {@code /data/app/<package>-N/lib/<isa>} belongs to the system and an app cannot write it,
 * and since Android 14 an SDK that loads one of those files through a {@code DexClassLoader}
 * (a ZIP named {@code .so}, as AliExpress's SecurityGuard does) is refused it while it is
 * writable. The read-only state is the host's file attribute ({@code access(W_OK)} reports
 * it), with the guarantees and limits described in {@link ApkCode}.
 */
public final class NativeLibs {
    /** The ABI Gesher runs natively: x86-64 Android code. */
    public static final String ABI = "x86_64";

    /**
     * The ABIs Gesher supports, in preference order: x86_64 natively, then
     * arm64-v8a through the translator (docs/arm64.md, ADR 0047). This is the
     * order of {@code Build.SUPPORTED_ABIS} / {@code ro.product.cpu.abilist}.
     */
    public static final String[] SUPPORTED = {"x86_64", "arm64-v8a"};

    /**
     * Test seam: a rename into place that this answers true for is refused, as a volume
     * without POSIX renames (FAT, exFAT, the rooted storage's rename) refuses renaming onto
     * a read-only file.
     */
    static BiPredicate<Path, Path> sTestRefuseMove;

    private NativeLibs() {
    }

    /**
     * The best-matching ABI the APKs (a base APK and its splits) actually ship native code
     * for: the first of {@link #SUPPORTED} that one of them has a {@code lib/<abi>/*.so}
     * entry for, or {@code null} if none has native code for any of them. A split APK
     * install (.xapk, .apks) has its libraries in an ABI split (config.arm64_v8a.apk),
     * not in base.apk.
     */
    public static String abiFor(String... apks) throws IOException {
        int best = SUPPORTED.length;
        if (best == 0) return null;
        String[] prefixes = new String[best];
        for (int i = 0; i < best; i++) prefixes[i] = "lib/" + SUPPORTED[i] + "/";
        // Keep searching later splits for a preferred ABI, without reopening any
        // archive just to search it again for the fallback ABI.
        for (String apk : apks) {
            try (ZipFile zip = new ZipFile(apk)) {
                for (Enumeration<? extends ZipEntry> e = zip.entries(); e.hasMoreElements(); ) {
                    String name = e.nextElement().getName();
                    if (!name.endsWith(".so")) continue;
                    for (int i = 0; i < best; i++) {
                        String prefix = prefixes[i];
                        if (name.startsWith(prefix) && name.indexOf('/', prefix.length()) < 0) {
                            if (i == 0) return SUPPORTED[0];
                            best = i;
                            break;
                        }
                    }
                }
            }
        }
        return best < SUPPORTED.length ? SUPPORTED[best] : null;
    }

    /**
     * The ABI the package runs as ({@code ApplicationInfo.primaryCpuAbi}): the
     * APK's best match, or {@link #ABI} for an APK without native code (or one
     * that cannot be read).
     */
    public static String forApk(String... apks) {
        try {
            String abi = abiFor(apks);
            return abi != null ? abi : ABI;
        } catch (IOException e) {
            return ABI;
        }
    }

    /**
     * The directory name Android installs an ABI's libraries under
     * ({@code <code path>/lib/<name>}): {@code arm64} for arm64-v8a, the ABI's
     * own name otherwise (x86_64).
     */
    public static String instructionSetDir(String abi) {
        return "arm64-v8a".equals(abi) ? "arm64" : abi;
    }

    /**
     * Copies the APK's native libraries into {@code dir}; returns how many. The
     * ABI is the APK's best match ({@link #abiFor}); an arm64-v8a-only APK's
     * libraries are extracted and loaded through the translator, exactly as
     * x86_64 ones are.
     */
    public static int extract(String apk, String dir) throws IOException {
        String abi = abiFor(apk);
        return abi != null ? extract(apk, dir, abi) : 0;
    }

    /**
     * Copies the APK's native libraries for {@code abi} (the package's, {@link #abiFor}
     * over all its APKs) into {@code dir}, read-only; returns how many. A library already
     * on disk with identical contents is kept as it is, not rewritten, and made read-only
     * if an earlier release left it writable.
     */
    public static int extract(String apk, String dir, String abi) throws IOException {
        return extract(apk, dir, abi, null);
    }

    /**
     * The package manager's native-library directory for a system package's code
     * directory: {@code dir} holds exactly the APK's libraries for {@code abi}, extracted
     * as {@link #extract} does, with every other file or link removed (directories and
     * in-progress {@code .part} files aside).
     * A {@code dir} (or its {@code lib} parent) that is a link or not a directory is
     * refused, before anything is written. If a stale entry cannot be removed, this
     * throws: the directory is then not a faithful library path for the APK. Returns
     * how many libraries the APK has.
     */
    public static int syncDirectory(String apk, String dir, String abi) throws IOException {
        Path target = new File(dir).toPath();
        Path parent = target.getParent();
        if (parent != null) requireDirectoryOrAbsent(parent);
        requireDirectoryOrAbsent(target);
        HashSet<String> names = new HashSet<>();
        int count = extract(apk, dir, abi, names);
        if (Files.isDirectory(target, LinkOption.NOFOLLOW_LINKS)) {
            try (DirectoryStream<Path> stream = Files.newDirectoryStream(target)) {
                for (Path entry : stream) {
                    String name = entry.getFileName().toString();
                    BasicFileAttributes attributes;
                    try {
                        attributes = Files.readAttributes(entry, BasicFileAttributes.class,
                                LinkOption.NOFOLLOW_LINKS);
                    } catch (NoSuchFileException gone) {
                        continue;  // already gone: nothing left to load
                    }
                    boolean link = attributes.isSymbolicLink() || attributes.isOther();
                    // A listed library stays; Windows names are case-insensitive.
                    if (!link && attributes.isRegularFile()
                            && names.contains(name.toLowerCase(Locale.ROOT))) {
                        continue;
                    }
                    // A plain directory is never loaded as a library, and a .part file
                    // is another extraction still writing (it is renamed when done).
                    if (!link && (attributes.isDirectory()
                            || (attributes.isRegularFile() && name.endsWith(".part")))) {
                        continue;
                    }
                    // Anything else (a library the APK no longer has, whatever its name's
                    // case, or a link, removed itself and not its target) must not stay
                    // loadable from the package's library path: if it cannot be removed,
                    // the directory is not the APK's and the sync fails.
                    try {
                        Files.deleteIfExists(entry);
                    } catch (IOException e) {
                        throw new IOException("Cannot remove " + entry
                                + " from the native library directory", e);
                    }
                }
            }
        }
        return count;
    }

    private static void requireDirectoryOrAbsent(Path path) throws IOException {
        BasicFileAttributes attributes;
        try {
            attributes = Files.readAttributes(path, BasicFileAttributes.class,
                    LinkOption.NOFOLLOW_LINKS);
        } catch (NoSuchFileException absent) {
            return;
        }
        // isOther: a Windows junction or other reparse point, not a plain directory.
        if (attributes.isSymbolicLink() || attributes.isOther() || !attributes.isDirectory()) {
            throw new IOException("Refusing native library path that is not a directory: "
                    + path);
        }
    }

    private static int extract(String apk, String dir, String abi, Set<String> names)
            throws IOException {
        String prefix = "lib/" + abi + "/";
        int count = 0;
        byte[] buffer = new byte[64 * 1024];
        byte[] existing = new byte[64 * 1024];
        try (ZipFile zip = new ZipFile(apk)) {
            List<ZipEntry> libraries = new ArrayList<>();
            for (Enumeration<? extends ZipEntry> e = zip.entries(); e.hasMoreElements(); ) {
                ZipEntry entry = e.nextElement();
                String name = entry.getName();
                if (entry.isDirectory() || !name.startsWith(prefix) || !name.endsWith(".so")
                        || name.indexOf('/', prefix.length()) >= 0) {
                    continue;
                }
                validateWindowsLeaf(name.substring(prefix.length()));
                libraries.add(entry);
            }
            // Validate the complete selected set before opening any destination.
            // ZIP uses '/', but Windows also interprets '\\' and ':' as path syntax.
            Path root = Path.of(dir).toAbsolutePath().normalize();
            for (ZipEntry entry : libraries) {
                File out = new File(dir, entry.getName().substring(prefix.length()));
                // Defense in depth beside validateWindowsLeaf: the destination stays in dir.
                Path target = out.toPath().toAbsolutePath().normalize();
                if (!target.startsWith(root) || target.equals(root)) {
                    throw new IOException("Native library path escapes its directory");
                }
                if (names != null) names.add(out.getName().toLowerCase(Locale.ROOT));
                // Unchanged: keep the file a running process may have mapped. Its bytes are
                // the APK's, so a writable one (an earlier release's) is made read-only; if
                // the attribute cannot be set now, the next extraction or boot tries again.
                if (sameContents(zip, entry, out, buffer, existing)) {
                    if (out.canWrite()) markReadOnly(out.toPath());
                    count++;
                    continue;
                }
                out.getParentFile().mkdirs();
                // Write beside it and rename over it: a running process maps its
                // libraries from these files, and Windows refuses to truncate a
                // mapped file, but replaces it by rename. A name of its own, so
                // concurrent extractions do not share one; ATOMIC_MOVE is a plain
                // rename() (REPLACE_EXISTING would unlink the target first).
                File part = File.createTempFile(out.getName(), ".part", out.getParentFile());
                boolean moved = false;
                try {
                    try (InputStream in = zip.getInputStream(entry);
                            OutputStream os = new FileOutputStream(part)) {
                        for (int n; (n = in.read(buffer)) > 0; ) {
                            os.write(buffer, 0, n);
                        }
                    }
                    // Published read-only, as the installer publishes APKs: the attribute
                    // goes with the file when it is renamed into place.
                    if (!part.setReadOnly()) {
                        throw new IOException("Cannot make extracted native library read-only: "
                                + part);
                    }
                    replace(part.toPath(), out.toPath());
                    moved = true;
                } finally {
                    if (!moved) {
                        // Read-only by now: Windows does not delete a read-only file.
                        part.setWritable(true);
                        part.delete();
                    }
                }
                count++;
            }
        }
        return count;
    }

    /**
     * Renames {@code part} over {@code out}. A volume without POSIX renames (FAT, exFAT),
     * and the rooted storage's rename, cannot rename onto a read-only file: the library
     * being replaced loses its attribute first, and gets it back if the rename still fails.
     */
    private static void replace(Path part, Path out) throws IOException {
        try {
            move(part, out);
        } catch (IOException refused) {
            File target = out.toFile();
            if (!Files.isRegularFile(out, LinkOption.NOFOLLOW_LINKS) || target.canWrite()
                    || !target.setWritable(true)) {
                throw refused;
            }
            try {
                move(part, out);
            } catch (IOException again) {
                target.setReadOnly();
                again.addSuppressed(refused);
                throw again;
            }
        }
    }

    /** A plain rename ({@code ATOMIC_MOVE}: REPLACE_EXISTING would unlink the target first). */
    private static void move(Path part, Path out) throws IOException {
        BiPredicate<Path, Path> refuse = sTestRefuseMove;
        if (refuse != null && refuse.test(part, out)) {
            throw new AccessDeniedException(part.toString(), out.toString(), "rename refused");
        }
        Files.move(part, out, StandardCopyOption.ATOMIC_MOVE);
    }

    /**
     * Sets the read-only attribute of a library that was just compared with its APK entry.
     * The attribute is set by path, which follows a link, so the file is checked again right
     * before: a link (or junction) put in its place since, or a file another name shares (a
     * hard link: the attribute belongs to the file, not to the name), is left as it is. Where
     * the file system reports no link count, that check is skipped. Not a security boundary
     * (see {@link ApkCode}): it keeps the installer from marking a file it did not write.
     * Returns whether the file is now read-only.
     */
    private static boolean markReadOnly(Path library) {
        try {
            if (!Files.isRegularFile(library, LinkOption.NOFOLLOW_LINKS)) return false;
            Object links;
            try {
                links = Files.getAttribute(library, "unix:nlink", LinkOption.NOFOLLOW_LINKS);
            } catch (UnsupportedOperationException | IllegalArgumentException unsupported) {
                links = null;
            }
            if (links instanceof Integer count && count > 1) return false;
        } catch (IOException | SecurityException cannotCheck) {
            return false;
        }
        return library.toFile().setReadOnly();
    }

    /**
     * The installed package manager's repair of an installed package's extracted libraries
     * ({@code <codePath>/lib/<isa>}, {@code apks} being its base and split APKs): each
     * writable {@code .so} file there is compared with the library the APKs have under that
     * name for the package's ABI ({@link #abiFor}; the last APK that has it, as
     * {@link #extract} writes them in order) and made read-only only if its bytes are that
     * library's. Nothing is read from the APKs when every library is already read-only.
     * Returns the names of the libraries left writable: a file the APKs have no library
     * for, one whose bytes differ, or one whose attribute could not be set; and, as
     * {@code <isa>/<name>}, a writable library in another ABI's directory, which is not the
     * package's library path and is never marked. A directory (or its {@code lib} parent)
     * that is a link, a junction or not a directory is not the installer's: nothing is
     * marked through it. Throws {@link IOException} when the APKs or the directory cannot
     * be read now.
     */
    public static List<String> sealInstalled(String codePath, String... apks) throws IOException {
        List<String> left = new ArrayList<>();
        Path libRoot = Path.of(codePath, "lib");
        if (!plainDirectory(libRoot)) return left;
        Map<String, List<Path>> writable = new HashMap<>();
        for (String abi : SUPPORTED) {
            List<Path> found = writableLibraries(libRoot.resolve(instructionSetDir(abi)));
            if (!found.isEmpty()) writable.put(abi, found);
        }
        if (writable.isEmpty()) return left;
        String abi = abiFor(apks);
        if (abi == null) abi = ABI;
        // Another ABI's directory is not where the package's libraries load from: reported,
        // so a stray file there that makes every boot read the APKs is not silent.
        for (String other : SUPPORTED) {
            if (other.equals(abi) || !writable.containsKey(other)) continue;
            for (Path library : writable.get(other)) {
                left.add(instructionSetDir(other) + "/" + library.getFileName());
            }
        }
        List<Path> candidates = writable.get(abi);
        if (candidates == null) return left;
        // The entry each name was extracted from (Windows names are case-insensitive): the
        // last APK that has one, as extract() overwrites in APK order.
        String prefix = "lib/" + abi + "/";
        Map<String, ZipFile> sourceArchive = new HashMap<>();
        Map<String, ZipEntry> sourceEntry = new HashMap<>();
        List<ZipFile> opened = new ArrayList<>();
        try {
            for (String apk : apks) {
                ZipFile zip = new ZipFile(apk);
                opened.add(zip);
                for (Enumeration<? extends ZipEntry> e = zip.entries(); e.hasMoreElements(); ) {
                    ZipEntry entry = e.nextElement();
                    String name = entry.getName();
                    if (entry.isDirectory() || !name.startsWith(prefix) || !name.endsWith(".so")
                            || name.indexOf('/', prefix.length()) >= 0) {
                        continue;
                    }
                    String key = name.substring(prefix.length()).toLowerCase(Locale.ROOT);
                    sourceArchive.put(key, zip);
                    sourceEntry.put(key, entry);
                }
            }
            byte[] a = new byte[64 * 1024];
            byte[] b = new byte[64 * 1024];
            for (Path library : candidates) {
                String name = library.getFileName().toString();
                String key = name.toLowerCase(Locale.ROOT);
                ZipEntry entry = sourceEntry.get(key);
                boolean sealed = entry != null
                        && sameContents(sourceArchive.get(key), entry, library.toFile(), a, b)
                        && markReadOnly(library);
                if (!sealed) left.add(name);
            }
        } finally {
            for (ZipFile zip : opened) zip.close();
        }
        return left;
    }

    /** Whether {@code path} is a directory itself: not a link, a junction or absent. */
    private static boolean plainDirectory(Path path) throws IOException {
        BasicFileAttributes attributes;
        try {
            attributes = Files.readAttributes(path, BasicFileAttributes.class,
                    LinkOption.NOFOLLOW_LINKS);
        } catch (NoSuchFileException absent) {
            return false;
        }
        // isOther: a Windows junction or other reparse point, not a plain directory.
        return attributes.isDirectory() && !attributes.isSymbolicLink() && !attributes.isOther();
    }

    /**
     * The writable regular {@code .so} files in {@code dir} (none if it is not a plain
     * directory).
     */
    private static List<Path> writableLibraries(Path dir) throws IOException {
        List<Path> writable = new ArrayList<>();
        if (!plainDirectory(dir)) return writable;
        try (DirectoryStream<Path> stream = Files.newDirectoryStream(dir, "*.so")) {
            for (Path entry : stream) {
                BasicFileAttributes attributes;
                try {
                    attributes = Files.readAttributes(entry, BasicFileAttributes.class,
                            LinkOption.NOFOLLOW_LINKS);
                } catch (NoSuchFileException gone) {
                    continue;
                }
                // A link (or junction) is never a library the installer wrote.
                if (attributes.isRegularFile() && !attributes.isSymbolicLink()
                        && !attributes.isOther() && entry.toFile().canWrite()) {
                    writable.add(entry);
                }
            }
        }
        return writable;
    }

    private static boolean sameContents(ZipFile zip, ZipEntry entry, File file, byte[] a,
            byte[] b) throws IOException {
        Path path = file.toPath();
        if (!Files.isRegularFile(path, LinkOption.NOFOLLOW_LINKS)) return false;
        long size = entry.getSize();
        if (size >= 0 && Files.size(path) != size) return false;
        try (InputStream expected = zip.getInputStream(entry);
                InputStream actual = Files.newInputStream(path, LinkOption.NOFOLLOW_LINKS)) {
            while (true) {
                int n = expected.readNBytes(a, 0, a.length);
                int m = actual.readNBytes(b, 0, n == 0 ? 1 : n);
                if (n != m) return false;
                if (n == 0) return true;
                if (!Arrays.equals(a, 0, n, b, 0, n)) return false;
            }
        }
    }

    private static void validateWindowsLeaf(String name) throws IOException {
        for (int i = 0; i < name.length(); i++) {
            char c = name.charAt(i);
            if (c < 32 || "<>:\"/\\|?*".indexOf(c) >= 0) {
                throw new IOException("Native library name is not a Windows file name");
            }
        }
        // Keep DOS device stems out of extraction, including their console aliases
        // and ASCII spaces before an extension (e.g. NUL .so).
        int stemEnd = name.indexOf('.');
        while (stemEnd > 0 && name.charAt(stemEnd - 1) == ' ') stemEnd--;
        String stem = name.substring(0, stemEnd).toUpperCase(Locale.ROOT);
        if (stem.equals("CON") || stem.equals("PRN") || stem.equals("AUX")
                || stem.equals("NUL") || stem.equals("CONIN$") || stem.equals("CONOUT$")
                || (stem.length() == 4
                && (stem.startsWith("COM") || stem.startsWith("LPT"))
                && "123456789\u00b9\u00b2\u00b3".indexOf(stem.charAt(3)) >= 0)) {
            throw new IOException("Native library name denotes a Windows device");
        }
    }
}
