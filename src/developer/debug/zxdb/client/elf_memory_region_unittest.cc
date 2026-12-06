// Copyright 2025 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/client/elf_memory_region.h"

#include <string.h>

#include <algorithm>
#include <filesystem>
#include <limits>
#include <optional>
#include <vector>

#include <gtest/gtest.h>

#include "src/developer/debug/zxdb/common/host_util.h"
#include "src/lib/elflib/elflib.h"
#include "src/lib/unwinder/cfi_module.h"

namespace zxdb {

namespace {
std::filesystem::path GetTestElfFile() {
  return std::filesystem::path(GetSelfPath()).parent_path() /
         "test_data/zxdb/libzxdb_symbol_test.targetso";
}

struct CompressedSectionInfo {
  uint64_t file_offset = 0;
  uint64_t decompressed_size = 0;
};

std::optional<CompressedSectionInfo> GetCompressedSectionInfo(elflib::ElfLib* elflib,
                                                              const char* target_section_name) {
  auto data = elflib->GetSectionData(".shstrtab");
  for (const auto& shdr : elflib->GetSectionHeaders()) {
    const char* section_name = reinterpret_cast<const char*>(&data.ptr[shdr.sh_name]);
    if (strcmp(section_name, target_section_name) == 0) {
      if ((shdr.sh_flags & SHF_COMPRESSED) == 0) {
        return std::nullopt;
      }
      auto section_data = elflib->GetSectionData(target_section_name);
      Elf64_Chdr chdr;
      memcpy(&chdr, section_data.ptr, sizeof(chdr));
      return CompressedSectionInfo{
          .file_offset = shdr.sh_offset,
          .decompressed_size = chdr.ch_size,
      };
    }
  }
  return std::nullopt;
}

TEST(ElfMemoryRegion, RandomAccess) {
  // Fake load address that will be offset for any addresses we want to read from the ELF file.
  constexpr uint64_t kLoadAddress = 0x1000;

  auto elflib = elflib::ElfLib::Create(GetTestElfFile());
  ElfMemoryRegion elf_memory_region(kLoadAddress, GetTestElfFile());

  // We should be able to transparently read the ELF header.
  Elf64_Ehdr ehdr_read;
  elf_memory_region.ReadBytes(kLoadAddress, sizeof(ehdr_read), &ehdr_read);
  ASSERT_EQ(0, memcmp(ehdr_read.e_ident, ELFMAG, SELFMAG));

  auto ehdr = elflib->GetEhdr();

  // The ELF header we read should be identical to elflib's.
  EXPECT_EQ(memcmp(ehdr, &ehdr_read, sizeof(ehdr_read)), 0);
}

TEST(ElfMemoryRegion, RawFileBounds) {
  constexpr uint64_t kBase = 0x1000;
  ElfMemoryRegion region(kBase, GetTestElfFile());
  uint64_t end = kBase + std::filesystem::file_size(GetTestElfFile());

  uint8_t byte = 0;
  ElfMemoryRegion missing(kBase, "");
  EXPECT_TRUE(missing.Read(kBase, byte).has_err());
  ASSERT_TRUE(region.Read(kBase + EI_CLASS, byte).ok());
  EXPECT_EQ(ELFCLASS64, byte);
  EXPECT_TRUE(region.Read(end - 1, byte).ok());
  EXPECT_TRUE(region.ReadBytes(end, 0, &byte).ok());
  uint8_t canary[] = {0xaa, 0xbb};
  EXPECT_TRUE(region.Read(end, byte).has_err());
  EXPECT_TRUE(region.Read(end - 1, canary).has_err());
  EXPECT_TRUE(region.Read(end + 1, byte).has_err());
  EXPECT_EQ(0xaa, canary[0]);
  EXPECT_EQ(0xbb, canary[1]);
}

TEST(ElfMemoryRegion, CompressedAccess) {
  const auto zstd = GetTestElfFile();
  for (const auto& path : {zstd, zstd.parent_path() / "elf_sections/symbols.debug"}) {
    SCOPED_TRACE(path.string());
    auto reader = elflib::ElfLib::Create(path);
    ASSERT_TRUE(reader);
    auto section = reader->FindSection(".debug_info");
    ASSERT_TRUE(section);
    const auto& header = reader->GetSectionHeaders()[*section];
    ASSERT_NE(0u, header.sh_flags & SHF_COMPRESSED);
    const uint64_t start = header.sh_offset;
    ElfMemoryRegion region(0, path);

    // readelf -wi shows a DWARF 5 compile unit with 8-byte addresses in both fixtures.
    // These fields follow the four-byte unit length.
    uint8_t fields[4];
    ASSERT_TRUE(region.Read(start + 4, fields).ok());
    EXPECT_EQ(0, memcmp(fields, "\x05\x00\x01\x08", sizeof(fields)));

    // The expanded .debug_info overlaps the next compressed section on disk.
    // BFD and LLD order these sections differently.
    uint64_t overlap = UINT64_MAX;
    for (const auto& next : reader->GetSectionHeaders()) {
      if ((next.sh_flags & SHF_COMPRESSED) && next.sh_offset > start)
        overlap = std::min(overlap, uint64_t{next.sh_offset});
    }
    ASSERT_NE(UINT64_MAX, overlap);
    auto info = reader->ReadSection(*section);
    ASSERT_TRUE(info.is_ok());
    ASSERT_GE(overlap, start + header.sh_size);
    ASSERT_LE(overlap - start + sizeof(fields), info.value().size());
    ASSERT_TRUE(region.Read(overlap, fields).ok());
    EXPECT_EQ(0, memcmp(fields, info.value().data() + (overlap - start), sizeof(fields)));
  }
}

TEST(ElfMemoryRegion, UnwindLastCompressedFrame) {
  constexpr uint64_t kBase = 0x10000;
  for (const char* name :
       {"unwind-zlib.so", "unwind-zstd.so", "unwind-eh-zlib.so", "unwind-eh-zstd.so"}) {
    SCOPED_TRACE(name);
    auto path = GetTestElfFile().parent_path() / "elf_sections" / name;
    auto elf = elflib::ElfLib::Create(path);
    ASSERT_TRUE(elf);
    bool eh = std::string_view(name).starts_with("unwind-eh-");
    auto section = elf->FindSection(eh ? ".eh_frame" : ".debug_frame");
    ASSERT_TRUE(section);
    const auto& header = elf->GetSectionHeaders()[*section];
    ASSERT_NE(0u, header.sh_flags & SHF_COMPRESSED);
    // readelf -wf gives the section-relative offset of the final FDE.
    ASSERT_LT(header.sh_size, eh ? 0x960u : 0xc78u);
    auto function = elf->GetSymbol("last_function");
    ASSERT_TRUE(function);

    ElfMemoryRegion region(kBase, path);
    // The companion binary has the same code addresses and no .debug_frame.
    ElfMemoryRegion binary(kBase, path.parent_path() / "unwind-eh.so");
    unwinder::LoadedElfModule module({kBase, eh ? &region : &binary, eh ? nullptr : &region,
                                      unwinder::Module::AddressMode::kFile});
    ASSERT_TRUE(module.Load().is_ok());
    auto cfi = unwinder::CfiModule::FromLoadedElfModule(module);
    ASSERT_TRUE(cfi.is_ok()) << cfi.error_value().msg();

    uint64_t return_address = 0x12345678;
    unwinder::LocalMemory stack;
    unwinder::Registers current(unwinder::Registers::Arch::kX64), next(current.arch());
    ASSERT_TRUE(current.SetPC(kBase + function->st_value).ok());
    ASSERT_TRUE(current.SetSP(reinterpret_cast<uintptr_t>(&return_address)).ok());
    auto step = cfi.value()->Step(&stack, current, next);
    ASSERT_TRUE(step.is_ok()) << step.error_value().msg();
    uint64_t pc = 0;
    ASSERT_TRUE(next.GetPC(pc).ok());
    EXPECT_EQ(return_address, pc);
  }
}

TEST(ElfMemoryRegion, ReadBytesDecompressedSectionWithOverflowingSizeReturnsError) {
  constexpr uint64_t kLoadAddress = 0xdeadbeef;

  auto elflib = elflib::ElfLib::Create(GetTestElfFile());
  ElfMemoryRegion elf_memory_region(kLoadAddress, GetTestElfFile());

  auto info = GetCompressedSectionInfo(elflib.get(), ".debug_info");
  ASSERT_TRUE(info.has_value());

  // Start reading at the section offset before reading its interior.
  constexpr size_t kBufferSize = 128;
  uint8_t buf[kBufferSize];
  auto err = elf_memory_region.ReadBytes(kLoadAddress + info->file_offset, kBufferSize, buf);
  ASSERT_TRUE(err.ok()) << err.msg();

  // Read at a non-zero offset within the decompressed section with a size that wraps offset + size.
  constexpr uint64_t kRelativeOffset = 0x10;
  constexpr uint64_t kOverflowSize = std::numeric_limits<uint64_t>::max() - 0x8;
  uint8_t canary[32];
  memset(canary, 0xaa, sizeof(canary));
  uint8_t expected_canary[32];
  memset(expected_canary, 0xaa, sizeof(expected_canary));

  err = elf_memory_region.ReadBytes(kLoadAddress + info->file_offset + kRelativeOffset,
                                    kOverflowSize, canary);
  EXPECT_TRUE(err.has_err());
  EXPECT_EQ(memcmp(canary, expected_canary, sizeof(canary)), 0);
}

TEST(ElfMemoryRegion, ReadBytesAddressBelowLoadAddressReturnsError) {
  constexpr uint64_t kLoadAddress = 0x1000;
  ElfMemoryRegion elf_memory_region(kLoadAddress, GetTestElfFile());

  uint8_t canary[8];
  memset(canary, 0xaa, sizeof(canary));
  uint8_t expected_canary[8];
  memset(expected_canary, 0xaa, sizeof(expected_canary));

  // Address strictly less than load_address.
  auto err = elf_memory_region.ReadBytes(kLoadAddress - 1, 1, canary);
  EXPECT_TRUE(err.has_err());
  EXPECT_EQ(memcmp(canary, expected_canary, sizeof(canary)), 0);

  // Address 0 when load_address is non-zero.
  err = elf_memory_region.ReadBytes(0, 1, canary);
  EXPECT_TRUE(err.has_err());
  EXPECT_EQ(memcmp(canary, expected_canary, sizeof(canary)), 0);

  // Address spanning across the load_address boundary.
  err = elf_memory_region.ReadBytes(kLoadAddress - 4, 8, canary);
  EXPECT_TRUE(err.has_err());
  EXPECT_EQ(memcmp(canary, expected_canary, sizeof(canary)), 0);
}

TEST(ElfMemoryRegion, ReadBytesAtDecompressedSectionEndBoundarySucceeds) {
  constexpr uint64_t kLoadAddress = 0xdeadbeef;

  auto elflib = elflib::ElfLib::Create(GetTestElfFile());
  ElfMemoryRegion elf_memory_region(kLoadAddress, GetTestElfFile());

  auto info = GetCompressedSectionInfo(elflib.get(), ".debug_info");
  ASSERT_TRUE(info.has_value());

  // Start reading at the section offset before checking its bounds.
  uint8_t warmup_buf[16];
  auto err =
      elf_memory_region.ReadBytes(kLoadAddress + info->file_offset, sizeof(warmup_buf), warmup_buf);
  ASSERT_TRUE(err.ok()) << err.msg();

  // Read a chunk that starts within the section and ends exactly at the decompressed section
  // boundary.
  constexpr uint64_t kRelativeOffset = 0x10;
  ASSERT_GT(info->decompressed_size, kRelativeOffset);
  const uint64_t exact_fit_size = info->decompressed_size - kRelativeOffset;
  std::vector<uint8_t> buf(exact_fit_size);
  err = elf_memory_region.ReadBytes(kLoadAddress + info->file_offset + kRelativeOffset,
                                    exact_fit_size, buf.data());
  EXPECT_TRUE(err.ok()) << err.msg();

  // Read the full decompressed section from start to end.
  buf.resize(info->decompressed_size);
  err = elf_memory_region.ReadBytes(kLoadAddress + info->file_offset, info->decompressed_size,
                                    buf.data());
  EXPECT_TRUE(err.ok()) << err.msg();
}

TEST(ElfMemoryRegion, ReadBytesPastDecompressedSectionEndBoundaryReturnsError) {
  constexpr uint64_t kLoadAddress = 0xdeadbeef;

  auto elflib = elflib::ElfLib::Create(GetTestElfFile());
  ElfMemoryRegion elf_memory_region(kLoadAddress, GetTestElfFile());

  auto info = GetCompressedSectionInfo(elflib.get(), ".debug_info");
  ASSERT_TRUE(info.has_value());

  // Start reading at the section offset before checking its bounds.
  uint8_t warmup_buf[16];
  auto err =
      elf_memory_region.ReadBytes(kLoadAddress + info->file_offset, sizeof(warmup_buf), warmup_buf);
  ASSERT_TRUE(err.ok()) << err.msg();

  uint8_t canary[32];
  memset(canary, 0xaa, sizeof(canary));
  uint8_t expected_canary[32];
  memset(expected_canary, 0xaa, sizeof(expected_canary));

  // Requesting 1 byte past the end of the decompressed section from offset 0 must fail.
  err = elf_memory_region.ReadBytes(kLoadAddress + info->file_offset, info->decompressed_size + 1,
                                    canary);
  EXPECT_TRUE(err.has_err());
  EXPECT_EQ(memcmp(canary, expected_canary, sizeof(canary)), 0);

  // Requesting 1 byte past the end of the decompressed section from non-zero offset must fail.
  constexpr uint64_t kRelativeOffset = 0x10;
  ASSERT_GT(info->decompressed_size, kRelativeOffset);
  const uint64_t over_read_size = (info->decompressed_size - kRelativeOffset) + 1;
  err = elf_memory_region.ReadBytes(kLoadAddress + info->file_offset + kRelativeOffset,
                                    over_read_size, canary);
  EXPECT_TRUE(err.has_err());
  EXPECT_EQ(memcmp(canary, expected_canary, sizeof(canary)), 0);

  // Requesting 16 bytes past the end of the decompressed section from non-zero offset must fail.
  const uint64_t large_over_read_size = (info->decompressed_size - kRelativeOffset) + 16;
  err = elf_memory_region.ReadBytes(kLoadAddress + info->file_offset + kRelativeOffset,
                                    large_over_read_size, canary);
  EXPECT_TRUE(err.has_err());
  EXPECT_EQ(memcmp(canary, expected_canary, sizeof(canary)), 0);
}

TEST(ElfMemoryRegion, ReadBytesDecompressedSectionWithMaxUint64SizeReturnsError) {
  constexpr uint64_t kLoadAddress = 0xdeadbeef;

  auto elflib = elflib::ElfLib::Create(GetTestElfFile());
  ElfMemoryRegion elf_memory_region(kLoadAddress, GetTestElfFile());

  auto info = GetCompressedSectionInfo(elflib.get(), ".debug_info");
  ASSERT_TRUE(info.has_value());

  // Start reading at the section offset before reading its interior.
  constexpr size_t kBufferSize = 128;
  uint8_t buf[kBufferSize];
  auto err = elf_memory_region.ReadBytes(kLoadAddress + info->file_offset, kBufferSize, buf);
  ASSERT_TRUE(err.ok()) << err.msg();

  uint8_t canary[32];
  memset(canary, 0xaa, sizeof(canary));
  uint8_t expected_canary[32];
  memset(expected_canary, 0xaa, sizeof(expected_canary));

  // Requesting maximum uint64_t size from the start of the decompressed section must fail.
  err = elf_memory_region.ReadBytes(kLoadAddress + info->file_offset,
                                    std::numeric_limits<uint64_t>::max(), canary);
  EXPECT_TRUE(err.has_err());
  EXPECT_EQ(memcmp(canary, expected_canary, sizeof(canary)), 0);
}

TEST(ElfMemoryRegion, ReadBytesDecompressedSectionNearMaxUint64BoundaryReturnsError) {
  constexpr uint64_t kLoadAddress = 0xdeadbeef;

  auto elflib = elflib::ElfLib::Create(GetTestElfFile());
  ElfMemoryRegion elf_memory_region(kLoadAddress, GetTestElfFile());

  auto info = GetCompressedSectionInfo(elflib.get(), ".debug_info");
  ASSERT_TRUE(info.has_value());

  // Start reading at the section offset before reading its interior.
  constexpr size_t kBufferSize = 128;
  uint8_t buf[kBufferSize];
  auto err = elf_memory_region.ReadBytes(kLoadAddress + info->file_offset, kBufferSize, buf);
  ASSERT_TRUE(err.ok()) << err.msg();

  uint8_t canary[32];
  memset(canary, 0xaa, sizeof(canary));
  uint8_t expected_canary[32];
  memset(expected_canary, 0xaa, sizeof(expected_canary));

  // Section-relative offset where relative offset and size wrap to 0.
  constexpr uint64_t kRelativeOffset = 0x20;
  const uint64_t file_offset = info->file_offset + kRelativeOffset;
  const uint64_t wrap_to_zero_size = std::numeric_limits<uint64_t>::max() - kRelativeOffset + 1;

  err = elf_memory_region.ReadBytes(kLoadAddress + file_offset, wrap_to_zero_size, canary);
  EXPECT_TRUE(err.has_err());
  EXPECT_EQ(memcmp(canary, expected_canary, sizeof(canary)), 0);

  // Section-relative offset where relative offset and size equal maximum uint64_t.
  const uint64_t max_boundary_size = std::numeric_limits<uint64_t>::max() - kRelativeOffset;

  err = elf_memory_region.ReadBytes(kLoadAddress + file_offset, max_boundary_size, canary);
  EXPECT_TRUE(err.has_err());
  EXPECT_EQ(memcmp(canary, expected_canary, sizeof(canary)), 0);

  // Address arithmetic overflow where address and size wrap around uint64_t.
  constexpr uint64_t kNearMaxAddr = std::numeric_limits<uint64_t>::max() - 0x10;
  constexpr uint64_t kOverflowSpan = 0x20;

  err = elf_memory_region.ReadBytes(kNearMaxAddr, kOverflowSpan, canary);
  EXPECT_TRUE(err.has_err());
  EXPECT_EQ(memcmp(canary, expected_canary, sizeof(canary)), 0);

  ElfMemoryRegion near_max_region(kNearMaxAddr, GetTestElfFile());
  err = near_max_region.ReadBytes(kNearMaxAddr, kOverflowSpan, canary);
  EXPECT_TRUE(err.has_err());
  EXPECT_EQ(memcmp(canary, expected_canary, sizeof(canary)), 0);
}

}  // namespace

}  // namespace zxdb
