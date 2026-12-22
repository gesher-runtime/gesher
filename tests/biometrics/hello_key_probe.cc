// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Manual Windows probe for the keystore user-authentication design (ADR 0102).
// It answers, on a real machine, the facts that design depends on and that
// Microsoft's documentation does not settle:
//
//   hello_key_probe supported            KeyCredentialManager.IsSupportedAsync; no UI
//   hello_key_probe create <name>        RequestCreateAsync(FailIfExists): status, time
//                                        taken (a prompt or not), public key SHA-256,
//                                        and the interfaces the credential implements
//   hello_key_probe open <name>          OpenAsync: status and public key; must show no UI
//   hello_key_probe sign <name> [n]      RequestSignAsync n times (2 by default) over one
//                                        fixed challenge: time taken by each (one prompt
//                                        each, or a cached confirmation), whether the
//                                        signatures are identical (deterministic, needed
//                                        to derive a secret), and which padding verifies
//                                        (PKCS#1 v1.5 or PSS, both SHA-256)
//   hello_key_probe delete <name>        DeleteAsync
//
// Not run in CI: create and sign need a person at the machine. Build (llvm-mingw):
//   x86_64-w64-mingw32-clang++ -std=c++17 -O1 -static hello_key_probe.cc \
//       -o hello_key_probe.exe -lruntimeobject -lbcrypt -lole32 -lcrypt32
// Under Wine 9 the classes activate, IsSupportedAsync answers false and the
// other calls return E_NOTIMPL.

// BCryptHash and the algorithm pseudo-handles are Windows 10 APIs.
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <roapi.h>
#include <winstring.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vector>

// The Windows Runtime interfaces the probe calls, declared by their ABI as the
// device natives do (compat/devices/winrt.h): the Windows SDK's IDL
// (windows.security.credentials.idl, windows.security.cryptography.idl).
struct IBuffer : IInspectable {};

struct IAsyncInfoAbi : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_Id(UINT32* id) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Status(int* status) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_ErrorCode(HRESULT* code) = 0;
  virtual HRESULT STDMETHODCALLTYPE Cancel() = 0;
  virtual HRESULT STDMETHODCALLTYPE Close() = 0;
};
const IID IID_IAsyncInfoAbi = {
    0x00000036, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

template <typename T>
struct IAsyncOperationAbi : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE put_Completed(IUnknown* handler) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Completed(IUnknown** handler) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetResults(T* results) = 0;
};

struct IKeyCredentialOperationResult : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_Result(IBuffer** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Status(int* value) = 0;
};

