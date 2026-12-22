/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.os.IBinder;
import android.os.Parcel;
import android.os.RemoteException;
import android.os.SystemClock;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.NoSuchFileException;
import java.security.GeneralSecurityException;
import java.security.SecureRandom;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.Iterator;
import java.util.List;
import java.util.Map;

/**
 * {@code auth}'s side of keys that require user authentication (ADR 0102 sections 2 to 4):
 * the four {@link UserAuthKeys} transactions, authenticated by the calling uid, over the
 * Windows Hello root ({@link HelloKeyRoot}).
 *
 * <ul>
 * <li>ROOT answers the root (rootId and R), creating it when asked and none exists.
 * <li>REGISTER records a per-use operation of an auth-bound key and draws its handle (the
 *     {@code operationId} a CryptoObject carries). Nothing is released yet.
 * <li>REDEEM returns that operation's key encryption key once, only after a confirmation
 *     for that handle and caller ({@link #confirmed}), and forgets it.
 * <li>RELEASE returns a timeout key's key encryption key while a confirmation of a type the
 *     key allows, for the calling uid, is younger than the key's validity.
 * </ul>
 *
 * <p>A confirmation is a Windows Hello signature of the root's challenge that unwrapped
 * {@code r} ({@link HelloKeyRoot#unwrap}); nothing else releases a key. The key encryption
 * key is {@code HKDF(ECDH(r, E), rootId, info)} with the info of the package (checked
 * against the caller's uid), the key's id and its policy (checked against the confirmation),
 * so a process that lies about any of them derives a key that does not decrypt. {@code r}
 * stays in memory only while a timeout window of an app that confirmed can still be used:
 * the longest validity, among that app's timeout keys this service has seen at RELEASE,
 * that allows the confirmation's type; it is then wiped. Those validities are kept per
 * package and type in {@code data/system/keystore-auth-validity}, so a restart of the
 * system server does not forget them, and are forgotten when the package is removed or its
 * data is cleared ({@link #packageRemoved}). A confirmed handle not redeemed is dropped after
 * {@value #CONFIRMED_HANDLE_MS} ms, and every handle of a process when that process dies.
 *
 * <p>Step 3 of ADR 0102: no app calls these yet, and nothing calls {@link #confirmed} yet
 * (step 5 routes BiometricPrompt's {@code operationId} to the root's prompt).
 */
final class UserAuthReleases {
    /** What the transactions ask of the system server. */
    interface Host {
        /** Whether {@code packageName} is installed with {@code uid}. */
        boolean ownsPackage(int uid, String packageName);

        /** Runs {@code work} on the service's thread after {@code delayMs}. */
        void schedule(Runnable work, long delayMs);

        /**
         * The current authenticator id of the enrolled biometrics (ADR 0102 section 5), 0
         * when none: a key bound to enrollment with another id is invalid.
         */
        long authenticatorId();
    }

    /** A confirmed per-use handle is dropped this long after its confirmation. */
    static final long CONFIRMED_HANDLE_MS = 5 * 60 * 1000;
    /** Per-use operations a uid may have waiting; the oldest is dropped beyond this. */
    static final int MAX_OPERATIONS_PER_UID = 16;

    private static final String VALIDITY_HEADER = "gesher keystore auth validity v1";

    private final Host mHost;
    private final HelloKeyRoot mRoot;  // null: no root here (protected runtime, no natives)
    private final File mValidityFile;  // null: the validities seen are kept in memory only
    private final SecureRandom mRandom;

