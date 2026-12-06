// Copyright 2023 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/debug_agent/linux_utils.h"

#include <lib/fit/defer.h>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include "src/developer/debug/debug_agent/debug_registers.h"
#include "src/developer/debug/debug_agent/linux_arch.h"
#include "src/developer/debug/debug_agent/linux_process_handle.h"
#include "src/developer/debug/debug_agent/linux_task.h"
#include "src/developer/debug/debug_agent/mock_process_handle.h"
#include "src/developer/debug/ipc/decode_exception.h"
#include "src/developer/debug/shared/message_loop_linux.h"

namespace debug_agent {
namespace linux {

TEST(LinuxUtils, LoaderRendezvousWithoutInterpreterSymbols) {
  constexpr uint64_t kPhdr = 0x500040;
  constexpr uint64_t kDebug = 0x794000;
  constexpr uint64_t kHook = 0x793080;
  constexpr uint64_t kEntry = 0x501000;
  MockProcessHandle process(123);
  std::map<uint64_t, uint64_t> auxv = {
      {AT_PHDR, kPhdr}, {AT_PHNUM, 3}, {AT_ENTRY, kEntry}, {AT_BASE, 0x790000}};
  std::vector<debug_ipc::AddressRegion> maps = {
      {.base = 0x500000, .size = 0x2000, .read = true, .execute = true},
      {.base = 0x793000, .size = 0x1000, .read = true, .execute = true}};
  auto write = [&process](uint64_t address, const auto& value) {
    auto bytes = reinterpret_cast<const uint8_t*>(&value);
    process.mock_memory().AddMemory(address, {bytes, bytes + sizeof(value)});
  };
  Elf64_Dyn entries[] = {{.d_tag = DT_DEBUG}, {.d_tag = DT_NULL}};
  r_debug header{};
  header.r_version = 1;
  header.r_brk = kHook;
  write(kDebug, header);

  // Use both fixed and relocated images, with and without an explicit PT_PHDR.
  for (uint64_t link_base : {0u, 0x500000u}) {
    for (auto phdr_type : {PT_NULL, PT_PHDR}) {
      Elf64_Phdr headers[] = {
          {.p_type = static_cast<uint32_t>(phdr_type), .p_vaddr = link_base + 0x40},
          {.p_type = PT_LOAD, .p_vaddr = link_base, .p_filesz = 0x2000},
          {.p_type = PT_DYNAMIC,
           .p_vaddr = link_base + 0x100,
           .p_filesz = sizeof(entries),
           .p_memsz = sizeof(entries)}};
      write(kPhdr, headers);
      entries[0].d_un.d_ptr = 0;
      write(0x500100, entries);
      auto loader = GetLoaderRendezvous(process, auxv, maps);
      EXPECT_EQ(0u, loader.breakpoint);
      EXPECT_EQ(kEntry, loader.entry);
      EXPECT_EQ(0x500100u + offsetof(Elf64_Dyn, d_un), loader.watch_address);
      entries[0].d_un.d_ptr = kDebug;
      write(0x500100, entries);
      loader = GetLoaderRendezvous(process, auxv, maps);
      EXPECT_EQ(kDebug, loader.debug_address);
      EXPECT_EQ(kHook, loader.breakpoint);
      EXPECT_EQ(0u, loader.entry);
    }
  }
  header.r_version = 0;
  write(kDebug, header);
  EXPECT_EQ(kDebug + offsetof(r_debug, r_version),
            GetLoaderRendezvous(process, auxv, maps).watch_address);
  header.r_version = 1;
  for (auto state : {r_debug::RT_ADD, r_debug::RT_DELETE, r_debug::RT_CONSISTENT}) {
    header.r_state = state;
    write(kDebug, header);
    EXPECT_EQ(state != r_debug::RT_CONSISTENT, LoaderIsChanging(process, kDebug));
  }
  header.r_brk = kDebug;  // A data pointer cannot be a notification hook.
  write(kDebug, header);
  auto pending = GetLoaderRendezvous(process, auxv, maps);
  EXPECT_EQ(0u, pending.breakpoint);
  EXPECT_EQ(kDebug + offsetof(r_debug, r_brk), pending.watch_address);
  entries[0].d_tag = DT_NULL;
  write(0x500100, entries);
  EXPECT_EQ(0u, GetLoaderRendezvous(process, auxv, maps).debug_address);
  EXPECT_EQ(0u, GetLoaderRendezvous(process, auxv, maps).entry);
  entries[0].d_tag = DT_DEBUG;
  process.mock_memory().AddMemory(0x500100, {0});  // Short dynamic-table read.
  EXPECT_EQ(0u, GetLoaderRendezvous(process, auxv, maps).debug_address);
  write(0x500100, entries);
  auxv[AT_PHNUM] = UINT64_MAX;
  EXPECT_EQ(0u, GetLoaderRendezvous(process, auxv, maps).debug_address);
}

TEST(LinuxUtils, DecodeSignalOriginAndFaultCode) {
  using Type = debug_ipc::ExceptionType;
  auto decode = [](int signal, int code) {
    return debug_ipc::DecodeLinuxException(debug::Arch::kX64, signal, code);
  };
  for (int signal : {SIGSEGV, SIGBUS, SIGILL, SIGTRAP}) {
    for (int code : {SI_USER, SI_TKILL, SI_QUEUE})
      EXPECT_EQ(Type::kGeneral, decode(signal, code));
  }
  EXPECT_EQ(Type::kPageFault, decode(SIGSEGV, SEGV_MAPERR));
  EXPECT_EQ(Type::kPageFault, decode(SIGSEGV, SEGV_ACCERR));
#ifdef SEGV_PKUERR
  EXPECT_EQ(Type::kPageFault, decode(SIGSEGV, SEGV_PKUERR));
#endif
#ifdef SEGV_BNDERR
  EXPECT_EQ(Type::kGeneral, decode(SIGSEGV, SEGV_BNDERR));
#endif
  EXPECT_EQ(Type::kGeneral, decode(SIGSEGV, SI_KERNEL));
  EXPECT_EQ(Type::kUnalignedAccess, decode(SIGBUS, BUS_ADRALN));
  EXPECT_EQ(Type::kGeneral, decode(SIGBUS, BUS_ADRERR));
  EXPECT_EQ(Type::kGeneral, decode(SIGBUS, BUS_OBJERR));
  EXPECT_EQ(Type::kUndefinedInstruction, decode(SIGILL, ILL_ILLOPC));
  EXPECT_EQ(Type::kSoftwareBreakpoint,
            debug_ipc::DecodeLinuxException(debug::Arch::kArm64, SIGTRAP, TRAP_BRKPT));
  EXPECT_EQ(Type::kSoftwareBreakpoint, decode(SIGTRAP, SI_KERNEL));
  for (int code : {TRAP_BRKPT, TRAP_TRACE}) {
    EXPECT_EQ(Type::kGeneral, decode(SIGTRAP, code));
    EXPECT_EQ(Type::kSingleStep,
              debug_ipc::DecodeLinuxException(debug::Arch::kX64, SIGTRAP, code, true));
  }
  for (int code : {SI_USER, SI_TKILL, SI_QUEUE, SI_MESGQ})
    EXPECT_TRUE(debug_ipc::LinuxSignalHasSenderPid(code));
  for (int code : {SI_TIMER, SI_SIGIO, SI_KERNEL})
    EXPECT_FALSE(debug_ipc::LinuxSignalHasSenderPid(code));
}

TEST(LinuxUtils, ParseMaps) {
  // Empty input.
  std::vector<MapEntry> result = ParseMaps("");
  EXPECT_TRUE(result.empty());

  result = ParseMaps("\n");
  EXPECT_TRUE(result.empty());

  const char kTestInput[] =
      R"(562288f50000-562288f67000 r--p 00000000 fe:01 11534420                   /usr/bin/zsh
562288f67000-562288ffa000 r-xp 00017000 fe:01 11534420                   /usr/bin/zsh
562288ffa000-56228901c000 r--p 000aa000 fe:01 11534420                   /usr/bin/zsh
562289024000-562289038000 rw-p 00000000 00:00 0 
56228966d000-5622897d2000 rw-p 00000000 00:00 0                          [heap]
7fdff47df000-7fdff4a5f000 r--s 00000000 fe:01 14559256                   /usr/share/zsh/functions/Completion/Unix.zwc
7fdff4a6a000-7fdff4a6d000 r--p 00000000 fe:01 12720175                   /usr/lib/x86_64-linux-gnu/zsh/5.8/zsh/computil.so
)";
  result = ParseMaps(kTestInput);
  ASSERT_EQ(7u, result.size());

