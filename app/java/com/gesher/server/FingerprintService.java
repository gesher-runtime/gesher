/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.hardware.fingerprint.Fingerprint;
import android.hardware.fingerprint.FingerprintAuthenticateOptions;
import android.hardware.fingerprint.FingerprintEnrollOptions;
import android.hardware.fingerprint.FingerprintSensorPropertiesInternal;
import android.hardware.fingerprint.IFingerprintService;
import android.hardware.fingerprint.IFingerprintServiceReceiver;
import android.os.Binder;
import android.os.IBinder;
import android.os.RemoteException;
import android.os.UserHandle;

import java.util.ArrayList;
import java.util.List;

/**
 * fingerprint: {@code android.hardware.fingerprint.FingerprintManager}, the API apps used
 * before BiometricPrompt and that androidx's FingerprintManagerCompat still calls (ADR 0091
 * decision 2, as amended by ADR 0100). Without the service getSystemService answers null and
 * such an app shows its own "touch the sensor" dialog that nothing ever answers (Bank
 * Discount's FingerprintAuthenticationDialogFragment). As in AOSP, it is registered only
 * with FEATURE_FINGERPRINT, that is, when Windows has a reader.
 *
 * <p>The reader is the one AuthService uses (WindowsFingerprint, ADR 0100). The Windows
 * Biometric Framework gives a sample only to the foreground window's process, so a silent
 * listen behind the app's dialog is not possible: authenticate shows the same system prompt
 * a BiometricPrompt gets, over the app's window, and reports its outcome through the
 * FingerprintManager callbacks. There is no enrollment here (Windows Settings enrolls), no
 * challenge and no per-finger identity: a match is reported as one anonymous fingerprint.
 */
public final class FingerprintService extends IFingerprintService.Default {
    // FingerprintManager's (BiometricFingerprintConstants) error codes.
    static final int ERROR_HW_UNAVAILABLE = 1;
    static final int ERROR_CANCELED = 5;
    static final int ERROR_LOCKOUT = 7;
    static final int ERROR_USER_CANCELED = 10;
    static final int ERROR_NO_FINGERPRINTS = 11;
    static final int ERROR_HW_NOT_PRESENT = 12;

    static final String USE_FINGERPRINT = "android.permission.USE_FINGERPRINT";
    static final String USE_BIOMETRIC = "android.permission.USE_BIOMETRIC";
    static final String MANAGE_FINGERPRINT = "android.permission.MANAGE_FINGERPRINT";
    static final String USE_BIOMETRIC_INTERNAL = "android.permission.USE_BIOMETRIC_INTERNAL";

    private final AuthService.Host mHost;
    private final WindowsFingerprintBackend mBackend;  // null: no WinBio natives
    private final AuthService mAuth;  // shares the reader's lockout
    private final Object mLock = new Object();
    private long mNextRequestId = 1;  // guarded by mLock
    private Session mSession;         // guarded by mLock: the prompt being shown
    /** Requests waiting {@link #SETTLE_MS} for their prompt; guarded by mLock. */
    private final List<Session> mPending = new ArrayList<>();
    private int mLoggedAvailability = Integer.MIN_VALUE;  // guarded by mLock

    /** How long a request waits for the app's own fingerprint dialog to come up. */
    private static final long SETTLE_MS = 400;

    public FingerprintService(AuthService.Host host, WindowsFingerprintBackend backend,
            AuthService auth) {
        mHost = host;
        mBackend = backend;
        mAuth = auth;
        mAuth.addReaderLockoutListener(this::readerLockedOut);
        mAuth.addReaderPromptListener(this::preempted);
    }

    /** One authenticate call: its client, and the prompt once it is shown. */
    private final class Session implements IBinder.DeathRecipient {
        final long requestId;
        final IBinder token;
        final IFingerprintServiceReceiver receiver;
        final int userId;
        final WindowsFingerprintBackend.Request request;
        WindowsFingerprintBackend.Verification verification;  // guarded by mLock
        boolean canceled;  // guarded by mLock: canceled before its prompt was up

        Session(long requestId, IBinder token, IFingerprintServiceReceiver receiver, int userId,
                WindowsFingerprintBackend.Request request) {
            this.requestId = requestId;
            this.token = token;
            this.receiver = receiver;
            this.userId = userId;
            this.request = request;
        }

        @Override
        public void binderDied() {
            mHost.post(() -> end(this, false, 0));
        }
    }

