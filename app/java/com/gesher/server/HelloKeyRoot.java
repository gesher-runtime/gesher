/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.os.IBinder;
import android.os.RemoteException;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.AtomicMoveNotSupportedException;
import java.nio.file.FileAlreadyExistsException;
import java.nio.file.Files;
import java.nio.file.NoSuchFileException;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.security.GeneralSecurityException;
import java.security.KeyFactory;
import java.security.KeyPair;
import java.security.KeyPairGenerator;
import java.security.MessageDigest;
import java.security.SecureRandom;
import java.security.spec.ECGenParameterSpec;
import java.security.spec.X509EncodedKeySpec;
import java.util.Arrays;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CountDownLatch;
import java.util.function.BooleanSupplier;
import java.util.function.IntSupplier;
import java.util.function.LongConsumer;

import javax.crypto.AEADBadTagException;
import javax.crypto.Cipher;
import javax.crypto.spec.GCMParameterSpec;
import javax.crypto.spec.SecretKeySpec;

/**
 * The keystore's Windows Hello root (ADR 0102 decision 1): one Windows Hello key
 * ({@link WindowsHelloKeyBackend}) per Windows user, owned by the system server of the
 * desktop runtime, and its record {@code GKR1} in the system server's data directory, sealed
 * with DPAPI: the credential's name, {@code rootId} (SHA-256 of the credential's public key),
 * a random 32-byte challenge {@code c}, the P-256 public key {@code R}, and the P-256 private
 * key {@code r} encrypted with AES-256-GCM under {@code HKDF-SHA256(sig(c), "gesher root v1")}.
 *
 * <p>Only {@link #unwrap} (a Windows Hello prompt, {@code RequestSignAsync(c)}) yields
 * {@code r}; {@link #current} opens the credential without UI. {@link #ensure} creates the
 * root when none exists: a create and the first signature, both Windows Hello's prompts for
 * the requesting process's window. Before anything is wrapped, that signature must verify
 * as RSA PKCS#1 v1.5 SHA-256 against the credential's public key (deterministic, so every
 * later signature of {@code c} repeats it). Otherwise the credential is deleted, no
 * {@code GKR1} is written, {@value #STAGE_NOT_PKCS1} is logged with the Windows build, and the
 * refusal is remembered with that build: later requests are refused without a prompt until
 * the build changes, when one new attempt is made. A create or first signature that does
 * not succeed deletes the credential it was making (no UI), so that abandoned credentials
 * do not pile up in the user's Windows Hello container.
 *
 * <p>The root is lost when the credential is not found (a Windows Hello or PIN reset, a
 * cleared TPM), when its public key no longer hashes to {@code rootId}, when an unwrap's
 * signature no longer opens {@code r} ({@value #STAGE_UNWRAP_FAILED}), or when its record can
 * never be read (not GKR1, an unknown version or format, or a seal that fails DPAPI's
 * integrity check). Every key of that root is then permanently invalid, and the next
 * {@link #ensure} creates a new root. A root that cannot be checked now (the credential not
 * opened, the record's file not read, DPAPI unavailable or failing otherwise) is
 * UNAVAILABLE, tried again at the next call, and never replaced.
 *
 * <p>{@code NTE_BAD_KEY_STATE} ({@value #STAGE_BAD_KEY_STATE}) is what an administrator's
 * reset of a local Windows account's password leaves (the user's DPAPI and Windows Hello keys
 * no longer open), ADR 0102 section 1, maintainer decision 4. Only a local account of this
 * computer is ever declared lost on it: a domain account's DPAPI survives a reset (the
 * domain's DPAPI backup key, MS-BKRP), so there it is the domain's infrastructure failing
 * (a domain controller out of reach); and an Entra ID account's answer after a reset is not
 * measured yet. A domain, Entra ID or unknown account stays UNAVAILABLE, logged as
 * {@value #STAGE_BAD_KEY_STATE_NOT_LOCAL}. A local account's root is lost only when DPAPI
 * itself no longer opens the record and that is not of the moment: a fresh seal and open
 * with the user's current DPAPI key succeeds, and the same record failed in an earlier logon
 * session too ({@code keystore-root-bad-key-state} remembers the record's hash and the
 * session that first failed). Until then the root is UNAVAILABLE, nothing is cached as lost
 * and nothing is deleted. The kind of account and the logon session are read once per
 * process, never under the root's lock; a process Windows gave no logon session never
 * declares the record lost. When Windows Hello answers
 * {@code NTE_BAD_KEY_STATE} (opening the credential, an unwrap's signature), the record is
 * read again through DPAPI and the same rule decides; each of these is logged once per
 * process and record. A record DPAPI declared lost is copied aside as
 * {@code keystore-root.sealed.unreadable-} and its hash before the setup of a new root is
 * shown (earlier ones are kept; one that cannot be set aside, or a file that changed since,
 * shows no setup); its own file stays until the new root's record replaces it, so a setup
 * that ends without one, or a system server that dies during it, leaves it to be read again.
 * A lost credential whose name is known is deleted only once the new root exists.
 *
 * <p>When the user cancels the setup's Windows Hello dialog (its create or its first
 * signature ends {@code UserCanceled}), the decline is remembered
 * ({@value #STAGE_SETUP_DECLINED}, ADR 0102 section 1, maintainer decision 5): while no root
 * exists, {@link #ensure} answers DECLINED without a prompt, as a generation on a phone
 * without a secure lock screen fails, until {@link #offerSetupAgain} (an app opens Android's
 * screen-lock or biometric setup, which Gesher answers with Windows' sign-in options) lets
 * the next generation show the setup. A root that is made or found usable clears it.
 *
 * <p>Step 3 of ADR 0102: {@code auth}'s transactions ({@link UserAuthReleases}) use it; no
 * app calls them yet.
 */
final class HelloKeyRoot {
    /** Seals and opens the root's record: DPAPI in the system server. */
    interface Sealer {
        byte[] seal(byte[] plain) throws IOException;

        /**
         * The plain record. {@link Damaged} when the seal fails its integrity check or the
         * user's DPAPI key no longer opens it (it can never be opened); any other IOException
         * when it cannot be opened now.
         */
        byte[] open(byte[] sealed) throws IOException;
    }

    /**
     * What the DPAPI path asks of the Windows account before it declares a record that DPAPI
     * answers {@code NTE_BAD_KEY_STATE} for lost (ADR 0102 section 1, maintainer decision 4).
     * Asked once per process, never under the root's lock.
     */
    interface Account {
        /**
         * A local account of this computer (its SID in the computer's own account domain),
         * also one signed in with a Microsoft account: the only kind ever declared lost.
         */
        int LOCAL = 0;
        /** An Active Directory domain account: never declared lost. */
        int DOMAIN = 1;
        /** An Entra ID account (S-1-12-1-...): never declared lost (not measured yet). */
        int ENTRA = 2;
        /** It could not be told: never declared lost. */
        int UNKNOWN = -1;

        /** The Windows logon session the system server runs in; null when unknown. */
        String logonSession();

        /** The kind of the Windows user's account, from its SID and the local LSA only. */
        int kind();
    }

    /**
     * A sealed record that can never be opened: it fails its integrity check, or
     * ({@link #badKeyState}) the user's DPAPI key does not open it (which is lost only under
     * the rule of {@link HelloKeyRoot}'s description).
     */
    static final class Damaged extends IOException {
        private static final long serialVersionUID = 1L;
        /** NTE_BAD_KEY_STATE: the user's password was reset, or a domain is away. */
        final boolean badKeyState;

        Damaged(String message) {
            this(message, false);
        }

        Damaged(String message, boolean badKeyState) {
            super(message);
            this.badKeyState = badKeyState;
        }
    }

    /** The root as ROOT answers it: a {@link UserAuthKeys} status, rootId and R when OK. */
    static final class State {
        final int status;
        final byte[] rootId;
        final byte[] publicKey;

        State(int status, byte[] rootId, byte[] publicKey) {
            this.status = status;
            this.rootId = rootId;
            this.publicKey = publicKey;
        }

        static State of(int status) {
            return new State(status, null, null);
        }
    }

