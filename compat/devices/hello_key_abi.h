// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Gesher (devices track, ADR 0102): the Windows Runtime interfaces
// hello_key_win.cc calls, declared by their ABI as winrt.h describes, from the
// Windows SDK's windows.security.credentials.idl and
// windows.security.cryptography.idl. hello_key_windows_test.cc implements them
// as fakes, so they are shared here.
#pragma once

#include <windows.h>

#include "winrt.h"

namespace gesher::devices::hello_key::abi {

using winrt::HSTRING;
using winrt::IAsyncOperation;
using winrt::IInspectable;

// Windows.Storage.Streams.IBuffer: only passed through CryptographicBuffer.
struct IBuffer : IInspectable {};

// Windows.Security.Credentials.IKeyCredentialOperationResult.
struct IKeyCredentialOperationResult : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_Result(IBuffer** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Status(int* value) = 0;
};

// Windows.Security.Credentials.IKeyCredential {9585EF8D-457B-4847-B11A-FA960BBDB138}.
struct IKeyCredential : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_Name(HSTRING* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE RetrievePublicKeyWithDefaultBlobType(IBuffer** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE RetrievePublicKeyWithBlobType(int blobType,
                                                                  IBuffer** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE RequestSignAsync(
      IBuffer* data, IAsyncOperation<IKeyCredentialOperationResult*>** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetAttestationAsync(IUnknown** value) = 0;
};

// Windows.Security.Credentials.IKeyCredentialRetrievalResult.
struct IKeyCredentialRetrievalResult : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_Credential(IKeyCredential** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Status(int* value) = 0;
};

using RetrievalOperation = IAsyncOperation<IKeyCredentialRetrievalResult*>;
using SignOperation = IAsyncOperation<IKeyCredentialOperationResult*>;

// Windows.Security.Credentials.IKeyCredentialManagerStatics
// {6AAC468B-0EF1-4CE0-8290-4106DA6A63B5}.
struct IKeyCredentialManagerStatics : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE IsSupportedAsync(IAsyncOperation<boolean>** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE RenewAttestationAsync(IUnknown** operation) = 0;
  virtual HRESULT STDMETHODCALLTYPE RequestCreateAsync(HSTRING name, int option,
                                                       RetrievalOperation** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE OpenAsync(HSTRING name, RetrievalOperation** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE DeleteAsync(HSTRING name, IUnknown** operation) = 0;
};
inline constexpr IID IID_IKeyCredentialManagerStatics = {
    0x6aac468b, 0x0ef1, 0x4ce0, {0x82, 0x90, 0x41, 0x06, 0xda, 0x6a, 0x63, 0xb5}};

// Windows.Security.Cryptography.ICryptographicBufferStatics
// {320B7E22-3CB0-4CDF-8663-1D28910065EB}.
struct ICryptographicBufferStatics : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE Compare(IBuffer* a, IBuffer* b, boolean* equal) = 0;
  virtual HRESULT STDMETHODCALLTYPE GenerateRandom(UINT32 length, IBuffer** buffer) = 0;
  virtual HRESULT STDMETHODCALLTYPE GenerateRandomNumber(UINT32* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE CreateFromByteArray(UINT32 size, BYTE* value,
                                                        IBuffer** buffer) = 0;
  virtual HRESULT STDMETHODCALLTYPE CopyToByteArray(IBuffer* buffer, UINT32* size,
                                                    BYTE** value) = 0;
};
inline constexpr IID IID_ICryptographicBufferStatics = {
    0x320b7e22, 0x3cb0, 0x4cdf, {0x86, 0x63, 0x1d, 0x28, 0x91, 0x00, 0x65, 0xeb}};

inline constexpr wchar_t kKeyCredentialManager[] =
    L"Windows.Security.Credentials.KeyCredentialManager";
inline constexpr wchar_t kCryptographicBuffer[] =
    L"Windows.Security.Cryptography.CryptographicBuffer";

// KeyCredentialCreationOption.
constexpr int kReplaceExisting = 0;
constexpr int kFailIfExists = 1;
// CryptographicPublicKeyBlobType.X509SubjectPublicKeyInfo.
constexpr int kX509SubjectPublicKeyInfo = 0;
// AsyncStatus.
constexpr int kAsyncStarted = 0, kAsyncCompleted = 1, kAsyncCanceled = 2;

}  // namespace gesher::devices::hello_key::abi
