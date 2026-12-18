/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.content.Intent;
import android.provider.CalendarContract;
import android.provider.CalendarContract.Events;

import java.nio.charset.StandardCharsets;
import java.time.Instant;
import java.time.LocalDate;
import java.time.ZoneId;
import java.time.ZoneOffset;
import java.time.ZonedDateTime;
import java.time.format.DateTimeFormatter;
import java.time.temporal.ChronoUnit;
import java.util.ArrayList;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;

/**
 * An "Add to calendar" request (ACTION_INSERT or ACTION_EDIT of a new event, as AOSP
 * Calendar's EditEventActivity filters them) written as an RFC 5545 iCalendar object for
 * the Windows calendar app.
 *
 * <p>The extras are read the way AOSP Calendar reads them
 * (EditEventActivity.getEventInfoFromIntent and CalendarEventModel(Context, Intent)):
 * each through its typed getter, so a value of another type is ignored, and
 * {@code Intent.EXTRA_EMAIL} is a single String of addresses separated by spaces,
 * commas or semicolons. Calendar's defaults apply when the times are missing
 * (EditEventFragment, EditEventHelper.constructDefaultStartTime/EndTime).
 *
 * <p>Nothing is added that the app did not ask for: there is no ORGANIZER, no METHOD
 * (the user saves or discards the event in their calendar app) and no alarm.
 */
final class CalendarEventIcs {
    private CalendarEventIcs() {}

    /** RFC 5545 section 3.1: content lines are at most 75 octets before the line break. */
    private static final int MAX_LINE_OCTETS = 75;
    private static final String CRLF = "\r\n";
    private static final long HOUR_MILLIS = 60L * 60 * 1000;
    private static final DateTimeFormatter UTC_DATE_TIME =
            DateTimeFormatter.ofPattern("uuuuMMdd'T'HHmmss'Z'").withZone(ZoneOffset.UTC);
    private static final DateTimeFormatter DATE = DateTimeFormatter.ofPattern("uuuuMMdd");

    /** The event as the request describes it, after Calendar's defaults. */
    record Event(long beginMillis, long endMillis, boolean allDay, String title,
            String description, String location, String rrule, Integer availability,
            Integer accessLevel, List<String> attendees) {}

    /**
     * The iCalendar object of {@code intent}'s event.
     *
     * @param now the current time: DTSTAMP, and the base of Calendar's default begin time
     * @param zone the user's time zone, in which Calendar picks that default begin time
     * @param uid a new globally unique identifier for the event
     */
    static String fromIntent(Intent intent, Instant now, ZoneId zone, String uid) {
        return write(read(intent, now, zone), uid, now);
    }

    // --- Reading the request, as AOSP Calendar reads it -------------------------------------

    static Event read(Intent intent, Instant now, ZoneId zone) {
        long begin = longExtra(intent, CalendarContract.EXTRA_EVENT_BEGIN_TIME, -1);
        long end = longExtra(intent, CalendarContract.EXTRA_EVENT_END_TIME, -1);
        // EditEventFragment: "if (mBegin <= 0)" and "if (mEnd < mBegin)" use the defaults.
        if (begin <= 0) begin = defaultBegin(now, zone);
        if (end < begin) end = begin + HOUR_MILLIS;
        return new Event(begin, end,
                booleanExtra(intent, CalendarContract.EXTRA_EVENT_ALL_DAY),
                stringExtra(intent, Events.TITLE),
                stringExtra(intent, Events.DESCRIPTION),
                stringExtra(intent, Events.EVENT_LOCATION),
                stringExtra(intent, Events.RRULE),
                intExtra(intent, Events.AVAILABILITY),
                intExtra(intent, Events.ACCESS_LEVEL),
                attendees(stringExtra(intent, Intent.EXTRA_EMAIL)));
    }

