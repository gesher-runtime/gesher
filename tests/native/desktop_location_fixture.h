// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// Controlled COM sensor and Windows.Devices.Geolocation objects. The
// production helper's conversion, freshness, authorization, event lifetime,
// fallback choice and cancellation logic run unchanged.
#pragma once
#include <cstdlib>
#include <type_traits>
#include <utility>
#include "../../compat/binder/desktop_location.h"

namespace location_fixture {
struct Sensor final : ILocation, ILatLongReport {
  ULONG refs = 1;
  bool registered = false, revoke = false, stale = false, high = false;
  unsigned reads = 0;
  // ms the next GetReportStatus takes (a slow ILocation), once.
  DWORD pause = 0;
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
    if (pause) Sleep(std::exchange(pause, 0));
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

// An IAsyncOperation<T> and its IAsyncInfo, in the state the test sets. With
// `track`, its status is the test's variable at each look (a consent prompt
// the user answers while the helper keeps the operation) until canceled.
template <class T>
struct Operation final : winrt::IAsyncOperation<T>, winrt::IAsyncInfo {
  ULONG refs = 1;
  int status = geo::kCompleted;
  HRESULT error = S_OK;
  T result{};
  bool* canceled;
  const int* track;
  // Counts the results read once complete, where set.
  unsigned* read = nullptr;
  bool stopped = false;
  Operation(int s, HRESULT e, T r, bool* c, const int* t = nullptr)
      : status(s), error(e), result(r), canceled(c), track(t) {
    if constexpr (std::is_pointer_v<T>)
      if (result) result->AddRef();
    ++objects;
  }
  ~Operation() {
    if constexpr (std::is_pointer_v<T>)
      if (result) result->Release();
    --objects;
  }
  int Now() const { return stopped ? geo::kCanceled : track ? *track : status; }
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
    if (Now() != geo::kCompleted) return E_UNEXPECTED;
    if (read) ++*read;
    *out = result;
    if constexpr (std::is_pointer_v<T>)
      if (result) result->AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Id(UINT32* id) override { return *id = 1, S_OK; }
  HRESULT STDMETHODCALLTYPE get_Status(int* out) override { return *out = Now(), S_OK; }
  HRESULT STDMETHODCALLTYPE get_ErrorCode(HRESULT* out) override { return *out = error, S_OK; }
  HRESULT STDMETHODCALLTYPE Cancel() override {
    if (Now() == geo::kStarted) stopped = true;
    *canceled = true;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Close() override { return S_OK; }
};

// AppCapability for "location": CheckAccess answers in turn (the last
// repeats); -1 fails the call. Its own RequestAccessAsync is never used.
struct Capability final : Inspectable<geo::IAppCapability> {
  ULONG refs = 1;
  std::vector<int> consent{geo::kCapabilityAllowed};
  unsigned checks = 0;
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override { return --refs; }
  HRESULT STDMETHODCALLTYPE get_CapabilityName(winrt::HSTRING*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_User(winrt::IInspectable**) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE RequestAccessAsync(winrt::IAsyncOperation<int>**) override { std::abort(); }
  HRESULT STDMETHODCALLTYPE CheckAccess(int* out) override {
    const int answer = consent[std::min<size_t>(checks, consent.size() - 1)];
    ++checks;
    if (answer < 0) return E_FAIL;
    return *out = answer, S_OK;
  }
};

// The Geolocator class (statics and instance) with one position.
struct Windows final : Inspectable<geo::IGeolocatorStatics>,
                       Inspectable<geo::IGeolocator>,
                       Inspectable<geo::IGeoposition>,
                       Inspectable<geo::IGeocoordinate> {
  ULONG refs = 1;
  // RequestAccessAsync's answers in turn (the last repeats); every request's
  // status is accessStatus at each look, as Windows' prompt would be.
  std::vector<int> access{geo::kAccessAllowed};
  int accessStatus = geo::kCompleted, positionStatus = geo::kNotInitialized;
  // Every request's error code once its status is Error.
  HRESULT accessError = S_OK;
  // LocationStatus of a Geolocator made after a position was requested,
  // where set.
  int positionStatusAfterFix = -1;
  int fixStatus = geo::kCompleted;
  HRESULT fixError = S_OK;
  // accessAnswers: RequestAccessAsync answers the helper has read.
  unsigned accessRequests = 0, accessAnswers = 0, positionRequests = 0;
  int desired = -1;
  int64_t maximumAge = -1, timeout = -1;
  bool canceled = false, accessCanceled = false, stale = false, future = false, altitude = true;
  double latitude = 12.123456789, heading = 90, speed = 1.5;
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override { return --refs; }
  // IGeolocatorStatics
  HRESULT STDMETHODCALLTYPE RequestAccessAsync(winrt::IAsyncOperation<int>** out) override {
    const int answer = access[std::min<size_t>(accessRequests, access.size() - 1)];
    ++accessRequests;
    const auto operation =
        new Operation<int>(geo::kStarted, accessError, answer, &accessCanceled, &accessStatus);
    operation->read = &accessAnswers;
    *out = operation;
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

// One Geolocator instance as the helper activates it. A `frozen` instance
// is one Windows does not update (made before the desktop user allowed the
// location, for instance): it keeps reading that LocationStatus, and frozen
// at Disabled it gives no position. Any other reads Windows' state; Windows'
// positionStatusAfterFix applies to one made after a position was requested
// (`late`), and its own `afterFix` to it once one was.
struct Locator final : Inspectable<geo::IGeolocator> {
  ULONG refs = 1;
  Windows* target = nullptr;
  int frozen = -1, afterFix = -1;
  // Windows' position requests before the call that made it.
  unsigned since = 0;
  bool late = false;
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override { return --refs; }
  HRESULT STDMETHODCALLTYPE get_DesiredAccuracy(int* out) override {
    return target->get_DesiredAccuracy(out);
  }
  HRESULT STDMETHODCALLTYPE put_DesiredAccuracy(int value) override {
    return target->put_DesiredAccuracy(value);
  }
  HRESULT STDMETHODCALLTYPE get_MovementThreshold(double*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE put_MovementThreshold(double) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_ReportInterval(UINT32*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE put_ReportInterval(UINT32) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_LocationStatus(int* out) override {
    if (frozen >= 0) return *out = frozen, S_OK;
    if (target->positionRequests > since) {
      if (afterFix >= 0) return *out = afterFix, S_OK;
      if (late && target->positionStatusAfterFix >= 0) return *out = target->positionStatusAfterFix, S_OK;
    }
    return target->get_LocationStatus(out);
  }
  HRESULT STDMETHODCALLTYPE GetGeopositionAsync(winrt::IAsyncOperation<geo::IGeoposition*>**) override {
    std::abort();
  }
  HRESULT STDMETHODCALLTYPE GetGeopositionAsyncWithAgeAndTimeout(
      geo::TimeSpan age, geo::TimeSpan wait, winrt::IAsyncOperation<geo::IGeoposition*>** out) override {
    if (frozen == geo::kDisabled) return *out = nullptr, E_ACCESSDENIED;
    return target->GetGeopositionAsyncWithAgeAndTimeout(age, wait, out);
  }
};

// ILocation first; Windows.Devices.Geolocation only where ILocation cannot
// report a position, under the same consent and freshness rules. The status
// check never calls RequestAccessAsync (it would let Windows prompt) and never
// waits; a fix shares one RequestAccessAsync until Windows answers it.
inline void CheckGeolocation(void (*need)(bool, const char*)) {
  namespace loc = gesher::desktop_location;
  Sensor legacy;
  Windows windows;
  Capability capability;
  loc::AccessRequest access;
  // The Geolocators a call opens, in turn. In a fix, one opened before the
  // helper has Windows' answer to its access request (still Started, or not
  // yet asked) is frozen at Disabled, as one Windows does not update once
  // the desktop user allows the location would be. `pin` freezes one at the
  // status it gives instead, and `drop` is one's status once a position was
  // requested.
  Locator locators[4];
  int pin[std::size(locators)] = {-1, -1, -1, -1}, drop[std::size(locators)] = {-1, -1, -1, -1};
  bool missing = false, consent = true, fixing = false;
  unsigned opened = 0, instances = 0, answersBefore = 0, positionsBefore = 0;
  // ms the next activation takes (a slow Geolocation), once.
  DWORD slowOpen = 0;
  const auto open = [&](loc::Geolocation* g) -> HRESULT {
    ++opened;
    if (slowOpen) Sleep(std::exchange(slowOpen, 0));
    if (missing) return REGDB_E_CLASSNOTREG;
    if (instances >= std::size(locators)) std::abort();
    auto& locator = locators[instances];
    locator.target = &windows;
    locator.since = positionsBefore;
    locator.late = windows.positionRequests > positionsBefore;
    locator.afterFix = drop[instances];
    locator.frozen = pin[instances];
    if (locator.frozen < 0 && fixing && windows.accessAnswers == answersBefore)
      locator.frozen = geo::kDisabled;
    ++instances;
    g->statics = static_cast<geo::IGeolocatorStatics*>(&windows);
    g->locator = &locator;
    if (consent) g->capability = &capability;
    return S_OK;
  };
  const auto begin = [&](bool fix) {
    instances = 0;
    fixing = fix;
    answersBefore = windows.accessAnswers;
    positionsBefore = windows.positionRequests;
  };
  loc::Values reply;
  // Only the shared consent request, while Windows has not answered it, may
  // outlive a call.
  const auto clean = [&] {
    bool released = true;
    for (const auto& locator : locators) released = released && locator.refs == 1;
    need(released && windows.refs == 1 && capability.refs == 1 && objects == (access.pending() ? 1 : 0) &&
             legacy.refs == 1 && !legacy.registered,
         "geolocation-cleanup");
  };
  const auto status = [&](ILocation* source, HRESULT created) {
    reply.clear();
    const auto asked = windows.accessRequests;
    const auto started = GetTickCount64();
    begin(false);
    const auto hr =
        loc::Answer(false, false, 0, 0, 0, source, created, open, access, [] { return true; }, &reply);
    // Never Windows' consent request, and no wait: the status deadline is 5 s.
    need(windows.accessRequests == asked && !windows.accessCanceled && GetTickCount64() - started < 1000,
         "status-prompt-free");
    clean();
    return hr;
  };
  unsigned calls = 0;
  // A fix through Answer, ending `timeout` ms after it starts, and by
  // `budget` ms from now at the latest.
  const auto fixIn = [&](DWORD budget, DWORD timeout, auto live) {
    reply.clear();
    windows.canceled = false;
    begin(true);
    const auto hr = loc::Answer(true, true, 60000, GetTickCount64() + budget, timeout, &legacy, S_OK, open,
                                access, live, &reply);
    clean();
    return hr;
  };
  const auto fixWith = [&](DWORD timeout, auto live) { return fixIn(loc::kFixBudget, timeout, live); };
  const auto fix = [&](DWORD timeout, unsigned alive) {
    calls = 0;
    return fixWith(timeout, [&] { return calls++ < alive; });
  };
  const auto reset = [&] {
    windows.access = {geo::kAccessAllowed};
    windows.accessStatus = geo::kCompleted;
    windows.accessError = S_OK;
    windows.accessRequests = windows.positionRequests = 0;
    windows.positionStatus = geo::kNotInitialized;
    windows.positionStatusAfterFix = -1;
    windows.accessCanceled = false;
    capability.consent = {geo::kCapabilityAllowed};
    capability.checks = 0;
    consent = true;
    std::fill(std::begin(pin), std::end(pin), -1);
    std::fill(std::begin(drop), std::end(drop), -1);
    access.Clear();
  };
  const auto stateOf = [&](HRESULT hr) { return hr == S_OK && reply.size() == 2 && reply[0] == L"0"; };
  const auto running = [&](HRESULT hr) { return stateOf(hr) && reply[1] == L"4"; };
  const auto initializing = [&](HRESULT hr) { return stateOf(hr) && reply[1] == L"3"; };

  legacy.state = REPORT_RUNNING;
  need(running(status(&legacy, S_OK)) && !opened, "ilocation-first");
  legacy.state = REPORT_ACCESS_DENIED;
  need(status(&legacy, S_OK) == E_ACCESSDENIED && !opened, "ilocation-denial-stands");

  // AppCapability's consent, then LocationStatus.
  legacy.state = REPORT_NOT_SUPPORTED;
  need(running(status(&legacy, S_OK)) && opened == 1 && capability.checks == 1 && !windows.positionRequests,
       "not-supported-checks-consent-without-position");
  windows.positionStatus = geo::kInitializing;
  need(initializing(status(&legacy, S_OK)), "allowed-initializing");
  windows.positionStatus = geo::kDisabled;
  need(status(&legacy, S_OK) == E_ACCESSDENIED && reply.empty(), "allowed-location-off");
  windows.positionStatus = geo::kNotAvailable;
  need(status(&legacy, S_OK) == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED), "allowed-no-service");
  for (const int refused : {geo::kCapabilityDeniedByUser, geo::kCapabilityDeniedBySystem}) {
    reset();
    capability.consent = {refused};
    windows.positionStatus = geo::kReady;
    need(status(&legacy, S_OK) == E_ACCESSDENIED && reply.empty(), "consent-refused");
  }
  reset();
  capability.consent = {geo::kCapabilityUserPromptRequired};
  windows.positionStatus = geo::kDisabled;
  need(running(status(&legacy, S_OK)), "prompt-required-runs-so-a-fix-can-ask");
  windows.positionStatus = geo::kNotInitialized;
  need(running(status(&legacy, S_OK)), "prompt-required-not-initialized");
  windows.positionStatus = geo::kNotAvailable;
  need(status(&legacy, S_OK) == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED), "prompt-required-no-service");
  // NotDeclaredByApp, a value this build does not know, a failed CheckAccess
  // and no AppCapability at all: LocationStatus alone.
  for (const int other : {static_cast<int>(geo::kCapabilityNotDeclaredByApp), 9, -1, -2}) {
    reset();
    if (other == -2)
      consent = false;
    else
      capability.consent = {other};
    windows.positionStatus = geo::kNotInitialized;
    need(running(status(&legacy, S_OK)), "location-status-alone-running");
    windows.positionStatus = geo::kInitializing;
    need(initializing(status(&legacy, S_OK)), "location-status-alone-initializing");
    windows.positionStatus = geo::kDisabled;
    need(status(&legacy, S_OK) == E_ACCESSDENIED, "location-status-alone-disabled");
    windows.positionStatus = geo::kNotAvailable;
    need(status(&legacy, S_OK) == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED),
         "location-status-alone-no-service");
    windows.positionStatus = 42;
    need(status(&legacy, S_OK) == E_UNEXPECTED, "location-status-alone-unknown");
  }
  reset();
  need(running(status(nullptr, REGDB_E_CLASSNOTREG)), "no-ilocation-class-checks-geolocation");
  missing = true;
  need(status(&legacy, S_OK) == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED) &&
           status(nullptr, REGDB_E_CLASSNOTREG) == REGDB_E_CLASSNOTREG,
       "no-geolocator-keeps-ilocation-reason");
  missing = false;

  reset();
  need(fix(1000, 100) == S_OK && reply.size() == 9 && reply[0] == L"0" && reply[1] == L"12.123456789" &&
           reply[2] == L"-45.6789" && reply[3] == L"35" && reply[4] == L"120.5" && reply[5] == L"3" &&
           reply[6] == L"90" && reply[7] == L"1.5" && windows.desired == 1 &&
           windows.maximumAge == 600000000 && windows.timeout > 0 && windows.timeout <= 10000000 &&
           windows.accessRequests == 1 && capability.checks == 2 && windows.positionRequests == 1 &&
           !access.pending() && !legacy.reads && instances == 3,
       "geolocator-fix");
  {
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    const auto current =
        ((static_cast<uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime) / 10000 - 11644473600000ULL;
    const auto stamp = std::wcstoull(reply[8].c_str(), nullptr, 10);
    need(stamp <= current && current - stamp < 60000, "geolocator-fix-time");
  }
  need(fix(1000, 100) == S_OK && windows.accessRequests == 2, "answered-consent-asked-afresh");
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
  capability.consent = {geo::kCapabilityDeniedByUser};
  need(fix(1000, 100) == E_ACCESSDENIED && reply.empty() && !windows.accessRequests &&
           !windows.positionRequests,
       "recorded-refusal-before-asking");
  reset();
  windows.access = {geo::kAccessDenied};
  need(fix(1000, 100) == E_ACCESSDENIED && reply.empty() && !windows.positionRequests,
       "geolocator-denied-before-read");
  reset();
  windows.access = {geo::kAccessUnspecified};
  need(fix(1000, 100) == loc::kAccessUndecided && loc::kAccessUndecided != E_ACCESSDENIED && reply.empty() &&
           !windows.positionRequests,
       "unspecified-is-undecided-not-denied");
  // Windows has not asked yet, and a Geolocator made before Windows'
  // answer (each fix's first here) keeps reading Disabled once the desktop
  // user allows the location: the fix still asks, Windows' answer decides,
  // and the position and the re-check use Geolocators made after it.
  reset();
  capability.consent = {geo::kCapabilityUserPromptRequired, geo::kCapabilityAllowed};
  windows.positionStatus = geo::kReady;
  need(fix(1000, 100) == S_OK && reply.size() == 9 && windows.accessRequests == 1 &&
           windows.positionRequests == 1 && capability.checks == 2 && instances == 3,
       "prompt-required-fix-asks");
  reset();
  consent = false;
  windows.positionStatus = geo::kReady;
  need(fix(1000, 100) == S_OK && reply.size() == 9 && windows.accessRequests == 1 && instances == 3,
       "no-capability-fix-asks");
  // A permission withdrawn while the position was found: AppCapability's
  // refusal, or (without AppCapability) LocationStatus Disabled on a
  // Geolocator made since.
  reset();
  capability.consent = {geo::kCapabilityAllowed, geo::kCapabilityDeniedByUser};
  need(fix(1000, 100) == E_ACCESSDENIED && reply.empty() && windows.positionRequests == 1,
       "consent-revoked-before-return");
  reset();
  consent = false;
  windows.positionStatusAfterFix = geo::kDisabled;
  need(fix(1000, 100) == E_ACCESSDENIED && reply.empty() && windows.positionRequests == 1,
       "location-off-before-return");
  // The Geolocator that found the position keeps reading Ready: the re-check
  // makes another, which sees the withdrawal...
  reset();
  capability.consent = {geo::kCapabilityUserPromptRequired, geo::kCapabilityAllowed};
  windows.positionStatus = geo::kReady;
  windows.positionStatusAfterFix = geo::kDisabled;
  pin[1] = geo::kReady;
  need(fix(1000, 100) == E_ACCESSDENIED && reply.empty() && windows.positionRequests == 1 && instances == 3,
       "revoked-after-allow-fresh-disabled");
  // ... and Disabled on the one that found the position denies too.
  reset();
  windows.positionStatus = geo::kReady;
  drop[1] = geo::kDisabled;
  need(fix(1000, 100) == E_ACCESSDENIED && reply.empty() && windows.positionRequests == 1 && instances == 3,
       "revoked-after-allow-position-geolocator-disabled");
  reset();
  capability.consent = {geo::kCapabilityAllowed, geo::kCapabilityDeniedByUser};
  windows.positionStatus = geo::kReady;
  need(fix(1000, 100) == E_ACCESSDENIED && reply.empty() && windows.positionRequests == 1,
       "revoked-after-allow-consent-refused");
  // Only Disabled denies: NoData or Initializing, on the Geolocator that
  // found the position or on the re-check's, still gives the position.
  const auto delivered = [&](HRESULT hr) {
    return hr == S_OK && reply.size() == 9 && reply[0] == L"0" && reply[1] == L"12.123456789" &&
           reply[2] == L"-45.6789" && reply[3] == L"35" && reply[4] == L"120.5" && reply[5] == L"3" &&
           reply[6] == L"90" && reply[7] == L"1.5" && windows.positionRequests == 1 && instances == 3;
  };
  for (const int after : {geo::kNoData, geo::kInitializing}) {
    reset();
    windows.positionStatus = geo::kReady;
    drop[1] = after;
    need(delivered(fix(1000, 100)), "position-geolocator-not-disabled-delivers");
    reset();
    windows.positionStatus = geo::kReady;
    windows.positionStatusAfterFix = after;
    need(delivered(fix(1000, 100)), "recheck-geolocator-not-disabled-delivers");
  }
  // The caller gone once Windows has answered: no position is requested.
  reset();
  need(fix(1000, 1) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && reply.empty() && windows.accessRequests == 1 &&
           !windows.positionRequests,
       "caller-gone-after-access-no-position");
  // Windows answers once the fix's time is up: no position is requested.
  reset();
  windows.accessStatus = geo::kStarted;
  calls = 0;
  need(fixWith(900,
               [&] {
                 // Await's first live() (500 ms in) answers, and the time runs
                 // out before the helper reads the answer.
                 if (calls++ == 1) {
                   windows.accessStatus = geo::kCompleted;
                   Sleep(600);
                 }
                 return true;
               }) == HRESULT_FROM_WIN32(ERROR_TIMEOUT) &&
           reply.empty() && calls == 3 && windows.accessRequests == 1 && !windows.positionRequests &&
           !access.pending(),
       "access-answered-at-deadline-no-position");
  reset();
  need(fix(1000, 0) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && !windows.accessRequests &&
           !windows.positionRequests,
       "geolocator-caller-gone");

  // Windows' prompt unanswered: the fix gives up at its own deadline and
  // leaves the one request running; the next fix waits on the same one.
  reset();
  windows.access = {geo::kAccessAllowed};
  windows.accessStatus = geo::kStarted;
  {
    const auto started = GetTickCount64();
    need(fix(300, 100) == HRESULT_FROM_WIN32(ERROR_TIMEOUT) && GetTickCount64() - started >= 250 &&
             reply.empty() && windows.accessRequests == 1 && !windows.accessCanceled && access.pending() &&
             !windows.positionRequests,
         "unanswered-prompt-uses-fix-budget-uncanceled");
  }
  need(fix(100, 100) == HRESULT_FROM_WIN32(ERROR_TIMEOUT) && windows.accessRequests == 1 &&
           !windows.accessCanceled && access.pending(),
       "unanswered-prompt-shared-across-fixes");
  need(fix(5000, 1) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && windows.accessRequests == 1 &&
           !windows.accessCanceled && access.pending(),
       "caller-gone-leaves-prompt");
  // Status stays prompt-free and immediate meanwhile.
  capability.consent = {geo::kCapabilityUserPromptRequired};
  need(running(status(&legacy, S_OK)) && windows.accessRequests == 1, "status-while-prompt-pending");
  capability.consent = {geo::kCapabilityAllowed};
  // The user answers while a fix waits on the shared request.
  calls = 0;
  need(fixWith(5000,
               [&] {
                 if (calls++ == 1) windows.accessStatus = geo::kCompleted;
                 return true;
               }) == S_OK &&
           reply.size() == 9 && windows.accessRequests == 1 && !windows.accessCanceled && !access.pending() &&
           windows.positionRequests == 1 && instances == 3 && locators[0].frozen == geo::kDisabled &&
           locators[1].frozen < 0 && locators[2].frozen < 0,
       "answer-while-waiting-reused");
  // A denial given after the fix that started the request gave up: the
  // request it shared answers no while a later fix waits.
  reset();
  windows.access = {geo::kAccessDenied};
  windows.accessStatus = geo::kStarted;
  need(fix(100, 100) == HRESULT_FROM_WIN32(ERROR_TIMEOUT) && access.pending(), "late-denial-pending");
  calls = 0;
  need(fixWith(5000,
               [&] {
                 if (calls++ == 1) windows.accessStatus = geo::kCompleted;
                 return true;
               }) == E_ACCESSDENIED &&
           reply.empty() && windows.accessRequests == 1 && !windows.positionRequests && !access.pending(),
       "late-denial-while-waiting-no-position");
  // ... or answers no while no fix waits: the next fix asks afresh and
  // Windows' answer (now no) stands.
  reset();
  windows.access = {geo::kAccessAllowed, geo::kAccessDenied};
  windows.accessStatus = geo::kStarted;
  need(fix(100, 100) == HRESULT_FROM_WIN32(ERROR_TIMEOUT) && access.pending(), "late-denial-pending-again");
  windows.accessStatus = geo::kCompleted;
  capability.consent = {geo::kCapabilityAllowed};
  need(fix(1000, 100) == E_ACCESSDENIED && reply.empty() && windows.accessRequests == 2 &&
           !windows.positionRequests && !access.pending(),
       "late-denial-between-fixes-no-position");
  // ... and AppCapability's record of it ends the next fix before asking.
  reset();
  windows.accessStatus = geo::kStarted;
  need(fix(100, 100) == HRESULT_FROM_WIN32(ERROR_TIMEOUT) && access.pending(), "late-refusal-pending");
  capability.consent = {geo::kCapabilityDeniedByUser};
  need(fix(1000, 100) == E_ACCESSDENIED && reply.empty() && windows.accessRequests == 1 &&
           !windows.positionRequests,
       "late-refusal-recorded-no-position");
  // A request Windows ended without an answer is not kept.
  reset();
  windows.accessStatus = geo::kStarted;
  need(fix(100, 100) == HRESULT_FROM_WIN32(ERROR_TIMEOUT) && access.pending(), "ended-request-pending");
  windows.accessStatus = geo::kCanceled;
  need(fix(100, 100) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && windows.accessRequests == 2 &&
           !access.pending(),
       "ended-request-replaced");
  reset();

  windows.fixStatus = geo::kError;
  windows.fixError = E_ACCESSDENIED;
  need(fix(1000, 100) == E_ACCESSDENIED && reply.empty(), "geolocator-error-reported");
  windows.fixStatus = geo::kStarted;
  windows.fixError = S_OK;
  need(fix(100, 100) == HRESULT_FROM_WIN32(ERROR_TIMEOUT) && windows.canceled && reply.empty() &&
           !windows.accessCanceled,
       "geolocator-timeout-cancels-position-only");
  need(fix(5000, 2) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && windows.canceled && reply.empty() &&
           windows.positionRequests,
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
  // ILocation's fix ends by the budget too, whatever the caller's time-out.
  legacy.stale = true;
  {
    const auto started = GetTickCount64();
    need(fixIn(300, 30000, [] { return true; }) == HRESULT_FROM_WIN32(ERROR_TIMEOUT) && reply.empty() &&
             GetTickCount64() - started >= 250 && GetTickCount64() - started < 1500,
         "ilocation-fix-budget-capped");
  }
  legacy.stale = false;
  // A fix's time starts once its setup is done: a slow ILocation status or
  // a slow Geolocation activation does not shorten it.
  reset();
  legacy.state = REPORT_RUNNING;
  legacy.stale = true;
  legacy.pause = 400;
  {
    const auto started = GetTickCount64();
    need(fixIn(loc::kFixBudget, 900, [] { return true; }) == HRESULT_FROM_WIN32(ERROR_TIMEOUT) &&
             reply.empty() && legacy.reads && !instances && GetTickCount64() - started >= 1250 &&
             GetTickCount64() - started < 1900,
         "ilocation-fix-timeout-after-slow-status");
  }
  legacy.stale = false;
  legacy.state = REPORT_NOT_SUPPORTED;
  reset();
  windows.accessStatus = geo::kStarted;
  slowOpen = 400;
  {
    const auto started = GetTickCount64();
    need(fixIn(loc::kFixBudget, 900, [] { return true; }) == HRESULT_FROM_WIN32(ERROR_TIMEOUT) &&
             reply.empty() && access.pending() && !windows.positionRequests &&
             GetTickCount64() - started >= 1250 && GetTickCount64() - started < 1900,
         "geolocation-fix-timeout-after-slow-open");
  }
  // The budget still counts that setup.
  reset();
  legacy.pause = 400;
  windows.accessStatus = geo::kStarted;
  {
    const auto started = GetTickCount64();
    need(fixIn(700, 30000, [] { return true; }) == HRESULT_FROM_WIN32(ERROR_TIMEOUT) && reply.empty() &&
             GetTickCount64() - started >= 650 && GetTickCount64() - started < 1300,
         "fix-budget-counts-slow-setup");
  }

  // Query: the request's arguments, ILocation's creation and the reply's
  // shape around Answer.
  reset();
  legacy.state = REPORT_NOT_SUPPORTED;
  HRESULT created = S_OK;
  DWORD slow = 0;  // ms ILocation's creation takes
  const auto create = [&](loc::ComPtr<ILocation>* service) {
    if (slow) Sleep(slow);
    if (SUCCEEDED(created)) *service = &legacy;
    return created;
  };
  const auto query = [&](bool fixes, const loc::Values& args, DWORD flags) {
    reply.clear();
    begin(fixes);
    const DWORD result = loc::Query(fixes, args, flags, create, open, access, [] { return true; }, &reply);
    clean();
    return result;
  };
  // A failure's reply: its HRESULT, the step it came from and the helper's
  // token (this thread's own, as the helper's always is).
  const auto failedAt = [&](HRESULT hr, const wchar_t* step) {
    return reply.size() == 3 && reply[0] == std::to_wstring(hr) && reply[1] == step &&
           reply[2].starts_with(L"thread=own elevation=") && !reply[2].ends_with(L"=");
  };
  need(query(false, {}, 0) == ERROR_SUCCESS && reply == loc::Values{L"0", L"4"} && !windows.accessRequests,
       "query-status-geolocation");
  created = REGDB_E_CLASSNOTREG;
  capability.consent = {geo::kCapabilityDeniedByUser};
  need(query(false, {}, 0) == ERROR_SUCCESS && failedAt(E_ACCESSDENIED, L"geolocation.status"),
       "query-status-hresult-reply");
  missing = true;
  need(query(false, {}, 0) == ERROR_SUCCESS && failedAt(REGDB_E_CLASSNOTREG, L"location-api.create"),
       "query-no-location-at-all");
  missing = false;
  created = S_OK;
  reset();
  legacy.state = REPORT_ACCESS_DENIED;
  need(query(false, {}, 0) == ERROR_SUCCESS && failedAt(E_ACCESSDENIED, L"location-api.status"),
       "query-ilocation-step");
  legacy.state = REPORT_NOT_SUPPORTED;
  windows.accessStatus = geo::kStarted;
  need(query(true, {L"60000", L"100"}, 1) == ERROR_SUCCESS &&
           failedAt(HRESULT_FROM_WIN32(ERROR_TIMEOUT), L"geolocation.access-wait") && access.pending() &&
           windows.accessRequests == 1,
       "query-fix-pending-prompt");
  windows.accessStatus = geo::kCompleted;
  need(query(true, {L"60000", L"1000"}, 0) == ERROR_SUCCESS && reply.size() == 9 && reply[0] == L"0" &&
           windows.desired == 0 && windows.accessRequests == 2,
       "query-fix");
  // Issue #964: a fix failed with ERROR_NO_TOKEN, about once a second, with
  // nothing to say which Windows call gave it. Windows' asynchronous answer to
  // the access request and to the position request each name their step.
  reset();
  const HRESULT noToken = HRESULT_FROM_WIN32(ERROR_NO_TOKEN);
  windows.accessStatus = geo::kError;
  windows.accessError = noToken;
  need(query(true, {L"60000", L"1000"}, 0) == ERROR_SUCCESS && failedAt(noToken, L"geolocation.access-wait") &&
           !access.pending() && !windows.positionRequests,
       "query-fix-access-error-step");
  reset();
  windows.fixStatus = geo::kError;
  windows.fixError = noToken;
  need(query(true, {L"60000", L"1000"}, 0) == ERROR_SUCCESS && failedAt(noToken, L"geolocation.position-wait") &&
           windows.positionRequests == 1,
       "query-fix-position-error-step");
  windows.fixStatus = geo::kCompleted;
  windows.fixError = S_OK;
  // An impersonating thread is named as one.
  reset();
  capability.consent = {geo::kCapabilityDeniedByUser};
  if (ImpersonateSelf(SecurityImpersonation)) {
    query(false, {}, 0);
    RevertToSelf();
    need(reply.size() == 3 && reply[2].starts_with(L"thread=impersonating elevation="),
         "query-failure-impersonating-thread");
  } else {
    need(false, "impersonate-self");
  }
  // A fix has the caller's time from when it starts, once ILocation is
  // created and its status read (or Geolocation opened), so that this setup
  // does not shorten a short fix...
  const HRESULT timedOut = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
  reset();
  windows.accessStatus = geo::kStarted;
  slow = 400;
  {
    const auto started = GetTickCount64();
    need(query(true, {L"60000", L"900"}, 0) == ERROR_SUCCESS &&
             failedAt(timedOut, L"geolocation.access-wait") && GetTickCount64() - started >= 1250 &&
             GetTickCount64() - started < 1900 && access.pending(),
         "query-fix-timeout-from-fix-start");
  }
  reset();
  legacy.state = REPORT_RUNNING;
  legacy.stale = true;
  {
    const auto started = GetTickCount64();
    need(query(true, {L"60000", L"900"}, 0) == ERROR_SUCCESS && failedAt(timedOut, L"location-api.wait") &&
             GetTickCount64() - started >= 1250 && GetTickCount64() - started < 1900 && legacy.reads &&
             !instances,
         "query-ilocation-fix-timeout-from-fix-start");
  }
  legacy.state = REPORT_NOT_SUPPORTED;
  legacy.stale = false;
  // ... while the fix's waits end kFixBudget (28 s) after Query's start
  // (ILocation's creation included), which leaves the client's wait room for
  // every margin the budget reserves.
  reset();
  slow = 1000;
  need(loc::kFixBudget == 28000 &&
           loc::kFixBudget + loc::kStartMargin + 3 * loc::kLiveWait + loc::kPositionGrace +
                   loc::kOpenMargin <=
               gesher::binder::desktop_filesystem_wire::kLocationFixWait &&
           query(true, {L"60000", L"30000"}, 0) == ERROR_SUCCESS && reply.size() == 9 &&
           windows.timeout <= static_cast<int64_t>(loc::kFixBudget - 900) * 10000 &&
           windows.timeout > static_cast<int64_t>(loc::kFixBudget - 2500) * 10000,
       "query-fix-budget-from-query-start");
  slow = 0;
  need(query(false, {L"x"}, 0) == ERROR_INVALID_PARAMETER && query(false, {}, 1) == ERROR_INVALID_PARAMETER &&
           query(true, {L"1", L"0"}, 0) == ERROR_INVALID_PARAMETER &&
           query(true, {L"1", L"30001"}, 0) == ERROR_INVALID_PARAMETER &&
           query(true, {L"86400001", L"1"}, 0) == ERROR_INVALID_PARAMETER &&
           query(true, {L"1", L"1"}, 2) == ERROR_INVALID_PARAMETER && reply.empty(),
       "query-arguments");
  reset();
  need(objects == 0, "geolocation-released");

  // This Windows' own classes, as the helper opens them: the status check
  // answers at once, in the reply's shape, whatever the account allows.
  {
    loc::Geolocation real;
    if (SUCCEEDED(loc::OpenGeolocation(&real))) need(real.statics && real.locator, "real-geolocation");
    loc::Values answer;
    const auto started = GetTickCount64();
    need(loc::Query(false, {}, 0, [] { return true; }, &answer) == ERROR_SUCCESS &&
             ((answer.size() == 3 && _wtoi(answer[0].c_str()) < 0 && !answer[1].empty() &&
               answer[2].starts_with(L"thread=")) ||
              (answer.size() == 2 && answer[0] == L"0" && (answer[1] == L"3" || answer[1] == L"4"))) &&
             GetTickCount64() - started < 2000 && !loc::HelperAccess().pending(),
         "real-status");
  }
}

inline void Check(void (*need)(bool, const char*)) {
  namespace loc = gesher::desktop_location;
  Sensor source;
  loc::Values reply;
  auto fix = [&](bool live) {
    reply.clear();
    auto hr = loc::Fix(&source, true, 60000, GetTickCount64() + 50, [live] { return live; }, &reply);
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
  {
    // At Fix's deadline (50 ms), not later.
    const auto started = GetTickCount64();
    need(fix(true) == HRESULT_FROM_WIN32(ERROR_TIMEOUT) && GetTickCount64() - started < 1000,
         "stale-fix-times-out");
  }
  CheckGeolocation(need);
}
}  // namespace location_fixture
