/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.accounts.Account;
import android.accounts.AccountManager;
import android.content.ComponentName;
import android.content.Intent;
import java.util.List;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.function.BooleanSupplier;

/** Server-owned AccountManager chooser. Account labels never leave the trusted host dialog. */
final class AccountChooser {
    static final ComponentName COMPONENT = new ComponentName("android",
            "android.accounts.ChooseTypeAndAccountActivity");
    interface Lifetime {
        boolean active();
        boolean whileActive(Runnable action);
    }
    interface Launcher { boolean launch(Intent intent, Runnable finished); }
    interface Result { void finish(Intent data); }
    interface Dialog { int choose(String requester, String[] labels, boolean add, BooleanSupplier active); }
    private static final Dialog HOST = (requester, labels, add, active) -> {
        AccountSecretStore.ensureLoaded();
        return nativeChoose(requester, labels, add, active);
    };
    private static native int nativeChoose(String packageName, String[] labels,
            boolean canAdd, BooleanSupplier isActive);

    /**
     * A type's row in the type step: the authenticator's label, already reduced to visible
     * text without direction controls, then the type in parentheses, isolated left to right
     * so that an RTL interface or label cannot reorder it; the type alone without a label.
     */
    static String typeRow(String label, String type) {
        String shown = displayType(type);
        return label == null ? shown : label + " \u2066(" + shown + ")\u2069";
    }

    /**
     * An account type as the dialog shows it. The authenticator chooses the type, so every
     * character but an ASCII letter, digit, '.', '_' or '-' is shown as its {@code \\uXXXX}
     * escape; the type itself, used to add or select, is never changed. The shown text is cut
     * at {@link #MAX_DISPLAY_TYPE} characters so that escaping cannot push a row past what the
     * dialog accepts.
     */
    static String displayType(String type) {
        StringBuilder shown = new StringBuilder(Math.min(type.length(), MAX_DISPLAY_TYPE));
        for (int i = 0; i < type.length(); i++) {
            if (shown.length() > MAX_DISPLAY_TYPE) break;
            char c = type.charAt(i);
            if (c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z' || c >= '0' && c <= '9'
                    || c == '.' || c == '_' || c == '-') {
                shown.append(c);
            } else {
                shown.append(String.format(java.util.Locale.ROOT, "\\u%04X", (int) c));
            }
        }
        if (shown.length() > MAX_DISPLAY_TYPE) {
            shown.setLength(MAX_DISPLAY_TYPE - 1);
            shown.append('\u2026');
        }
        return shown.toString();
    }

    static final int MAX_DISPLAY_TYPE = 256;

    static boolean handles(Intent intent) {
        return intent != null && COMPONENT.equals(intent.getComponent());
    }

    private final AtomicBoolean mFinished = new AtomicBoolean();
    private final AccountManagerService.ChooserSession mSession;
    private final Lifetime mLifetime;
    private final Launcher mLauncher;
    private final Result mResult;
    private final Dialog mDialog;

    AccountChooser(AccountManagerService.ChooserSession session, Lifetime lifetime,
            Launcher launcher, Result result) {
        this(session, lifetime, launcher, result, HOST);
    }
    AccountChooser(AccountManagerService.ChooserSession session, Lifetime lifetime,
            Launcher launcher, Result result, Dialog dialog) {
        mSession = session; mLifetime = lifetime; mLauncher = launcher;
        mResult = result; mDialog = dialog;
    }
    void start() {
        Thread worker = new Thread(this::run, "account-chooser");
        worker.setDaemon(true); worker.start();
    }
    private boolean active() { return !mFinished.get() && mLifetime.active() && mSession.active(); }
    private void finish(Intent data) {
        if (mFinished.compareAndSet(false, true)) mResult.finish(data);
    }
    void run() {
        try {
            while (active()) {
                List<Account> accounts = mSession.accounts();
                List<String> types = mSession.types();
                String[] labels = new String[accounts.size()];
                for (int i = 0; i < labels.length; i++) {
                    Account account = accounts.get(i);
                    labels[i] = account.name + " (" + displayType(account.type) + ")";
                }
                int selected = mDialog.choose(mSession.packageName(), labels,
                        !types.isEmpty(), this::active);
                if (!active()) break;
                if (selected >= 0 && selected < accounts.size()) {
                    Intent result = mSession.select(accounts.get(selected), mLifetime);
                    finish(result); return;
                }
                if (selected != -2 || types.isEmpty()) break;
                // Adding and choosing an account are separate explicit decisions. A type is
                // shown by its authenticator's label, as Settings lists it, with the type.
                List<String> names = mSession.typeLabels(types);
                String[] typeLabels = new String[types.size()];
                for (int i = 0; i < typeLabels.length; i++) {
                    typeLabels[i] = typeRow(names.get(i), types.get(i));
                }
                int type = mDialog.choose(mSession.packageName(), typeLabels, false, this::active);
                if (!active() || type < 0 || type >= types.size()) break;
                if (!mSession.add(types.get(type), mLauncher, this::active)) break;
            }
        } catch (RuntimeException | LinkageError e) {
            // Fail closed without putting account labels, Bundles or native errors in logs.
            SystemServer.log("account chooser unavailable: " + e.getClass().getSimpleName());
        } finally {
            // The native call has exited before its reservation is released, including
            // caller retirement and a worker Error. A selected result is already final.
            finish(null);
        }
    }
}
