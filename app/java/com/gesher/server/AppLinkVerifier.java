/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URI;
import java.net.URL;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.CodingErrorAction;
import java.nio.charset.StandardCharsets;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;

/**
 * Gesher's App Links verifier (docs/app-links.md): a domain of an {@code autoVerify} intent
 * filter is verified when {@code https://<domain>/.well-known/assetlinks.json} grants
 * {@code delegate_permission/common.handle_all_urls} to the package and every certificate
 * it is signed with now (https://developer.android.com/training/app-links/verify-android-applinks,
 * https://developers.google.com/digital-asset-links/v1/getting-started). A wildcard domain
 * ({@code *.example.com}) is verified on its root, as Android's verifier does.
 *
 * <p>HTTPS only, through the system server's network stack with Windows' proxy settings
 * and trusted roots (docs/network.md); no redirect is followed; the body is bounded in
 * size and the whole request in time. Every doubt is a failure, never a verification.
 */
final class AppLinkVerifier implements DomainVerifications.Verifier {
    static final String RELATION = "delegate_permission/common.handle_all_urls";
    static final int CONNECT_TIMEOUT_MS = 10_000;
    static final int READ_TIMEOUT_MS = 10_000;
    static final long TOTAL_TIMEOUT_MS = 30_000;
    static final int MAX_BYTES = 1 << 20;

    /** Opens the connection for a statement list's URL. */
    interface Connector {
        HttpURLConnection open(URL url) throws IOException;
    }

    /** The host could not be reached or did not answer in time: retry later. */
    static final class Unreachable extends IOException {
        Unreachable(String message, Throwable cause) { super(message, cause); }
    }

    private final Connector mConnector;

    AppLinkVerifier() {
        this(url -> (HttpURLConnection) url.openConnection());
    }

    /** For tests only, which serve statement lists from a local HTTPS server. */
    AppLinkVerifier(Connector connector) {
        mConnector = java.util.Objects.requireNonNull(connector);
    }

    /** A DNS host name of at least two labels (no IP literal, port, user or path). */
    static boolean validHost(String host) {
        if (host == null || host.isEmpty() || host.length() > 253 || host.endsWith(".")) return false;
        String[] labels = host.split("\\.", -1);
        if (labels.length < 2) return false;
        boolean numeric = true;
        for (String label : labels) {
            if (label.isEmpty() || label.length() > 63 || label.startsWith("-") || label.endsWith("-")) {
                return false;
            }
            for (int i = 0; i < label.length(); i++) {
                char c = label.charAt(i);
                boolean digit = c >= '0' && c <= '9';
                if (!digit) numeric = false;
                if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') && !digit && c != '-') return false;
            }
        }
        return !numeric;
    }

    @Override
    public int verify(String domain, String packageName, List<String> signers) {
        String host = domain != null && domain.startsWith("*.") ? domain.substring(2) : domain;
        if (!validHost(host) || packageName == null || signers == null || signers.isEmpty()) {
            return DomainVerifications.STATE_INVALID_RESPONSE;
        }
        String statements;
        try {
            statements = fetch(host.toLowerCase(Locale.ROOT));
        } catch (Unreachable unreachable) {
            System.err.println("gesher app-links: " + host + " unreachable: " + unreachable.getMessage());
            return DomainVerifications.STATE_UNREACHABLE;
        } catch (IOException invalid) {
            System.err.println("gesher app-links: " + host + ": " + invalid.getMessage());
            return DomainVerifications.STATE_INVALID_RESPONSE;
        }
        Boolean granted = grants(statements, packageName, signers);
        if (granted == null) return DomainVerifications.STATE_INVALID_RESPONSE;
        return granted ? DomainVerifications.STATE_SUCCESS : DomainVerifications.STATE_NOT_GRANTED;
    }

