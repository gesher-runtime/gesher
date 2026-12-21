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

import java.time.LocalDate;
import java.time.ZoneOffset;

/** A two-day all-day event with a long Hebrew title and description (folded lines). */
public class HebrewAllDayActivity extends Activity {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        LocalDate first = LocalDate.now(ZoneOffset.UTC).plusDays(7);
        long begin = first.atStartOfDay(ZoneOffset.UTC).toInstant().toEpochMilli();
        long end = first.plusDays(2).atStartOfDay(ZoneOffset.UTC).toInstant().toEpochMilli();
        Intent intent = new Intent(Intent.ACTION_INSERT).setType("vnd.android.cursor.item/event")
                .putExtra(CalendarContract.EXTRA_EVENT_ALL_DAY, true)
                .putExtra(CalendarContract.EXTRA_EVENT_BEGIN_TIME, begin)
                .putExtra(CalendarContract.EXTRA_EVENT_END_TIME, end)
                .putExtra(Events.TITLE, "כנס גשר: יומיים של הרצאות, סדנאות ומפגשים עם צוות הפיתוח")
                .putExtra(Events.DESCRIPTION, "שלום! זוהי בדיקה של הוספת אירוע ליומן Windows.\n"
                        + "השורה השנייה כוללת פסיק, נקודה-פסיק; ולוכסן הפוך \\ כדי לבדוק את הקידוד.")
                .putExtra(Events.EVENT_LOCATION, "רחוב הרצל 15, תל אביב-יפו")
                .putExtra(Events.AVAILABILITY, Events.AVAILABILITY_FREE);
        Probe.start(this, "hebrew-all-day", intent);
    }
}
