package com.gesher.app.webview;

import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;

/**
 * The name of a process's WebView data directory (docs/webview.md).
 *
 * <p>Android's WebView keeps its data in {@code app_webview} or, after
 * {@code WebView.setDataDirectorySuffix(suffix)}, in {@code app_webview_<suffix>}. Android
 * accepts every suffix without a '/' (SmartThings passes its process name,
 * {@code com.samsung.android.oneconnect:Core}). Gesher keeps that name whenever Windows can
 * store it as its own directory: gesher-base stores the characters Windows reserves
 * ({@code < > : " | ? *}, 1-31) as private-use characters and gives them back to Linux code
 * (ADR 0083), so the app lists and opens the name it chose.
 *
 * <p>A few names cannot be stored that way: '\' separates names on Windows, a NUL is not a
 * file name character, a trailing dot or space is dropped by Windows, a private-use
 * character in U+F000-U+F0FF or an unpaired surrogate aliases another name, and a name
 * longer than 255 UTF-16 units does not fit. NTFS also folds case, so {@code Core} and
 * {@code core} would share a directory. Those suffixes get an escaped name instead, in a
 * separate namespace that no kept name can reach: {@code app_webview_%} followed by the
 * suffix with every character except a-z, 0-9, '-', '_' and a non-final '.' written as
 * {@code %XXXX} (its UTF-16 unit in upper-case hex). Distinct suffixes give distinct escaped
 * names even when case is ignored; a name that would be too long becomes
 * {@code app_webview_%#<SHA-256 of the suffix>}. Device names (CON, NUL, COM1) cannot occur:
 * every name starts with the {@code app_webview} prefix.
 */
final class WebViewDataDirectory {
    /** NTFS's limit for one name, in UTF-16 units. */
    static final int MAX_NAME = 255;
    private static final String HEX = "0123456789ABCDEF";

    private WebViewDataDirectory() {
    }

    /** Android's name: prefix, or prefix_suffix. */
    static String androidName(String prefix, String suffix) {
        return suffix == null ? prefix : prefix + "_" + suffix;
    }

    /** Whether gesher-base stores Android's name as itself, in a directory of its own. */
    static boolean keepsAndroidName(String prefix, String suffix) {
        if (suffix == null) return true;
        if (androidName(prefix, suffix).length() > MAX_NAME) return false;
        if (suffix.startsWith("%")) return false; // the escaped names' namespace
        if (!suffix.isEmpty()) {
            char last = suffix.charAt(suffix.length() - 1);
            if (last == '.' || last == ' ') return false;
        }
        for (int i = 0; i < suffix.length(); i++) {
            char c = suffix.charAt(i);
            if (c == 0 || c == '\\' || c == '/') return false;
            if (c >= 0xF000 && c <= 0xF0FF) return false;
            if (Character.isHighSurrogate(c)) {
                if (i + 1 < suffix.length() && Character.isLowSurrogate(suffix.charAt(i + 1))) {
                    i++;
                    continue;
                }
                return false;
            }
            if (Character.isLowSurrogate(c)) return false;
        }
        return true;
    }

    /** The escaped name: distinct for distinct suffixes, also when case is ignored. */
    static String escapedName(String prefix, String suffix) {
        StringBuilder sb = new StringBuilder(prefix.length() + 2 + suffix.length() * 5);
        sb.append(prefix).append("_%");
        for (int i = 0; i < suffix.length(); i++) {
            char c = suffix.charAt(i);
            boolean last = i == suffix.length() - 1;
            if (c >= 'a' && c <= 'z' || c >= '0' && c <= '9' || c == '-' || c == '_'
                    || c == '.' && !last) {
                sb.append(c);
            } else {
                sb.append('%');
                for (int shift = 12; shift >= 0; shift -= 4) sb.append(HEX.charAt((c >> shift) & 0xF));
            }
        }
        if (sb.length() <= MAX_NAME) return sb.toString();
        return prefix + "_%#" + sha256(suffix);
    }

    /**
     * The name to use: Android's when gesher-base keeps it and no other directory in the
     * parent has it under a different case ({@code existing} is the parent's listing, or
     * null), otherwise the escaped name.
     */
    static String select(String prefix, String suffix, String[] existing) {
        String name = androidName(prefix, suffix);
        if (suffix != null && (!keepsAndroidName(prefix, suffix) || foldedOnly(name, existing))) {
            return escapedName(prefix, suffix);
        }
        return name;
    }

    /** Whether the listing has name under another case only (NTFS would open that one). */
    static boolean foldedOnly(String name, String[] existing) {
        if (existing == null) return false;
        boolean folded = false;
        for (String other : existing) {
            if (other.equals(name)) return false;
            if (other.length() == name.length() && other.equalsIgnoreCase(name)) folded = true;
        }
        return folded;
    }

    private static String sha256(String value) {
        try {
            // Each UTF-16 unit as is: a charset would replace an unpaired surrogate.
            byte[] units = new byte[value.length() * 2];
            for (int i = 0; i < value.length(); i++) {
                units[2 * i] = (byte) (value.charAt(i) >> 8);
                units[2 * i + 1] = (byte) value.charAt(i);
            }
            byte[] digest = MessageDigest.getInstance("SHA-256").digest(units);
            StringBuilder sb = new StringBuilder(digest.length * 2);
            for (byte b : digest) sb.append(HEX.charAt((b >> 4) & 0xF)).append(HEX.charAt(b & 0xF));
            return sb.toString().toLowerCase(java.util.Locale.ROOT);
        } catch (NoSuchAlgorithmException e) {
            throw new IllegalStateException(e);
        }
    }
}
