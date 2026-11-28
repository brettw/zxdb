// Copyright 2026 Brett Wilson. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#![no_std]

#[repr(C)]
pub struct Point {
    pub x: u32,
    pub y: u32,
}

#[no_mangle]
pub static RUST_POINT: Point = Point { x: 3, y: 5 };

#[no_mangle]
pub extern "C" fn rust_y() -> u32 { RUST_POINT.y }