    /** How an unwrap ends: exactly once, on any thread, after {@link #unwrap} returned. */
    interface Unwrapped {
        /**
         * {@code rootKey} is {@code r} (PKCS#8) of the root {@code rootId} when {@code status}
         * is OK, else null; the receiver wipes it.
         */
        void onResult(int status, byte[] rootId, byte[] rootKey);
    }

    /** An unwrap that started ({@code status} OK, a completion follows), or why not. */
    static final class Unwrap {
        final int status;
        private final WindowsHelloKeyBackend.Operation mOperation;

        Unwrap(int status, WindowsHelloKeyBackend.Operation operation) {
            this.status = status;
            mOperation = operation;
        }

        /** Closes the prompt: the completion then reports CANCELED or what Windows had. */
        void cancel() {
            if (mOperation != null) mOperation.cancel();
        }
    }

    static final String CREDENTIAL_PREFIX = "Gesher keystore ";
    static final String STAGE_NOT_PKCS1 = "auth.hello-key.root-signature-not-pkcs1";
    static final String STAGE_UNWRAP_FAILED = "auth.hello-key.root-unwrap-failed";
    static final String STAGE_PUBLIC_KEY_UNREADABLE = "auth.hello-key.root-public-key-unreadable";
    /** The credential, its signature or the record's seal failed with NTE_BAD_KEY_STATE. */
    static final String STAGE_BAD_KEY_STATE = "auth.hello-key.root-bad-key-state";
    /** A record DPAPI answered NTE_BAD_KEY_STATE for, declared lost under its rule. */
    static final String STAGE_BAD_KEY_STATE_LOST = "auth.hello-key.root-bad-key-state-lost";
    /** NTE_BAD_KEY_STATE on an account that is not local: never lost, UNAVAILABLE. */
    static final String STAGE_BAD_KEY_STATE_NOT_LOCAL =
            "auth.hello-key.root-bad-key-state-not-local";
    /** The user canceled the setup's dialog: no setup is shown again until it is offered. */
    static final String STAGE_SETUP_DECLINED = "auth.hello-key.root-setup-declined";
    /**
     * NTE_BAD_KEY_STATE ("Key not valid for use in specified state"): what DPAPI answers for
     * data sealed before an administrator reset the Windows user's password (the old
     * password protected the user's DPAPI key), and what the Windows Hello key answers then.
     */
    static final int NTE_BAD_KEY_STATE = 0x8009000B;
    /** Requests that may wait for one creation besides the one that started it. */
    static final int MAX_CREATION_WAITERS = 8;
    /** Signing right after the create dialog closes may find the app not yet in front again. */
    static final int FOREGROUND_RETRIES = 10;
    static final long FOREGROUND_RETRY_MS = 100;

    private static final byte[] MAGIC = {'G', 'K', 'R', '1'};
    private static final int VERSION = 1;
    private static final int CHALLENGE_BYTES = 32;
    private static final int PROBE_BYTES = 16;
    private static final int NONCE_BYTES = 12;
    private static final int TAG_BITS = 128;
    private static final int MAX_RECORD_BYTES = 64 * 1024;
    private static final byte[] ROOT_INFO = "gesher root v1".getBytes(StandardCharsets.US_ASCII);

    private final WindowsHelloKeyBackend mKeys;
    private final BooleanSupplier mDeviceSecure;
    private final IntSupplier mWindowsBuild;
    private final File mFile;
    private final File mRefusalFile;
    private final File mDeclinedFile;
    private final File mBadKeyStateFile;
    private final Sealer mSealer;
    private final Account mAccount;
    private final SecureRandom mRandom;
    private final LongConsumer mSleepMs;
    /** Guards the one read of {@link #mIdentity}; never taken under {@link #mLock}. */
    private final Object mIdentityLock = new Object();
    /** The account's kind and logon session, read once per process (null: not yet). */
    private volatile Identity mIdentity;
    /** What {@link #logOnce} logged in this process. */
    private final Set<String> mLogged = ConcurrentHashMap.newKeySet();

    private final Object mLock = new Object();
    private boolean mLoaded;     // mLock: mRecord is the file's (not set while unreadable now)
    private Record mRecord;      // mLock: the GKR1 record, null without one (kept while
                                 // unreadable now, for the name of its credential)
    private Creation mCreation;  // mLock: the root being created
    private String mLostCredential;  // mLock: a lost root's credential, deleted after a new root
    private String mSetAside;    // mLock: the hash of the record DPAPI declared lost, if any,
                                 // kept until a new root's record replaces its file

    /**
     * @param keys Windows Hello keys
     * @param deviceSecure whether the user has Windows Hello set up
     *     ({@link DeviceCredential#available})
     * @param windowsBuild Windows' build number
     * @param file the GKR1 record
     * @param refusalFile where the build that refused a root is remembered
     * @param declinedFile where a setup the user canceled is remembered
     * @param account the Windows account, for a record DPAPI answers NTE_BAD_KEY_STATE for;
     *     {@code file}'s directory also holds {@code keystore-root-bad-key-state}, and
     *     {@code file}{@code .unreadable-}hash are records set aside
     */
    HelloKeyRoot(WindowsHelloKeyBackend keys, BooleanSupplier deviceSecure,
            IntSupplier windowsBuild, File file, File refusalFile, File declinedFile,
            Sealer sealer, Account account, SecureRandom random, LongConsumer sleepMs) {
        mKeys = java.util.Objects.requireNonNull(keys);
        mDeviceSecure = deviceSecure;
        mWindowsBuild = windowsBuild;
        mFile = file;
        mRefusalFile = refusalFile;
        mDeclinedFile = declinedFile;
        mBadKeyStateFile = new File(file.getAbsoluteFile().getParentFile(),
                "keystore-root-bad-key-state");
        mSealer = sealer;
        mAccount = account;
        mRandom = random;
        mSleepMs = sleepMs;
    }

    /**
     * The system server's root, or null where there is none: the protected runtime (its
     * private service identity has no Windows Hello container, ADR 0102 section 7) or a
     * runtime without the Windows Hello key natives. Asks Windows nothing.
     */
    static HelloKeyRoot system(DeviceCredential credential) {
        boolean protectedRuntime;
        try {
            protectedRuntime = ProtectedRuntime.enabled();
        } catch (UnsatisfiedLinkError unavailable) {
            protectedRuntime = true;  // the identity is unestablished, as DeviceCredential's
        }
        if (protectedRuntime) return null;
        WindowsHelloKeys keys = WindowsHelloKeys.create();
        if (keys == null) return null;
        File directory = new File(Device.dataDir(), "system");
        Dpapi dpapi = new Dpapi();
        return new HelloKeyRoot(keys, credential::available, WindowsHello::windowsBuild,
                new File(directory, "keystore-root.sealed"),
                new File(directory, "keystore-root-refused"),
                new File(directory, "keystore-root-declined"), dpapi, dpapi, new SecureRandom(),
                millis -> {
                    try {
                        Thread.sleep(millis);
                    } catch (InterruptedException interrupted) {
                        Thread.currentThread().interrupt();
                    }
                });
    }

    /**
     * Whether a root is usable or can be created now: Windows Hello is set up for the user,
     * KeyCredentialManager is supported, this Windows build has not refused a root, and the
     * user has not declined its setup (or a root exists all the same). Asks Windows
     * (IsSupportedAsync, and OpenAsync after a decline) but shows no UI.
     */
    boolean usableOrCreatable() {
        int creatable = creatable();
        if (creatable == UserAuthKeys.DECLINED) return current().status == UserAuthKeys.OK;
        return creatable == UserAuthKeys.OK;
    }

    /** Whether the user declined the setup and it has not been offered again since. */
    boolean setupDeclined() {
        return mDeclinedFile.exists();
    }

    /**
     * Forgets a setup the user declined, so that the next generation of an auth-bound key
     * shows the setup again: called when an app opens Android's screen-lock or biometric
     * setup (Windows' sign-in options here), the flow through which Android's apps send the
     * user to set up what their keys need. No prompt is shown now.
     */
    void offerSetupAgain() {
        clearDecline("offered again");
    }

