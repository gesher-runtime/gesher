/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.Collection;
import java.util.Collections;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.UUID;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledThreadPoolExecutor;
import java.util.concurrent.TimeUnit;

/**
 * Verified Android App Links (docs/app-links.md): per-package domain verification state,
 * the user's link-handling choices, and the approval each package has for a web host,
 * as Android 12+'s {@code com.android.server.pm.verify.domain.DomainVerificationService}
 * keeps them. Gesher is its own verifier: a host's Digital Asset Links statement list
 * ({@link AppLinkVerifier}) decides each {@code autoVerify} domain.
 *
 * <p>State belongs to an exact installed package record. Until the record now installed
 * has been reconciled (declared domains and verified signer read), it has no approval, so
 * a replaced or newly booted package never borrows an earlier record's verification. A
 * signer change discards verification results and user selections; an update by the same
 * signer keeps them until re-verification answers. Uninstalling removes the record.
 *
 * <p>Plain Java on purpose: the package and network boundaries are interfaces, so the
 * persistence and verification rules are host-testable. Never calls back into the package
 * manager while holding this object's monitor.
 */
public final class DomainVerifications {
    // DomainVerificationState / DomainVerificationInfo values Gesher records.
    public static final int STATE_NO_RESPONSE = 0;
    public static final int STATE_SUCCESS = 1;
    public static final int STATE_FIRST_VERIFIER_DEFINED = 1024;
    /** Gesher's verifier: the statement list does not grant the package and its signer. */
    public static final int STATE_NOT_GRANTED = STATE_FIRST_VERIFIER_DEFINED;
    /** The host answered without a usable statement list (status, redirect, type, size, syntax). */
    public static final int STATE_INVALID_RESPONSE = STATE_FIRST_VERIFIER_DEFINED + 1;
    /** The host could not be reached (network, name, TLS, timeout or server error); retried. */
    public static final int STATE_UNREACHABLE = STATE_FIRST_VERIFIER_DEFINED + 2;

    // DomainVerificationManagerInternal approval levels, reduced to the ones Gesher grants.
    public static final int APPROVAL_NONE = 0;
    public static final int APPROVAL_SELECTION = 1;
    public static final int APPROVAL_VERIFIED = 2;

    // DomainVerificationUserState.DOMAIN_STATE_* and DomainVerificationManager results.
    public static final int DOMAIN_STATE_NONE = 0, DOMAIN_STATE_SELECTED = 1, DOMAIN_STATE_VERIFIED = 2;
    public static final int STATUS_OK = 0, ERROR_DOMAIN_SET_ID_INVALID = 1, ERROR_UNKNOWN_DOMAIN = 2,
            ERROR_UNABLE_TO_APPROVE = 3;

    /** Retry delays after an unreachable host, then none until the next boot or update. */
    static final long[] RETRY_SECONDS = {60, 5 * 60, 30 * 60, 2 * 60 * 60, 6 * 60 * 60};
    /** At most this many domains of one package are verified (AOSP bounds collection too). */
    public static final int MAX_VERIFIED_DOMAINS = 256;

    private static final String MAGIC = "gesher-domain-verification 1";
    private static final long MAX_FILE_BYTES = 8L * 1024 * 1024;

    /** What the installed package declares: from its manifest and verified signer. */
    public static final class Declared {
        public final Object code;
        public final long version;
        public final Set<String> webDomains;
        public final Set<String> autoVerifyDomains;
        public final List<String> signers;

        /**
         * {@code code} identifies the installed package record (compared by reference);
         * {@code signers} are SHA-256 certificate fingerprints, as asset links write them.
         */
        public Declared(Object code, long version, Collection<String> webDomains,
                Collection<String> autoVerifyDomains, Collection<String> signers) {
            this.code = java.util.Objects.requireNonNull(code);
            this.version = version;
            this.webDomains = Collections.unmodifiableSet(new TreeSet<>(webDomains));
            Set<String> auto = new TreeSet<>(autoVerifyDomains);
            auto.retainAll(this.webDomains);
            this.autoVerifyDomains = Collections.unmodifiableSet(auto);
            this.signers = List.copyOf(new TreeSet<>(signers));
        }
    }