    private final Object mLock = new Object();
    /** Per-use operations by handle; mLock. */
    private final Map<Long, Operation> mOperations = new HashMap<>();
    /** Death watches of the processes that registered operations; mLock. */
    private final Map<IBinder, Client> mClients = new HashMap<>();
    /** Per uid: its confirmations; mLock. */
    private final Map<Integer, Confirmations> mConfirmations = new HashMap<>();
    /** Per package: its uid and its longest timeout validity seen, per type; mLock. */
    private final Map<String, Validity> mValidity = new HashMap<>();
    /**
     * The validity file exists but could not be read yet (mLock): it is read again, and
     * merged, before it is written; it is never replaced while it cannot be read.
     */
    private boolean mValidityUnread;
    /** Packages removed while the file could not be read: not taken back from it; mLock. */
    private final java.util.Set<String> mValidityForgotten = new java.util.HashSet<>();
    /** r while a timeout window can use it; mLock. */
    private byte[] mRootKey;
    private byte[] mRootKeyRootId;
    private long mRootKeyUntil;

    /** Without a file: the validities seen are forgotten with the process. */
    UserAuthReleases(Host host, HelloKeyRoot root) {
        this(host, root, null);
    }

    /** @param validityFile where the validities seen are kept, or null for memory only */
    UserAuthReleases(Host host, HelloKeyRoot root, File validityFile) {
        this(host, root, validityFile, new SecureRandom());
    }

    UserAuthReleases(Host host, HelloKeyRoot root, File validityFile, SecureRandom random) {
        mHost = java.util.Objects.requireNonNull(host);
        mRoot = root;
        mValidityFile = validityFile;
        mRandom = random;
        synchronized (mLock) {
            readValidityLocked();
        }
    }

    /** The root, or null where there is none. */
    HelloKeyRoot root() {
        return mRoot;
    }

    /** An answer: a status, and the bytes or handle it carries when OK. */
    static final class Answer {
        final int status;
        final byte[] first;
        final byte[] second;
        final long handle;

        Answer(int status, byte[] first, byte[] second, long handle) {
            this.status = status;
            this.first = first;
            this.second = second;
            this.handle = handle;
        }

        static Answer of(int status) {
            return new Answer(status, null, null, 0);
        }
    }

    // --- the binder transactions --------------------------------------------------------------

    /**
     * A {@link UserAuthKeys} transaction from {@code uid}/{@code pid}; false for any other
     * code. A request that cannot be read is answered BAD_REQUEST; an unexpected failure
     * while serving one is logged as an internal error and answered UNAVAILABLE.
     */
    boolean onTransaction(int code, Parcel data, Parcel reply, int uid, int pid) {
        if (code < UserAuthKeys.ROOT || code > UserAuthKeys.RELEASE) return false;
        data.enforceInterface(UserAuthKeys.DESCRIPTOR);
        java.util.function.Supplier<Answer> call = null;
        Answer answer;
        try {
            switch (code) {
                case UserAuthKeys.ROOT: {
                    boolean create = data.readInt() != 0;
                    IBinder client = data.readStrongBinder();
                    data.enforceNoDataAvail();
                    call = () -> root(uid, pid, create, client);
                    break;
                }
                case UserAuthKeys.REGISTER: {
                    IBinder client = data.readStrongBinder();
                    String packageName = data.readString();
                    byte[] keyId = data.createByteArray();
                    byte[] policy = data.createByteArray();
                    byte[] ephemeral = data.createByteArray();
                    byte[] rootId = data.createByteArray();
                    data.enforceNoDataAvail();
                    call = () -> register(uid, client, packageName, keyId, policy, ephemeral,
                            rootId);
                    break;
                }
                case UserAuthKeys.REDEEM: {
                    long handle = data.readLong();
                    data.enforceNoDataAvail();
                    call = () -> redeem(uid, handle);
                    break;
                }
                default: {
                    String packageName = data.readString();
                    byte[] keyId = data.createByteArray();
                    byte[] policy = data.createByteArray();
                    byte[] ephemeral = data.createByteArray();
                    byte[] rootId = data.createByteArray();
                    data.enforceNoDataAvail();
                    call = () -> release(uid, packageName, keyId, policy, ephemeral, rootId);
                    break;
                }
            }
            answer = null;
        } catch (RuntimeException malformed) {
            // A short or overlong Parcel; nothing was recorded.
            SystemServer.log("auth: malformed user-auth key request " + code + ": "
                    + malformed.getClass().getName());
            answer = Answer.of(UserAuthKeys.BAD_REQUEST);
        }
        if (call != null) {
            try {
                answer = call.get();
            } catch (RuntimeException failed) {
                // Not the caller's fault: the request was well formed; it may ask again.
                SystemServer.log("auth: internal error in user-auth key request " + code + ": "
                        + failed);
                answer = Answer.of(UserAuthKeys.UNAVAILABLE);
            }
        }
        if (reply != null) {
            reply.writeNoException();
            reply.writeInt(answer.status);
            if (code == UserAuthKeys.REGISTER) {
                reply.writeLong(answer.handle);
            } else {
                reply.writeByteArray(answer.first);
                if (code == UserAuthKeys.ROOT) reply.writeByteArray(answer.second);
            }
        }
        if (answer.first != null && code != UserAuthKeys.ROOT) Arrays.fill(answer.first, (byte) 0);
        return true;
    }

