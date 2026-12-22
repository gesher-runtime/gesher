/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
import java.lang.reflect.Method;

/**
 * The account chooser's type rows (issue #887): the production label sanitizer and row
 * text. An authenticator writes its own label and type, so neither may reorder, hide or
 * crowd out the row the user picks.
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

        // The row: the label, then the type isolated left to right; the type alone without one.
        check("Google \u2066(com.google)\u2069".equals(row.invoke(null, "Google", "com.google")), "labelled row");
        check("com.google".equals(row.invoke(null, null, "com.google")), "unlabelled row");
        check("a-b_c.D9".equals(display.invoke(null, "a-b_c.D9")), "plain type unchanged");
        check("odd\\u0020type\\u202E\\u2066".equals(display.invoke(null, "odd type\u202E\u2066")),
                "type characters escaped for display");
        check("x\\uD83D\\uDE00".equals(display.invoke(null, "x" + emoji)), "type pair escaped per unit");
        String longShown = (String) display.invoke(null, "\u05d0".repeat(2000));
        check(longShown.length() == 256 && longShown.endsWith("\u2026")
                && longShown.startsWith("\\u05D0"), "long escaped type is cut to 256");
        check(((String) display.invoke(null, "a".repeat(256))).equals("a".repeat(256)), "256-char type kept whole");
        check("L \u2066(t\\u2069\\u202E)\u2069".equals(row.invoke(null, "L", "t\u2069\u202E")),
                "a type cannot close the row's isolate");
        System.out.println("AccountTypeLabelHost all passed: " + checks + " checks");
    }
}
