/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import java.nio.ByteBuffer;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.function.BooleanSupplier;

/**
 * The production BrokeredClipboard on a host JVM (tools/test_clipboard_broker.py), over
 * stand-ins for its boundaries (tests/clipboard/brokered-host): which foreground process
 * counts, one STATE exchange per read access, a write's sensitive flag, and the idle close
 * of the connection.
 */
public final class BrokeredClipboardHost {
    private static int sChecks;

    private static void check(boolean condition, String what) {
        if (!condition) throw new AssertionError(what);
        ++sChecks;
    }

    private static byte[] state(int sequence, int locked, int pid, long sampled) {
        return ByteBuffer.allocate(3 * Integer.BYTES + Long.BYTES)
                .putInt(sequence).putInt(locked).putInt(pid).putLong(sampled).array();
    }

    private static boolean waitFor(BooleanSupplier condition, long ms) throws InterruptedException {
        long end = System.nanoTime() + ms * 1_000_000;
        while (System.nanoTime() < end) {
            if (condition.getAsBoolean()) return true;
            Thread.sleep(5);
        }
        return condition.getAsBoolean();
    }

    static void foreground() {
        final int pid = 4242;
        final long created = 133_000_000_000_000_000L;
        Zygote.STARTED.put(pid, created);
        long[] owner = BrokeredClipboard.foreground(new BrokeredClipboard.State(1, 0, pid, created + 10));
        check(owner != null && owner.length == 2 && owner[0] == pid && owner[1] == created,
                "a process this server started before the sample owns the window");
        // The window's owner exited and a process this server started later took its id.
        check(BrokeredClipboard.foreground(new BrokeredClipboard.State(1, 0, pid, created - 1)) == null,
                "a process created after the sample (pid reuse) is refused");
        check(BrokeredClipboard.foreground(new BrokeredClipboard.State(1, 0, pid, created)) == null,
                "a process created at the sample's own tick is refused");
        // The id is not a process this server started and the authority confirms running.
        check(BrokeredClipboard.foreground(new BrokeredClipboard.State(1, 0, pid + 1, created + 10)) == null,
                "an unknown start time is refused");
        check(BrokeredClipboard.foreground(null) == null, "no state");
        check(BrokeredClipboard.foreground(new BrokeredClipboard.State(1, 0, 0, created + 10)) == null,
                "no foreground process");
        check(BrokeredClipboard.foreground(new BrokeredClipboard.State(1, 0, 1L << 31, created + 10)) == null,
                "a process id beyond int");
        check(BrokeredClipboard.foreground(new BrokeredClipboard.State(1, 0, pid, 0)) == null,
                "no sample time");
    }

    static void readView() {
        final int pid = 77;
        final long created = 133_000_000_000_000_000L;
        Zygote.STARTED.put(pid, created);
        AtomicInteger states = new AtomicInteger();
        WindowsHost.answer = op -> {
            if (op != BrokeredClipboard.STATE) throw new AssertionError("unexpected op " + op);
            states.incrementAndGet();
            return state(5, 1, pid, created + 1);
        };
        BrokeredClipboard clipboard = new BrokeredClipboard(() -> false, 60_000);
        ClipboardService.ReadView view = clipboard.readView();
        check(states.get() == 0, "a view asks nothing until a query");
        long[] owner = view.foregroundProcess();
        check(owner != null && owner[0] == pid && owner[1] == created, "the view's foreground process");
        check(view.sessionLockState() == 1 && view.foregroundProcess() != null, "the view's lock state");
        check(states.get() == 1, "one STATE exchange answers a read access's queries");
        check(clipboard.readView().sessionLockState() == 1 && states.get() == 2, "each access samples anew");
        WindowsHost.answer = op -> null;
        ClipboardService.ReadView unreachable = clipboard.readView();
        check(unreachable.sessionLockState() == -1 && unreachable.foregroundProcess() == null,
                "an unreachable host: lock unknown and no foreground process");
        clipboard.removeListener(null);
    }

