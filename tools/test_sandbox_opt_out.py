#!/usr/bin/env python3
# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
"""Run the desktop per-app isolation decision against host fixtures and real storage."""
import argparse
import os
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
    // The installation owner (PackageEnabledStore), kept across device restarts.
    String owner=SandboxOptOutHost.OWNER;
    // A bundled addon staged at this device start (MicrogAddons.loadStaged/loadPrivate)
    // and the APK digest the system server recorded as it verified the APK.
    boolean staged;
    String content;
    ApkPackage(String path,int signer,long installed){
        apkPath=path;this.signer=signer;this.installed=installed;
    }
    static ApkPackage staged(String path,int signer,long parsed,String content){
        ApkPackage p=new ApkPackage(path,signer,parsed);p.staged=true;p.content=content;return p;
    }
    static ApkPackage staged(String path,long parsed,String content,String owner){
        ApkPackage p=staged(path,1,parsed,content);p.owner=owner;return p;
    }
    String enabledStateOwner(){return owner;}
    Signature[] verifiedSignatures(){
        return signer==0 ? null : new Signature[]{new Signature(signer)};
    }
    long firstInstallTime(){return installed;}
    long versionCode(){return version;}
    int uid(){return 10001;}
    boolean isStagedAddon(){return staged;}
    String stagedAddonSha256(){
        if (!staged)throw new IllegalStateException("Not a staged addon");
        return content;
    }
}
class Installer {}
class PackageManagerService {
    ApkPackage apk=new ApkPackage("/app/a-1/base.apk",1,101);
    ApkPackage get(String name){return name.equals(apk.packageName) ? apk : null;}
    boolean removing;
    boolean isRemovalPending(String name){return removing;}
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
    static final String OWNER="0f0e0d0c-0b0a-4908-8706-050403020100";
    static final String OTHER_OWNER="1f1e1d1c-1b1a-4918-9716-151413121110";
    static final Installer INSTALLER=new Installer();
    static final PackageManagerService PM=new PackageManagerService();
    static final ActivityTaskManagerService ATM=new ActivityTaskManagerService();
    static boolean confirm(){duringConsent.run();return accept;}
    static String change(String op)throws Exception{
        return SandboxOptOut.change(NAME,op,INSTALLER,PM,ATM);
    }
    static int checks;
    static void check(boolean ok){if (!ok)throw new AssertionError("check "+checks);checks++;}
    static Properties stored()throws IOException{
        Properties values=PrivateStateFile.read(new File(Device.root,"system/sandbox-opt-outs.properties").toPath());
        return values==null ? new Properties() : values;
    }
    static void store(String receipt)throws IOException{
        Properties values=stored();values.setProperty(NAME,receipt);
        PrivateStateFile.write(new File(Device.root,"system/sandbox-opt-outs.properties").toPath(),values);
    }
    public static void main(String[] args)throws Exception {
        Device.root=args[0];
        if (args.length>1){portableContext(args[1]);return;}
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
        check(ATM.stops==3);
        check(!SandboxOptOut.isApproved(ApkPackage.staged(restarted.apkPath,1,203,"bb")));
        check(!SandboxOptOut.isApproved(ApkPackage.staged(restarted.apkPath,2,203,"aa")));
        ApkPackage upgraded=ApkPackage.staged(restarted.apkPath,1,203,"aa");upgraded.version=3;
        check(!SandboxOptOut.isApproved(upgraded));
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
        // #915 review: the staged addon's approval also names its installation owner.
        int stops=ATM.stops;
        ApkPackage x=ApkPackage.staged("/app/com.example.app-501/base.apk",501,"x1",OWNER);
        PM.apk=x;
        check(change("unisolated").equals("unisolated") && ATM.stops==++stops);
        check(SandboxOptOut.approveLaunch(PM,x));
        ApkPackage xRestarted=ApkPackage.staged("/app/com.example.app-502/base.apk",502,"x1",OWNER);
        PM.apk=xRestarted;
        check(SandboxOptOut.approveLaunch(PM,xRestarted) && change("status").equals("unisolated"));
        check(!SandboxOptOut.isApproved(ApkPackage.staged(xRestarted.apkPath,503,"x1",OTHER_OWNER)));
        ApkPackage ownerless=ApkPackage.staged(xRestarted.apkPath,503,"x1",null);
        check(!SandboxOptOut.isApproved(ownerless) && !SandboxOptOut.approveLaunch(PM,ownerless));
        PM.apk=ownerless;
        try {change("unisolated");throw new AssertionError("ownerless staged approval");}
        catch(SecurityException expected){check(ATM.stops==stops);}
        // The current record's launch, unverifiable, goes isolated and ends the approval with it.
        check(!SandboxOptOut.approveLaunch(PM,ownerless) && !stored().containsKey(NAME));
        PM.apk=xRestarted;
        check(change("unisolated").equals("unisolated") && ATM.stops==++stops);
        check(SandboxOptOut.approveLaunch(PM,xRestarted));
        // A status query of another staged APK starts nothing and revokes nothing.
        ApkPackage y=ApkPackage.staged("/app/com.example.app-504/base.apk",504,"y1",OWNER);
        PM.apk=y;
        check(change("status").equals("isolated") && !SandboxOptOut.isApproved(y));
        PM.apk=xRestarted;
        check(change("status").equals("unisolated") && SandboxOptOut.isApproved(xRestarted));
        // Neither does the launch of a record that is no longer current, or of one being removed.
        check(!SandboxOptOut.approveLaunch(PM,y) && SandboxOptOut.isApproved(xRestarted));
        PM.apk=y;PM.removing=true;
        check(!SandboxOptOut.approveLaunch(PM,y) && SandboxOptOut.isApproved(xRestarted));
        PM.removing=false;
        // X -> Y -> X: the isolated launch of Y moves the data to private storage; staging
        // X again must not bring the old approval back (the runtime would refuse it).
        check(!SandboxOptOut.approveLaunch(PM,y) && !stored().containsKey(NAME));
        ApkPackage xAgain=ApkPackage.staged("/app/com.example.app-505/base.apk",505,"x1",OWNER);
        PM.apk=xAgain;
        check(!SandboxOptOut.isApproved(xAgain) && !SandboxOptOut.approveLaunch(PM,xAgain));
        check(change("status").equals("isolated"));
        // An owner change (an ordinary app of this name was uninstalled and its owner
        // retired): the same APK under the new owner revokes the old installation's approval.
        check(change("unisolated").equals("unisolated") && ATM.stops==++stops);
        ApkPackage reowned=ApkPackage.staged("/app/com.example.app-506/base.apk",506,"x1",OTHER_OWNER);
        PM.apk=reowned;
        check(!SandboxOptOut.isApproved(reowned) && !SandboxOptOut.approveLaunch(PM,reowned));
        check(!stored().containsKey(NAME));
        ApkPackage formerOwner=ApkPackage.staged("/app/com.example.app-507/base.apk",507,"x1",OWNER);
        PM.apk=formerOwner;
        check(!SandboxOptOut.isApproved(formerOwner) && !SandboxOptOut.approveLaunch(PM,formerOwner));
        // Another portable context's approval cannot match here and is not this context's to revoke.
        String foreign="pc-0123456789abcdef0123456789abcdef:staged:"+OWNER+":2:x1:01";
        store(foreign);
        check(!SandboxOptOut.approveLaunch(PM,formerOwner) && foreign.equals(stored().getProperty(NAME)));
        // An unreadable approval file fails the launch instead of moving data under a
        // stale approval; a status query reports isolated.
        File approvals=new File(Device.root,"system/sandbox-opt-outs.properties");
        check(approvals.delete() && approvals.mkdir());
        try {SandboxOptOut.approveLaunch(PM,formerOwner);throw new AssertionError("unreadable approvals");}
        catch(IOException expected){check(!SandboxOptOut.isApproved(formerOwner));}
        check(approvals.delete());
        SystemServer.protectedDevice=false;
        try {change("status");throw new AssertionError("unprotected device accepted override");}
        catch(UnsupportedOperationException expected){check(ATM.stops==stops);}
        System.out.println("Sandbox opt-out contracts: "+checks+" passed");
    }
    // Under a portable consent context: this context's stale approvals are revoked at
    // launch, another context's are kept, and pre-context ones only where accepted.
    static void portableContext(String legacy)throws Exception{
        ProtectedRuntime.privateRuntime=true;
        ApkPackage x=ApkPackage.staged("/app/com.example.app-601/base.apk",601,"x1",OWNER);
        PM.apk=x;
        check(change("unisolated").equals("unisolated"));
        check(stored().getProperty(NAME).startsWith("pc-"+System.getenv("GESHER_PORTABLE_CONTEXT")+":staged:"));
        ApkPackage y=ApkPackage.staged("/app/com.example.app-602/base.apk",602,"y1",OWNER);
        PM.apk=y;
        check(!SandboxOptOut.approveLaunch(PM,y) && !stored().containsKey(NAME));
        String foreign="pc-0123456789abcdef0123456789abcdef:staged:"+OWNER+":2:x1:01";
        store(foreign);
        check(!SandboxOptOut.approveLaunch(PM,y) && foreign.equals(stored().getProperty(NAME)));
        String preContext="staged:"+OWNER+":2:x1:01";
        store(preContext);
        check(!SandboxOptOut.approveLaunch(PM,y));
        check("1".equals(legacy) ? !stored().containsKey(NAME) : preContext.equals(stored().getProperty(NAME)));
        System.out.println("Sandbox opt-out portable context contracts (legacy="+legacy+"): "+checks+" passed");
    }
}
"""

# Only the bundled addons the system server stages at device start take the content-bound
# receipt, with the digest recorded as it verifies them; an installed microG update keeps its
# installation generation, and an app process loading its own addon code reads nothing more (#915).
addons = (ROOT / "app/java/com/gesher/server/MicrogAddons.java").read_text(encoding="utf-8")
assert addons.count("markStagedAddon(") == 2
assert "staged.markStagedAddon(sha256);" in addons and "parsed.markStagedAddon(sha256);" in addons
assert "String sha256 = staged ? com.gesher.app.ApkCode.sha256(apk) : null;" in addons
assert "return load(apk, expectedPackage, false);" in addons and "return load(apk, packageName);" in addons
system_server = (ROOT / "app/java/com/gesher/server/SystemServer.java").read_text(encoding="utf-8")
assert "staged = MicrogAddons.loadStaged(apk, name);" in system_server
assert "MicrogAddons.load(" not in system_server
apk_package = (ROOT / "app/java/com/gesher/server/ApkPackage.java").read_text(encoding="utf-8")
digest = apk_package[apk_package.index("String stagedAddonSha256()"):]
digest = digest[:digest.index("\n    }\n")]
assert "Files." not in digest and "Stream" not in digest
# The launch decisions revoke durably; only status queries read without changing anything.
runtime = (ROOT / "app/java/com/gesher/server/ProtectedRuntime.java").read_text(encoding="utf-8")
assert "SandboxOptOut.approveLaunch(pm, pkg)" in runtime and "SandboxOptOut.isApproved" not in runtime
sandbox = (ROOT / "app/java/com/gesher/server/AppSandbox.java").read_text(encoding="utf-8")
assert "SandboxOptOut.approveLaunch(pm, pkg)" in sandbox and "SandboxOptOut.isApproved" not in sandbox

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--java-home", type=pathlib.Path,
                    help="JDK to compile and run with (default: javac and java on PATH)")
args = parser.parse_args()
javac = str(args.java_home / "bin/javac") if args.java_home else "javac"
java = str(args.java_home / "bin/java") if args.java_home else "java"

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
    classes = work / "classes"
    subprocess.run([javac, "-encoding", "UTF-8", "-d", str(classes), str(app), str(host), str(signature),
                    str(process), str(ROOT / "app/java/com/gesher/server/PortableContext.java"),
                    str(ROOT / "app/java/com/gesher/server/PrivateStateFile.java")],
                   check=True, timeout=60)
    base = {k: v for k, v in os.environ.items()
            if k not in ("GESHER_PORTABLE_CONTEXT", "GESHER_PORTABLE_LEGACY_CONTEXT")}
    runs = [(None, None), ("1", "fedcba9876543210fedcba9876543210"), ("0", "fedcba9876543210fedcba9876543210")]
    for index, (legacy, context) in enumerate(runs):
        root = work / f"device-{index}"
        root.mkdir()
        environment = dict(base)
        command = [java, "-cp", str(classes), "com.gesher.server.SandboxOptOutHost", str(root)]
        if context is not None:
            environment["GESHER_PORTABLE_CONTEXT"] = context
            environment["GESHER_PORTABLE_LEGACY_CONTEXT"] = legacy
            command.append(legacy)
        subprocess.run(command, check=True, timeout=30, env=environment)
