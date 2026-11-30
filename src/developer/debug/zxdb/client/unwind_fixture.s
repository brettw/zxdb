# Copyright 2026 Brett Wilson. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

.text
.ifdef eh_frame_fixture
.cfi_sections .eh_frame
.else
.cfi_sections .debug_frame
.endif
.macro function
  .cfi_startproc
  pushq %rbp
  .cfi_adjust_cfa_offset 8
  popq %rbp
  .cfi_adjust_cfa_offset -8
  retq
  .cfi_endproc
.endm

.rept 99
  function
.endr
.globl last_function
last_function:
  function

# End the executable segment with eight zero-filled bytes.
.section .fini,"ax",@nobits
.space 8
