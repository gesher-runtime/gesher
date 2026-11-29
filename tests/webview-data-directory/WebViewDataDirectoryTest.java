/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package com.gesher.app.webview;

import java.util.HashMap;
import java.util.Locale;
import java.util.Map;

/** Android's suffix names kept where Windows can hold them; distinct escaped names otherwise. */
public final class WebViewDataDirectoryTest {
    static int checks;
    static final String P = "app_webview";

    static void check(boolean value, String label) {
        if (!value) throw new AssertionError(label);
        checks++;
    }

    static void kept(String suffix) {
        check(WebViewDataDirectory.keepsAndroidName(P, suffix), "kept: " + suffix);
        check(WebViewDataDirectory.select(P, suffix, null).equals(P + "_" + suffix), "Android name: " + suffix);
    }

    static void escaped(String suffix) {
        check(!WebViewDataDirectory.keepsAndroidName(P, suffix), "escaped: " + suffix);
        String name = WebViewDataDirectory.select(P, suffix, null);
        check(name.startsWith(P + "_%") && name.length() <= WebViewDataDirectory.MAX_NAME, "escaped name: " + name);
        windowsSafe(name);
    }

    /** One NTFS name that Windows does not alter: no reserved character, separator or trailing dot/space. */
    static void windowsSafe(String name) {
        check(name.length() <= WebViewDataDirectory.MAX_NAME, "length " + name.length());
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
        kept("tab\tcontrol\u0001");
        kept("CON");
        kept("NUL.txt");
        kept("com1");
        escaped(".");
        kept("..x");
        kept("עברית");
        kept("emoji😀");
        kept("50%");
        kept(new String(new char[243]).replace('\0', 'x'));

        escaped("trailing.");
        escaped("..");
        escaped("trailing ");
        escaped("back\\slash");
        escaped("x\\..\\escape");
        escaped("nul\0char");
        escaped("%leading");
        escaped("privateuse");
        escaped("lone\uD83D");
        escaped("lone\uDE00x");
        escaped(new String(new char[244]).replace('\0', 'x'));
        escaped(new String(new char[400]).replace('\0', 'X'));

        check(WebViewDataDirectory.escapedName(P, "Core.").equals(P + "_%%0043ore%002E"), "escaped form");
        check(WebViewDataDirectory.escapedName(P, "a.b").equals(P + "_%a.b"), "inner dot kept");
        String hashed = WebViewDataDirectory.escapedName(P, new String(new char[300]).replace('\0', 'y'));
        check(hashed.matches(P + "_%#[0-9a-f]{64}"), "long names hashed: " + hashed);

        // Case: NTFS opens an existing case variant, so the second spelling gets its own name.
        String[] listing = {"app_webview_fixtureA", "cache"};
        check(WebViewDataDirectory.select(P, "fixtureA", listing).equals("app_webview_fixtureA"), "own directory reused");
        String alias = WebViewDataDirectory.select(P, "FIXTUREa", listing);
        check(alias.equals(WebViewDataDirectory.escapedName(P, "FIXTUREa")), "case alias escaped: " + alias);
        check(!alias.equalsIgnoreCase("app_webview_fixtureA"), "case alias distinct");
        check(WebViewDataDirectory.select(P, "FIXTUREa", new String[]{"app_webview_fixtureA", "app_webview_FIXTUREa"})
                .equals("app_webview_FIXTUREa"), "case-sensitive directory keeps both");
        check(WebViewDataDirectory.select(P, "other", listing).equals("app_webview_other"), "unrelated name kept");

        // Distinct suffixes never share a directory, also when case is ignored.
        String[] suffixes = {"Core", "core", "CORE", "core.", "core ", "core%", "%core", "%%core", "%0063ore",
                "%0043ore", "%#x", "a\\b", "a%005Cb", "a:b", "ab", "trailing.", "trailing%002E", "", ".",
                "..", "x\0", "x\uD800", "x\uDC00", "𐀀", new String(new char[244]).replace('\0', 'z'),
                new String(new char[244]).replace('\0', 'Z'), new String(new char[300]).replace('\0', 'q'),
                new String(new char[301]).replace('\0', 'q')};
        // Escaped names differ from each other ignoring case, and from every kept Android name.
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