    /** The package manager, as domain verification sees it. */
    public interface Packages {
        /** The installed record's identity (compared by reference), or null if not installed. */
        Object current(String packageName);
        /** What the currently installed record declares, or null. May read the APK. */
        Declared declare(String packageName);
        /** The installed package names, now. */
        Collection<String> installed();
    }

    /** Decides one domain for a package and its signers. */
    public interface Verifier {
        /** One of STATE_SUCCESS, STATE_NOT_GRANTED, STATE_INVALID_RESPONSE, STATE_UNREACHABLE. */
        int verify(String domain, String packageName, List<String> signers);
    }

    /** Runs verification work later; production uses one daemon thread. */
    public interface Scheduler {
        void schedule(Runnable task, long delaySeconds);
    }

    private static final class Record {
        final String packageName;
        UUID id;
        long version;
        List<String> signers = List.of();
        boolean linkHandlingAllowed = true;
        final Map<String, Integer> states = new TreeMap<>();
        final Set<String> selected = new TreeSet<>();
        Set<String> web = Set.of();
        Object code; // the installed record the state was reconciled against
        long generation;
        final Set<String> pending = new TreeSet<>();
        int retries;

        Record(String packageName, UUID id) {
            this.packageName = packageName;
            this.id = id;
        }

        boolean persistent() {
            return !states.isEmpty() || !selected.isEmpty() || !linkHandlingAllowed;
        }
    }

    /** An owner of a domain, for DomainVerificationManager.getOwnersForDomain. */
    public record Owner(String packageName, boolean overrideable) { }

    /** A package's verification and user state at one moment. */
    public record Snapshot(UUID id, String packageName, boolean linkHandlingAllowed,
            Map<String, Integer> verification, Map<String, Integer> user) { }

    private final Packages mPackages;
    private final Verifier mVerifier;
    private final File mFile; // null: transient (standalone tools)
    private final Scheduler mScheduler;
    private final Map<String, Record> mRecords = new TreeMap<>(); // guarded by this
    private final Set<String> mQueued = new LinkedHashSet<>(); // guarded by this
    private boolean mLoaded; // guarded by this
    private boolean mStarted; // guarded by this

    public DomainVerifications(Packages packages, Verifier verifier, File file, Scheduler scheduler) {
        mPackages = java.util.Objects.requireNonNull(packages);
        mVerifier = java.util.Objects.requireNonNull(verifier);
        mFile = file;
        mScheduler = scheduler;
    }

    /** One daemon thread for every package's verification, created on first use. */
    public static Scheduler daemonScheduler() {
        return new Scheduler() {
            private ScheduledExecutorService mExecutor;

            @Override public synchronized void schedule(Runnable task, long delaySeconds) {
                if (mExecutor == null) {
                    ScheduledThreadPoolExecutor executor = new ScheduledThreadPoolExecutor(1, runnable -> {
                        Thread thread = new Thread(runnable, "gesher-app-links");
                        thread.setDaemon(true);
                        return thread;
                    });
                    executor.setRemoveOnCancelPolicy(true);
                    mExecutor = executor;
                }
                mExecutor.schedule(task, delaySeconds, TimeUnit.SECONDS);
            }
        };
    }

    // ---- Lifecycle -------------------------------------------------------------------

    /** Loads the durable state and reconciles every installed package in the background. */
    public void start() {
        Set<String> installed = new TreeSet<>(mPackages.installed());
        synchronized (this) {
            load();
            mStarted = true;
            // Uninstalled while Gesher was not running (or before this state existed).
            if (mRecords.keySet().retainAll(installed)) persist();
        }
        for (String name : installed) enqueue(name, 0);
    }

    /** A completed install or update: reconcile and verify the new record. */
    public void packageChanged(String packageName) {
        enqueue(packageName, 0);
    }

    /** A completed uninstall: the package's verification and user choices are revoked. */
    public synchronized void packageRemoved(String packageName) {
        load();
        if (mPackages.current(packageName) != null) return; // reinstalled meanwhile
        if (mRecords.remove(packageName) != null) persist();
    }

