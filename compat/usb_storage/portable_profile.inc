// Internal to private_data_migration.cc: shares its no-follow, retained-parent
// file primitives. Never include this in a desktop or application component.
namespace {
constexpr wchar_t kPortableJournal[] = L"portable-profile.journal";
constexpr wchar_t kPortableSnapshot[] = L"portable-data.gsh";
constexpr uint32_t kPortableInitial = 0, kPortableClean = 1, kPortableOpen = 2,
    kPortableImporting = 3, kPortableVerified = 4, kPortableOldMoved = 5, kPortableSaving = 6;
struct PortableJournal {
  uint32_t phase = kPortableInitial, prior = kPortableInitial;
  FILE_ID_INFO data{}, stage{}, previous{}, output{};
  std::array<BYTE, 32> committed{}, candidate{};
  std::wstring stage_leaf, previous_leaf, output_leaf;
};
std::wstring PortableNonce() {
  std::array<BYTE, 16> random{};
  Need(BCryptGenRandom(nullptr, random.data(), static_cast<ULONG>(random.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0);
  return Hex(random.data(), random.size());
}
bool PortableMissing(const Failure& failure) { return failure.code == ERROR_FILE_NOT_FOUND || failure.code == ERROR_PATH_NOT_FOUND; }
bool PortableZero(const std::array<BYTE, 32>& hash) { return std::all_of(hash.begin(), hash.end(), [](BYTE b) { return b == 0; }); }
void PortableId(std::vector<BYTE>& bytes, const FILE_ID_INFO& id) {
  ArchiveNumber(bytes, id.VolumeSerialNumber, 8);
  bytes.insert(bytes.end(), std::begin(id.FileId.Identifier), std::end(id.FileId.Identifier));
}
std::vector<BYTE> PortableEncode(const PortableJournal& state) {
  std::vector<BYTE> bytes{'G','S','P','J','0','0','0','1'};
  ArchiveNumber(bytes, state.phase, 4); ArchiveNumber(bytes, state.prior, 4);
  for (const auto& id : {state.data, state.stage, state.previous, state.output}) PortableId(bytes, id);
  bytes.insert(bytes.end(), state.committed.begin(), state.committed.end());
  bytes.insert(bytes.end(), state.candidate.begin(), state.candidate.end());
  for (const auto* name : {&state.stage_leaf, &state.previous_leaf, &state.output_leaf}) {
    Need(name->size() <= 80); ArchiveNumber(bytes, name->size(), 4);
    const auto* at = reinterpret_cast<const BYTE*>(name->data()); bytes.insert(bytes.end(), at, at + name->size() * 2);
  }
  return bytes;
}
PortableJournal PortableDecode(const std::vector<BYTE>& bytes) {
  Need(bytes.size() >= 188 && bytes.size() <= 668 && !std::memcmp(bytes.data(), "GSPJ0001", 8));
  PortableJournal state; size_t at = 8;
  state.phase = static_cast<uint32_t>(ArchiveValue(bytes, at, 4)); at += 4;
  state.prior = static_cast<uint32_t>(ArchiveValue(bytes, at, 4)); at += 4;
  Need(state.phase <= kPortableSaving && state.prior <= kPortableOpen);
  for (auto* id : {&state.data, &state.stage, &state.previous, &state.output}) {
    id->VolumeSerialNumber = ArchiveValue(bytes, at, 8); at += 8;
    Need(at + 16 <= bytes.size()); std::copy_n(bytes.data() + at, 16, id->FileId.Identifier); at += 16;
  }
  for (auto* hash : {&state.committed, &state.candidate}) {
    Need(at + 32 <= bytes.size()); std::copy_n(bytes.data() + at, 32, hash->data()); at += 32;
  }
  for (auto* name : {&state.stage_leaf, &state.previous_leaf, &state.output_leaf}) {
    const auto length = ArchiveValue(bytes, at, 4); at += 4; Need(length <= 80 && length * 2 <= bytes.size() - at);
    *name = ArchiveText(std::span(bytes).subspan(at, static_cast<size_t>(length * 2))); at += static_cast<size_t>(length * 2);
    Need(name->empty() || (name->find_first_not_of(L"abcdefghijklmnopqrstuvwxyz0123456789-.") == name->npos &&
        name->find(L"..") == name->npos && !name->starts_with(L".")), ERROR_INVALID_NAME);
  }
  Need(at == bytes.size()); return state;
}
std::vector<BYTE> PortableAuthorityUser() {
  HANDLE raw = nullptr; Win(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)); Handle token(raw);
  auto user = User(raw);
  Need(IsWellKnownSid(reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid, WinLocalSystemSid), ERROR_ACCESS_DENIED);
  return user;
}
void ErasePortableTree(HANDLE parent, const std::wstring& leaf, const FILE_ID_INFO& expected, const Security& security) {
  Need(leaf.starts_with(L"data.portable-") && leaf.size() <= 80, ERROR_INVALID_NAME);
  Handle root(Open(parent, leaf, FILE_ALL_ACCESS, FILE_OPEN, true, FILE_SHARE_READ | FILE_SHARE_WRITE));
  Info(root.value, true); security.Verify(root.value); Need(Same(Id(root.value), expected), ERROR_NOT_SAME_OBJECT);
  auto nodes = Inventory(root.value);
  for (size_t i = nodes.size(); i-- > 0;) {
    security.Verify(nodes[i].file.value); ClearReadOnly(nodes[i].file.value);
    FILE_DISPOSITION_INFO disposition{TRUE}; Win(SetFileInformationByHandle(nodes[i].file.value, FileDispositionInfo, &disposition, sizeof(disposition)));
    nodes[i].file.close();
  }
}
} // namespace

struct PortableProfile::State {
  PortableProfileSpec spec;
  std::vector<BYTE> authority_user, private_user;
  Security authority_security, data_security;
  Chain journal_root, private_parent;
  std::unique_ptr<Chain> desktop;
  std::unique_ptr<PortableDataKey> key;
  PortableJournal journal;
  bool recorded = false, active = false;
  explicit State(const PortableProfileSpec& input)
      : spec(input), authority_user(PortableAuthorityUser()), private_user(User(input.private_token)),
        authority_security(reinterpret_cast<const TOKEN_USER*>(authority_user.data())->User.Sid),
        data_security(reinterpret_cast<const TOKEN_USER*>(private_user.data())->User.Sid, input.system_server_sid),
        journal_root(Full(input.journal_directory), FILE_ALL_ACCESS),
        private_parent(Full(input.private_data).substr(0, Full(input.private_data).find_last_of(L'\\')), FILE_ALL_ACCESS) {
    Need(input.desktop_token && input.private_token && input.initial_migration, ERROR_INVALID_PARAMETER);
    Need(!IsWellKnownSid(reinterpret_cast<const TOKEN_USER*>(private_user.data())->User.Sid, WinLocalSystemSid), ERROR_ACCESS_DENIED);
    Need(Full(input.private_data).ends_with(L"\\data"), ERROR_INVALID_NAME);
    authority_security.Verify(journal_root.get()); data_security.Verify(private_parent.get());
    try {
      Handle file(gesher::usb_storage::Open(journal_root.get(), kPortableJournal, GENERIC_READ | READ_CONTROL,
          FILE_OPEN, false, FILE_SHARE_READ));
      Info(file.value, false); authority_security.Verify(file.value); Need(Size(file.value) <= 668);
      journal = PortableDecode(ReadSmall(file.value)); recorded = true;
    } catch (const Failure& failure) { if (!PortableMissing(failure)) throw; }
  }
  void Desktop(const std::function<void()>& operation) const {
    Win(ImpersonateLoggedOnUser(spec.desktop_token));
    try { operation(); } catch (...) { if (!RevertToSelf()) std::abort(); throw; }
    if (!RevertToSelf()) std::abort();
  }
  void Save() {
    const auto leaf = L"portable-journal-" + PortableNonce() + L".pending";
    Handle output(gesher::usb_storage::Open(journal_root.get(), leaf, FILE_ALL_ACCESS, FILE_CREATE,
        false, FILE_SHARE_READ, authority_security.sd.value));
    Write(output.value, PortableEncode(journal));
    Rename(output.value, journal_root.get(), kPortableJournal, true); recorded = true;
  }
  Handle Snapshot() const {
    Handle file;
    Desktop([&] { file = Handle(gesher::usb_storage::Open(desktop->get(), kPortableSnapshot,
        GENERIC_READ | FILE_READ_ATTRIBUTES, FILE_OPEN, false, FILE_SHARE_READ)); Info(file.value, false); });
    return file;
  }
  Handle Data(DWORD access = FILE_ALL_ACCESS) const {
    Handle data(gesher::usb_storage::Open(private_parent.get(), L"data", access,
        FILE_OPEN, true, FILE_SHARE_READ | FILE_SHARE_WRITE));
    Info(data.value, true); data_security.Verify(data.value); return data;
  }
  bool Detect() {
    if (spec.desktop_profile.empty()) { Need(!recorded, ERROR_INVALID_NAME); return false; }
    const auto profile = Full(spec.desktop_profile);
    const auto slash = profile.find_last_of(L'\\');
    bool marker = false;
    try { Desktop([&] {
      Chain parent(profile.substr(0, slash), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES);
      if (_wcsicmp(profile.substr(slash + 1).c_str(), L"Data") == 0) {
        try { Handle file(gesher::usb_storage::Open(parent.get(), L"portable.marker", GENERIC_READ,
            FILE_OPEN, false, FILE_SHARE_READ)); Info(file.value, false); marker = true; }
        catch (const Failure& failure) { if (!PortableMissing(failure)) throw; }
      }
      if (marker) {
        Chain writable(profile.substr(0, slash), FILE_LIST_DIRECTORY | FILE_ADD_SUBDIRECTORY | FILE_READ_ATTRIBUTES);
        Handle directory(gesher::usb_storage::Open(writable.get(), profile.substr(slash + 1),
            FILE_ALL_ACCESS, FILE_OPEN_IF, true, FILE_SHARE_READ | FILE_SHARE_WRITE)); Info(directory.value, true);
      }
      try { desktop = std::make_unique<Chain>(profile, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES); }
      catch (const Failure& failure) { if (!PortableMissing(failure) || recorded || marker) throw; }
    }); } catch (const Failure& failure) { if (recorded || !PortableMissing(failure)) throw; return false; }
    if (!desktop) return false;
    if (!recorded && !marker) {
      try { auto snapshot = Snapshot(); marker = true; }
      catch (const Failure& failure) { if (!PortableMissing(failure)) throw; }
    }
    if (!recorded && !marker) return false;
    Desktop([&] {
      auto writable = std::make_unique<Chain>(profile, FILE_LIST_DIRECTORY | FILE_ADD_FILE | FILE_READ_ATTRIBUTES);
      Need(Same(Id(writable->get()), Id(desktop->get())), ERROR_NOT_SAME_OBJECT); desktop = std::move(writable);
    });
    if (!recorded) Save(); // Durable mode precedes every prompt, import and admission.
    return true;
  }
  void Derive(HANDLE snapshot, PortableUnlockPrompt* prompt) {
    const bool setup = snapshot == INVALID_HANDLE_VALUE;
    *prompt = setup ? PortableUnlockPrompt::kSetup : PortableUnlockPrompt::kUnlock;
    Need(spec.unlock && !spec.unlock->value.empty(), setup ? ERROR_PASSWORD_RESTRICTION : ERROR_INVALID_PASSWORD);
    const auto& text = spec.unlock->value;
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
        reinterpret_cast<const wchar_t*>(text.data()), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    Need(size > 0 && size <= 4096, ERROR_INVALID_PASSWORD);
    struct Password { std::vector<std::byte> bytes; ~Password() { if (!bytes.empty()) SecureZeroMemory(bytes.data(), bytes.size()); } } password;
    password.bytes.resize(static_cast<size_t>(size));
    Win(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, reinterpret_cast<const wchar_t*>(text.data()),
        static_cast<int>(text.size()), reinterpret_cast<char*>(password.bytes.data()), size, nullptr, nullptr) == size);
    spec.unlock->Clear();
    const DWORD status = setup ? CreatePortableDataKey(password.bytes, &key) : DerivePortableDataKey(snapshot, password.bytes, &key);
    Need(status == ERROR_SUCCESS, status);
  }
  void RemovePendingOutput() {
    if (journal.output_leaf.empty()) return;
    Need(journal.output_leaf.starts_with(L"portable-data-") && journal.output_leaf.ends_with(L".pending"), ERROR_INVALID_NAME);
    Desktop([&] {
      try {
        Handle file(gesher::usb_storage::Open(desktop->get(), journal.output_leaf,
            DELETE | FILE_READ_ATTRIBUTES, FILE_OPEN, false, FILE_SHARE_READ)); Info(file.value, false);
        Need(Same(Id(file.value), journal.output), ERROR_NOT_SAME_OBJECT);
        FILE_DISPOSITION_INFO disposition{TRUE}; Win(SetFileInformationByHandle(file.value, FileDispositionInfo, &disposition, sizeof(disposition)));
      } catch (const Failure& failure) { if (!PortableMissing(failure)) throw; }
    });
    journal.output_leaf.clear(); journal.output = {}; journal.candidate = {};
  }
  void Commit();
  void Import(HANDLE snapshot, const std::array<BYTE, 32>& hash);
  void RecoverImport();
  void Unlock(PortableUnlockPrompt* prompt);
};

