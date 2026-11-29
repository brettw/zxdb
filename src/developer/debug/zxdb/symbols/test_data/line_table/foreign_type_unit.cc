// Copyright 2026 Brett Wilson. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// The second build uses two-byte declaration lines for the struct and its three members.
// The four extra bytes move its int DIE to the offset of the first build's double DIE.
#line STRUCT_LINE
struct Shared {
  int x;
  double y;
  int z;
};

extern "C" int READ_X(Shared value) { return value.x; }