    private synchronized void enqueue(String packageName, long delaySeconds) {
        // Background verification begins with start(); fixtures drive verify() directly.
        if (!mStarted || mScheduler == null || !mQueued.add(packageName)) return;
        try {
            mScheduler.schedule(() -> run(packageName), delaySeconds);
        } catch (RuntimeException failure) {
            mQueued.remove(packageName);
            System.err.println("gesher app-links: cannot schedule " + packageName + ": " + failure);
        }
    }

    // ---- Reconciliation --------------------------------------------------------------

    /**
     * Brings the record in line with the installed package. Returns null when the package
     * is not installed (and drops its state). Reads the APK outside this monitor.
     */
    private Record attach(String packageName) {
        Object code = mPackages.current(packageName);
        synchronized (this) {
            load();
            Record record = mRecords.get(packageName);
            if (code != null && record != null && record.code == code) return record;
        }
        Declared declared = code == null ? null : mPackages.declare(packageName);
        synchronized (this) {
            Object now = mPackages.current(packageName);
            Record record = mRecords.get(packageName);
            if (now == null) {
                if (record != null) {
                    mRecords.remove(packageName);
                    persist();
                }
                return null;
            }
            if (record != null && record.code == now) return record;
            // Replaced while it was read: the newer record's own job reconciles it.
            if (declared == null || declared.code != now) return null;
            reconcile(packageName, record, declared);
            persist();
            return mRecords.get(packageName);
        }
    }

    private void reconcile(String packageName, Record record, Declared declared) {
        boolean first = record == null;
        boolean update = !first && (record.code != null || record.version != declared.version);
        if (first) record = new Record(packageName, UUID.randomUUID());
        if (!record.signers.equals(declared.signers)) {
            // Another signer is another publisher: its predecessor's attestations and the
            // user's choices for it do not carry over.
            if (!first) {
                System.err.println("gesher app-links: " + packageName
                        + " signer changed; domain verification and selections reset");
            }
            record.states.clear();
            record.selected.clear();
            record.linkHandlingAllowed = true;
            update = true;
        }
        if (update) {
            // DomainVerificationInfo's identifier changes whenever the package is updated.
            record.id = UUID.randomUUID();
        }
        record.states.keySet().retainAll(declared.autoVerifyDomains);
        int count = 0;
        for (String domain : declared.autoVerifyDomains) {
            if (count++ >= MAX_VERIFIED_DOMAINS) break;
            record.states.putIfAbsent(domain, STATE_NO_RESPONSE);
        }
        record.selected.retainAll(declared.webDomains);
        record.web = declared.webDomains;
        record.signers = declared.signers;
        record.version = declared.version;
        record.code = declared.code;
        record.generation++;
        record.retries = 0;
        record.pending.clear();
        for (Map.Entry<String, Integer> entry : record.states.entrySet()) {
            // A new or updated record re-verifies every domain; a booted one retries the
            // domains that were never verified.
            if (first || update || entry.getValue() != STATE_SUCCESS) record.pending.add(entry.getKey());
        }
        if (record.signers.isEmpty() && !record.pending.isEmpty()) {
            System.err.println("gesher app-links: " + packageName
                    + " has no verified signer; its domains cannot be verified");
            record.pending.clear();
        }
        mRecords.put(packageName, record);
    }

    // ---- Verification ----------------------------------------------------------------

    private void run(String packageName) {
        synchronized (this) { mQueued.remove(packageName); }
        try {
            verify(packageName);
        } catch (RuntimeException failure) {
            System.err.println("gesher app-links: verification of " + packageName + " failed: " + failure);
        }
    }