    /** ROOT: the root, created first when {@code create} and none exists. */
    Answer root(int uid, int pid, boolean create, IBinder client) {
        if (mRoot == null) return Answer.of(UserAuthKeys.UNAVAILABLE);
        HelloKeyRoot.State state = create ? mRoot.ensure(pid, client) : mRoot.current();
        if (state.status != UserAuthKeys.OK) return Answer.of(state.status);
        return new Answer(UserAuthKeys.OK, state.rootId, state.publicKey, 0);
    }

    /** REGISTER: a per-use operation of the caller's key; its handle. */
    Answer register(int uid, IBinder client, String packageName, byte[] keyId, byte[] encodedPolicy,
            byte[] ephemeral, byte[] rootId) {
        Request request = request(uid, packageName, keyId, encodedPolicy, ephemeral, rootId);
        if (request == null || client == null || request.policy.seconds != 0) {
            return Answer.of(UserAuthKeys.BAD_REQUEST);
        }
        int current = checkRoot(request);
        if (current != UserAuthKeys.OK) return Answer.of(current);
        synchronized (mLock) {
            // Prune first: dropping this process's only operation also drops its watch.
            pruneLocked(uid);
            Client watch = mClients.get(client);
            if (watch == null) {
                watch = new Client(client);
                try {
                    client.linkToDeath(watch, 0);
                } catch (RemoteException dead) {
                    return Answer.of(UserAuthKeys.CANCELED);
                }
                mClients.put(client, watch);
            }
            long handle;
            do {
                handle = mRandom.nextLong();
            } while (handle == 0 || mOperations.containsKey(handle));
            mOperations.put(handle, new Operation(handle, uid, client, request,
                    SystemClock.elapsedRealtime()));
            return new Answer(UserAuthKeys.OK, null, null, handle);
        }
    }

    /** REDEEM: a confirmed operation's key encryption key, once. */
    Answer redeem(int uid, long handle) {
        long now = SystemClock.elapsedRealtime();
        synchronized (mLock) {
            Operation operation = mOperations.get(handle);
            // Another uid's handle is answered as an unknown one.
            if (operation == null || operation.uid != uid || operation.kek == null) {
                return Answer.of(UserAuthKeys.NOT_AUTHENTICATED);
            }
            if (now - operation.confirmedAt >= CONFIRMED_HANDLE_MS) {
                // Its expiry is due even if the delayed drop has not run yet.
                Arrays.fill(operation.kek, (byte) 0);
                operation.kek = null;
                removeLocked(operation);
                return Answer.of(UserAuthKeys.NOT_AUTHENTICATED);
            }
            removeLocked(operation);
            byte[] kek = operation.kek;
            operation.kek = null;
            return new Answer(UserAuthKeys.OK, kek, null, 0);
        }
    }

