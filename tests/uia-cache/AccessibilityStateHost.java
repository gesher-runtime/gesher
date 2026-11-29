/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
import android.view.accessibility.AccessibilityEvent;
import android.view.accessibility.AccessibilityManager;
import android.view.accessibility.IAccessibilityManagerClient;

import com.gesher.app.accessibility.AccessibilityService;
import com.gesher.app.accessibility.UiaBridge;

import java.util.ArrayList;
import java.util.List;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;

/** Tests the production client state and event mask with injected Windows readings. */
public final class AccessibilityStateHost {
    private static final int ENABLED = AccessibilityManager.STATE_FLAG_ACCESSIBILITY_ENABLED;
    private static final int CONTRAST = AccessibilityManager.STATE_FLAG_HIGH_TEXT_CONTRAST_ENABLED;

    private static final class Client extends IAccessibilityManagerClient.Default {
        final List<Integer> states = new ArrayList<>();
        final List<Integer> eventMasks = new ArrayList<>();

        @Override public void setState(int state) {
            states.add(state);
        }

        @Override public void setRelevantEventTypes(int mask) {
            eventMasks.add(mask);
        }
    }

    private static void check(boolean pass, String message) {
        if (!pass) throw new AssertionError(message);
    }

    private static void checkClientSnapshot(AccessibilityService service, int flags, int eventMask) {
        long snapshot = service.addClient(null, 0);
        check((int) (snapshot >>> 32) == flags, "new client state: " + flags);
        check((int) snapshot == eventMask, "new client event mask: " + eventMask);
    }

    public static void main(String[] args) throws Exception {
        Constructor<AccessibilityService> constructor = AccessibilityService.class.getDeclaredConstructor();
        constructor.setAccessible(true);
        AccessibilityService service = constructor.newInstance();
        Method update = AccessibilityService.class.getDeclaredMethod(
                "updateState", boolean.class, int.class, boolean.class);
        update.setAccessible(true);
        Field libraryLoaded = UiaBridge.class.getDeclaredField("sLoaded");
        libraryLoaded.setAccessible(true);

        Client client = new Client();
        service.addClient(client, 0);
        update.invoke(service, false, -1, false);
        checkClientSnapshot(service, 0, 0);
        update.invoke(service, false, 1, false);
        update.invoke(service, false, 1, false);
        update.invoke(service, false, -1, false);
        checkClientSnapshot(service, CONTRAST, 0);
        check(client.states.equals(List.of(CONTRAST)), "contrast and read failure transitions");
        check(client.eventMasks.isEmpty(), "contrast did not enable accessibility events");
        check(libraryLoaded.get(null) == null, "contrast did not start UI Automation");

        libraryLoaded.set(null, Boolean.FALSE); // No Windows native calls in this fixture.
        update.invoke(service, true, 1, false);
        checkClientSnapshot(service, ENABLED | CONTRAST, AccessibilityEvent.TYPES_ALL_MASK);
        update.invoke(service, true, 0, false);
        checkClientSnapshot(service, ENABLED, AccessibilityEvent.TYPES_ALL_MASK);
        update.invoke(service, false, 0, false);
        checkClientSnapshot(service, 0, 0);
        check(client.states.equals(List.of(CONTRAST, ENABLED | CONTRAST, ENABLED, 0)),
                "screen reader and contrast affect independent state bits");
        check(client.eventMasks.equals(List.of(AccessibilityEvent.TYPES_ALL_MASK, 0)),
                "only screen reader changes affect event masks");
        System.out.println("PASS accessibility host state, callbacks and event masks");
    }
}
