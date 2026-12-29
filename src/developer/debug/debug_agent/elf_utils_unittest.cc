// Copyright 2022 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/debug_agent/elf_utils.h"

#include <link.h>
#include <string.h>

#include <gtest/gtest.h>

#include "src/developer/debug/debug_agent/mock_debug_agent_harness.h"
#include "src/developer/debug/debug_agent/mock_process.h"
#include "src/developer/debug/debug_agent/module_list.h"

#if defined(__Fuchsia__)
#include "src/developer/debug/debug_agent/zircon_process_handle.h"
#endif

#include "src/developer/debug/ipc/records.h"

namespace debug_agent {

namespace {

#if defined(__Fuchsia__)

void ValidateModules(const std::vector<debug_ipc::Module>& modules) {
  // It should contain at least libc, libfdio, vdso and the main executable.
  EXPECT_GT(modules.size(), 4u);

  bool has_libc = false;
  for (const auto& module : modules) {
    if (module.name == "libc.so") {
      has_libc = true;
      EXPECT_FALSE(module.build_id.empty());
    }
  }
  EXPECT_TRUE(has_libc);
}

TEST(ElfUtils, GetElfModulesForProcess) {
  zx::process handle;
  zx::process::self()->duplicate(ZX_RIGHT_SAME_RIGHTS, &handle);
  ZirconProcessHandle self(std::move(handle));

  uintptr_t dl_debug_addr;
  ASSERT_EQ(ZX_OK, zx::process::self()->get_property(ZX_PROP_PROCESS_DEBUG_ADDR, &dl_debug_addr,
                                                     sizeof(dl_debug_addr)));

  auto modules = GetElfModulesForProcess(self, dl_debug_addr, self.GetAddressSpace(0));
  ASSERT_TRUE(modules.ok()) << modules.err().message();
  ValidateModules(modules.value().modules);
}

TEST(ElfUtils, GetElfModulesForProcessNoDebugAddr) {
  zx::process handle;
  zx::process::self()->duplicate(ZX_RIGHT_SAME_RIGHTS, &handle);
  ZirconProcessHandle self(std::move(handle));

  auto modules = GetElfModulesForProcess(self, 0, self.GetAddressSpace(0));
  ASSERT_TRUE(modules.ok()) << modules.err().message();
  ValidateModules(modules.value().modules);
}

#endif

TEST(ModuleList, FailedRefreshPreservesLastModules) {
  class ModuleProcessHandle : public MockProcessHandle {
   public:
    ModuleProcessHandle() : MockProcessHandle(0x40000000) {}
    debug::Result<ProcessModules, debug::Status> GetModules() const override { return result; }
    debug::Result<ProcessModules, debug::Status> result =
        ProcessModules{.modules = {{.name = "main", .base = 0x1000}}};
  };
  MockDebugAgentHarness harness;
  auto handle = std::make_unique<ModuleProcessHandle>();
  auto* target = handle.get();
  MockProcess process(harness.debug_agent(), DebuggedProcessCreateInfo(std::move(handle)));
  target->result = debug::Status("Failed to stop thread");
  EXPECT_TRUE(process.HandleLoaderBreakpoint(MockProcessHandle::kLoaderBreakpointAddress));
  EXPECT_TRUE(harness.stream_backend()->modules().empty());
  debug_ipc::ModulesReply reply;
  process.OnModules(&reply);
  ASSERT_EQ(1u, reply.modules.size());
  EXPECT_EQ("main", reply.modules[0].name);
  target->result = ProcessModules{};
  EXPECT_TRUE(process.HandleLoaderBreakpoint(MockProcessHandle::kLoaderBreakpointAddress));
  auto notifications = harness.stream_backend()->modules();
  ASSERT_EQ(1u, notifications.size());
  EXPECT_TRUE(notifications.front().modules.empty());
  process.OnModules(&reply);
  EXPECT_TRUE(reply.modules.empty());
}

TEST(ModuleList, UnreadableElfHeadersPreserveSnapshot) {
  class MappedProcess : public MockProcessHandle {
   public:
    MappedProcess() : MockProcessHandle(0x40000000) {}
    debug::Result<ProcessModules, debug::Status> GetModules() const override {
      return GetElfModulesForProcess(*this, loader, maps);
    }
    uint64_t loader = 0x8000;  // Unreadable. Enumeration falls back to the mappings.
    std::vector<debug_ipc::AddressRegion> maps{
        {.name = "main", .base = 0x1000, .size = 0x1000, .read = true},
        {.name = "library", .base = 0x2000, .size = 0x1000, .read = true}};
  } process;

  Elf64_Ehdr header{};
  memcpy(header.e_ident, ELFMAG, SELFMAG);
  header.e_ident[EI_CLASS] = ELFCLASS64;
  header.e_ident[EI_DATA] = ELFDATA2LSB;
  header.e_ident[EI_VERSION] = header.e_version = EV_CURRENT;
  header.e_type = ET_DYN;
  header.e_phoff = sizeof(header);
  header.e_phentsize = sizeof(Elf64_Phdr);
  header.e_phnum = 1;
  Elf64_Phdr segment{.p_type = PT_LOAD, .p_memsz = 0x1000};
  std::vector<uint8_t> image(sizeof(header) + sizeof(segment));
  memcpy(image.data(), &header, sizeof(header));
  memcpy(image.data() + sizeof(header), &segment, sizeof(segment));
  for (const auto& mapping : process.maps)
    process.mock_memory().AddMemory(mapping.base, image);

  ModuleList list;
  ASSERT_TRUE(list.Update(process));
  ASSERT_EQ(2u, list.modules().size());
  // A short program-header read for just one module also invalidates the refresh.
  process.mock_memory().AddMemory(0x2000, {image.begin(), image.end() - 1});
  EXPECT_FALSE(list.Update(process));
  ASSERT_EQ(2u, list.modules().size());
  for (const auto& mapping : process.maps)
    process.mock_memory().AddMemory(mapping.base, {});
  EXPECT_FALSE(list.Update(process));
  ASSERT_EQ(2u, list.modules().size());

  // A complete mapping scan can detect a real unload on retry.
  process.mock_memory().AddMemory(0x1000, image);
  process.mock_memory().AddMemory(0x2000, std::vector<uint8_t>(EI_NIDENT));
  ASSERT_TRUE(list.Update(process));
  ASSERT_EQ(1u, list.modules().size());
  EXPECT_EQ("main", list.modules()[0].name);
  process.loader = 0;
  process.mock_memory().AddMemory(0x1000, std::vector<uint8_t>(EI_NIDENT));
  EXPECT_TRUE(list.Update(process));
  EXPECT_TRUE(list.modules().empty());
}

TEST(ElfUtils, IncompleteLoaderNamesDoNotPublishPartialList) {
  MockProcessHandle process(1234);
  r_debug header{};
  header.r_map = reinterpret_cast<link_map*>(0x2000);
  auto bytes = reinterpret_cast<const uint8_t*>(&header);
  process.mock_memory().AddMemory(0x1000, {bytes, bytes + sizeof(header)});
  link_map entry{};
  entry.l_name = reinterpret_cast<char*>(0x4000);
  entry.l_next = reinterpret_cast<link_map*>(0x3000);
  auto entry_bytes = reinterpret_cast<const uint8_t*>(&entry);
  process.mock_memory().AddMemory(0x2000, {entry_bytes, entry_bytes + sizeof(entry)});
  process.mock_memory().AddMemory(0x4000, {'a', 0});
  entry.l_next = nullptr;
  entry.l_name = reinterpret_cast<char*>(0x5000);
  process.mock_memory().AddMemory(0x3000, {entry_bytes, entry_bytes + sizeof(entry)});
  EXPECT_TRUE(GetElfModulesForProcess(process, 0x1000, {}).has_error());

  process.mock_memory().AddMemory(0x5000, {'b', 0});
  // A complete loader list is sufficient even if a supplemental mapping probe fails.
  std::vector<debug_ipc::AddressRegion> maps{{.base = 0x6000, .size = 0x1000, .read = true}};
  auto modules = GetElfModulesForProcess(process, 0x1000, maps);
  ASSERT_TRUE(modules.ok()) << modules.err().message();
  ASSERT_EQ(2u, modules.value().modules.size());
  EXPECT_EQ("b", modules.value().modules[1].name);
}

TEST(ElfUtils, MergeMmapedModules) {
  const char kBinaryName[] = "/home/me/a.out";
  const char kLibCName[] = "/lib/libc.so.6";
  const char kLibFooName[] = "/home/me/libfoo.so";

  constexpr uint64_t kBase1 = 0x1000000;
  constexpr uint64_t kBase2 = 0x2000000;
  constexpr uint64_t kBase3 = 0x3000000;

  ProcessModules snapshot;
  auto& modules = snapshot.modules;
  modules.push_back(debug_ipc::Module{.name = kBinaryName, .base = kBase1, .build_id = "1234"});
  modules.push_back(debug_ipc::Module{.name = kLibCName, .base = kBase2, .build_id = "2345"});

  std::vector<debug_ipc::AddressRegion> maps;
  // A duplicate region for the existing map of a.out.
  maps.push_back(
      debug_ipc::AddressRegion{.name = kBinaryName, .base = kBase1, .size = 0x1000, .read = true});
  maps.push_back(debug_ipc::AddressRegion{
      .name = kBinaryName, .base = kBase1 + 0x1000, .size = 0x1000, .read = true});

  std::vector<Elf64_Phdr> a_segs{{.p_type = PT_LOAD, .p_vaddr = 0, .p_memsz = 0x1000},
                                 {.p_type = PT_LOAD, .p_vaddr = 0x1000, .p_memsz = 0x1000}};

  // Non-readable and writable sections shouldn't be probed for ELF headers.
  maps.push_back(debug_ipc::AddressRegion{.name = "/unreadable", .base = kBase2, .size = 0x1000});
  maps.push_back(debug_ipc::AddressRegion{
      .name = "/writable", .base = kBase2 + 0x1000, .size = 0x1000, .read = true, .write = true});

  // This region should be merged in.
  maps.push_back(
      debug_ipc::AddressRegion{.name = kLibFooName, .base = kBase3, .size = 0x1000, .read = true});
  maps.push_back(debug_ipc::AddressRegion{
      .name = kLibFooName, .base = kBase3 + 0x1000, .size = 0x1000, .read = true});

  std::vector<Elf64_Phdr> foo_segs{{.p_type = PT_LOAD, .p_vaddr = 0, .p_memsz = 0x1000},
                                   {.p_type = PT_LOAD, .p_vaddr = 0x1000, .p_memsz = 0x1000}};

  auto get_elf_info = [&](uint64_t base) -> std::optional<internal::ElfSegInfo> {
    switch (base) {
      case kBase1: {
        return internal::ElfSegInfo{
            .segment_headers = a_segs, .so_name = kBinaryName, .build_id = "1234"};
      }
      case kBase3: {
        return internal::ElfSegInfo{
            .segment_headers = foo_segs, .so_name = kLibFooName, .build_id = "abcd"};
      }
      default:
        ADD_FAILURE() << "Got address 0x" << std::hex << base;
        return {};
    }
  };

  internal::MergeMmapedModules(snapshot, maps, get_elf_info);

  ASSERT_EQ(3u, modules.size());
  EXPECT_EQ(modules[0].name, kBinaryName);
  EXPECT_EQ(modules[0].base, kBase1);
  EXPECT_EQ(modules[1].name, kLibCName);
  EXPECT_EQ(modules[1].base, kBase2);
  EXPECT_EQ(modules[2].name, kLibFooName);
  EXPECT_EQ(modules[2].base, kBase3);
}

TEST(ElfUtils, DifferentLoadBiases) {
  ProcessModules snapshot;
  auto& modules = snapshot.modules;
  std::vector<debug_ipc::AddressRegion> maps = {
      {.base = 0x3ff000, .size = 0x1000, .read = true, .write = true},
      {.base = 0x400000, .size = 0x2000, .read = true, .write = true},
      {.base = 0x800000, .size = 0x1000, .read = true},
      {.base = 0x801000, .size = 0x1000, .read = true},
  };
  std::vector<uint64_t> probes;
  internal::MergeMmapedModules(
      snapshot, maps,
      [&](uint64_t base) {
        probes.push_back(base);
        uint64_t vaddr = base == 0x400000 ? 0x400000 : 0;
        return std::optional<internal::ElfSegInfo>(
            {.segment_headers = {{.p_type = PT_LOAD, .p_vaddr = vaddr, .p_memsz = 0x2000}}});
      },
      0x400000 + sizeof(Elf64_Ehdr));
  EXPECT_EQ((std::vector<uint64_t>{0x400000, 0x800000}), probes);
  ASSERT_EQ(2u, modules.size());
  EXPECT_EQ(0u, modules[0].base);
  EXPECT_EQ(0x400000u, snapshot.elf_headers.at(0));
  EXPECT_EQ(0x800000u, modules[1].base);
}

// This is the same as above, but inserts a module between two segment headers from another module.
TEST(ElfUtils, MergeMmapedModulesWithHole) {
  const char kBinaryName[] = "/home/me/a.out";
  const char kLibCName[] = "/lib/libc.so.6";
  const char kLibFooName[] = "/home/me/libfoo.so";
  const char kLibFillsHoleName[] = "blob-1234";

  constexpr uint64_t kBase1 = 0x1000000;
  constexpr uint64_t kBase2 = 0x2000000;
  constexpr uint64_t kBase3 = 0x3000000;
  // Be very careful to not place the base address of the module that fills the hole precisely at
  // the previous base + size of the first segment.
  constexpr uint64_t kBase4 = 0x3004000;

  ProcessModules snapshot;
  auto& modules = snapshot.modules;
  modules.push_back(debug_ipc::Module{.name = kBinaryName, .base = kBase1, .build_id = "1234"});
  modules.push_back(debug_ipc::Module{.name = kLibCName, .base = kBase2, .build_id = "2345"});
  modules.push_back(debug_ipc::Module{.name = kLibFooName, .base = kBase3, .build_id = "3456"});

  std::vector<debug_ipc::AddressRegion> maps;
  // A duplicate region for the existing map of a.out.
  maps.push_back(
      debug_ipc::AddressRegion{.name = kBinaryName, .base = kBase1, .size = 0x1000, .read = true});
  maps.push_back(debug_ipc::AddressRegion{
      .name = kBinaryName, .base = kBase1 + 0x1000, .size = 0x1000, .read = true});

  std::vector<Elf64_Phdr> a_segs{{.p_type = PT_LOAD, .p_vaddr = 0, .p_memsz = 0x1000},
                                 {.p_type = PT_LOAD, .p_vaddr = 0x1000, .p_memsz = 0x1000}};

  // Non-readable and writable sections shouldn't be probed for ELF headers.
  maps.push_back(debug_ipc::AddressRegion{.name = "/unreadable", .base = kBase2, .size = 0x1000});
  maps.push_back(debug_ipc::AddressRegion{
      .name = "/writable", .base = kBase2 + 0x1000, .size = 0x1000, .read = true, .write = true});

  // This region should be merged in.
  maps.push_back(
      debug_ipc::AddressRegion{.name = kLibFooName, .base = kBase3, .size = 0x1000, .read = true});

  // There will only be one mapping that represents the entire module that fills the hole.
  // Importantly make sure that it is in fact mapped between the two segments of the module at
  // |kBase3|.
  maps.push_back(debug_ipc::AddressRegion{
      .name = kLibFillsHoleName, .base = kBase4, .size = 0x1000, .read = true});

  std::vector<Elf64_Phdr> hole_segs{{.p_type = PT_LOAD, .p_vaddr = 0, .p_memsz = 0x1000}};

  // This mapping represents the second header that has a large offset from the base address of this
  // module. In between this header and the one above will be the entirety of another module that we
  // must be sure to find.
  maps.push_back(debug_ipc::AddressRegion{
      .name = kLibFooName, .base = kBase3 + 0x10000, .size = 0x1000, .read = true});

  std::vector<Elf64_Phdr> foo_segs{{.p_type = PT_LOAD, .p_vaddr = 0, .p_memsz = 0x1000},
                                   {.p_type = PT_LOAD, .p_vaddr = 0x10000, .p_memsz = 0x1000}};

  auto get_elf_info = [&](uint64_t base) -> std::optional<internal::ElfSegInfo> {
    switch (base) {
      case kBase1: {
        return internal::ElfSegInfo{
            .segment_headers = a_segs, .so_name = kBinaryName, .build_id = "1234"};
      }
      case kBase3 + 0x10000:
        // In practice the headers that are mapped after the "hole" do not contain the ELF headers
        // necessary to do any parsing so they won't be recognized as individual modules separate
        // from the first instance (which should always contain the ELF header).
        return std::nullopt;
      case kBase3: {
        return internal::ElfSegInfo{
            .segment_headers = foo_segs, .so_name = kLibFooName, .build_id = "abcd"};
      }
      case kBase4: {
        return internal::ElfSegInfo{
            .segment_headers = hole_segs, .so_name = kLibFillsHoleName, .build_id = "3456"};
      }
      default:
        ADD_FAILURE() << "Got address 0x" << std::hex << base;
        return {};
    }
  };

  internal::MergeMmapedModules(snapshot, maps, get_elf_info);

  ASSERT_EQ(4u, modules.size());
  EXPECT_EQ(modules[0].name, kBinaryName);
  EXPECT_EQ(modules[0].base, kBase1);
  EXPECT_EQ(modules[1].name, kLibCName);
  EXPECT_EQ(modules[1].base, kBase2);
  EXPECT_EQ(modules[2].name, kLibFooName);
  EXPECT_EQ(modules[2].base, kBase3);
  EXPECT_EQ(modules[3].name, kLibFillsHoleName);
  EXPECT_EQ(modules[3].base, kBase4);
}

}  // namespace

TEST(ElfUtils, MergeMmapedModulesSkipsNonExecutableRawElfFileMapping) {
  constexpr uint64_t kLoadedBase = 0x54a1a000;
  constexpr uint64_t kRawMmapBase = 0xae65f000;

  // Four PT_LOAD segments matching a typical loaded ELF executable (rodata, text, relro, data).
  std::vector<Elf64_Phdr> segs{
      {.p_type = PT_LOAD, .p_flags = PF_R, .p_vaddr = 0x0, .p_memsz = 0xc000},
      {
          .p_type = PT_LOAD,
          .p_flags = PF_R | PF_X,
          .p_vaddr = 0xc000,
          .p_memsz = 0xe000,
      },
      {
          .p_type = PT_LOAD,
          .p_flags = PF_R | PF_W,
          .p_vaddr = 0x1a000,
          .p_memsz = 0x2000,
      },
      {
          .p_type = PT_LOAD,
          .p_flags = PF_R | PF_W,
          .p_vaddr = 0x1c000,
          .p_memsz = 0x1000,
      },
  };

  std::vector<debug_ipc::AddressRegion> maps{
      // Real loaded executable with an executable .text segment.
      {.name = "blob-48f62ece", .base = kLoadedBase, .size = 0xc000, .read = true},
      {
          .name = "blob-48f62ece",
          .base = kLoadedBase + 0xc000,
          .size = 0xe000,
          .read = true,
          .execute = true,
      },
      {.name = "relro:blob-48f62ece", .base = kLoadedBase + 0x1a000, .size = 0x2000, .read = true},
      {
          .name = "data0:blob-48f62ece",
          .base = kLoadedBase + 0x1c000,
          .size = 0x1000,
          .read = true,
          .write = true,
      },
      // Raw read-only mmap of the same 116 KiB ELF file (no execute permission).
      {.name = "blob-48f62ece", .base = kRawMmapBase, .size = 0x1d000, .read = true},
  };

  auto get_elf_info = [&](uint64_t base) -> std::optional<internal::ElfSegInfo> {
    if (base == kLoadedBase || base == kRawMmapBase) {
      return internal::ElfSegInfo{
          .segment_headers = segs,
          .so_name = "async_rust",
          .build_id = "deadbeef",
      };
    }
    return std::nullopt;
  };

  ProcessModules snapshot;
  auto& modules = snapshot.modules;
  internal::MergeMmapedModules(snapshot, maps, get_elf_info);

  ASSERT_EQ(1u, modules.size());
  EXPECT_EQ(kLoadedBase, modules[0].base);
  EXPECT_EQ("async_rust", modules[0].name);
}

TEST(ElfUtils, MergeMmapedModulesAcceptsMergedLoadSegmentsAndRejectsSingleNonExecLoad) {
  constexpr uint64_t kMergedBase = 0x1000000;
  constexpr uint64_t kSingleRawBase = 0x2000000;
  constexpr uint64_t kSingleExecBase = 0x3000000;

  // Two adjacent PT_LOAD segments (rodata + text) covered by one contiguous r-x mapping.
  std::vector<Elf64_Phdr> merged_segs{
      {.p_type = PT_LOAD, .p_flags = PF_R, .p_vaddr = 0x0, .p_memsz = 0x1000},
      {
          .p_type = PT_LOAD,
          .p_flags = PF_R | PF_X,
          .p_vaddr = 0x1000,
          .p_memsz = 0x2000,
      },
  };
  std::vector<Elf64_Phdr> single_exec_seg{
      {
          .p_type = PT_LOAD,
          .p_flags = PF_R | PF_X,
          .p_vaddr = 0x0,
          .p_memsz = 0x2000,
      },
  };

  std::vector<debug_ipc::AddressRegion> maps{
      {.name = "merged.so", .base = kMergedBase, .size = 0x3000, .read = true, .execute = true},
      {.name = "raw_single.so", .base = kSingleRawBase, .size = 0x2000, .read = true},
      {
          .name = "exec_single.so",
          .base = kSingleExecBase,
          .size = 0x2000,
          .read = true,
          .execute = true,
      },
  };

  auto get_elf_info = [&](uint64_t base) -> std::optional<internal::ElfSegInfo> {
    if (base == kMergedBase) {
      return internal::ElfSegInfo{
          .segment_headers = merged_segs,
          .so_name = "merged.so",
          .build_id = "1111",
      };
    }
    if (base == kSingleRawBase) {
      return internal::ElfSegInfo{
          .segment_headers = single_exec_seg,
          .so_name = "raw_single.so",
          .build_id = "2222",
      };
    }
    if (base == kSingleExecBase) {
      return internal::ElfSegInfo{
          .segment_headers = single_exec_seg,
          .so_name = "exec_single.so",
          .build_id = "3333",
      };
    }
    return std::nullopt;
  };

  ProcessModules snapshot;
  auto& modules = snapshot.modules;
  internal::MergeMmapedModules(snapshot, maps, get_elf_info);

  ASSERT_EQ(2u, modules.size());
  EXPECT_EQ(kMergedBase, modules[0].base);
  EXPECT_EQ(kSingleExecBase, modules[1].base);
}


TEST(ElfUtils, RejectShortAndChangingLoaderReads) {
  MockProcessHandle process(1234);
  int callbacks = 0;
  auto visit = [&](uint64_t, uint64_t) {
    ++callbacks;
    return true;
  };
  process.mock_memory().AddMemory(0x1000, {0});
  EXPECT_TRUE(WalkElfModules(process, 0x1000, visit).has_error());
  r_debug header{};
  header.r_state = r_debug::RT_ADD;
  auto bytes = reinterpret_cast<const uint8_t*>(&header);
  process.mock_memory().AddMemory(0x1000, {bytes, bytes + sizeof(header)});
  EXPECT_TRUE(WalkElfModules(process, 0x1000, visit).has_error());
  header.r_state = r_debug::RT_CONSISTENT;
  header.r_map = reinterpret_cast<link_map*>(0x2000);
  process.mock_memory().AddMemory(0x1000, {bytes, bytes + sizeof(header)});
  process.mock_memory().AddMemory(0x2000, {0});
  EXPECT_TRUE(WalkElfModules(process, 0x1000, visit).has_error());
  link_map entry{};
  entry.l_next = reinterpret_cast<link_map*>(0x2000);
  auto map_bytes = reinterpret_cast<const uint8_t*>(&entry);
  process.mock_memory().AddMemory(0x2000, {map_bytes, map_bytes + sizeof(entry)});
  EXPECT_TRUE(WalkElfModules(process, 0x1000, visit).has_error());
  EXPECT_EQ(0, callbacks);
  entry.l_next = nullptr;
  process.mock_memory().AddMemory(0x2000, {map_bytes, map_bytes + sizeof(entry)});
  EXPECT_TRUE(WalkElfModules(process, 0x1000, visit).ok());
  EXPECT_EQ(1, callbacks);
}

}  // namespace debug_agent
