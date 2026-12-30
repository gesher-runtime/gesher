/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.os.ServiceManager;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.List;
import java.util.function.BooleanSupplier;

/**
 * Production CameraImageFallback, CameraImageSource, CameraSourceService (its answer and its
 * Binder round trip) and WindowsCamera's selected-image capture, over
 * tools/test_camera_image_picker.py's shims of the framework and of the server's Windows dialogs.
 */
public final class CameraImagePickerHost {
    private static int sChecks;

    private static void check(boolean ok, String message) {
        if (!ok) throw new AssertionError(message);
        sChecks++;
    }

    public static void main(String[] args) throws Exception {
        File temp = new File(args[0]);
        setting(temp);
        answers(temp);
        desktopChoice();
        binderRoundTrip(temp);
        clientChoices();
        frames();
        System.out.println("Camera image picker PASS: " + sChecks + " checks");
    }

    private static void setting(File temp) throws IOException {
        File data = new File(temp, "data");
        CameraImageFallback.sDataDirForTest = data.getPath();
        check(!CameraImageFallback.enabled(), "off without camera.properties");
        File props = new File(data, "system/camera.properties");
        props.getParentFile().mkdirs();
        Files.write(props.toPath(), "#Gesher camera settings\nimage_picker_fallback=true\n"
                .getBytes(StandardCharsets.UTF_8));
        check(CameraImageFallback.enabled(), "on with image_picker_fallback=true");
        Files.write(props.toPath(), "image_picker_fallback : TRUE\n".getBytes(StandardCharsets.UTF_8));
        check(CameraImageFallback.enabled(), "Properties syntax (colon, case) is accepted");
        Files.write(props.toPath(), "image_picker_fallback=false\n".getBytes(StandardCharsets.UTF_8));
        check(!CameraImageFallback.enabled(), "off with image_picker_fallback=false");
        CameraImageFallback.sDataDirForTest = null;
    }

    /** A scripted Windows question and file picker. */
    static final class FakeUi implements CameraSourceService.Ui {
        boolean available = true;
        int answer;
        String path;
        final List<String> calls = new ArrayList<>();

        @Override public boolean available() { return available; }

        @Override public int ask(String requester, String title, String[] labels,
                BooleanSupplier active) {
            throw new AssertionError("the camera source question is asked without the app's process");
        }

        @Override public int ask(String requester, String title, String[] labels, int ownerPid,
                BooleanSupplier active) {
            calls.add("ask:" + requester + ":" + labels.length + ":" + ownerPid);
            return answer;
        }

        @Override public String pick(String title, int ownerPid, BooleanSupplier active) {
            calls.add("pick:" + ownerPid);
            if (whilePicking != null) whilePicking.run();
            return path;
        }

        Runnable whilePicking;
        boolean refuse;
        CameraImageSource.Framing framing = CameraImageSource.Framing.DEFAULT;
        boolean cancelFraming;

        @Override public File resolve(String windowsPath) throws IOException {
            if (refuse) throw new IOException("Android data/obb is not selectable");
            return new File(windowsPath);
        }

        int lastFrameWidth;
        int lastFrameHeight;

        @Override public CameraImageSource.Framing frame(String title, File file, int frameWidth,
                int frameHeight, int ownerPid, BooleanSupplier active) {
            calls.add("frame:" + ownerPid);
            lastFrameWidth = frameWidth;
            lastFrameHeight = frameHeight;
            return cancelFraming ? null : framing;
        }
    }

    static final class FakeCallers implements CameraSourceService.Callers {
        boolean granted = true;
        boolean attached = true;

        @Override public String packageOf(int pid, int uid) {
            if (pid == 666) throw new SecurityException("unknown caller");
            return "com.example.bank";
        }

        @Override public boolean cameraGranted(int pid, int uid) { return granted; }

        @Override public boolean attached(int pid) { return attached; }
    }

