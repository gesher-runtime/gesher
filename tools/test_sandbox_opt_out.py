#!/usr/bin/env python3
# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
"""Run the desktop per-app isolation decision against host fixtures and real storage."""
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
SOURCE = ROOT / "app/java/com/gesher/server/SandboxOptOut.java"
HOST = """
package com.gesher.server;
import android.content.pm.Signature;
import java.io.*;
import java.util.Properties;
class Device {
    static String root;
    static String dataDir(){ return root; }
}
class ApkPackage {
    final String packageName="com.example.app", apkPath;
    final int signer;
    final long installed;
    long version=2;
    // A bundled addon staged at this device start (MicrogAddons.load) and its APK digest.
    boolean staged;
    String content;
    int digests;
    ApkPackage(String path,int signer,long installed){
        apkPath=path;this.signer=signer;this.installed=installed;
    }
    static ApkPackage staged(String path,int signer,long parsed,String content){
        ApkPackage p=new ApkPackage(path,signer,parsed);p.staged=true;p.content=content;return p;
    }
    Signature[] verifiedSignatures(){
        return signer==0 ? null : new Signature[]{new Signature(signer)};
    }
    long firstInstallTime(){return installed;}
    long versionCode(){return version;}
    int uid(){return 10001;}
    boolean isStagedAddon(){return staged;}
    String stagedAddonSha256()throws IOException{
        if (!staged)throw new IllegalStateException("Not a staged addon");
        digests++;
        if (content==null)throw new IOException("unreadable staged APK");
        return content;
    }
}
class Installer {}
class PackageManagerService {
    ApkPackage apk=new ApkPackage("/app/a-1/base.apk",1,101);
    ApkPackage get(String name){return name.equals(apk.packageName) ? apk : null;}
    boolean isRemovalPending(String name){return false;}
}
class ActivityTaskManagerService {
    interface RunnableIo {void run()throws IOException;}
    int stops;
    boolean stopFails;
    void withStoppedProtectedInstallation(ApkPackage expected,RunnableIo apply)throws IOException{
        if (stopFails)throw new IllegalStateException("retirement failed");
        stops++;
        apply.run();
    }
}
class SystemServer {static boolean protectedDevice=true;static boolean isProtectedDevice(){return protectedDevice;}}
class AccountSecretStore {static void ensureLoaded(){}}
class Dexopt {
    static void packageChanging(String name){}
    static void awaitCompiler(){}
    static void packagesChanged(){}
}
class ProtectedRuntime {static boolean privateRuntime;static boolean enabled(){return privateRuntime;}}
class Zygote {
    static int prepared, committed;
    static int prepareProtectedIsolation(ApkPackage pkg,boolean unisolated){
        if (!ProtectedRuntime.privateRuntime)throw new AssertionError("no private runtime");
        prepared++;return 0;
    }
    static int commitProtectedIsolation(ApkPackage pkg,boolean unisolated){
        if (!ProtectedRuntime.privateRuntime)throw new AssertionError("no private runtime");
        committed++;return 0;
    }
}
public class SandboxOptOutHost {
    static boolean accept;
    static Runnable duringConsent=()->{};
    static final String NAME="com.example.app";
    static final Installer INSTALLER=new Installer();
    static final PackageManagerService PM=new PackageManagerService();
    static final ActivityTaskManagerService ATM=new ActivityTaskManagerService();
    static boolean confirm(){duringConsent.run();return accept;}
    static String change(String op)throws Exception{
        return SandboxOptOut.change(NAME,op,INSTALLER,PM,ATM);
    }
    static int checks;
    static void check(boolean ok){if (!ok)throw new AssertionError("check "+checks);checks++;}
    public static void main(String[] args)throws Exception {
        Device.root=args[0];
        ApkPackage original=PM.apk;
        check(change("status").equals("isolated"));
        check(change("unisolated").equals("cancelled") && ATM.stops==0);
        check(!SandboxOptOut.isApproved(original));
        accept=true;
        duringConsent=()->PM.apk=new ApkPackage("/app/a-2/base.apk",1,101);
        try {change("unisolated"); throw new AssertionError("stale consent");}
        catch(IllegalStateException expected){check(ATM.stops==0);}
        check(!SandboxOptOut.isApproved(PM.apk));
        duringConsent=()->{};
        PM.apk=original;
        ATM.stopFails=true;
        try {change("unisolated");throw new AssertionError("failed retirement");}
        catch(IllegalStateException expected){check(!SandboxOptOut.isApproved(original));}
        ATM.stopFails=false;
        check(change("unisolated").equals("unisolated") && ATM.stops==1);
        check(change("status").equals("unisolated"));
        check(change("unisolated").equals("unisolated") && ATM.stops==1);
        check(!SandboxOptOut.isApproved(new ApkPackage(original.apkPath,2,101)));
        check(!SandboxOptOut.isApproved(new ApkPackage(original.apkPath,1,102)));
        check(!SandboxOptOut.isApproved(new ApkPackage("/app/a-2/base.apk",1,101)));
        ATM.stopFails=true;
        try {change("isolated");throw new AssertionError("failed retirement");}
        catch(IllegalStateException expected){check(SandboxOptOut.isApproved(original));}
        ATM.stopFails=false;
        check(change("isolated").equals("isolated") && ATM.stops==2);
        check(!SandboxOptOut.isApproved(original));
        // #915: a bundled addon (microG) is staged again at every device start, in a
        // new code directory and with a new parse time. Its approval names its content.
        ApkPackage addon=ApkPackage.staged("/app/com.example.app-111/base.apk",1,201,"aa");
        PM.apk=addon;
        check(change("unisolated").equals("unisolated") && ATM.stops==3);
        ApkPackage restarted=ApkPackage.staged("/app/com.example.app-222/base.apk",1,202,"aa");
        PM.apk=restarted;
        check(SandboxOptOut.isApproved(restarted) && change("status").equals("unisolated"));
        check(restarted.digests>0 && ATM.stops==3);
        check(!SandboxOptOut.isApproved(ApkPackage.staged(restarted.apkPath,1,203,"bb")));
        check(!SandboxOptOut.isApproved(ApkPackage.staged(restarted.apkPath,2,203,"aa")));
        ApkPackage upgraded=ApkPackage.staged(restarted.apkPath,1,203,"aa");upgraded.version=3;
        check(!SandboxOptOut.isApproved(upgraded));
        check(!SandboxOptOut.isApproved(ApkPackage.staged(restarted.apkPath,1,203,null)));
        // The same path and install time as an installed (not staged) generation is not it.
        check(!SandboxOptOut.isApproved(new ApkPackage(restarted.apkPath,1,202)));
        check(change("isolated").equals("isolated") && ATM.stops==4);
        check(!SandboxOptOut.isApproved(addon) && !SandboxOptOut.isApproved(restarted));
        // An installed package's approval still names its installation generation.
        PM.apk=original;
        check(change("unisolated").equals("unisolated") && ATM.stops==5);
        check(!SandboxOptOut.isApproved(new ApkPackage("/app/a-3/base.apk",1,101)));
        check(change("isolated").equals("isolated") && ATM.stops==6);
        PM.apk=new ApkPackage(original.apkPath,0,101);
        try {change("unisolated");throw new AssertionError("unsigned approval");}
        catch(SecurityException expected){check(ATM.stops==6);}
        // The service-owned private runtime: the restarted staged addon keeps its approval.
        ProtectedRuntime.privateRuntime=true;
        PM.apk=ApkPackage.staged("/app/com.example.app-333/base.apk",1,301,"cc");
        check(change("unisolated").equals("unisolated") && ATM.stops==7
                && Zygote.prepared==1 && Zygote.committed==1);
        restarted=ApkPackage.staged("/app/com.example.app-444/base.apk",1,302,"cc");
        PM.apk=restarted;
        check(change("status").equals("unisolated") && SandboxOptOut.isApproved(restarted));
        check(change("isolated").equals("isolated") && ATM.stops==8 && Zygote.committed==2);
        check(!SandboxOptOut.isApproved(restarted));
        SystemServer.protectedDevice=false;
        try {change("status");throw new AssertionError("unprotected device accepted override");}
        catch(UnsupportedOperationException expected){check(ATM.stops==8);}
        System.out.println("Sandbox opt-out contracts: "+checks+" passed");
    }
}
"""

