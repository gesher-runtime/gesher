/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import java.math.BigInteger;
import java.nio.charset.StandardCharsets;
import java.security.AlgorithmParameters;
import java.security.GeneralSecurityException;
import java.security.KeyFactory;
import java.security.PrivateKey;
import java.security.PublicKey;
import java.security.interfaces.ECPublicKey;
import java.security.spec.ECFieldFp;
import java.security.spec.ECGenParameterSpec;
import java.security.spec.ECParameterSpec;
import java.security.spec.ECPoint;
import java.security.spec.EllipticCurve;
import java.security.spec.PKCS8EncodedKeySpec;
import java.security.spec.X509EncodedKeySpec;
import java.util.Arrays;

import javax.crypto.KeyAgreement;
import javax.crypto.Mac;
import javax.crypto.spec.SecretKeySpec;

/**
 * The calls between an app's keystore and {@code auth} for keys that require user
 * authentication (ADR 0102 section 4), and the derivation both sides compute (section 2).
 *
 * <p>Four Gesher extension transactions on the {@code auth} binder
 * ({@link StandIn.Extension}), each starting with {@link #DESCRIPTOR} as the interface token
 * and answered with {@code writeNoException} and an int status ({@link #OK} or a reason):
 * <ul>
 * <li>{@link #ROOT}: {@code int create, IBinder client}; answers {@code byte[] rootId, byte[]
 *     R} (the root's P-256 public key, X.509 SubjectPublicKeyInfo), null unless OK. With
 *     {@code create} 1 and no root, the system server creates one behind Windows Hello's
 *     prompts for the calling process's window, and the call returns when that ends; the
 *     client's death cancels it. After the user canceled that setup, {@link #DECLINED}
 *     without a prompt until it is offered again.
 * <li>{@link #REGISTER}: {@code IBinder client, String package, byte[] keyUuid, byte[] policy,
 *     byte[] E, byte[] rootId}; answers {@code long handle}, nonzero when OK: the per-use
 *     operation's handle, valid until it is redeemed, its process dies, 5 minutes after a
 *     confirmation, or the uid registers more than 16 waiting operations (the oldest goes).
 * <li>{@link #REDEEM}: {@code long handle}; answers {@code byte[] kek}, once, after a
 *     confirmation for that handle and the calling uid.
 * <li>{@link #RELEASE}: {@code String package, byte[] keyUuid, byte[] policy, byte[] E, byte[]
 *     rootId}; answers {@code byte[] kek} while a confirmation of an allowed type for the
 *     calling uid is younger than the policy's validity.
 * </ul>
 *
 * <p>The key encryption key of an auth-bound key is
 * {@code HKDF-SHA256(ECDH(e, R) = ECDH(r, E), salt = rootId, info)} with {@link #info}: a
 * process that lies about the package, the key's id or its policy derives a key that does
 * not decrypt.
 */
public final class UserAuthKeys {
    /** The interface token of the four transactions. */
    public static final String DESCRIPTOR = "com.gesher.server.UserAuthKeys";

    public static final int ROOT = StandIn.FIRST_EXTENSION_TRANSACTION;
    public static final int REGISTER = ROOT + 1;
    public static final int REDEEM = ROOT + 2;
    public static final int RELEASE = ROOT + 3;