    /** RELEASE: a timeout key's key encryption key, inside a confirmation's window. */
    Answer release(int uid, String packageName, byte[] keyId, byte[] encodedPolicy,
            byte[] ephemeral, byte[] rootId) {
        Request request = request(uid, packageName, keyId, encodedPolicy, ephemeral, rootId);
        if (request == null || request.policy.seconds == 0) {
            return Answer.of(UserAuthKeys.BAD_REQUEST);
        }
        int current = checkRoot(request);
        long now = SystemClock.elapsedRealtime();
        byte[] rootKey;
        synchronized (mLock) {
            // Seen, so the next confirmation of this app keeps r for this key's window.
            learnLocked(uid, request);
            Confirmations confirmations = confirmationsLocked(uid);
            if (current != UserAuthKeys.OK) return Answer.of(current);
            if (!confirmations.within(request.policy, now) || !rootKeyUsableLocked(rootId, now)) {
                return Answer.of(UserAuthKeys.NOT_AUTHENTICATED);
            }
            rootKey = mRootKey.clone();
        }
        try {
            return new Answer(UserAuthKeys.OK, derive(rootKey, request), null, 0);
        } catch (GeneralSecurityException | RuntimeException failed) {
            // The request was checked already: not the caller's fault; it may ask again.
            SystemServer.log("auth: internal error in user-auth key request "
                    + UserAuthKeys.RELEASE + ": key not derived: " + failed.getClass().getName());
            return Answer.of(UserAuthKeys.UNAVAILABLE);
        } finally {
            Arrays.fill(rootKey, (byte) 0);
        }
    }

    // --- confirmations (ADR 0102 step 5 calls these) -----------------------------------------

    /** Whether {@code handle} is a per-use operation that {@code uid} registered, not redeemed. */
    boolean isOperation(int uid, long handle) {
        synchronized (mLock) {
            Operation operation = mOperations.get(handle);
            return operation != null && operation.uid == uid;
        }
    }

    /**
     * A confirmation of {@code type} ({@link UserAuthKeys#AUTH_BIOMETRIC_STRONG} or
     * {@link UserAuthKeys#AUTH_DEVICE_CREDENTIAL}) for {@code uid}, whose Windows Hello
     * signature unwrapped {@code rootKey} of the root {@code rootId}, for the per-use
     * operation {@code handle} (0: none). Opens {@code uid}'s timeout windows, keeps
     * {@code r} for the longest of them, and confirms the operation when its key allows the
     * type. {@code rootKey} is the caller's to wipe. Returns OK, or why the operation was not
     * confirmed (NOT_AUTHENTICATED: no such operation of uid's or a type its key does not
     * allow; INVALIDATED: the operation's root is not {@code rootId}).
     */
    int confirmed(int uid, int type, byte[] rootKey, byte[] rootId, long handle) {
        if (type != UserAuthKeys.AUTH_BIOMETRIC_STRONG
                && type != UserAuthKeys.AUTH_DEVICE_CREDENTIAL) {
            throw new IllegalArgumentException("confirmation type " + type);
        }
        long now = SystemClock.elapsedRealtime();
        final Operation operation;
        synchronized (mLock) {
            confirmationsLocked(uid).record(type, now);
            if (mValidityUnread) readValidityLocked();
            int longest = longestLocked(uid, type);
            if (longest > 0) keepRootKeyLocked(rootKey, rootId, now + longest * 1000L);
            if (handle == 0) return UserAuthKeys.OK;
            Operation candidate = mOperations.get(handle);
            if (candidate == null || candidate.uid != uid
                    || !candidate.request.policy.allows(type)) {
                return UserAuthKeys.NOT_AUTHENTICATED;
            }
            if (!Arrays.equals(candidate.request.rootId, rootId)) return UserAuthKeys.INVALIDATED;
            operation = candidate;
        }
        if (!enrollmentCurrent(operation.request.policy)) return UserAuthKeys.INVALIDATED;
        byte[] kek;
        try {
            kek = derive(rootKey, operation.request);
        } catch (GeneralSecurityException | RuntimeException failed) {
            SystemServer.log("auth: user-auth key not derived: " + failed.getClass().getName());
            return UserAuthKeys.NOT_AUTHENTICATED;
        }
        synchronized (mLock) {
            if (mOperations.get(handle) != operation) {  // its process died meanwhile
                Arrays.fill(kek, (byte) 0);
                return UserAuthKeys.NOT_AUTHENTICATED;
            }
            if (operation.kek != null) Arrays.fill(operation.kek, (byte) 0);
            operation.kek = kek;
            operation.confirmedAt = now;
        }
        mHost.schedule(() -> expire(operation, now), CONFIRMED_HANDLE_MS);
        return UserAuthKeys.OK;
    }

