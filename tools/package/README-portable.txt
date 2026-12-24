Gesher Portable
===============

Extract the complete GesherPortable folder, then open Gesher.exe to open the
Control Center. Keep Gesher.exe, portable.marker, App and Data together.
You can drag an APK onto Gesher.exe to install it: a window asks first
(Install or Cancel), nothing is installed until you click Install, and the
app starts only when you click Open afterwards. If the same version is
already installed, the app simply opens.

App contains the runtime. Data contains your installed Android apps, their data,
settings and logs. Close all Android apps and shut down the Gesher device before
moving the folder or safely ejecting a USB drive. Keep a backup of Data.

Android apps run through Gesher's protected runtime, a Windows component that
is installed once on each PC, and each app is isolated in its own Windows
AppContainer by default. Extracting the portable folder does not install it.
On every PC where you use this portable copy, install it once: when it is
missing, the Control Center's home screen shows "The protected runtime is not
installed on this PC" with an "Install protected runtime" button. Click it
and approve the administrator prompt. Nothing is installed until you click it.
You can also run App\protected-runtime-setup.exe yourself and approve the
administrator prompt. Keep it in App, beside the other runtime files: copying
only that file elsewhere does not work. If Gesher reports that the protected
Android runtime is not installed on this PC (status 1060), install it either
way and try again.

The protected runtime needs the Microsoft Edge WebView2 Runtime installed for
all users. If it is missing, protected-runtime-setup.exe (and the Control
Center's button) says so before installing anything; install WebView2 for all
users as administrator, then try again. Hardware features depend on the
computer and on the permissions you grant.

This is an experimental runtime and its isolation has limits. Read
security-notice.txt (or security-notice.he.txt) before installing apps. Only
install apps you trust.

Portable mode does not add app shortcuts to the Windows Start menu or the
desktop, change file
associations or register app URL protocols. Internal Android intents still work.
Sign-in flows that return from an external browser through a custom URL scheme
need that scheme to be registered on the host; portable mode does not add it.
Windows notifications can still create per-user AppUserModelID metadata. Windows
and the apps can leave other host records, so portable mode is not a guarantee
that the computer will retain no traces.

The Control Center updater keeps the current portable runtime directory and Data.
To update manually with Setup, select portable mode and choose the existing App
directory (or the runtime directory of a flat portable installation). Back up Data
first. Never install the standard mode over a portable runtime directory.
A portable update replaces the runtime files in App and Gesher.exe and keeps Data.
Unlike the standard Setup, it does not install or update the protected runtime on
the PC, so apps keep running on the version installed earlier, and some apps or
actions may fail until it is updated. When the protected runtime installed on the
PC is older than this portable copy, the Control Center's home screen shows "The
protected runtime on this PC is older than this Gesher" with an "Update protected
runtime" button. Click it and approve the administrator prompt. Nothing is
updated until you click it. Updating stops the device and closes open Android
apps; if the device is running, the Control Center asks first. You can also run
App\protected-runtime-setup.exe again yourself and approve the administrator
prompt. The button does not appear when the installed version cannot be read.
