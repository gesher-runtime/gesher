# Gesher: Windows desktop integration (desktop polish track: drag & drop, rich clipboard, notifications)
set(_win_compat ${CMAKE_SOURCE_DIR}/compat/windows)

add_library(gesher_desktop_compat STATIC
  ${_win_compat}/drop_target.cc
  ${_win_compat}/clipboard_bridge.cc
  ${_win_compat}/clipboard_publication.cc
  ${_win_compat}/notifications.cc
  ${_win_compat}/android_heads_up.cc
  ${_win_compat}/window.cc)

target_include_directories(gesher_desktop_compat PUBLIC ${_win_compat}
  ${CMAKE_SOURCE_DIR}/compat/hwui/window
  ${CMAKE_SOURCE_DIR}/compat/devsvc
  ${AOSP_DIR}/libnativehelper/include_jni
  ${AOSP_DIR}/libnativehelper/include)
target_compile_options(gesher_desktop_compat PRIVATE -Wall -Wextra -Werror)
# Only the popup renderer needs the GDI declarations hidden by the host's NOGDI.
set_property(SOURCE ${_win_compat}/android_heads_up.cc APPEND PROPERTY COMPILE_OPTIONS -UNOGDI)
# These clipboard boundaries own C++ buffers and convert allocation failure to
# an unavailable receipt. Override the global AOSP -fno-exceptions only here.
set_property(SOURCE ${_win_compat}/clipboard_publication.cc
  ${_win_compat}/clipboard_bridge.cc APPEND PROPERTY COMPILE_OPTIONS -fexceptions)
target_link_libraries(gesher_desktop_compat PUBLIC ole32 uuid shell32 user32 gdiplus advapi32)

if(TARGET framework_runtime)
  target_link_libraries(framework_runtime PUBLIC gesher_desktop_compat)
endif()

# The installed device's clipboard (brokered_clipboard_wire.h): the desktop-user
# media host serves it, the private system server's WindowsHost natives ask it.
add_library(gesher_clipboard_broker STATIC ${_win_compat}/brokered_clipboard.cc)
target_include_directories(gesher_clipboard_broker PUBLIC ${_win_compat})
target_compile_options(gesher_clipboard_broker PRIVATE -Wall -Wextra -Werror -fexceptions)
target_link_libraries(gesher_clipboard_broker PUBLIC gesher_desktop_compat user32 wtsapi32)
if(TARGET framework_runtime)
  target_link_libraries(framework_runtime PUBLIC gesher_clipboard_broker)
  # WindowsHost's natives for it, registered in devsvc_natives.cc (System V).
  target_sources(framework_runtime PRIVATE ${_win_compat}/brokered_clipboard_jni.cc)
  set_property(SOURCE ${_win_compat}/brokered_clipboard_jni.cc APPEND PROPERTY COMPILE_OPTIONS -fexceptions)
endif()

if(TARGET gesher_window)
  target_link_libraries(gesher_window PUBLIC gesher_desktop_compat)
endif()

# Run OLE in a separate Windows process so its COM access rules never affect ART.
add_executable(gesher-drop-worker
  ${_win_compat}/drop_worker_main.cc
  ${_win_compat}/hosted_drop.cc
  ${_win_compat}/drop_leases.cc
  ${CMAKE_SOURCE_DIR}/compat/posix/src/rooted_storage.cc
  ${CMAKE_SOURCE_DIR}/compat/posix/src/internal.cc)
target_include_directories(gesher-drop-worker PRIVATE ${CMAKE_SOURCE_DIR}/compat/posix/include)
target_compile_options(gesher-drop-worker PRIVATE -Wall -Wextra -Werror)
target_link_options(gesher-drop-worker PRIVATE -municode)
target_link_libraries(gesher-drop-worker PRIVATE ole32 uuid shell32 user32 advapi32 mincore)