    /**
     * Whether the statement list grants {@link #RELATION} to the package and all of
     * {@code signers}; null when it is not a statement list.
     */
    static Boolean grants(String statements, String packageName, List<String> signers) {
        List<Object> list;
        try {
            list = PasskeyJson.asArray(PasskeyJson.parse(statements));
        } catch (IllegalArgumentException malformed) {
            return null;
        }
        if (list == null) return null;
        Set<String> granted = new HashSet<>();
        for (Object element : list) {
            Map<String, Object> statement = PasskeyJson.asObject(element);
            if (statement == null) continue;
            List<Object> relations = PasskeyJson.asArray(statement.get("relation"));
            Map<String, Object> target = PasskeyJson.asObject(statement.get("target"));
            if (relations == null || target == null || !relations.contains(RELATION)) continue;
            if (!"android_app".equals(target.get("namespace"))
                    || !packageName.equals(target.get("package_name"))) {
                continue;
            }
            List<Object> fingerprints = PasskeyJson.asArray(target.get("sha256_cert_fingerprints"));
            if (fingerprints == null) continue;
            for (Object value : fingerprints) {
                if (value instanceof String) granted.add(((String) value).toUpperCase(Locale.ROOT));
            }
        }
        for (String signer : signers) {
            if (!granted.contains(signer.toUpperCase(Locale.ROOT))) return false;
        }
        return true;
    }

    private static boolean transientStatus(int status) {
        return status == 408 || status == 429 || status >= 500;
    }

    /** The body of the host's statement list; Unreachable for failures worth retrying. */
    String fetch(String host) throws IOException {
        if (!validHost(host)) throw new IOException("not a host name");
        long deadline = System.nanoTime() + TOTAL_TIMEOUT_MS * 1_000_000L;
        // The host is a validated name, so the URL can only be this host's well-known file.
        URL url = URI.create("https://" + host + "/.well-known/assetlinks.json").toURL();
        HttpURLConnection connection;
        try {
            connection = mConnector.open(url);
        } catch (IOException failure) {
            throw new Unreachable("open: " + failure, failure);
        }
        try {
            if (!(connection instanceof javax.net.ssl.HttpsURLConnection)) {
                throw new IOException("not an HTTPS connection");
            }
            connection.setInstanceFollowRedirects(false);
            connection.setConnectTimeout(CONNECT_TIMEOUT_MS);
            connection.setReadTimeout(READ_TIMEOUT_MS);
            connection.setUseCaches(false);
            connection.setRequestMethod("GET");
            connection.setRequestProperty("Accept", "application/json");
            int status;
            try {
                status = connection.getResponseCode();
            } catch (IOException failure) {
                throw new Unreachable("request: " + failure, failure);
            }
            if (status != HttpURLConnection.HTTP_OK) {
                if (transientStatus(status)) throw new Unreachable("HTTP " + status, null);
                // Includes every redirect: asset links must be served directly.
                throw new IOException("HTTP " + status);
            }
            String type = connection.getContentType();
            if (type == null || !type.toLowerCase(Locale.ROOT).startsWith("application/json")) {
                throw new IOException("content type " + type);
            }
            if (connection.getContentLengthLong() > MAX_BYTES) throw new TooLarge();
            ByteArrayOutputStream body = new ByteArrayOutputStream();
            try (InputStream in = connection.getInputStream()) {
                byte[] buffer = new byte[8192];
                int count;
                while ((count = in.read(buffer)) > 0) {
                    if (body.size() + count > MAX_BYTES) throw new TooLarge();
                    body.write(buffer, 0, count);
                    if (System.nanoTime() - deadline > 0) throw new Unreachable("deadline", null);
                }
            } catch (Unreachable | TooLarge failure) {
                throw failure;
            } catch (IOException failure) {
                throw new Unreachable("read: " + failure, failure);
            }
            if (System.nanoTime() - deadline > 0) throw new Unreachable("deadline", null);
            try {
                return StandardCharsets.UTF_8.newDecoder()
                        .onMalformedInput(CodingErrorAction.REPORT)
                        .onUnmappableCharacter(CodingErrorAction.REPORT)
                        .decode(java.nio.ByteBuffer.wrap(body.toByteArray())).toString();
            } catch (CharacterCodingException malformed) {
                throw new IOException("not UTF-8");
            }
        } finally {
            connection.disconnect();
        }
    }

    private static final class TooLarge extends IOException {
        TooLarge() { super("too large"); }
    }
}