    private static void answers(File temp) throws IOException {
        File image = new File(temp, "cheque.jpg");
        Files.write(image.toPath(), new byte[] {(byte) 0xFF, (byte) 0xD8, (byte) 0xFF, 1, 2, 3});
        FakeUi ui = new FakeUi();
        FakeCallers callers = new FakeCallers();
        boolean[] enabled = {false};
        CameraSourceService service = new CameraSourceService(callers, ui, () -> enabled[0]);

        CameraSourceService.Answer a = service.answer(10, 10010, "0", true);
        check(a.kind == CameraImageSource.Selection.CAMERA && ui.calls.isEmpty(),
                "setting off: a PC camera opens without a question");
        a = service.answer(10, 10010, CameraImageSource.DEVICE_ID, false);
        check(a.kind == CameraImageSource.Selection.CANCELLED && ui.calls.isEmpty(),
                "setting off: no selected-image camera");

        enabled[0] = true;
        boolean refused = false;
        try {
            service.answer(666, 10666, "0", true);
        } catch (SecurityException expected) {
            refused = true;
        }
        check(refused && ui.calls.isEmpty(), "an unknown caller is refused before any dialog");
        callers.granted = false;
        refused = false;
        try {
            service.answer(10, 10010, "0", true);
        } catch (SecurityException expected) {
            refused = true;
        }
        check(refused && ui.calls.isEmpty(), "without the CAMERA grant there is no question");
        callers.granted = true;

        ui.available = false;
        SystemServer.LOG.clear();
        a = service.answer(10, 10010, "0", true);
        check(a.kind == CameraImageSource.Selection.CAMERA && ui.calls.isEmpty(),
                "no dialog on this desktop: the PC camera");
        // #987: the camera opened with no question and no line in the log.
        check(SystemServer.LOG.equals(List.of("camera source: com.example.bank: no question dialog"
                + " (unavailable on this desktop), using the camera")),
                "no dialog on this desktop is logged: " + SystemServer.LOG);
        ui.available = true;

        ui.answer = IntentChooser.UNAVAILABLE;
        SystemServer.LOG.clear();
        a = service.answer(10, 10010, "0", true);
        check(a.kind == CameraImageSource.Selection.CAMERA, "an unavailable dialog: the PC camera");
        check(SystemServer.LOG.equals(List.of("camera source: com.example.bank: no question dialog"
                + " (it did not open), using the camera")),
                "a dialog that did not open is logged: " + SystemServer.LOG);
        ui.calls.clear();
        ui.answer = 0;
        SystemServer.LOG.clear();
        a = service.answer(10, 10010, "0", true);
        check(a.kind == CameraImageSource.Selection.CAMERA
                && ui.calls.equals(List.of("ask:com.example.bank:2:10")),
                "the user chose the camera: asked with the app's package, owned by its process, no file picker");
        check(SystemServer.LOG.equals(List.of("camera source: com.example.bank, camera 0: the PC camera")),
                "the user's choice of the camera is logged: " + SystemServer.LOG);
        ui.calls.clear();
        ui.answer = -1;
        SystemServer.LOG.clear();
        a = service.answer(10, 10010, "0", true);
        check(a.kind == CameraImageSource.Selection.CANCELLED && ui.calls.size() == 1,
                "a cancelled question cancels without a file picker");
        check(SystemServer.LOG.equals(List.of("camera source: com.example.bank: the question was cancelled")),
                "a cancelled question is logged: " + SystemServer.LOG);

        ui.calls.clear();
        ui.answer = 1;
        ui.path = image.getPath();
        a = service.answer(10, 10010, "0", true);
        check(a.kind == CameraImageSource.Selection.IMAGE && image.equals(a.image)
                && ui.calls.equals(List.of("ask:com.example.bank:2:10", "pick:10", "frame:10")),
                "the user chose an image: the file picker and framing preview, owned by the app's process");

        ui.calls.clear();
        a = service.answer(10, 10010, CameraImageSource.DEVICE_ID, false);
        check(a.kind == CameraImageSource.Selection.IMAGE
                && ui.calls.equals(List.of("pick:10", "frame:10")),
                "the selected-image camera goes straight to the file picker and framing preview");

        ui.cancelFraming = true;
        a = service.answer(10, 10010, CameraImageSource.DEVICE_ID, false);
        check(a.kind == CameraImageSource.Selection.CANCELLED,
                "cancelling the framing preview cancels the selection");
        ui.cancelFraming = false;

        ui.path = null;
        a = service.answer(10, 10010, CameraImageSource.DEVICE_ID, false);
        check(a.kind == CameraImageSource.Selection.CANCELLED, "a cancelled file picker cancels");
        ui.path = new File(temp, "missing.jpg").getPath();
        a = service.answer(10, 10010, CameraImageSource.DEVICE_ID, false);
        check(a.kind == CameraImageSource.Selection.CANCELLED, "a missing file is not an image");
        ui.path = temp.getPath();
        a = service.answer(10, 10010, CameraImageSource.DEVICE_ID, false);
        check(a.kind == CameraImageSource.Selection.CANCELLED, "a directory is not an image");
        File text = new File(temp, "notes.jpg");
        Files.write(text.toPath(), "just text, named .jpg".getBytes(StandardCharsets.UTF_8));
        ui.path = text.getPath();
        a = service.answer(10, 10010, CameraImageSource.DEVICE_ID, false);
        check(a.kind == CameraImageSource.Selection.CANCELLED,
                "a file that is not an image is not delivered, whatever its name");
        ui.path = image.getPath();
        ui.refuse = true;
        a = service.answer(10, 10010, CameraImageSource.DEVICE_ID, false);
        check(a.kind == CameraImageSource.Selection.CANCELLED,
                "a selection the document picker would refuse (Android/data...) is not delivered");
        ui.refuse = false;
        check(CameraSourceService.isImage(image), "a JPEG is an image");

        // One question at a time: a second caller while one waits is not asked.
        CameraSourceService.Answer[] second = new CameraSourceService.Answer[1];
        ui.whilePicking = () -> {
            try {
                second[0] = service.answer(11, 10011, CameraImageSource.DEVICE_ID, false);
            } catch (IOException e) {
                throw new AssertionError(e);
            }
        };
        ui.calls.clear();
        a = service.answer(10, 10010, CameraImageSource.DEVICE_ID, false);
        ui.whilePicking = null;
        check(a.kind == CameraImageSource.Selection.IMAGE
                && second[0].kind == CameraImageSource.Selection.CANCELLED
                && ui.calls.equals(List.of("pick:10", "frame:10")),
                "a question while another is open is refused without a dialog");
        a = service.answer(11, 10011, CameraImageSource.DEVICE_ID, false);
        check(a.kind == CameraImageSource.Selection.IMAGE, "the next question is asked once the first is answered");

        callers.attached = false;
        a = service.answer(10, 10010, CameraImageSource.DEVICE_ID, false);
        check(a.kind == CameraImageSource.Selection.CANCELLED,
                "an image chosen after the app's process left is not delivered");
    }

