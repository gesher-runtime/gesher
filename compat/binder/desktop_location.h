// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once

// Called by the desktop helper on its COM STA. Only the authenticated private
// SystemServer can ask the broker to perform these operations. The
// background check of Windows' location setting reads no coordinate, shows
// no prompt and does not wait.
//
// ILocation (LocationApi) answers first. Where it has no latitude/longitude
// report (REPORT_NOT_SUPPORTED, as on Windows 11 build 26300) or no class at
// all, Windows.Devices.Geolocation answers instead: the API Microsoft
// recommends in place of the Location API, which the direct runtime reads
// through compat/devices/location_win.cc (docs/devices.md, issue #901).
// There the check is AppCapability's CheckAccess and a Geolocator's
// LocationStatus; only a fix (an Android app asking for a location) calls
// RequestAccessAsync, the one call that lets Windows show its own one-time
// location prompt, and the helper keeps one such request until Windows
// answers it.
#include <windows.h>
#include <locationapi.h>
// Supply the two Win32 sensor property keys even when the SDK's
// import libraries have no definitions for them.
#include <initguid.h>
#include <sensors.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <iterator>
#include <string>
#include <type_traits>
#include <vector>

#include "../devices/geolocation_abi.h"
#include "../devices/winrt.h"
#include "desktop_filesystem_wire.h"

namespace gesher::desktop_location {
using Microsoft::WRL::ComPtr;
using Values = std::vector<std::wstring>;

inline bool Milliseconds(const std::wstring& text, DWORD maximum, DWORD* result) {
  if (text.empty() || text.size() > 10) return false;
  uint64_t value = 0;
  for (auto c : text) {
    if (c < L'0' || c > L'9') return false;
    value = value * 10 + c - L'0';
  }
  if (value > maximum) return false;
  *result = static_cast<DWORD>(value);
  return true;
}

// The step a failure's reply names (Query): each step records its name as it
// starts, so that the step that returned the HRESULT is the last one named.
inline void Step(const char** step, const char* name) {
  if (step) *step = name;
}

// For a failure's reply: whether this thread impersonates ("impersonating",
// "own" when it runs on the process token, as the helper always does) and the
// process token's elevation type (default, full, limited). Issue #964's fixes
// failed with ERROR_NO_TOKEN, which is what Windows answers where a caller
// asks for a thread token that the thread does not have.
inline std::wstring TokenContext() {
  std::wstring text = L"thread=";
  HANDLE token = nullptr;
  if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) {
    CloseHandle(token);
    text += L"impersonating";
  } else {
    text += GetLastError() == ERROR_NO_TOKEN ? L"own" : L"unknown";
  }
  text += L" elevation=";
  token = nullptr;
  TOKEN_ELEVATION_TYPE type{};
  DWORD size = 0;
  const bool read = OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) &&
                    GetTokenInformation(token, TokenElevationType, &type, sizeof(type), &size);
  if (token) CloseHandle(token);
  text += !read                               ? L"unknown"
          : type == TokenElevationTypeFull    ? L"full"
          : type == TokenElevationTypeLimited ? L"limited"
          : type == TokenElevationTypeDefault ? L"default"
                                              : L"unknown";
  return text;
}

// The callback wakes the STA. Fetch the actual report and re-check
// access there to keep the report inside one COM apartment.
class Wake final : public ILocationEvents {
 public:
  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (id != __uuidof(IUnknown) && id != __uuidof(ILocationEvents)) return E_NOINTERFACE;
    *out = static_cast<ILocationEvents*>(this);
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG left = --refs_;
    if (!left) delete this;
    return left;
  }
  HRESULT STDMETHODCALLTYPE OnLocationChanged(REFIID, ILocationReport*) override {
    SetEvent(event);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnStatusChanged(REFIID, LOCATION_REPORT_STATUS) override {
    SetEvent(event);
    return S_OK;
  }

 private:
  ~Wake() {
    if (event) CloseHandle(event);
  }
  std::atomic<ULONG> refs_{1};
};

inline std::wstring Decimal(double value) {
  char text[64];
  const auto written = std::to_chars(std::begin(text), std::end(text), value);
  return {text, written.ptr};
}

