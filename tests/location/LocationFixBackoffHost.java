/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

/**
 * The production LocationFixBackoff, driven as LocationManagerService's poll drives it: a poll
 * a second (MIN_POLL_MS), each asking Windows only when the backoff allows. No Windows call.
 */
public final class LocationFixBackoffHost {
    private static final String READY = "allowed, status ready";
    private static final String FAILURE = "Windows location: HRESULT 0x800703F0";
    private static int checks;

    private static void check(boolean ok, String message) {
        if (!ok) throw new AssertionError(message);
        checks++;
    }

    /** Polls every second from {@code from} for {@code seconds}; Windows always fails. */
    private static int asks(LocationFixBackoff backoff, long from, int seconds, StringBuilder log) {
        int asks = 0;
        for (int i = 0; i < seconds; i++) {
            long now = from + i * 1000L;
            if (!backoff.mayAsk(now, READY)) continue;
            asks++;
            long wait = backoff.failed(now, FAILURE);
            if (wait == LocationFixBackoff.FIRST_WAIT_MS) log.append("start@").append(i).append(' ');
            if (wait != 0) log.append(wait / 1000).append("s@").append(i).append(' ');
        }
        return asks;
    }

    public static void main(String[] args) {
        // Two failures: every poll still asks.
        LocationFixBackoff b = new LocationFixBackoff();
        check(b.mayAsk(0, READY) && b.failed(0, FAILURE) == 0, "first failure: no wait");
        check(b.mayAsk(1000, READY) && b.failed(1000, FAILURE) == 0, "second failure: no wait");
        // The third identical failure in a row: 2 s, then 4, 8, 16 and at most 30 s.
        check(b.mayAsk(2000, READY) && b.failed(2000, FAILURE) == 2000, "third failure waits 2 s");
        check(!b.mayAsk(3000, READY) && !b.mayAsk(3999, READY), "no ask within the 2 s");
        check(b.mayAsk(4000, READY), "asks again after 2 s");
        long[] waits = {4000, 8000, 16000, 30000, 30000, 30000};
        long now = 4000;
        for (long wait : waits) {
            check(b.failed(now, FAILURE) == wait, "next identical failure waits " + wait);
            check(!b.mayAsk(now + wait - 1, READY) && b.mayAsk(now + wait, READY), "wait of " + wait);
            now += wait;
        }

        // Two minutes of polls a second with Windows failing the same way: 9 asks, not 120,
        // and the backoff's start once.
        StringBuilder log = new StringBuilder();
        int asked = asks(new LocationFixBackoff(), 0, 120, log);
        check(asked == 9, "asks in 120 s: " + asked + " (" + log + ")");
        check(log.toString().equals("start@2 2s@2 4s@4 8s@8 16s@16 30s@32 30s@62 30s@92 "),
                "asks at 0,1,2,4,8,16,32,62,92 s: " + log);
        check(log.indexOf("start@") == log.lastIndexOf("start@"), "the backoff starts once");

        // A position starts over: three identical failures again before any wait.
        b = new LocationFixBackoff();
        asks(b, 0, 10, new StringBuilder());
        check(!b.mayAsk(10_000, READY), "backing off before the position");
        check(b.succeeded(), "a position ends the backoff");
        check(!b.succeeded(), "no backoff to end without failures");
        check(b.mayAsk(10_000, READY) && b.failed(10_000, FAILURE) == 0
                && b.mayAsk(11_000, READY) && b.failed(11_000, FAILURE) == 0
                && b.mayAsk(12_000, READY) && b.failed(12_000, FAILURE) == 2000,
                "after a position, the backoff starts at 2 s after three failures");

        // A new (or newly permitted) request: the next poll asks, and counting starts over.
        b = new LocationFixBackoff();
        asks(b, 0, 40, new StringBuilder());
        check(!b.mayAsk(40_000, READY), "backing off before the new request");
        b.reset();
        check(b.mayAsk(40_000, READY), "a new request's first poll asks Windows at once");
        check(b.failed(40_000, FAILURE) == 0 && b.mayAsk(41_000, READY), "counting starts over");

        // Another access or status answer: the next poll asks, and counting starts over.
        b = new LocationFixBackoff();
        asks(b, 0, 40, new StringBuilder());
        check(!b.mayAsk(40_000, READY), "backing off before the status change");
        check(b.mayAsk(40_000, "allowed, status initializing"), "a status change asks at once");
        check(b.failed(40_000, FAILURE) == 0, "counting starts over after a status change");
        check(b.mayAsk(41_000, READY), "and once more when the status changes back");

        // Another failure is not the same failure: every poll asks until it repeats 3 times.
        b = new LocationFixBackoff();
        asks(b, 0, 40, new StringBuilder());
        check(b.mayAsk(62_000, READY), "the 30 s wait has ended");
        String other = "Windows location: HRESULT 0x80070005";
        check(b.failed(62_000, other) == 0 && b.mayAsk(63_000, READY), "a new failure: no wait");
        check(b.failed(63_000, other) == 0 && b.mayAsk(64_000, READY), "twice: no wait");
        check(b.failed(64_000, other) == 2000, "three times: waits 2 s, not 30");

        System.out.println("LocationFixBackoffHost passed: " + checks + " checks.");
    }
}
