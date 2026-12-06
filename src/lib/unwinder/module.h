// Copyright 2023 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_LIB_UNWINDER_MODULE_H_
#define SRC_LIB_UNWINDER_MODULE_H_

#include <cstdint>
#include <cstring>

#include "src/lib/unwinder/memory.h"

namespace unwinder {

// An ELF module.
struct Module {
  // AddressMode determines the layout of ELF structures.
  enum class AddressMode {
    kProcess,  // Mapped in a running process. Data will be read from a vaddr.
    kFile,     // Packed as a file. Data will be read from an offset.
  };

  enum class AddressSize {
    k32Bit,
    k64Bit,
    kUnknown,
  };

  // The load bias added to linked virtual addresses.
  uint64_t load_address;
  // Address of the ELF header in binary_memory.
  uint64_t elf_header_address;

  // Binary data accessor from either a live process or a local ELF file. Cannot be null.
  Memory* binary_memory;
  // Debug info data accessor for an ELF file containing DWARF debugging info. Optionally null.
  Memory* debug_info_memory;

  // Address mode.
  AddressMode mode;

  AddressSize size;

  Module(uint64_t addr, Memory* binary, AddressMode mod) : Module(addr, binary, nullptr, mod) {}

  Module(uint64_t addr, Memory* binary, Memory* debug_info, AddressMode mod)
      : Module(addr, binary, debug_info, mod, addr) {}

  Module(uint64_t load_bias, uint64_t header_address, Memory* process_memory)
      : Module(load_bias, process_memory, nullptr, AddressMode::kProcess, header_address) {}

 private:
  Module(uint64_t addr, Memory* binary, Memory* debug_info, AddressMode mod, uint64_t header)
      : load_address(addr),
        elf_header_address(header),
        binary_memory(binary),
        debug_info_memory(debug_info),
        mode(mod),
        size(ProbeElfModuleClass()) {}

  // The ELF Identifier Class field tells us if this binary is 32 or 64 bit.
  AddressSize ProbeElfModuleClass() const;
};

}  // namespace unwinder

#endif  // SRC_LIB_UNWINDER_MODULE_H_