void PortableProfile::State::Commit() {
  Need(active && key && desktop, ERROR_INVALID_STATE);
  auto data = Data(FILE_READ_ATTRIBUTES | READ_CONTROL);
  Need(Same(Id(data.value), journal.data), ERROR_NOT_SAME_OBJECT);
  Handle original;
  try { original = Snapshot(); Need(HashFile(original.value) == journal.committed, ERROR_REVISION_MISMATCH); }
  catch (const Failure& failure) { if (!PortableMissing(failure) || !PortableZero(journal.committed)) throw; }
  RemovePendingOutput();
  journal.output_leaf = L"portable-data-" + PortableNonce() + L".pending";
  Handle output;
  Desktop([&] { output = Handle(gesher::usb_storage::Open(desktop->get(), journal.output_leaf,
      FILE_ALL_ACCESS, FILE_CREATE, false, 0)); Info(output.value, false); });
  journal.output = Id(output.value); journal.phase = kPortableSaving; journal.candidate = {}; Save();
  const DWORD status = WritePortablePrivateData(spec.private_data, spec.private_token, spec.system_server_sid,
      output.value, *key);
  Need(status == ERROR_SUCCESS, status);
  journal.candidate = HashFile(output.value); Save();
  // The pinned input refused concurrent writers throughout export. Replacement
  // changes only a directory entry in the retained, desktop-authorized parent.
  // Publication itself also runs with that desktop token, never SYS's rights.
  original.close();
  Desktop([&] { Rename(output.value, desktop->get(), kPortableSnapshot, true); });
  journal.committed = journal.candidate; journal.candidate = {}; journal.output = {}; journal.output_leaf.clear();
  journal.phase = kPortableClean; Save();
}