    // Statuses.
    public static final int OK = 0;
    /** No root exists (never created, or lost): every key of an earlier root is invalid. */
    public static final int NO_ROOT = 1;
    /** The key's root or authenticator id is not the current one: permanently invalid. */
    public static final int INVALIDATED = 2;
    /** No confirmation that releases this key: Android's KEY_USER_NOT_AUTHENTICATED. */
    public static final int NOT_AUTHENTICATED = 3;
    /**
     * Windows Hello cannot be used or asked right now (not set up, disabled, a failed
     * query, the protected runtime, a root record that cannot be read now, or an unexpected
     * failure serving the request): no root is created, existing keys stay intact, and the
     * request may be made again.
     */
    public static final int UNAVAILABLE = 4;
    /**
     * The user (or the client's death) canceled the root's setup prompt; a cancel by the
     * user is remembered, and later requests answer {@link #DECLINED}.
     */
    public static final int CANCELED = 5;
    /** The calling process does not own the foreground window: no prompt was shown. */
    public static final int NOT_FOREGROUND = 6;
    /** This Windows build signs other than PKCS#1 v1.5: no root on it (ADR 0102 decision 1). */
    public static final int REFUSED = 7;
    /** Windows Hello is locked after too many failed attempts. */
    public static final int LOCKED_OUT = 8;
    /** The request is malformed, or names a package that is not the caller's. */
    public static final int BAD_REQUEST = 9;
    /**
     * The user canceled the setup of the Windows Hello root earlier, and it has not been
     * offered again since: no root is created and no prompt is shown (the app's generation
     * fails as on a phone without a secure lock screen). Android's screen-lock or biometric
     * setup, opened by an app, offers it again ({@link HelloKeyRoot#offerSetupAgain}).
     */
    public static final int DECLINED = 10;

    /** KeyProperties.AUTH_DEVICE_CREDENTIAL and AUTH_BIOMETRIC_STRONG. */
    public static final int AUTH_DEVICE_CREDENTIAL = 1;
    public static final int AUTH_BIOMETRIC_STRONG = 2;

    /** The length of a key's id (a UUID), of rootId and of a key encryption key. */
    public static final int KEY_ID_BYTES = 16;
    public static final int ROOT_ID_BYTES = 32;
    public static final int KEK_BYTES = 32;

    private static final byte[] INFO_PREFIX =
            "gesher user-auth v1".getBytes(StandardCharsets.US_ASCII);
    private static final int MAX_PACKAGE_BYTES = 1024;
    private static volatile ECParameterSpec sP256;

    private UserAuthKeys() {
    }

    /**
     * What an auth-bound key requires (ADR 0102 section 2): its authentication types, its
     * validity in seconds (0: every use), whether a biometric enrollment change invalidates
     * it and, when that binds (biometric alone), the authenticator id it was made with.
     */
    public static final class Policy {
        static final int ENCODED_BYTES = 4 + 4 + 1 + 8;

        public final int types;
        public final int seconds;
        public final boolean invalidatedByEnrollment;
        public final long authenticatorId;

        public Policy(int types, int seconds, boolean invalidatedByEnrollment,
                long authenticatorId) {
            if (types == 0 || (types & ~(AUTH_DEVICE_CREDENTIAL | AUTH_BIOMETRIC_STRONG)) != 0) {
                throw new IllegalArgumentException("authentication types " + types);
            }
            if (seconds < 0) throw new IllegalArgumentException("validity " + seconds);
            if (bindsEnrollment(types, invalidatedByEnrollment) != (authenticatorId != 0)) {
                throw new IllegalArgumentException("an authenticator id binds exactly the"
                        + " biometric-only keys invalidated by enrollment");
            }
            this.types = types;
            this.seconds = seconds;
            this.invalidatedByEnrollment = invalidatedByEnrollment;
            this.authenticatorId = authenticatorId;
        }

        /** Whether the enrolled biometrics bind the key (KeyStore2ParameterUtils.addSids). */
        public boolean bindsEnrollment() {
            return bindsEnrollment(types, invalidatedByEnrollment);
        }

        private static boolean bindsEnrollment(int types, boolean invalidatedByEnrollment) {
            return types == AUTH_BIOMETRIC_STRONG && invalidatedByEnrollment;
        }

        /** Whether a confirmation of {@code type} authorizes this key. */
        public boolean allows(int type) {
            return (types & type) != 0;
        }

        public byte[] encode() {
            byte[] out = new byte[ENCODED_BYTES];
            putInt(out, 0, types);
            putInt(out, 4, seconds);
            out[8] = (byte) (invalidatedByEnrollment ? 1 : 0);
            putLong(out, 9, authenticatorId);
            return out;
        }

