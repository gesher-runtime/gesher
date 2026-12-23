/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import android.accounts.Account;
import android.content.Intent;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.IntSupplier;

/**
 * The production AccountChooser's steps (issue #887) against a recording session: the
 * account list and the type step are shown, or skipped, as AOSP's ChooseTypeAndAccountActivity
 * and ChooseAccountTypeActivity do. AccountChooser.java is compiled unchanged.
 */
public final class AccountChooserFlowHost {
    static int checks;
    static void check(boolean ok, String why) { if (!ok) throw new AssertionError(why); checks++; }

    /** One dialog the chooser showed: its rows and whether it offered Add. */
    static final class Shown {
        final List<String> rows; final boolean add;
        Shown(String[] rows, boolean add) { this.rows = Arrays.asList(rows.clone()); this.add = add; }
        @Override public String toString() { return rows + (add ? " +add" : ""); }
    }

    static final class Run {
        final List<Shown> shown = new ArrayList<>();
        final AtomicInteger launches = new AtomicInteger(), results = new AtomicInteger();
        final AtomicReference<Intent> result = new AtomicReference<>();
    }

    /** Runs the chooser once; each dialog answers with the next of {@code answers}. */
    static Run run(AccountManagerService.ChooserSession session, IntSupplier... answers) {
        Run run = new Run();
        AtomicInteger next = new AtomicInteger();
        AccountChooser.Lifetime lifetime = new AccountChooser.Lifetime() {
            @Override public boolean active() { return true; }
            @Override public boolean whileActive(Runnable action) { action.run(); return true; }
        };
        AccountChooser.Dialog dialog = (requester, labels, add, active) -> {
            check("com.gesher.synthetic".equals(requester) && active.getAsBoolean(), "dialog requester");
            run.shown.add(new Shown(labels, add));
            int n = next.getAndIncrement();
            check(n < answers.length, "an unexpected dialog: " + run.shown);
            return answers[n].getAsInt();
        };
        AccountChooser.Launcher launcher = (intent, finished) -> { run.launches.incrementAndGet(); return false; };
        AccountChooser.Result result = data -> { run.results.incrementAndGet(); run.result.set(data); };
        new AccountChooser(session, lifetime, launcher, result, dialog).run();
        check(run.results.get() == 1, "the result was not delivered exactly once");
        check(next.get() == answers.length, "a scripted dialog was not shown: " + run.shown);
        check(!SystemServer.LOG.toString().contains("unavailable"), "the chooser failed: " + SystemServer.LOG);
        return run;
    }

    static AccountManagerService.ChooserSession session(String... types) {
        AccountManagerService.ChooserSession session = new AccountManagerService.ChooserSession();
        session.types.addAll(Arrays.asList(types));
        return session;
    }

    static String row(String type) { return AccountChooser.typeRow("Label " + type, type); }
    static String row(Account account) { return account.name + " \u2066(" + account.type + ")\u2069"; }

    public static void main(String[] args) {
        String google = "com.google", other = "com.example.other";
        Account added = new Account("new@example.test", google);
        Account existing = new Account("old@example.test", google);

        // No account and one relevant type: neither the list nor the type step is shown; the
        // type's authenticator is asked to add one (ChooseTypeAndAccountActivity.onCreate:
        // runAddAccountForAuthenticator). The added account is then chosen from the list.
        AccountManagerService.ChooserSession s = session(google);
        s.creates.add(added);
        Run r = run(s, () -> 0);
        check(s.added.equals(List.of(google)), "one type was not added at once: " + s.added);
        check(r.shown.size() == 1 && r.shown.get(0).rows.equals(List.of(row(added))) && r.shown.get(0).add,
                "the added account was not offered in the list: " + r.shown);
        check(r.result.get() != null && added.name.equals(r.result.get().getStringExtra("authAccount")),
                "the chosen added account was not returned");

        // The same with the list cancelled after the add: nothing is chosen.
        s = session(google); s.creates.add(added);
        r = run(s, () -> -1);
        check(s.added.equals(List.of(google)) && r.result.get() == null, "cancel after an add chose an account");

        // The add is cancelled or fails: the request ends without any dialog (AOSP: canceled
        // with no account to choose finishes), and the add is not repeated.
        s = session(google); s.addSucceeds = false;
        r = run(s);
        check(s.added.equals(List.of(google)) && r.shown.isEmpty() && r.result.get() == null,
                "a cancelled add did not end the request: " + s.added + " " + r.shown);

        // The authenticator reports success but adds nothing: the request ends ("unable to
        // find added account, pretending the request was canceled"), without a second add.
        s = session(google);
        r = run(s);
        check(s.added.equals(List.of(google)) && r.shown.isEmpty() && r.result.get() == null,
                "an add that left nothing to choose was repeated or shown: " + s.added + " " + r.shown);

        // No account and two types: the type step comes first, with each type's row and no Add.
        s = session(google, other); s.creates.add(new Account("x@example.test", other));
        r = run(s, () -> 1, () -> -1);
        check(r.shown.get(0).rows.equals(List.of(row(google), row(other))) && !r.shown.get(0).add,
                "two types did not open the type step first: " + r.shown);
        check(s.added.equals(List.of(other)), "the chosen type was not added: " + s.added);
        s = session(google, other);
        r = run(s, () -> -1);
        check(s.added.isEmpty() && r.shown.size() == 1 && r.result.get() == null,
                "a cancelled type step added an account: " + s.added);

        // No account and no type: nothing to show or add.
        s = session();
        r = run(s);
        check(s.added.isEmpty() && r.shown.isEmpty() && r.result.get() == null, "no type: " + r.shown);

        // Accounts exist and one type: the list is shown with Add (AOSP always shows it when
        // an account can be chosen); Add skips the type step (ChooseAccountTypeActivity
        // returns its only type) and asks that type's authenticator.
        s = session(google); s.accounts.add(existing); s.creates.add(added);
        r = run(s, () -> -2, () -> -1);
        check(r.shown.size() == 2 && r.shown.get(0).rows.equals(List.of(row(existing))) && r.shown.get(0).add,
                "the list was not shown first: " + r.shown);
        check(s.added.equals(List.of(google)), "Add with one type did not add it at once: " + s.added);
        check(r.shown.get(1).rows.equals(List.of(row(existing), row(added))) && r.shown.get(1).add,
                "the list did not return after the add: " + r.shown);
        check(r.result.get() == null && r.launches.get() == 0, "a cancelled list chose an account");

        // Accounts exist and two types: Add opens the type step as before.
        s = session(google, other); s.accounts.add(existing);
        r = run(s, () -> -2, () -> -1);
        check(r.shown.size() == 2 && r.shown.get(1).rows.equals(List.of(row(google), row(other)))
                && !r.shown.get(1).add && s.added.isEmpty(), "two types lost the type step: " + r.shown);
        s = session(google, other); s.accounts.add(existing);
        r = run(s, () -> -2, () -> 0, () -> -1);
        check(s.added.equals(List.of(google)), "the type chosen after Add was not added: " + s.added);

        // The type step reads the types when it starts (as ChooseAccountTypeActivity does):
        // a type gone while the list was open leaves one, and the step is skipped.
        AccountManagerService.ChooserSession changing = session(google, other); changing.accounts.add(existing);
        r = run(changing, () -> { changing.types.remove(other); return -2; }, () -> -1);
        check(r.shown.size() == 2 && r.shown.get(1).rows.equals(List.of(row(existing)))
                && changing.added.equals(List.of(google)), "a type step from stale types: " + r.shown);

        System.out.println("AccountChooserFlowHost all passed: " + checks + " checks");
    }
}
