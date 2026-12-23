/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
import com.gesher.server.Device;

import java.io.File;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;

/**
 * Production Device.createSystemTempDirectory on a host JVM whose java.io.tmpdir is the
 * Windows text an inherited TMPDIR can carry (#941). The runner sets ANDROID_DATA and the
 * working directory; nothing else is adapted.
 */
public final class AdmissionStagingHost {
    private static int checks;

    private static void check(boolean value, String reason) {
        if (!value) throw new AssertionError(reason);
        checks++;
    }

    public static void main(String[] args) throws Exception {
        Path cwd = Paths.get("").toAbsolutePath();
        Path data = Paths.get(System.getenv("ANDROID_DATA")).toAbsolutePath();
        String tmpdir = System.getProperty("java.io.tmpdir");
        check(!new File(tmpdir).isAbsolute(), "The fixture's java.io.tmpdir must be a Windows value: " + tmpdir);
        check(!Files.exists(data.resolve("system")), "The fixture starts without $ANDROID_DATA/system");

        // The issue's failure: the default temporary root resolves against the working
        // directory, so the guest-visible path is <cwd>/C:\...\Temp/<name>.
        Path defaultRoot = Files.createTempDirectory("gesher-apk-admission-");
        check(!defaultRoot.isAbsolute() && defaultRoot.toAbsolutePath().startsWith(cwd),
                "java.io.tmpdir default is expected to be relative here: " + defaultRoot);
        Files.delete(defaultRoot);

        Path first = Device.createSystemTempDirectory("gesher-apk-admission-");
        Path second = Device.createSystemTempDirectory("gesher-apk-admission-");
        check(first.isAbsolute() && second.isAbsolute(), "Staging must be absolute: " + first);
        check(first.getParent().equals(data.resolve("system"))
                        && second.getParent().equals(data.resolve("system")),
                "Staging must be under $ANDROID_DATA/system: " + first);
        check(first.getFileName().toString().startsWith("gesher-apk-admission-")
                        && !first.equals(second), "Each call gets its own prefixed directory");
        check(Files.isDirectory(first) && Files.list(first).findAny().isEmpty(), "A new empty directory");
        check(!first.startsWith(cwd), "Staging must not depend on the working directory");
        Path apk = first.resolve("base.apk");
        Files.write(apk, new byte[] {'P', 'K'});
        check(apk.toFile().getAbsolutePath().equals(apk.toString()),
                "The parser sees the same absolute path the copy was written to");
        Files.delete(apk);
        Files.delete(first);
        Files.delete(second);
        System.out.println("AdmissionStagingHost all passed: " + checks + " checks");
    }
}