    private int availability() {
        int availability = mBackend == null ? WindowsFingerprintBackend.NO_HARDWARE
                : mBackend.availability();
        boolean changed;
        synchronized (mLock) {
            changed = availability != mLoggedAvailability;
            mLoggedAvailability = availability;
        }
        // Apps poll isHardwareDetected and hasEnrolledFingerprints: a change, once.
        if (changed) SystemServer.log("fingerprint: the reader's availability is " + availability);
        return availability;
    }

    /** FingerprintService.canUseFingerprint: the caller may use the reader at all. */
    private boolean allowed(String opPackageName) {
        int pid = Binder.getCallingPid();
        int uid = Binder.getCallingUid();
        if (!mHost.hasPermission(USE_FINGERPRINT, pid, uid)
                && !mHost.hasPermission(USE_BIOMETRIC, pid, uid)) {
            SystemServer.log("fingerprint: " + opPackageName
                    + " holds neither USE_BIOMETRIC nor USE_FINGERPRINT");
            throw new SecurityException("Must have USE_BIOMETRIC or USE_FINGERPRINT permission");
        }
        boolean allowed = mHost.noteUseBiometric(uid, opPackageName);
        if (!allowed) {
            SystemServer.log("fingerprint: the USE_BIOMETRIC app op is not allowed for "
                    + opPackageName);
        }
        return allowed;
    }

    @Override
    public boolean isHardwareDetectedDeprecated(String opPackageName, String attributionTag) {
        if (!allowed(opPackageName)) return false;
        int availability = availability();
        return availability == WindowsFingerprintBackend.AVAILABLE
                || availability == WindowsFingerprintBackend.NOT_ENROLLED;
    }

    @Override
    public boolean hasEnrolledFingerprintsDeprecated(int userId, String opPackageName,
            String attributionTag) {
        if (!allowed(opPackageName)) return false;
        return availability() == WindowsFingerprintBackend.AVAILABLE;
    }

    @Override
    public List<Fingerprint> getEnrolledFingerprints(int userId, String opPackageName,
            String attributionTag) {
        List<Fingerprint> fingerprints = new ArrayList<>();
        if (allowed(opPackageName) && availability() == WindowsFingerprintBackend.AVAILABLE) {
            fingerprints.add(anonymous());
        }
        return fingerprints;
    }

    /**
     * Windows Settings enrolls fingers, not Gesher. AOSP's MANAGE_FINGERPRINT check, then
     * ERROR_HW_UNAVAILABLE to the receiver, so a caller never waits for an enrollment that
     * cannot happen (the inherited default answered nothing).
     */
    @Override
    public long enroll(IBinder token, byte[] hardwareAuthToken, int userId,
            IFingerprintServiceReceiver receiver, String opPackageName, int enrollReason,
            FingerprintEnrollOptions options) {
        enforce(MANAGE_FINGERPRINT);
        unsupported(receiver, "enroll");
        return -1;
    }

    /** Windows Settings removes fingers: as {@link #enroll}, ERROR_HW_UNAVAILABLE. */
    @Override
    public void remove(IBinder token, int fingerId, int userId,
            IFingerprintServiceReceiver receiver, String opPackageName) {
        enforce(MANAGE_FINGERPRINT);
        unsupported(receiver, "remove");
    }

    /** As {@link #remove}, for every finger; AOSP's USE_BIOMETRIC_INTERNAL check. */
    @Override
    public void removeAll(IBinder token, int userId, IFingerprintServiceReceiver receiver,
            String opPackageName) {
        enforce(USE_BIOMETRIC_INTERNAL);
        unsupported(receiver, "removeAll");
    }

    private void enforce(String permission) {
        if (!mHost.hasPermission(permission, Binder.getCallingPid(), Binder.getCallingUid())) {
            throw new SecurityException("Must have " + permission + " permission");
        }
    }

    /** ERROR_HW_UNAVAILABLE to {@code receiver}, after the binder call returns. */
    private void unsupported(IFingerprintServiceReceiver receiver, String call) {
        SystemServer.log("fingerprint: " + call + " is Windows Settings' (ADR 0100)");
        if (receiver == null) return;
        mHost.post(() -> {
            try {
                receiver.onError(ERROR_HW_UNAVAILABLE, 0);
            } catch (RemoteException e) {
                SystemServer.log("fingerprint: client gone before its " + call + " error: " + e);
            }
        });
    }

    @Override
    public List<FingerprintSensorPropertiesInternal> getSensorPropertiesInternal(
            String opPackageName) {
        // Sensor properties describe a HAL; AuthService answers for the reader instead.
        return new ArrayList<>();
    }

