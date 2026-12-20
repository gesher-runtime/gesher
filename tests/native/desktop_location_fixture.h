// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Controlled COM sensor and Windows.Devices.Geolocation objects. The
// production helper's conversion, freshness, authorization, event lifetime,
// fallback choice and cancellation logic run unchanged.
#pragma once
#include <cstdlib>
#include <type_traits>
#include "../../compat/binder/desktop_location.h"

namespace location_fixture {
struct Sensor final : ILocation, ILatLongReport {
  ULONG refs = 1;
  bool registered = false, revoke = false, stale = false, high = false;
  unsigned reads = 0;
  LOCATION_REPORT_STATUS state = REPORT_RUNNING;
  HRESULT next = S_OK;
  double latitude = 12.123456789;
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (id != __uuidof(ILatLongReport)) return E_NOINTERFACE;
    *out = static_cast<ILatLongReport*>(this);
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override { return --refs; }
  HRESULT STDMETHODCALLTYPE RegisterForReport(ILocationEvents*, REFIID type, DWORD) override {
    if (registered || type != __uuidof(ILatLongReport)) return E_FAIL;
    registered = true;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE UnregisterForReport(REFIID) override {
    registered = false;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetReport(REFIID, ILocationReport** value) override {
    ++reads;
    if (FAILED(next)) return next;
    if (revoke) state = REPORT_ACCESS_DENIED;
    *value = static_cast<ILatLongReport*>(this);
    AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetReportStatus(REFIID, LOCATION_REPORT_STATUS* out) override {
    *out = state;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetReportInterval(REFIID, DWORD*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetReportInterval(REFIID, DWORD) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetDesiredAccuracy(REFIID, LOCATION_DESIRED_ACCURACY*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE SetDesiredAccuracy(REFIID, LOCATION_DESIRED_ACCURACY accuracy) override {
    high = accuracy == LOCATION_DESIRED_ACCURACY_HIGH;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE RequestPermissions(HWND, IID*, ULONG, BOOL) override { std::abort(); }
  HRESULT STDMETHODCALLTYPE GetSensorID(SENSOR_ID*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetTimestamp(SYSTEMTIME* out) override {
    GetSystemTime(out);
    if (stale) out->wYear = 2000;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetValue(REFPROPERTYKEY key, PROPVARIANT* value) override {
    if (key.pid != SENSOR_DATA_TYPE_TRUE_HEADING_DEGREES.pid && key.pid != SENSOR_DATA_TYPE_SPEED_KNOTS.pid)
      return E_NOTIMPL;
    value->vt = VT_R8;
    value->dblVal = key.pid == SENSOR_DATA_TYPE_SPEED_KNOTS.pid ? 10 : 42;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetLatitude(double* out) override {
    *out = latitude;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetLongitude(double* out) override {
    *out = -45.6789;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetErrorRadius(double* out) override {
    *out = 200;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetAltitude(double*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetAltitudeError(double*) override { return E_NOTIMPL; }
};

namespace winrt = gesher::devices::winrt;
namespace geo = gesher::devices::geolocation;
// Controlled Windows Runtime objects still alive: every one must be released.
inline int objects = 0;

template <class Base>
struct Inspectable : Base {
  HRESULT STDMETHODCALLTYPE GetIids(ULONG*, IID**) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetRuntimeClassName(winrt::HSTRING*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetTrustLevel(int*) override { return E_NOTIMPL; }
};

struct Double final : Inspectable<winrt::IReference<double>> {
  ULONG refs = 1;
  double value;
  explicit Double(double v) : value(v) { ++objects; }
  ~Double() { --objects; }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG left = --refs;
    if (!left) delete this;
    return left;
  }
  HRESULT STDMETHODCALLTYPE get_Value(double* out) override {
    *out = value;
    return S_OK;
  }
};

// An IAsyncOperation<T> and its IAsyncInfo, in the state the test sets.
template <class T>
struct Operation final : winrt::IAsyncOperation<T>, winrt::IAsyncInfo {
  ULONG refs = 1;
  int status = geo::kCompleted;
  HRESULT error = S_OK;
  T result{};
  bool* canceled;
  Operation(int s, HRESULT e, T r, bool* c) : status(s), error(e), result(r), canceled(c) {
    if constexpr (std::is_pointer_v<T>)
      if (result) result->AddRef();
    ++objects;
  }
  ~Operation() {
    if constexpr (std::is_pointer_v<T>)
      if (result) result->Release();
    --objects;
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (id == winrt::IID_IAsyncInfo)
      *out = static_cast<winrt::IAsyncInfo*>(this);
    else if (id == __uuidof(IUnknown))
      *out = static_cast<winrt::IAsyncOperation<T>*>(this);
    else
      return *out = nullptr, E_NOINTERFACE;
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG left = --refs;
    if (!left) delete this;
    return left;
  }
  HRESULT STDMETHODCALLTYPE GetIids(ULONG*, IID**) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetRuntimeClassName(winrt::HSTRING*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetTrustLevel(int*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE put_Completed(IUnknown*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_Completed(IUnknown**) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetResults(T* out) override {
    if (status != geo::kCompleted) return E_UNEXPECTED;
    *out = result;
    if constexpr (std::is_pointer_v<T>)
      if (result) result->AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Id(UINT32* id) override { return *id = 1, S_OK; }
  HRESULT STDMETHODCALLTYPE get_Status(int* out) override { return *out = status, S_OK; }
  HRESULT STDMETHODCALLTYPE get_ErrorCode(HRESULT* out) override { return *out = error, S_OK; }
  HRESULT STDMETHODCALLTYPE Cancel() override {
    if (status == geo::kStarted) status = geo::kCanceled;
    *canceled = true;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Close() override { return S_OK; }
};

// The Geolocator class (statics and instance) with one position.
struct Windows final : Inspectable<geo::IGeolocatorStatics>,
                       Inspectable<geo::IGeolocator>,
                       Inspectable<geo::IGeoposition>,
                       Inspectable<geo::IGeocoordinate> {
  ULONG refs = 1;
  std::vector<int> access{geo::kAccessAllowed};
  int accessStatus = geo::kCompleted, positionStatus = geo::kNotInitialized;
  int fixStatus = geo::kCompleted;
  HRESULT fixError = S_OK;
  unsigned accessRequests = 0, positionRequests = 0;
  int desired = -1;
  int64_t maximumAge = -1, timeout = -1;
  bool canceled = false, stale = false, future = false, altitude = true;
  double latitude = 12.123456789, heading = 90, speed = 1.5;
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override { return --refs; }
  // IGeolocatorStatics
  HRESULT STDMETHODCALLTYPE RequestAccessAsync(winrt::IAsyncOperation<int>** out) override {
    const int answer = access[std::min<size_t>(accessRequests, access.size() - 1)];
    ++accessRequests;
    *out = new Operation<int>(accessStatus, S_OK, answer, &canceled);
    return S_OK;
  }
  // IGeolocator
  HRESULT STDMETHODCALLTYPE get_DesiredAccuracy(int* out) override { return *out = desired, S_OK; }
  HRESULT STDMETHODCALLTYPE put_DesiredAccuracy(int value) override { return desired = value, S_OK; }
  HRESULT STDMETHODCALLTYPE get_MovementThreshold(double*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE put_MovementThreshold(double) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_ReportInterval(UINT32*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE put_ReportInterval(UINT32) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_LocationStatus(int* out) override { return *out = positionStatus, S_OK; }
  HRESULT STDMETHODCALLTYPE GetGeopositionAsync(winrt::IAsyncOperation<geo::IGeoposition*>**) override {
    std::abort();  // only the call with the caller's age and time-out
  }
  HRESULT STDMETHODCALLTYPE GetGeopositionAsyncWithAgeAndTimeout(
      geo::TimeSpan age, geo::TimeSpan wait, winrt::IAsyncOperation<geo::IGeoposition*>** out) override {
    ++positionRequests;
    maximumAge = age.Duration;
    timeout = wait.Duration;
    *out = new Operation<geo::IGeoposition*>(fixStatus, fixError, static_cast<geo::IGeoposition*>(this),
                                             &canceled);
    return S_OK;
  }
  // IGeoposition
  HRESULT STDMETHODCALLTYPE get_Coordinate(geo::IGeocoordinate** out) override {
    *out = this;
    AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_CivicAddress(winrt::IInspectable** out) override {
    return *out = nullptr, E_NOTIMPL;
  }
  // IGeocoordinate
  HRESULT STDMETHODCALLTYPE get_Latitude(double* out) override { return *out = latitude, S_OK; }
  HRESULT STDMETHODCALLTYPE get_Longitude(double* out) override { return *out = -45.6789, S_OK; }
  HRESULT STDMETHODCALLTYPE get_Altitude(winrt::IReference<double>** out) override {
    *out = altitude ? new Double(120.5) : nullptr;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Accuracy(double* out) override { return *out = 35, S_OK; }
  HRESULT STDMETHODCALLTYPE get_AltitudeAccuracy(winrt::IReference<double>** out) override {
    *out = new Double(3);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Heading(winrt::IReference<double>** out) override {
    *out = new Double(heading);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Speed(winrt::IReference<double>** out) override {
    *out = new Double(speed);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Timestamp(geo::DateTime* out) override {
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    out->UniversalTime = static_cast<int64_t>((static_cast<uint64_t>(now.dwHighDateTime) << 32) |
                                              now.dwLowDateTime);
    if (stale) out->UniversalTime -= 3600LL * 10000000;
    if (future) out->UniversalTime += 3600LL * 10000000;
    return S_OK;
  }
};

// ILocation first; Windows.Devices.Geolocation only where ILocation cannot
// report a position, under the same consent and freshness rules.
inline void CheckGeolocation(void (*need)(bool, const char*)) {
  namespace loc = gesher::desktop_location;
  Sensor legacy;
  Windows windows;
  bool missing = false;
  unsigned opened = 0;
  const auto open = [&](loc::Geolocation* g) -> HRESULT {
    ++opened;
    if (missing) return REGDB_E_CLASSNOTREG;
    g->statics = static_cast<geo::IGeolocatorStatics*>(&windows);
    g->locator = static_cast<geo::IGeolocator*>(&windows);
    return S_OK;
  };
  loc::Values reply;
  const auto clean = [&] {
    need(windows.refs == 1 && objects == 0 && legacy.refs == 1 && !legacy.registered,
         "geolocation-cleanup");
  };
  const auto status = [&](ILocation* source, HRESULT created) {
    reply.clear();
    const auto hr = loc::Answer(false, false, 0, 0, source, created, open, [] { return true; }, &reply);
    clean();
    return hr;
  };
  unsigned calls = 0;
  const auto fix = [&](DWORD timeout, unsigned alive) {
    reply.clear();
    calls = 0;
    windows.canceled = false;
    const auto hr = loc::Answer(true, true, 60000, timeout, &legacy, S_OK, open,
                                [&] { return calls++ < alive; }, &reply);
    clean();
    return hr;
  };
  const auto reset = [&] {
    windows.access = {geo::kAccessAllowed};
    windows.accessRequests = windows.positionRequests = 0;
    windows.positionStatus = geo::kNotInitialized;
  };

  legacy.state = REPORT_RUNNING;
  need(status(&legacy, S_OK) == S_OK && reply == loc::Values{L"0", L"4"} && !opened, "ilocation-first");
  legacy.state = REPORT_ACCESS_DENIED;
  need(status(&legacy, S_OK) == E_ACCESSDENIED && !opened, "ilocation-denial-stands");

  legacy.state = REPORT_NOT_SUPPORTED;
  need(status(&legacy, S_OK) == S_OK && reply == loc::Values{L"0", L"4"} && opened == 1 &&
           windows.accessRequests == 1 && !windows.positionRequests,
       "not-supported-asks-geolocator-without-position");
  windows.positionStatus = geo::kInitializing;
  need(status(&legacy, S_OK) == S_OK && reply == loc::Values{L"0", L"3"}, "geolocator-initializing");
  windows.positionStatus = geo::kDisabled;
  need(status(&legacy, S_OK) == E_ACCESSDENIED, "geolocator-location-off");
  windows.positionStatus = geo::kNotAvailable;
  need(status(&legacy, S_OK) == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED), "geolocator-no-service");
  reset();
  windows.access = {geo::kAccessDenied};
  need(status(&legacy, S_OK) == E_ACCESSDENIED && reply.empty(), "geolocator-denied");
  windows.access = {geo::kAccessUnspecified};
  need(status(&legacy, S_OK) == E_FAIL && reply.empty(), "geolocator-unspecified-is-no-permission");
  reset();
  need(status(nullptr, REGDB_E_CLASSNOTREG) == S_OK && reply == loc::Values{L"0", L"4"},
       "no-ilocation-class-asks-geolocator");
  missing = true;
  need(status(&legacy, S_OK) == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED) &&
           status(nullptr, REGDB_E_CLASSNOTREG) == REGDB_E_CLASSNOTREG,
       "no-geolocator-keeps-ilocation-reason");
  missing = false;
  {
    loc::Geolocation g;
    open(&g);
    LOCATION_REPORT_STATUS state{};
    windows.accessStatus = geo::kStarted;
    need(loc::GeoStatus(g, 50, [] { return true; }, &state) == HRESULT_FROM_WIN32(ERROR_TIMEOUT) &&
             windows.canceled,
         "unanswered-consent-times-out");
    windows.accessStatus = geo::kCompleted;
  }
  clean();

  reset();
  need(fix(1000, 100) == S_OK && reply.size() == 9 && reply[0] == L"0" && reply[1] == L"12.123456789" &&
           reply[2] == L"-45.6789" && reply[3] == L"35" && reply[4] == L"120.5" && reply[5] == L"3" &&
           reply[6] == L"90" && reply[7] == L"1.5" && windows.desired == 1 &&
           windows.maximumAge == 600000000 && windows.timeout > 0 && windows.timeout <= 10000000 &&
           windows.accessRequests == 2 && windows.positionRequests == 1 && !legacy.reads,
       "geolocator-fix");
  {
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    const auto current =
        ((static_cast<uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime) / 10000 - 11644473600000ULL;
    const auto stamp = std::wcstoull(reply[8].c_str(), nullptr, 10);
    need(stamp <= current && current - stamp < 60000, "geolocator-fix-time");
  }
  windows.altitude = false;
  windows.heading = 400;
  windows.speed = -1;
  need(fix(1000, 100) == S_OK && reply[4] == L"NaN" && reply[5] == L"NaN" && reply[6] == L"NaN" &&
           reply[7] == L"NaN",
       "geolocator-optional-values");
  windows.altitude = true;
  windows.heading = 90;
  windows.speed = 1.5;
  reset();
  windows.access = {geo::kAccessDenied};
  need(fix(1000, 100) == E_ACCESSDENIED && reply.empty() && !windows.positionRequests,
       "geolocator-denied-before-read");
  reset();
  windows.access = {geo::kAccessAllowed, geo::kAccessDenied};
  need(fix(1000, 100) == E_ACCESSDENIED && reply.empty() && windows.positionRequests == 1,
       "geolocator-revocation-before-return");
  reset();
  need(fix(1000, 0) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && !windows.positionRequests,
       "geolocator-caller-gone");
  windows.fixStatus = geo::kError;
  windows.fixError = E_ACCESSDENIED;
  need(fix(1000, 100) == E_ACCESSDENIED && reply.empty(), "geolocator-error-reported");
  windows.fixStatus = geo::kStarted;
  windows.fixError = S_OK;
  need(fix(100, 100) == HRESULT_FROM_WIN32(ERROR_TIMEOUT) && windows.canceled && reply.empty(),
       "geolocator-timeout-cancels");
  need(fix(5000, 1) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && windows.canceled && reply.empty(),
       "geolocator-caller-gone-while-waiting");
  windows.fixStatus = geo::kCompleted;
  windows.stale = true;
  need(fix(1000, 100) == HRESULT_FROM_WIN32(ERROR_NO_DATA) && reply.empty(), "geolocator-stale-fix");
  windows.stale = false;
  windows.future = true;
  need(fix(1000, 100) == HRESULT_FROM_WIN32(ERROR_NO_DATA) && reply.empty(), "geolocator-future-fix");
  windows.future = false;
  windows.latitude = 91;
  need(fix(1000, 100) == E_INVALIDARG && reply.empty(), "geolocator-out-of-bounds");
  windows.latitude = 12.123456789;
  reset();
  legacy.state = REPORT_RUNNING;
  need(fix(1000, 100) == S_OK && legacy.reads == 1 && !windows.positionRequests, "ilocation-fix-first");
}

inline void Check(void (*need)(bool, const char*)) {
  namespace loc = gesher::desktop_location;
  Sensor source;
  loc::Values reply;
  auto fix = [&](bool live) {
    reply.clear();
    auto hr = loc::Fix(&source, true, 60000, 50, [live] { return live; }, &reply);
    need(!source.registered && source.refs == 1, "location-cleanup");
    return hr;
  };
  source.state = REPORT_ACCESS_DENIED;
  need(fix(true) == E_ACCESSDENIED && source.reads == 0, "denied-before-read");
  source.state = REPORT_RUNNING;
  need(fix(false) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && source.reads == 0, "caller-gone");
  need(fix(true) == S_OK && source.high && reply.size() == 9 && reply[1] == L"12.123456789" &&
           reply[2] == L"-45.6789" && reply[3] == L"200" && reply[4] == L"NaN" && reply[5] == L"NaN" &&
           reply[6] == L"42" && std::abs(_wtof(reply[7].c_str()) - 5.1444444) < 1E-6,
       "report-precision-and-speed");
  source.revoke = true;
  need(fix(true) == E_ACCESSDENIED && reply.empty(), "revocation-before-return");
  source.revoke = false;
  source.state = REPORT_RUNNING;
  source.next = E_ACCESSDENIED;
  need(fix(true) == E_ACCESSDENIED, "provider-denied-getreport");
  source.next = S_OK;
  source.latitude = 91;
  need(fix(true) == E_INVALIDARG, "out-of-bounds");
  source.stale = true;
  need(fix(true) == HRESULT_FROM_WIN32(ERROR_TIMEOUT), "stale-fix-times-out");
  CheckGeolocation(need);
}
}  // namespace location_fixture
