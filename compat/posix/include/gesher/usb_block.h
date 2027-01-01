// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <windows.h>

namespace gesher::usb_block {

// Called by the trusted guest launcher after admission, before its shell or
// application code runs. Duplicates all handles without making them inheritable.
// There is no environment or command-line route to this function.
int AttachBroker(HANDLE pipe, HANDLE mutex, HANDLE shutdown);

// Whether this process holds the authority's media grant now: a grant was
// attached at admission and neither its revocation event nor a broken stream
// has ended it. The authority revokes an expired, withdrawn or lost-media grant
// within its monitor interval, so each call reflects the live state; callers
// must not cache the answer.
bool Attached();

}  // namespace gesher::usb_block