# Only the bundled addons staged at device start (MicrogAddons.load) take the content-bound
# receipt; an installed microG update keeps its installation generation (#915).
addons = (ROOT / "app/java/com/gesher/server/MicrogAddons.java").read_text(encoding="utf-8")
assert addons.count("markStagedAddon()") == 1
assert "parsed.setSystemAddon(true);\n        parsed.markStagedAddon();\n        return parsed;" in addons

with tempfile.TemporaryDirectory(prefix="gesher-sandbox-opt-out-") as temporary:
    work = pathlib.Path(temporary)
    app = work / SOURCE.name
    source = SOURCE.read_text(encoding="utf-8")
    boundary = "private static native boolean nativeConfirm(String packageName);"
    assert source.count(boundary) == 1
    app.write_text(source.replace(boundary,
                   "private static boolean nativeConfirm(String name) { return SandboxOptOutHost.confirm(); }"),
                   encoding="utf-8")
    host = work / "SandboxOptOutHost.java"
    host.write_text(HOST, encoding="utf-8")
    signature = work / "Signature.java"
    signature.write_text("package android.content.pm;"
                         "public record Signature(int id) { public byte[] toByteArray(){return new byte[]{(byte)id};}}")
    process = work / "Process.java"
    process.write_text("package android.os; public class Process { public static final int FIRST_APPLICATION_UID=10000; }")
    subprocess.run(["javac", "-d", str(work), str(app), str(host), str(signature), str(process),
                    str(ROOT / "app/java/com/gesher/server/PortableContext.java"),
                    str(ROOT / "app/java/com/gesher/server/PrivateStateFile.java")],
                   check=True, timeout=60)
    subprocess.run(["java", "-cp", str(work), "com.gesher.server.SandboxOptOutHost", str(work)],
                   check=True, timeout=30)
