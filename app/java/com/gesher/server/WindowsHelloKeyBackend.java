/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import java.security.KeyFactory;
import java.security.PublicKey;
import java.security.Signature;
import java.security.spec.X509EncodedKeySpec;

/**
 * What the keystore's Windows Hello root (ADR 0102) asks of Windows Hello keys
 * ({@code Windows.Security.Credentials.KeyCredentialManager}): whether the signed-in
 * Windows user can have one, opening one and reading its public key, creating one,
 * signing with one, and deleting one.
 *
 * <p>Opening, deleting and the support query show no UI. Creating and signing show
 * Windows Hello's own dialog (fingerprint, face or PIN, as the user set it up; Windows
 * does not say which was used), once per call: they start only for a process whose
 * window is in the foreground, and the dialog is brought in front of that window. A
 * signature is the credential's RSA signature of the data; the root checks that it is
 * PKCS#1 v1.5 SHA-256 ({@link #verifiesAsPkcs1Sha256}) before it derives a secret from it
 * (ADR 0102 decision 1).
 *
 * <p>Step 2 of ADR 0102; its one caller is the keystore's Windows Hello root
 * ({@link HelloKeyRoot}, step 3) in the system server.
 */
public interface WindowsHelloKeyBackend {
    // Results 0..6 are Windows' KeyCredentialStatus.
    int SUCCESS = 0;
    int UNKNOWN_ERROR = 1;
    /** No credential of that name: never created, deleted, or lost with a Windows Hello reset. */
    int NOT_FOUND = 2;
    int USER_CANCELED = 3;
    int USER_PREFERS_PASSWORD = 4;
    /** CredentialAlreadyExists: a create without replace found one of that name. */
    int ALREADY_EXISTS = 5;
    /** SecurityDeviceLocked: too many failed attempts; Windows Hello is locked for now. */
    int SECURITY_DEVICE_LOCKED = 6;
    /** Not Windows': {@link Operation#cancel} ended the dialog. */
    int CANCELED = 7;
    /** Not Windows': the requesting process had no foreground window; no dialog was shown. */
    int NOT_FOREGROUND = 8;
    /** Not a user outcome: Windows failed with an HRESULT, or answered a status unknown here. */
    int FAILED = -1;

    // supported(); FAILED as above.
    int NOT_SUPPORTED = 0;
    int SUPPORTED = 1;

    /** The longest credential name passed to Windows (Gesher's own limit). */
    int MAX_NAME_LENGTH = 256;
    /** The most data one signature covers (Gesher's own limit; the root signs 32 bytes). */
    int MAX_SIGN_BYTES = 64 * 1024;

    /** KeyCredentialManager.IsSupportedAsync, without UI: SUPPORTED, NOT_SUPPORTED or FAILED. */
    int supported();

    /**
     * Opens the credential {@code name} without UI. On SUCCESS, {@link Result#bytes} is its
     * public key as an X.509 SubjectPublicKeyInfo.
     */
    Result open(String name);

    /** Deletes the credential {@code name} without UI: SUCCESS or FAILED (also when absent). */
    Result delete(String name);

    /**
     * Creates the credential {@code name} (replacing one of that name when {@code replace},
     * else ALREADY_EXISTS) behind Windows Hello's dialog, for process {@code pid}, which must
     * own the foreground window. On SUCCESS, {@link Result#bytes} is the new public key
     * (SubjectPublicKeyInfo). {@code completion} is called exactly once, on any thread, and
     * never before this returns; or, when this throws (no thread could be started for the
     * operation), never: the dialog is then already closed and nothing is left running.
     */
    Operation create(int pid, String name, boolean replace, Completion completion);

    /**
     * Signs {@code data} with the credential {@code name} behind Windows Hello's dialog, for
     * process {@code pid}, which must own the foreground window. On SUCCESS,
     * {@link Result#bytes} is the signature. NOT_FOUND when the credential is gone.
     * {@code completion} is called exactly once, on any thread, and never before this returns;
     * or never when this throws, as for {@link #create}.
     */
    Operation sign(int pid, String name, byte[] data, Completion completion);

    /** A finished call: a result value above, Windows' HRESULT, and its bytes on SUCCESS. */
    final class Result {
        public final int status;
        public final int hresult;
        /** The public key or the signature on SUCCESS; null otherwise. */
        public final byte[] bytes;

        public Result(int status, int hresult, byte[] bytes) {
            this.status = status;
            this.hresult = hresult;
            this.bytes = bytes;
        }

        public boolean succeeded() {
            return status == SUCCESS;
        }

        @Override
        public String toString() {
            return resultName(status) + " (HRESULT 0x" + Integer.toHexString(hresult) + ")";
        }
    }

    /** A create or sign in progress. */
    interface Operation {
        /**
         * Asks Windows to close the dialog: the completion then reports CANCELED (or the
         * outcome Windows already had). Safe to call more than once and after completion.
         */
        void cancel();
    }

    interface Completion {
        void onResult(Result result);
    }

    /** A stable name for a result value, for logs. */
    static String resultName(int status) {
        switch (status) {
            case SUCCESS: return "success";
            case UNKNOWN_ERROR: return "unknown-error";
            case NOT_FOUND: return "not-found";
            case USER_CANCELED: return "user-canceled";
            case USER_PREFERS_PASSWORD: return "user-prefers-password";
            case ALREADY_EXISTS: return "already-exists";
            case SECURITY_DEVICE_LOCKED: return "security-device-locked";
            case CANCELED: return "canceled";
            case NOT_FOREGROUND: return "not-foreground";
            default: return "failed";
        }
    }

    /**
     * Whether {@code signature} is the RSA PKCS#1 v1.5 SHA-256 signature of {@code data} by
     * the key {@code spki} (an X.509 SubjectPublicKeyInfo). PKCS#1 v1.5 is deterministic, so a
     * signature that verifies this way is the one every later signature of the same data
     * repeats; a randomized (PSS) signature does not verify (ADR 0102 decision 1).
     */
    static boolean verifiesAsPkcs1Sha256(byte[] spki, byte[] data, byte[] signature) {
        if (spki == null || data == null || signature == null) return false;
        try {
            PublicKey key = KeyFactory.getInstance("RSA").generatePublic(new X509EncodedKeySpec(spki));
            Signature verifier = Signature.getInstance("SHA256withRSA");
            verifier.initVerify(key);
            verifier.update(data);
            return verifier.verify(signature);
        } catch (java.security.GeneralSecurityException | RuntimeException invalid) {
            return false;
        }
    }
}