    /**
     * When {@code uid} last confirmed with a type in {@code types} (elapsed realtime), or -1
     * (BiometricManager.BIOMETRIC_NO_AUTHENTICATION).
     */
    long lastConfirmation(int uid, int types) {
        synchronized (mLock) {
            Confirmations confirmations = mConfirmations.get(uid);
            return confirmations == null ? -1 : confirmations.last(types);
        }
    }

    // --- state ---------------------------------------------------------------------------------

    /** A checked request: the caller's package, a key id, a policy, a P-256 E, a rootId. */
    private static final class Request {
        final String packageName;
        final byte[] keyId;
        final UserAuthKeys.Policy policy;
        final byte[] ephemeral;
        final byte[] rootId;

        Request(String packageName, byte[] keyId, UserAuthKeys.Policy policy, byte[] ephemeral,
                byte[] rootId) {
            this.packageName = packageName;
            this.keyId = keyId;
            this.policy = policy;
            this.ephemeral = ephemeral;
            this.rootId = rootId;
        }
    }

    private Request request(int uid, String packageName, byte[] keyId, byte[] encodedPolicy,
            byte[] ephemeral, byte[] rootId) {
        if (packageName == null || packageName.isEmpty() || keyId == null
                || keyId.length != UserAuthKeys.KEY_ID_BYTES || rootId == null
                || rootId.length != UserAuthKeys.ROOT_ID_BYTES) {
            return null;
        }
        UserAuthKeys.Policy policy;
        try {
            policy = UserAuthKeys.Policy.decode(encodedPolicy);
            UserAuthKeys.p256PublicKey(ephemeral);
            UserAuthKeys.info(packageName, keyId, policy);
        } catch (GeneralSecurityException | RuntimeException malformed) {
            return null;
        }
        if (!mHost.ownsPackage(uid, packageName)) {
            SystemServer.log("auth: user-auth key request for a package uid " + uid
                    + " does not own");
            return null;
        }
        return new Request(packageName, keyId.clone(), policy, ephemeral.clone(), rootId.clone());
    }

    /** Whether the request's root is the current root, checked without UI. */
    private int checkRoot(Request request) {
        if (mRoot == null) return UserAuthKeys.UNAVAILABLE;
        HelloKeyRoot.State state = mRoot.current();
        if (state.status == UserAuthKeys.NO_ROOT) return UserAuthKeys.INVALIDATED;
        if (state.status != UserAuthKeys.OK) return state.status;
        if (!Arrays.equals(state.rootId, request.rootId)) return UserAuthKeys.INVALIDATED;
        if (!enrollmentCurrent(request.policy)) return UserAuthKeys.INVALIDATED;
        return UserAuthKeys.OK;
    }

    /** A key bound to the enrolled biometrics is valid only with their current id. */
    private boolean enrollmentCurrent(UserAuthKeys.Policy policy) {
        if (!policy.bindsEnrollment()) return true;
        long current = mHost.authenticatorId();
        return current != 0 && current == policy.authenticatorId;
    }

    private static byte[] derive(byte[] rootKey, Request request) throws GeneralSecurityException {
        byte[] secret = UserAuthKeys.ecdh(rootKey, request.ephemeral);
        return UserAuthKeys.kek(secret, request.rootId,
                UserAuthKeys.info(request.packageName, request.keyId, request.policy));
    }

