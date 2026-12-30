// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// desktop_filesystem_wire.h's kChoose: Gesher's choice dialog
// (compat/windows/choice_dialog.h) shown by the desktop-user helper, for the
// installed device's system server, which cannot show a window to the user
// (IntentChooser.HOST through DesktopFiles.choose).
//
// Arguments, all four required: the requester's package, the title (the
// question), the rows, and the owner app's Windows process id in decimal (0:
// no owner window). The rows are one string: each row is '1' (selectable) or
// '0', its length in UTF-16 units in decimal without leading zeros, ':' and
// its text. Flags are 0. The answer is two decimal strings: the chosen row,
// -1 (cancelled) or -3 (no dialog opened), and the Windows error of a dialog
// that failed to open (0 otherwise).
//
// The helper checks every argument before any window opens; the bounds are
// the dialog's own (choice_dialog.h) and within desktop_filesystem_wire.h's.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
namespace gesher::binder::desktop_choice_wire {
constexpr size_t kArguments = 4, kMaxRows = 256, kMaxLabelUnits = 2048,
                 kMaxRequesterUnits = 1024, kMaxTitleUnits = 2048,
                 kMaxPidDigits = 10;
constexpr int kCancelled = -1, kUnavailable = -3;
struct Row {
  std::wstring label;
  bool selectable = false;
};
// 1..maximum units, none of them NUL.
inline bool ValidText(std::wstring_view text, size_t maximum) {
  return !text.empty() && text.size() <= maximum &&
         text.find(L'\0') == text.npos;
}
// Decimal digits only (no sign, space or leading zero but "0"), at most a DWORD.
inline bool ParsePid(std::wstring_view text, uint32_t *pid) {
  if (!pid || text.empty() || text.size() > kMaxPidDigits ||
      (text.size() > 1 && text[0] == L'0'))
    return false;
  uint64_t value = 0;
  for (wchar_t c : text) {
    if (c < L'0' || c > L'9')
      return false;
    value = value * 10 + static_cast<uint64_t>(c - L'0');
  }
  if (value > UINT32_MAX)
    return false;
  *pid = static_cast<uint32_t>(value);
  return true;
}
// 1..kMaxRows rows, each a valid text of at most kMaxLabelUnits; the whole
// string is consumed.
inline bool ParseRows(std::wstring_view encoded, std::vector<Row> *rows) {
  if (!rows)
    return false;
  rows->clear();
  size_t at = 0;
  while (at < encoded.size()) {
    if (rows->size() == kMaxRows)
      return false;
    const wchar_t flag = encoded[at++];
    if (flag != L'0' && flag != L'1')
      return false;
    size_t length = 0, digits = 0;
    while (at < encoded.size() && encoded[at] >= L'0' && encoded[at] <= L'9') {
      if (digits == 0 && encoded[at] == L'0')
        return false; // no leading zeros, and no empty row
      if (++digits > 4)
        return false;
      length = length * 10 + static_cast<size_t>(encoded[at++] - L'0');
    }
    if (!digits || at >= encoded.size() || encoded[at++] != L':' ||
        length > kMaxLabelUnits || length > encoded.size() - at)
      return false;
    Row row;
    row.label.assign(encoded.substr(at, length));
    row.selectable = flag == L'1';
    if (!ValidText(row.label, kMaxLabelUnits))
      return false;
    at += length;
    rows->push_back(std::move(row));
  }
  return !rows->empty();
}
// The rows as ParseRows reads them (the helper's own tests encode with it).
inline std::wstring EncodeRows(const std::vector<Row> &rows) {
  std::wstring encoded;
  for (const auto &row : rows) {
    encoded += row.selectable ? L'1' : L'0';
    encoded += std::to_wstring(row.label.size());
    encoded += L':';
    encoded += row.label;
  }
  return encoded;
}
} // namespace gesher::binder::desktop_choice_wire
