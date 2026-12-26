/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

/** Test-only stand-in; the flow fixture always injects its own dialog. */
final class AccountSecretStore {
    static void ensureLoaded() { throw new AssertionError("native dialog used by the flow fixture"); }
}