  // Check all of the details of one of the lines.
  EXPECT_EQ(0x562288f67000ull, result[1].range.begin());
  EXPECT_EQ(0x562288ffa000ull, result[1].range.end());
  EXPECT_TRUE(result[1].read);
  EXPECT_FALSE(result[1].write);
  EXPECT_TRUE(result[1].execute);
  EXPECT_FALSE(result[1].shared);
  EXPECT_EQ(0x17000ull, result[1].offset);
  EXPECT_EQ("fe:01", result[1].device);
  EXPECT_EQ("/usr/bin/zsh", result[1].path);
}

#if defined(__x86_64__)
TEST(LinuxUtils, ValidateDebugRegisters) {
  // Slot 0 is enabled for writes. The length code 0b11 is 4 bytes.
  zx_thread_state_debug_regs_t regs{};
  regs.dr[0] = 0x1004;
  regs.dr7 = 0x1 | (0b01 << 16) | (0b11 << 18);
  EXPECT_TRUE(ValidateDebugRegisters(regs).ok());

  regs.dr[0] = 0x1002;
  EXPECT_EQ("DR0 = 0x1002 isn't aligned to the 4-byte length that DR7 sets for slot 0.",
            ValidateDebugRegisters(regs).message());

  // A disabled slot can hold any address.
  regs.dr7 = 0;
  regs.dr[1] = 0x1001;
  EXPECT_TRUE(ValidateDebugRegisters(regs).ok());

  // The global enable bit also enables a slot. The length code 0b10 is 8 bytes.
  regs.dr[1] = 0x1004;
  regs.dr7 = 0x8 | (0b11 << 20) | (0b10 << 22);
  EXPECT_EQ("DR1 = 0x1004 isn't aligned to the 8-byte length that DR7 sets for slot 1.",
            ValidateDebugRegisters(regs).message());

  regs = {};
  regs.dr7 = 0x10 | (0b10 << 24);
  EXPECT_EQ("DR7 enables slot 2 for I/O access, which isn't supported.",
            ValidateDebugRegisters(regs).message());

  regs.dr7 = 0x40 | (0b00 << 28) | (0b01 << 30);
  EXPECT_EQ(
      "DR7 enables slot 3 for execution with a length of 2 bytes. An execution slot needs a "
      "length of 1 byte.",
      ValidateDebugRegisters(regs).message());

  // An execution slot with a length of 1 byte can use any address.
  regs.dr[3] = 0x1003;
  regs.dr7 = 0x40;
  EXPECT_TRUE(ValidateDebugRegisters(regs).ok());
}

TEST(LinuxUtils, DecodeHitWatchpoint) {
  DebugRegisters regs;
  auto& native = regs.GetNativeRegisters();
  native.dr[2] = 0x2000;
  // Slot 0 is disabled, slot 1 is an execution breakpoint and slot 2 watches eight bytes.
  native.dr7 = 0x4 | 0x20 | (0b11 << 16) | (0b01 << 24) | (0b10 << 26);
  native.dr6 = 0x4003;
  EXPECT_FALSE(regs.DecodeHitWatchpoint());

  native.dr6 |= 0x4;
  auto hit = regs.DecodeHitWatchpoint();
  ASSERT_TRUE(hit);
  EXPECT_EQ(2, hit->slot);
  EXPECT_EQ(debug::AddressRange(0x2000, 0x2008), hit->range);

  native.dr7 |= (0b10 << 24);  // Read/write watchpoint.
  EXPECT_EQ(hit, regs.DecodeHitWatchpoint());
}

#endif

TEST(LinuxUtils, ParsePtraceScope) {
  EXPECT_EQ(ParsePtraceScope("1\n"), 1);
  EXPECT_EQ(ParsePtraceScope("0"), 0);
  EXPECT_EQ(ParsePtraceScope("3\n"), 3);
  EXPECT_EQ(ParsePtraceScope(""), std::nullopt);
  EXPECT_EQ(ParsePtraceScope("\n"), std::nullopt);
  EXPECT_EQ(ParsePtraceScope("one\n"), std::nullopt);
  EXPECT_EQ(ParsePtraceScope("1 2\n"), std::nullopt);
}

TEST(LinuxUtils, GetPtraceScopeNote) {
  constexpr char kSysctlFix[] = "sudo sysctl -w kernel.yama.ptrace_scope=0";

  // Scope 0 is the classic ptrace rule, so there's nothing to explain.
  EXPECT_EQ(GetPtraceScopeNote(0), "");
  EXPECT_EQ(GetPtraceScopeNote(4), "");

  std::string note = GetPtraceScopeNote(1);
  EXPECT_NE(note.find("ptrace_scope is 1"), std::string::npos) << note;
  EXPECT_NE(note.find("only to its descendants"), std::string::npos) << note;
  EXPECT_NE(note.find("PR_SET_PTRACER"), std::string::npos) << note;
  EXPECT_NE(note.find("can be why the attach failed"), std::string::npos) << note;
  EXPECT_NE(note.find(kSysctlFix), std::string::npos) << note;

  note = GetPtraceScopeNote(2);
  EXPECT_NE(note.find("ptrace_scope is 2"), std::string::npos) << note;
  EXPECT_NE(note.find("CAP_SYS_PTRACE"), std::string::npos) << note;
  EXPECT_NE(note.find("can be why the attach failed"), std::string::npos) << note;
  EXPECT_NE(note.find(kSysctlFix), std::string::npos) << note;

  // Scope 3 can't change without a restart, so the note doesn't suggest sysctl.
  note = GetPtraceScopeNote(3);
  EXPECT_NE(note.find("ptrace_scope is 3"), std::string::npos) << note;
  EXPECT_NE(note.find("restarts"), std::string::npos) << note;
  EXPECT_EQ(note.find("sysctl"), std::string::npos) << note;
}

TEST(LinuxUtils, ParseStatus) {
  // Empty input.
  std::map<std::string, std::string> result = ParseStatus("");
  EXPECT_TRUE(result.empty());

  result = ParseStatus("\n");
  EXPECT_TRUE(result.empty());

  const char kTestInput[] = R"(Name:   zsh
Umask:  0022
State:  S (sleeping)
Tgid:   1738
Ngid:   0
Pid:    1738
PPid:   1736
TracerPid:      0
Uid:    1000    1000    1000    1000
Gid:    1000    1000    1000    1000
FDSize: 64
Groups: 1000 1001 665357 20 24 25 27 29 44 46 100 109 
NStgid: 1738
NSpid:  1738
NSpgid: 1738
NSsid:  1738
VmPeak:     8912 kB
VmSize:     8896 kB
VmLck:         0 kB
VmPin:         0 kB
VmHWM:      4772 kB
VmRSS:      4772 kB
RssAnon:             720 kB
RssFile:            4052 kB
RssShmem:              0 kB
VmData:      660 kB
VmStk:       132 kB
VmExe:       600 kB
VmLib:      2600 kB
VmPTE:        52 kB
VmSwap:        0 kB
HugetlbPages:          0 kB
CoreDumping:    0
THP_enabled:    1
Threads:        1
SigQ:   2/120935
SigPnd: 0000000000000000
ShdPnd: 0000000000000000
SigBlk: 0000000000000002
SigIgn: 0000000000384004
SigCgt: 0000000008013003
CapInh: 0000000000000000
CapPrm: 0000000000000000
CapEff: 0000000000000000
CapBnd: 000001ffffffffff
CapAmb: 0000000000000000
NoNewPrivs:     0
Seccomp:        2
Seccomp_filters:        1
Speculation_Store_Bypass:       thread force mitigated
SpeculationIndirectBranch:      conditional force disabled
Cpus_allowed:   fff
Cpus_allowed_list:      0-11
Mems_allowed:   1
Mems_allowed_list:      0
voluntary_ctxt_switches:        1207
nonvoluntary_ctxt_switches:     152
)";
  result = ParseStatus(kTestInput);

