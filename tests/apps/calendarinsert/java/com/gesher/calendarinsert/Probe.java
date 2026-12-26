/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.calendarinsert;

import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.provider.CalendarContract;
import android.provider.CalendarContract.Events;
import android.util.Log;

import java.time.ZoneId;
import java.time.ZonedDateTime;

/** Starts one insert request and reports what the app observes, on stdout and in the log. */
final class Probe {
    private Probe() {}

    static void report(String message) {
        System.out.println("calendarinsert: " + message);
        System.out.flush();
        Log.i("calendarinsert", message);
    }

    /** startActivity as an app's "Add to calendar" button calls it. */
    static void start(Activity activity, String name, Intent intent) {
        report(name + ": resolveActivity=" + intent.resolveActivity(activity.getPackageManager()));
        try {
            activity.startActivity(intent);
            report(name + ": started");
        } catch (ActivityNotFoundException none) {
            report(name + ": ActivityNotFoundException");
        }
        activity.finish();
    }

    /** Tomorrow 09:30-10:15 in Israel time, a weekly event four times, with two attendees. */
    static Intent withTimedEvent(Intent intent) {
        ZonedDateTime begin = ZonedDateTime.now(ZoneId.of("Asia/Jerusalem")).plusDays(1)
                .withHour(9).withMinute(30).withSecond(0).withNano(0);
        return intent
                .putExtra(CalendarContract.EXTRA_EVENT_BEGIN_TIME, begin.toInstant().toEpochMilli())
                .putExtra(CalendarContract.EXTRA_EVENT_END_TIME, begin.plusMinutes(45).toInstant().toEpochMilli())
                .putExtra(Events.TITLE, "Gesher probe: dentist, room 3")
                .putExtra(Events.DESCRIPTION, "First line\nSecond line; with a semicolon")
                .putExtra(Events.EVENT_LOCATION, "Herzl St 1, Haifa")
                .putExtra(Events.RRULE, "FREQ=WEEKLY;COUNT=4")
                .putExtra(Events.AVAILABILITY, Events.AVAILABILITY_BUSY)
                .putExtra(Intent.EXTRA_EMAIL, "dana@example.com,noa@example.org");
    }
}
