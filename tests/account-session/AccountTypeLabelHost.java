/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
import java.lang.reflect.Method;

/**
 * The account chooser's type rows (issue #887): the production label sanitizer and row
 * text. An authenticator writes its own label and type, so the label may not reorder the
 * row, and the type comes first so that a label too wide for the row loses its own end,
 * never the type.
 */
public final class AccountTypeLabelHost {
    static int checks;
    static void check(boolean ok, String why) { if (!ok) throw new AssertionError(why); checks++; }
    static Method label, row, display;
    static String label(CharSequence text) throws Exception { return (String) label.invoke(null, text); }
    static void label(String expected, CharSequence text, String why) throws Exception {
        String actual = label(text);
        check(expected == null ? actual == null : expected.equals(actual), why + ": " + escaped(actual));
    }
    static String escaped(String text) {
        if (text == null) return "null";
        StringBuilder out = new StringBuilder();
        for (char c : text.toCharArray()) {
            if (c >= 0x20 && c < 0x7F) out.append(c); else out.append(String.format("\\u%04X", (int) c));
        }
        return out.toString();
    }
    static boolean wellFormed(String text) {
        for (int i = 0; i < text.length(); i++) {
            char c = text.charAt(i);
            if (Character.isHighSurrogate(c)) {
                if (i + 1 >= text.length() || !Character.isLowSurrogate(text.charAt(i + 1))) return false;
                i++;
            } else if (Character.isLowSurrogate(c)) return false;
        }
        return true;
    }