    /** One per-use operation. */
    private static final class Operation {
        final long handle;
        final int uid;
        final IBinder client;
        final Request request;
        final long registeredAt;
        byte[] kek;          // mLock: set by a confirmation, handed out once
        long confirmedAt;    // mLock: when kek was set (elapsed realtime)

        Operation(long handle, int uid, IBinder client, Request request, long registeredAt) {
            this.handle = handle;
            this.uid = uid;
            this.client = client;
            this.request = request;
            this.registeredAt = registeredAt;
        }
    }

    /** A process that registered operations: its death drops them. */
    private final class Client implements IBinder.DeathRecipient {
        final IBinder binder;

        Client(IBinder binder) {
            this.binder = binder;
        }

        @Override
        public void binderDied() {
            synchronized (mLock) {
                mClients.remove(binder);
                for (Iterator<Operation> it = mOperations.values().iterator(); it.hasNext(); ) {
                    Operation operation = it.next();
                    if (operation.client != binder) continue;
                    if (operation.kek != null) Arrays.fill(operation.kek, (byte) 0);
                    operation.kek = null;
                    it.remove();
                }
            }
        }
    }

    /** A uid's confirmations by type. */
    private static final class Confirmations {
        long biometricAt = -1;
        long credentialAt = -1;

        void record(int type, long now) {
            if (type == UserAuthKeys.AUTH_BIOMETRIC_STRONG) biometricAt = now;
            if (type == UserAuthKeys.AUTH_DEVICE_CREDENTIAL) credentialAt = now;
        }

        long last(int types) {
            long last = -1;
            if ((types & UserAuthKeys.AUTH_BIOMETRIC_STRONG) != 0) {
                last = Math.max(last, biometricAt);
            }
            if ((types & UserAuthKeys.AUTH_DEVICE_CREDENTIAL) != 0) {
                last = Math.max(last, credentialAt);
            }
            return last;
        }

        /** A confirmation of an allowed type no older than the policy's validity. */
        boolean within(UserAuthKeys.Policy policy, long now) {
            long at = last(policy.types);
            return at >= 0 && now - at <= policy.seconds * 1000L;
        }
    }

    // --- the validities seen ---------------------------------------------------------------

    /** A package's uid and its longest timeout validity seen, per authentication type. */
    private static final class Validity {
        int uid;
        int biometricSeconds;
        int credentialSeconds;

        Validity(int uid, int biometricSeconds, int credentialSeconds) {
            this.uid = uid;
            this.biometricSeconds = biometricSeconds;
            this.credentialSeconds = credentialSeconds;
        }
    }

    /** Records a timeout key's validity for its package; written when it grows. */
    private void learnLocked(int uid, Request request) {
        Validity validity = mValidity.get(request.packageName);
        boolean changed = false;
        if (validity == null) {
            validity = new Validity(uid, 0, 0);
            mValidity.put(request.packageName, validity);
            changed = true;
        } else if (validity.uid != uid) {  // the package was installed again under another uid
            validity.uid = uid;
            validity.biometricSeconds = 0;
            validity.credentialSeconds = 0;
            changed = true;
        }
        int seconds = request.policy.seconds;
        if (request.policy.allows(UserAuthKeys.AUTH_BIOMETRIC_STRONG)
                && seconds > validity.biometricSeconds) {
            validity.biometricSeconds = seconds;
            changed = true;
        }
        if (request.policy.allows(UserAuthKeys.AUTH_DEVICE_CREDENTIAL)
                && seconds > validity.credentialSeconds) {
            validity.credentialSeconds = seconds;
            changed = true;
        }
        if (changed) writeValidityLocked();
    }

