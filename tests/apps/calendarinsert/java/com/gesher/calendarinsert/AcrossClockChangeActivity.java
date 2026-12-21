/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.calendarinsert;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.provider.CalendarContract;
import android.provider.CalendarContract.Events;

import java.time.Instant;
import java.time.ZoneId;
import java.time.ZonedDateTime;
import java.time.zone.ZoneOffsetTransition;

/**
 * A weekly event that crosses the device's next clock change: it starts two weeks before
 * the day the clocks next change in the device's time zone, at 10:00 on the device's clock
 * (well after a night-time change), and repeats six times on that weekday, so that two
 * repetitions come before the change and four on or after it. AOSP Calendar keeps every
 * repetition at 10:00 local time; in UTC the later four move by the change. A zone without
 * clock changes ahead has nothing to show: the probe says so and starts nothing.
 */
public class AcrossClockChangeActivity extends Activity {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        ZoneId zone = ZoneId.systemDefault();
        ZoneOffsetTransition change = zone.getRules().nextTransition(Instant.now());
        if (change == null) {
            Probe.report("across-clock-change: " + zone + " has no clock change ahead; nothing started");
            finish();
            return;
        }
        ZonedDateTime begin = change.getDateTimeAfter().toLocalDate().minusWeeks(2).atTime(10, 0).atZone(zone);
        String weekday = begin.getDayOfWeek().name().substring(0, 2); // FRIDAY: FR
        Intent intent = new Intent(Intent.ACTION_INSERT).setType("vnd.android.cursor.item/event")
                .putExtra(CalendarContract.EXTRA_EVENT_BEGIN_TIME, begin.toInstant().toEpochMilli())
                .putExtra(CalendarContract.EXTRA_EVENT_END_TIME, begin.plusHours(1).toInstant().toEpochMilli())
                .putExtra(Events.TITLE, "Gesher probe: weekly at 10:00 across the clock change")
                .putExtra(Events.RRULE, "FREQ=WEEKLY;COUNT=6;BYDAY=" + weekday);
        Probe.report("across-clock-change: " + zone + " changes from " + change.getOffsetBefore() + " to "
                + change.getOffsetAfter() + " at " + change.getDateTimeBefore() + "; first " + begin + ", BYDAY="
                + weekday);
        Probe.start(this, "across-clock-change", intent);
    }
}