        /** The policy {@link #encode} wrote; IllegalArgumentException for anything else. */
        public static Policy decode(byte[] encoded) {
            if (encoded == null || encoded.length != ENCODED_BYTES || (encoded[8] & 0xfe) != 0) {
                throw new IllegalArgumentException("malformed policy");
            }
            return new Policy(getInt(encoded, 0), getInt(encoded, 4), encoded[8] == 1,
                    getLong(encoded, 9));
        }
    }

    /**
     * The HKDF info of a key: {@code "gesher user-auth v1"}, the package as UTF-8 after its
     * 2-byte length, the key's 16-byte id, and the encoded policy.
     */
    public static byte[] info(String packageName, byte[] keyId, Policy policy) {
        byte[] name = packageName.getBytes(StandardCharsets.UTF_8);
        if (name.length == 0 || name.length > MAX_PACKAGE_BYTES) {
            throw new IllegalArgumentException("package name length " + name.length);
        }
        if (keyId == null || keyId.length != KEY_ID_BYTES) {
            throw new IllegalArgumentException("a key id is " + KEY_ID_BYTES + " bytes");
        }
        byte[] encodedPolicy = policy.encode();
        byte[] out = new byte[INFO_PREFIX.length + 2 + name.length + keyId.length
                + encodedPolicy.length];
        int at = 0;
        System.arraycopy(INFO_PREFIX, 0, out, at, INFO_PREFIX.length);
        at += INFO_PREFIX.length;
        out[at++] = (byte) (name.length >>> 8);
        out[at++] = (byte) name.length;
        System.arraycopy(name, 0, out, at, name.length);
        at += name.length;
        System.arraycopy(keyId, 0, out, at, keyId.length);
        at += keyId.length;
        System.arraycopy(encodedPolicy, 0, out, at, encodedPolicy.length);
        return out;
    }

    /**
     * A key's key encryption key from the ECDH secret of its ephemeral key and the root:
     * HKDF-SHA256 with {@code rootId} as the salt. The secret is wiped.
     */
    public static byte[] kek(byte[] sharedSecret, byte[] rootId, byte[] info)
            throws GeneralSecurityException {
        try {
            return hkdf(sharedSecret, rootId, info, KEK_BYTES);
        } finally {
            Arrays.fill(sharedSecret, (byte) 0);
        }
    }

    /** RFC 5869 HKDF with SHA-256; an empty or null salt is HashLen zero bytes. */
    public static byte[] hkdf(byte[] ikm, byte[] salt, byte[] info, int length)
            throws GeneralSecurityException {
        if (length <= 0 || length > 255 * 32) {
            throw new IllegalArgumentException("length " + length);
        }
        Mac mac = Mac.getInstance("HmacSHA256");
        mac.init(new SecretKeySpec(salt == null || salt.length == 0 ? new byte[32] : salt,
                "HmacSHA256"));
        byte[] prk = mac.doFinal(ikm);
        try {
            mac.init(new SecretKeySpec(prk, "HmacSHA256"));
            byte[] out = new byte[length];
            byte[] block = new byte[0];
            for (int i = 1, at = 0; at < length; i++) {
                mac.update(block);
                mac.update(info);
                mac.update((byte) i);
                Arrays.fill(block, (byte) 0);
                block = mac.doFinal();
                int n = Math.min(block.length, length - at);
                System.arraycopy(block, 0, out, at, n);
                at += n;
            }
            Arrays.fill(block, (byte) 0);
            return out;
        } finally {
            Arrays.fill(prk, (byte) 0);
        }
    }