    private static boolean refusedArgument(Runnable call) {
        try {
            call.run();
            return false;
        } catch (IllegalArgumentException expected) {
            return true;
        }
    }

    private interface Encoding { String rows() throws IOException; }

    private static boolean tooLong(Encoding call) {
        try {
            call.rows();
            return false;
        } catch (IOException expected) {
            return expected.getMessage().contains("too long for a desktop request");
        }
    }

    private static boolean refusedAnswer(String[] answer, boolean[] enabled, String reason) {
        try {
            DesktopFiles.chosen(answer, enabled);
            return false;
        } catch (IOException expected) {
            return reason == null || expected.getMessage().contains(reason);
        }
    }

    private static String repeat(char c, int count) {
        return String.valueOf(c).repeat(count);
    }

    /**
     * The installed device's question goes to the desktop-user helper (#987): the rows
     * DesktopFiles sends it (desktop_choice_wire.h, also pinned by
     * tests/native/desktop_filesystem_host_test.cc) and the answers it accepts.
     */
    private static void desktopChoice() throws IOException {
        String[] labels = {"Use the PC camera", "a:12:b"};
        check(DesktopFiles.chooseRows("com.example.bank", "Camera or image from the PC?", labels,
                new boolean[] {true, false}, 4242).equals("117:Use the PC camera06:a:12:b"),
                "rows: selectable flag, UTF-16 length, ':' and the text, digits and colons kept");
        check(DesktopFiles.chooseRows("p", "t", new String[] {"\u05de\u05e6\u05dc\u05de\u05d4"},
                new boolean[] {true}, 0).equals("15:\u05de\u05e6\u05dc\u05de\u05d4"),
                "a Hebrew row counts UTF-16 units; owner 0 is no owner window");
        String[] many = new String[DesktopFiles.CHOOSE_MAX_ROWS];
        java.util.Arrays.fill(many, "r");
        check(DesktopFiles.chooseRows("p", "t", many, new boolean[many.length], 1).length()
                == 4 * many.length, "the most rows the dialog shows");
        boolean[] one = {true};
        check(refusedArgument(() -> rows(null, "t", new String[] {"r"}, one, 1))
                && refusedArgument(() -> rows("", "t", new String[] {"r"}, one, 1))
                && refusedArgument(() -> rows(repeat('p', 1025), "t", new String[] {"r"}, one, 1))
                && refusedArgument(() -> rows("p", null, new String[] {"r"}, one, 1))
                && refusedArgument(() -> rows("p", repeat('t', 2049), new String[] {"r"}, one, 1))
                && refusedArgument(() -> rows("p", "t\0", new String[] {"r"}, one, 1))
                && refusedArgument(() -> rows("p", "t", new String[0], new boolean[0], 1))
                && refusedArgument(() -> rows("p", "t", new String[257], new boolean[257], 1))
                && refusedArgument(() -> rows("p", "t", new String[] {"r", "s"}, one, 1))
                && refusedArgument(() -> rows("p", "t", new String[] {null}, one, 1))
                && refusedArgument(() -> rows("p", "t", new String[] {""}, one, 1))
                && refusedArgument(() -> rows("p", "t", new String[] {"a\0b"}, one, 1))
                && refusedArgument(() -> rows("p", "t", new String[] {repeat('r', 2049)}, one, 1))
                && refusedArgument(() -> rows("p", "t", new String[] {"r"}, one, -1)),
                "a question outside the helper's bounds is refused before it is sent");
        String[] long16 = new String[16];
        java.util.Arrays.fill(long16, repeat('r', 2048));
        check(tooLong(() -> DesktopFiles.chooseRows("p", "t", long16, new boolean[16], 1)),
                "a question longer than one desktop request is an IOException (no dialog)");

        boolean[] both = {true, true};
        check(DesktopFiles.chosen(new String[] {"1", "0"}, both) == 1, "the chosen row");
        check(DesktopFiles.chosen(new String[] {"0", "0"}, both) == 0, "the first row");
        check(DesktopFiles.chosen(new String[] {"-1", "0"}, both) == IntentChooser.CANCELED,
                "a cancelled question");
        check(DesktopFiles.chosen(new String[0], both) == IntentChooser.CANCELED,
                "an ended caller's question is a cancel");
        check(refusedAnswer(new String[] {"-3", "1400"}, both, "showed no dialog (Windows error 1400)"),
                "no dialog in the desktop session is an IOException with the Windows error");
        check(refusedAnswer(null, both, null) && refusedAnswer(new String[] {"1"}, both, null)
                && refusedAnswer(new String[] {"2", "0"}, both, null)
                && refusedAnswer(new String[] {"-2", "0"}, both, null)
                && refusedAnswer(new String[] {"+1", "0"}, both, null)
                && refusedAnswer(new String[] {" 1", "0"}, both, null)
                && refusedAnswer(new String[] {"1", "-5"}, both, null)
                && refusedAnswer(new String[] {"1", "0", "0"}, both, null)
                && refusedAnswer(new String[] {"99999999999", "0"}, both, null),
                "an answer that is not a row, a cancel or no dialog is refused");
        check(refusedAnswer(new String[] {"1", "0"}, new boolean[] {true, false}, "row 1 is disabled")
                && DesktopFiles.chosen(new String[] {"0", "0"}, new boolean[] {true, false}) == 0,
                "an answer naming a disabled row is refused; the enabled row is accepted");

        desktopChoiceRouting();
    }

