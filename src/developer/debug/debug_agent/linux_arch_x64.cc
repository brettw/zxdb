// Copyright 2023 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/debug_agent/arch.h"

namespace debug_agent::arch {

// x86-64 has four debug address registers. Execution breakpoints and watchpoints share them.
uint32_t GetHardwareBreakpointCount() { return 4; }

uint32_t GetHardwareWatchpointCount() { return 4; }

}  // namespace debug_agent::arch
