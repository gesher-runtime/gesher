/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.calendarinsert;

import android.app.Activity;
import android.content.ContentUris;
import android.content.Intent;
import android.os.Bundle;
import android.provider.CalendarContract.Events;

/** ACTION_EDIT of an existing event (id 42): no PC app has it, so no activity. */
public class ExistingEventActivity extends Activity {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Intent intent = new Intent(Intent.ACTION_EDIT, ContentUris.withAppendedId(Events.CONTENT_URI, 42));
        Probe.start(this, "existing-event", intent);
    }
}
