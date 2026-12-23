/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.Manifest;
import android.hardware.biometrics.BiometricAuthenticator;
import android.hardware.biometrics.BiometricConstants;
import android.hardware.biometrics.BiometricEnrollmentStatusInternal;
import android.hardware.biometrics.BiometricManager;
import android.hardware.biometrics.BiometricManager.Authenticators;
import android.hardware.biometrics.AuthenticationStateListener;
import android.hardware.biometrics.BiometricPrompt;
import android.hardware.biometrics.IAuthService;
import android.hardware.biometrics.IBiometricEnabledOnKeyguardCallback;
import android.hardware.biometrics.IBiometricServiceReceiver;
import android.hardware.biometrics.IIdentityCheckStateListener;
import android.hardware.biometrics.IInvalidationCallback;
import android.hardware.biometrics.ITestSession;
import android.hardware.biometrics.ITestSessionCallback;
import android.hardware.biometrics.IdentityCheckStatus;
import android.hardware.biometrics.PromptInfo;
import android.hardware.biometrics.SensorPropertiesInternal;
import android.os.Binder;
import android.os.IBinder;
import android.os.RemoteException;
import android.os.SystemClock;
import android.os.UserHandle;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * {@code auth}: IAuthService, what BiometricManager and BiometricPrompt talk to (ADR 0091).
 *
 * <p>AOSP's SystemServer starts AuthService and BiometricService on every device, sensors
 * or not, so this service is always registered. Windows Hello's verifier does not say
 * whether a biometric or the PIN was used and binds no key, so it is never a biometric
 * sensor. The one biometric sensor is the PC's fingerprint reader through the Windows
 * Biometric Framework ({@link WindowsFingerprintBackend}, ADR 0100): a fingerprint match of
 * the signed-in Windows user, offered only as BIOMETRIC_WEAK (Class 2), since it binds no
 * key. The answers are those of AOSP's PreAuthInfo: with no reader, biometrics are
 * {@code BIOMETRIC_ERROR_NO_HARDWARE}; a request that needs STRONG finds the WEAK sensor
 * insufficient; the device credential is available exactly when
 * {@code trust} says the device is secure ({@link Host#isDeviceSecure}, as PreAuthInfo's
 * {@code credentialAvailable}), and is then confirmed through {@link WindowsHelloBackend}.
 * {@code trust} and this service read the same {@link DeviceCredential}. When it offers no
 * credential a confirmation ends with an Android-defined error; nothing succeeds without a
 * real verification.
 *
 * <p>{@link #confirmDeviceCredential} is the same confirmation for the system's
 * confirm-credential activity ({@code ACTION_CONFIRM_DEVICE_CREDENTIAL}), which in AOSP is
 * a BiometricPrompt client of this service too (Settings' ConfirmDeviceCredentialActivity).
 *
 * <p>Requests bound to a key operation ({@code operationId != 0}) are never confirmed:
 * neither the reader nor Windows Hello binds a key. The reader's timed lockout (five
 * failed matches, 30 s) is shared with the legacy FingerprintManager
 * ({@link FingerprintService}), so a lockout on one API holds on the other, and so is the
 * reader itself: a reader prompt on either API ends the other's with CANCELED.
 *
 * <p>Like BiometricService, one session at a time: a new prompt that can start cancels
 * the current one (BIOMETRIC_ERROR_CANCELED to its client), {@link #cancelAuthentication}
 * ends the current one with BIOMETRIC_ERROR_CANCELED, the client's death ends it without a
 * callback, and each request gets exactly one terminal callback. Work after the binder
 * call runs on {@link Host#post}, as BiometricService's handler.
 *
 * <p>Every IAuthService method is overridden, so none falls through to StandIn's default
 * answer without AOSP's permission check: AuthService enforces it, then answers as
 * BiometricService does. The reader is not a HAL sensor: it has no sensor id, no
 * properties, no authenticator id and no key, so the calls about those answer as for a
 * device whose sensors bind none.
 *
 * <p>The keystore's calls for keys that require user authentication (ADR 0102 section 4,
 * {@link UserAuthKeys}) are Gesher extension transactions on this binder, served by
 * {@link UserAuthReleases} over the Windows Hello root. No app makes them yet, and no
 * prompt confirms a key yet (ADR 0102 step 5).
 */
public final class AuthService extends IAuthService.Default implements StandIn.Extension {
    /** What the service asks of the rest of the system server. */
    public interface Host {
        /** Whether pid/uid holds {@code permission} (the system server holds all). */
        boolean hasPermission(String permission, int pid, int uid);

        /** AppOpsManager.OP_USE_BIOMETRIC noted for uid and package: allowed or not. */
        boolean noteUseBiometric(int uid, String packageName);

        /** Whether the caller owns the foreground window (BiometricService's isForeground). */
        boolean isForeground(int uid, int pid);

        /** ITrustManager.isDeviceSecure: the device has a credential the user can confirm. */
        boolean isDeviceSecure(int userId);

        /** A framework string, by its com.android.internal.R.string name. */
        CharSequence string(String name);

        /** Runs {@code work} later, in order, on the service's thread. */
        void post(Runnable work);
    }

    static final String USE_BIOMETRIC_INTERNAL = "android.permission.USE_BIOMETRIC_INTERNAL";
    static final String TEST_BIOMETRIC = "android.permission.TEST_BIOMETRIC";
    static final String SET_BIOMETRIC_DIALOG_ADVANCED =
            "android.permission.SET_BIOMETRIC_DIALOG_ADVANCED";

    // PreAuthInfo's AuthenticatorStatus values that Gesher's sensors can produce.
    private static final int AUTHENTICATOR_OK = 1;
    private static final int BIOMETRIC_NO_HARDWARE = 2;
    private static final int BIOMETRIC_INSUFFICIENT_STRENGTH = 4;
    private static final int BIOMETRIC_HARDWARE_NOT_DETECTED = 6;
    private static final int BIOMETRIC_NOT_ENROLLED = 7;
    private static final int CREDENTIAL_NOT_ENROLLED = 9;
    private static final int MANDATORY_BIOMETRIC_UNAVAILABLE_ERROR = 13;

    /** The reader's strength: Class 2, as it binds no key (ADR 0100). */
    static final int FINGERPRINT_STRENGTH = Authenticators.BIOMETRIC_WEAK;
    /** AOSP's fingerprint timed lockout (LockoutFrameworkImpl): 30 s after it is hit. */
    static final long LOCKOUT_MS = 30_000;
    /** Failed matches that trigger the timed lockout (AOSP's fingerprint threshold). */
    static final int MAX_FAILED_ATTEMPTS = 5;

    /** How a confirm-credential request ends: exactly one call, on the service's thread. */
    public interface ConfirmationResult {
        /** {@code confirmed} only after Windows reported the user as verified. */
        void onResult(boolean confirmed);
    }

    /** A confirm-credential request in progress. */
    public interface Confirmation {
        /** Ends the request (its result is then "not confirmed") and closes Windows' prompt. */
        void cancel();
    }

    private final Host mHost;
    private final DeviceCredential mCredential;
    private final WindowsFingerprintBackend mFingerprint;  // null: no reader natives
    private final UserAuthReleases mReleases;  // null: no user-auth key transactions
    private final Object mLock = new Object();
    private long mNextRequestId = 1;  // guarded by mLock
    private Session mSession;         // guarded by mLock: the prompt being shown
    private long mLockoutUntil;       // guarded by mLock: now(), 0 = none
    private int mReaderFailedAttempts;  // guarded by mLock: across requests and both APIs
    private final List<Runnable> mReaderLockoutListeners = new ArrayList<>();  // mLock
    private final List<Runnable> mReaderPromptListeners = new ArrayList<>();   // mLock
    /** canAuthenticate's last answer for each mask, to log changes only; mLock. */
    private final Map<Integer, Integer> mCanAuthenticateAnswers = new HashMap<>();

    AuthService(Host host, DeviceCredential credential) {
        this(host, credential, null);
    }

    /** @param fingerprint the PC's fingerprint reader, or null without one */
    AuthService(Host host, DeviceCredential credential, WindowsFingerprintBackend fingerprint) {
        this(host, credential, fingerprint, null);
    }

    /**
     * @param fingerprint the PC's fingerprint reader, or null without one
     * @param releases the user-auth key transactions (ADR 0102), or null to answer none
     */
    AuthService(Host host, DeviceCredential credential, WindowsFingerprintBackend fingerprint,
            UserAuthReleases releases) {
        mHost = java.util.Objects.requireNonNull(host);
        mCredential = java.util.Objects.requireNonNull(credential);
        mFingerprint = fingerprint;
        mReleases = releases;
    }

    // --- Gesher's extension transactions (ADR 0102 section 4) -------------------------------

    /**
     * ROOT, REGISTER, REDEEM and RELEASE ({@link UserAuthKeys}), authenticated by the calling
     * uid; no permission is required, as none is to use one's own keystore keys on Android.
     */
    @Override
    public boolean onExtensionTransaction(int code, android.os.Parcel data,
            android.os.Parcel reply, int flags) {
        if (mReleases == null) return false;
        return mReleases.onTransaction(code, data, reply, Binder.getCallingUid(),
                Binder.getCallingPid());
    }

    /**
     * An app opened Android's screen-lock or biometric setup (SECURITY_SETTINGS,
     * BIOMETRIC_ENROLL, FINGERPRINT_ENROLL, ACTION_SET_NEW_PASSWORD), which Gesher answers
     * with Windows' sign-in options: the flow through which Android's apps send the user to
     * set up what a key that requires authentication needs. A Windows Hello root setup the
     * user declined is offered again at the next such key's generation (ADR 0102 section 1,
     * maintainer decision 5). Shows nothing now.
     */
    void lockScreenSetupOpened() {
        HelloKeyRoot root = mReleases == null ? null : mReleases.root();
        if (root != null) root.offerSetupAgain();
    }

    // --- the confirm-credential activity ----------------------------------------------------

    /**
     * Confirms the device credential for the system's confirm-credential activity, started by
     * the process {@code pid} of {@code packageName}. Settings' activity asks for
     * {@code DEVICE_CREDENTIAL | BIOMETRIC_WEAK}; this one offers the credential only, when
     * the device is secure (the fingerprint prompt is BiometricPrompt's and
     * FingerprintManager's, ADR 0100). It is a session like any prompt: it replaces
     * the current one, and a later prompt replaces it. Windows' prompt is owned by the
     * foreground window of {@code pid}; a process that is not in the foreground gets
     * "not confirmed".
     */
    Confirmation confirmDeviceCredential(int uid, int pid, String packageName, String message,
            ConfirmationResult result) {
        java.util.Objects.requireNonNull(result);
        final long requestId;
        synchronized (mLock) {
            requestId = mNextRequestId++;
        }
        final Session session = new Session(requestId, null, null, result, 0 /* operationId */,
                UserHandle.getCallingUserId(), Authenticators.DEVICE_CREDENTIAL,
                new WindowsHelloBackend.Request(uid, pid, packageName,
                        message == null ? "" : message), null /* no fingerprint */);
        mHost.post(() -> start(session));
        return () -> mHost.post(() -> {
            synchronized (mLock) {
                if (mSession != session) return;  // ended already, or never started
                mSession = null;
            }
            end(session, BiometricConstants.BIOMETRIC_ERROR_CANCELED);
        });
    }

    // --- binder calls ---------------------------------------------------------------------

    /** BiometricService.createTestSession: no HAL sensor has {@code sensorId}, so null. */
    @Override
    public ITestSession createTestSession(int sensorId, ITestSessionCallback callback,
            String opPackageName) {
        enforce(TEST_BIOMETRIC);
        return null;
    }

    /**
     * BiometricService applies the status to its Identity Check settings for a test. Gesher
     * has no Identity Check setting to apply it to, so the call is refused rather than
     * accepted with no effect.
     */
    @Override
    public void setIdentityCheckTestStatus(IdentityCheckStatus identityCheckStatus) {
        enforce(TEST_BIOMETRIC);
        throw new UnsupportedOperationException("Identity Check is not supported");
    }

    /**
     * BiometricService.getSensorProperties lists HAL sensors; the reader is not one (it has
     * no sensor id a test session could address), so the list is empty.
     */
    @Override
    public List<SensorPropertiesInternal> getSensorProperties(String opPackageName) {
        enforce(TEST_BIOMETRIC);
        return new ArrayList<>();
    }

    /** config_biometric_prompt_ui_package, as AOSP's AuthService reads it. */
    @Override
    public String getUiPackage() {
        enforce(TEST_BIOMETRIC);
        CharSequence name = mHost.string("config_biometric_prompt_ui_package");
        return name == null ? null : name.toString();
    }

    @Override
    public long authenticate(IBinder token, long operationId, int userId,
            IBiometricServiceReceiver receiver, String opPackageName, PromptInfo promptInfo) {
        final int uid = Binder.getCallingUid();
        final int pid = Binder.getCallingPid();
        checkUser(userId);
        // AuthService.authenticate: these end the request with CANCELED, not an exception.
        if (!mHost.noteUseBiometric(uid, opPackageName)) return fastFail(receiver);
        if (token == null || receiver == null || opPackageName == null || promptInfo == null) {
            return fastFail(receiver);
        }
        // Utils.combineAuthenticatorBundles, on a copy of the value: the PromptInfo is the
        // app's own object when the app runs in the system server's process.
        int authenticators = promptInfo.getAuthenticators();
        if (authenticators == 0) {
            authenticators = promptInfo.isDeviceCredentialAllowed()
                    ? Authenticators.DEVICE_CREDENTIAL | Authenticators.BIOMETRIC_WEAK
                    : Authenticators.BIOMETRIC_WEAK;
        }
        // The reader prompt in front stands for its app only for a request that goes to the
        // reader: Windows Hello's own foreground check would see the system server's prompt
        // and end a credential request as if the user had canceled it.
        boolean byPrompt = false;
        if (!mHost.isForeground(uid, pid)) {
            if (!reachesReader(status(authenticators, userId), operationId)
                    || !promptInFrontOwnedBy(uid, pid)) {
                return fastFail(receiver);
            }
            byPrompt = true;
        }
        if (promptInfo.requiresTestOrInternalPermission()
                && !mHost.hasPermission(TEST_BIOMETRIC, pid, uid)) {
            enforce(USE_BIOMETRIC_INTERNAL);
        }
        if (promptInfo.requiresInternalPermission()) enforce(USE_BIOMETRIC_INTERNAL);
        if (promptInfo.requiresAdvancedPermission()) enforce(SET_BIOMETRIC_DIALOG_ADVANCED);
        // BiometricService.authenticate.
        validate(promptInfo.getAuthenticators());
        final long requestId;
        synchronized (mLock) {
            requestId = mNextRequestId++;
        }
        final Session session = new Session(requestId, token, receiver, null, operationId, userId,
                authenticators, new WindowsHelloBackend.Request(uid, pid, opPackageName,
                        message(promptInfo)),
                new WindowsFingerprintBackend.Request(uid, pid, opPackageName,
                        text(promptInfo.getTitle()), text(promptInfo.getSubtitle()),
                        text(promptInfo.getDescription()),
                        text(promptInfo.getNegativeButtonText()),
                        (authenticators & Authenticators.DEVICE_CREDENTIAL) != 0));
        session.foregroundByPrompt = byPrompt;
        mHost.post(() -> start(session));
        return requestId;
    }

    @Override
    public void cancelAuthentication(IBinder token, String opPackageName, long requestId) {
        checkPermission();
        if (token == null || opPackageName == null) return;
        mHost.post(() -> cancel(token, requestId));
    }

    @Override
    public int canAuthenticate(String opPackageName, int userId, int authenticators) {
        checkUser(userId);
        validate(authenticators);
        int result = toBiometricManager(toBiometricConstant(status(authenticators, userId)[1]));
        // Apps hide their fingerprint option when this answers an error; a change of the
        // answer for a mask leaves a trace of why, once, not one line per poll.
        Integer previous;
        synchronized (mLock) {
            previous = mCanAuthenticateAnswers.put(authenticators, result);
        }
        if (previous == null || previous.intValue() != result) {
            SystemServer.log("auth: canAuthenticate(authenticators=" + authenticators
                    + ") answers " + result + (previous == null ? "" : " (was " + previous + ")"));
        }
        return result;
    }

    @Override
    public long getLastAuthenticationTime(int userId, int authenticators) {
        checkUser(userId);
        // No gatekeeper secure user id and no keystore auth tokens (ADR 0091 phase 3):
        // BiometricService's answer for a user without one.
        return BiometricManager.BIOMETRIC_NO_AUTHENTICATION;
    }

    @Override
    public boolean hasEnrolledBiometrics(int userId, String opPackageName) {
        enforce(USE_BIOMETRIC_INTERNAL);
        return fingerprintAvailability() == WindowsFingerprintBackend.AVAILABLE;
    }

    @Override
    public List<BiometricEnrollmentStatusInternal> getEnrollmentStatusList(int userId,
            String opPackageName) {
        enforce(SET_BIOMETRIC_DIALOG_ADVANCED);
        if (userId != UserHandle.getCallingUserId()) enforce(USE_BIOMETRIC_INTERNAL);
        return new ArrayList<>();  // no HAL sensor reports enrollment status here
    }

    /**
     * BiometricService keeps the callback and reports the biometric-on-keyguard setting of
     * each user. Gesher has no such setting (the reader is never a keyguard unlock), so
     * there is nothing to report.
     */
    @Override
    public void registerEnabledOnKeyguardCallback(IBiometricEnabledOnKeyguardCallback callback) {
        enforce(USE_BIOMETRIC_INTERNAL);
    }

    /**
     * AOSP forwards these to the fingerprint and face HAL services; the reader reports no
     * authentication state to listeners.
     */
    @Override
    public void registerAuthenticationStateListener(AuthenticationStateListener listener) {
        enforce(USE_BIOMETRIC_INTERNAL);
    }

    @Override
    public void unregisterAuthenticationStateListener(AuthenticationStateListener listener) {
        enforce(USE_BIOMETRIC_INTERNAL);
    }

    /** Identity Check never changes state here (it is never active), so none is reported. */
    @Override
    public void registerIdentityCheckStateListener(IIdentityCheckStateListener listener) {
        enforce(USE_BIOMETRIC_INTERNAL);
    }

    @Override
    public void unregisterIdentityCheckStateListener(IIdentityCheckStateListener listener) {
        enforce(USE_BIOMETRIC_INTERNAL);
    }

    /** InvalidationTracker with no authenticator id to invalidate: onCompleted at once. */
    @Override
    public void invalidateAuthenticatorIds(int userId, int fromSensorId,
            IInvalidationCallback callback) {
        enforce(USE_BIOMETRIC_INTERNAL);
        try {
            callback.onCompleted();
        } catch (RemoteException e) {
            SystemServer.log("auth: invalidation callback not delivered: " + e);
        }
    }

    /**
     * The reader's timed lockout ends by itself; Gesher issues no hardware auth token that
     * could reset it early.
     */
    @Override
    public void resetLockoutTimeBound(IBinder token, String opPackageName, int fromSensorId,
            int userId, byte[] hardwareAuthToken) {
        enforce(USE_BIOMETRIC_INTERNAL);
    }

    @Override
    public void resetLockout(int userId, byte[] hardwareAuthToken) {
        enforce(USE_BIOMETRIC_INTERNAL);
    }

    @Override
    public long[] getAuthenticatorIds(int userId) {
        // Unchecked for the caller's own user, as AOSP's (the in-app keystore calls it).
        if (userId != UserHandle.getCallingUserId()) enforce(USE_BIOMETRIC_INTERNAL);
        return new long[0];  // no sensor binds keys (ADR 0100)
    }

    @Override
    public CharSequence getButtonLabel(int userId, String opPackageName, int authenticators) {
        return strings(userId, authenticators, "fingerprint_app_setting_name",
                "fingerprint_or_screen_lock_app_setting_name", "screen_lock_app_setting_name");
    }

    @Override
    public CharSequence getPromptMessage(int userId, String opPackageName, int authenticators) {
        return strings(userId, authenticators, "fingerprint_dialog_default_subtitle",
                "fingerprint_or_screen_lock_dialog_default_subtitle",
                "screen_lock_dialog_default_subtitle");
    }

    @Override
    public CharSequence getSettingName(int userId, String opPackageName, int authenticators) {
        return strings(userId, authenticators, "fingerprint_app_setting_name",
                "fingerprint_or_screen_lock_app_setting_name", "screen_lock_app_setting_name");
    }

    // --- sessions, on the service's thread ------------------------------------------------

    /** One BiometricPrompt request: its client, and the verification once it runs. */
    private final class Session implements IBinder.DeathRecipient {
        final long id;
        final IBinder token;
        final IBiometricServiceReceiver receiver;  // null for the confirm-credential activity
        final ConfirmationResult confirmation;     // its result instead
        final long operationId;
        final int userId;
        final int authenticators;
        final WindowsHelloBackend.Request request;
        /** The fingerprint prompt's text; null where no fingerprint is offered. */
        final WindowsFingerprintBackend.Request fingerprintRequest;
        /** The reader's or Windows Hello's verification; its cancel closes the prompt. */
        WindowsHelloBackend.Verification verification;  // guarded by mLock
        /** Whether the current verification is the fingerprint reader's. */
        boolean fingerprint;  // guarded by mLock
        /**
         * Admitted from the background only because its app's reader prompt was in front;
         * it may then only go to the reader. Set before the session is posted.
         */
        boolean foregroundByPrompt;
        boolean linked;

        Session(long id, IBinder token, IBiometricServiceReceiver receiver,
                ConfirmationResult confirmation, long operationId, int userId, int authenticators,
                WindowsHelloBackend.Request request,
                WindowsFingerprintBackend.Request fingerprintRequest) {
            this.id = id;
            this.token = token;
            this.receiver = receiver;
            this.confirmation = confirmation;
            this.operationId = operationId;
            this.userId = userId;
            this.authenticators = authenticators;
            this.request = request;
            this.fingerprintRequest = fingerprintRequest;
        }

        int modality() {
            synchronized (mLock) {
                return fingerprint ? BiometricAuthenticator.TYPE_FINGERPRINT
                        : BiometricAuthenticator.TYPE_CREDENTIAL;
            }
        }

        @Override
        public void binderDied() {
            mHost.post(() -> died(this));
        }

        void unlink() {
            if (!linked) return;
            linked = false;
            receiver.asBinder().unlinkToDeath(this, 0);
        }
    }

    /** BiometricService.handleAuthenticate. */
    private void start(Session session) {
        int[] status = status(session.authenticators, session.userId);
        if (session.foregroundByPrompt && !reachesReader(status, session.operationId)) {
            // The reader stopped being the route (a lockout began, the reader went away)
            // after the binder call: answered as the background caller it is, as above.
            SystemServer.log("auth: start refused: not in the foreground (no reader prompt)");
            fastFail(session.receiver);
            return;
        }
        if (status[1] != AUTHENTICATOR_OK) {
            // getPreAuthenticateStatus: the current prompt, if any, keeps running.
            SystemServer.log("auth: start refused: pre-auth status " + status[1]
                    + " (operationId=" + session.operationId + ")");
            error(session, status[0], toBiometricConstant(status[1]));
            return;
        }
        // A request bound to a keystore operation (a CryptoObject) is never confirmed: neither
        // the reader nor Windows Hello binds a key, and Gesher's keystore cannot receive the
        // auth token AuthSession would add (ADR 0091, ADR 0100). It is refused before it
        // replaces the current prompt or reaches either verifier.
        if (session.operationId != 0) {
            error(session, status[0], BiometricConstants.BIOMETRIC_ERROR_HW_UNAVAILABLE);
            return;
        }
        Session previous;
        synchronized (mLock) {
            previous = mSession;
            mSession = null;
        }
        if (previous != null) end(previous, BiometricConstants.BIOMETRIC_ERROR_CANCELED);
        boolean credential = (status[0] & BiometricAuthenticator.TYPE_CREDENTIAL) != 0;
        if (session.fingerprintRequest != null
                && (status[0] & BiometricAuthenticator.TYPE_FINGERPRINT) != 0) {
            if (!lockedOut()) {
                SystemServer.log("auth: start fingerprint prompt");
                startFingerprint(session, credential);
                return;
            }
            if (!credential) {
                SystemServer.log("auth: start refused: fingerprint locked out");
                error(session, BiometricAuthenticator.TYPE_FINGERPRINT,
                        BiometricConstants.BIOMETRIC_ERROR_LOCKOUT);
                return;
            }
            // BiometricService falls back to the credential when the sensor cannot be used.
        }
        int unavailable = unavailable(session);
        if (unavailable != BiometricConstants.BIOMETRIC_SUCCESS) {
            error(session, BiometricAuthenticator.TYPE_CREDENTIAL, unavailable);
            return;
        }
        if (!link(session)) return;
        synchronized (mLock) {
            mSession = session;
            verifyCredential(session);
        }
    }

    /** Watches the client's death; false when it is gone already (nobody to answer). */
    private boolean link(Session session) {
        if (session.receiver == null) return true;  // the confirm-credential activity
        try {
            session.receiver.asBinder().linkToDeath(session, 0);
            session.linked = true;
            return true;
        } catch (RemoteException dead) {
            return false;
        }
    }

    /** Windows Hello's device-credential confirmation for the current session (mLock held). */
    private void verifyCredential(Session session) {
        session.fingerprint = false;
        WindowsHelloBackend backend = mCredential.backend();
        try {
            session.verification = backend.verify(session.request,
                    result -> mHost.post(() -> verified(session, result)));
        } catch (RuntimeException e) {
            SystemServer.log("auth: Windows Hello verification did not start: " + e);
            mHost.post(() -> verified(session, WindowsHelloBackend.FAILED));
        }
    }

    /**
     * The fingerprint prompt (ADR 0100), offering the device credential when it is eligible.
     * As on a phone, the prompt is the system's, not the app's.
     */
    private void startFingerprint(Session session, boolean credentialEligible) {
        if (!link(session)) return;
        WindowsFingerprintBackend.Request q = session.fingerprintRequest;
        WindowsFingerprintBackend.Request request = new WindowsFingerprintBackend.Request(q.uid,
                q.pid, q.packageName, q.title, q.subtitle, q.description, q.negativeText,
                credentialEligible && q.credentialAllowed, readerAttemptsLeft());
        List<Runnable> preempted;
        synchronized (mLock) {
            mSession = session;
            session.fingerprint = true;
            preempted = new ArrayList<>(mReaderPromptListeners);
        }
        // One reader prompt at a time across both APIs: a FingerprintManager prompt that is
        // up (or waiting to come up) ends with CANCELED, as AOSP's sensor scheduler cancels
        // the older client for the newer one.
        for (Runnable listener : preempted) listener.run();
        // The native start blocks (it opens the reader and shows the prompt), so it runs
        // without the lock binder threads take; the session is installed afterwards.
        WindowsFingerprintBackend.Verification verification;
        try {
            verification = mFingerprint.verify(request, new WindowsFingerprintBackend.Listener() {
                @Override
                public void onFailedAttempt() {
                    mHost.post(() -> failedAttempt(session));
                }

                @Override
                public void onResult(int result) {
                    mHost.post(() -> fingerprintResult(session, result));
                }
            });
        } catch (RuntimeException e) {
            SystemServer.log("auth: fingerprint verification did not start: " + e);
            mHost.post(() -> fingerprintResult(session, WindowsFingerprintBackend.FAILED));
            return;
        }
        boolean current;
        synchronized (mLock) {
            current = mSession == session && session.fingerprint;
            if (current) session.verification = verification::cancel;
        }
        // Ended while its prompt was starting; whatever ended it answered the client. The
        // prompt's own CANCELED result is then dropped.
        if (!current) verification.cancel();
    }

    /**
     * FingerprintService's foreground check ({@link Host#isForeground}), where the reader
     * prompt in front stands for the app it is shown for
     * ({@link WindowsFingerprintBackend#promptInFrontOwnedBy}): the app that re-authenticates
     * while its prompt shows, or replaces a prompt still closing, is in the foreground.
     * FingerprintManager's requests always go to the reader; BiometricPrompt's take this
     * credit only when they do ({@link #authenticate}).
     */
    boolean callerInForeground(int uid, int pid) {
        return mHost.isForeground(uid, pid) || promptInFrontOwnedBy(uid, pid);
    }

    private boolean promptInFrontOwnedBy(int uid, int pid) {
        return mFingerprint != null && mFingerprint.promptInFrontOwnedBy(uid, pid);
    }

    /**
     * Whether {@link #start} shows the reader prompt for a BiometricPrompt request with this
     * pre-auth status: not a keystore operation, the reader eligible, and not locked out
     * (a locked-out reader falls back to the device credential or reports LOCKOUT).
     */
    private boolean reachesReader(int[] status, long operationId) {
        return status[1] == AUTHENTICATOR_OK && operationId == 0
                && (status[0] & BiometricAuthenticator.TYPE_FINGERPRINT) != 0 && !lockedOut();
    }

    /**
     * FingerprintManager ({@link FingerprintService}) is about to show a reader prompt: a
     * BiometricPrompt reader prompt that is up ends with BIOMETRIC_ERROR_CANCELED, so the
     * reader has one prompt at a time and the newer client wins (AOSP's sensor scheduler).
     * A session that moved on to the device credential is not the reader's and stays. On
     * the shared Host.post thread.
     */
    void preemptReaderPrompt() {
        Session session = null;
        synchronized (mLock) {
            if (mSession != null && mSession.fingerprint) {
                session = mSession;
                mSession = null;
            }
        }
        if (session != null) end(session, BiometricConstants.BIOMETRIC_ERROR_CANCELED);
    }

    /**
     * Register at service construction: runs on the shared Host.post thread when a
     * BiometricPrompt reader prompt starts, so the other API ends its own (CANCELED).
     */
    void addReaderPromptListener(Runnable listener) {
        synchronized (mLock) {
            mReaderPromptListeners.add(java.util.Objects.requireNonNull(listener));
        }
    }

    /** A finger that did not match: BiometricPrompt's onAuthenticationFailed, prompt stays. */
    private void failedAttempt(Session session) {
        synchronized (mLock) {
            if (mSession != session || !session.fingerprint) return;
        }
        try {
            session.receiver.onAuthenticationFailed();
        } catch (RemoteException e) {
            SystemServer.log("auth: client gone before a failed attempt: " + e);
        }
        recordReaderFailedAttempt();
    }

    private void fingerprintResult(Session session, int result) {
        synchronized (mLock) {
            if (mSession != session || !session.fingerprint) return;
        }
        if (result == WindowsFingerprintBackend.LOCKOUT || readerLockedOut()
                || (result == WindowsFingerprintBackend.VERIFIED && !recordReaderVerified())) {
            recordReaderLockout();
            return;
        }
        boolean toCredential = result == WindowsFingerprintBackend.USE_CREDENTIAL
                && session.fingerprintRequest.credentialAllowed;
        synchronized (mLock) {
            if (mSession != session || !session.fingerprint) return;  // ended or switched
            if (toCredential) {
                session.fingerprint = false;
                session.verification = null;
            } else {
                mSession = null;
            }
        }
        if (toCredential) {
            // The prompt's "use PIN": the device credential, through Windows Hello.
            int unavailable = unavailable(session);
            if (unavailable == BiometricConstants.BIOMETRIC_SUCCESS) {
                synchronized (mLock) {
                    if (mSession == session) {
                        verifyCredential(session);
                        return;
                    }
                }
                return;  // canceled or replaced meanwhile; that path answered the client
            }
            synchronized (mLock) {
                if (mSession != session) return;
                mSession = null;
            }
            session.unlink();
            error(session, BiometricAuthenticator.TYPE_CREDENTIAL, unavailable);
            return;
        }
        session.unlink();
        try {
            switch (result) {
                case WindowsFingerprintBackend.VERIFIED:
                    session.receiver.onAuthenticationSucceeded(
                            BiometricPrompt.AUTHENTICATION_RESULT_TYPE_BIOMETRIC);
                    return;
                case WindowsFingerprintBackend.NEGATIVE:
                    // BiometricService: the client's negative button listener runs.
                    session.receiver.onDialogDismissed(BiometricPrompt.DISMISSED_REASON_NEGATIVE);
                    return;
                default:
                    error(session, BiometricAuthenticator.TYPE_FINGERPRINT,
                            toFingerprintError(result));
            }
        } catch (RemoteException e) {
            SystemServer.log("auth: client gone before its fingerprint result: " + e);
        }
    }

    // --- the shared reader lockout: the same timed lockout and attempt count across
    // BiometricPrompt (this service) and the legacy FingerprintManager (FingerprintService),
    // so a lockout on one API holds on the other and repeated single-attempt requests
    // accumulate instead of resetting a per-prompt native counter (ADR 0100).

    private boolean lockedOut() {
        synchronized (mLock) {
            return lockedOutLocked();
        }
    }

    private boolean lockedOutLocked() {
        return mLockoutUntil != 0 && now() - mLockoutUntil < 0;
    }

    private void lockOutLocked() {
        long until = now() + LOCKOUT_MS;
        mLockoutUntil = until == 0 ? 1 : until;
        mReaderFailedAttempts = 0;
    }

    /** Whether the fingerprint reader is in timed lockout right now. */
    boolean readerLockedOut() {
        return lockedOut();
    }

    /**
     * Failed matches left before the shared timed lockout, for the next prompt to show the
     * lockout itself when it reaches it (at least 1: a locked-out reader shows no prompt).
     */
    int readerAttemptsLeft() {
        synchronized (mLock) {
            return Math.max(1, MAX_FAILED_ATTEMPTS - mReaderFailedAttempts);
        }
    }

    /** Register at service construction; callbacks run on the shared Host.post thread. */
    void addReaderLockoutListener(Runnable listener) {
        synchronized (mLock) {
            mReaderLockoutListeners.add(java.util.Objects.requireNonNull(listener));
        }
    }

    /**
     * A match on either API: clears the failed-attempt count. Returns false for a result
     * arriving during timed lockout (a request already running when lockout began cannot
     * lift it). Nothing is recorded for getLastAuthenticationTime: a match binds no key.
     */
    boolean recordReaderVerified() {
        synchronized (mLock) {
            if (lockedOutLocked()) return false;
            mLockoutUntil = 0;
            mReaderFailedAttempts = 0;
            return true;
        }
    }

    /** A failed match on either API; locks the reader out once the threshold is reached. */
    void recordReaderFailedAttempt() {
        boolean lockout = false;
        synchronized (mLock) {
            if (lockedOutLocked()) return;
            if (++mReaderFailedAttempts >= MAX_FAILED_ATTEMPTS) {
                lockOutLocked();
                lockout = true;
            }
        }
        if (lockout) finishReaderLockout();
    }

    /** The reader reported a lockout within one prompt; start the shared timed lockout. */
    void recordReaderLockout() {
        synchronized (mLock) {
            // A second result for the same lockout must not move its deadline.
            if (!lockedOutLocked()) lockOutLocked();
        }
        finishReaderLockout();
    }

    /** Ends active reader requests on both APIs before another queued result is processed. */
    private void finishReaderLockout() {
        Session session = null;
        List<Runnable> listeners;
        synchronized (mLock) {
            if (mSession != null && mSession.fingerprint) {
                session = mSession;
                mSession = null;
            }
            listeners = new ArrayList<>(mReaderLockoutListeners);
        }
        // Neither cancellation nor a call into the other service holds this service's lock.
        if (session != null) end(session, BiometricConstants.BIOMETRIC_ERROR_LOCKOUT);
        for (Runnable listener : listeners) listener.run();
    }

    /** The monotonic clock of the reader's timed lockout. */
    private static long now() {
        return SystemClock.elapsedRealtime();
    }

    /**
     * Why a credential confirmation cannot be offered, or BIOMETRIC_SUCCESS. A request bound
     * to a keystore operation cannot be honoured: Gesher's keystore cannot receive the auth
     * token AuthSession would add (ADR 0091), so it is never reported as confirmed.
     */
    private int unavailable(Session session) {
        if (session.operationId != 0 || mCredential.backend() == null) {
            return BiometricConstants.BIOMETRIC_ERROR_HW_UNAVAILABLE;
        }
        switch (mCredential.state()) {
            case WindowsHelloBackend.AVAILABLE:
                return BiometricConstants.BIOMETRIC_SUCCESS;
            case WindowsHelloBackend.NOT_CONFIGURED_FOR_USER:
                return BiometricConstants.BIOMETRIC_ERROR_NO_DEVICE_CREDENTIAL;
            default:
                return BiometricConstants.BIOMETRIC_ERROR_HW_UNAVAILABLE;
        }
    }

    private void verified(Session session, int result) {
        synchronized (mLock) {
            // Canceled, replaced, its client died, or the prompt is the fingerprint's.
            if (mSession != session || session.fingerprint) return;
            mSession = null;
        }
        session.unlink();
        if (result == WindowsHelloBackend.VERIFIED) {
            if (session.confirmation != null) {
                session.confirmation.onResult(true);
                return;
            }
            try {
                session.receiver.onAuthenticationSucceeded(
                        BiometricPrompt.AUTHENTICATION_RESULT_TYPE_DEVICE_CREDENTIAL);
            } catch (RemoteException e) {
                SystemServer.log("auth: client gone before its success: " + e);
            }
            return;
        }
        error(session, BiometricAuthenticator.TYPE_CREDENTIAL, toError(result));
    }

    /** BiometricService.handleCancelAuthentication: only the current request. */
    private void cancel(IBinder token, long requestId) {
        Session session;
        synchronized (mLock) {
            session = mSession;
            if (session == null || session.id != requestId || session.token != token) return;
            mSession = null;
        }
        end(session, BiometricConstants.BIOMETRIC_ERROR_CANCELED);
    }

    private void died(Session session) {
        WindowsHelloBackend.Verification verification;
        synchronized (mLock) {
            if (mSession != session) return;
            mSession = null;
            verification = session.verification;
        }
        session.linked = false;
        if (verification != null) verification.cancel();
    }

    /** Ends a session that was current: closes Windows' prompt, then tells the client. */
    private void end(Session session, int error) {
        WindowsHelloBackend.Verification verification;
        synchronized (mLock) {
            verification = session.verification;
        }
        if (verification != null) verification.cancel();
        session.unlink();
        error(session, session.modality(), error);
    }

    private static void error(Session session, int modality, int error) {
        if (session.confirmation != null) {
            session.confirmation.onResult(false);
            return;
        }
        try {
            session.receiver.onError(modality, error, 0 /* vendorCode */);
        } catch (RemoteException e) {
            SystemServer.log("auth: client gone before its error " + error + ": " + e);
        }
    }

    // --- AOSP's rules ---------------------------------------------------------------------

    /** Windows' result → BiometricConstants (ADR 0091's table). */
    static int toError(int result) {
        switch (result) {
            case WindowsHelloBackend.CANCELED:
                // An app's own cancel was answered already; this is the user's.
                return BiometricConstants.BIOMETRIC_ERROR_USER_CANCELED;
            case WindowsHelloBackend.RETRIES_EXHAUSTED:
                return BiometricConstants.BIOMETRIC_ERROR_LOCKOUT;
            case WindowsHelloBackend.NOT_CONFIGURED_FOR_USER:
                return BiometricConstants.BIOMETRIC_ERROR_NO_DEVICE_CREDENTIAL;
            default:  // DeviceNotPresent, DisabledByPolicy, DeviceBusy, FAILED
                return BiometricConstants.BIOMETRIC_ERROR_HW_UNAVAILABLE;
        }
    }

    /** Windows' fingerprint result → BiometricConstants (ADR 0100), apart from success/negative. */
    static int toFingerprintError(int result) {
        switch (result) {
            case WindowsFingerprintBackend.USER_CANCELED:
            case WindowsFingerprintBackend.NOT_FOREGROUND:  // SystemUI's owner-not-foreground
            case WindowsFingerprintBackend.USE_CREDENTIAL:  // not offered: treated as a close
                return BiometricConstants.BIOMETRIC_ERROR_USER_CANCELED;
            case WindowsFingerprintBackend.LOCKOUT:
                return BiometricConstants.BIOMETRIC_ERROR_LOCKOUT;
            case WindowsFingerprintBackend.CANCELED:
                return BiometricConstants.BIOMETRIC_ERROR_CANCELED;
            default:  // FAILED
                return BiometricConstants.BIOMETRIC_ERROR_HW_UNAVAILABLE;
        }
    }

    private int fingerprintAvailability() {
        return mFingerprint == null ? WindowsFingerprintBackend.NO_HARDWARE
                : mFingerprint.availability();
    }

    /**
     * PreAuthInfo.getStatusForBiometricAuthenticator for the fingerprint reader: whether
     * there is one, then strength, then whether the reader works, then enrollment. Lockout
     * is not a pre-auth status: a locked-out reader still counts as available, as on
     * Android, and the prompt reports BIOMETRIC_ERROR_LOCKOUT.
     *
     * <p>A query that failed is a reader that cannot be used (HW_UNAVAILABLE) only once
     * this process has seen a reader. Without one, a failure (the Windows Biometric
     * Service disabled, a policy, an RPC error) is a PC without a reader, answered exactly
     * as before ADR 0100: NO_HARDWARE.
     */
    private int fingerprintStatus(int authenticators) {
        int availability = fingerprintAvailability();
        if (availability == WindowsFingerprintBackend.NO_HARDWARE) return BIOMETRIC_NO_HARDWARE;
        if (availability != WindowsFingerprintBackend.AVAILABLE
                && availability != WindowsFingerprintBackend.NOT_ENROLLED
                && !mFingerprint.readerSeen()) {
            return BIOMETRIC_NO_HARDWARE;
        }
        if ((FINGERPRINT_STRENGTH
                & ~(authenticators & Authenticators.BIOMETRIC_MIN_STRENGTH)) != 0) {
            return BIOMETRIC_INSUFFICIENT_STRENGTH;
        }
        if (availability == WindowsFingerprintBackend.NOT_ENROLLED) return BIOMETRIC_NOT_ENROLLED;
        if (availability != WindowsFingerprintBackend.AVAILABLE) {
            return BIOMETRIC_HARDWARE_NOT_DETECTED;
        }
        return AUTHENTICATOR_OK;
    }

    /**
     * PreAuthInfo.getInternalStatus: {modality bits, status}. PreAuthInfo asks
     * ITrustManager.isDeviceSecure for credentialAvailable; the only sensor is the
     * fingerprint reader.
     */
    private int[] status(int authenticators, int userId) {
        boolean biometric = (authenticators & Authenticators.BIOMETRIC_WEAK) != 0;
        boolean credential = (authenticators & Authenticators.DEVICE_CREDENTIAL) != 0;
        int sensor = biometric ? fingerprintStatus(authenticators) : BIOMETRIC_NO_HARDWARE;
        if (credential) {
            int modality = 0;
            if (sensor == AUTHENTICATOR_OK) modality |= BiometricAuthenticator.TYPE_FINGERPRINT;
            if (mHost.isDeviceSecure(userId)) modality |= BiometricAuthenticator.TYPE_CREDENTIAL;
            return modality != 0 ? new int[] {modality, AUTHENTICATOR_OK}
                    : new int[] {BiometricAuthenticator.TYPE_CREDENTIAL, CREDENTIAL_NOT_ENROLLED};
        }
        if (!biometric && authenticators == Authenticators.IDENTITY_CHECK) {
            // Identity Check is never active: Gesher has no setting or Strong biometric for it.
            return new int[] {BiometricAuthenticator.TYPE_NONE,
                    MANDATORY_BIOMETRIC_UNAVAILABLE_ERROR};
        }
        if (sensor == BIOMETRIC_NO_HARDWARE) {
            return new int[] {BiometricAuthenticator.TYPE_NONE, BIOMETRIC_NO_HARDWARE};
        }
        return new int[] {BiometricAuthenticator.TYPE_FINGERPRINT, sensor};
    }

    /** Utils.authenticatorStatusToBiometricConstant. */
    private static int toBiometricConstant(int status) {
        switch (status) {
            case AUTHENTICATOR_OK:
                return BiometricConstants.BIOMETRIC_SUCCESS;
            case BIOMETRIC_NO_HARDWARE:
            case BIOMETRIC_INSUFFICIENT_STRENGTH:
                return BiometricConstants.BIOMETRIC_ERROR_HW_NOT_PRESENT;
            case BIOMETRIC_NOT_ENROLLED:
                return BiometricConstants.BIOMETRIC_ERROR_NO_BIOMETRICS;
            case CREDENTIAL_NOT_ENROLLED:
                return BiometricConstants.BIOMETRIC_ERROR_NO_DEVICE_CREDENTIAL;
            case MANDATORY_BIOMETRIC_UNAVAILABLE_ERROR:
                return BiometricConstants.BIOMETRIC_ERROR_IDENTITY_CHECK_NOT_ACTIVE;
            default:
                return BiometricConstants.BIOMETRIC_ERROR_HW_UNAVAILABLE;
        }
    }

    /** Utils.biometricConstantsToBiometricManager, for the constants above. */
    private static int toBiometricManager(int constant) {
        switch (constant) {
            case BiometricConstants.BIOMETRIC_SUCCESS:
                return BiometricManager.BIOMETRIC_SUCCESS;
            case BiometricConstants.BIOMETRIC_ERROR_NO_DEVICE_CREDENTIAL:
            case BiometricConstants.BIOMETRIC_ERROR_NO_BIOMETRICS:
                return BiometricManager.BIOMETRIC_ERROR_NONE_ENROLLED;
            case BiometricConstants.BIOMETRIC_ERROR_HW_NOT_PRESENT:
                return BiometricManager.BIOMETRIC_ERROR_NO_HARDWARE;
            case BiometricConstants.BIOMETRIC_ERROR_IDENTITY_CHECK_NOT_ACTIVE:
                return BiometricManager.BIOMETRIC_ERROR_IDENTITY_CHECK_NOT_ACTIVE;
            default:
                return BiometricManager.BIOMETRIC_ERROR_HW_UNAVAILABLE;
        }
    }

    /** Utils.isValidAuthenticatorConfig; invalid is BiometricService's SecurityException. */
    private void validate(int authenticators) {
        if (authenticators == 0) return;
        int allowed = Authenticators.DEVICE_CREDENTIAL | Authenticators.BIOMETRIC_MIN_STRENGTH
                | Authenticators.IDENTITY_CHECK;
        boolean valid;
        if ((authenticators & ~allowed) != 0) {
            valid = false;
        } else {
            int biometric = authenticators & Authenticators.BIOMETRIC_MIN_STRENGTH;
            if (biometric == Authenticators.EMPTY_SET
                    && (authenticators & Authenticators.DEVICE_CREDENTIAL) != 0) {
                valid = true;
            } else if (biometric == Authenticators.BIOMETRIC_STRONG
                    || biometric == Authenticators.BIOMETRIC_WEAK) {
                valid = true;
            } else if ((authenticators & Authenticators.IDENTITY_CHECK) != 0) {
                enforce(SET_BIOMETRIC_DIALOG_ADVANCED);
                valid = true;
            } else {
                valid = false;
            }
        }
        if (!valid) throw new SecurityException("Invalid authenticator configuration");
    }

    /**
     * BiometricManager.Strings: the fingerprint's string when the reader is strong enough
     * for the request (enrolled or not, as AOSP's), else the credential's, or null.
     */
    private CharSequence strings(int userId, int authenticators, String fingerprint,
            String fingerprintOrLock, String lock) {
        checkUser(userId);
        validate(authenticators);
        boolean credential = (authenticators & Authenticators.DEVICE_CREDENTIAL) != 0;
        if ((authenticators & Authenticators.BIOMETRIC_WEAK) != 0) {
            int sensor = fingerprintStatus(authenticators);
            if (sensor == AUTHENTICATOR_OK || sensor == BIOMETRIC_NOT_ENROLLED) {
                return mHost.string(credential ? fingerprintOrLock : fingerprint);
            }
        }
        return credential ? mHost.string(lock) : null;
    }

    private static String text(CharSequence value) {
        return value == null ? null : value.toString();
    }

    /** What Windows' prompt says: the app's title, subtitle and description. */
    private static String message(PromptInfo info) {
        StringBuilder text = new StringBuilder();
        for (CharSequence part : new CharSequence[] {
                info.getTitle(), info.getSubtitle(), info.getDescription()}) {
            if (part == null || part.length() == 0) continue;
            if (text.length() > 0) text.append('\n');
            text.append(part);
        }
        return text.toString();
    }

    private long fastFail(IBiometricServiceReceiver receiver) {
        if (receiver != null) {
            try {
                receiver.onError(BiometricAuthenticator.TYPE_NONE,
                        BiometricConstants.BIOMETRIC_ERROR_CANCELED, 0);
            } catch (RemoteException e) {
                SystemServer.log("auth: fast fail not delivered: " + e);
            }
        }
        return -1;
    }

    /** AuthService.checkPermission: USE_FINGERPRINT, or else USE_BIOMETRIC. */
    private void checkPermission() {
        if (!mHost.hasPermission(Manifest.permission.USE_FINGERPRINT, Binder.getCallingPid(),
                Binder.getCallingUid())) {
            if (!mHost.hasPermission(Manifest.permission.USE_BIOMETRIC, Binder.getCallingPid(),
                    Binder.getCallingUid())) {
                throw new SecurityException("Must have USE_BIOMETRIC permission");
            }
        }
    }

    /** Another user's request needs USE_BIOMETRIC_INTERNAL, the caller's own the public one. */
    private void checkUser(int userId) {
        if (userId != UserHandle.getCallingUserId()) {
            enforce(USE_BIOMETRIC_INTERNAL);
        } else {
            checkPermission();
        }
    }

    private void enforce(String permission) {
        if (!mHost.hasPermission(permission, Binder.getCallingPid(), Binder.getCallingUid())) {
            throw new SecurityException("Must have " + permission + " permission");
        }
    }
}