    /** The longest validity seen among {@code uid}'s timeout keys that allow {@code type}. */
    private int longestLocked(int uid, int type) {
        int longest = 0;
        for (Validity validity : mValidity.values()) {
            if (validity.uid != uid) continue;
            longest = Math.max(longest, type == UserAuthKeys.AUTH_BIOMETRIC_STRONG
                    ? validity.biometricSeconds : validity.credentialSeconds);
        }
        return longest;
    }

    /** The package is gone (uninstalled, or its data cleared): its validities with it. */
    void packageRemoved(String packageName) {
        synchronized (mLock) {
            boolean known = mValidity.remove(packageName) != null;
            if (mValidityUnread) {
                mValidityForgotten.add(packageName);
                known = true;  // the file may hold it
            }
            if (known) writeValidityLocked();
        }
    }

    /**
     * Reads the validities seen and merges them with those learned since (for the same uid,
     * the longer of each type; a package installed again under another uid, or removed,
     * since keeps what this process knows). A file that does not exist, or whose contents
     * can never be read (an unknown format, not UTF-8), starts from none and is replaced at
     * the next write. One that cannot be read now (any other I/O error) is marked unread:
     * it is read again at the next confirmation and before any write, and never replaced
     * until it has been read.
     */
    private void readValidityLocked() {
        if (mValidityFile == null) return;
        List<String> lines;
        try {
            lines = Files.readAllLines(mValidityFile.toPath(), StandardCharsets.UTF_8);
        } catch (NoSuchFileException none) {
            validityReadLocked();
            return;
        } catch (java.nio.charset.CharacterCodingException malformed) {
            SystemServer.log("auth: user-auth key validities not read: not UTF-8");
            validityReadLocked();
            return;
        } catch (IOException | RuntimeException unreadable) {
            if (!mValidityUnread) {
                SystemServer.log("auth: user-auth key validities not read now: " + unreadable);
            }
            mValidityUnread = true;
            return;
        }
        if (lines.isEmpty() || !VALIDITY_HEADER.equals(lines.get(0))) {
            SystemServer.log("auth: user-auth key validities not read: unknown format");
            validityReadLocked();
            return;
        }
        for (String line : lines.subList(1, lines.size())) {
            String[] fields = line.split(" ", -1);
            try {
                if (fields.length != 4 || fields[3].isEmpty()) {
                    throw new NumberFormatException("fields");
                }
                int uid = Integer.parseInt(fields[0]);
                int biometric = Integer.parseInt(fields[1]);
                int credential = Integer.parseInt(fields[2]);
                if (biometric < 0 || credential < 0) throw new NumberFormatException("seconds");
                String packageName = fields[3];
                if (mValidityForgotten.contains(packageName)) continue;  // removed since
                Validity learned = mValidity.get(packageName);
                if (learned == null) {
                    mValidity.put(packageName, new Validity(uid, biometric, credential));
                } else if (learned.uid == uid) {  // learned since: the longer of the two
                    learned.biometricSeconds = Math.max(learned.biometricSeconds, biometric);
                    learned.credentialSeconds = Math.max(learned.credentialSeconds, credential);
                }  // else installed again under another uid since: the file's is stale
            } catch (NumberFormatException malformed) {
                SystemServer.log("auth: malformed user-auth key validity line skipped");
            }
        }
        if (mValidityUnread) SystemServer.log("auth: user-auth key validities read");
        validityReadLocked();
    }

    private void validityReadLocked() {
        mValidityUnread = false;
        mValidityForgotten.clear();
    }

    /** Writes the validities seen, atomically: {@code uid biometric credential package}. */
    private void writeValidityLocked() {
        if (mValidityFile == null) return;
        if (mValidityUnread) {
            readValidityLocked();
            if (mValidityUnread) {
                // Replacing it now would lose what it holds; the next write tries again.
                SystemServer.log(
                        "auth: user-auth key validities not written: the file is not read yet");
                return;
            }
        }
        StringBuilder text = new StringBuilder(VALIDITY_HEADER).append('\n');
        for (Map.Entry<String, Validity> entry : mValidity.entrySet()) {
            Validity validity = entry.getValue();
            text.append(validity.uid).append(' ').append(validity.biometricSeconds).append(' ')
                    .append(validity.credentialSeconds).append(' ').append(entry.getKey())
                    .append('\n');
        }
        try {
            HelloKeyRoot.atomicWrite(mValidityFile, new byte[0],
                    text.toString().getBytes(StandardCharsets.UTF_8));
        } catch (IOException e) {
            SystemServer.log("auth: user-auth key validities not written: " + e);
        }
    }

