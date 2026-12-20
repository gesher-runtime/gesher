// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once

// Called by the desktop helper on its COM STA. Only the authenticated private
// SystemServer can ask the broker to perform these operations. No coordinate
// read, and no prompt of Gesher's own, during the background check of
// Windows' location setting.
//
// ILocation (LocationApi) answers first. Where it has no latitude/longitude
// report (REPORT_NOT_SUPPORTED, as on Windows 11 build 26300) or no class at
// all, Windows.Devices.Geolocation answers instead: the API Microsoft
// recommends in place of the Location API, which the direct runtime reads
// through compat/devices/location_win.cc (docs/devices.md, issue #901).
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
#include <vector>

#include "../devices/geolocation_abi.h"
#include "../devices/winrt.h"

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

template <class Live>
HRESULT Fix(ILocation* service, bool high, DWORD age, DWORD timeout, Live live, Values* values) {
  LOCATION_REPORT_STATUS state{};
  HRESULT hr = Status(service, &state);
  if (FAILED(hr)) return hr;
  if (!live()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
  const auto& type = __uuidof(ILatLongReport);
  hr = service->SetDesiredAccuracy(type,
                                   high ? LOCATION_DESIRED_ACCURACY_HIGH : LOCATION_DESIRED_ACCURACY_DEFAULT);
  if (FAILED(hr)) return hr;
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
  const auto deadline = GetTickCount64() + timeout;
  while (live()) {
    if (FAILED(hr = Status(service, &state))) return hr;
    if (state == REPORT_RUNNING) {
      Values result;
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
// position. Access is RequestAccessAsync's answer for this desktop user: on a
// Windows that asks before a desktop app's first use of the location, the
// prompt is Windows' own, shown once (docs/devices.md).
namespace geo = gesher::devices::geolocation;
struct Geolocation {
  ComPtr<geo::IGeolocatorStatics> statics;
  ComPtr<geo::IGeolocator> locator;
};

// RequestAccessAsync answers at once once the user decided; an unanswered
// consent prompt must not hold the status channel past its deadline, nor
// the second check hold a found position past the fix channel's.
constexpr DWORD kAccessWait = 3000, kRecheckWait = 1500;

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
  return hr;
}

// Windows completes the operation on its own threads. Wait on this STA
// without blocking COM calls into it, checking the authenticated client's
// lifetime as the ILocation wait does; a time-out or a gone client cancels it.
template <class Live>
HRESULT Await(IUnknown* operation, DWORD timeout, Live live) {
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
    if (now >= deadline) {
      info->Cancel();
      return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }
    if (now - checked >= 500) {
      if (!live()) {
        info->Cancel();
        return HRESULT_FROM_WIN32(ERROR_CANCELLED);
      }
      checked = GetTickCount64();
    }
    DWORD index = 0;
    hr = CoWaitForMultipleHandles(0, static_cast<DWORD>(std::min<ULONGLONG>(deadline - now, 20)), 1,
                                  &idle, &index);
    if (FAILED(hr) && hr != RPC_S_CALLPENDING) {
      info->Cancel();
      return hr;
    }
  }
}

// Windows' answer for this desktop user, as the ILocation statuses the
// private server reads: E_ACCESSDENIED when Windows denies it (or turned the
// location off), ERROR_NOT_SUPPORTED without a location service, otherwise
// REPORT_INITIALIZING while Windows starts its sources and REPORT_RUNNING.
template <class Live>
HRESULT GeoStatus(const Geolocation& geolocation, DWORD wait, Live live, LOCATION_REPORT_STATUS* state) {
  ComPtr<gesher::devices::winrt::IAsyncOperation<int>> request;
  HRESULT hr = geolocation.statics->RequestAccessAsync(request.GetAddressOf());
  if (FAILED(hr)) return hr;
  if (!request) return E_POINTER;
  if (FAILED(hr = Await(request.Get(), wait, live))) return hr;
  int access = geo::kAccessUnspecified;
  if (FAILED(hr = request->GetResults(&access))) return hr;
  if (access == geo::kAccessDenied) return E_ACCESSDENIED;
  if (access != geo::kAccessAllowed) return E_FAIL;  // Unspecified is no permission
  int position = -1;
  if (FAILED(hr = geolocation.locator->get_LocationStatus(&position))) return hr;
  switch (position) {
    case geo::kDisabled:
      return E_ACCESSDENIED;
    case geo::kNotAvailable:
      return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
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

// One position within `timeout` (Windows' own GetGeopositionAsync with the
// caller's maximum age), with the same checks and reply as an ILocation fix:
// access before the request and again before the reply, no position older
// than `age` or in the future, Windows' coordinates, radius and UTC time,
// altitude, vertical accuracy, true heading and speed (m/s) when supplied.
template <class Live>
HRESULT GeoFix(const Geolocation& geolocation, bool high, DWORD age, DWORD timeout, Live live,
               Values* values) {
  const auto deadline = GetTickCount64() + timeout;
  const auto left = [&]() -> DWORD {
    const auto now = GetTickCount64();
    return now >= deadline ? 0 : static_cast<DWORD>(deadline - now);
  };
  LOCATION_REPORT_STATUS state{};
  HRESULT hr = GeoStatus(geolocation, std::min(kAccessWait, timeout), live, &state);
  if (FAILED(hr)) return hr;
  if (!live()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
  const DWORD remaining = left();
  if (!remaining) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
  if (FAILED(hr = geolocation.locator->put_DesiredAccuracy(high ? 1 : 0))) return hr;
  ComPtr<gesher::devices::winrt::IAsyncOperation<geo::IGeoposition*>> request;
  hr = geolocation.locator->GetGeopositionAsyncWithAgeAndTimeout(
      geo::TimeSpan{static_cast<int64_t>(age) * 10000},
      geo::TimeSpan{static_cast<int64_t>(remaining) * 10000}, request.GetAddressOf());
  if (FAILED(hr)) return hr;
  if (!request) return E_POINTER;
  // A little past Windows' own time-out, so that its answer is the one seen.
  if (FAILED(hr = Await(request.Get(), remaining + 250, live))) return hr;
  ComPtr<geo::IGeoposition> position;
  if (FAILED(hr = request->GetResults(position.GetAddressOf()))) return hr;
  if (!position) return E_POINTER;
  ComPtr<geo::IGeocoordinate> point;
  if (FAILED(hr = position->get_Coordinate(point.GetAddressOf()))) return hr;
  if (!point) return E_POINTER;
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
  if (!live()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
  if (FAILED(hr = GeoStatus(geolocation, kRecheckWait, live, &state))) return hr;
  if (!live()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
  values->swap(result);
  return S_OK;
}

// ILocation's answer, or Windows.Devices.Geolocation's where ILocation has
// no position report or does not exist (`legacy` null, `created` its error).
// A denial or any other ILocation answer stands. Without Geolocation the
// ILocation reason is the one reported.
template <class Open, class Live>
HRESULT Answer(bool fix, bool high, DWORD age, DWORD timeout, ILocation* legacy, HRESULT created, Open open,
               Live live, Values* values) {
  LOCATION_REPORT_STATUS state{};
  const HRESULT hr = legacy ? Status(legacy, &state) : created;
  if (legacy && !Unsupported(hr)) {
    if (FAILED(hr)) return hr;
    if (fix) return Fix(legacy, high, age, timeout, live, values);
    *values = {L"0", std::to_wstring(state)};
    return S_OK;
  }
  Geolocation geolocation;
  if (FAILED(open(&geolocation))) return hr;
  if (fix) return GeoFix(geolocation, high, age, timeout, live, values);
  const HRESULT answer = GeoStatus(geolocation, kAccessWait, live, &state);
  if (SUCCEEDED(answer)) *values = {L"0", std::to_wstring(state)};
  return answer;
}

template <class Live>
DWORD Query(bool fix, const Values& args, DWORD flags, Live live, Values* values) {
  DWORD age = 0, timeout = 0;
  if (fix ? (args.size() != 2 || flags > 1 || !Milliseconds(args[0], 86400000, &age) ||
             !Milliseconds(args[1], 30000, &timeout) || !timeout)
          : (!args.empty() || flags))
    return ERROR_INVALID_PARAMETER;
  ComPtr<ILocation> service;
  const HRESULT created =
      CoCreateInstance(__uuidof(Location), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&service));
  Values result;
  const HRESULT hr = Answer(fix, flags != 0, age, timeout, SUCCEEDED(created) ? service.Get() : nullptr,
                            FAILED(created) ? created : E_POINTER, OpenGeolocation, live, &result);
  if (FAILED(hr))
    *values = {std::to_wstring(hr)};
  else
    values->swap(result);
  return ERROR_SUCCESS;
}
}  // namespace gesher::desktop_location