  // Spot check some values.
  EXPECT_EQ("zsh", result["Name"]);
  EXPECT_EQ("1738", result["Pid"]);
}

}  // namespace linux
}  // namespace debug_agent

namespace debug_agent::linux {
TEST(LinuxUtils, AuxvBounds) {
  const uint64_t words[] = {AT_PHENT, sizeof(Elf64_Phdr), AT_BASE, 123, AT_NULL, 0, AT_ENTRY, 456};
  std::string storage(1, 'x');
  storage.append(reinterpret_cast<const char*>(words), sizeof(words));
  auto bytes = std::string_view(storage).substr(1);
  auto parsed = ParseAuxv(bytes);
  ASSERT_EQ(2u, parsed.size());
  EXPECT_EQ(123u, parsed.at(AT_BASE));
  EXPECT_TRUE(ParseAuxv({}).empty());
  for (size_t size = 1; size < 16; ++size)
    EXPECT_TRUE(ParseAuxv(bytes.substr(0, size)).empty());
  EXPECT_EQ(123u, ParseAuxv(bytes.substr(0, 32)).at(AT_BASE));
}

TEST(LinuxUtils, AuxvRejectsUnsupportedLayout) {
  const uint32_t compat[] = {AT_PHENT, sizeof(Elf32_Phdr), AT_BASE, 123, AT_ENTRY, 456, AT_NULL, 0};
  EXPECT_TRUE(
      ParseAuxv(std::string_view(reinterpret_cast<const char*>(compat), sizeof(compat))).empty());
  const uint64_t wrong_size[] = {AT_PHENT, sizeof(Elf32_Phdr), AT_NULL, 0};
  EXPECT_TRUE(
      ParseAuxv(std::string_view(reinterpret_cast<const char*>(wrong_size), sizeof(wrong_size)))
          .empty());
  const uint64_t missing[] = {AT_BASE, 123, AT_NULL, 0};
  EXPECT_TRUE(
      ParseAuxv(std::string_view(reinterpret_cast<const char*>(missing), sizeof(missing))).empty());
  auto native = ReadAuxv(getpid());
  ASSERT_NE(native.end(), native.find(AT_PHENT));
  EXPECT_EQ(sizeof(Elf64_Phdr), native.at(AT_PHENT));
}

TEST(LinuxUtils, MapReadValidity) {
  EXPECT_TRUE(GetMapsChecked(-1).has_error());
  EXPECT_TRUE(ParseMapsChecked("malformed").has_error());
  EXPECT_TRUE(ParseMapsChecked("1000-2000 r--p 0 00:00 0\nmalformed").has_error());
  auto empty = ParseMapsChecked("");
  ASSERT_TRUE(empty.ok());
  EXPECT_TRUE(empty.value().empty());
  auto maps = GetMapsChecked(getpid());
  ASSERT_TRUE(maps.ok());
  EXPECT_FALSE(maps.value().empty());
}

TEST(LinuxUtils, LargeInodeAndMalformedMaps) {
  auto maps = ParseMaps(
      "1000-2000 r--p 0 00:01 4294967296 /large inode\n"
      "2000-3000 rw-p 0 00:00 0\n");
  ASSERT_EQ(2u, maps.size());
  EXPECT_EQ(4294967296ull, maps[0].inode);
  EXPECT_EQ("/large inode", maps[0].path);
  EXPECT_TRUE(maps[1].path.empty());
  EXPECT_TRUE(ParseMaps("1000+2000 r--p 0 00:00 0").empty());
  EXPECT_TRUE(ParseMaps("2000-1000 r--p 0 00:00 0").empty());
  EXPECT_TRUE(ParseMaps("1000-2000 r--p 0 00:00").empty());
}
}  // namespace debug_agent::linux