struct IKeyCredential : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_Name(HSTRING* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE RetrievePublicKeyWithDefaultBlobType(IBuffer** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE RetrievePublicKeyWithBlobType(int blobType,
                                                                  IBuffer** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE RequestSignAsync(
      IBuffer* data, IAsyncOperationAbi<IKeyCredentialOperationResult*>** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetAttestationAsync(IUnknown** value) = 0;
};

struct IKeyCredentialRetrievalResult : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_Credential(IKeyCredential** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Status(int* value) = 0;
};

using RetrievalOperation = IAsyncOperationAbi<IKeyCredentialRetrievalResult*>;

struct IKeyCredentialManagerStatics : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE IsSupportedAsync(IAsyncOperationAbi<boolean>** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE RenewAttestationAsync(IUnknown** operation) = 0;
  virtual HRESULT STDMETHODCALLTYPE RequestCreateAsync(HSTRING name, int option,
                                                       RetrievalOperation** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE OpenAsync(HSTRING name, RetrievalOperation** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE DeleteAsync(HSTRING name, IUnknown** operation) = 0;
};
const IID IID_IKeyCredentialManagerStatics = {
    0x6aac468b, 0x0ef1, 0x4ce0, {0x82, 0x90, 0x41, 0x06, 0xda, 0x6a, 0x63, 0xb5}};

struct ICryptographicBufferStatics : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE Compare(IBuffer* a, IBuffer* b, boolean* equal) = 0;
  virtual HRESULT STDMETHODCALLTYPE GenerateRandom(UINT32 length, IBuffer** buffer) = 0;
  virtual HRESULT STDMETHODCALLTYPE GenerateRandomNumber(UINT32* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE CreateFromByteArray(UINT32 size, BYTE* value,
                                                        IBuffer** buffer) = 0;
  virtual HRESULT STDMETHODCALLTYPE CopyToByteArray(IBuffer* buffer, UINT32* size,
                                                    BYTE** value) = 0;
};
const IID IID_ICryptographicBufferStatics = {
    0x320b7e22, 0x3cb0, 0x4cdf, {0x86, 0x63, 0x1d, 0x28, 0x91, 0x00, 0x65, 0xeb}};

constexpr int kStarted = 0, kCompleted = 1, kCanceled = 2;
constexpr int kStatusSuccess = 0;
constexpr int kFailIfExists = 1;
constexpr int kX509SubjectPublicKeyInfo = 0;

namespace {

ICryptographicBufferStatics* gBuffers = nullptr;
IKeyCredentialManagerStatics* gManager = nullptr;

template <typename T>
void Release(T*& p) {
  if (p != nullptr) p->Release();
  p = nullptr;
}

struct Str {
  HSTRING s = nullptr;
  explicit Str(const wchar_t* text) {
    WindowsCreateString(text, static_cast<UINT32>(wcslen(text)), &s);
  }
  ~Str() { WindowsDeleteString(s); }
};

// Polls IAsyncInfo until the operation leaves Started; returns its final HRESULT.
HRESULT Wait(IUnknown* async) {
  IAsyncInfoAbi* info = nullptr;
  HRESULT hr = async->QueryInterface(IID_IAsyncInfoAbi, reinterpret_cast<void**>(&info));
  if (FAILED(hr)) return hr;
  int status = kStarted;
  while (SUCCEEDED(hr = info->get_Status(&status)) && status == kStarted) Sleep(5);
  if (SUCCEEDED(hr) && status != kCompleted) {
    HRESULT code = E_FAIL;
    info->get_ErrorCode(&code);
    hr = status == kCanceled ? E_ABORT : code;
  }
  Release(info);
  return hr;
}

std::vector<BYTE> Bytes(IBuffer* buffer) {
  UINT32 size = 0;
  BYTE* data = nullptr;
  std::vector<BYTE> out;
  if (SUCCEEDED(gBuffers->CopyToByteArray(buffer, &size, &data)) && data != nullptr) {
    out.assign(data, data + size);
    CoTaskMemFree(data);
  }
  return out;
}

void PrintSha256(const char* label, const std::vector<BYTE>& bytes) {
  BYTE digest[32] = {};
  BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, const_cast<BYTE*>(bytes.data()),
             static_cast<ULONG>(bytes.size()), digest, sizeof(digest));
  printf("%s (%zu bytes) sha256=", label, bytes.size());
  for (BYTE b : digest) printf("%02x", b);
  printf("\n");
}

const char* StatusName(int s) {
  switch (s) {
    case 0: return "Success";
    case 1: return "UnknownError";
    case 2: return "NotFound";
    case 3: return "UserCanceled";
    case 4: return "UserPrefersPassword";
    case 5: return "CredentialAlreadyExists";
    case 6: return "SecurityDeviceLocked";
    default: return "(newer status)";
  }
}

void PrintInterfaces(IInspectable* object) {
  ULONG count = 0;
  IID* iids = nullptr;
  if (FAILED(object->GetIids(&count, &iids))) return;
  for (ULONG i = 0; i < count; i++) {
    wchar_t text[64] = {};
    StringFromGUID2(iids[i], text, 64);
    printf("  implements %ls\n", text);
  }
  CoTaskMemFree(iids);
}

// The credential's public key as an X.509 SubjectPublicKeyInfo.
std::vector<BYTE> PublicKey(IKeyCredential* credential) {
  IBuffer* buffer = nullptr;
  std::vector<BYTE> out;
  if (SUCCEEDED(credential->RetrievePublicKeyWithBlobType(kX509SubjectPublicKeyInfo, &buffer))) {
    out = Bytes(buffer);
  }
  Release(buffer);
  return out;
}

IKeyCredential* Retrieve(RetrievalOperation* op, ULONGLONG start) {
  HRESULT hr = Wait(op);
  printf("  completed after %llu ms, hr=0x%08lx\n", GetTickCount64() - start,
         static_cast<unsigned long>(hr));
  IKeyCredentialRetrievalResult* result = nullptr;
  IKeyCredential* credential = nullptr;
  if (SUCCEEDED(hr) && SUCCEEDED(op->GetResults(&result))) {
    int status = -1;
    result->get_Status(&status);
    printf("  status %s\n", StatusName(status));
    if (status == kStatusSuccess) result->get_Credential(&credential);
  }
  Release(result);
  return credential;
}

bool VerifyWith(const std::vector<BYTE>& spki, const std::vector<BYTE>& challenge,
                const std::vector<BYTE>& signature, bool pss) {
  CERT_PUBLIC_KEY_INFO* info = nullptr;
  DWORD size = 0;
  if (!CryptDecodeObjectEx(X509_ASN_ENCODING, X509_PUBLIC_KEY_INFO, spki.data(),
                           static_cast<DWORD>(spki.size()), CRYPT_DECODE_ALLOC_FLAG, nullptr,
                           &info, &size)) {
    return false;
  }
  BCRYPT_KEY_HANDLE key = nullptr;
  bool ok = CryptImportPublicKeyInfoEx2(X509_ASN_ENCODING, info, 0, nullptr, &key);
  LocalFree(info);
  if (!ok) return false;
  BYTE digest[32] = {};
  BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, const_cast<BYTE*>(challenge.data()),
             static_cast<ULONG>(challenge.size()), digest, sizeof(digest));
  NTSTATUS status;
  if (pss) {
    BCRYPT_PSS_PADDING_INFO padding = {BCRYPT_SHA256_ALGORITHM, 32};
    status = BCryptVerifySignature(key, &padding, digest, sizeof(digest),
                                   const_cast<BYTE*>(signature.data()),
                                   static_cast<ULONG>(signature.size()), BCRYPT_PAD_PSS);
  } else {
    BCRYPT_PKCS1_PADDING_INFO padding = {BCRYPT_SHA256_ALGORITHM};
    status = BCryptVerifySignature(key, &padding, digest, sizeof(digest),
                                   const_cast<BYTE*>(signature.data()),
                                   static_cast<ULONG>(signature.size()), BCRYPT_PAD_PKCS1);
  }
  BCryptDestroyKey(key);
  return status == 0;
}

int Usage() {
  fprintf(stderr, "usage: hello_key_probe supported | create <name> | open <name> |"
                  " sign <name> [count] | delete <name>\n");
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) return Usage();
  if (FAILED(RoInitialize(RO_INIT_MULTITHREADED))) return 1;
  Str managerClass(L"Windows.Security.Credentials.KeyCredentialManager");
  Str bufferClass(L"Windows.Security.Cryptography.CryptographicBuffer");
  if (FAILED(RoGetActivationFactory(managerClass.s, IID_IKeyCredentialManagerStatics,
                                    reinterpret_cast<void**>(&gManager))) ||
      FAILED(RoGetActivationFactory(bufferClass.s, IID_ICryptographicBufferStatics,
                                    reinterpret_cast<void**>(&gBuffers)))) {
    fprintf(stderr, "KeyCredentialManager is not available\n");
    return 1;
  }
  const char* mode = argv[1];
  if (strcmp(mode, "supported") == 0) {
    IAsyncOperationAbi<boolean>* op = nullptr;
    boolean supported = false;
    HRESULT hr = gManager->IsSupportedAsync(&op);
    if (SUCCEEDED(hr)) hr = Wait(op);
    if (SUCCEEDED(hr)) hr = op->GetResults(&supported);
    printf("IsSupportedAsync: hr=0x%08lx supported=%d\n", static_cast<unsigned long>(hr),
           supported ? 1 : 0);
    Release(op);
    return SUCCEEDED(hr) && supported ? 0 : 1;
  }
  if (argc < 3) return Usage();
  wchar_t name[256] = {};
  MultiByteToWideChar(CP_UTF8, 0, argv[2], -1, name, 255);
  Str credentialName(name);
  ULONGLONG start = GetTickCount64();
  if (strcmp(mode, "delete") == 0) {
    IUnknown* action = nullptr;
    HRESULT hr = gManager->DeleteAsync(credentialName.s, &action);
    if (SUCCEEDED(hr)) hr = Wait(action);
    printf("DeleteAsync: hr=0x%08lx\n", static_cast<unsigned long>(hr));
    Release(action);
    return SUCCEEDED(hr) ? 0 : 1;
  }
  RetrievalOperation* op = nullptr;
  HRESULT hr;
  if (strcmp(mode, "create") == 0) {
    printf("RequestCreateAsync(FailIfExists)\n");
    hr = gManager->RequestCreateAsync(credentialName.s, kFailIfExists, &op);
  } else if (strcmp(mode, "open") == 0 || strcmp(mode, "sign") == 0) {
    printf("OpenAsync\n");
    hr = gManager->OpenAsync(credentialName.s, &op);
  } else {
    return Usage();
  }
  if (FAILED(hr)) {
    printf("call failed: hr=0x%08lx\n", static_cast<unsigned long>(hr));
    return 1;
  }
  IKeyCredential* credential = Retrieve(op, start);
  Release(op);
  if (credential == nullptr) return 1;
  std::vector<BYTE> spki = PublicKey(credential);
  PrintSha256("public key", spki);
  PrintInterfaces(credential);
  if (strcmp(mode, "sign") != 0) {
    Release(credential);
    return 0;
  }
  int count = argc > 3 ? atoi(argv[3]) : 2;
  std::vector<BYTE> challenge(32);
  for (size_t i = 0; i < challenge.size(); i++) challenge[i] = static_cast<BYTE>(0xA5 ^ i);
  std::vector<BYTE> first;
  int rc = 0;
  for (int i = 0; i < count; i++) {
    IBuffer* data = nullptr;
    gBuffers->CreateFromByteArray(static_cast<UINT32>(challenge.size()), challenge.data(), &data);
    IAsyncOperationAbi<IKeyCredentialOperationResult*>* sign = nullptr;
    start = GetTickCount64();
    hr = credential->RequestSignAsync(data, &sign);
    Release(data);
    if (SUCCEEDED(hr)) hr = Wait(sign);
    printf("sign %d: completed after %llu ms, hr=0x%08lx\n", i + 1, GetTickCount64() - start,
           static_cast<unsigned long>(hr));
    IKeyCredentialOperationResult* result = nullptr;
    if (SUCCEEDED(hr) && SUCCEEDED(sign->GetResults(&result))) {
      int status = -1;
      result->get_Status(&status);
      printf("  status %s\n", StatusName(status));
      IBuffer* signatureBuffer = nullptr;
      if (status == kStatusSuccess && SUCCEEDED(result->get_Result(&signatureBuffer))) {
        std::vector<BYTE> signature = Bytes(signatureBuffer);
        PrintSha256("  signature", signature);
        printf("  verifies as PKCS#1 v1.5 SHA-256: %s, as PSS SHA-256: %s\n",
               VerifyWith(spki, challenge, signature, false) ? "yes" : "no",
               VerifyWith(spki, challenge, signature, true) ? "yes" : "no");
        if (first.empty()) {
          first = signature;
        } else {
          bool same = first == signature;
          printf("  identical to the first signature: %s\n", same ? "yes" : "no");
          if (!same) rc = 3;
        }
      }
      Release(signatureBuffer);
    }
    Release(result);
    Release(sign);
  }
  Release(credential);
  return rc;
}
