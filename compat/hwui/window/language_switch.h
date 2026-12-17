// The legacy Windows input-language shortcut in a protected desktop window.
// Observes only this window's key messages, before IMM/TSF can consume them.
#pragma once

#include "input_modifiers.h"

#include <cstddef>
#include <cstdint>

namespace gesher {

class LanguageSwitchChord {
 public:
  void Reset() { held_ = 0; armed_ = false; initial_ = 0; }

  // The keyboard state is the state for this message (not asynchronous key
  // state). Only a fresh, otherwise unmodified Left Alt + Shift chord qualifies.
  // Return the original layout once, when both keys have been released.
  uintptr_t Key(int vk, int scan, bool down, bool repeat, int physical,
                bool other_key_down, uintptr_t layout) {
    const int bit = ModifierForVirtualKey(vk, scan);
    constexpr int allowed = kModifierAltLeft | kModifierShiftLeft | kModifierShiftRight;
    if (other_key_down || !(bit & allowed) || (physical & ~allowed) ||
        (held_ && initial_ != layout)) {
      Reset();
      return 0;
    }
    if (down) {
      if (repeat) {
        if (physical != held_ || !(held_ & bit)) Reset();
        return 0;
      }
      if (physical != (held_ | bit) || (held_ & bit)) {
        Reset();
        return 0;
      }
      if (!held_) initial_ = layout;
      held_ |= bit;
      if ((held_ & (kModifierShiftLeft | kModifierShiftRight)) ==
          (kModifierShiftLeft | kModifierShiftRight)) {
        Reset();
        return 0;
      }
      armed_ = held_ == (kModifierAltLeft | kModifierShiftLeft) ||
               held_ == (kModifierAltLeft | kModifierShiftRight);
      return 0;
    }
    if (!(held_ & bit) || physical != (held_ & ~bit)) {
      Reset();
      return 0;
    }
    held_ &= ~bit;
    if (held_) return 0;
    const uintptr_t result = armed_ ? initial_ : 0;
    Reset();
    return result;
  }

 private:
  int held_ = 0;
  bool armed_ = false;
  uintptr_t initial_ = 0;
};

// The fallback is deliberately limited to unambiguous language changes.
// With several layouts for one language, Windows may remember the user's last
// layout for that language; do not guess it. No fixed language IDs or KLIDs.
inline uintptr_t NextInputLanguage(const uintptr_t* layouts, size_t count, uintptr_t current) {
  if (!current || count < 2) return 0;
  size_t at = count;
  for (size_t i = 0; i < count; ++i) {
    if (!layouts[i]) return 0;
    if (layouts[i] == current) at = i;
    for (size_t j = 0; j < i; ++j)
      if ((layouts[i] & 0xffff) == (layouts[j] & 0xffff)) return 0;
  }
  return at == count ? 0 : layouts[(at + 1) % count];
}

}  // namespace gesher