    /** Forgets a remembered decline, if any ({@code why} is logged). */
    private void clearDecline(String why) {
        if (!mDeclinedFile.exists()) return;
        try {
            Files.deleteIfExists(mDeclinedFile.toPath());
            SystemServer.log("auth: Windows Hello root setup decline cleared: " + why);
        } catch (IOException e) {
            SystemServer.log("auth: Windows Hello root setup decline not cleared: " + e);
        }
    }

    /** The current root, without UI: OK with rootId and R, NO_ROOT, or UNAVAILABLE. */
    State current() {
        identity();
        Record record;
        synchronized (mLock) {
            record = loadLocked();
        }
        return verify(record);
    }

    /**
     * The current root, created first when there is none (ADR 0102 decision 1): Windows
     * Hello's prompts for the foreground window of {@code pid}. Blocks until the creation
     * ends; a request while another creation runs waits for that one (at most
     * {@value #MAX_CREATION_WAITERS} wait; more are UNAVAILABLE at once). {@code client}'s
     * death (null: none to watch) cancels a creation this call started; the requests that
     * waited for it are then UNAVAILABLE, and may ask again. A root that cannot be checked
     * now (UNAVAILABLE) is never replaced; a credential under a lost record's name is deleted
     * only after the new root is made (one whose name is not known stays). While the user's
     * decline of the setup is remembered and no root exists, DECLINED without a prompt; a
     * DPAPI that cannot seal and open now, or a record DPAPI declared lost that cannot be set
     * aside first ({@link #setAsideLocked}: a copy; its file stays until the new root's record
     * replaces it), is UNAVAILABLE without a prompt.
     */
    State ensure(int pid, IBinder client) {
        identity();
        while (true) {
            Record seen;
            synchronized (mLock) {
                seen = loadLocked();
            }
            State state = verify(seen);
            if (state.status != UserAuthKeys.NO_ROOT) return state;
            int refusal = creatable();
            if (refusal == UserAuthKeys.DECLINED) {
                SystemServer.log("auth: Windows Hello root setup was declined: not shown again"
                        + " until an app opens the screen-lock setup");
            }
            if (refusal != UserAuthKeys.OK) return State.of(refusal);
            if (!sealerWorksNow()) {
                // The record could not be written after the user's prompts: none is shown.
                SystemServer.log("auth: DPAPI cannot seal the Windows Hello root now:"
                        + " no setup is shown");
                return State.of(UserAuthKeys.UNAVAILABLE);
            }
            Creation creation;
            boolean start = false;
            synchronized (mLock) {
                if (mRecord != seen) continue;  // a creation finished meanwhile: check it
                creation = mCreation;
                if (creation == null) {
                    // A creation that ended meanwhile may have refused or been declined
                    // (both written before it ends): never a second prompt right after.
                    if (refusedOnThisBuild()) return State.of(UserAuthKeys.REFUSED);
                    if (setupDeclined()) return State.of(UserAuthKeys.DECLINED);
                    if (!setAsideBeforeSetupLocked()) return State.of(UserAuthKeys.UNAVAILABLE);
                    creation = new Creation(pid, client, newName());
                    mCreation = creation;
                    start = true;
                } else if (creation.waiters >= MAX_CREATION_WAITERS) {
                    SystemServer.log("auth: too many requests wait for the Windows Hello root");
                    return State.of(UserAuthKeys.UNAVAILABLE);
                } else {
                    creation.waiters++;
                }
            }
            if (!start) return creation.awaitAsWaiter();
            creation.start();
            return creation.await();
        }
    }

    /**
     * Sets aside the record DPAPI declared lost, if any, before the setup's prompts: one that
     * cannot be (its name taken by other bytes, the copy not written, or the file changed
     * since) would fail every generation after both prompts, so none is shown (false). The
     * declaration stays: the record's file is checked again before the new root replaces it.
     */
    private boolean setAsideBeforeSetupLocked() {
        if (mSetAside == null) return true;
        try {
            setAsideLocked(mSetAside);
            return true;
        } catch (IOException | RuntimeException failed) {
            SystemServer.log("auth: the lost Windows Hello root's record is not set aside: no"
                    + " setup is shown: " + failed);
            return false;
        }
    }

    /** Requests waiting for the creation running now, besides its starter (diagnostics). */
    int creationWaiters() {
        synchronized (mLock) {
            return mCreation == null ? 0 : mCreation.waiters;
        }
    }

    /**
     * Unwraps {@code r} behind Windows Hello's prompt ({@code RequestSignAsync(c)}) for the
     * foreground window of {@code pid}. OK: the prompt started and {@code done} follows;
     * otherwise {@code done} is never called (NO_ROOT, UNAVAILABLE).
     */
    Unwrap unwrap(int pid, Unwrapped done) {
        identity();
        Record record;
        synchronized (mLock) {
            record = loadLocked();
        }
        State state = verify(record);
        if (state.status != UserAuthKeys.OK) return new Unwrap(state.status, null);
        WindowsHelloKeyBackend.Operation operation;
        try {
            operation = mKeys.sign(pid, record.name, record.challenge.clone(),
                    result -> unwrapped(record, result, done));
        } catch (RuntimeException | OutOfMemoryError failed) {
            SystemServer.log("auth: Windows Hello root prompt did not start: " + failed);
            return new Unwrap(UserAuthKeys.UNAVAILABLE, null);
        }
        return new Unwrap(UserAuthKeys.OK, operation);
    }

    private void unwrapped(Record record, WindowsHelloKeyBackend.Result result, Unwrapped done) {
        if (!result.succeeded()) {
            if (result.status == WindowsHelloKeyBackend.NOT_FOUND) {
                SystemServer.log("auth: Windows Hello root not found: its keys are invalid");
                done.onResult(UserAuthKeys.NO_ROOT, null, null);
                return;
            }
            if (badKeyState(result)) {
                // The user's Windows Hello key does not sign: an administrator's password
                // reset, or a domain away for now. DPAPI's answer on the record decides.
                // Logged once per process and credential.
                logOnce("signature " + record.name,
                        STAGE_BAD_KEY_STATE + ": the root's signature");
                done.onResult(recheck(record), null, null);
                return;
            }
            SystemServer.log("auth: Windows Hello root prompt ended " + result);
            done.onResult(status(result.status), null, null);
            return;
        }
        byte[] signature = result.bytes;
        byte[] rootKey;
        try {
            rootKey = open(record, signature);
        } catch (AEADBadTagException changed) {
            // The signature of c is not the one r was wrapped with: the root is lost.
            SystemServer.log(STAGE_UNWRAP_FAILED + ": Windows build " + mWindowsBuild.getAsInt());
            lose(record);
            done.onResult(UserAuthKeys.NO_ROOT, null, null);
            return;
        } catch (GeneralSecurityException | RuntimeException failed) {
            SystemServer.log("auth: Windows Hello root not opened: " + failed);
            done.onResult(UserAuthKeys.UNAVAILABLE, null, null);
            return;
        } finally {
            Arrays.fill(signature, (byte) 0);
        }
        done.onResult(UserAuthKeys.OK, record.rootId.clone(), rootKey);
    }

    /** A lost root's record and credential are removed: they can never open r again. */
    private void lose(Record record) {
        synchronized (mLock) {
            if (mRecord != record) return;
            mRecord = null;
            try {
                Files.deleteIfExists(mFile.toPath());
            } catch (IOException e) {
                SystemServer.log("auth: lost Windows Hello root record not deleted: " + e);
            }
        }
        deleteCredential(record.name);
    }

    // --- the record ------------------------------------------------------------------------

    /**
     * A record that exists but cannot be read now (never cached, never replaced). A marker
     * compared by identity only: it holds no fields, so nothing can use it as key material.
     */
    private static final Record UNREADABLE_NOW = new Record("", null, null, null, null, null);

    /** One GKR1 record. */
    private static final class Record {
        final String name;
        final byte[] rootId;
        final byte[] challenge;
        final byte[] publicKey;
        final byte[] nonce;
        final byte[] wrapped;

