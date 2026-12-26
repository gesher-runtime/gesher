/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

/** The system server's radio as the broker's tests drive it. */
class FakeRadio implements BluetoothBroker.Radio {
    volatile BluetoothBroker.AdapterInfo adapter =
            new BluetoothBroker.AdapterInfo(true, true, "DESK-PC", 0x7f, 1650);

    @Override
    public BluetoothBroker.AdapterInfo adapter() {
        return adapter;
    }
}
