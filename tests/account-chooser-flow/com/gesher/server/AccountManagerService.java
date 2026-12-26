/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import android.accounts.Account;
import android.content.Intent;
import java.util.ArrayList;
import java.util.List;
import java.util.function.BooleanSupplier;

/**
 * Test-only stand-in for the session that the production AccountChooser drives, never
 * packaged in the application jar. It records each call; the real session's filters are
 * covered by AccountChooserTest.
 */
final class AccountManagerService {
    static final class ChooserSession {
        final List<Account> accounts = new ArrayList<>();
        final List<String> types = new ArrayList<>();
        final List<String> added = new ArrayList<>();
        /** Accounts an add creates; empty: the authenticator adds nothing. */
        final List<Account> creates = new ArrayList<>();
        boolean addSucceeds = true;
        int typeReads;

        String packageName() { return "com.gesher.synthetic"; }
        boolean active() { return true; }
        List<Account> accounts() { return new ArrayList<>(accounts); }
        List<String> types() { typeReads++; return new ArrayList<>(types); }
        List<String> typeLabels(List<String> wanted) {
            List<String> labels = new ArrayList<>();
            for (String type : wanted) labels.add("Label " + type);
            return labels;
        }
        Intent select(Account account, AccountChooser.Lifetime lifetime) {
            return new Intent().putExtra("authAccount", account.name).putExtra("accountType", account.type);
        }
        boolean add(String type, AccountChooser.Launcher launcher, BooleanSupplier active) {
            added.add(type);
            if (!types.contains(type) || !active.getAsBoolean()) return false;
            if (addSucceeds) accounts.addAll(creates);
            return addSucceeds;
        }
    }
}
