// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include "../net/desktop_proxy_settings.h"
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace gesher::usb_storage {
// The loopback proxy endpoints of one desktop user's Windows proxy settings
// (desktop_proxy_settings.h). DesktopResources reads them as that user and
// publishes them here; each app's NativeNetworkPolicy of the same session
// reads them and admits exactly these endpoints (docs/sandbox.md). Subscribers
// are called outside this object's lock, on the publishing thread.
class LocalProxyEndpoints {
 public:
  using Endpoint = net::desktop_proxy::LocalEndpoint;
  std::vector<Endpoint> Current() const {
    std::lock_guard lock(mutex_);
    return endpoints_;
  }
  // Stores endpoints; when they changed, notifies every live subscriber.
  void Publish(std::vector<Endpoint> endpoints) {
    std::vector<std::pair<std::shared_ptr<void>, std::function<void()>>> notify;
    {
      std::lock_guard lock(mutex_);
      if (endpoints.size() > net::desktop_proxy::kMaxLocalEndpoints)
        endpoints.resize(net::desktop_proxy::kMaxLocalEndpoints);
      if (endpoints == endpoints_) return;
      endpoints_ = std::move(endpoints);
      for (auto at = subscribers_.begin(); at != subscribers_.end();) {
        auto owner = at->first.lock();
        if (!owner) { at = subscribers_.erase(at); continue; }
        notify.emplace_back(std::move(owner), at->second);
        ++at;
      }
    }
    for (auto& [owner, changed] : notify) changed();
  }
  // changed() runs only while owner is alive (the subscriber holds it).
  void Subscribe(std::weak_ptr<void> owner, std::function<void()> changed) {
    std::lock_guard lock(mutex_);
    for (auto at = subscribers_.begin(); at != subscribers_.end();)
      at = at->first.expired() ? subscribers_.erase(at) : at + 1;
    subscribers_.emplace_back(std::move(owner), std::move(changed));
  }

 private:
  mutable std::mutex mutex_;
  std::vector<Endpoint> endpoints_;
  std::vector<std::pair<std::weak_ptr<void>, std::function<void()>>> subscribers_;
};
}  // namespace gesher::usb_storage
