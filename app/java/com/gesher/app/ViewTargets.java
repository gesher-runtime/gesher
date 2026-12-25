/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.app;

import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.IPackageManager;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.net.Uri;
import android.os.RemoteException;

import com.gesher.server.BrowserPackageSupport;
import com.gesher.server.WindowsUriHandlers;

import java.io.PrintStream;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.TreeSet;

/**
 * {@code view-targets URL} (the Control Center's "Open a link in an app", issue #958): the
 * installed apps that {@code view PACKAGE URL} can open the link in. That command sends
 * ACTION_VIEW with BROWSABLE restricted to one package, which Android resolves against the
 * package's own filters without domain verification (docs/app-links.md); this asks the
 * same question of each installed package: a package-restricted, default-only query
 * ({@code MATCH_DEFAULT_ONLY}, as an activity start) for an exported activity of that
 * package. The Windows browser and URI handler stand-ins are not apps the user installed
 * and are never listed: a link reaches them from the PC already.
 *
 * <p>Output: {@code view-targets TAB count TAB N}, then {@code view-targets TAB app TAB
 * PACKAGE} for each of the N packages, sorted.
 */
public final class ViewTargets {
    /** The longest link accepted (the Control Center applies the same limit). */
    public static final int MAX_URL = 2048;

    private ViewTargets() {
    }

    /**
     * The link, when it is one this command answers for: an absolute http or https URL with
     * a host, at most {@link #MAX_URL} printable ASCII characters with no space or quote
     * (the Control Center passes it as one command-line argument). Otherwise throws
     * IllegalArgumentException.
     */
    public static String checkUrl(String url) {
        if (url == null || url.isEmpty() || url.length() > MAX_URL) {
            throw new IllegalArgumentException("The link is empty or longer than " + MAX_URL + " characters");
        }
        for (int i = 0; i < url.length(); i++) {
            char c = url.charAt(i);
            if (c <= ' ' || c >= 0x7f || c == '"' || c == '\\') {
                throw new IllegalArgumentException("The link must be an encoded URL without spaces or quotes");
            }
        }
        String lower = url.toLowerCase(Locale.ROOT);
        if (!lower.startsWith("http://") && !lower.startsWith("https://")) {
            throw new IllegalArgumentException("Only http and https links can be opened in an app");
        }
        Uri uri = Uri.parse(url);
        String scheme = uri.getScheme();
        String host = uri.getHost();
        // Intent filters match the scheme as written: Android's browsers pass it in lower case.
        if (!"http".equals(scheme) && !"https".equals(scheme)) {
            throw new IllegalArgumentException("The link's scheme must be written in lower case");
        }
        if (host == null || host.isEmpty()) {
            throw new IllegalArgumentException("The link has no host");
        }
        return url;
    }

    /** The VIEW intent {@code view PACKAGE URL} starts, before its launch flags. */
    public static Intent intent(String url, String pkg) {
        return new Intent(Intent.ACTION_VIEW, Uri.parse(url))
                .addCategory(Intent.CATEGORY_BROWSABLE)
                .setPackage(pkg);
    }

    /** Whether {@code pkg} has an exported activity that opens {@code url} from a browser. */
    @SuppressWarnings("unchecked")
    public static boolean opens(IPackageManager pm, String pkg, String url) throws RemoteException {
        if (BrowserPackageSupport.PACKAGE.equals(pkg) || WindowsUriHandlers.PACKAGE.equals(pkg)) return false;
        List<ResolveInfo> found = pm.queryIntentActivities(intent(url, pkg), null,
                PackageManager.MATCH_DEFAULT_ONLY, 0).getList();
        if (found == null) return false;
        for (ResolveInfo info : found) {
            ActivityInfo activity = info == null ? null : info.activityInfo;
            if (activity != null && pkg.equals(activity.packageName) && activity.exported) return true;
        }
        return false;
    }

    /** The packages among {@code packages} that open {@code url}, sorted and without repeats. */
    public static List<String> find(IPackageManager pm, Iterable<String> packages, String url)
            throws RemoteException {
        checkUrl(url);
        TreeSet<String> targets = new TreeSet<>();
        for (String pkg : packages) {
            if (pkg != null && !targets.contains(pkg) && opens(pm, pkg, url)) targets.add(pkg);
        }
        return new ArrayList<>(targets);
    }

    /**
     * The command: 0 and the rows; 1 when the link is refused (the reason logged on standard
     * error). Every installed package is asked.
     */
    @SuppressWarnings("unchecked")
    public static int run(IPackageManager pm, String url, PrintStream out) throws RemoteException {
        try {
            checkUrl(url);
        } catch (IllegalArgumentException refused) {
            System.err.println(Launcher.TAG + ": " + refused.getMessage());
            return 1;
        }
        List<String> installed = new ArrayList<>();
        for (Object object : pm.getInstalledPackages(0L, 0).getList()) {
            PackageInfo info = (PackageInfo) object;
            if (info != null && info.packageName != null) installed.add(info.packageName);
        }
        List<String> targets = find(pm, installed, url);
        out.println("view-targets\tcount\t" + targets.size());
        for (String pkg : targets) out.println("view-targets\tapp\t" + pkg);
        out.flush();
        return 0;
    }
}