void PortableProfile::State::RecoverImport() {
  if (journal.phase == kPortableImporting) {
    try {
      Handle stage(gesher::usb_storage::Open(private_parent.get(), journal.stage_leaf,
          FILE_ALL_ACCESS, FILE_OPEN, true, FILE_SHARE_READ | FILE_SHARE_WRITE));
      data_security.Verify(stage.value);
      if (Same(journal.stage, FILE_ID_INFO{})) {
        Need(Children(stage.value).empty() && Streams(stage.value).empty(), ERROR_INVALID_STATE);
        journal.stage = Id(stage.value); Save();
      } else Need(Same(Id(stage.value), journal.stage), ERROR_NOT_SAME_OBJECT);
      stage.close(); ErasePortableTree(private_parent.get(), journal.stage_leaf, journal.stage, data_security);
    } catch (const Failure& failure) { if (!PortableMissing(failure)) throw; }
    journal.phase = journal.prior; journal.stage = {}; journal.stage_leaf.clear(); journal.candidate = {};
    journal.previous = {}; journal.previous_leaf.clear(); Save();
  }
  if (journal.phase != kPortableVerified && journal.phase != kPortableOldMoved) return;
  if (journal.phase == kPortableVerified) {
    Handle data;
    try { data = Data(); }
    catch (const Failure& failure) { if (!PortableMissing(failure)) throw; }
    if (data.value != INVALID_HANDLE_VALUE && !Same(Id(data.value), journal.stage)) {
      Need(Same(Id(data.value), journal.data), ERROR_NOT_SAME_OBJECT);
      Rename(data.value, private_parent.get(), journal.previous_leaf);
    } else if (!Same(journal.data, FILE_ID_INFO{})) {
      Handle previous(gesher::usb_storage::Open(private_parent.get(), journal.previous_leaf, FILE_READ_ATTRIBUTES | READ_CONTROL,
          FILE_OPEN, true, FILE_SHARE_READ | FILE_SHARE_WRITE));
      data_security.Verify(previous.value); Need(Same(Id(previous.value), journal.previous), ERROR_NOT_SAME_OBJECT);
    }
    journal.phase = kPortableOldMoved; Save();
  }
  Handle data;
  try { data = Data(); }
  catch (const Failure& failure) { if (!PortableMissing(failure)) throw; }
  if (data.value != INVALID_HANDLE_VALUE) Need(Same(Id(data.value), journal.stage), ERROR_NOT_SAME_OBJECT);
  else {
    Handle stage(gesher::usb_storage::Open(private_parent.get(), journal.stage_leaf,
        FILE_ALL_ACCESS, FILE_OPEN, true, FILE_SHARE_READ | FILE_SHARE_WRITE));
    data_security.Verify(stage.value); Need(Same(Id(stage.value), journal.stage), ERROR_NOT_SAME_OBJECT);
    Rename(stage.value, private_parent.get(), L"data");
  }
  journal.data = journal.stage; journal.stage = {}; journal.stage_leaf.clear();
  journal.committed = journal.candidate; journal.candidate = {}; journal.phase = kPortableOpen; Save();
}

