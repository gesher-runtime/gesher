/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.content.Intent;
import android.provider.CalendarContract;
import android.provider.CalendarContract.Events;

import java.nio.charset.StandardCharsets;
import java.time.DayOfWeek;
import java.time.Instant;
import java.time.LocalDate;
import java.time.LocalDateTime;
import java.time.LocalTime;
import java.time.Month;
import java.time.OffsetDateTime;
import java.time.ZoneId;
import java.time.ZoneOffset;
import java.time.ZonedDateTime;
import java.time.format.DateTimeFormatter;
import java.time.temporal.ChronoUnit;
import java.time.zone.ZoneOffsetTransition;
import java.time.zone.ZoneOffsetTransitionRule;
import java.time.zone.ZoneRules;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;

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
 * <p>A timed event that repeats is written in the user's time zone (DTSTART;TZID= with a
 * VTIMEZONE built from java.time's rules for that zone over the event's span), because
 * AOSP expands the app's RRULE in the event's zone, which on the intent path is the
 * user's (CalendarEventModel): a weekly BYDAY=MO rule must keep falling on the user's
 * Monday. Other timed events, and repeating ones whose zone is at UTC throughout their
 * span, are written in UTC.
 *
 * <p>Nothing is added that the app did not ask for: there is no ORGANIZER, no METHOD
 * (the user saves or discards the event in their calendar app) and no alarm. The app's
 * attendees are kept as ATTENDEE lines although RFC 5545 section 3.8.4.3 asks for an
 * ORGANIZER beside them: the organizer would be the user, whose address Gesher does not
 * know, and leaving the attendees out would lose the invitees AOSP Calendar shows.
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
    private static final DateTimeFormatter LOCAL_DATE_TIME = DateTimeFormatter.ofPattern("uuuuMMdd'T'HHmmss");

    /**
     * The times an event file can hold: RFC 5545 dates have four-digit years, 0001-9999.
     * A day is kept free at either end, so that the local time in any zone (at most 18
     * hours off UTC) and an all-day event's exclusive end are in those years too.
     *
     * <p>From an intent, FIRST_MILLIS is never reached: a begin at or before 1970 (0) is
     * replaced by Calendar's default, and an end before the begin by begin + 1 hour, so both
     * are after 1970. The bound keeps {@link #read} whole for any other caller.
     */
    static final long FIRST_MILLIS = Instant.parse("0001-01-02T00:00:00Z").toEpochMilli();
    static final long LAST_MILLIS = Instant.parse("9999-12-31T00:00:00Z").toEpochMilli() - 1;

    /**
     * The event as the request describes it, after Calendar's defaults.
     *
     * @param zone the user's time zone, the event's zone in AOSP Calendar's intent path,
     *     in which a repeating timed event is written
     */
    record Event(long beginMillis, long endMillis, boolean allDay, String title,
            String description, String location, String rrule, Integer availability,
            Integer accessLevel, List<String> attendees, ZoneId zone) {}

    /**
     * The iCalendar object of {@code intent}'s event, or null when the request cannot be
     * written as one (a time outside the years 0001-9999); nothing is opened then.
     *
     * @param now the current time: DTSTAMP, and the base of Calendar's default begin time
     * @param zone the user's time zone, in which Calendar picks that default begin time
     *     and expands a repeating event
     * @param uid a new globally unique identifier for the event
     */
    static String fromIntent(Intent intent, Instant now, ZoneId zone, String uid) {
        Event event = read(intent, now, zone);
        return event != null ? write(event, uid, now) : null;
    }

    // --- Reading the request, as AOSP Calendar reads it -------------------------------------

    /** The event, or null when its begin or end is outside FIRST_MILLIS..LAST_MILLIS. */
    static Event read(Intent intent, Instant now, ZoneId zone) {
        long begin = longExtra(intent, CalendarContract.EXTRA_EVENT_BEGIN_TIME, -1);
        long end = longExtra(intent, CalendarContract.EXTRA_EVENT_END_TIME, -1);
        // EditEventFragment: "if (mBegin <= 0)" and "if (mEnd < mBegin)" use the defaults.
        if (begin <= 0) begin = defaultBegin(now, zone);
        // Checked before Calendar's default end, which would overflow past Long.MAX_VALUE.
        if (!representable(begin)) {
            SystemServer.log("calendar event refused: the begin time is outside the years 0001-9999");
            return null;
        }
        if (end < begin) end = begin + HOUR_MILLIS;
        if (!representable(end)) {
            SystemServer.log("calendar event refused: the end time is outside the years 0001-9999");
            return null;
        }
        return new Event(begin, end,
                booleanExtra(intent, CalendarContract.EXTRA_EVENT_ALL_DAY),
                stringExtra(intent, Events.TITLE),
                stringExtra(intent, Events.DESCRIPTION),
                stringExtra(intent, Events.EVENT_LOCATION),
                stringExtra(intent, Events.RRULE),
                intExtra(intent, Events.AVAILABILITY),
                intExtra(intent, Events.ACCESS_LEVEL),
                attendees(stringExtra(intent, Intent.EXTRA_EMAIL)),
                zone);
    }

    private static boolean representable(long millis) {
        return millis >= FIRST_MILLIS && millis <= LAST_MILLIS;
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
        String rrule = recurrenceRule(event);
        // A repeating timed event in the user's zone, unless that is UTC throughout its span.
        ZoneTimes local = null;
        if (rrule != null && !event.allDay()) {
            Instant through = lastTime(event, rrule);
            if (!isUtc(event.zone().getRules(), Instant.ofEpochMilli(event.beginMillis()), through)) {
                local = zoneTimes(event, through, lastTime(event, rrule, YEARLY_HORIZON_YEARS));
                if (local == null) rrule = null; // logged
            }
        }

        List<String> lines = new ArrayList<>();
        lines.add("BEGIN:VCALENDAR");
        lines.add("VERSION:2.0");
        lines.add("PRODID:-//Gesher//Android calendar insert//EN");
        if (local != null) lines.addAll(local.timeZone());
        lines.add("BEGIN:VEVENT");
        lines.add("UID:" + text(uid));
        lines.add("DTSTAMP:" + UTC_DATE_TIME.format(stamp));
        if (local != null) {
            lines.add("DTSTART;TZID=" + local.tzid() + ":" + local.begin());
            lines.add(local.end() != null ? "DTEND;TZID=" + local.tzid() + ":" + local.end()
                    : "DURATION:" + local.duration());
        } else {
            addTimes(lines, event);
        }
        if (rrule != null) lines.add("RRULE:" + rrule);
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

    /** The app's rule when it is an RFC 5545 rule for this start; otherwise logged and null. */
    private static String recurrenceRule(Event event) {
        String rrule = event.rrule();
        if (rrule == null) return null;
        String problem = RecurrenceRuleSyntax.problem(rrule, event.allDay());
        if (problem == null) return rrule;
        SystemServer.log("calendar event: RRULE left out, not an RFC 5545 rule for "
                + (event.allDay() ? "an all-day" : "a timed") + " event: " + problem);
        return null;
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

    // --- A repeating timed event in the user's time zone ------------------------------------

    /**
     * How many years after its start a repeating event's time zone is written when its rule
     * does not end sooner (no UNTIL or COUNT, or a COUNT that does not bound it): the
     * zone's transitions that java.time lists one by one are written through then, which
     * bounds the VTIMEZONE (the event file holds at most 32768 characters,
     * calendar_event_win.h). Yearly transitions written as an RRULE go on after it.
     */
    static final int HORIZON_YEARS = 20;

    /**
     * How many years after its start the yearly transitions that have no RRULE form (such as
     * Israel's spring change) are written, one observance a year, when the event's rule does
     * not end sooner and the transitions java.time lists all end by its start; otherwise they
     * follow the listed ones through HORIZON_YEARS. Santiago, whose two yearly changes both
     * have none, then has the largest such VTIMEZONE (about 5,700 characters), below the
     * largest over HORIZON_YEARS (Hebron's, about 6,650 for a series from 2026 through 2100),
     * so an app's long text still fits in the event file. After them the last observance goes
     * on, so a calendar app may show such a zone's later repetitions an hour off.
     */
    static final int YEARLY_HORIZON_YEARS = 30;

    /**
     * DTSTART in local time of the zone {@code tzid}, which {@code timeZone} defines, and
     * DTEND in local time or, when that has none, the event's DURATION.
     */
    private record ZoneTimes(String tzid, String begin, String end, String duration, List<String> timeZone) {}

    /**
     * The last instant whose UTC offset matters to a repeating event: the end of its last
     * repetition, but at most HORIZON_YEARS after its start (and in the year 9999).
     *
     * <p>RFC 5545's repetitions start at DTSTART and none starts after UNTIL. With COUNT,
     * a rule with no BYxxx part, or WEEKLY with BYDAY (weekdays, each in every week), has a
     * repetition in at least one of every eight periods: MONTHLY on the 31st skips at most
     * five months, YEARLY on 29 February at most seven years, and a repetition at a local
     * time the clocks skip is left out (section 3.3.10), so COUNT x INTERVAL x 8 periods
     * bound the last one. Other COUNT rules are bounded by the horizon only.
     */
    static Instant lastTime(Event event, String rrule) {
        return lastTime(event, rrule, HORIZON_YEARS);
    }

    /** {@link #lastTime(Event, String)} at most {@code years} after the event's start. */
    static Instant lastTime(Event event, String rrule, int years) {
        Instant begin = Instant.ofEpochMilli(event.beginMillis());
        OffsetDateTime start = begin.atOffset(ZoneOffset.UTC);
        Instant horizon = start.plusYears(years).toInstant();
        Instant lastMillis = Instant.ofEpochMilli(LAST_MILLIS);
        if (horizon.isAfter(lastMillis)) horizon = lastMillis;
        Map<String, String> parts = RecurrenceRuleSyntax.partsOf(rrule);
        Instant lastStart = null;
        String until = parts.get("UNTIL");
        if (until != null) {
            // A UTC date-time (RecurrenceRuleSyntax); a leap second, 60, is the 59th.
            lastStart = LocalDateTime.of(LocalDate.parse(until.substring(0, 8), DATE),
                    LocalTime.of(Integer.parseInt(until.substring(9, 11)), Integer.parseInt(until.substring(11, 13)),
                            Math.min(59, Integer.parseInt(until.substring(13, 15))))).toInstant(ZoneOffset.UTC);
        } else if (parts.containsKey("COUNT") && countBounds(parts)) {
            ChronoUnit unit = switch (parts.get("FREQ")) {
                case "SECONDLY" -> ChronoUnit.SECONDS;
                case "MINUTELY" -> ChronoUnit.MINUTES;
                case "HOURLY" -> ChronoUnit.HOURS;
                case "DAILY" -> ChronoUnit.DAYS;
                case "WEEKLY" -> ChronoUnit.WEEKS;
                case "MONTHLY" -> ChronoUnit.MONTHS;
                default -> ChronoUnit.YEARS;
            };
            long interval = parts.containsKey("INTERVAL") ? Long.parseLong(parts.get("INTERVAL")) : 1;
            try {
                long periods = Math.multiplyExact(Math.multiplyExact(Long.parseLong(parts.get("COUNT")), interval), 8);
                lastStart = start.plus(periods, unit).toInstant();
            } catch (ArithmeticException | java.time.DateTimeException beyondAnyDate) {
                lastStart = null; // the horizon
            }
        }
        if (lastStart == null || lastStart.isAfter(horizon)) return horizon;
        if (lastStart.isBefore(begin)) lastStart = begin; // DTSTART is always the first repetition
        Instant last = lastStart.plusMillis(event.endMillis() - event.beginMillis());
        return last.isAfter(horizon) ? horizon : last;
    }

    /** Whether COUNT bounds the rule's span, as {@link #lastTime} says. */
    private static boolean countBounds(Map<String, String> parts) {
        for (String name : parts.keySet()) {
            switch (name) {
                case "FREQ", "COUNT", "INTERVAL", "WKST" -> { }
                case "BYDAY" -> {
                    if (!parts.get("FREQ").equals("WEEKLY")) return false; // WEEKLY's BYDAY has no ordinals
                }
                default -> {
                    return false;
                }
            }
        }
        return true;
    }

    /** Whether the offset is UTC from {@code begin} through {@code through}: the rule repeats as in UTC. */
    private static boolean isUtc(ZoneRules rules, Instant begin, Instant through) {
        return rules.getOffset(begin).getTotalSeconds() == 0 && fixedThrough(rules, begin, through);
    }

    /** Whether the zone's offset at {@code begin} stays until after {@code through}. */
    private static boolean fixedThrough(ZoneRules rules, Instant begin, Instant through) {
        ZoneOffsetTransition next = rules.nextTransition(begin);
        return next == null || next.getInstant().isAfter(through);
    }

    /**
     * The event's times in local time of its zone and that zone's VTIMEZONE through
     * {@code through} ({@code yearlyThrough} for yearly transitions with no RRULE form);
     * null, with a log line, when the event cannot be written so. Its rule is then left
     * out: the one event the app gave, in UTC, rather than repetitions on another day or
     * hour.
     */
    private static ZoneTimes zoneTimes(Event event, Instant through, Instant yearlyThrough) {
        ZoneId zone = event.zone();
        try {
            ZoneRules rules = zone.getRules();
            Instant begin = Instant.ofEpochMilli(event.beginMillis());
            Instant end = Instant.ofEpochMilli(event.endMillis());
            String tzid = parameter(zone.getId());
            String start = wallTime(begin, zone);
            // An end in the second pass of a repeated hour has no local form, but the
            // event's length does: RFC 5545 section 3.8.2.5 DURATION, exact, as AOSP keeps a
            // repeating event's length (Events.DURATION).
            boolean secondPass = inSecondPass(end, zone);
            return new ZoneTimes(tzid, start, secondPass ? null : wallTime(end, zone),
                    secondPass ? duration(begin, end) : null,
                    timeZone(zone.getId(), rules, begin, through, yearlyThrough));
        } catch (NoLocalForm reason) {
            SystemServer.log("calendar event: RRULE left out, the event has no RFC 5545 form in its time zone: "
                    + reason.getMessage());
            return null;
        }
    }

    /** Why a time or a zone has no RFC 5545 local-time form. */
    private static final class NoLocalForm extends Exception {
        private static final long serialVersionUID = 1L;
        NoLocalForm(String reason) { super(reason, null, false, false); }
    }

    /**
     * The local time of {@code instant}. A local time that a calendar app reads back as
     * another instant has none: RFC 5545 section 3.3.5 takes a time that occurs twice (when
     * clocks go back) as its first occurrence, so an instant in the second one cannot be
     * written.
     */
    private static String wallTime(Instant instant, ZoneId zone) throws NoLocalForm {
        if (inSecondPass(instant, zone)) throw new NoLocalForm("a time in the hour repeated when the clocks go back");
        return localDateTime(instant.atZone(zone).toLocalDateTime());
    }

    private static boolean inSecondPass(Instant instant, ZoneId zone) {
        return !instant.atZone(zone).withEarlierOffsetAtOverlap().toInstant().equals(instant);
    }

    /** RFC 5545 dur-value of whole seconds, in hours, minutes and seconds (exact, unlike days). */
    private static String duration(Instant begin, Instant end) {
        long seconds = end.getEpochSecond() - begin.getEpochSecond();
        long hours = seconds / 3600;
        long minutes = seconds / 60 % 60;
        long rest = seconds % 60;
        StringBuilder out = new StringBuilder("PT");
        // dur-hour = 1*DIGIT "H" [dur-minute], dur-minute = 1*DIGIT "M" [dur-second].
        if (hours > 0) out.append(hours).append('H');
        if (minutes > 0 || hours > 0 && rest > 0) out.append(minutes).append('M');
        if (rest > 0 || seconds == 0) out.append(rest).append('S');
        return out.toString();
    }

    private static String localDateTime(LocalDateTime time) throws NoLocalForm {
        if (time.getYear() < 1 || time.getYear() > 9999) throw new NoLocalForm("a time outside the years 0001-9999");
        return LOCAL_DATE_TIME.format(time);
    }

    /** RFC 5545 param-value: quoted when it has a character paramtext does not allow. */
    private static String parameter(String value) {
        return value.matches("[^\\x00-\\x1f\\x7f\";:,]*") ? value : "\"" + value + "\"";
    }

    /**
     * RFC 5545 section 3.6.5 VTIMEZONE of {@code rules} for the event's span, from
     * {@code begin} through {@code through}.
     *
     * <p>A zone whose offset does not change in the span has that offset alone (since 1601,
     * as Windows writes it; Calendar's begin is after 1970), without the zone's earlier
     * offsets, such as a local mean time with seconds. It is a STANDARD observance even in
     * summer time: Microsoft's iCalendar profile ([MS-OXCICAL] section 2.1.3.1.1.19)
     * requires a STANDARD one in every VTIMEZONE. Otherwise: the observance in effect at
     * {@code begin}; each later transition java.time lists, through {@code through};
     * then its yearly rules, through {@code yearlyThrough} when the listed transitions end
     * by {@code through}, otherwise through {@code through}. A yearly rule that has an RRULE
     * form ({@link #yearlyForm}) is one observance with that RRULE, from its last onset at
     * or before {@code begin} when that is after the listed transitions, or from its first
     * onset after them; one that has none is an observance for each onset.
     */
    private static List<String> timeZone(String id, ZoneRules rules, Instant begin, Instant through,
            Instant yearlyThrough) throws NoLocalForm {
        List<String> lines = new ArrayList<>();
        lines.add("BEGIN:VTIMEZONE");
        lines.add("TZID:" + text(id));
        // The transition at or before begin: previousTransition finds those before an instant.
        ZoneOffsetTransition current = rules.previousTransition(begin.plusNanos(1));
        if (current == null || fixedThrough(rules, begin, through)) {
            ZoneOffset offset = rules.getOffset(begin);
            observance(lines, true, LocalDateTime.of(1601, 1, 1, 0, 0), offset, offset, null);
            if (fixedThrough(rules, begin, through)) {
                lines.add("END:VTIMEZONE");
                return lines;
            }
        }
        List<ZoneOffsetTransition> history = rules.getTransitions();
        Instant lastHistory = history.isEmpty() ? null : history.get(history.size() - 1).getInstant();
        Map<ZoneOffsetTransitionRule, String> forms = new LinkedHashMap<>();
        for (ZoneOffsetTransitionRule rule : rules.getTransitionRules()) forms.put(rule, yearlyForm(rule));
        if (current != null) {
            boolean listed = forms.isEmpty() || lastHistory != null && !current.getInstant().isAfter(lastHistory);
            // A yearly rule's onset that has an RRULE form is written with that rule below.
            if (listed || forms.get(ruleOf(current, forms.keySet())) == null) onset(lines, rules, current);
        }
        for (ZoneOffsetTransition transition : history) {
            if (transition.getInstant().isAfter(begin) && !transition.getInstant().isAfter(through)) {
                onset(lines, rules, transition);
            }
        }
        // The yearly rules follow the listed transitions: through yearlyThrough only when
        // those all end by begin, so the longer span never adds to listed ones. The onsets of
        // the rules without an RRULE form, in order.
        Instant after = lastHistory != null && lastHistory.isAfter(begin) ? lastHistory : begin;
        Instant last = lastHistory == null || !lastHistory.isAfter(begin) ? yearlyThrough : through;
        TreeMap<Instant, ZoneOffsetTransition> yearByYear = new TreeMap<>();
        for (Map.Entry<ZoneOffsetTransitionRule, String> rule : forms.entrySet()) {
            if (rule.getValue() != null) continue;
            for (int year = yearOf(after) - 1; year <= yearOf(last) + 1; year++) {
                ZoneOffsetTransition onset = rule.getKey().createTransition(year);
                if (onset.getInstant().isAfter(after) && !onset.getInstant().isAfter(last)) {
                    yearByYear.put(onset.getInstant(), onset);
                }
            }
        }
        for (ZoneOffsetTransition onset : yearByYear.values()) onset(lines, rules, onset);
        for (Map.Entry<ZoneOffsetTransitionRule, String> rule : forms.entrySet()) {
            if (rule.getValue() != null) yearlyOnsets(lines, rule.getKey(), rule.getValue(), lastHistory, begin, last);
        }
        // [MS-OXCICAL] wants a STANDARD observance; a span whose only changes go from one
        // summer time to another (such as Ojinaga's in 2022) has none, so its first observance
        // is written as the STANDARD one.
        int first = lines.indexOf("BEGIN:DAYLIGHT");
        if (first >= 0 && !lines.contains("BEGIN:STANDARD")) {
            lines.set(first, "BEGIN:STANDARD");
            lines.set(lines.subList(first, lines.size()).indexOf("END:DAYLIGHT") + first, "END:STANDARD");
        }
        lines.add("END:VTIMEZONE");
        return lines;
    }

    /** The yearly rule whose onset {@code transition} is; null for none (it is then written alone). */
    private static ZoneOffsetTransitionRule ruleOf(ZoneOffsetTransition transition,
            Iterable<ZoneOffsetTransitionRule> rules) {
        int year = transition.getDateTimeBefore().getYear();
        for (ZoneOffsetTransitionRule rule : rules) {
            for (int y = year - 1; y <= year + 1; y++) {
                if (rule.createTransition(y).equals(transition)) return rule;
            }
        }
        return null;
    }

    private static void onset(List<String> lines, ZoneRules rules, ZoneOffsetTransition transition)
            throws NoLocalForm {
        observance(lines, !rules.isDaylightSavings(transition.getInstant()), transition.getDateTimeBefore(),
                transition.getOffsetBefore(), transition.getOffsetAfter(), null);
    }

    /**
     * A yearly rule with an RRULE form as one observance, from its first onset after the
     * last transition java.time lists, or from its last onset at or before {@code begin}
     * when that is later; none when that onset is after {@code through}.
     */
    private static void yearlyOnsets(List<String> lines, ZoneOffsetTransitionRule rule, String form,
            Instant lastHistory, Instant begin, Instant through) throws NoLocalForm {
        int year = Math.max(lastHistory == null ? Integer.MIN_VALUE : yearOf(lastHistory), yearOf(begin) - 1);
        while (lastHistory != null && !rule.createTransition(year).getInstant().isAfter(lastHistory)) year++;
        while (!rule.createTransition(year + 1).getInstant().isAfter(begin)) year++;
        ZoneOffsetTransition first = rule.createTransition(year);
        if (first.getInstant().isAfter(through)) return;
        boolean standard = rule.getOffsetAfter().equals(rule.getStandardOffset());
        observance(lines, standard, first.getDateTimeBefore(), rule.getOffsetBefore(), rule.getOffsetAfter(),
                "FREQ=YEARLY;" + form);
    }

    private static int yearOf(Instant instant) {
        return instant.atOffset(ZoneOffset.UTC).getYear();
    }

    /** The first year of the Gregorian calendar's 400-year cycle over which a rule's form is checked. */
    private static final int CYCLE_START = 2000;

    /**
     * The BYMONTH and BYMONTHDAY, or BYMONTH and BYDAY, parts that give a java.time yearly
     * rule's onsets in local time before the transition (an observance's DTSTART), or null
     * when no such pair does.
     *
     * <p>Microsoft's iCalendar profile ([MS-OXCICAL] section 2.1.3.1.1.19.2.2) takes a time
     * zone's RRULE as FREQ=YEARLY with BYMONTH and either BYDAY, one ordinal and one
     * weekday, or BYMONTHDAY, never both. Its time zone structures hold a day of the month
     * or the n-th weekday, 1-4 or the last, so only a positive BYMONTHDAY and a BYDAY
     * ordinal of 1-4 or -1 are written. A rule's day is "the day-of-month", "the first such
     * weekday on or after it" or "the last such weekday on or before it" (a negative
     * day-of-month, as ICU's provider gives on Android), at a time in UTC, standard or wall
     * time, so the local day can be a day off the rule's (as is a time of 24:00) and even in
     * another month. Its local onset is therefore compared, for each year of a 400-year
     * cycle (after which the Gregorian calendar's weekdays repeat), with "the n-th weekday"
     * (n = 1-4, from the first day 1, 8, 15 or 22), "the last weekday" (the last 7 days:
     * 25-31 of a 31-day month, 24-30 of a 30-day month, February's last week in both its
     * lengths) and a fixed day of the month. Israel's Friday on or after 23 March, Egypt's
     * Friday after October's last Thursday and Gaza's Saturday on or before 30 October match
     * none.
     */
    private static String yearlyForm(ZoneOffsetTransitionRule rule) {
        LocalDateTime first = rule.createTransition(CYCLE_START).getDateTimeBefore();
        Month month = first.getMonth();
        DayOfWeek weekday = first.getDayOfWeek();
        int day = first.getDayOfMonth();
        int nth = (day - 1) / 7 + 1;
        boolean sameDay = true;
        boolean sameNth = true;
        boolean sameLast = true;
        for (int year = CYCLE_START; year < CYCLE_START + 400; year++) {
            LocalDateTime onset = rule.createTransition(year).getDateTimeBefore();
            if (onset.getMonth() != month || !onset.toLocalTime().equals(first.toLocalTime())) return null;
            int d = onset.getDayOfMonth();
            sameDay &= d == day;
            boolean onWeekday = onset.getDayOfWeek() == weekday;
            sameNth &= onWeekday && (d - 1) / 7 + 1 == nth;
            sameLast &= onWeekday && d > onset.toLocalDate().lengthOfMonth() - 7;
        }
        String byMonth = "BYMONTH=" + month.getValue() + ";";
        String byDay = weekday.name().substring(0, 2); // MONDAY: MO
        if (sameDay) return byMonth + "BYMONTHDAY=" + day;
        if (sameNth && nth <= 4) return byMonth + "BYDAY=" + nth + byDay;
        if (sameLast) return byMonth + "BYDAY=-1" + byDay;
        return null;
    }

    private static void observance(List<String> lines, boolean standard, LocalDateTime start, ZoneOffset from,
            ZoneOffset to, String rrule) throws NoLocalForm {
        String kind = standard ? "STANDARD" : "DAYLIGHT";
        lines.add("BEGIN:" + kind);
        lines.add("DTSTART:" + localDateTime(start));
        lines.add("TZOFFSETFROM:" + offset(from));
        lines.add("TZOFFSETTO:" + offset(to));
        if (rrule != null) lines.add("RRULE:" + rrule);
        lines.add("END:" + kind);
    }

    /** RFC 5545 UTC-OFFSET: +hhmm, or +hhmmss when the offset has seconds; never -0000. */
    private static String offset(ZoneOffset offset) {
        int total = offset.getTotalSeconds();
        int magnitude = Math.abs(total);
        String value = String.format(Locale.ROOT, "%s%02d%02d", total < 0 ? "-" : "+", magnitude / 3600,
                magnitude / 60 % 60);
        return magnitude % 60 == 0 ? value : value + String.format(Locale.ROOT, "%02d", magnitude % 60);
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