    /** A recorded kChoose call: what DesktopFiles passed its native. */
    private static final class NativeCall {
        String requester, title, rows;
        int ownerPid = -1;
        BooleanSupplier active;
    }

    private interface Answer { String[] answer() throws IOException; }

    private static DesktopFiles.ChooseNative helper(NativeCall call, Answer answer) {
        return (requester, title, rows, ownerPid, active) -> {
            call.requester = requester;
            call.title = title;
            call.rows = rows;
            call.ownerPid = ownerPid;
            call.active = active;
            return answer.answer();
        };
    }

    /**
     * IntentChooser.HOST's installed-device path (#987): DesktopFiles.chooseOrUnavailable
     * hands the question to the helper's native and answers UNAVAILABLE, with a log line,
     * when no dialog was shown, so CameraSourceService falls back to the camera with a
     * reason in the log.
     */
    private static void desktopChoiceRouting() {
        DesktopFiles.ChooseNative real = DesktopFiles.chooseNative;
        String[] labels = {"Use the PC camera", "Choose an image from the PC"};
        boolean[] enabled = {true, true};
        BooleanSupplier active = () -> true;
        try {
            NativeCall call = new NativeCall();
            DesktopFiles.chooseNative = helper(call, () -> new String[] {"1", "0"});
            SystemServer.LOG.clear();
            int row = DesktopFiles.chooseOrUnavailable("com.example.bank", "Camera or image?",
                    labels, enabled, 4242, active, SystemServer::log);
            check(row == 1 && "com.example.bank".equals(call.requester)
                    && "Camera or image?".equals(call.title)
                    && "117:Use the PC camera127:Choose an image from the PC".equals(call.rows)
                    && call.ownerPid == 4242 && call.active == active && SystemServer.LOG.isEmpty(),
                    "the requester, title, rows, owner pid and lifetime reach the helper's native: "
                            + call.rows + " " + call.ownerPid + " " + SystemServer.LOG);

            DesktopFiles.chooseNative = helper(call, () -> new String[] {"-1", "0"});
            check(DesktopFiles.chooseOrUnavailable("com.example.bank", "t", labels, enabled, 1, active, SystemServer::log)
                    == IntentChooser.CANCELED && SystemServer.LOG.isEmpty(),
                    "a cancel in the desktop session is a cancel, not logged as no dialog");

            DesktopFiles.chooseNative = helper(call, () -> new String[] {"-3", "5"});
            check(DesktopFiles.chooseOrUnavailable("com.example.bank", "t", labels, enabled, 1, active, SystemServer::log)
                    == IntentChooser.UNAVAILABLE
                    && SystemServer.LOG.equals(List.of("intent chooser: com.example.bank: no dialog in"
                            + " the desktop session: the desktop session showed no dialog (Windows error 5)")),
                    "no dialog in the desktop session is UNAVAILABLE with the Windows error logged: "
                            + SystemServer.LOG);

            SystemServer.LOG.clear();
            DesktopFiles.chooseNative = helper(call, () -> {
                throw new IOException("The pipe has been ended");
            });
            check(DesktopFiles.chooseOrUnavailable("com.example.bank", "t", labels, enabled, 1, active, SystemServer::log)
                    == IntentChooser.UNAVAILABLE
                    && SystemServer.LOG.equals(List.of("intent chooser: com.example.bank: no dialog in"
                            + " the desktop session: The pipe has been ended")),
                    "an unreachable helper is UNAVAILABLE, logged: " + SystemServer.LOG);

            SystemServer.LOG.clear();
            DesktopFiles.chooseNative = helper(call, () -> new String[] {"1", "0"});
            check(DesktopFiles.chooseOrUnavailable("com.example.bank", "t", labels,
                    new boolean[] {true, false}, 1, active, SystemServer::log) == IntentChooser.UNAVAILABLE
                    && SystemServer.LOG.equals(List.of("intent chooser: com.example.bank: no dialog in"
                            + " the desktop session: Invalid desktop choice answer: row 1 is disabled")),
                    "a disabled row in the helper's answer is no answer, logged: " + SystemServer.LOG);

            // The real native is not registered in this JVM: an UnsatisfiedLinkError, as on a
            // runtime without services_natives.cc's registration, is UNAVAILABLE too.
            SystemServer.LOG.clear();
            DesktopFiles.chooseNative = real;
            check(DesktopFiles.chooseOrUnavailable("com.example.bank", "t", labels, enabled, 1, active, SystemServer::log)
                    == IntentChooser.UNAVAILABLE && SystemServer.LOG.size() == 1
                    && SystemServer.LOG.get(0).startsWith(
                            "intent chooser: com.example.bank: no dialog in the desktop session: ")
                    && SystemServer.LOG.get(0).contains("com.gesher.server.DesktopFiles.nativeChoose("),
                    "a native that is not linked is UNAVAILABLE, logged: " + SystemServer.LOG);
        } finally {
            DesktopFiles.chooseNative = real;
            SystemServer.LOG.clear();
        }
    }