void PortableProfile::State::Import(HANDLE snapshot, const std::array<BYTE, 32>& hash) {
  Need(journal.phase == kPortableInitial || journal.phase == kPortableClean, ERROR_INVALID_STATE);
  if (!journal.previous_leaf.empty()) {
    ErasePortableTree(private_parent.get(), journal.previous_leaf, journal.previous, data_security);
    journal.previous_leaf.clear(); journal.previous = {}; Save();
  }
  journal.prior = journal.phase; journal.phase = kPortableImporting;
  journal.stage_leaf = L"data.portable-import-" + PortableNonce();
  journal.previous_leaf = L"data.portable-previous-" + PortableNonce();
  journal.stage = {}; journal.previous = journal.data; journal.candidate = hash; Save();
  {
    Handle stage(gesher::usb_storage::Open(private_parent.get(), journal.stage_leaf, FILE_ALL_ACCESS,
        FILE_CREATE, true, FILE_SHARE_READ | FILE_SHARE_WRITE, data_security.sd.value));
    data_security.Verify(stage.value); journal.stage = Id(stage.value); Save();
    DecodePortableTree(snapshot, *key, spec.private_token, data_security, stage.value);
  }
  journal.phase = kPortableVerified; Save(); RecoverImport();
}

void PortableProfile::State::Unlock(PortableUnlockPrompt* prompt) {
  RecoverImport();
  Handle snapshot;
  try { snapshot = Snapshot(); }
  catch (const Failure& failure) { if (!PortableMissing(failure)) throw; }
  if (snapshot.value == INVALID_HANDLE_VALUE) {
    Need(PortableZero(journal.committed) && (journal.phase == kPortableInitial || journal.phase == kPortableSaving), ERROR_FILE_NOT_FOUND);
    RemovePendingOutput(); journal.phase = kPortableInitial; Save();
    Derive(INVALID_HANDLE_VALUE, prompt);
    const DWORD migrated = spec.initial_migration(); Need(migrated == ERROR_SUCCESS, migrated);
    auto data = Data(FILE_READ_ATTRIBUTES | READ_CONTROL); journal.data = Id(data.value); Save();
    active = true; Commit(); journal.phase = kPortableOpen; Save(); *prompt = PortableUnlockPrompt::kNone; return;
  }
  const auto hash = HashFile(snapshot.value);
  Derive(snapshot.value, prompt);
  bool cached = hash == journal.committed;
  if (journal.phase == kPortableSaving && !PortableZero(journal.candidate) && hash == journal.candidate) {
    journal.committed = hash; cached = true;
  }
  if (cached && !PortableZero(journal.committed)) {
    auto data = Data(FILE_READ_ATTRIBUTES | READ_CONTROL);
    Need(Same(Id(data.value), journal.data), ERROR_NOT_SAME_OBJECT);
    const DWORD status = DecryptPortableDataStream(snapshot.value, *key,
        [](std::span<const std::byte>) { return DWORD(ERROR_SUCCESS); });
    Need(status == ERROR_SUCCESS, status); // Password proof, even with a local DPAPI cache.
    RemovePendingOutput();
  } else {
    Need(journal.phase != kPortableOpen && journal.phase != kPortableSaving, ERROR_REVISION_MISMATCH);
    if (journal.phase == kPortableInitial) {
      try {
        auto data = Data(FILE_READ_ATTRIBUTES | READ_CONTROL | FILE_LIST_DIRECTORY);
        Need(Children(data.value).empty() && Streams(data.value).empty(), ERROR_ALREADY_EXISTS);
        journal.data = Id(data.value);
      } catch (const Failure& failure) { if (!PortableMissing(failure)) throw; }
    }
    Import(snapshot.value, hash);
  }
  if (!journal.previous_leaf.empty()) {
    if (!Same(journal.previous, FILE_ID_INFO{}))
      ErasePortableTree(private_parent.get(), journal.previous_leaf, journal.previous, data_security);
    journal.previous_leaf.clear(); journal.previous = {};
  }
  journal.phase = kPortableOpen; Save(); active = true; *prompt = PortableUnlockPrompt::kNone;
}

