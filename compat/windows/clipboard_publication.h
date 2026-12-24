/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace gesher::windows {

// An Android clip whose description carries ClipDescription.EXTRA_IS_SENSITIVE
// (a password, a one-time code) is published with Windows' documented exclusion
// formats: ExcludeClipboardContentFromMonitorProcessing, and
// CanIncludeInClipboardHistory and CanUploadToCloudClipboard as DWORD 0. It then
// stays out of clipboard history (Win+V) and cloud clipboard sync. A sensitive
// clip whose formats cannot be registered is not published.
enum class ClipSensitivity : bool { kNormal = false, kSensitive = true };

// The completion sequence belongs only to this accepted immutable publication.
// It requires the original OLE object, all preferred native buffers and a stable
// actual sequence. Zero means that ownership or completion could not be proved.
// Every later sequence change is external to that receipt, even for equal text.
bool PublishClipboard(const std::u16string& text, bool has_text,
                      const std::u16string& html, const uint8_t* image, size_t image_size,
                      ClipSensitivity sensitivity, uint32_t* written_sequence = nullptr);
bool ClearClipboardPublication(uint32_t* written_sequence = nullptr);

// Each live ClipboardService keeps one lease. Temporary direct writers hold an
// operation lease, so the shared STA cannot retire beneath another live user.
// Releasing the last lease flushes only a still-current, unchanged publication
// and retires its STA. Failure leaves no claimed completion or fabricated data.
bool RetainClipboardPublisher();
void ReleaseClipboardPublisher();

}  // namespace gesher::windows
