// Only the standalone CI window/COM harness links this file, like
// sys/eventfd.h beside it. The production window reaches three host
// integrations whose real sources need gesher-base, the Binder broker or JNI:
// the process's Binder endpoint, the guest drop channel and the OLE drop
// target that forwards drags to Android. The probe process has no startup
// record, so the real endpoint would report a host (non-guest) process; the
// stand-ins keep that path and register no drop target. The declarations come
// from the real headers, so a signature change there still fails this build.
// Full ci.yml links the real sources.
#include <gesher/binder_endpoint.h>
#include <gesher/drop_mount.h>

#include "drop_target.h"

namespace gesher {
namespace binder_endpoint {

Binding& Current() {
  static Binding binding;
  return binding;
}

}  // namespace binder_endpoint

namespace drop_mount {

class Channel::State {};

std::shared_ptr<Channel> Channel::Attach(HWND) { return nullptr; }
Channel::~Channel() = default;
bool Channel::Poll(Event*) { return false; }
void Channel::Close() {}
void Channel::Detach() {}
bool Channel::Detached() const { return true; }

}  // namespace drop_mount

namespace windows {

HRESULT RegisterWindowDropTarget(HWND hwnd) { return hwnd == nullptr ? E_INVALIDARG : S_OK; }
HRESULT RevokeWindowDropTarget(HWND hwnd) { return hwnd == nullptr ? E_INVALIDARG : S_OK; }
void DispatchDragToSession(HWND, int, float, float, const std::vector<std::wstring>*,
                           const std::wstring&, bool, bool) {}

}  // namespace windows
}  // namespace gesher