PortableProfile::PortableProfile() = default;
PortableProfile::~PortableProfile() = default;
DWORD PortableProfile::Open(const PortableProfileSpec& spec, std::unique_ptr<PortableProfile>* result, PortableUnlockPrompt* prompt) try {
  struct Erase { const PortableProfileSpec& spec; ~Erase() { if (spec.unlock) spec.unlock->Clear(); } } erase{spec};
  Need(result && !*result && prompt, ERROR_INVALID_PARAMETER); *prompt = PortableUnlockPrompt::kNone;
  auto profile = std::unique_ptr<PortableProfile>(new PortableProfile);
  profile->state_ = std::make_unique<State>(spec);
  if (!profile->state_->Detect()) return ERROR_SUCCESS;
  profile->state_->Unlock(prompt); *result = std::move(profile); return ERROR_SUCCESS;
} catch (const Failure& failure) {
    if (prompt && ((*prompt == PortableUnlockPrompt::kSetup && failure.code != ERROR_PASSWORD_RESTRICTION) ||
        (*prompt == PortableUnlockPrompt::kUnlock && failure.code != ERROR_INVALID_PASSWORD))) *prompt = PortableUnlockPrompt::kNone;
    return failure.code;
  } catch (const std::bad_alloc&) { if (prompt) *prompt = PortableUnlockPrompt::kNone; return ERROR_NOT_ENOUGH_MEMORY; }
DWORD PortableProfile::Commit() try { Need(state_ && state_->active, ERROR_INVALID_STATE); state_->Commit(); return ERROR_SUCCESS; }
catch (const Failure& failure) { return failure.code; }
catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