    @Override
    public long authenticate(IBinder token, long operationId,
            IFingerprintServiceReceiver receiver, FingerprintAuthenticateOptions options) {
        final int pid = Binder.getCallingPid();
        final int uid = Binder.getCallingUid();
        final String opPackageName = options == null ? null : options.getOpPackageName();
        SystemServer.log("fingerprint: authenticate called by " + opPackageName
                + " (operationId=" + operationId + ")");
        if (token == null || receiver == null) return -1;
        if (!allowed(opPackageName)) return -1;
        // FingerprintService.canUseFingerprint (foregroundOnly): a caller in the background
        // is rejected with -1 and no callback, as AOSP. The reader prompt in front, on
        // either API, stands for the app it was shown for.
        if (!mAuth.callerInForeground(uid, pid)) {
            SystemServer.log("fingerprint: authenticate rejected: " + opPackageName
                    + " is not in the foreground");
            return -1;
        }
        final long requestId;
        synchronized (mLock) {
            requestId = mNextRequestId++;
        }
        final Session session = new Session(requestId, token, receiver,
                UserHandle.getUserId(uid),
                new WindowsFingerprintBackend.Request(uid, pid, opPackageName,
                        text(mHost.string("fingerprint_app_setting_name")),
                        text(mHost.string("fingerprint_dialog_default_subtitle")), null,
                        text(mHost.string("cancel")), false));
        // A CryptoObject needs a match bound to the key operation, which the reader does
        // not give (ADR 0100): refused, as BiometricPrompt refuses it.
        if (operationId != 0) {
            mHost.post(() -> error(session, ERROR_HW_UNAVAILABLE));
            return requestId;
        }
        synchronized (mLock) {
            mPending.add(session);
        }
        // An app using FingerprintManager shows its own dialog, usually right as it calls
        // authenticate. The prompt goes over the app's foreground window, so it waits for
        // that dialog to be the one: shown at once, the dialog came up over the prompt.
        Thread settle = new Thread(() -> {
            try {
                Thread.sleep(SETTLE_MS);
            } catch (InterruptedException e) {
                // start now
            }
            mHost.post(() -> start(session));
        }, "fingerprint-settle");
        settle.setDaemon(true);
        settle.start();
        return requestId;
    }

    @Override
    public void cancelAuthentication(IBinder token, String opPackageName, String attributionTag,
            long requestId) {
        mHost.post(() -> {
            WindowsFingerprintBackend.Verification verification = null;
            synchronized (mLock) {
                for (Session pending : mPending) {
                    if (pending.token == token
                            && (requestId <= 0 || pending.requestId == requestId)) {
                        pending.canceled = true;
                    }
                }
                if (mSession != null && mSession.token == token
                        && (requestId <= 0 || mSession.requestId == requestId)) {
                    verification = mSession.verification;
                    // Its prompt is still starting: canceled as soon as it is up.
                    if (verification == null) mSession.canceled = true;
                }
            }
            // The prompt's own result (CANCELED) ends the session and tells the client.
            if (verification != null) verification.cancel();
        });
    }

    private void start(Session session) {
        final boolean canceled;
        synchronized (mLock) {
            mPending.remove(session);
            canceled = session.canceled;
        }
        if (canceled) {
            SystemServer.log("fingerprint: request " + session.requestId
                    + " canceled before its prompt");
            error(session, ERROR_CANCELED);
            return;
        }
        switch (availability()) {
            case WindowsFingerprintBackend.AVAILABLE:
                break;
            case WindowsFingerprintBackend.NOT_ENROLLED:
                error(session, ERROR_NO_FINGERPRINTS);
                return;
            case WindowsFingerprintBackend.NO_HARDWARE:
                error(session, ERROR_HW_NOT_PRESENT);
                return;
            default:
                error(session, ERROR_HW_UNAVAILABLE);
                return;
        }
        // The reader's timed lockout is shared with BiometricPrompt (AuthService): a lockout
        // reached on either API holds here too, so this request does not reset it.
        if (mAuth.readerLockedOut()) {
            error(session, ERROR_LOCKOUT);
            return;
        }
        Session previous;
        synchronized (mLock) {
            previous = mSession;
        }
        // One prompt at a time: a new request replaces the one being shown, and a
        // BiometricPrompt reader prompt (AuthService) ends too, as AOSP's sensor scheduler
        // cancels the older client for the newer one.
        if (previous != null) end(previous, true, ERROR_CANCELED);
        mAuth.preemptReaderPrompt();
        try {
            session.token.linkToDeath(session, 0);
        } catch (RemoteException e) {
            return;  // the client is gone
        }
        synchronized (mLock) {
            mSession = session;
        }
        // The native start blocks (it opens the reader and shows the prompt), so it runs
        // without the lock binder threads take; the session is installed afterwards.
        WindowsFingerprintBackend.Verification verification;
        try {
            verification = mBackend.verify(
                    session.request.withAttemptsLeft(mAuth.readerAttemptsLeft()),
                    new WindowsFingerprintBackend.Listener() {
                        @Override
                        public void onFailedAttempt() {
                            mHost.post(() -> failedAttempt(session));
                        }

                        @Override
                        public void onResult(int result) {
                            mHost.post(() -> result(session, result));
                        }
                    });
        } catch (RuntimeException e) {
            SystemServer.log("fingerprint: verification did not start: " + e);
            mHost.post(() -> result(session, WindowsFingerprintBackend.FAILED));
            return;
        }
        boolean cancel;
        synchronized (mLock) {
            boolean current = mSession == session;
            if (current) session.verification = verification;
            cancel = !current || session.canceled;
        }
        // Ended while its prompt was starting (whatever ended it answered the client), or
        // canceled by the app meanwhile (the prompt's CANCELED result answers it).
        if (cancel) verification.cancel();
    }

