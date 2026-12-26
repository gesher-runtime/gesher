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

import java.time.ZoneId;
import java.time.ZonedDateTime;

/**
 * A weekly event on its own weekday (BYDAY), tomorrow at 00:30 on the device's clock, four
 * times. East of UTC (Israel), 00:30 is the previous day in UTC, so the rule must repeat in
 * the user's time zone, as AOSP Calendar expands it, to stay on that weekday.
 */
public class WeeklyByDayActivity extends Activity {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        ZonedDateTime begin = ZonedDateTime.now(ZoneId.systemDefault()).plusDays(1)
                .withHour(0).withMinute(30).withSecond(0).withNano(0);
        String weekday = begin.getDayOfWeek().name().substring(0, 2); // TUESDAY: TU
        Intent intent = new Intent(Intent.ACTION_INSERT).setType("vnd.android.cursor.item/event")
                .putExtra(CalendarContract.EXTRA_EVENT_BEGIN_TIME, begin.toInstant().toEpochMilli())
                .putExtra(CalendarContract.EXTRA_EVENT_END_TIME, begin.plusMinutes(30).toInstant().toEpochMilli())
                .putExtra(Events.TITLE, "Gesher probe: weekly at 00:30")
                .putExtra(Events.RRULE, "FREQ=WEEKLY;COUNT=4;BYDAY=" + weekday);
        Probe.report("weekly-by-day: " + begin + ", BYDAY=" + weekday);
        Probe.start(this, "weekly-by-day", intent);
    }
}