namespace debug_agent {
TEST(LinuxMemory, PartialReadAndInvalidRanges) {
  debug::MessageLoopLinux loop;
  std::string error;
  ASSERT_TRUE(loop.Init(&error));
  auto cleanup = fit::defer([&] { loop.Cleanup(); });
  {
    auto task = fxl::MakeRefCounted<LinuxTask>(getpid());
    LinuxProcessHandle process(task);
    size_t page = sysconf(_SC_PAGESIZE);
    void* mapping =
        mmap(nullptr, page * 3, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ASSERT_NE(MAP_FAILED, mapping);
    auto unmap = fit::defer([&] { munmap(mapping, page * 3); });
    auto bytes = static_cast<uint8_t*>(mapping);
    bytes[page - 1] = 0xab;
    ASSERT_EQ(0, mprotect(bytes + page, page, PROT_NONE));
    auto blocks = process.ReadMemoryBlocks(reinterpret_cast<uintptr_t>(bytes + page - 1), 2);
    ASSERT_EQ(2u, blocks.size());
    EXPECT_TRUE(blocks[0].valid);
    EXPECT_EQ(1u, blocks[0].size);
    EXPECT_EQ(std::vector<uint8_t>({0xab}), blocks[0].data);
    EXPECT_FALSE(blocks[1].valid);
    EXPECT_EQ(1u, blocks[1].size);
    EXPECT_EQ(blocks[0].address + 1, blocks[1].address);
    EXPECT_TRUE(blocks[1].data.empty());
    EXPECT_EQ(0u, blocks[1].data.capacity());
    bytes[page * 2] = 0xcd;
    auto base = reinterpret_cast<uintptr_t>(bytes);
    blocks = process.ReadMemoryBlocks(base + page - 1, page + 2);
    ASSERT_EQ(3u, blocks.size());
    EXPECT_EQ(std::vector<uint8_t>({0xab}), blocks[0].data);
    EXPECT_FALSE(blocks[1].valid);
    EXPECT_EQ(0u, blocks[1].data.capacity());
    EXPECT_EQ(page, blocks[1].size);
    EXPECT_TRUE(blocks[2].valid);
    EXPECT_EQ(base + page * 2, blocks[2].address);
    EXPECT_EQ(std::vector<uint8_t>({0xcd}), blocks[2].data);
    blocks = process.ReadMemoryBlocks(base + page, page + 1);
    ASSERT_EQ(2u, blocks.size());
    EXPECT_FALSE(blocks[0].valid);
    EXPECT_EQ(0u, blocks[0].data.capacity());
    EXPECT_EQ(page, blocks[0].size);
    EXPECT_TRUE(blocks[1].valid);
    EXPECT_EQ(std::vector<uint8_t>({0xcd}), blocks[1].data);
    // Repeat with an unmapped hole instead of a protected mapping.
    ASSERT_EQ(0, munmap(bytes + page, page));
    blocks = process.ReadMemoryBlocks(base + page - 1, page + 2);
    ASSERT_EQ(3u, blocks.size());
    EXPECT_TRUE(blocks[0].valid);
    EXPECT_FALSE(blocks[1].valid);
    EXPECT_EQ(0u, blocks[1].data.capacity());
    EXPECT_EQ(page, blocks[1].size);
    EXPECT_EQ(std::vector<uint8_t>({0xcd}), blocks[2].data);
    size_t actual = 123;
    uint8_t dest;
    EXPECT_TRUE(process.ReadMemory(0, &dest, 1, &actual).has_error());
    EXPECT_EQ(0u, actual);
    EXPECT_FALSE(process.ReadMemoryBlocks(UINT64_MAX, 2)[0].valid);
    EXPECT_TRUE(process.ReadMemoryBlocks(0, 0)[0].valid);
  }
}

TEST(LinuxCapabilities, RetryFailedSlotProbe) {
  for (uint32_t slots : {0u, 6u}) {
    arch::HardwareSlotCount count;
    int attempts = 0;
    auto probe = [&]() -> std::optional<uint32_t> {
      if (++attempts == 1)
        return std::nullopt;
      return slots;
    };
    EXPECT_EQ(0u, count.Get(probe));
    EXPECT_EQ(slots, count.Get(probe));
    EXPECT_EQ(slots, count.Get(probe));
    EXPECT_EQ(2, attempts);
  }
}

TEST(LinuxCapabilities, HardwareSlots) {
#if defined(__x86_64__)
  // x86-64 has four debug address registers.
  EXPECT_EQ(4u, arch::GetHardwareBreakpointCount());
  EXPECT_EQ(4u, arch::GetHardwareWatchpointCount());
#else
  EXPECT_LE(arch::GetHardwareBreakpointCount(), 16u);
  EXPECT_LE(arch::GetHardwareWatchpointCount(), 16u);
#endif
}
}  // namespace debug_agent

namespace debug_agent {
namespace {
uintptr_t memory_words[4];
int fail_write_at = -1;
int write_count = 0;
debug::Status ReadTestWord(pid_t, uintptr_t address, uintptr_t* value) {
  *value = memory_words[address / sizeof(uintptr_t)];
  return debug::Status();
}
debug::Status WriteTestWord(pid_t, uintptr_t address, uintptr_t value) {
  if (write_count++ == fail_write_at)
    return debug::Status("Injected write failure");
  memory_words[address / sizeof(uintptr_t)] = value;
  return debug::Status();
}
}  // namespace

TEST(LinuxMemory, WordWritesPreserveEdgesAndReportProgress) {
  std::vector<uint8_t> input(16, 0xab);
  for (size_t offset = 0; offset < sizeof(uintptr_t); ++offset) {
    for (size_t length = 0; length <= input.size(); ++length) {
      memset(memory_words, 0x12, sizeof(memory_words));
      fail_write_at = -1;
      write_count = 0;
      size_t actual = 123;
      EXPECT_FALSE(LinuxProcessHandle::WriteMemoryByWord(0, offset, input.data(), length,
                                                         ReadTestWord, WriteTestWord, &actual)
                       .has_error());
      EXPECT_EQ(length, actual);
      auto bytes = reinterpret_cast<uint8_t*>(memory_words);
      for (size_t i = 0; i < sizeof(memory_words); ++i)
        EXPECT_EQ(i >= offset && i < offset + length ? 0xab : 0x12, bytes[i]);
    }
  }
  size_t actual = 123;
  fail_write_at = 1;
  write_count = 0;
  EXPECT_TRUE(LinuxProcessHandle::WriteMemoryByWord(0, 0, input.data(), 16, ReadTestWord,
                                                    WriteTestWord, &actual)
                  .has_error());
  EXPECT_EQ(sizeof(uintptr_t), actual);
  actual = 123;
  EXPECT_TRUE(LinuxProcessHandle::WriteMemoryByWord(0, UINTPTR_MAX, input.data(), 2, ReadTestWord,
                                                    WriteTestWord, &actual)
                  .has_error());
  EXPECT_EQ(0u, actual);
}
}  // namespace debug_agent
