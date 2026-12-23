/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * Android Settings' "Open by default" screen for one installed app (AOSP Settings
 * {@code AppLaunchSettings}, reached by {@code APP_OPEN_BY_DEFAULT_SETTINGS}), which Gesher's
 * Control Center shows (docs/app-links.md). It reads and writes the same domain verification
 * state that {@code DomainVerificationManager} answers apps and that link resolution
 * honours ({@link DomainVerifications}):
 * <ul>
 * <li>"Open supported links": the package's link-handling preference
 *     ({@code setDomainVerificationLinkHandlingAllowed}).
 * <li>The links the app declares: verified ones open in it automatically and are not the
 *     user's to change; the others are the user's selection
 *     ({@code setDomainVerificationUserSelection}). A link another app has verified cannot
 *     be selected (Settings shows it with that app's name and disabled); selecting a link
 *     another app has selected moves it here, as Settings' "Add link" does.
 * </ul>
 *
 * <p>The host protocol is one row per line, fields separated by tabs:
 * {@code links allowed|disallowed}, then for each declared web domain
 * {@code link DOMAIN verified|selected|none}, followed, when another app is approved for
 * the domain, by that app's package and {@code verified} or {@code selected}. DOMAIN is
 * {@link #encode encoded} so that it is a safe command-line argument.
 *
 * <p>Plain Java over {@link DomainVerifications}, so it runs in the host contracts
 * (tools/test_app_links_contracts.py). Only the host shell reaches it
 * ({@link GesherService}); the caller has checked that the package is installed.
 */
final class OpenByDefault {
    private OpenByDefault() {
    }

    /** The operations of {@link #apply}: the state, or one of the user's choices. */
    static final List<String> OPERATIONS = List.of("status", "allow", "deny", "select", "unselect");

    /** The screen's state for an installed package. */
    static List<String> rows(DomainVerifications verifications, String packageName) {
        DomainVerifications.Snapshot snapshot = snapshot(verifications, packageName);
        List<String> rows = new ArrayList<>();
        rows.add("links\t" + (snapshot.linkHandlingAllowed() ? "allowed" : "disallowed"));
        for (Map.Entry<String, Integer> entry : snapshot.user().entrySet()) {
            String domain = entry.getKey();
            int state = entry.getValue();
            StringBuilder row = new StringBuilder("link\t").append(encode(domain)).append('\t')
                    .append(state == DomainVerifications.DOMAIN_STATE_VERIFIED ? "verified"
                            : state == DomainVerifications.DOMAIN_STATE_SELECTED ? "selected" : "none");
            for (DomainVerifications.Owner owner : verifications.owners(domain)) {
                if (owner.packageName().equals(packageName)) continue;
                // The approved handler, verified before selected (getOwnersForDomain's order).
                row.append('\t').append(owner.packageName()).append('\t')
                        .append(owner.overrideable() ? "selected" : "verified");
                break;
            }
            rows.add(row.toString());
        }
        return rows;
    }

    /**
     * Runs one operation: {@code status}; {@code allow} or {@code deny} "Open supported
     * links"; {@code select} or {@code unselect} the encoded {@code domain}. Answers the
     * state afterwards.
     */
    static List<String> apply(DomainVerifications verifications, String packageName, String operation,
            String domain) {
        if (operation == null || !OPERATIONS.contains(operation)) {
            throw new IllegalArgumentException("Unknown open-by-default operation: " + operation);
        }
        boolean needsDomain = operation.equals("select") || operation.equals("unselect");
        if (needsDomain != (domain != null)) {
            throw new IllegalArgumentException(needsDomain ? "Missing domain" : "Unexpected domain");
        }
        switch (operation) {
            case "allow":
            case "deny":
                if (!verifications.setLinkHandlingAllowed(packageName, operation.equals("allow"))) {
                    throw new IllegalArgumentException("Unknown package: " + packageName);
                }
                break;
            case "select":
            case "unselect": {
                String name = decode(domain);
                DomainVerifications.Snapshot snapshot = snapshot(verifications, packageName);
                if (!snapshot.user().containsKey(name)) {
                    throw new IllegalArgumentException(packageName + " does not declare " + domain);
                }
                int result = verifications.setSelection(snapshot.id(), Set.of(name), operation.equals("select"));
                if (result == DomainVerifications.ERROR_UNABLE_TO_APPROVE) {
                    throw new IllegalStateException(domain + " is verified by another app");
                }
                if (result == DomainVerifications.ERROR_DOMAIN_SET_ID_INVALID) {
                    throw new IllegalStateException(packageName + " changed; try again");
                }
                if (result != DomainVerifications.STATUS_OK) {
                    throw new IllegalArgumentException(packageName + " does not declare " + domain);
                }
                break;
            }
            default:
                break;
        }
        return rows(verifications, packageName);
    }

    private static DomainVerifications.Snapshot snapshot(DomainVerifications verifications, String packageName) {
        DomainVerifications.Snapshot snapshot = verifications.snapshot(packageName);
        if (snapshot == null) throw new IllegalArgumentException("Unknown package: " + packageName);
        return snapshot;
    }

    /**
     * A domain as a command-line argument: ASCII letters, digits, '.', '-' and '*' stay; every
     * other UTF-8 byte (an internationalized name as declared, '%' itself) is %XX.
     */
    static String encode(String domain) {
        StringBuilder out = new StringBuilder();
        for (byte b : domain.getBytes(StandardCharsets.UTF_8)) {
            int c = b & 0xff;
            boolean plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
                    || c == '.' || c == '-' || c == '*';
            if (plain) out.append((char) c);
            else out.append('%').append(Character.forDigit(c >> 4, 16)).append(Character.forDigit(c & 15, 16));
        }
        return out.toString();
    }

    /** {@link #encode}'s inverse; anything else is refused. */
    static String decode(String argument) {
        if (argument == null || argument.isEmpty() || argument.length() > 4 * 1024
                || !argument.matches("[A-Za-z0-9.*%-]+")) {
            throw new IllegalArgumentException("Invalid domain argument");
        }
        try {
            return DomainVerifications.decode(argument);
        } catch (IOException | RuntimeException invalid) {
            throw new IllegalArgumentException("Invalid domain argument");
        }
    }
}
