/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import java.time.LocalDate;
import java.time.format.DateTimeFormatter;
import java.time.format.DateTimeParseException;
import java.time.format.ResolverStyle;
import java.util.HashMap;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.regex.Pattern;

/**
 * Whether a recurrence rule is an RFC 5545 RECUR value (section 3.3.10) that may stand
 * in a VEVENT whose DTSTART is a UTC date-time, or a DATE for an all-day event.
 *
 * <p>An event file carries an app's rule only when it is one; a rule that is not is left
 * out, never repaired. The grammar is case-insensitive (RFC 5234 strings).
 */
final class RecurrenceRuleSyntax {
    private RecurrenceRuleSyntax() {}

    private static final Set<String> FREQUENCIES = Set.of(
            "SECONDLY", "MINUTELY", "HOURLY", "DAILY", "WEEKLY", "MONTHLY", "YEARLY");
    private static final String WEEKDAY = "(SU|MO|TU|WE|TH|FR|SA)";
    private static final Pattern WEEKDAY_NUM = Pattern.compile("([+-]?([1-9]|[1-4][0-9]|5[0-3]))?" + WEEKDAY);
    private static final Pattern WEEKDAY_ONLY = Pattern.compile(WEEKDAY);
    private static final Pattern POSITIVE = Pattern.compile("[0-9]+");
    private static final Pattern SIGNED = Pattern.compile("[+-]?[0-9]+");
    private static final Pattern UTC_DATE_TIME = Pattern.compile("[0-9]{8}T[0-9]{6}Z");
    private static final Pattern DATE = Pattern.compile("[0-9]{8}");
    private static final DateTimeFormatter BASIC_DATE =
            DateTimeFormatter.ofPattern("uuuuMMdd").withResolverStyle(ResolverStyle.STRICT);

    /**
     * @param rule the rule, without "RRULE:"
     * @param dateStart true when DTSTART is a DATE (an all-day event), false for a UTC
     *     date-time; UNTIL must have the same value type (RFC 5545 section 3.3.10)
     */
    static boolean isValid(String rule, boolean dateStart) {
        Map<String, String> parts = parts(rule.toUpperCase(Locale.ROOT));
        if (parts == null) return false;
        String frequency = parts.get("FREQ");
        if (frequency == null || !FREQUENCIES.contains(frequency)) return false;
        if (parts.containsKey("UNTIL") && parts.containsKey("COUNT")) return false;
        for (Map.Entry<String, String> part : parts.entrySet()) {
            if (!validPart(part.getKey(), part.getValue(), dateStart)) return false;
        }
        return frequencyAllows(frequency, parts);
    }

    /** NAME=VALUE parts, each name once; null when the rule is not a list of them. */
    private static Map<String, String> parts(String rule) {
        Map<String, String> parts = new HashMap<>();
        for (String part : rule.split(";", -1)) {
            int equals = part.indexOf('=');
            if (equals <= 0 || equals == part.length() - 1) return null;
            if (parts.put(part.substring(0, equals), part.substring(equals + 1)) != null) return null;
        }
        return parts;
    }

    private static boolean validPart(String name, String value, boolean dateStart) {
        return switch (name) {
            case "FREQ" -> true; // checked by the caller
            case "UNTIL" -> until(value, dateStart);
            case "COUNT", "INTERVAL" -> POSITIVE.matcher(value).matches() && inRange(value, 1, Integer.MAX_VALUE);
            case "BYSECOND" -> list(value, 0, 60, false);
            case "BYMINUTE" -> list(value, 0, 59, false);
            case "BYHOUR" -> list(value, 0, 23, false);
            case "BYMONTHDAY" -> list(value, 1, 31, true);
            case "BYYEARDAY", "BYSETPOS" -> list(value, 1, 366, true);
            case "BYWEEKNO" -> list(value, 1, 53, true);
            case "BYMONTH" -> list(value, 1, 12, false);
            case "BYDAY" -> days(value);
            case "WKST" -> WEEKDAY_ONLY.matcher(value).matches();
            default -> false; // not a rule part of RFC 5545 (x-name parts are not passed on)
        };
    }

    /**
     * The restrictions section 3.3.10 places on rule parts by frequency: a numbered BYDAY
     * only with MONTHLY or YEARLY, no BYMONTHDAY with WEEKLY, BYYEARDAY not with DAILY,
     * WEEKLY or MONTHLY, BYWEEKNO only with YEARLY, and BYSETPOS only with another BYxxx.
     */
    private static boolean frequencyAllows(String frequency, Map<String, String> parts) {
        String byDay = parts.get("BYDAY");
        if (byDay != null && !frequency.equals("MONTHLY") && !frequency.equals("YEARLY")) {
            for (String day : byDay.split(",")) {
                if (!WEEKDAY_ONLY.matcher(day).matches()) return false;
            }
        }
        if (parts.containsKey("BYMONTHDAY") && frequency.equals("WEEKLY")) return false;
        if (parts.containsKey("BYYEARDAY") && Set.of("DAILY", "WEEKLY", "MONTHLY").contains(frequency)) {
            return false;
        }
        if (parts.containsKey("BYWEEKNO") && !frequency.equals("YEARLY")) return false;
        if (parts.containsKey("BYSETPOS")) {
            return parts.keySet().stream().anyMatch(name -> name.startsWith("BY") && !name.equals("BYSETPOS"));
        }
        return true;
    }

    /** A real calendar date, and for a date-time a time of day (a leap second allowed). */
    private static boolean until(String value, boolean dateStart) {
        if (!(dateStart ? DATE : UTC_DATE_TIME).matcher(value).matches()) return false;
        try {
            LocalDate.parse(value.substring(0, 8), BASIC_DATE);
        } catch (DateTimeParseException notADate) {
            return false;
        }
        if (dateStart) return true;
        return inRange(value.substring(9, 11), 0, 23) && inRange(value.substring(11, 13), 0, 59)
                && inRange(value.substring(13, 15), 0, 60);
    }

    private static boolean days(String value) {
        for (String day : value.split(",", -1)) {
            if (!WEEKDAY_NUM.matcher(day).matches()) return false;
        }
        return true;
    }

    /** A comma-separated list of integers in [min, max], or their negatives when signed. */
    private static boolean list(String value, int min, int max, boolean signed) {
        for (String item : value.split(",", -1)) {
            if (!(signed ? SIGNED : POSITIVE).matcher(item).matches()) return false;
            String magnitude = item.startsWith("+") || item.startsWith("-") ? item.substring(1) : item;
            if (!inRange(magnitude, min, max)) return false;
        }
        return true;
    }

    private static boolean inRange(String digits, int min, int max) {
        if (digits.length() > 10) return false;
        long value = Long.parseLong(digits);
        return value >= min && value <= max;
    }
}