    private static void rows(String requester, String title, String[] labels, boolean[] enabled,
            int ownerPid) {
        try {
            DesktopFiles.chooseRows(requester, title, labels, enabled, ownerPid);
        } catch (IOException unexpected) {
            throw new AssertionError(unexpected);
        }
    }

    private static void binderRoundTrip(File temp) throws IOException {
        File image = new File(temp, "photo.png");
        byte[] bytes = "\u0089PNG\r\n\u001a\n and the rest of the file".getBytes(StandardCharsets.ISO_8859_1);
        Files.write(image.toPath(), bytes);
        FakeUi ui = new FakeUi();
        ui.answer = 1;
        ui.path = image.getPath();
        ui.framing = CameraImageSource.Framing.of(0.75f, 0.10f, -0.05f);
        boolean[] enabled = {true};
        CameraSourceService service = new CameraSourceService(new FakeCallers(), ui, () -> enabled[0]);
        ServiceManager.services.put(CameraSourceService.NAME, service);
        try {
            android.os.Binder.callingPid = 10;
            CameraImageSource.Host client = CameraSourceService.CLIENT;
            check(client.enabled(), "the setting reaches the app's process over Binder");
            CameraImageSource.Selection s = client.choose("0", true, 1280, 720);
            check(s.kind == CameraImageSource.Selection.IMAGE
                    && java.util.Arrays.equals(bytes, s.image)
                    && Math.abs(s.framing.scale - 0.75f) < 1e-5f
                    && Math.abs(s.framing.offsetX - 0.10f) < 1e-5f
                    && Math.abs(s.framing.offsetY + 0.05f) < 1e-5f
                    && ui.lastFrameWidth == 1280 && ui.lastFrameHeight == 720
                    && s.framing.referenceWidth == 1280 && s.framing.referenceHeight == 720,
                    "the selected file's bytes, framing and frame size arrive through Binder");
            check(android.os.ParcelFileDescriptor.OPEN.get() == 0,
                    "the descriptor is closed once read");
            ui.answer = 0;
            s = client.choose("0", true);
            check(s.kind == CameraImageSource.Selection.CAMERA, "the camera answer arrives");
            ui.answer = -1;
            s = client.choose("0", true);
            check(s.kind == CameraImageSource.Selection.CANCELLED, "the cancel arrives");
            android.os.Binder.callingPid = 666;
            s = client.choose("0", true);
            check(s.kind == CameraImageSource.Selection.CAMERA,
                    "a refused caller is not asked; its PC camera opens as without the setting");
            s = client.choose(CameraImageSource.DEVICE_ID, false);
            check(s.kind == CameraImageSource.Selection.CANCELLED,
                    "a refused caller gets no selected image");
        } finally {
            ServiceManager.services.remove(CameraSourceService.NAME);
            android.os.Binder.callingPid = 0;
        }
        CameraImageSource.Selection none = CameraSourceService.CLIENT.choose("0", true);
        check(none.kind == CameraImageSource.Selection.CAMERA,
                "without the service a PC camera opens as without the setting");
        none = CameraSourceService.CLIENT.choose(CameraImageSource.DEVICE_ID, false);
        check(none.kind == CameraImageSource.Selection.CANCELLED,
                "without the service there is no selected image");
    }

    /** A scripted server side for CameraImageSource. */
    static final class FakeHost implements CameraImageSource.Host {
        boolean enabled = true;
        CameraImageSource.Selection next;
        int asked;

        @Override public boolean enabled() { return enabled; }

        @Override public CameraImageSource.Selection choose(String cameraId, boolean physical) {
            asked++;
            return next;
        }
    }

