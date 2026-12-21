/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

/**
 * What {@link AuthService} asks of the PC's fingerprint reader (ADR 0100): whether the
 * signed-in Windows user has a fingerprint enrolled, and a fingerprint verification.
 *
 * <p>Unlike {@link WindowsHelloBackend}, whose verifier may be satisfied by a PIN and does
 * not say which factor was used, this verification is the Windows Biometric Framework's
 * {@code WinBioVerify} on the fingerprint system pool: success means the finger on the
 * reader matched a fingerprint enrolled for the signed-in Windows account, never a PIN.
 * That is what Android's BIOMETRIC_WEAK (Class 2) fingerprint authenticator reports. It
 * binds no key, so it is never offered as BIOMETRIC_STRONG and never confirms a
 * CryptoObject (ADR 0100).
 *
 * <p>The system server shows the prompt itself (as SystemUI does on a phone), owned by
 * the requesting app's foreground window: the Windows Biometric Framework gives samples
 * only to the process whose window has focus, and the app never talks to the reader.
 */
public interface WindowsFingerprintBackend {
    // availability()
    int AVAILABLE = 0;
    /** No fingerprint reader the Windows Biometric Framework can use. */
    int NO_HARDWARE = 1;
    /** A reader is there, but the signed-in user has no fingerprint enrolled. */
    int NOT_ENROLLED = 2;

    // Results; FAILED as availability's failure.
    /** The finger matched a fingerprint of the signed-in Windows user. */
    int VERIFIED = 0;
    /** The user closed the prompt (Esc, the close box). */
    int USER_CANCELED = 1;
    /** The user chose the app's negative button. */
    int NEGATIVE = 2;
    /** The user chose to confirm the device credential instead (offered only when allowed). */
    int USE_CREDENTIAL = 3;
    /** Too many fingers that did not match in this prompt. */
    int LOCKOUT = 4;
    /** The prompt ended because {@link Verification#cancel} was called. */
    int CANCELED = 5;
    /** The requesting app's window was not in the foreground: no prompt was shown. */
    int NOT_FOREGROUND = 6;
    /** Not a user outcome: the reader or Windows failed. */
    int FAILED = -1;

    /** The current availability, one of the values above. */
    int availability();

    /**
     * Whether this process has seen a reader since it started: availability has answered
     * AVAILABLE or NOT_ENROLLED at least once. A FAILED answer (the biometric service
     * disabled or stopped, a policy, an RPC error) means a reader that cannot be used only
     * when one was seen; without one it is a PC without a reader (ADR 0100).
     */
    boolean readerSeen();

    /**
     * Whether the window in the foreground is a reader prompt this backend shows for the
     * process {@code pid} of {@code uid}, from its start (the prompt shows while the start
     * still waits) until it is released (one that is closing included). The prompt is the system server's window over the app's, so while it has
     * the focus Windows' foreground process is the system server; as SystemUI's
     * BiometricPrompt over an app leaves that app on top, the prompt then stands for its
     * app's window: the app's next authenticate that goes to the reader, on either API, is
     * not from the background.
     */
    boolean promptInFrontOwnedBy(int uid, int pid);

    /**
     * Shows the fingerprint prompt over the requesting app's window and verifies. The
     * listener hears each finger that did not match, then exactly one result, on any
     * thread. Must not call the listener before returning.
     */
    Verification verify(Request request, Listener listener);

    /** The prompt's owner and the text the app gave BiometricPrompt. */
    final class Request {
        public final int uid;
        public final int pid;
        public final String packageName;
        public final String title;
        public final String subtitle;
        public final String description;
        /** The app's negative button text, or null for the prompt's own "Cancel". */
        public final String negativeText;
        /** Whether the prompt offers the device credential (the app allowed it). */
        public final boolean credentialAllowed;
        /**
         * Fingers that may still fail before the reader's shared timed lockout, 1 to 5, or 0
         * for the prompt's own five. At that many the prompt shows the lockout and ends with
         * LOCKOUT, rather than closing silently when the lockout is recorded (ADR 0100).
         */
        public final int attemptsLeft;

        public Request(int uid, int pid, String packageName, String title, String subtitle,
                String description, String negativeText, boolean credentialAllowed) {
            this(uid, pid, packageName, title, subtitle, description, negativeText,
                    credentialAllowed, 0);
        }

        public Request(int uid, int pid, String packageName, String title, String subtitle,
                String description, String negativeText, boolean credentialAllowed,
                int attemptsLeft) {
            this.uid = uid;
            this.pid = pid;
            this.packageName = packageName;
            this.title = title;
            this.subtitle = subtitle;
            this.description = description;
            this.negativeText = negativeText;
            this.credentialAllowed = credentialAllowed;
            this.attemptsLeft = attemptsLeft;
        }

        /** This request, with {@code attemptsLeft} before the shared lockout. */
        public Request withAttemptsLeft(int attemptsLeft) {
            return new Request(uid, pid, packageName, title, subtitle, description, negativeText,
                    credentialAllowed, attemptsLeft);
        }
    }

    interface Listener {
        /** A finger was read and did not match; the prompt keeps waiting. */
        void onFailedAttempt();

        /** The final result, once. */
        void onResult(int result);
    }

    interface Verification {
        /** Closes the prompt; the listener still reports CANCELED (or an earlier result). */
        void cancel();
    }
}
