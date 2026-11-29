/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package com.gesher.app.webview;

import java.util.HashMap;
import java.util.Locale;
import java.util.Map;

/** Android's suffix names kept where Windows can hold them; distinct escaped names otherwise. */
public final class WebViewDataDirectoryTest {
    static int checks;
    static final String P = "app_webview";
    static final String COLON = String.valueOf((char) 0xF03A);   // gesher-base's ':' on disk
    static final String PRIVATE = String.valueOf((char) 0xF041); // not a reserved character's code

    static void check(boolean value, String label) {
        if (!value) throw new AssertionError(label);
        checks++;
    }

    static String repeat(char c, int n) {
        return new String(new char[n]).replace('\0', c);
    }

    static void kept(String suffix) {
        check(WebViewDataDirectory.keepsAndroidName(P, suffix), "kept: " + suffix);
        check(WebViewDataDirectory.select(P, suffix, null).equals(P + "_" + suffix), "Android name: " + suffix);
    }

    static void escaped(String suffix) {
        check(!WebViewDataDirectory.keepsAndroidName(P, suffix), "escaped: " + suffix);
        String name = WebViewDataDirectory.select(P, suffix, null);
        check(name.startsWith(P + "_%"), "escaped name: " + name);
        check(name.length() <= P.length() + 3 + WebViewDataDirectory.MAX_ESCAPED, "escaped length: " + name);
        windowsSafe(name);
    }

    /** One NTFS name that Windows does not alter: no reserved character, separator or trailing dot/space. */
    static void windowsSafe(String name) {
        check(name.length() <= 255, "length " + name.length());
        for (char c : name.toCharArray()) {
            check(c >= 0x20 && c < 0x7f && "<>:\"/\\|?*".indexOf(c) < 0, "Windows-safe character in " + name);
        }
        char last = name.charAt(name.length() - 1);
        check(last != '.' && last != ' ', "no trailing dot or space: " + name);
        String stem = name.contains(".") ? name.substring(0, name.indexOf('.')) : name;
        check(!stem.matches("(?i)(CON|PRN|AUX|NUL|COM[0-9]|LPT[0-9])"), "not a device name: " + name);
    }