inline HRESULT Read(ILocation* service, DWORD age, Values* values) {
  ComPtr<ILocationReport> report;
  HRESULT hr = service->GetReport(__uuidof(ILatLongReport), &report);
  if (FAILED(hr)) return hr;
  if (hr != S_OK || !report) return E_UNEXPECTED;
  ComPtr<ILatLongReport> point;
  hr = report.As(&point);
  if (FAILED(hr)) return hr;
  if (!point) return E_UNEXPECTED;
  SYSTEMTIME time{};
  FILETIME file{}, now{};
  if (FAILED(hr = report->GetTimestamp(&time))) return hr;
  if (!SystemTimeToFileTime(&time, &file)) return E_INVALIDARG;
  GetSystemTimeAsFileTime(&now);
  const auto millis = [](FILETIME t) {
    return ((static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime) / 10000;
  };
  constexpr uint64_t epoch = 11644473600000ULL;
  const uint64_t stamp = millis(file), current = millis(now);
  if (stamp <= epoch || stamp > current || current - stamp > age) return HRESULT_FROM_WIN32(ERROR_NO_DATA);
  double lat = NAN, lon = NAN, radius = NAN, altitude = NAN, error = NAN;
  if (FAILED(hr = point->GetLatitude(&lat)) || FAILED(hr = point->GetLongitude(&lon)) ||
      FAILED(hr = point->GetErrorRadius(&radius)))
    return hr;
  if (!std::isfinite(lat) || std::abs(lat) > 90 || !std::isfinite(lon) || std::abs(lon) > 180 ||
      !std::isfinite(radius) || radius < 0)
    return E_INVALIDARG;
  const bool height = point->GetAltitude(&altitude) == S_OK && std::isfinite(altitude);
  const bool vertical =
      height && point->GetAltitudeError(&error) == S_OK && std::isfinite(error) && error >= 0;
  // These optional sensor properties are expressed in degrees true and
  // knots. Android expects degrees true and metres per second.
  auto motion = [&](REFPROPERTYKEY key, double scale) -> std::wstring {
    PROPVARIANT value{};
    const HRESULT result = report->GetValue(key, &value);
    const double number = value.vt == VT_R8 ? value.dblVal : -1;
    PropVariantClear(&value);
    if (result != S_OK || !std::isfinite(number) || number < 0 ||
        (key == SENSOR_DATA_TYPE_TRUE_HEADING_DEGREES && number > 360))
      return L"NaN";
    return Decimal(number * scale);
  };
  *values = {L"0",
             Decimal(lat),
             Decimal(lon),
             Decimal(radius),
             height ? Decimal(altitude) : L"NaN",
             vertical ? Decimal(error) : L"NaN",
             motion(SENSOR_DATA_TYPE_TRUE_HEADING_DEGREES, 1),
             motion(SENSOR_DATA_TYPE_SPEED_KNOTS, 1852.0 / 3600.0),
             std::to_wstring(stamp - epoch)};
  return S_OK;
}

inline HRESULT Status(ILocation* service, LOCATION_REPORT_STATUS* state) {
  const HRESULT hr = service->GetReportStatus(__uuidof(ILatLongReport), state);
  if (FAILED(hr)) return hr;
  if (hr != S_OK) return E_UNEXPECTED;
  if (*state == REPORT_ACCESS_DENIED) return E_ACCESSDENIED;
  if (*state == REPORT_NOT_SUPPORTED) return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
  if (*state != REPORT_RUNNING && *state != REPORT_INITIALIZING) return E_FAIL;
  return S_OK;
}

// `deadline` is the GetTickCount64 time by which the fix ends (Answer's).
// `step` (optional) names the step a failure comes from.
template <class Live>
HRESULT Fix(ILocation* service, bool high, DWORD age, ULONGLONG deadline, Live live, Values* values,
            const char** step = nullptr) {
  LOCATION_REPORT_STATUS state{};
  Step(step, "location-api.status");
  HRESULT hr = Status(service, &state);
  if (FAILED(hr)) return hr;
  if (!live()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
  const auto& type = __uuidof(ILatLongReport);
  Step(step, "location-api.accuracy");
  hr = service->SetDesiredAccuracy(type,
                                   high ? LOCATION_DESIRED_ACCURACY_HIGH : LOCATION_DESIRED_ACCURACY_DEFAULT);
  if (FAILED(hr)) return hr;
  Step(step, "location-api.register");
  ComPtr<Wake> signal;
  signal.Attach(new Wake);
  if (!signal->event) return HRESULT_FROM_WIN32(GetLastError());
  hr = service->RegisterForReport(signal.Get(), type, 0);
  if (FAILED(hr)) return hr;
  struct Stop {
    ILocation* service;
    ~Stop() { service->UnregisterForReport(__uuidof(ILatLongReport)); }
  } stop{service};
  // Windows may report RUNNING before GetReport has any data. Wait for
  // updates, periodically checking the authenticated client's lifetime.
  while (live()) {
    Step(step, "location-api.status");
    if (FAILED(hr = Status(service, &state))) return hr;
    if (state == REPORT_RUNNING) {
      Values result;
      Step(step, "location-api.report");
      hr = Read(service, age, &result);
      if (hr == S_OK) {
        if (!live()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
        hr = Status(service, &state);
        if (FAILED(hr)) return hr;
        if (state != REPORT_RUNNING) return HRESULT_FROM_WIN32(ERROR_NO_DATA);
        values->swap(result);
        return S_OK;
      }
      if (hr != HRESULT_FROM_WIN32(ERROR_NO_DATA)) return hr;
    }
    Step(step, "location-api.wait");
    const auto now = GetTickCount64();
    if (now >= deadline) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    DWORD index = 0;
    hr = CoWaitForMultipleHandles(0, static_cast<DWORD>(std::min<ULONGLONG>(deadline - now, 500)), 1,
                                  &signal->event, &index);
    if (FAILED(hr) && hr != RPC_S_CALLPENDING) return hr;
  }
  return HRESULT_FROM_WIN32(ERROR_CANCELLED);
}

inline bool Unsupported(HRESULT hr) { return hr == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED); }

// Windows.Devices.Geolocation, for a Windows whose ILocation cannot report a
// position.
//
// The status check (the SystemServer's refreshAccess: at start, every 10 s
// and before it reuses a cached position) never prompts and never waits:
// AppCapability's CheckAccess for "location" and a new Geolocator's
// LocationStatus, without RequestAccessAsync. Only a fix, which an Android
// app's own location request starts, calls RequestAccessAsync; on a Windows
// that asks before a desktop app first uses the location, that is when
// Windows shows its one-time prompt (docs/devices.md).
namespace geo = gesher::devices::geolocation;
struct Geolocation {
  ComPtr<geo::IGeolocatorStatics> statics;
  ComPtr<geo::IGeolocator> locator;
  // Null where Windows has no AppCapability (before Windows 10 1903) or
  // does not make one for this process; LocationStatus then answers alone.
  ComPtr<geo::IAppCapability> capability;
};

// GeolocationAccessStatus Unspecified: Windows recorded no decision for this
// request (its prompt dismissed or not shown, for instance). It is not a
// denial, so the SystemServer does not take Windows' location as switched
// off and does not offer its settings page; the next fix asks again.
inline const HRESULT kAccessUndecided = HRESULT_FROM_WIN32(ERROR_NOT_READY);

// Await's polling interval while Windows completes an operation.
constexpr DWORD kPoll = 50;
// How far a position wait runs past Windows' own time-out, so that Windows'
// answer is the one seen.
constexpr DWORD kPositionGrace = 250;

// The location capability's consent, where Windows has AppCapability. A
// failure leaves `capability` null.
inline void OpenCapability(Geolocation* geolocation) {
  namespace winrt = gesher::devices::winrt;
  ComPtr<geo::IAppCapabilityStatics> statics;
  if (FAILED(winrt::GetActivationFactory(geo::kAppCapability, geo::IID_IAppCapabilityStatics,
                                         reinterpret_cast<void**>(statics.GetAddressOf()))) ||
      !statics)
    return;
  winrt::HSTRING name = nullptr;
  if (FAILED(winrt::CreateString(geo::kLocationCapability, std::size(geo::kLocationCapability) - 1, &name)))
    return;
  geo::IAppCapability* created = nullptr;
  const HRESULT hr = statics->Create(name, &created);
  winrt::DeleteString(name);
  if (SUCCEEDED(hr))
    geolocation->capability.Attach(created);
  else if (created)
    created->Release();
}

inline HRESULT OpenGeolocation(Geolocation* geolocation) {
  namespace winrt = gesher::devices::winrt;
  HRESULT hr =
      winrt::GetActivationFactory(geo::kGeolocator, geo::IID_IGeolocatorStatics,
                                  reinterpret_cast<void**>(geolocation->statics.ReleaseAndGetAddressOf()));
  if (FAILED(hr)) return hr;
  if (!geolocation->statics) return E_POINTER;
  ComPtr<winrt::IInspectable> instance;
  hr = winrt::ActivateInstance(geo::kGeolocator, instance.GetAddressOf());
  if (FAILED(hr)) return hr;
  if (!instance) return E_POINTER;
  hr = instance->QueryInterface(geo::IID_IGeolocator,
                                reinterpret_cast<void**>(geolocation->locator.ReleaseAndGetAddressOf()));
  if (SUCCEEDED(hr) && !geolocation->locator) hr = E_POINTER;
  if (SUCCEEDED(hr)) OpenCapability(geolocation);
  return hr;
}

// Whether Windows is still working on an asynchronous operation.
inline bool Running(IUnknown* operation) {
  namespace winrt = gesher::devices::winrt;
  ComPtr<winrt::IAsyncInfo> info;
  int status = geo::kError;
  return SUCCEEDED(operation->QueryInterface(winrt::IID_IAsyncInfo,
                                             reinterpret_cast<void**>(info.GetAddressOf()))) &&
         info && SUCCEEDED(info->get_Status(&status)) && status == geo::kStarted;
}

// Windows completes the operation on its own threads. Wait on this STA
// without blocking COM calls into it, polling every kPoll ms and checking the
// authenticated client's lifetime as the ILocation wait does. A time-out or a
// gone client cancels the operation unless `cancel` is false.
template <class Live>
HRESULT Await(IUnknown* operation, DWORD timeout, Live live, bool cancel = true) {
  namespace winrt = gesher::devices::winrt;
  ComPtr<winrt::IAsyncInfo> info;
  HRESULT hr = operation->QueryInterface(winrt::IID_IAsyncInfo,
                                         reinterpret_cast<void**>(info.GetAddressOf()));
  if (FAILED(hr)) return hr;
  if (!info) return E_POINTER;
  HANDLE idle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!idle) return HRESULT_FROM_WIN32(GetLastError());
  struct Close {
    HANDLE handle;
    ~Close() { CloseHandle(handle); }
  } close{idle};
  const auto stop = [&](HRESULT result) {
    if (cancel) info->Cancel();
    return result;
  };
  const auto deadline = GetTickCount64() + timeout;
  auto checked = GetTickCount64();
  for (;;) {
    int status = geo::kStarted;
    if (FAILED(hr = info->get_Status(&status))) return hr;
    if (status == geo::kCompleted) return S_OK;
    if (status == geo::kCanceled) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    if (status != geo::kStarted) {
      HRESULT code = E_FAIL;
      if (FAILED(info->get_ErrorCode(&code)) || SUCCEEDED(code)) code = E_FAIL;
      return code;
    }
    const auto now = GetTickCount64();
    if (now >= deadline) return stop(HRESULT_FROM_WIN32(ERROR_TIMEOUT));
    if (now - checked >= 500) {
      if (!live()) return stop(HRESULT_FROM_WIN32(ERROR_CANCELLED));
      checked = GetTickCount64();
    }
    DWORD index = 0;
    hr = CoWaitForMultipleHandles(0, static_cast<DWORD>(std::min<ULONGLONG>(deadline - now, kPoll)), 1,
                                  &idle, &index);
    if (FAILED(hr) && hr != RPC_S_CALLPENDING) return stop(hr);
  }
}

// Geolocator.RequestAccessAsync while Windows has not answered it: at most
// one per helper, which every fix shares until Windows answers. A fix that
// runs out of time, or whose caller is gone, leaves it running and Windows'
// prompt up: cancelling it would take the prompt away from the user reading
// it, and a new request per fix would ask again. Once Windows has answered,
// the next fix asks afresh, which Windows answers at once from the user's
// decision as it then is (a denial given after an earlier fix gave up
// included). Used on the helper's STA only.
class AccessRequest {
 public:
  using Operation = gesher::devices::winrt::IAsyncOperation<int>;

  // The request Windows is still answering, or a new one.
  HRESULT Get(geo::IGeolocatorStatics* statics, ComPtr<Operation>* out) {
    Settle();
    if (!operation_) {
      Operation* started = nullptr;
      const HRESULT hr = statics->RequestAccessAsync(&started);
      if (FAILED(hr) || !started) {
        if (started) started->Release();
        return FAILED(hr) ? hr : E_POINTER;
      }
      operation_ = started;
    }
    *out = operation_;
    return S_OK;
  }
  // Forgets the request once Windows has answered it (or ended it).
  void Settle() {
    if (operation_ && !Running(operation_)) Clear();
  }
  void Clear() {
    if (operation_) operation_->Release();
    operation_ = nullptr;
  }
  bool pending() const { return operation_ != nullptr; }

 private:
  // One reference. Deliberately no destructor: a request still running when
  // the helper exits ends with its process, after COM is gone.
  Operation* operation_ = nullptr;
};

// The helper process's one AccessRequest: no exit-time release.
static_assert(std::is_trivially_destructible_v<AccessRequest>);
inline AccessRequest& HelperAccess() {
  static AccessRequest access;
  return access;
}

// AppCapability's AppCapabilityAccessStatus for "location" (CheckAccess: no
// prompt), or -1 without one.
inline int Consent(const Geolocation& geolocation) {
  int access = -1;
  if (!geolocation.capability || FAILED(geolocation.capability->CheckAccess(&access))) return -1;
  return access;
}
inline bool Refused(int access) {
  return access == geo::kCapabilityDeniedByUser || access == geo::kCapabilityDeniedBySystem;
}

// Prompt-free and without waiting (the status channel's deadline is 5 s and a
// binder thread waits for its reply): the desktop user's consent as
// AppCapability records it, then a new Geolocator's LocationStatus, as the
// ILocation statuses the private server reads.
//  - DeniedByUser, DeniedBySystem: E_ACCESSDENIED.
//  - UserPromptRequired: Windows has not asked yet. REPORT_RUNNING unless
//    there is no location service, so that an app's request reaches the fix,
//    whose RequestAccessAsync lets Windows ask (a Geolocator that has not
//    asked may read Disabled meanwhile).
//  - Allowed, NotDeclaredByApp, any other value or no AppCapability:
//    LocationStatus decides. Disabled (location off, or denied):
//    E_ACCESSDENIED; NotAvailable (no location service): ERROR_NOT_SUPPORTED;
//    Initializing: REPORT_INITIALIZING; Ready, NoData, NotInitialized:
//    REPORT_RUNNING.
inline HRESULT GeoStatus(const Geolocation& geolocation, LOCATION_REPORT_STATUS* state) {
  const int access = Consent(geolocation);
  if (Refused(access)) return E_ACCESSDENIED;
  int position = -1;
  const HRESULT hr = geolocation.locator->get_LocationStatus(&position);
  if (FAILED(hr)) return hr;
  if (position == geo::kNotAvailable) return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
  if (access == geo::kCapabilityUserPromptRequired) {
    *state = REPORT_RUNNING;
    return S_OK;
  }
  switch (position) {
    case geo::kDisabled:
      return E_ACCESSDENIED;
    case geo::kInitializing:
      *state = REPORT_INITIALIZING;
      return S_OK;
    case geo::kReady:
    case geo::kNoData:
    case geo::kNotInitialized:
      *state = REPORT_RUNNING;
      return S_OK;
    default:
      return E_UNEXPECTED;
  }
}

// RequestAccessAsync's answer within `timeout`, through the shared
// AccessRequest: S_OK when allowed, E_ACCESSDENIED when denied,
// kAccessUndecided without a decision, ERROR_TIMEOUT while Windows' prompt
// is still unanswered (the request stays pending for the next fix).
// `step` (optional) names the step a failure comes from: the call itself
// (request-access), Windows' asynchronous answer (access-wait) or its result.
template <class Live>
HRESULT GeoAccess(const Geolocation& geolocation, AccessRequest& access, DWORD timeout, Live live,
                  const char** step = nullptr) {
  ComPtr<AccessRequest::Operation> request;
  Step(step, "geolocation.request-access");
  HRESULT hr = access.Get(geolocation.statics.Get(), &request);
  if (FAILED(hr)) return hr;
  Step(step, "geolocation.access-wait");
  hr = Await(request.Get(), timeout, live, false);
  access.Settle();
  if (FAILED(hr)) return hr;
  Step(step, "geolocation.access-result");
  int answer = geo::kAccessUnspecified;
  if (FAILED(hr = request->GetResults(&answer))) return hr;
  if (answer == geo::kAccessAllowed) return S_OK;
  if (answer == geo::kAccessDenied) return E_ACCESSDENIED;
  return kAccessUndecided;  // Unspecified, or a value this build does not know
}

// An optional value of a Geocoordinate: NaN unless finite and in range.
inline std::wstring Optional(HRESULT got, gesher::devices::winrt::IReference<double>* reference,
                             double low, double high) {
  ComPtr<gesher::devices::winrt::IReference<double>> owned;
  owned.Attach(reference);
  double value = NAN;
  if (FAILED(got) || !owned || FAILED(owned->get_Value(&value)) || !std::isfinite(value) || value < low ||
      value > high)
    return L"NaN";
  return Decimal(value);
}

// One position by `deadline` (Windows' own GetGeopositionAsync with the
// caller's maximum age), with the same checks and reply as an ILocation fix:
// Windows' access answer before the request, which may wait for Windows'
// prompt within this fix's budget; the prompt-free status check before the
// reply (a permission withdrawn meanwhile gives E_ACCESSDENIED); no position
// older than `age` or in the future; Windows' coordinates, radius and UTC
// time, altitude, vertical accuracy, true heading and speed (m/s) when
// supplied.
//
// `geolocation` was opened before Windows' answer. Whether Windows updates
// a Geolocator made before the desktop user allowed the location is not
// documented (Microsoft's own sample makes its Geolocator once access is
// Allowed), and one that kept its earlier state would read Disabled. So the
// position comes from a Geolocator `open` makes after the answer, and the
// re-check from another one made after the position, with AppCapability's
// CheckAccess read again: only a refusal recorded then, or Disabled on that
// new Geolocator or on the one that found the position, denies. `step`
// (optional) names the step a failure comes from.
template <class Open, class Live>
HRESULT GeoFix(const Geolocation& geolocation, Open open, AccessRequest& access, bool high, DWORD age,
               ULONGLONG deadline, Live live, Values* values, const char** step = nullptr) {
  const auto left = [&]() -> DWORD {
    const auto now = GetTickCount64();
    return now >= deadline ? 0 : static_cast<DWORD>(deadline - now);
  };
  // A refusal Windows has recorded ends the fix before Windows is asked.
  // Anything else is RequestAccessAsync's to answer: LocationStatus may read
  // Disabled before Windows has asked the desktop user.
  Step(step, "geolocation.consent");
  if (Refused(Consent(geolocation))) return E_ACCESSDENIED;
  if (!live()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
  HRESULT hr = GeoAccess(geolocation, access, left(), live, step);
  if (FAILED(hr)) return hr;
  if (!live()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
  Geolocation allowed;
  Step(step, "geolocation.open");
  if (FAILED(hr = open(&allowed))) return hr;
  Step(step, "geolocation.position-request");
  const DWORD remaining = left();
  if (!remaining) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
  Step(step, "geolocation.accuracy");
  if (FAILED(hr = allowed.locator->put_DesiredAccuracy(high ? 1 : 0))) return hr;
  ComPtr<gesher::devices::winrt::IAsyncOperation<geo::IGeoposition*>> request;
  Step(step, "geolocation.position-request");
  hr = allowed.locator->GetGeopositionAsyncWithAgeAndTimeout(
      geo::TimeSpan{static_cast<int64_t>(age) * 10000},
      geo::TimeSpan{static_cast<int64_t>(remaining) * 10000}, request.GetAddressOf());
  if (FAILED(hr)) return hr;
  if (!request) return E_POINTER;
  Step(step, "geolocation.position-wait");
  if (FAILED(hr = Await(request.Get(), remaining + kPositionGrace, live))) return hr;
  ComPtr<geo::IGeoposition> position;
  Step(step, "geolocation.position-result");
  if (FAILED(hr = request->GetResults(position.GetAddressOf()))) return hr;
  if (!position) return E_POINTER;
  ComPtr<geo::IGeocoordinate> point;
  if (FAILED(hr = position->get_Coordinate(point.GetAddressOf()))) return hr;
  if (!point) return E_POINTER;
  Step(step, "geolocation.coordinate");
  double lat = NAN, lon = NAN, radius = NAN;
  geo::DateTime time{0};
  if (FAILED(hr = point->get_Latitude(&lat)) || FAILED(hr = point->get_Longitude(&lon)) ||
      FAILED(hr = point->get_Accuracy(&radius)) || FAILED(hr = point->get_Timestamp(&time)))
    return hr;
  if (!std::isfinite(lat) || std::abs(lat) > 90 || !std::isfinite(lon) || std::abs(lon) > 180 ||
      !std::isfinite(radius) || radius < 0)
    return E_INVALIDARG;
  FILETIME now{};
  GetSystemTimeAsFileTime(&now);
  constexpr uint64_t epoch = 11644473600000ULL;
  const uint64_t stamp = time.UniversalTime > 0 ? static_cast<uint64_t>(time.UniversalTime) / 10000 : 0;
  const uint64_t current = ((static_cast<uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime) / 10000;
  if (stamp <= epoch || stamp > current || current - stamp > age) return HRESULT_FROM_WIN32(ERROR_NO_DATA);
  gesher::devices::winrt::IReference<double>* reference = nullptr;
  HRESULT got = point->get_Altitude(&reference);
  const std::wstring altitude = Optional(got, reference, -HUGE_VAL, HUGE_VAL);
  reference = nullptr;
  got = point->get_AltitudeAccuracy(&reference);
  std::wstring vertical = Optional(got, reference, 0, HUGE_VAL);
  if (altitude == L"NaN") vertical = L"NaN";
  reference = nullptr;
  got = point->get_Heading(&reference);
  const std::wstring heading = Optional(got, reference, 0, 360);
  reference = nullptr;
  got = point->get_Speed(&reference);
  const std::wstring speed = Optional(got, reference, 0, HUGE_VAL);
  Values result{L"0",     Decimal(lat), Decimal(lon), Decimal(radius),
                altitude, vertical,     heading,      speed,
                std::to_wstring(stamp - epoch)};
  // Windows may have withdrawn the permission while the position was found.
  Step(step, "geolocation.recheck");
  if (!live()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
  Geolocation fresh;
  if (FAILED(hr = open(&fresh))) return hr;
  LOCATION_REPORT_STATUS state{};
  if (FAILED(hr = GeoStatus(fresh, &state))) return hr;
  int found = -1;
  if (SUCCEEDED(allowed.locator->get_LocationStatus(&found)) && found == geo::kDisabled)
    return E_ACCESSDENIED;
  values->swap(result);
  return S_OK;
}

// The longest one live() takes: filesystem_desktop_host asks the client
// whether its caller is still there and waits this long for the answer.
constexpr DWORD kLiveWait = 1500;
// A new helper's start before it reads the request.
constexpr DWORD kStartMargin = 1500;
// Once the deadline has passed: opening the re-check's Geolocator, reading
// its status and a last poll.
constexpr DWORD kOpenMargin = 500;

// The client waits desktop_filesystem_wire's kLocationFixWait (35 s) for a
// fix's whole exchange. kFixBudget bounds the fix's own waits, counted from
// Query's start: they end within 28 s. The rest of the client's wait is kept
// for what this budget does not bound: a new helper's start (kStartMargin);
// the host's live() before Query, a live() a wait is in when the deadline
// passes and the live() a fix makes before its reply (kLiveWait each); the
// time a position wait runs past Windows' own time-out (kPositionGrace); and
// opening the re-check's Geolocator (kOpenMargin).
constexpr DWORD kFixBudget = 28000;
static_assert(kFixBudget + kStartMargin + 3 * kLiveWait + kPositionGrace + kOpenMargin <=
              gesher::binder::desktop_filesystem_wire::kLocationFixWait);

// ILocation's answer, or Windows.Devices.Geolocation's where ILocation has
// no position report or does not exist (`legacy` null, `created` its error).
// A denial or any other ILocation answer stands. Without Geolocation the
// ILocation reason is the one reported. `access` is the helper's shared
// RequestAccessAsync, which only a fix uses. A fix's waits end `timeout` ms
// after it starts (once ILocation's status is read or Geolocation is
// opened), and by `budget` (GetTickCount64) at the latest. `step` (optional)
// names the step a failure comes from; where Geolocation does not open,
// ILocation's step with its reason.
template <class Open, class Live>
HRESULT Answer(bool fix, bool high, DWORD age, ULONGLONG budget, DWORD timeout, ILocation* legacy,
               HRESULT created, Open open, AccessRequest& access, Live live, Values* values,
               const char** step = nullptr) {
  const auto deadline = [&] { return std::min(budget, GetTickCount64() + timeout); };
  LOCATION_REPORT_STATUS state{};
  const char* const legacyStep = legacy ? "location-api.status" : "location-api.create";
  Step(step, legacyStep);
  const HRESULT hr = legacy ? Status(legacy, &state) : created;
  if (legacy && !Unsupported(hr)) {
    if (FAILED(hr)) return hr;
    if (fix) return Fix(legacy, high, age, deadline(), live, values, step);
    *values = {L"0", std::to_wstring(state)};
    return S_OK;
  }
  Geolocation geolocation;
  if (FAILED(open(&geolocation))) {
    Step(step, legacyStep);
    return hr;
  }
  if (fix) return GeoFix(geolocation, open, access, high, age, deadline(), live, values, step);
  Step(step, "geolocation.status");
  const HRESULT answer = GeoStatus(geolocation, &state);
  if (SUCCEEDED(answer)) *values = {L"0", std::to_wstring(state)};
  return answer;
}

// The request's arguments checked, then Answer with ILocation from `create`
// and Geolocation from `open`. A failure's reply is its HRESULT, the step it
// came from (Answer's names) and TokenContext, so that the SystemServer's log
// says which Windows call failed and on which token. A fix
// has its `timeout` ms from when it starts, so that creating ILocation or
// activating Geolocation does not shorten a short fix, and its waits end
// kFixBudget (28 s) after Query starts at the latest, which counts that setup
// too.
template <class Create, class Open, class Live>
DWORD Query(bool fix, const Values& args, DWORD flags, Create create, Open open, AccessRequest& access,
            Live live, Values* values) {
  const auto started = GetTickCount64();
  DWORD age = 0, timeout = 0;
  if (fix ? (args.size() != 2 || flags > 1 || !Milliseconds(args[0], 86400000, &age) ||
             !Milliseconds(args[1], 30000, &timeout) || !timeout)
          : (!args.empty() || flags))
    return ERROR_INVALID_PARAMETER;
  const ULONGLONG budget = started + kFixBudget;
  ComPtr<ILocation> service;
  const HRESULT created = create(&service);
  Values result;
  const char* step = nullptr;
  const HRESULT hr =
      Answer(fix, flags != 0, age, budget, timeout, SUCCEEDED(created) ? service.Get() : nullptr,
             FAILED(created) ? created : E_POINTER, open, access, live, &result, &step);
  if (FAILED(hr)) {
    const std::string name = step ? step : "unknown";
    *values = {std::to_wstring(hr), std::wstring(name.begin(), name.end()), TokenContext()};
  } else {
    values->swap(result);
  }
  return ERROR_SUCCESS;
}

template <class Live>
DWORD Query(bool fix, const Values& args, DWORD flags, Live live, Values* values) {
  const auto create = [](ComPtr<ILocation>* service) {
    return CoCreateInstance(__uuidof(Location), nullptr, CLSCTX_INPROC_SERVER,
                            IID_PPV_ARGS(service->ReleaseAndGetAddressOf()));
  };
  return Query(fix, args, flags, create, OpenGeolocation, HelperAccess(), live, values);
}
}  // namespace gesher::desktop_location