        Record(String name, byte[] rootId, byte[] challenge, byte[] publicKey, byte[] nonce,
                byte[] wrapped) {
            this.name = name;
            this.rootId = rootId;
            this.challenge = challenge;
            this.publicKey = publicKey;
            this.nonce = nonce;
            this.wrapped = wrapped;
        }

        byte[] encode() throws IOException {
            ByteArrayOutputStream bytes = new ByteArrayOutputStream();
            DataOutputStream out = new DataOutputStream(bytes);
            out.writeInt(VERSION);
            out.writeUTF(name);
            out.write(rootId);
            out.write(challenge);
            out.writeShort(publicKey.length);
            out.write(publicKey);
            out.write(nonce);
            out.writeShort(wrapped.length);
            out.write(wrapped);
            out.flush();
            return bytes.toByteArray();
        }

        static Record decode(byte[] plain) throws IOException {
            DataInputStream in = new DataInputStream(new ByteArrayInputStream(plain));
            if (in.readInt() != VERSION) throw new IOException("unsupported GKR1 version");
            String name = in.readUTF();
            if (!name.startsWith(CREDENTIAL_PREFIX)
                    || name.length() > WindowsHelloKeyBackend.MAX_NAME_LENGTH) {
                throw new IOException("malformed GKR1 credential name");
            }
            byte[] rootId = read(in, UserAuthKeys.ROOT_ID_BYTES);
            byte[] challenge = read(in, CHALLENGE_BYTES);
            byte[] publicKey = read(in, in.readUnsignedShort());
            byte[] nonce = read(in, NONCE_BYTES);
            byte[] wrapped = read(in, in.readUnsignedShort());
            if (in.read() != -1) throw new IOException("trailing GKR1 bytes");
            return new Record(name, rootId, challenge, publicKey, nonce, wrapped);
        }

        private static byte[] read(DataInputStream in, int length) throws IOException {
            byte[] out = in.readNBytes(length);
            if (out.length != length) throw new java.io.EOFException();
            return out;
        }
    }

    /**
     * The record, read once it can be. A record that can never be read (not GKR1, an
     * unknown version or format, a seal that fails its integrity check) is a lost root: its
     * key cannot be recovered (logged; the next creation replaces the file). One that cannot
     * be read now (a file error, DPAPI unavailable or failing otherwise) is
     * {@link #UNREADABLE_NOW}: UNAVAILABLE, never replaced, and read again at the next call.
     * A seal DPAPI answers NTE_BAD_KEY_STATE for is {@link #badKeyStateLocked}'s to decide.
     */
    private Record loadLocked() {
        if (mLoaded) return mRecord;
        byte[] file;
        try {
            file = readRecordBytes(mFile.toPath());
        } catch (NoSuchFileException none) {
            mRecord = null;
            mLoaded = true;
            return null;
        } catch (IOException | RuntimeException | OutOfMemoryError failed) {
            SystemServer.log("auth: Windows Hello root record not read now: " + failed);
            return UNREADABLE_NOW;
        }
        if (file == null || file.length <= MAGIC.length
                || !Arrays.equals(MAGIC, Arrays.copyOf(file, MAGIC.length))) {
            return lostLocked("not a GKR1 record");
        }
        byte[] plain;
        try {
            plain = mSealer.open(Arrays.copyOfRange(file, MAGIC.length, file.length));
        } catch (Damaged damaged) {
            if (damaged.badKeyState) return badKeyStateLocked(file, damaged);
            return lostLocked("its seal is damaged (" + damaged.getMessage() + ")");
        } catch (IOException | RuntimeException | OutOfMemoryError failed) {
            SystemServer.log("auth: Windows Hello root record not opened now: " + failed);
            return UNREADABLE_NOW;
        }
        try {
            mRecord = Record.decode(plain);
        } catch (IOException | RuntimeException malformed) {
            return lostLocked(malformed.getClass().getName());
        } finally {
            Arrays.fill(plain, (byte) 0);
        }
        mLoaded = true;
        forgetBadKeyState();  // a failure seen earlier did not last
        return mRecord;
    }

    /**
     * A record DPAPI answered NTE_BAD_KEY_STATE for: lost only when all of these hold, else
     * {@link #UNREADABLE_NOW} (nothing cached, nothing deleted, asked again at the next call):
     * <ol>
     * <li>the account is a local account of this computer ({@link Account#LOCAL}): a domain
     *     account's DPAPI survives an administrator's reset (the domain's backup key), so
     *     there it is the domain failing for now; an Entra ID account is not measured yet;
     *     and an account that could not be told is never lost;
     * <li>Windows gave this process its logon session (without one, two failures cannot be
     *     told to be in two sign-ins);
     * <li>DPAPI seals and opens with the user's current key now (it is the record's key that
     *     no longer opens, not DPAPI that fails);
     * <li>the same record (its hash) already failed so in another logon session, remembered
     *     in {@code keystore-root-bad-key-state} (a failure of the moment ends within one, an
     *     administrator's reset does not).
     * </ol>
     * What it logs is logged once per process and record (its hash), not at every call.
     */
    private Record badKeyStateLocked(byte[] file, Damaged damaged) {
        String hash = hex(sha256(file));
        logOnce(hash + " seal", STAGE_BAD_KEY_STATE + ": the record's seal ("
                + damaged.getMessage() + ")");
        Identity identity = mIdentity;  // read before the lock was taken; never asked here
        int kind = identity == null ? Account.UNKNOWN : identity.kind;
        if (kind != Account.LOCAL) {
            logOnce(hash + " not local", STAGE_BAD_KEY_STATE_NOT_LOCAL + ": " + kindName(kind)
                    + " account, whose DPAPI an administrator's reset does not lose (or not"
                    + " known to): the Windows Hello root is unavailable, never lost");
            return UNREADABLE_NOW;
        }
        String session = identity.session;
        if (session == null) {
            logOnce(hash + " no session", "auth: Windows gave no logon session: the Windows"
                    + " Hello root is unavailable, never lost in this process");
            return UNREADABLE_NOW;
        }
        if (!sealerWorksNow()) {
            logOnce(hash + " probe", "auth: DPAPI does not seal and open now either: the"
                    + " Windows Hello root is unavailable, not lost");
            return UNREADABLE_NOW;
        }
        String[] seen = readBadKeyState();
        if (seen == null || !seen[0].equals(hash)) {
            rememberBadKeyState(hash, session);
            return UNREADABLE_NOW;
        }
        if (seen[1].equals(session)) {
            logOnce(hash + " this session", "auth: the Windows Hello root's record failed in"
                    + " this logon session only: unavailable, not lost");
            return UNREADABLE_NOW;
        }
        SystemServer.log(STAGE_BAD_KEY_STATE_LOST + ": failed since another logon session, a"
                + " local account: its keys are invalid");
        // Under this rule the record normally failed since this process started, so its
        // credential cannot be named; mRecord is set only when this process opened the same
        // file before (the remembered failure was then not forgotten).
        if (mRecord != null) mLostCredential = mRecord.name;
        mSetAside = hash;
        return lostLocked("its DPAPI key no longer opens it (" + damaged.getMessage() + ")");
    }

    /** Logs {@code message} the first time {@code key} is seen in this process. */
    private void logOnce(String key, String message) {
        if (mLogged.add(key)) SystemServer.log(message);
    }

    private static String kindName(int kind) {
        switch (kind) {
            case Account.DOMAIN:
                return "a domain";
            case Account.ENTRA:
                return "an Entra ID";
            default:
                return "an unknown";
        }
    }

    /** The Windows account's kind and the logon session, for the rest of this process. */
    private static final class Identity {
        final int kind;
        /** Null when Windows gave none: a record is then never declared lost. */
        final String session;

        Identity(int kind, String session) {
            this.kind = kind;
            this.session = session;
        }
    }