    /**
     * EditEventHelper.constructDefaultStartTime: the next half hour of the user's clock,
     * "hh:30" of the current hour if that is still ahead, else the next full hour.
     */
    static long defaultBegin(Instant now, ZoneId zone) {
        ZonedDateTime halfPast = now.atZone(zone).withMinute(30).truncatedTo(ChronoUnit.MINUTES);
        long halfPastMillis = halfPast.toInstant().toEpochMilli();
        return now.toEpochMilli() < halfPastMillis ? halfPastMillis : halfPastMillis + HOUR_MILLIS / 2;
    }

    /** CalendarEventModel: split on " ", "," and ";", keeping what contains "@", once each. */
    private static List<String> attendees(String emails) {
        Set<String> addresses = new LinkedHashSet<>();
        if (emails != null) {
            for (String address : emails.split("[ ,;]")) {
                if (address.contains("@")) addresses.add(address.trim());
            }
        }
        return new ArrayList<>(addresses);
    }

    /** The value only when it has the type Calendar's getter reads; Bundle's getters cast. */
    @SuppressWarnings("deprecation") // Bundle.get: the untyped value, without a logged cast warning
    private static <T> T extra(Intent intent, String name, Class<T> type) {
        android.os.Bundle extras = intent.getExtras();
        Object value = extras != null ? extras.get(name) : null;
        return type.isInstance(value) ? type.cast(value) : null;
    }

    private static long longExtra(Intent intent, String name, long missing) {
        Long value = extra(intent, name, Long.class);
        return value != null ? value : missing;
    }

    private static boolean booleanExtra(Intent intent, String name) {
        return Boolean.TRUE.equals(extra(intent, name, Boolean.class));
    }

    private static String stringExtra(Intent intent, String name) {
        return extra(intent, name, String.class);
    }

    private static Integer intExtra(Intent intent, String name) {
        return extra(intent, name, Integer.class);
    }

    // --- Writing RFC 5545 -------------------------------------------------------------------

    static String write(Event event, String uid, Instant stamp) {
        List<String> lines = new ArrayList<>();
        lines.add("BEGIN:VCALENDAR");
        lines.add("VERSION:2.0");
        lines.add("PRODID:-//Gesher//Android calendar insert//EN");
        lines.add("BEGIN:VEVENT");
        lines.add("UID:" + text(uid));
        lines.add("DTSTAMP:" + UTC_DATE_TIME.format(stamp));
        addTimes(lines, event);
        String rrule = event.rrule();
        if (rrule != null && RecurrenceRuleSyntax.isValid(rrule, event.allDay())) {
            lines.add("RRULE:" + rrule);
        }
        addText(lines, "SUMMARY", event.title());
        addText(lines, "LOCATION", event.location());
        addText(lines, "DESCRIPTION", event.description());
        for (String address : event.attendees()) {
            lines.add("ATTENDEE:mailto:" + WindowsUriHandlers.encode(address, "@+!$&'*=^_`{|}~"));
        }
        String transparency = transparency(event.availability());
        if (transparency != null) lines.add("TRANSP:" + transparency);
        String classification = classification(event.accessLevel());
        if (classification != null) lines.add("CLASS:" + classification);
        lines.add("END:VEVENT");
        lines.add("END:VCALENDAR");

        StringBuilder out = new StringBuilder();
        for (String line : lines) out.append(fold(line)).append(CRLF);
        return out.toString();
    }