    static void writes() {
        // {flags} then CohostClipboard's snapshot: broker_wire_test.cc decodes these bytes.
        byte[] snapshot = {0, 0, 0, 0, 0, 0, 0, 2, -1, -1, -1, -1, -1, -1, -1, -1, 0x00, 0x41, 0x05, (byte) 0xd0};
        byte[] sensitive = ByteBuffer.allocate(4 + snapshot.length).putInt(1).put(snapshot).array();
        byte[] plain = ByteBuffer.allocate(4 + snapshot.length).putInt(0).put(snapshot).array();
        check(BrokeredClipboard.WRITE_SENSITIVE == 1, "the sensitive flag is the wire's kWriteSensitive");
        check(java.util.Arrays.equals(BrokeredClipboard.writeFrame("A\u05D0", null, null, true), sensitive),
                "a sensitive write's frame: flag 1, then the snapshot");
        check(java.util.Arrays.equals(BrokeredClipboard.writeFrame("A\u05D0", null, null, false), plain),
                "a plain write's frame: flag 0, then the snapshot");

        AtomicInteger writes = new AtomicInteger();
        WindowsHost.answer = op -> {
            if (op != BrokeredClipboard.WRITE) throw new AssertionError("unexpected op " + op);
            writes.incrementAndGet();
            return ByteBuffer.allocate(Integer.BYTES).putInt(41 + writes.get()).array();
        };
        BrokeredClipboard clipboard = new BrokeredClipboard(() -> false, 60_000);
        check(clipboard.write("A\u05D0", null, null, true) == 42
                && java.util.Arrays.equals(WindowsHost.lastPayload(), sensitive),
                "a sensitive clip is written with its flag");
        check(clipboard.write("A\u05D0", null, null, false) == 43
                && java.util.Arrays.equals(WindowsHost.lastPayload(), plain),
                "a plain clip is written without it");
        byte[] image = {1, 2, 3};
        check(clipboard.write("t", "<b>t</b>", image, true) == 44, "a sensitive clip with HTML and an image");
        ByteBuffer rich = ByteBuffer.wrap(WindowsHost.lastPayload());
        check(rich.getInt() == 1 && rich.getInt() == 0 && rich.getInt() == 1 && rich.getInt() == 8
                && rich.getInt() == 3 && rich.remaining() == 2 + 16 + 3, "its flag precedes the whole snapshot");
        clipboard.removeListener(null);
    }

    static void idleClose() throws InterruptedException {
        WindowsHost.answer = op -> state(9, 0, 0, 0);
        AtomicBoolean listeners = new AtomicBoolean();
        BrokeredClipboard clipboard = new BrokeredClipboard(listeners::get, 150);
        AtomicInteger polls = new AtomicInteger();
        // As ClipboardService's listener does: each event reads the clipboard's sequence.
        clipboard.addListener(events -> {
            polls.incrementAndGet();
            clipboard.sequence();
        });

        int closes = WindowsHost.closes();
        check(clipboard.sessionLockState() == 0 && WindowsHost.open(), "a request opens the connection");
        check(waitFor(() -> !WindowsHost.open(), 2_000) && WindowsHost.closes() == closes + 1,
                "an idle connection with no listener is closed");
        Thread.sleep(400);
        check(polls.get() == 0, "no polling without listeners");

        int opens = WindowsHost.opens();
        check(clipboard.sequence() == 9 && WindowsHost.opens() == opens + 1, "the next request reopens it");
        listeners.set(true);
        check(waitFor(() -> polls.get() >= 3, 2_000), "listeners are polled every 250 ms");
        Thread.sleep(800);
        check(WindowsHost.open() && WindowsHost.closes() == closes + 1, "registered listeners keep the connection");
        int polled = polls.get();
        listeners.set(false);
        check(waitFor(() -> !WindowsHost.open(), 2_000), "closed once the last listener is gone");
        Thread.sleep(400);
        check(polls.get() <= polled + 1, "polling stops with the listeners");

        clipboard.sequence();
        check(WindowsHost.open(), "reopened");
        clipboard.removeListener(null);
        check(!WindowsHost.open(), "the service's close closes the connection");
        clipboard.sequence();
        check(!WindowsHost.open(), "a request after the service's close leaves nothing open");
    }

    public static void main(String[] args) throws Exception {
        foreground();
        readView();
        writes();
        idleClose();
        System.out.println(sChecks + " BrokeredClipboard checks passed");
    }
}