    private static void clientChoices() throws Exception {
        FakeHost host = new FakeHost();
        CameraImageSource.Host saved = CameraImageSource.sHost;
        CameraImageSource.sHost = host;
        try {
            List<WindowsCamera.Device> none = List.of();
            check(CameraImageSource.withPicker(none, false).isEmpty(), "setting off: no extra camera");
            List<WindowsCamera.Device> list = CameraImageSource.withPicker(none, true);
            check(list.size() == 1 && CameraImageSource.DEVICE_ID.equals(list.get(0).id)
                    && list.get(0).isRearFacing() && !list.get(0).autofocus,
                    "setting on: a fixed-focus rear camera, last");

            byte[] encoded = {1, 2, 3, 4};
            host.next = new CameraImageSource.Selection(CameraImageSource.Selection.IMAGE, encoded);
            CameraImageSource.Choice choice = new CameraImageSource.Choice();
            WindowsCamera.Capture first = CameraImageSource.open(CameraImageSource.DEVICE_ID, 641, 479, choice);
            check(first.width == 640 && first.height == 478, "an image frame has even dimensions");
            first.close();
            WindowsCamera.Capture picture = CameraImageSource.open(CameraImageSource.DEVICE_ID, 1280, 960, choice);
            check(picture.width == 1280 && host.asked == 1,
                    "a picture or another size keeps the client's image: asked once");
            picture.close();
            int decodes = android.graphics.BitmapFactory.decodes;
            CameraImageSource.open(CameraImageSource.DEVICE_ID, 1280, 960, choice).close();
            check(android.graphics.BitmapFactory.decodes == decodes,
                    "the same size reuses the image's frame instead of decoding it again");
            check(choice.image(), "the client's frames are an image (fixed focus)");
            CameraImageSource.open(CameraImageSource.DEVICE_ID, 640, 480, new CameraImageSource.Choice()).close();
            check(host.asked == 2, "a new client is asked again");

            host.asked = 0;
            host.next = CameraImageSource.Selection.NONE;
            CameraImageSource.Choice cancelled = new CameraImageSource.Choice();
            for (int i = 0; i < 3; i++) {
                int hr = 0;
                try {
                    CameraImageSource.open(CameraImageSource.DEVICE_ID, 640, 480, cancelled);
                } catch (WindowsCamera.OpenException e) {
                    hr = e.hr;
                }
                check(hr == CameraImageSource.ERROR_CANCELLED, "a cancelled client's opens fail");
            }
            check(host.asked == 1, "a cancel is not asked again on every frame or reopen");
            check(!cancelled.image(), "a cancelled client has no image");
            cancelled.resetCancelled();
            host.next = CameraImageSource.Selection.USE_CAMERA;
            check(CameraImageSource.decide("0", cancelled).kind == CameraImageSource.Selection.CAMERA
                    && host.asked == 2, "after a reset (the app starts the preview again) it is asked again");
            cancelled.resetCancelled();
            CameraImageSource.decide("0", cancelled);
            check(host.asked == 2, "a reset forgets only a cancel");

            host.asked = 0;
            host.next = CameraImageSource.Selection.USE_CAMERA;
            CameraImageSource.Selection s = CameraImageSource.decide(CameraImageSource.DEVICE_ID,
                    new CameraImageSource.Choice());
            check(s.kind == CameraImageSource.Selection.CANCELLED,
                    "the selected-image camera has no camera to fall back to");

            host.asked = 0;
            host.enabled = false;
            s = CameraImageSource.decide("0", new CameraImageSource.Choice());
            check(s.kind == CameraImageSource.Selection.CAMERA && host.asked == 0,
                    "setting off: a PC camera is opened without asking");
            host.enabled = true;
            host.next = CameraImageSource.Selection.USE_CAMERA;
            CameraImageSource.Choice camera = new CameraImageSource.Choice();
            CameraImageSource.decide("0", camera);
            s = CameraImageSource.decide("0", camera);
            check(s.kind == CameraImageSource.Selection.CAMERA && host.asked == 1,
                    "the camera answer is kept for the client");
        } finally {
            CameraImageSource.sHost = saved;
        }
    }