    public static void main(String[] args) throws Exception {
        Class<?> service = Class.forName("com.gesher.server.AccountManagerService");
        Class<?> chooser = Class.forName("com.gesher.server.AccountChooser");
        label = service.getDeclaredMethod("typeLabelText", CharSequence.class); label.setAccessible(true);
        row = chooser.getDeclaredMethod("typeRow", String.class, String.class); row.setAccessible(true);
        display = chooser.getDeclaredMethod("displayType", String.class); display.setAccessible(true);
        java.lang.reflect.Field capField = service.getDeclaredField("MAX_TYPE_LABEL"); capField.setAccessible(true);
        int cap = capField.getInt(null);
        check(cap == 40, "label cap " + cap);

        // Ordinary labels, in any script, are kept; nothing visible means no label.
        label(null, null, "no label");
        label(null, " \t\n ", "blank label");
        label("Google", " Google\n", "trimmed line");
        label("\u05d2\u05d5\u05d2\u05dc", "\u05d2\u05d5\u05d2\u05dc", "Hebrew label");
        label("Caf\u00e9 \ud83d\ude00", "Caf\u00e9 \ud83d\ude00", "accented letter and emoji");

        // Direction and zero-width characters (format), controls and other invisibles.
        label("elgooG", "\u202EelgooG", "right-to-left override");
        label("Goodevil", "Good\u202Eevil\u202C", "override inside a label");
        label("abcd", "a\u2066b\u2067c\u2068d\u2069", "directional isolates");
        label("abcdef", "a\u200Bb\u200Ec\u200Fd\uFEFFe\u061Cf", "zero-width and marks");
        label("ab", "a\u0000b", "NUL");
        label("ab", "a\u0085\u009Bb", "C1 controls");
        label("ab", "a\uE000b", "private use");
        label("ab", "a\u0378b", "unassigned");
        label("ab", "a\uD800b", "lone high surrogate");
        label("ab", "a\uDC00b", "lone low surrogate");
        label("ab", "a\u3164\u115F\u1160\uFFA0\u2800b", "invisible letters");
        label(null, "\u3164\u2800\u200B\u202E", "only invisible characters");

        // Every kind of space or line break becomes one space.
        label("a b c", "a\u2028b\u2029c", "line and paragraph separators");
        label("a b", "a\u00A0b", "no-break space");
        label("a b", "a \u00A0\u3000\u2007\t\r\n  b", "run of mixed spaces");
        label("a b", "a\u200B \u200B \u202Eb", "spaces around invisibles");
        label("Google", "\u00A0\u3000Google\u2028\u2029", "padded ends");

        // Long padding can no longer push the type out of the row.
        label("Google", "\u3164\u2800\u00A0".repeat(500) + "Google", "invisible leading padding");
        label("Google x", "Google" + "\u00A0".repeat(500) + "x", "space padding inside");

        // The cap counts code points, ends in an ellipsis when cut and keeps pairs whole.
        String forty = "x".repeat(40);
        label(forty, forty, "exactly the cap");
        label(forty, forty + "\u200B\u202E \u00A0", "the cap with trailing invisibles");
        label("x".repeat(39) + "\u2026", "x".repeat(41), "one past the cap");
        label("x".repeat(39) + "\u2026", "x".repeat(5000), "long label");
        label("x".repeat(38) + "\u2026", "x".repeat(38) + " " + "y".repeat(10), "no space before the ellipsis");
        String emoji = "\ud83d\ude00";
        label("x".repeat(38) + emoji + "\u2026", "x".repeat(38) + emoji.repeat(3), "pair at the cut");
        label("x".repeat(39) + "\u2026", "x".repeat(39) + emoji.repeat(3), "pair just past the cut");
        String pairs = label(emoji.repeat(100));
        check(pairs.equals(emoji.repeat(39) + "\u2026") && wellFormed(pairs)
                && pairs.codePointCount(0, pairs.length()) == cap, "pairs at the cap: " + escaped(pairs));
        for (int n = 30; n < 50; n++) {
            String text = label("a".repeat(n % 3) + emoji.repeat(n) + "b");
            check(wellFormed(text) && text.codePointCount(0, text.length()) <= cap, "split pair at " + n);
        }

        // Default-ignorable nonspacing marks render as nothing and are dropped too.
        label("ab", "a\u034Fb", "combining grapheme joiner");
        label("ab", "a\uFE00\uFE0Eb\uFE0F", "variation selectors");
        label("ab", "a\uDB40\uDD00\uDB40\uDDEFb", "supplementary variation selectors");
        label("ab", "a\u17B4\u17B5b", "Khmer inherent vowels");
        label("ab", "a\u180B\u180C\u180D\u180Fb", "Mongolian free variation selectors");
        label("ab", "a\uD81B\uDFE4b", "Khitan filler");
        label(null, "\u034F\uFE0F\u17B4\u180B", "only ignorable marks");
        label("a\u0301", "a\u0301", "an ordinary combining mark is kept");
        // Joiners are format characters: a joined emoji sequence shows as its parts.
        label("\ud83d\udc68\ud83d\udc69", "\ud83d\udc68\u200D\ud83d\udc69\uFE0F", "ZWJ sequence split");

        // The row: the type first, isolated left to right, then an em dash and the label;
        // the isolated type alone without one.
        check("\u2066com.google\u2069 \u2014 Google".equals(row.invoke(null, "Google", "com.google")), "labelled row");
        check("\u2066com.google\u2069".equals(row.invoke(null, null, "com.google")), "unlabelled row is isolated");
        check("\u2066com.google\u2069 \u2014 \u05d2\u05d5\u05d2\u05dc"
                .equals(row.invoke(null, "\u05d2\u05d5\u05d2\u05dc", "com.google")), "Hebrew label after the type");
        String wide = label("\uFDFD".repeat(100));
        String wideRow = (String) row.invoke(null, wide, "com.google");
        check(wideRow.startsWith("\u2066com.google\u2069 \u2014 ") && wideRow.endsWith("\u2026"),
                "a wide label follows the type: " + escaped(wideRow));
        check("a-b_c.D9".equals(display.invoke(null, "a-b_c.D9")), "plain type unchanged");
        check("odd\\u0020type\\u202E\\u2066".equals(display.invoke(null, "odd type\u202E\u2066")),
                "type characters escaped for display");
        check("x\\uD83D\\uDE00".equals(display.invoke(null, "x" + emoji)), "type pair escaped per unit");
        check("\u2066t\\u2069\\u202E\u2069 \u2014 L".equals(row.invoke(null, "L", "t\u2069\u202E")),
                "a type cannot close the row's isolate");

        // The shown type is at most 256 characters, cut only after a whole character.
        java.lang.reflect.Field displayCap = chooser.getDeclaredField("MAX_DISPLAY_TYPE");
        displayCap.setAccessible(true);
        check(displayCap.getInt(null) == 256, "display cap");
        check(((String) display.invoke(null, "a".repeat(256))).equals("a".repeat(256)), "256-char type kept whole");
        check(((String) display.invoke(null, "a".repeat(257))).equals("a".repeat(255) + "\u2026"), "257-char type cut");
        String hebrew = (String) display.invoke(null, "\u05d0".repeat(60));
        check(hebrew.equals("\\u05D0".repeat(42) + "\u2026"), "60 escapes cut at a whole escape: " + escaped(hebrew));
        String longShown = (String) display.invoke(null, "\u05d0".repeat(2000));
        check(longShown.equals("\\u05D0".repeat(42) + "\u2026"), "long escaped type is cut at a whole escape");
        check(((String) display.invoke(null, "\u05d0".repeat(42))).equals("\\u05D0".repeat(42)),
                "42 escapes (252) kept whole");
        String pairType = (String) display.invoke(null, "x" + emoji.repeat(100));
        check(pairType.equals("x" + "\\uD83D\\uDE00".repeat(21) + "\u2026"),
                "a pair's escapes are never split: " + escaped(pairType));
        for (int n = 0; n < 12; n++) {
            String type = "a".repeat(n) + "\u05d0".repeat(60);
            String shown = (String) display.invoke(null, type);
            check(shown.length() <= 256 && shown.endsWith("\u2026")
                    && (shown.length() - 1 - n) % 6 == 0 && shown.length() - 1 > 256 - 7,
                    "cut at a whole escape after " + n + ": " + shown.length());
        }
        System.out.println("AccountTypeLabelHost all passed: " + checks + " checks");
    }
}