    /** ECDH of a P-256 private key (PKCS#8) and a P-256 public key (SubjectPublicKeyInfo). */
    public static byte[] ecdh(byte[] privatePkcs8, byte[] publicSpki)
            throws GeneralSecurityException {
        PublicKey peer = p256PublicKey(publicSpki);
        PKCS8EncodedKeySpec spec = new PKCS8EncodedKeySpec(privatePkcs8);
        PrivateKey own = KeyFactory.getInstance("EC").generatePrivate(spec);
        KeyAgreement agreement = KeyAgreement.getInstance("ECDH");
        agreement.init(own);
        agreement.doPhase(peer, true);
        return agreement.generateSecret();
    }

    /**
     * A P-256 public key from its SubjectPublicKeyInfo; GeneralSecurityException for any
     * other encoding or curve, and for a point that is not on P-256 (or is infinity).
     */
    public static ECPublicKey p256PublicKey(byte[] spki) throws GeneralSecurityException {
        if (spki == null || spki.length == 0 || spki.length > 512) {
            throw new java.security.spec.InvalidKeySpecException("no P-256 public key");
        }
        PublicKey key = KeyFactory.getInstance("EC").generatePublic(new X509EncodedKeySpec(spki));
        if (!(key instanceof ECPublicKey) || !isP256(((ECPublicKey) key).getParams())) {
            throw new java.security.spec.InvalidKeySpecException("not a P-256 public key");
        }
        if (!onP256(((ECPublicKey) key).getW())) {
            throw new java.security.spec.InvalidKeySpecException("not a point of P-256");
        }
        return (ECPublicKey) key;
    }

    /** Whether {@code w} is a finite point of P-256: y^2 = x^3 + ax + b (mod p), x, y < p. */
    private static boolean onP256(ECPoint w) throws GeneralSecurityException {
        if (w == null || ECPoint.POINT_INFINITY.equals(w)) return false;
        EllipticCurve curve = p256().getCurve();
        BigInteger p = ((ECFieldFp) curve.getField()).getP();
        BigInteger x = w.getAffineX(), y = w.getAffineY();
        if (x == null || y == null || x.signum() < 0 || y.signum() < 0 || x.compareTo(p) >= 0
                || y.compareTo(p) >= 0) {
            return false;
        }
        BigInteger right = x.pow(3).add(curve.getA().multiply(x)).add(curve.getB()).mod(p);
        return y.multiply(y).mod(p).equals(right);
    }

    /** secp256r1's parameters. */
    public static ECParameterSpec p256() throws GeneralSecurityException {
        ECParameterSpec spec = sP256;
        if (spec == null) {
            AlgorithmParameters parameters = AlgorithmParameters.getInstance("EC");
            parameters.init(new ECGenParameterSpec("secp256r1"));
            spec = parameters.getParameterSpec(ECParameterSpec.class);
            sP256 = spec;
        }
        return spec;
    }

    private static boolean isP256(ECParameterSpec params) throws GeneralSecurityException {
        ECParameterSpec p256 = p256();
        if (params == null) return false;
        // Field and coefficients only: a curve's optional seed differs between providers.
        EllipticCurve curve = params.getCurve(), expected = p256.getCurve();
        return curve.getField().equals(expected.getField()) && curve.getA().equals(expected.getA())
                && curve.getB().equals(expected.getB())
                && params.getGenerator().equals(p256.getGenerator())
                && params.getOrder().equals(p256.getOrder())
                && params.getCofactor() == p256.getCofactor();
    }

    private static void putInt(byte[] out, int at, int value) {
        for (int i = 0; i < 4; i++) out[at + i] = (byte) (value >>> (24 - 8 * i));
    }

    private static void putLong(byte[] out, int at, long value) {
        for (int i = 0; i < 8; i++) out[at + i] = (byte) (value >>> (56 - 8 * i));
    }

    private static int getInt(byte[] in, int at) {
        int value = 0;
        for (int i = 0; i < 4; i++) value = value << 8 | (in[at + i] & 0xff);
        return value;
    }

    private static long getLong(byte[] in, int at) {
        long value = 0;
        for (int i = 0; i < 8; i++) value = value << 8 | (in[at + i] & 0xff);
        return value;
    }
}