    public static void main(String[] args) {
        check(P.equals(WebViewDataDirectory.select(P, null, null)), "no suffix");
        // SmartThings' :Core process passes its process name.
        kept("com.samsung.android.oneconnect:Core");
        kept("");
        kept("fixtureA");
        kept("a<b>c\"d|e?f*g");
        kept("tab\tcontrol" + (char) 1);
        kept("CON");
        kept("NUL.txt");
        kept("com1");
        kept("..x");
        kept("\u05e2\u05d1\u05e8\u05d9\u05ea");
        kept("emoji\ud83d\ude00");
        kept("50%");
        // gesher-base decodes only U+F000 + a reserved character; others are ordinary names.
        kept("private" + PRIVATE + "use");
        kept("nul" + (char) 0xF000 + "code");
        kept("slash" + (char) 0xF02F + "code");
        kept(repeat('x', WebViewDataDirectory.MAX_KEPT_NAME - P.length() - 1));

        escaped(".");
        escaped("trailing.");
        escaped("..");
        escaped("trailing ");
        escaped("back\\slash");
        escaped("x\\..\\escape");
        escaped("nul\0char");
        escaped("%leading");
        escaped("private" + COLON + "use");
        escaped("control" + (char) 0xF001);
        escaped("lone\ud83d");
        escaped("lone\ude00x");
        escaped(repeat('x', WebViewDataDirectory.MAX_KEPT_NAME - P.length()));
        escaped(repeat('x', 244));
        escaped(repeat('X', 400));

        check(WebViewDataDirectory.escapedName(P, "Core.").equals(P + "_%%0043ore%002E"), "escaped form");
        check(WebViewDataDirectory.escapedName(P, "a.b").equals(P + "_%a.b"), "inner dot kept");
        check(WebViewDataDirectory.escapedName(P, "trailing\\dot.").equals(P + "_%trailing%005Cdot%002E"),
                "backslash and trailing dot escaped");
        check(WebViewDataDirectory.escapedName(P, repeat('y', 64)).equals(P + "_%" + repeat('y', 64)),
                "escaped part at the limit kept");
        String hashed = WebViewDataDirectory.escapedName(P, repeat('y', 65));
        check(hashed.matches(P + "_%#[0-9a-f]{64}"), "long names hashed: " + hashed);
        check(WebViewDataDirectory.escapedName(P, repeat('Y', 13)).matches(P + "_%#[0-9a-f]{64}"),
                "escaped part over the limit hashed");

        // Case: NTFS opens an existing case variant, so the second spelling gets its own name.
        String[] listing = {"app_webview_fixtureA", "cache"};
        check(WebViewDataDirectory.select(P, "fixtureA", listing).equals("app_webview_fixtureA"), "own directory reused");
        String alias = WebViewDataDirectory.select(P, "FIXTUREa", listing);
        check(alias.equals(WebViewDataDirectory.escapedName(P, "FIXTUREa")), "case alias escaped: " + alias);
        check(!alias.equalsIgnoreCase("app_webview_fixtureA"), "case alias distinct");
        check(WebViewDataDirectory.select(P, "FIXTUREa", new String[]{"app_webview_fixtureA", "app_webview_FIXTUREa"})
                .equals("app_webview_FIXTUREa"), "case-sensitive directory keeps both");
        check(WebViewDataDirectory.select(P, "other", listing).equals("app_webview_other"), "unrelated name kept");
        // The listing gives encoded characters decoded, as gesher-base's readdir does.
        check(WebViewDataDirectory.select(P, "a:B", new String[]{"app_webview_a:b"})
                .equals(WebViewDataDirectory.escapedName(P, "a:B")), "case alias of a decoded name");
        check(WebViewDataDirectory.select(P, "a:b", new String[]{"app_webview_a:b"}).equals("app_webview_a:b"),
                "decoded name is its own");

        // Profiles an earlier Gesher created under Android's name are used again.
        String legacyLong = repeat('l', 200);
        String[] legacy = {"app_webview_%legacy", "app_webview_x:y", "app_webview_" + legacyLong};
        check(WebViewDataDirectory.select(P, "%legacy", legacy).equals("app_webview_%legacy"), "legacy leading %");
        check(WebViewDataDirectory.select(P, "x" + COLON + "y", legacy).equals("app_webview_x" + COLON + "y"),
                "legacy private-use name, listed decoded");
        check(WebViewDataDirectory.select(P, legacyLong, legacy).equals("app_webview_" + legacyLong), "legacy long name");
        check(WebViewDataDirectory.select(P, "%LEGACY", legacy).equals(WebViewDataDirectory.escapedName(P, "%LEGACY")),
                "a legacy profile's case variant is not reused");
        check(WebViewDataDirectory.select(P, "%new", legacy).equals(WebViewDataDirectory.escapedName(P, "%new")),
                "no legacy profile: escaped");
        check(WebViewDataDirectory.select(P, "dot.", new String[]{"app_webview_dot."})
                .equals(WebViewDataDirectory.escapedName(P, "dot.")), "never accepted before: escaped");
        check(!WebViewDataDirectory.legacyAccepted("a:b") && !WebViewDataDirectory.legacyAccepted("a\\b")
                && WebViewDataDirectory.legacyAccepted("%x") && !WebViewDataDirectory.legacyAccepted(repeat('z', 244)),
                "the old acceptance rule");
        check(WebViewDataDirectory.decodeReserved("a" + COLON + PRIVATE).equals("a:" + PRIVATE), "decode");

        // Escaped names differ from each other ignoring case, and from every kept Android name.
        String[] suffixes = {"Core", "core", "CORE", "core.", "core ", "core%", "%core", "%%core", "%0063ore",
                "%0043ore", "%#x", "a\\b", "a%005Cb", "a:b", "a" + COLON + "b", "trailing.", "trailing%002E", "",
                ".", "..", "x\0", "x\ud800", "x\udc00", "\ud800\udc00", repeat('z', 244), repeat('Z', 244),
                repeat('q', 300), repeat('q', 301), repeat('y', 64), repeat('y', 65)};
        Map<String, String> escapedNames = new HashMap<>();
        for (String suffix : suffixes) {
            String owner = escapedNames.putIfAbsent(
                    WebViewDataDirectory.escapedName(P, suffix).toUpperCase(Locale.ROOT), suffix);
            check(owner == null, "escaped collision: " + suffix + " / " + owner);
        }
        for (String suffix : suffixes) {
            if (!WebViewDataDirectory.keepsAndroidName(P, suffix)) continue;
            String owner = escapedNames.get(WebViewDataDirectory.androidName(P, suffix).toUpperCase(Locale.ROOT));
            check(owner == null, "kept name in the escaped namespace: " + suffix + " / " + owner);
        }
        // Stable: the same suffix always gives the same name.
        check(WebViewDataDirectory.escapedName(P, "x:Y").equals(WebViewDataDirectory.escapedName(P, "x:Y")), "stable");
        System.out.println("WebViewDataDirectoryTest all passed: " + checks + " checks");
    }
}