    private static void frames() throws Exception {
        byte[] nv12 = CameraImageSource.toNv12(new byte[] {1, 2, 3}, 64, 48);
        check(nv12.length == 64 * 48 * 3 / 2, "NV12 is width*height*3/2 bytes");
        boolean any = false;
        for (byte b : nv12) any |= b != 0;
        check(any, "the frame carries the image");
        android.media.ExifInterface.orientation = android.media.ExifInterface.ORIENTATION_ROTATE_90;
        int transformed = android.graphics.Bitmap.transformed;
        CameraImageSource.toNv12(new byte[] {1, 2, 3}, 64, 48);
        check(android.graphics.Bitmap.transformed == transformed + 1,
                "an EXIF orientation is applied before scaling, as Windows shows the photo");
        android.media.ExifInterface.orientation = android.media.ExifInterface.ORIENTATION_NORMAL;
        CameraImageSource.toNv12(new byte[] {1, 2, 3}, 64, 48);
        check(android.graphics.Bitmap.transformed == transformed + 1, "an upright image is not transformed");

        // Framing zoom-out and pan: 320x240 into 64x48 (base scale 0.2) with 0.5x zoom and +0.25x, -0.25y pan.
        CameraImageSource.Framing zoomedOut = CameraImageSource.Framing.of(0.5f, 0.25f, -0.25f);
        CameraImageSource.toNv12(new byte[] {1, 2, 3}, 64, 48, zoomedOut);
        android.graphics.RectF dst = android.graphics.Canvas.lastDst;
        check(dst != null
                && Math.abs((dst.right - dst.left) - 32f) < 1e-3f
                && Math.abs((dst.bottom - dst.top) - 24f) < 1e-3f
                && Math.abs(dst.left - 32f) < 1e-3f
                && Math.abs(dst.top - 0f) < 1e-3f,
                "framing scale and pan position the image on black margins");
        framingGeometry();
        CameraImageSource.Framing clamped = CameraImageSource.Framing.of(Float.NaN, 5f, -5f);
        check(clamped.scale == 1.0f && clamped.offsetX == 1.0f && clamped.offsetY == -1.0f,
                "invalid or out-of-range framing values are clamped");
        int[] quad = {0xFFFF0000, 0xFF0000FF, 0xFF0000FF, 0xFFFF0000};
        byte[] q = CameraImageSource.argbToNv12(quad, 2, 2);
        byte[] red = CameraImageSource.argbToNv12(new int[] {0xFFFF0000, 0xFFFF0000, 0xFFFF0000, 0xFFFF0000}, 2, 2);
        check((q[4] & 0xFF) != (red[4] & 0xFF), "chroma averages its 2x2 block");
        int[] white = new int[4];
        java.util.Arrays.fill(white, 0xFFFFFFFF);
        byte[] w = CameraImageSource.argbToNv12(white, 2, 2);
        check((w[0] & 0xFF) == 235 && (w[4] & 0xFF) == 128 && (w[5] & 0xFF) == 128,
                "white is Y 235, U and V 128 (BT.601 limited range)");
        boolean rejected = false;
        try {
            CameraImageSource.toNv12(new byte[] {1}, 63, 48);
        } catch (IllegalArgumentException expected) {
            rejected = true;
        }
        check(rejected, "odd NV12 dimensions are refused");
        boolean undecodable = false;
        try {
            CameraImageSource.toNv12(new byte[0], 64, 48);
        } catch (IOException expected) {
            undecodable = true;
        }
        check(undecodable, "an image Android cannot decode is an error");

        WindowsCamera.Capture capture = WindowsCamera.Capture.ofFrame(nv12, 64, 48);
        byte[] frame = new byte[nv12.length];
        check(capture.read(frame) == 0 && java.util.Arrays.equals(nv12, frame),
                "each read is the image's frame");
        check(capture.focus(WindowsCamera.Capture.FOCUS_GET, null) == 0x80004001,
                "an image has no focus control (E_NOTIMPL)");
        capture.close();
        check(capture.read(frame) == 0x80004004, "a closed image capture reads E_ABORT");
        boolean mismatch = false;
        try {
            WindowsCamera.Capture.ofFrame(new byte[10], 64, 48);
        } catch (IllegalArgumentException expected) {
            mismatch = true;
        }
        check(mismatch, "a frame shorter than its size is refused");
    }