    /**
     * Reads the account's kind and the logon session once per process, never under
     * {@link #mLock} (under it, what was read before, or null). A session Windows does not
     * give is null for the rest of the process (never lost); a kind that is none of
     * {@link Account}'s, or that could not be read, is {@link Account#UNKNOWN} (never lost).
     */
    private Identity identity() {
        Identity known = mIdentity;
        if (known != null || Thread.holdsLock(mLock)) return known;
        synchronized (mIdentityLock) {
            if (mIdentity != null) return mIdentity;
            int kind = Account.UNKNOWN;
            String session = null;
            if (mAccount != null) {
                try {
                    kind = mAccount.kind();
                } catch (RuntimeException failed) {
                    SystemServer.log("auth: Windows account kind not read: " + failed);
                }
                try {
                    session = mAccount.logonSession();
                } catch (RuntimeException failed) {
                    SystemServer.log("auth: logon session not read: " + failed);
                }
            }
            if (kind != Account.LOCAL && kind != Account.DOMAIN && kind != Account.ENTRA) {
                kind = Account.UNKNOWN;
            }
            mIdentity = new Identity(kind, session == null || session.isEmpty() ? null : session);
            return mIdentity;
        }
    }

    /** {hash, session} from keystore-root-bad-key-state, or null. */
    private String[] readBadKeyState() {
        try {
            String text = new String(Files.readAllBytes(mBadKeyStateFile.toPath()),
                    StandardCharsets.US_ASCII).trim();
            String[] parts = text.split(" ", 2);
            return parts.length == 2 && !parts[1].isEmpty() ? parts : null;
        } catch (IOException | RuntimeException unreadable) {
            return null;
        }
    }

    private void rememberBadKeyState(String hash, String session) {
        logOnce(hash + " first", "auth: the Windows Hello root's record failed for the first"
                + " time in this logon session: unavailable, lost only if it fails in another");
        try {
            atomicWrite(mBadKeyStateFile, new byte[0],
                    (hash + " " + session + "\n").getBytes(StandardCharsets.US_ASCII));
        } catch (IOException e) {
            // Never remembered, never lost: the safe side.
            logOnce(hash + " not remembered",
                    "auth: Windows Hello root's NTE_BAD_KEY_STATE not remembered: " + e);
        }
    }

    /**
     * Forgets a remembered NTE_BAD_KEY_STATE: the record opens again, or a new root replaced
     * it. What {@link #logOnce} logged for the record it named (its hash) is logged again
     * should that record fail again in this process.
     */
    private void forgetBadKeyState() {
        String[] seen = mBadKeyStateFile.exists() ? readBadKeyState() : null;
        try {
            if (Files.deleteIfExists(mBadKeyStateFile.toPath())) {
                if (seen != null) mLogged.removeIf(key -> key.startsWith(seen[0] + " "));
                SystemServer.log("auth: the Windows Hello root's record opens again");
            }
        } catch (IOException e) {
            SystemServer.log("auth: Windows Hello root's NTE_BAD_KEY_STATE not forgotten: " + e);
        }
    }

    /** Whether DPAPI seals and opens a random probe now, with the user's current key. */
    private boolean sealerWorksNow() {
        byte[] probe = new byte[PROBE_BYTES];
        byte[] opened = null;
        try {
            mRandom.nextBytes(probe);
            byte[] sealed = mSealer.seal(probe);
            if (sealed == null || sealed.length == 0) return false;
            opened = mSealer.open(sealed);
            return Arrays.equals(opened, probe);
        } catch (IOException | RuntimeException failed) {
            SystemServer.log("auth: DPAPI's seal and open of a probe failed: " + failed);
            return false;
        } finally {
            if (opened != null) Arrays.fill(opened, (byte) 0);
        }
    }

    private static String hex(byte[] bytes) {
        StringBuilder out = new StringBuilder(bytes.length * 2);
        for (byte b : bytes) {
            out.append(Character.forDigit((b >> 4) & 0xf, 16))
                    .append(Character.forDigit(b & 0xf, 16));
        }
        return out.toString();
    }

    private Record lostLocked(String why) {
        SystemServer.log("auth: Windows Hello root record unreadable, treated as lost: " + why);
        mRecord = null;
        mLoaded = true;
        return null;
    }

    /**
     * Copies the record DPAPI declared lost ({@code hash}, its SHA-256 in hex) aside, to
     * {@code keystore-root.sealed.unreadable-} and the hash's first 16 digits, before a new root
     * replaces it: should the declaration have been wrong, its bytes are still there. The
     * record's own file is never moved: it stays until {@link #write} replaces it with the new
     * root's record, so a setup that ends without one, or a system server that dies during it,
     * leaves it where the next system server reads it again under the rule of
     * {@link #badKeyStateLocked}, and another system server's write never removes the only
     * copy. The copy goes through a synced temporary file in the same directory to a free name
     * (never replacing); records set aside earlier are kept (another name), and one already kept
     * under this name with the same bytes is enough. Throws when it cannot. A file that no
     * longer holds that record (another hash, or more than {@value #MAX_RECORD_BYTES} bytes,
     * which the record declared lost never was: written since) is not copied under its name: it
     * is kept where it is, the declaration and the lost credential's name are forgotten, the
     * file is read again at the next call, and this throws. Neither file is read past
     * {@value #MAX_RECORD_BYTES}.
     */
    private void setAsideLocked(String hash) throws IOException {
        byte[] current = lostRecordLocked(hash);
        if (current == null) return;  // nothing to keep
        File target = setAsideFile(hash);
        if (target.exists()) {
            keptAlready(target, current);
            return;
        }
        Path temporary = Files.createTempFile(target.getAbsoluteFile().getParentFile().toPath(),
                target.getName() + ".", ".tmp");
        try {
            try (FileOutputStream stream = new FileOutputStream(temporary.toFile())) {
                stream.write(current);
                stream.getFD().sync();
            }
            try {
                Files.move(temporary, target.toPath());  // never replaces
            } catch (FileAlreadyExistsException meanwhile) {
                keptAlready(target, current);  // another system server's copy
                return;
            }
            SystemServer.log("auth: the lost Windows Hello root's record is kept as "
                    + target.getName());
        } finally {
            Files.deleteIfExists(temporary);
        }
    }

    /**
     * The record's file while it still holds the record declared lost ({@code hash}), or null
     * when there is no file. A file that holds something else (written since) forgets the
     * declaration and the lost credential's name, is read again at the next call, and throws.
     */
    private byte[] lostRecordLocked(String hash) throws IOException {
        byte[] current;
        try {
            current = readRecordBytes(mFile.toPath());
        } catch (NoSuchFileException gone) {
            return null;
        }
        if (current == null || !hex(sha256(current)).equals(hash)) {
            mSetAside = null;
            mLostCredential = null;
            mRecord = null;
            mLoaded = false;
            throw new IOException("the root's record changed since it was declared lost");
        }
        return current;
    }

    /** Throws unless {@code target}, which exists, holds {@code record}'s bytes. */
    private static void keptAlready(File target, byte[] record) throws IOException {
        byte[] kept = target.isFile() ? readRecordBytes(target.toPath()) : null;
        if (!Arrays.equals(kept, record)) {
            throw new IOException(target.getName() + " holds something else");
        }
        SystemServer.log("auth: the lost Windows Hello root's record is already kept as "
                + target.getName());
    }

    /** Where the record DPAPI declared lost ({@code hash}, its SHA-256 in hex) is set aside. */
    private File setAsideFile(String hash) {
        return new File(mFile.getPath() + ".unreadable-" + hash.substring(0, 16));
    }

    /**
     * {@code path}'s bytes, or null when it holds more than {@value #MAX_RECORD_BYTES} (never
     * read further, so a file grown meanwhile is bounded too).
     */
    private static byte[] readRecordBytes(Path path) throws IOException {
        try (InputStream in = Files.newInputStream(path)) {
            byte[] bytes = in.readNBytes(MAX_RECORD_BYTES + 1);
            return bytes.length > MAX_RECORD_BYTES ? null : bytes;
        }
    }

    private void write(Record record) throws IOException {
        byte[] plain = record.encode();
        byte[] sealed;
        try {
            sealed = mSealer.seal(plain);
        } finally {
            Arrays.fill(plain, (byte) 0);
        }
        if (sealed == null || sealed.length == 0) throw new IOException("empty GKR1 seal");
        atomicWrite(mFile, MAGIC, sealed);
    }