    /** A finger that did not match: onAuthenticationFailed, and the prompt stays. */
    private void failedAttempt(Session session) {
        synchronized (mLock) {
            if (mSession != session) return;
        }
        try {
            session.receiver.onAuthenticationFailed();
        } catch (RemoteException e) {
            SystemServer.log("fingerprint: client gone before a failed attempt: " + e);
        }
        mAuth.recordReaderFailedAttempt();
    }

    /**
     * A BiometricPrompt reader prompt is starting (AuthService): the prompt shown here ends
     * with ERROR_CANCELED, and requests still waiting for theirs are canceled, so the newer
     * client has the reader. On the shared Host.post thread.
     */
    private void preempted() {
        Session session;
        synchronized (mLock) {
            session = mSession;
            for (Session pending : mPending) pending.canceled = true;
        }
        if (session != null) end(session, true, ERROR_CANCELED);
    }

    /** AuthService and this service share the Host.post queue and the reader's lockout. */
    private void readerLockedOut() {
        Session session;
        synchronized (mLock) {
            session = mSession;
        }
        if (session != null) end(session, true, ERROR_LOCKOUT);
    }

    private void result(Session session, int result) {
        synchronized (mLock) {
            if (mSession != session) return;  // ended, replaced or its client died
        }
        if (result == WindowsFingerprintBackend.LOCKOUT || mAuth.readerLockedOut()
                || (result == WindowsFingerprintBackend.VERIFIED
                        && !mAuth.recordReaderVerified())) {
            mAuth.recordReaderLockout();
            return;
        }
        synchronized (mLock) {
            if (mSession != session) return;
            mSession = null;
            session.verification = null;
        }
        session.token.unlinkToDeath(session, 0);
        SystemServer.log("fingerprint: request " + session.requestId + " result " + result);
        if (result == WindowsFingerprintBackend.VERIFIED) {
            try {
                session.receiver.onAuthenticationSucceeded(anonymous(), session.userId,
                        false /* No per-operation key authorization: never STRONG. */);
            } catch (RemoteException e) {
                SystemServer.log("fingerprint: client gone before its result: " + e);
            }
            return;
        }
        error(session, toError(result));
    }

    /** Ends {@code session} if it is the current one: its prompt closes; the client may be told. */
    private void end(Session session, boolean tell, int error) {
        WindowsFingerprintBackend.Verification verification;
        synchronized (mLock) {
            if (mSession != session) return;
            mSession = null;
            verification = session.verification;
            session.verification = null;
        }
        session.token.unlinkToDeath(session, 0);
        if (verification != null) verification.cancel();
        if (tell) error(session, error);
    }

    static int toError(int result) {
        switch (result) {
            case WindowsFingerprintBackend.USER_CANCELED:
            case WindowsFingerprintBackend.NEGATIVE:
            case WindowsFingerprintBackend.USE_CREDENTIAL:
                return ERROR_USER_CANCELED;
            case WindowsFingerprintBackend.LOCKOUT:
                return ERROR_LOCKOUT;
            case WindowsFingerprintBackend.CANCELED:
            case WindowsFingerprintBackend.NOT_FOREGROUND:
                return ERROR_CANCELED;
            default:
                return ERROR_HW_UNAVAILABLE;
        }
    }

    private static void error(Session session, int error) {
        try {
            session.receiver.onError(error, 0);
        } catch (RemoteException e) {
            SystemServer.log("fingerprint: client gone before error " + error + ": " + e);
        }
    }

    /** Windows does not say which finger matched: one fingerprint, id 1, of this device. */
    private static Fingerprint anonymous() {
        return new Fingerprint("", 1, 0);
    }

    private static String text(CharSequence value) {
        return value == null ? null : value.toString();
    }
}
