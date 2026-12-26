/* Isolated installed-APK fixture: loading an ordinary ELF library must publish
 * the production ART symbol layer under the app's actual AppContainer token. */
int JNI_OnLoad(void* vm, void* reserved) {
    (void)vm;
    (void)reserved;
    return 0x00010006; /* JNI_VERSION_1_6, no registrations required. */
}