    /** Writes {@code head} then {@code body} to {@code file} through a synced temporary file. */
    static void atomicWrite(File file, byte[] head, byte[] body) throws IOException {
        File directory = file.getParentFile();
        if (directory != null && !directory.isDirectory() && !directory.mkdirs()) {
            throw new IOException("cannot create " + directory);
        }
        File temporary = new File(file.getPath() + ".tmp");
        boolean committed = false;
        try {
            try (FileOutputStream stream = new FileOutputStream(temporary)) {
                stream.write(head);
                stream.write(body);
                stream.getFD().sync();
            }
            try {
                Files.move(temporary.toPath(), file.toPath(), StandardCopyOption.ATOMIC_MOVE,
                        StandardCopyOption.REPLACE_EXISTING);
            } catch (AtomicMoveNotSupportedException e) {
                Files.move(temporary.toPath(), file.toPath(), StandardCopyOption.REPLACE_EXISTING);
            }
            committed = true;
        } finally {
            if (!committed) Files.deleteIfExists(temporary.toPath());
        }
    }

    /** Checks the record's credential without UI. */
    private State verify(Record record) {
        if (record == null) return State.of(UserAuthKeys.NO_ROOT);
        if (record == UNREADABLE_NOW) return State.of(UserAuthKeys.UNAVAILABLE);
        WindowsHelloKeyBackend.Result opened;
        try {
            opened = mKeys.open(record.name);
        } catch (RuntimeException failed) {
            SystemServer.log("auth: Windows Hello root not opened: " + failed);
            return State.of(UserAuthKeys.UNAVAILABLE);
        }
        if (opened.status == WindowsHelloKeyBackend.NOT_FOUND) {
            SystemServer.log("auth: Windows Hello root not found: its keys are invalid");
            return State.of(UserAuthKeys.NO_ROOT);
        }
        if (badKeyState(opened)) {
            // An administrator's password reset, or a domain away for now: DPAPI's answer on
            // the record decides. Logged once per process and credential.
            logOnce("credential " + record.name, STAGE_BAD_KEY_STATE + ": the root's credential");
            return State.of(recheck(record));
        }
        if (!opened.succeeded()) return State.of(UserAuthKeys.UNAVAILABLE);
        if (!Arrays.equals(sha256(opened.bytes), record.rootId)) {
            SystemServer.log("auth: Windows Hello root's public key changed: its keys are invalid");
            synchronized (mLock) {
                // Deleted once a new root exists (it may refuse that; nothing depends on it).
                if (mRecord == record) mLostCredential = record.name;
            }
            return State.of(UserAuthKeys.NO_ROOT);
        }
        clearDecline("a root exists");
        return new State(UserAuthKeys.OK, record.rootId.clone(), record.publicKey.clone());
    }

    /**
     * After Windows Hello answered NTE_BAD_KEY_STATE for {@code record}: its file is read
     * again through DPAPI (nothing cached), whose rule decides (the class description). NO_ROOT
     * when DPAPI's answer makes the record lost; UNAVAILABLE otherwise, also when DPAPI opens
     * it (Windows Hello failing for the moment) or another record replaced it meanwhile.
     */
    private int recheck(Record record) {
        identity();
        synchronized (mLock) {
            if (mRecord != record) return UserAuthKeys.UNAVAILABLE;
            mLoaded = false;
            Record again = loadLocked();
            if (again == null) return UserAuthKeys.NO_ROOT;
            if (again != UNREADABLE_NOW) {
                logOnce("opens " + record.name, "auth: DPAPI still opens the Windows Hello"
                        + " root's record: not lost; Windows Hello is unavailable for now");
            }
            return UserAuthKeys.UNAVAILABLE;
        }
    }

    // --- creation --------------------------------------------------------------------------

    /** A Windows Hello key call that failed with NTE_BAD_KEY_STATE. */
    private static boolean badKeyState(WindowsHelloKeyBackend.Result result) {
        return !result.succeeded() && result.hresult == NTE_BAD_KEY_STATE;
    }

    /** Why no root can be created now, or OK. */
    private int creatable() {
        if (!mDeviceSecure.getAsBoolean()) return UserAuthKeys.UNAVAILABLE;
        if (refusedOnThisBuild()) return UserAuthKeys.REFUSED;
        if (setupDeclined()) return UserAuthKeys.DECLINED;
        int supported;
        try {
            supported = mKeys.supported();
        } catch (RuntimeException failed) {
            supported = WindowsHelloKeyBackend.FAILED;
        }
        return supported == WindowsHelloKeyBackend.SUPPORTED ? UserAuthKeys.OK
                : UserAuthKeys.UNAVAILABLE;
    }

    private boolean refusedOnThisBuild() {
        if (!mRefusalFile.exists()) return false;
        try {
            String text = new String(Files.readAllBytes(mRefusalFile.toPath()),
                    StandardCharsets.US_ASCII).trim();
            return Integer.parseInt(text) == mWindowsBuild.getAsInt();
        } catch (IOException | NumberFormatException unreadable) {
            return false;  // one new attempt; a refusal is written again if it fails again
        }
    }

    private void rememberRefusal(int build) {
        try {
            atomicWrite(mRefusalFile, new byte[0],
                    (build + "\n").getBytes(StandardCharsets.US_ASCII));
        } catch (IOException e) {
            SystemServer.log("auth: Windows Hello root refusal not remembered: " + e);
        }
    }

    private void rememberDecline() {
        SystemServer.log(STAGE_SETUP_DECLINED);
        try {
            atomicWrite(mDeclinedFile, new byte[0],
                    "declined\n".getBytes(StandardCharsets.US_ASCII));
        } catch (IOException e) {
            SystemServer.log("auth: Windows Hello root setup decline not remembered: " + e);
        }
    }

    private String newName() {
        byte[] id = new byte[8];
        mRandom.nextBytes(id);
        StringBuilder name = new StringBuilder(CREDENTIAL_PREFIX);
        for (byte b : id) name.append(Character.forDigit((b >> 4) & 0xf, 16))
                .append(Character.forDigit(b & 0xf, 16));
        return name.toString();
    }

    private void deleteCredential(String name) {
        try {
            WindowsHelloKeyBackend.Result deleted = mKeys.delete(name);
            if (!deleted.succeeded()) {
                SystemServer.log("auth: Windows Hello credential not deleted: " + deleted);
            }
        } catch (RuntimeException failed) {
            SystemServer.log("auth: Windows Hello credential not deleted: " + failed);
        }
    }

    /** One root being created: the create, then the first signature, then GKR1. */
    private final class Creation implements IBinder.DeathRecipient {
        final int pid;
        final IBinder client;
        final String name;
        private final CountDownLatch mDone = new CountDownLatch(1);
        private State mResult;                               // before mDone
        private WindowsHelloKeyBackend.Operation mOperation; // guarded by this
        private boolean mCanceled;                           // guarded by this: client died
        private boolean mLinked;                             // guarded by this
        private boolean mFinished;                           // guarded by this
        int waiters;                                         // mLock: besides the starter

        Creation(int pid, IBinder client, String name) {
            this.pid = pid;
            this.client = client;
            this.name = name;
        }

        /** Starts the create; whatever escapes it still ends the creation. */
        void start() {
            boolean ended = false;
            try {
                begin();
                ended = true;
            } finally {
                if (!ended) abandoned();
            }
        }

        private void begin() {
            if (client != null) {
                try {
                    client.linkToDeath(this, 0);
                    synchronized (this) {
                        mLinked = true;
                    }
                } catch (RemoteException dead) {
                    synchronized (this) {
                        mCanceled = true;
                    }
                    finish(State.of(UserAuthKeys.CANCELED));
                    return;
                }
                if (canceled()) {  // it died right after the link: no prompt
                    finish(State.of(UserAuthKeys.CANCELED));
                    return;
                }
            }
            SystemServer.log("auth: creating the Windows Hello root for pid " + pid);
            WindowsHelloKeyBackend.Operation operation;
            try {
                operation = mKeys.create(pid, name, false, this::created);
            } catch (RuntimeException | OutOfMemoryError failed) {
                // The backend closed its dialog and reports nothing.
                SystemServer.log("auth: Windows Hello root creation did not start: " + failed);
                deleteCredential(name);
                finish(State.of(UserAuthKeys.UNAVAILABLE));
                return;
            }
            started(operation);
        }

