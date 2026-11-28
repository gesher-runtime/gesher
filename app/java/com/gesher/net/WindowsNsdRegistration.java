/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package com.gesher.net;

import java.nio.ByteBuffer;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.CodingErrorAction;
import java.nio.charset.StandardCharsets;
import java.util.Map;

/**
 * DNS-SD service registration through Windows' own mDNS responder
 * (DnsServiceRegister / DnsServiceDeRegister).
 *
 * <p>Windows probes the name, renames it on a conflict (for example {@code name(1)}),
 * announces, answers queries and sends goodbyes on deregistration. Its responder
 * belongs to the registering process: when that process exits or is killed (client
 * death, package removal) Windows withdraws the service and sends goodbyes.
 *
 * <p>Windows writes each TXT string as {@code key} or {@code key=UTF-8(value)}. An
 * Android registration whose TXT bytes cannot be produced exactly that way (an empty
 * value written as {@code key=}, a value that is not UTF-8 or contains NUL), or that
 * needs records Windows' API cannot publish (subtypes, a custom host or TTL, an
 * instance label containing a dot or backslash), fails with
 * FAILURE_INTERNAL_ERROR instead of advertising different data.
 */
public final class WindowsNsdRegistration {
    private WindowsNsdRegistration() {}

    /** Native boundary; fixtures pass substitutes explicitly. */
    public interface Driver {
        /** Starts DnsServiceRegister. Returns an id (&gt; 0) or a negated Windows error. */
        long register(String instance, String host, int port, String[] keys, String[] values, int ifIndex);
        /** One completion: {kind ("r" register, "d" deregister), status, full instance name}. */
        String[] poll(long id, int timeoutMillis);
        int cancel(long id);
        int deregister(long id);
        boolean release(long id);
        String hostName();
    }

    public interface Callback {
        void registered(String selectedName);
        void failed(int androidError);
        void unregistered();
        void unregisterFailed(int androidError);
    }

    public interface Session { void unregister(); }

    public interface Factory {
        Session start(Request request, Callback callback);
    }

    public static final class Request {
        public final String name;
        public final String type;
        public final int port;
        public final String[] keys;
        public final String[] values;
        public final int ifIndex;

        public Request(String name, String type, int port, String[] keys, String[] values, int ifIndex) {
            this.name = name; this.type = type; this.port = port; this.keys = keys; this.values = values;
            this.ifIndex = ifIndex;
        }
    }

    public static Factory factory() {
        return (request, callback) -> {
            Worker worker = new Worker(WindowsNsd.registrationDriver(), request, callback);
            worker.start();
            return worker;
        };
    }

    /**
     * Converts Android TXT attributes to Windows properties, or returns null when
     * Windows cannot write the same TXT bytes. Result: {keys, values}; a null value
     * is a boolean attribute (written as the bare key).
     */
    public static String[][] properties(Map<String, byte[]> attributes) {
        String[] keys = new String[attributes.size()];
        String[] values = new String[attributes.size()];
        int i = 0;
        for (Map.Entry<String, byte[]> entry : attributes.entrySet()) {
            byte[] value = entry.getValue();
            keys[i] = entry.getKey();
            if (value != null) {
                if (value.length == 0) return null;  // Windows writes "key", Android "key="
                for (byte b : value) if (b == 0) return null;
                try {
                    values[i] = StandardCharsets.UTF_8.newDecoder()
                            .onMalformedInput(CodingErrorAction.REPORT)
                            .onUnmappableCharacter(CodingErrorAction.REPORT)
                            .decode(ByteBuffer.wrap(value)).toString();
                } catch (CharacterCodingException notUtf8) {
                    return null;
                }
            }
            i++;
        }
        return new String[][] {keys, values};
    }

    /** Android advertises at most 63 UTF-8 bytes of the instance name (whole code points). */
    public static String truncateName(String name) {
        byte[] utf8 = name.getBytes(StandardCharsets.UTF_8);
        if (utf8.length <= 63) return name;
        int end = 63;
        while (end > 0 && (utf8[end] & 0xc0) == 0x80) end--;
        return new String(utf8, 0, end, StandardCharsets.UTF_8);
    }

    /** One registration; its native id and completions are confined to this worker. */
    public static final class Worker implements Session, Runnable {
        private static final int CANCELLED = 1223;
        private final Driver driver;
        private final Request request;
        private Callback callback;
        private volatile boolean unregister;

        /** Explicit seam for isolated fixtures; production uses {@link #factory()}. */
        public Worker(Driver driver, Request request, Callback callback) {
            this.driver = driver; this.request = request; this.callback = callback;
        }

        public void start() {
            Thread thread = new Thread(this, "Gesher-NsdRegister");
            thread.setDaemon(true);
            thread.start();
        }

        @Override public void unregister() { unregister = true; }

        private void terminal(java.util.function.Consumer<Callback> action) {
            Callback last = callback;
            callback = null;
            if (last != null) action.accept(last);
        }

        @Override public void run() {
            long id;
            String suffix = "." + request.type + ".local";
            try {
                String host = driver.hostName();
                if (host == null || host.isEmpty()) { terminal(c -> c.failed(0)); return; }
                id = driver.register(request.name + suffix, host + ".local", request.port,
                        request.keys, request.values, request.ifIndex);
            } catch (LinkageError | RuntimeException error) {
                terminal(c -> c.failed(0));
                return;
            }
            if (id <= 0) { terminal(c -> c.failed(0)); return; }
            registered = false;
            boolean cancelSent = false;
            try {
                while (!registered) {
                    if (unregister && !cancelSent) {
                        cancelSent = true;
                        // A pending registration is cancelled; Windows then completes it
                        // with ERROR_CANCELLED, or with success if it had already finished.
                        driver.cancel(id);
                    }
                    String[] event = driver.poll(id, 50);
                    if (event == null || !"r".equals(event[0])) continue;
                    int status = Integer.parseInt(event[1]);
                    if (status == CANCELLED && cancelSent) {
                        driver.release(id);
                        terminal(Callback::unregistered);
                        return;
                    }
                    if (status != 0) {
                        driver.release(id);
                        terminal(c -> c.failed(0));
                        return;
                    }
                    registered = true;
                    if (!unregister) {
                        String full = event[2];
                        String selected = full;
                        if (full.length() > suffix.length()
                                && full.regionMatches(true, full.length() - suffix.length(), suffix, 0, suffix.length())) {
                            selected = full.substring(0, full.length() - suffix.length());
                        }
                        String name = selected;
                        Callback current = callback;
                        if (current != null) current.registered(name);
                    }
                }
                while (!unregister) {
                    try { Thread.sleep(50); } catch (InterruptedException ignored) { /* explicit stop */ }
                }
                int status = driver.deregister(id);
                if (status != 0 && status != 9506) {
                    // Windows still owns the registration; keep it until process exit.
                    terminal(c -> c.unregisterFailed(0));
                    return;
                }
                while (true) {
                    String[] event = driver.poll(id, 1000);
                    if (event == null || !"d".equals(event[0])) continue;
                    int result = Integer.parseInt(event[1]);
                    if (result == 0) {
                        driver.release(id);
                        terminal(Callback::unregistered);
                    } else {
                        terminal(c -> c.unregisterFailed(0));
                    }
                    return;
                }
            } catch (LinkageError | RuntimeException error) {
                if (registered) terminal(c -> c.unregisterFailed(0));
                else terminal(c -> c.failed(0));
            }
        }

        private boolean registered;
    }
}
