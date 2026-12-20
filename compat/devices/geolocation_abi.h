// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Gesher (devices track): the Windows.Devices.Geolocation interfaces Gesher
// calls, and Windows.Security.Authorization.AppCapabilityAccess's location
// check, by their ABI (IIDs and vtables, as the Windows SDK describes them).
// Shared by the direct runtime's location_win.cc and the protected desktop
// helper's compat/binder/desktop_location.h (docs/devices.md).
#pragma once

#include <windows.h>
#include <stdint.h>

#include "winrt.h"

namespace gesher::devices::geolocation {

using winrt::IAsyncOperation;
using winrt::IInspectable;
using winrt::IReference;

inline constexpr wchar_t kGeolocator[] = L"Windows.Devices.Geolocation.Geolocator";

// Windows.Foundation.DateTime and TimeSpan: 100 ns ticks.
struct DateTime {
  int64_t UniversalTime;
};
struct TimeSpan {
  int64_t Duration;
};

// GeolocationAccessStatus.
enum Access : int { kAccessUnspecified = 0, kAccessAllowed = 1, kAccessDenied = 2 };

// PositionStatus.
enum PositionStatus : int {
  kReady = 0,
  kInitializing = 1,
  kNoData = 2,
  kDisabled = 3,
  kNotInitialized = 4,
  kNotAvailable = 5,
};

// Windows.Foundation.AsyncStatus.
enum AsyncStatus : int { kStarted = 0, kCompleted = 1, kCanceled = 2, kError = 3 };

struct IGeocoordinate : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_Latitude(double* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Longitude(double* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Altitude(IReference<double>** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Accuracy(double* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_AltitudeAccuracy(IReference<double>** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Heading(IReference<double>** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Speed(IReference<double>** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Timestamp(DateTime* value) = 0;
};

struct IGeocoordinateWithPositionData : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_PositionSource(int* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_SatelliteData(IInspectable** value) = 0;
};

struct IGeoposition : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_Coordinate(IGeocoordinate** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_CivicAddress(IInspectable** value) = 0;
};

struct IGeolocator : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_DesiredAccuracy(int* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_DesiredAccuracy(int value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_MovementThreshold(double* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_MovementThreshold(double value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_ReportInterval(UINT32* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_ReportInterval(UINT32 value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_LocationStatus(int* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetGeopositionAsync(
      IAsyncOperation<IGeoposition*>** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetGeopositionAsyncWithAgeAndTimeout(
      TimeSpan maximumAge, TimeSpan timeout, IAsyncOperation<IGeoposition*>** value) = 0;
  // add_/remove_PositionChanged and StatusChanged follow; not used.
};

struct IGeolocatorStatics : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE RequestAccessAsync(IAsyncOperation<int>** value) = 0;
  // GetGeopositionHistoryAsync and its overload follow; not used.
};

// Windows.Security.Authorization.AppCapabilityAccess (UniversalApiContract
// 8.0): the desktop user's consent for a capability, read without a prompt.
inline constexpr wchar_t kAppCapability[] =
    L"Windows.Security.Authorization.AppCapabilityAccess.AppCapability";
inline constexpr wchar_t kLocationCapability[] = L"location";

// AppCapabilityAccessStatus.
enum CapabilityAccess : int {
  kCapabilityDeniedBySystem = 0,
  kCapabilityNotDeclaredByApp = 1,
  kCapabilityDeniedByUser = 2,
  kCapabilityUserPromptRequired = 3,
  kCapabilityAllowed = 4,
};

struct IAppCapability : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_CapabilityName(winrt::HSTRING* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_User(IInspectable** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE RequestAccessAsync(IAsyncOperation<int>** operation) = 0;
  virtual HRESULT STDMETHODCALLTYPE CheckAccess(int* result) = 0;
  // add_/remove_AccessChanged follow; not used.
};

struct IAppCapabilityStatics : IInspectable {
  // The IIterable<HSTRING>, User and IMapView arguments, as their ABI pointers.
  virtual HRESULT STDMETHODCALLTYPE RequestAccessForCapabilitiesAsync(
      IInspectable* names, IAsyncOperation<IInspectable*>** operation) = 0;
  virtual HRESULT STDMETHODCALLTYPE RequestAccessForCapabilitiesForUserAsync(
      IInspectable* user, IInspectable* names, IAsyncOperation<IInspectable*>** operation) = 0;
  virtual HRESULT STDMETHODCALLTYPE Create(winrt::HSTRING name, IAppCapability** result) = 0;
  // CreateWithProcessIdForUser follows; not used.
};

inline constexpr IID IID_IGeolocator = {0xA9C3BF62, 0x4524, 0x4989,
                                        {0x8A, 0xA9, 0xDE, 0x01, 0x9D, 0x2E, 0x55, 0x1F}};
inline constexpr IID IID_IGeolocatorStatics = {
    0x9A8E7571, 0x2DF5, 0x4591, {0x9F, 0x87, 0xEB, 0x5F, 0xD8, 0x94, 0xE9, 0xB7}};
inline constexpr IID IID_IGeocoordinateWithPositionData = {
    0x95E634BE, 0xDBD6, 0x40AC, {0xB8, 0xF2, 0xA6, 0x5C, 0x03, 0x40, 0xD9, 0xA6}};
inline constexpr IID IID_IAppCapability = {0x4C49D915, 0x8A2A, 0x4295,
                                           {0x94, 0x37, 0x2D, 0xF7, 0xC3, 0x96, 0xAF, 0xF4}};
inline constexpr IID IID_IAppCapabilityStatics = {
    0x7C353E2A, 0x46EE, 0x44E5, {0xAF, 0x3D, 0x6A, 0xD3, 0xFC, 0x49, 0xBD, 0x22}};

}  // namespace gesher::devices::geolocation