    private Confirmations confirmationsLocked(int uid) {
        Confirmations confirmations = mConfirmations.get(uid);
        if (confirmations == null) {
            confirmations = new Confirmations();
            mConfirmations.put(uid, confirmations);
        }
        return confirmations;
    }

    /** Keeps r until {@code until} (or later, when already kept longer), then wipes it. */
    private void keepRootKeyLocked(byte[] rootKey, byte[] rootId, long until) {
        if (mRootKey != null && Arrays.equals(mRootKeyRootId, rootId)) {
            if (until <= mRootKeyUntil) return;
        } else {
            wipeRootKeyLocked();
            mRootKey = rootKey.clone();
            mRootKeyRootId = rootId.clone();
        }
        mRootKeyUntil = until;
        long delay = Math.max(0, until - SystemClock.elapsedRealtime());
        mHost.schedule(this::expireRootKey, delay);
    }

    private boolean rootKeyUsableLocked(byte[] rootId, long now) {
        if (mRootKey == null) return false;
        if (now - mRootKeyUntil > 0 || !Arrays.equals(mRootKeyRootId, rootId)) {
            wipeRootKeyLocked();
            return false;
        }
        return true;
    }

    private void expireRootKey() {
        synchronized (mLock) {
            if (mRootKey != null && SystemClock.elapsedRealtime() - mRootKeyUntil >= 0) {
                wipeRootKeyLocked();
            }
        }
    }

    private void wipeRootKeyLocked() {
        if (mRootKey != null) Arrays.fill(mRootKey, (byte) 0);
        mRootKey = null;
        mRootKeyRootId = null;
        mRootKeyUntil = 0;
    }

    /** Whether r is held now (for tests and diagnostics). */
    boolean holdsRootKey() {
        synchronized (mLock) {
            return mRootKey != null;
        }
    }

    /** Drops a confirmed operation whose latest confirmation is the one at {@code confirmedAt}. */
    private void expire(Operation operation, long confirmedAt) {
        synchronized (mLock) {
            if (mOperations.get(operation.handle) != operation || operation.kek == null
                    || operation.confirmedAt != confirmedAt) {
                return;  // redeemed, dropped, or confirmed again since: a later drop is due
            }
            Arrays.fill(operation.kek, (byte) 0);
            operation.kek = null;
            removeLocked(operation);
        }
    }

    /** Keeps {@code uid} below the limit of waiting operations by dropping its oldest. */
    private void pruneLocked(int uid) {
        List<Operation> own = new ArrayList<>();
        for (Operation operation : mOperations.values()) {
            if (operation.uid == uid) own.add(operation);
        }
        if (own.size() < MAX_OPERATIONS_PER_UID) return;
        own.sort((a, b) -> Long.compare(a.registeredAt, b.registeredAt));
        for (int i = 0; i <= own.size() - MAX_OPERATIONS_PER_UID; i++) {
            Operation oldest = own.get(i);
            if (oldest.kek != null) Arrays.fill(oldest.kek, (byte) 0);
            oldest.kek = null;
            removeLocked(oldest);
        }
    }

    /** Drops an operation, and its process's death watch with its last operation. */
    private void removeLocked(Operation operation) {
        mOperations.remove(operation.handle);
        for (Operation other : mOperations.values()) {
            if (other.client == operation.client) return;
        }
        Client watch = mClients.remove(operation.client);
        if (watch != null) operation.client.unlinkToDeath(watch, 0);
    }
}