    /** Reconciles the package and verifies its pending domains (the scheduler's task). */
    public void verify(String packageName) {
        Record record = attach(packageName);
        if (record == null) return;
        long generation;
        List<String> domains;
        List<String> signers;
        synchronized (this) {
            generation = record.generation;
            domains = new ArrayList<>(record.pending);
            signers = record.signers;
        }
        if (domains.isEmpty()) return;
        Map<String, Integer> results = new LinkedHashMap<>();
        for (String domain : domains) {
            int state;
            try {
                state = mVerifier.verify(domain, packageName, signers);
            } catch (RuntimeException failure) {
                System.err.println("gesher app-links: " + domain + " for " + packageName + ": " + failure);
                state = STATE_UNREACHABLE;
            }
            if (state != STATE_SUCCESS && state != STATE_NOT_GRANTED
                    && state != STATE_INVALID_RESPONSE) {
                state = STATE_UNREACHABLE;
            }
            results.put(domain, state);
        }
        boolean retry = false;
        long delay = 0;
        synchronized (this) {
            if (mRecords.get(packageName) != record || record.generation != generation) return;
            for (Map.Entry<String, Integer> result : results.entrySet()) {
                String domain = result.getKey();
                Integer previous = record.states.get(domain);
                if (previous == null) continue;
                record.pending.remove(domain);
                if (result.getValue() == STATE_UNREACHABLE) {
                    retry = true;
                    record.pending.add(domain);
                    // An unreachable host is no answer: a verification of this signer's
                    // package stays until the host answers otherwise.
                    if (previous == STATE_SUCCESS) continue;
                }
                record.states.put(domain, result.getValue());
            }
            if (retry && record.retries < RETRY_SECONDS.length) {
                delay = RETRY_SECONDS[record.retries++];
            } else {
                retry = false;
                if (record.pending.isEmpty()) record.retries = 0;
            }
            persist();
        }
        if (retry) enqueue(packageName, delay);
    }

    // ---- Queries ---------------------------------------------------------------------

    private static boolean matches(String domain, String host) {
        if (domain.startsWith("*.")) {
            String suffix = domain.substring(1); // ".example.com": subdomains only, as filters match
            return host.length() > suffix.length() && host.endsWith(suffix);
        }
        return domain.equals(host);
    }

    private static int level(Record record, String host) {
        if (!record.linkHandlingAllowed) return APPROVAL_NONE;
        for (Map.Entry<String, Integer> entry : record.states.entrySet()) {
            if (entry.getValue() == STATE_SUCCESS
                    && (entry.getKey().equals(host) || matches(entry.getKey(), host))) {
                return APPROVAL_VERIFIED;
            }
        }
        for (String domain : record.selected) {
            if (domain.equals(host) || matches(domain, host)) return APPROVAL_SELECTION;
        }
        return APPROVAL_NONE;
    }

    /**
     * The approval {@code packageName} has for {@code host} now. Cheap: never reads an APK
     * or the network; a record that is not yet reconciled with the installed package, or
     * state that is not yet loaded, has none.
     */
    public int approval(String packageName, String host) {
        if (packageName == null || host == null) return APPROVAL_NONE;
        Object code = mPackages.current(packageName);
        synchronized (this) {
            if (!mLoaded || code == null) return APPROVAL_NONE;
            Record record = mRecords.get(packageName);
            return record == null || record.code != code ? APPROVAL_NONE : level(record, host);
        }
    }

    /** The package's state, reconciled with its installed record; null if not installed. */
    public Snapshot snapshot(String packageName) {
        Record record = attach(packageName);
        if (record == null) return null;
        synchronized (this) {
            Map<String, Integer> user = new TreeMap<>();
            for (String domain : record.web) {
                Integer state = record.states.get(domain);
                user.put(domain, state != null && state == STATE_SUCCESS ? DOMAIN_STATE_VERIFIED
                        : record.selected.contains(domain) ? DOMAIN_STATE_SELECTED : DOMAIN_STATE_NONE);
            }
            return new Snapshot(record.id, packageName, record.linkHandlingAllowed,
                    new TreeMap<>(record.states), user);
        }
    }

    private List<Record> attachedRecords() {
        for (String name : mPackages.installed()) attach(name);
        List<Record> result = new ArrayList<>();
        synchronized (this) {
            for (Record record : mRecords.values()) {
                if (record.code != null && record.code == mPackages.current(record.packageName)) {
                    result.add(record);
                }
            }
        }
        return result;
    }

