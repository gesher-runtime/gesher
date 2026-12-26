/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.calendarinsert;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;

/**
 * The type-only insert through Intent.createChooser, with single-choice auto-launch off so
 * that Gesher's chooser is shown even with one target: it lists "Windows calendar app".
 */
public class ChooserActivity extends Activity {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Intent insert = Probe.withTimedEvent(
                new Intent(Intent.ACTION_INSERT).setType("vnd.android.cursor.item/event"));
        Intent chooser = Intent.createChooser(insert, "Add to calendar")
                .putExtra(Intent.EXTRA_AUTO_LAUNCH_SINGLE_CHOICE, false);
        Probe.start(this, "chooser", chooser);
    }
}