    /** Pan limits, a framing carried to another frame size, and the decoded area's size. */
    private static void framingGeometry() throws IOException {
        // Same aspect (320x240 in 64x48), fit: no pan is possible; the image stays put.
        float[] at = CameraImageSource.place(320, 240, 64, 48, CameraImageSource.Framing.of(1f, 1f, -1f));
        check(Math.abs(at[1]) < 1e-3f && Math.abs(at[2]) < 1e-3f,
                "an image that fills the frame cannot be dragged out of it");
        // Zoomed in 2x: pan stops where the image's edge meets the frame's (half a frame).
        at = CameraImageSource.place(320, 240, 64, 48, CameraImageSource.Framing.of(2f, 1f, 0f));
        check(Math.abs(at[0] - 0.4f) < 1e-4f && Math.abs(at[1] - 0f) < 1e-3f,
                "a zoomed-in image pans until its edge meets the frame's, no further");
        // Zoomed out 0.5x: the image stays inside the frame (touches its edge at most).
        at = CameraImageSource.place(320, 240, 64, 48, CameraImageSource.Framing.of(0.5f, -1f, 1f));
        check(Math.abs(at[1] - 0f) < 1e-3f && Math.abs(at[2] - 24f) < 1e-3f,
                "a zoomed-out image stays inside the frame");
        check(CameraImageSource.visible(320, 240, 64, 48, at[0], at[1], at[2]) != null,
                "no framing leaves the frame black");

        // Framed in a 4:3 preview (64x48), rendered in a 16:9 picture (64x36): the same
        // image point stays at the centre and the whole previewed view is inside the frame.
        CameraImageSource.Framing chosen = CameraImageSource.Framing.of(2f, 0.25f, 0f).withReference(64, 48);
        float[] ref = CameraImageSource.place(320, 240, 64, 48, chosen);
        float[] out = CameraImageSource.place(320, 240, 64, 36, chosen);
        float refCx = (32f - ref[1]) / ref[0];
        float outCx = (32f - out[1]) / out[0];
        float refCy = (24f - ref[2]) / ref[0];
        float outCy = (18f - out[2]) / out[0];
        check(Math.abs(refCx - outCx) < 1e-2f && Math.abs(refCy - outCy) < 1e-2f,
                "another frame size keeps the image point the user centred");
        check(Math.abs(out[0] - ref[0] * 0.75f) < 1e-4f,
                "another frame size keeps all of the previewed view in the frame");
        float[] same = CameraImageSource.place(320, 240, 64, 48, chosen);
        check(java.util.Arrays.equals(ref, same), "the preview's own size renders as previewed");

        // Every EXIF orientation maps a shown rectangle to stored pixels and back.
        boolean roundTrips = true;
        for (int tag = 1; tag <= 8; tag++) {
            boolean quarter = CameraImageSource.quarterTurn(tag);
            int sw = quarter ? 240 : 320, sh = quarter ? 320 : 240;
            float[] shown = {10f, 20f, 50f, 70f};
            int[] stored = CameraImageSource.storedRect(tag, 320, 240, shown);
            float[] back = CameraImageSource.shownRect(tag, 320, 240, stored);
            roundTrips &= stored[0] >= 0 && stored[2] <= 320 && stored[1] >= 0 && stored[3] <= 240
                    && Math.abs(back[0] - 10f) < 1e-3f && Math.abs(back[1] - 20f) < 1e-3f
                    && Math.abs(back[2] - 50f) < 1e-3f && Math.abs(back[3] - 70f) < 1e-3f
                    && back[2] <= sw && back[3] <= sh;
        }
        check(roundTrips, "each EXIF orientation maps the shown area to its stored pixels");

        // Memory: the decoded area of an 8000x6000 photo in a 2592x1944 frame. Before, a 250%
        // zoom decoded the whole photo at sample 1 (48 MP, 192 MB ARGB) where the fitted
        // photo took sample 2 (12 MP, 48 MB); now only the visible part is decoded.
        long fitPixels = decodedPixels(8000, 6000, 2592, 1944, 1f);
        long zoomPixels = decodedPixels(8000, 6000, 2592, 1944, 2.5f);
        long maxZoomPixels = decodedPixels(8000, 6000, 2592, 1944, 3f);
        System.out.println("framing memory (8000x6000 photo, 2592x1944 frame): fit "
                + fitPixels * 4 / 1000000 + " MB, 250% " + zoomPixels * 4 / 1000000
                + " MB, 300% " + maxZoomPixels * 4 / 1000000 + " MB ARGB (was 192 MB at 250%)");
        check(fitPixels == 4000L * 3000L, "a fitted photo decodes at the coarsest sample that fills the frame");
        check(zoomPixels == 3200L * 2400L, "a 250% zoom decodes only the visible 3200x2400 of the photo");
        check(zoomPixels < fitPixels && maxZoomPixels < fitPixels,
                "zooming in costs no more memory than the fitted photo");

        // The production path decodes that region (a smaller photo, as the test heap is small).
        android.graphics.BitmapFactory.boundsWidth = 1600;
        android.graphics.BitmapFactory.boundsHeight = 1200;
        try {
            CameraImageSource.toNv12(new byte[] {1, 2, 3}, 320, 240,
                    CameraImageSource.Framing.of(2.5f, 0f, 0f));
            android.graphics.Rect r = android.graphics.BitmapRegionDecoder.lastRect;
            check(r.left == 480 && r.top == 360 && r.right == 1120 && r.bottom == 840
                    && android.graphics.BitmapRegionDecoder.lastSample == 2
                    && android.graphics.BitmapFactory.lastPixels == 320L * 240L,
                    "toNv12 decodes only the visible region at its sample");
            android.graphics.BitmapRegionDecoder.unsupported = true;
            CameraImageSource.toNv12(new byte[] {1, 2, 3}, 320, 240,
                    CameraImageSource.Framing.of(2.5f, 0f, 0f));
            check(android.graphics.BitmapFactory.lastPixels == 800L * 600L,
                    "without a region decoder (BMP, GIF) the whole image is decoded and cropped");
        } finally {
            android.graphics.BitmapRegionDecoder.unsupported = false;
            android.graphics.BitmapFactory.boundsWidth = 320;
            android.graphics.BitmapFactory.boundsHeight = 240;
        }
    }

    /** The pixels toNv12 decodes for a {@code pw} x {@code ph} photo at {@code zoom}. */
    private static long decodedPixels(int pw, int ph, int fw, int fh, float zoom) {
        float[] at = CameraImageSource.place(pw, ph, fw, fh, CameraImageSource.Framing.of(zoom, 0f, 0f));
        float[] shown = CameraImageSource.visible(pw, ph, fw, fh, at[0], at[1], at[2]);
        int[] stored = CameraImageSource.storedRect(1, pw, ph, shown);
        int sample = CameraImageSource.sampleFor(at[0]);
        return (long) ((stored[2] - stored[0]) / sample) * ((stored[3] - stored[1]) / sample);
    }
}
