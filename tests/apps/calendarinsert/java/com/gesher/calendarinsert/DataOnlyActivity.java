/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.calendarinsert;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.provider.CalendarContract.Events;

/** ACTION_INSERT of Events.CONTENT_URI with no type, the form of the Android documentation. */
public class DataOnlyActivity extends Activity {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Intent intent = new Intent(Intent.ACTION_INSERT, Events.CONTENT_URI);
        Probe.start(this, "data-only", Probe.withTimedEvent(intent));
    }
}