    /** Packages with domains to verify (queryValidVerificationPackageNames). */
    public List<String> verifiablePackages() {
        List<String> result = new ArrayList<>();
        for (Record record : attachedRecords()) {
            synchronized (this) { if (!record.states.isEmpty()) result.add(record.packageName); }
        }
        return result;
    }

    /** The approved handlers of {@code domain}: verified first, then the user's selection. */
    public List<Owner> owners(String domain) {
        List<Record> records = attachedRecords();
        List<Owner> verified = new ArrayList<>(), selected = new ArrayList<>();
        synchronized (this) {
            for (Record record : records) {
                int level = level(record, domain);
                if (level == APPROVAL_VERIFIED) verified.add(new Owner(record.packageName, false));
                else if (level == APPROVAL_SELECTION) selected.add(new Owner(record.packageName, true));
            }
        }
        verified.addAll(selected);
        return verified;
    }

    private Record byId(UUID id) {
        for (Record record : attachedRecords()) {
            synchronized (this) { if (record.id.equals(id)) return record; }
        }
        return null;
    }

    /** A verifier's result for some of the package's autoVerify domains. */
    public int setStatus(UUID id, Set<String> domains, int state) {
        Record record = byId(id);
        synchronized (this) {
            if (record == null || mRecords.get(record.packageName) != record) return ERROR_DOMAIN_SET_ID_INVALID;
            if (!record.states.keySet().containsAll(domains)) return ERROR_UNKNOWN_DOMAIN;
            for (String domain : domains) {
                record.states.put(domain, state);
                record.pending.remove(domain);
            }
            persist();
            return STATUS_OK;
        }
    }

    /** The user's choice to open {@code domains} in this package (or not). */
    public int setSelection(UUID id, Set<String> domains, boolean enabled) {
        Record record = byId(id);
        List<Record> others = attachedRecords();
        synchronized (this) {
            if (record == null || mRecords.get(record.packageName) != record) return ERROR_DOMAIN_SET_ID_INVALID;
            if (!record.web.containsAll(domains)) return ERROR_UNKNOWN_DOMAIN;
            if (enabled) {
                for (Record other : others) {
                    if (other == record) continue;
                    for (String domain : domains) {
                        // A domain another app has verified is not the user's to reassign
                        // here; they can turn that app's link handling off instead.
                        if (level(other, domain) == APPROVAL_VERIFIED) return ERROR_UNABLE_TO_APPROVE;
                    }
                }
                for (Record other : others) {
                    if (other != record) other.selected.removeAll(domains);
                }
                record.selected.addAll(domains);
            } else {
                record.selected.removeAll(domains);
            }
            persist();
            return STATUS_OK;
        }
    }

    /** Whether the package may open any of its links ("Open supported links"). */
    public boolean setLinkHandlingAllowed(String packageName, boolean allowed) {
        Record record = attach(packageName);
        if (record == null) return false;
        synchronized (this) {
            if (mRecords.get(packageName) != record) return false;
            record.linkHandlingAllowed = allowed;
            persist();
            return true;
        }
    }

    // ---- Persistence -----------------------------------------------------------------

    private void load() {
        if (mLoaded) return;
        mLoaded = true;
        if (mFile == null || !mFile.isFile()) return;
        try {
            Map<String, Record> read = read(mFile);
            mRecords.putAll(read);
        } catch (IOException | RuntimeException failure) {
            // Unreadable state grants nothing: every package verifies again.
            System.err.println("gesher app-links: ignoring unreadable " + mFile + ": " + failure);
            mRecords.clear();
        }
    }

    private static boolean token(String value) {
        if (value.isEmpty() || value.length() > 1024) return false;
        for (int i = 0; i < value.length(); i++) {
            char c = value.charAt(i);
            if (c <= ' ' || c > '~') return false;
        }
        return true;
    }