    /**
     * Timed events in UTC. All-day events as dates (VALUE=DATE) of their UTC day, as
     * CalendarContract stores them (midnight UTC), with the exclusive end RFC 5545 defines:
     * an end at midnight is already exclusive, any other end includes its own day, and an
     * all-day event lasts at least one day.
     */
    private static void addTimes(List<String> lines, Event event) {
        if (!event.allDay()) {
            lines.add("DTSTART:" + UTC_DATE_TIME.format(Instant.ofEpochMilli(event.beginMillis())));
            lines.add("DTEND:" + UTC_DATE_TIME.format(Instant.ofEpochMilli(event.endMillis())));
            return;
        }
        LocalDate first = utcDate(event.beginMillis());
        Instant end = Instant.ofEpochMilli(event.endMillis());
        LocalDate endDate = utcDate(event.endMillis());
        LocalDate exclusiveEnd = end.equals(endDate.atStartOfDay(ZoneOffset.UTC).toInstant())
                ? endDate : endDate.plusDays(1);
        if (!exclusiveEnd.isAfter(first)) exclusiveEnd = first.plusDays(1);
        lines.add("DTSTART;VALUE=DATE:" + DATE.format(first));
        lines.add("DTEND;VALUE=DATE:" + DATE.format(exclusiveEnd));
    }

    private static LocalDate utcDate(long millis) {
        return Instant.ofEpochMilli(millis).atZone(ZoneOffset.UTC).toLocalDate();
    }

    /** Busy and tentative time conflict with other events (CalendarContract); free time does not. */
    private static String transparency(Integer availability) {
        if (availability == null) return null;
        return switch (availability) {
            case Events.AVAILABILITY_BUSY, Events.AVAILABILITY_TENTATIVE -> "OPAQUE";
            case Events.AVAILABILITY_FREE -> "TRANSPARENT";
            default -> null;
        };
    }

    /** ACCESS_DEFAULT is the calendar's own default: no CLASS is stated for it. */
    private static String classification(Integer accessLevel) {
        if (accessLevel == null) return null;
        return switch (accessLevel) {
            case Events.ACCESS_CONFIDENTIAL -> "CONFIDENTIAL";
            case Events.ACCESS_PRIVATE -> "PRIVATE";
            case Events.ACCESS_PUBLIC -> "PUBLIC";
            default -> null;
        };
    }

    private static void addText(List<String> lines, String property, String value) {
        if (value != null && !value.isEmpty()) lines.add(property + ":" + text(value));
    }

    /**
     * RFC 5545 section 3.3.11 TEXT: backslash, semicolon, comma and line breaks escaped.
     * Other control characters are not allowed in TEXT and are left out, as are unpaired
     * UTF-16 surrogates, which are no character and have no UTF-8 form.
     */
    static String text(String value) {
        StringBuilder out = new StringBuilder(value.length());
        String lines = value.replace("\r\n", "\n").replace('\r', '\n');
        lines.codePoints().forEach(c -> {
            switch (c) {
                case '\\' -> out.append("\\\\");
                case ';' -> out.append("\\;");
                case ',' -> out.append("\\,");
                case '\n' -> out.append("\\n");
                default -> {
                    if (isTextCharacter(c)) out.appendCodePoint(c);
                }
            }
        });
        return out.toString();
    }

    /** TSAFE-CHAR and the like: tab and anything but controls; whole code points only. */
    private static boolean isTextCharacter(int codePoint) {
        if (codePoint == '\t') return true;
        if (codePoint < 0x20 || codePoint == 0x7f) return false;
        // codePoints() yields a surrogate only when it is unpaired.
        return !(codePoint >= Character.MIN_SURROGATE && codePoint <= Character.MAX_SURROGATE);
    }

    /**
     * RFC 5545 section 3.1: a line longer than 75 octets continues after CRLF and one
     * space, and a UTF-8 sequence is never split. Characters are kept whole, surrogate
     * pairs included.
     */
    static String fold(String line) {
        StringBuilder out = new StringBuilder(line.length() + 8);
        int octets = 0;
        for (int i = 0; i < line.length(); ) {
            int codePoint = line.codePointAt(i);
            int length = Character.charCount(codePoint);
            int size = new String(Character.toChars(codePoint)).getBytes(StandardCharsets.UTF_8).length;
            if (octets + size > MAX_LINE_OCTETS) {
                out.append(CRLF).append(' ');
                octets = 1;
            }
            out.append(line, i, i + length);
            octets += size;
            i += length;
        }
        return out.toString();
    }
}