        /** Installs the running operation; cancels it at once when canceled meanwhile. */
        private void started(WindowsHelloKeyBackend.Operation operation) {
            boolean canceled;
            synchronized (this) {
                mOperation = operation;
                canceled = mCanceled;
            }
            if (canceled) operation.cancel();
        }

        @Override
        public void binderDied() {
            WindowsHelloKeyBackend.Operation operation;
            synchronized (this) {
                mCanceled = true;
                operation = mOperation;
            }
            SystemServer.log("auth: Windows Hello root creation canceled: its client died");
            if (operation != null) operation.cancel();
        }

        private synchronized boolean canceled() {
            return mCanceled;
        }

        private synchronized boolean finished() {
            return mFinished;
        }

        /**
         * Whether the user canceled the setup's dialog (Windows' UserCanceled), not the
         * creating process's death, which cancels the dialog for it.
         */
        private boolean declined(WindowsHelloKeyBackend.Result result) {
            return result.status == WindowsHelloKeyBackend.USER_CANCELED && !canceled();
        }

        /**
         * A completion that ended without an outcome (an Error, or a failure not handled
         * where it happened): UNAVAILABLE, and the credential it was making deleted unless the
         * record already names it, so that no creation is left running.
         */
        private void abandoned() {
            try {
                SystemServer.log("auth: Windows Hello root creation ended without an outcome");
                boolean recorded;
                synchronized (mLock) {
                    recorded = mRecord != null && mRecord.name.equals(name);
                }
                if (!recorded) deleteCredential(name);
            } finally {
                finish(State.of(UserAuthKeys.UNAVAILABLE));
            }
        }

        private void created(WindowsHelloKeyBackend.Result result) {
            boolean ended = false;
            try {
                onCreated(result);
                ended = true;
            } finally {
                if (!ended) abandoned();
            }
        }

        private void onCreated(WindowsHelloKeyBackend.Result result) {
            if (finished()) {
                // A completion after the creation ended (its start failed): nothing follows,
                // and a credential it made is no one's.
                SystemServer.log("auth: Windows Hello root creation completed after it ended");
                if (result.succeeded()) deleteCredential(name);
                return;
            }
            if (!result.succeeded()) {
                SystemServer.log("auth: Windows Hello root not created: " + result);
                // NOT_FOREGROUND showed nothing; ALREADY_EXISTS is not this creation's.
                if (result.status != WindowsHelloKeyBackend.NOT_FOREGROUND
                        && result.status != WindowsHelloKeyBackend.ALREADY_EXISTS) {
                    deleteCredential(name);
                }
                if (declined(result)) rememberDecline();
                finish(State.of(canceled() ? UserAuthKeys.CANCELED : status(result.status)));
                return;
            }
            if (!isRsaPublicKey(result.bytes)) {
                // Not a refusal of this Windows build: nothing was learned about its signatures.
                SystemServer.log(STAGE_PUBLIC_KEY_UNREADABLE + ": Windows build "
                        + mWindowsBuild.getAsInt());
                deleteCredential(name);
                finish(State.of(UserAuthKeys.UNAVAILABLE));
                return;
            }
            byte[] challenge = new byte[CHALLENGE_BYTES];
            mRandom.nextBytes(challenge);
            sign(result.bytes, challenge, 0);
        }

        private void sign(byte[] spki, byte[] challenge, int attempt) {
            if (canceled()) {
                deleteCredential(name);
                finish(State.of(UserAuthKeys.CANCELED));
                return;
            }
            WindowsHelloKeyBackend.Operation operation;
            try {
                operation = mKeys.sign(pid, name, challenge.clone(),
                        result -> signed(spki, challenge, attempt, result));
            } catch (RuntimeException | OutOfMemoryError failed) {
                SystemServer.log("auth: Windows Hello root's first signature did not start: "
                        + failed);
                deleteCredential(name);
                finish(State.of(UserAuthKeys.UNAVAILABLE));
                return;
            }
            started(operation);
        }

        private void signed(byte[] spki, byte[] challenge, int attempt,
                WindowsHelloKeyBackend.Result result) {
            boolean ended = false;
            try {
                onSigned(spki, challenge, attempt, result);
                ended = true;
            } finally {
                if (!ended) abandoned();
            }
        }

        private void onSigned(byte[] spki, byte[] challenge, int attempt,
                WindowsHelloKeyBackend.Result result) {
            if (finished()) {
                // A signature after the creation ended (its start failed): never recorded.
                SystemServer.log(
                        "auth: Windows Hello root's first signature completed after it ended");
                if (result.bytes != null) Arrays.fill(result.bytes, (byte) 0);
                return;
            }
            if (result.status == WindowsHelloKeyBackend.NOT_FOREGROUND
                    && attempt < FOREGROUND_RETRIES && !canceled()) {
                // The create dialog just closed; the app's window may not be in front yet.
                mSleepMs.accept(FOREGROUND_RETRY_MS);
                sign(spki, challenge, attempt + 1);
                return;
            }
            if (!result.succeeded()) {
                SystemServer.log("auth: Windows Hello root's first signature ended " + result);
                deleteCredential(name);
                if (declined(result)) rememberDecline();
                // The client's death during the retries is a cancel, whatever Windows said.
                finish(State.of(canceled() ? UserAuthKeys.CANCELED : status(result.status)));
                return;
            }
            byte[] signature = result.bytes;
            Record record;
            String stale;
            try {
                if (!WindowsHelloKeyBackend.verifiesAsPkcs1Sha256(spki, challenge, signature)) {
                    int build = mWindowsBuild.getAsInt();
                    SystemServer.log(STAGE_NOT_PKCS1 + ": Windows build " + build);
                    deleteCredential(name);
                    rememberRefusal(build);
                    finish(State.of(UserAuthKeys.REFUSED));
                    return;
                }
                record = wrap(name, spki, challenge, signature);
                synchronized (mLock) {
                    // The user set the root up: a decline no longer holds, also when the
                    // record cannot be written below.
                    clearDecline("a root is made");
                    // The lost record's file is checked (and copied, if not yet) again:
                    // only the record declared lost, or no file, is replaced below.
                    if (mSetAside != null) setAsideLocked(mSetAside);
                    write(record);
                    mRecord = record;
                    mLoaded = true;
                    mSetAside = null;
                    stale = mLostCredential;
                    mLostCredential = null;
                }
            } catch (IOException | GeneralSecurityException | RuntimeException failed) {
                SystemServer.log("auth: Windows Hello root not written: " + failed);
                deleteCredential(name);
                finish(State.of(UserAuthKeys.UNAVAILABLE));
                return;
            } finally {
                Arrays.fill(signature, (byte) 0);
            }
            // GKR1 names the credential now: nothing that fails from here deletes it.
            try {
                Files.deleteIfExists(mRefusalFile.toPath());
            } catch (IOException e) {
                SystemServer.log("auth: Windows Hello root refusal not cleared: " + e);
            }
            forgetBadKeyState();
            // The lost root's credential goes only now that a new root exists.
            if (stale != null && !stale.equals(name)) deleteCredential(stale);
            SystemServer.log("auth: Windows Hello root created");
            finish(new State(UserAuthKeys.OK, record.rootId.clone(), record.publicKey.clone()));
        }

