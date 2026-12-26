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
     * A type's row in the type step: the type first, isolated left to right, then an em dash
     * and the authenticator's label (already reduced to visible text without direction
     * controls); the isolated type alone without a label.
     *
     * <p>The type comes first because the dialog's list neither wraps nor scrolls sideways: a
     * row too wide for it is cut at its trailing edge, so a long or wide label (fullwidth
     * letters, emoji, a wide ligature) may lose its end but never hides the type. This holds
     * in both directions under the Unicode Bidirectional Algorithm (UAX #9). In a left-to-right
     * list the row is left-aligned and the type is logically first, so it is drawn at the left
     * edge. In a right-to-left list (WS_EX_RTLREADING | WS_EX_RIGHT: an RTL paragraph,
     * right-aligned, cut on the left) the LRI that opens the row is the paragraph's first
     * character: X5a gives it the paragraph level 1, and as a neutral between sos (R) and what
     * follows it resolves by N1/N2 to R or the embedding direction R, so it stays at level 1.
     * Its isolated content is resolved on its own at level 2 and stays a contiguous run right
     * after it. L2 reverses the whole line at level 1, so the LRI and the type after it end up
     * at the line's right edge, where an RTL reader starts and the list does not cut; the
     * dash and the label follow to its left, and the label's own text, Hebrew or Latin, cannot
     * move the type, which is isolated and ahead of it.
     */
    static String typeRow(String label, String type) {
        String shown = "\u2066" + displayType(type) + "\u2069";
        return label == null ? shown : shown + " \u2014 " + label;
    }

    /**
     * An account type as the dialog shows it. The authenticator chooses the type, so every
     * character but an ASCII letter, digit, '.', '_' or '-' is shown as its {@code \\uXXXX}
     * escape (one per UTF-16 unit); the type itself, used to add or select, is never changed.
     * The shown text is at most {@link #MAX_DISPLAY_TYPE} characters so that escaping cannot
     * push a row past what the dialog accepts: when the whole does not fit, it is cut after
     * the last whole character (a surrogate pair counts as one) that leaves room for an
     * ellipsis, so an escape or a pair is never split.
     */
    static String displayType(String type) {
        StringBuilder shown = new StringBuilder(Math.min(type.length(), MAX_DISPLAY_TYPE));
        // The length after the last whole character that still leaves room for the ellipsis.
        int fits = 0;
        for (int i = 0; i < type.length(); ) {
            int c = type.codePointAt(i);
            int units = Character.charCount(c);
            for (int j = i; j < i + units; j++) {
                char u = type.charAt(j);
                if (u >= 'a' && u <= 'z' || u >= 'A' && u <= 'Z' || u >= '0' && u <= '9'
                        || u == '.' || u == '_' || u == '-') {
                    shown.append(u);
                } else {
                    shown.append(String.format(java.util.Locale.ROOT, "\\u%04X", (int) u));
                }
            }
            i += units;
            if (shown.length() > MAX_DISPLAY_TYPE) {
                shown.setLength(fits);
                shown.append('\u2026');
                break;
            }
            if (shown.length() < MAX_DISPLAY_TYPE) fits = shown.length();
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
    /**
     * The account-type step, as AOSP's ChooseAccountTypeActivity: the relevant types are the
     * installed authenticators' types that the request allows ({@code allowableAccountTypes});
     * with none the request ends, exactly one is returned without showing the step, and
     * otherwise the user picks one. Read when the step starts, as that activity does.
     *
     * @return the type to add, or null when none is chosen
     */
    private String chooseType() {
        List<String> types = mSession.types();
        if (types.isEmpty() || !active()) return null;
        if (types.size() == 1) return types.get(0);
        // A type is shown with its authenticator's label, as Settings lists it.
        List<String> names = mSession.typeLabels(types);
        String[] typeLabels = new String[types.size()];
        for (int i = 0; i < typeLabels.length; i++) {
            typeLabels[i] = typeRow(names.get(i), types.get(i));
        }
        int type = mDialog.choose(mSession.packageName(), typeLabels, false, this::active);
        if (!active() || type < 0 || type >= types.size()) return null;
        return types.get(type);
    }

    void run() {
        try {
            // An add has finished in this chooser. AOSP then returns the added account; here
            // the user still chooses it from the list, since adding grants no visibility.
            boolean added = false;
            while (active()) {
                List<Account> accounts = mSession.accounts();
                if (accounts.isEmpty()) {
                    // AOSP ChooseTypeAndAccountActivity.onCreate: with no account to choose
                    // the list is skipped and the type step (one relevant type: straight to
                    // addAccount) starts at once; a cancel there ends the request. An add
                    // that leaves nothing to choose ends it too ("unable to find added
                    // account, pretending the request was canceled").
                    if (added) break;
                    String type = chooseType();
                    if (type == null || !mSession.add(type, mLauncher, this::active)) break;
                    added = true;
                    continue;
                }
                String[] labels = new String[accounts.size()];
                for (int i = 0; i < labels.length; i++) {
                    Account account = accounts.get(i);
                    // The type part is isolated left to right; the name is shown as it is.
                    labels[i] = account.name + " \u2066(" + displayType(account.type) + ")\u2069";
                }
                int selected = mDialog.choose(mSession.packageName(), labels,
                        !mSession.types().isEmpty(), this::active);
                if (!active()) break;
                if (selected >= 0 && selected < accounts.size()) {
                    Intent result = mSession.select(accounts.get(selected), mLifetime);
                    finish(result); return;
                }
                if (selected != -2) break;
                // Adding and choosing an account are separate explicit decisions: Add leads
                // to the type step and the authenticator, never to a selection.
                String type = chooseType();
                if (type == null || !mSession.add(type, mLauncher, this::active)) break;
                added = true;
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
