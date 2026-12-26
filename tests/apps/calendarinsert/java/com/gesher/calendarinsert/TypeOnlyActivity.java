/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.calendarinsert;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;

/** ACTION_INSERT with the event type and no data, the form most apps use. */
public class TypeOnlyActivity extends Activity {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Intent intent = new Intent(Intent.ACTION_INSERT).setType("vnd.android.cursor.item/event");
        Probe.start(this, "type-only", Probe.withTimedEvent(intent));
    }
}