        /** Ends the creation once: its result, its death watch, mCreation, then mDone. */
        private void finish(State state) {
            boolean linked;
            synchronized (this) {
                if (mFinished) return;
                mFinished = true;
                linked = mLinked;
                mLinked = false;
            }
            mResult = state;
            try {
                if (linked) {
                    try {
                        client.unlinkToDeath(this, 0);
                    } catch (java.util.NoSuchElementException alreadyUnlinked) {
                        // Its death already consumed the link.
                    }
                }
            } finally {
                try {
                    synchronized (mLock) {
                        if (mCreation == this) {
                            mCreation = null;
                            if (mRecord == null && mSetAside != null) {
                                // No new root: a record another system server wrote over
                                // the lost one meanwhile is read at the next call.
                                try {
                                    lostRecordLocked(mSetAside);
                                } catch (IOException | RuntimeException changed) {
                                    SystemServer.log("auth: the lost Windows Hello root's"
                                            + " record after the setup: " + changed);
                                }
                            }
                        }
                    }
                } finally {
                    mDone.countDown();
                }
            }
        }

        /**
         * The creation's outcome for a request that waited for it: a cancel by the starter's
         * death is UNAVAILABLE for the waiter, whose own process may ask again.
         */
        State awaitAsWaiter() {
            State result = await();
            if (result.status == UserAuthKeys.CANCELED && canceled()) {
                return State.of(UserAuthKeys.UNAVAILABLE);
            }
            return result;
        }

        State await() {
            boolean interrupted = false;
            while (true) {
                try {
                    mDone.await();
                    break;
                } catch (InterruptedException e) {
                    interrupted = true;
                }
            }
            if (interrupted) Thread.currentThread().interrupt();
            return mResult;
        }
    }

    /** A new P-256 pair, with r wrapped under the first signature of c. */
    private Record wrap(String name, byte[] spki, byte[] challenge, byte[] signature)
            throws GeneralSecurityException {
        byte[] rootId = sha256(spki);
        KeyPairGenerator generator = KeyPairGenerator.getInstance("EC");
        generator.initialize(new ECGenParameterSpec("secp256r1"), mRandom);
        KeyPair pair = generator.generateKeyPair();
        byte[] rootKey = pair.getPrivate().getEncoded();
        byte[] nonce = new byte[NONCE_BYTES];
        mRandom.nextBytes(nonce);
        byte[] wrapKey = UserAuthKeys.hkdf(signature, null, ROOT_INFO, 32);
        try {
            Cipher cipher = Cipher.getInstance("AES/GCM/NoPadding");
            cipher.init(Cipher.ENCRYPT_MODE, new SecretKeySpec(wrapKey, "AES"),
                    new GCMParameterSpec(TAG_BITS, nonce));
            cipher.updateAAD(aad(rootId));
            byte[] wrapped = cipher.doFinal(rootKey);
            return new Record(name, rootId, challenge.clone(), pair.getPublic().getEncoded(),
                    nonce, wrapped);
        } finally {
            Arrays.fill(wrapKey, (byte) 0);
            Arrays.fill(rootKey, (byte) 0);
        }
    }

    /** r from a signature of c; AEADBadTagException when it is not the wrapping one. */
    private static byte[] open(Record record, byte[] signature) throws GeneralSecurityException {
        byte[] wrapKey = UserAuthKeys.hkdf(signature, null, ROOT_INFO, 32);
        try {
            Cipher cipher = Cipher.getInstance("AES/GCM/NoPadding");
            cipher.init(Cipher.DECRYPT_MODE, new SecretKeySpec(wrapKey, "AES"),
                    new GCMParameterSpec(TAG_BITS, record.nonce));
            cipher.updateAAD(aad(record.rootId));
            return cipher.doFinal(record.wrapped);
        } finally {
            Arrays.fill(wrapKey, (byte) 0);
        }
    }

    private static byte[] aad(byte[] rootId) {
        byte[] aad = Arrays.copyOf(ROOT_INFO, ROOT_INFO.length + rootId.length);
        System.arraycopy(rootId, 0, aad, ROOT_INFO.length, rootId.length);
        return aad;
    }

    /** Whether {@code spki} is an RSA public key (X.509 SubjectPublicKeyInfo). */
    private static boolean isRsaPublicKey(byte[] spki) {
        if (spki == null || spki.length == 0) return false;
        try {
            KeyFactory.getInstance("RSA").generatePublic(new X509EncodedKeySpec(spki));
            return true;
        } catch (GeneralSecurityException | RuntimeException unreadable) {
            return false;
        }
    }

    static byte[] sha256(byte[] data) {
        try {
            return MessageDigest.getInstance("SHA-256").digest(data);
        } catch (GeneralSecurityException impossible) {
            throw new IllegalStateException(impossible);
        }
    }

    /** A Windows Hello key result as a UserAuthKeys status. */
    static int status(int result) {
        switch (result) {
            case WindowsHelloKeyBackend.SUCCESS:
                return UserAuthKeys.OK;
            case WindowsHelloKeyBackend.USER_CANCELED:
            case WindowsHelloKeyBackend.CANCELED:
                return UserAuthKeys.CANCELED;
            case WindowsHelloKeyBackend.NOT_FOREGROUND:
                return UserAuthKeys.NOT_FOREGROUND;
            case WindowsHelloKeyBackend.SECURITY_DEVICE_LOCKED:
                return UserAuthKeys.LOCKED_OUT;
            default:  // UnknownError, UserPrefersPassword, AlreadyExists, NotFound, FAILED
                return UserAuthKeys.UNAVAILABLE;
        }
    }

    /**
     * User-scoped DPAPI with the root's own entropy (compat/credentials/account_crypto.c).
     * Opening a blob that fails DPAPI's integrity check ({@link #damagedSeal}), or that the
     * user's DPAPI key no longer opens (NTE_BAD_KEY_STATE, after an administrator reset the
     * user's password, or a domain account away from its domain controller), is
     * {@link Damaged}; every other failure, the natives' absence included, is an IOException
     * of the moment. As the {@link Account}: the system server's logon session (its token's
     * AuthenticationId, the smaller of a UAC split token's two) and the kind of the user's
     * account (its SID against this computer's account domain, no network).
     */
    static final class Dpapi implements Sealer, Account {
        @Override
        public String logonSession() {
            long session;
            try {
                AccountSecretStore.ensureLoaded();
                session = nativeLogonSession();
            } catch (LinkageError | SecurityException failed) {
                return null;
            }
            return session == 0 ? null : "logon " + Long.toHexString(session);
        }

        @Override
        public int kind() {
            int answer;
            try {
                AccountSecretStore.ensureLoaded();
                answer = nativeAccountKind();
            } catch (LinkageError | SecurityException failed) {
                return UNKNOWN;
            }
            return answer == LOCAL || answer == DOMAIN || answer == ENTRA ? answer : UNKNOWN;
        }

        @Override
        public byte[] seal(byte[] plain) throws IOException {
            return crypt(plain, true);
        }

        @Override
        public byte[] open(byte[] sealed) throws IOException {
            return crypt(sealed, false);
        }

        private static byte[] crypt(byte[] bytes, boolean protect) throws IOException {
            int[] error = new int[1];
            byte[] out;
            try {
                AccountSecretStore.ensureLoaded();
                out = nativeCrypt(bytes, protect, error);
            } catch (LinkageError | SecurityException failed) {
                throw new IOException("Windows Hello root protection is unavailable", failed);
            }
            if (out == null) {
                String why = "DPAPI failed: win32 0x" + Integer.toHexString(error[0]);
                if (!protect && damagedSeal(error[0])) throw new Damaged(why);
                if (!protect && error[0] == NTE_BAD_KEY_STATE) throw new Damaged(why, true);
                throw new IOException(why);
            }
            if (out.length == 0) throw new IOException("DPAPI returned nothing");
            return out;
        }
    }

    /** ERROR_INVALID_DATA, NTE_BAD_DATA and CRYPT_E_BAD_MSG: the blob itself is damaged. */
    static boolean damagedSeal(int win32) {
        return win32 == 13 || win32 == 0x80090005 || win32 == 0x8009200D;
    }

    private static native byte[] nativeCrypt(byte[] bytes, boolean protect, int[] error);

    /**
     * The system server's logon session (its token's AuthenticationId, or its UAC linked
     * token's when smaller), 0 when unknown.
     */
    private static native long nativeLogonSession();

    /** {@link Account}'s kind of the Windows user's account (no network). */
    private static native int nativeAccountKind();
}
