// Copyright 2021 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/client/minidump_memory.h"

#include <memory>

#include "src/developer/debug/zxdb/client/elf_memory_region.h"
#include "src/developer/debug/zxdb/client/file_memory_region.h"
#include "src/developer/debug/zxdb/common/checked_math.h"
#include "src/developer/debug/zxdb/symbols/system_symbols.h"
#include "src/lib/fxl/strings/string_printf.h"
#include "src/lib/unwinder/module.h"

namespace zxdb {

namespace {

// Helper to make crashpad::MemorySnapshot::Read easier to use.
bool ReadMinidumpMemorySnapshot(const crashpad::MemorySnapshot& memory,
                                std::function<bool(void*, size_t)> callback) {
  class Delegate : public crashpad::MemorySnapshot::Delegate {
   public:
    explicit Delegate(std::function<bool(void*, size_t)> cb) : cb_(std::move(cb)) {}
    bool MemorySnapshotDelegateRead(void* data, size_t size) override { return cb_(data, size); }
    std::function<bool(void*, size_t)> cb_;
  };
  Delegate delegate(std::move(callback));
  return memory.Read(&delegate);
}

}  // namespace

MinidumpMemory::MinidumpMemory(const crashpad::ProcessSnapshotMinidump& minidump,
                               BuildIDIndex& build_id_index) {
  for (const auto& thread : minidump.Threads()) {
    auto stack = thread->Stack();

    if (!stack) {
      continue;
    }

    regions_.emplace_back(stack->Address(), stack->Address() + stack->Size(),
                          std::make_shared<SnapshotMemoryRegion>(stack));
  }

  bool linux_image_base = minidump.System() && minidump.System()->GetOperatingSystem() ==
                                                   crashpad::SystemSnapshot::kOperatingSystemLinux;
  for (const auto& minidump_mod : minidump.Modules()) {
    auto& mod = modules_.emplace_back();
    mod.name = minidump_mod->Name();
    mod.build_id = MinidumpGetBuildId(*minidump_mod);
    auto image_base = minidump_mod->Address();
    auto entry = build_id_index.EntryForBuildID(mod.build_id);
    if (linux_image_base && (entry.binary.empty() || entry.debug_info.empty())) {
      auto local = FindLocalModuleSymbols(mod.name, mod.build_id);
      if (entry.binary.empty())
        entry.binary = std::move(local.binary);
      if (entry.debug_info.empty())
        entry.debug_info = std::move(local.debug_info);
    }
    uint64_t base = image_base;
    Entry unwind;
    if (!entry.binary.empty()) {
      auto binary = std::make_shared<ElfMemoryRegion>(image_base, entry.binary, linux_image_base);
      base = binary->load_address();
      if (binary->fd())
        unwind.binary = binary;
      for (const auto& segment : binary->segment_headers()) {
        // Only PT_LOAD segments are actually mapped. The rest are informational.
        if (segment.p_type != PT_LOAD) {
          continue;
        }
        if (segment.p_flags & PF_W) {
          // Writable segment. Data in the ELF file might not match what was present at the time of
          // the crash.
          continue;
        }
        auto start = CheckedAdd(base, segment.p_vaddr);
        if (!start || !segment.p_memsz || segment.p_filesz > segment.p_memsz)
          continue;
        if (auto end = CheckedAdd(*start, segment.p_memsz)) {
          regions_.emplace_back(*start, *end,
                                std::make_shared<FileMemoryRegion>(binary->fd(), *start, segment));
        }
      }
    }
    if (!entry.debug_info.empty()) {
      unwind.debug_info =
          entry.debug_info == entry.binary
              ? unwind.binary
              : std::make_shared<ElfMemoryRegion>(image_base, entry.debug_info, linux_image_base);
      if (!unwind.binary && unwind.debug_info)
        base = unwind.debug_info->load_address();
    }
    mod.base = base;
    debug_modules_.emplace(base, std::move(unwind));
  }
  std::sort(regions_.begin(), regions_.end());
}

std::vector<debug_ipc::MemoryBlock> MinidumpMemory::ReadMemoryBlocks(uint64_t address,
                                                                     uint64_t size) {
  uint64_t end = address + size;
  std::vector<debug_ipc::MemoryBlock> res;
  if (address == end) {
    return res;
  }
  for (auto& [region_start, region_end, region_memory] : regions_) {
    // Space before the first region and between any two regions.
    if (address < region_start) {
      auto& block = res.emplace_back();
      block.address = address;
      block.size = std::min(end, region_start) - address;
      block.valid = false;
      if (end <= region_start) {
        address = end;
        break;
      }
      address = region_start;
    }
    // Now we have address >= region_start.
    if (address < region_end) {
      auto& block = res.emplace_back();
      block.address = address;
      block.size = std::min(end, region_end) - address;
      block.data.resize(block.size);
      block.valid = region_memory->ReadBytes(address, block.size, block.data.data()).ok();
      if (!block.valid) {
        block.data.clear();
      }
      if (end <= region_end) {
        address = end;
        break;
      }
      address = region_end;
    }
  }
  // Space after the last region.
  if (address < end) {
    auto& block = res.emplace_back();
    block.address = address;
    block.size = end - address;
    block.valid = false;
  }
  return res;
}

unwinder::Memory* MinidumpMemory::GetMemoryRegion(uint64_t address) {
  for (auto& [start, end, memory] : regions_) {
    if (address >= start && address < end) {
      return memory.get();
    }
  }
  return nullptr;
}

std::vector<unwinder::Module> MinidumpMemory::GetUnwinderModules() {
  std::vector<unwinder::Module> res;
  res.reserve(debug_modules_.size());
  for (auto& [addr, entry] : debug_modules_) {
    res.emplace_back(addr, entry.binary.get(), entry.debug_info.get(),
                     unwinder::Module::AddressMode::kFile);
  }
  return res;
}

unwinder::Error MinidumpMemory::SnapshotMemoryRegion::ReadBytes(uint64_t addr, uint64_t size,
                                                                void* dst) {
  if (addr < snapshot_->Address() || addr + size > snapshot_->Address() + snapshot_->Size()) {
    return unwinder::Error("out of boundary");
  }
  uint64_t offset = addr - snapshot_->Address();
  bool ok = ReadMinidumpMemorySnapshot(*snapshot_, [&](void* data, uint64_t actual_size) {
    if (offset + size > actual_size) {
      return false;
    }
    memcpy(dst, reinterpret_cast<uint8_t*>(data) + offset, size);
    return true;
  });
  if (ok) {
    return unwinder::Success();
  }
  return unwinder::Error("error reading from the memory snapshot");
}

std::string MinidumpGetBuildId(const crashpad::ModuleSnapshot& mod) {
  auto build_id = mod.BuildID();

  if (build_id.empty()) {
    return "";
  }

  // 2 hex characters per 1 byte, so the string size is twice the data size.
  std::string ret;
  ret.reserve(2 * build_id.size());
  for (const auto& byte : build_id) {
    ret.append(fxl::StringPrintf("%02hhx", byte));
  }

  return ret;
}

}  // namespace zxdb