    private static Map<String, Record> read(File file) throws IOException {
        byte[] bytes;
        try (InputStream in = new FileInputStream(file)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buffer = new byte[8192];
            int count;
            while ((count = in.read(buffer)) > 0) {
                if (out.size() + count > MAX_FILE_BYTES) throw new IOException("too large");
                out.write(buffer, 0, count);
            }
            bytes = out.toByteArray();
        }
        String[] lines = new String(bytes, StandardCharsets.UTF_8).split("\n", -1);
        if (lines.length < 2 || !lines[0].equals(MAGIC) || !lines[lines.length - 1].isEmpty()) {
            throw new IOException("not a domain verification file");
        }
        Map<String, Record> result = new TreeMap<>();
        Record current = null;
        for (int i = 1; i < lines.length - 1; i++) {
            String[] fields = lines[i].split(" ", -1);
            for (String field : fields) if (!token(field)) throw new IOException("line " + (i + 1));
            switch (fields[0]) {
                case "package" -> {
                    if (fields.length != 6) throw new IOException("line " + (i + 1));
                    current = new Record(fields[1], UUID.fromString(fields[2]));
                    current.version = Long.parseLong(fields[3]);
                    current.linkHandlingAllowed = switch (fields[4]) {
                        case "1" -> true;
                        case "0" -> false;
                        default -> throw new IOException("line " + (i + 1));
                    };
                    current.signers = fields[5].equals("-") ? List.of()
                            : List.copyOf(new TreeSet<>(List.of(fields[5].split(","))));
                    if (result.put(current.packageName, current) != null) throw new IOException("duplicate");
                }
                case "verified" -> {
                    if (current == null || fields.length != 3) throw new IOException("line " + (i + 1));
                    int state = Integer.parseInt(fields[2]);
                    if (state != STATE_NO_RESPONSE && state != STATE_SUCCESS
                            && state < STATE_FIRST_VERIFIER_DEFINED) {
                        throw new IOException("line " + (i + 1));
                    }
                    current.states.put(fields[1], state);
                }
                case "selected" -> {
                    if (current == null || fields.length != 2) throw new IOException("line " + (i + 1));
                    current.selected.add(fields[1]);
                }
                default -> throw new IOException("line " + (i + 1));
            }
        }
        return result;
    }

    private void persist() {
        if (mFile == null) return;
        StringBuilder out = new StringBuilder(MAGIC).append('\n');
        for (Record record : mRecords.values()) {
            if (!record.persistent()) continue;
            out.append("package ").append(record.packageName).append(' ').append(record.id)
                    .append(' ').append(record.version).append(' ')
                    .append(record.linkHandlingAllowed ? '1' : '0').append(' ')
                    .append(record.signers.isEmpty() ? "-" : String.join(",", record.signers)).append('\n');
            for (Map.Entry<String, Integer> entry : record.states.entrySet()) {
                out.append("verified ").append(entry.getKey()).append(' ').append(entry.getValue()).append('\n');
            }
            for (String domain : record.selected) out.append("selected ").append(domain).append('\n');
        }
        File directory = mFile.getAbsoluteFile().getParentFile();
        File temporary = new File(directory, mFile.getName() + ".tmp");
        try {
            Files.createDirectories(directory.toPath());
            try (FileOutputStream stream = new FileOutputStream(temporary)) {
                stream.write(out.toString().getBytes(StandardCharsets.UTF_8));
                stream.getFD().sync();
            }
            Files.move(temporary.toPath(), mFile.toPath(), StandardCopyOption.REPLACE_EXISTING,
                    StandardCopyOption.ATOMIC_MOVE);
        } catch (IOException failure) {
            // The in-memory state stays authoritative for this boot; the next change retries.
            System.err.println("gesher app-links: cannot write " + mFile + ": " + failure);
            temporary.delete();
        }
    }

    /** For tests: the records that would be written, by package. */
    synchronized Map<String, String> describe() {
        Map<String, String> result = new HashMap<>();
        for (Record record : mRecords.values()) {
            result.put(record.packageName, record.id + " " + record.linkHandlingAllowed + " "
                    + record.signers + " " + record.states + " " + record.selected);
        }
        return result;
    }
}
