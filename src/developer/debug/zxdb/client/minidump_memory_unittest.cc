// Copyright 2021 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/client/minidump_memory.h"

#include <string.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "lib/syslog/cpp/macros.h"
#include "src/developer/debug/zxdb/common/host_util.h"
#include "src/lib/elflib/elflib.h"
#include "src/lib/files/scoped_temp_dir.h"
#include "src/lib/unwinder/error.h"
#include "third_party/crashpad/src/snapshot/test/test_module_snapshot.h"
#include "third_party/crashpad/src/util/file/file_reader.h"

namespace zxdb {

namespace {

class MockMemoryRegion : public MinidumpMemory::Region {
 public:
  MockMemoryRegion(uint64_t load_address, std::vector<uint8_t> data)
      : load_address_(load_address), data_(std::move(data)) {}
  unwinder::Error ReadBytes(uint64_t addr, uint64_t size, void* dst) override {
    FX_CHECK(addr >= load_address_);
    FX_CHECK(addr + size <= load_address_ + data_.size());

    memcpy(dst, data_.data() + (addr - load_address_), size);
    return unwinder::Success();
  }

 private:
  uint64_t load_address_;
  std::vector<uint8_t> data_;
};

TEST(MinidumpMemory, ReadMemoryBlocks) {
  MinidumpMemory memory({
      {0x1000, 0x1100,
       std::make_shared<MockMemoryRegion>(0x1000, std::vector<uint8_t>(0x100, 0xCC))},
      {0x2000, 0x2100,
       std::make_shared<MockMemoryRegion>(0x2000, std::vector<uint8_t>(0x100, 0xCC))},
  });

  // Read empty.
  auto res = memory.ReadMemoryBlocks(0x1000, 0);
  ASSERT_EQ(0u, res.size());
  res = memory.ReadMemoryBlocks(0x0200, 0);
  ASSERT_EQ(0u, res.size());

  // Read valid region.
  res = memory.ReadMemoryBlocks(0x1000, 0x10);
  ASSERT_EQ(1u, res.size());
  ASSERT_EQ(0x1000u, res[0].address);
  ASSERT_EQ(0x10u, res[0].size);
  ASSERT_EQ(true, res[0].valid);
  ASSERT_EQ(0x10u, res[0].data.size());

  // Read invalid region.
  res = memory.ReadMemoryBlocks(0x0200, 0x10);
  ASSERT_EQ(1u, res.size());
  ASSERT_EQ(0x0200u, res[0].address);
  ASSERT_EQ(0x10u, res[0].size);
  ASSERT_EQ(false, res[0].valid);
  ASSERT_EQ(0u, res[0].data.size());

  // Read invalid region.
  res = memory.ReadMemoryBlocks(0x0200, 0x10);
  ASSERT_EQ(1u, res.size());
  ASSERT_EQ(0x0200u, res[0].address);
  ASSERT_EQ(0x10u, res[0].size);
  ASSERT_EQ(false, res[0].valid);
  ASSERT_EQ(0u, res[0].data.size());

  // Read invalid region + valid region.
  res = memory.ReadMemoryBlocks(0x0FF0, 0x20);
  ASSERT_EQ(2u, res.size());
  ASSERT_EQ(0x0FF0u, res[0].address);
  ASSERT_EQ(0x10u, res[0].size);
  ASSERT_EQ(false, res[0].valid);
  ASSERT_EQ(0x1000u, res[1].address);
  ASSERT_EQ(0x10u, res[1].size);
  ASSERT_EQ(true, res[1].valid);

  // Read one valid region + one invalid region.
  res = memory.ReadMemoryBlocks(0x10F0, 0x20);
  ASSERT_EQ(2u, res.size());
  ASSERT_EQ(0x10F0u, res[0].address);
  ASSERT_EQ(0x10u, res[0].size);
  ASSERT_EQ(true, res[0].valid);
  ASSERT_EQ(0x1100u, res[1].address);
  ASSERT_EQ(0x10u, res[1].size);
  ASSERT_EQ(false, res[1].valid);

  // Read invalid region + valid region + invalid region.
  res = memory.ReadMemoryBlocks(0x1FF0, 0x120);
  ASSERT_EQ(3u, res.size());
  ASSERT_EQ(0x1FF0u, res[0].address);
  ASSERT_EQ(0x10u, res[0].size);
  ASSERT_EQ(false, res[0].valid);
  ASSERT_EQ(0x2000u, res[1].address);
  ASSERT_EQ(0x100u, res[1].size);
  ASSERT_EQ(true, res[1].valid);
  ASSERT_EQ(0x2100u, res[2].address);
  ASSERT_EQ(0x10u, res[2].size);
  ASSERT_EQ(false, res[2].valid);

  // Read valid region + invalid region + valid region.
  res = memory.ReadMemoryBlocks(0x1000, 0x1100);
  ASSERT_EQ(3u, res.size());
  ASSERT_EQ(0x1000u, res[0].address);
  ASSERT_EQ(0x100u, res[0].size);
  ASSERT_EQ(true, res[0].valid);
  ASSERT_EQ(0x1100u, res[1].address);
  ASSERT_EQ(0xF00u, res[1].size);
  ASSERT_EQ(false, res[1].valid);
  ASSERT_EQ(0x2000u, res[2].address);
  ASSERT_EQ(0x100u, res[2].size);
  ASSERT_EQ(true, res[2].valid);
}

class MinidumpModuleMemory : public testing::Test {
 protected:
  void SetUp() override {
    auto data = std::filesystem::path(GetSelfPath()).parent_path() / "test_data/zxdb";
    ASSERT_TRUE(reader_.Open(base::FilePath(data / "test_example_minidump_new_cvrecord.dmp")));
    ASSERT_TRUE(snapshot_.Initialize(&reader_));
    auto mod = snapshot_.Modules().front();
    base_ = mod->Address();
    path_ = std::filesystem::path(dir_.path()) / "module.so";
    std::filesystem::copy_file(data / "elf_sections/unwind-zlib.so", path_);
    BuildIDIndex index;
    index.AddBuildIDMappingForTest(MinidumpGetBuildId(*mod), path_);
    memory_ = std::make_unique<MinidumpMemory>(snapshot_, index);
  }

  files::ScopedTempDir dir_;
  std::filesystem::path path_;
  crashpad::FileReader reader_;
  crashpad::ProcessSnapshotMinidump snapshot_;
  uint64_t base_;
  std::unique_ptr<MinidumpMemory> memory_;
};

TEST_F(MinidumpModuleMemory, ExecutableSegment) {
  // readelf -lW places .text at vaddr 0x8000, file offset 0x1000.
  // objdump -d starts with push %rbp, pop %rbp, ret.
  auto blocks = memory_->ReadMemoryBlocks(base_ + 0x8000, 3);
  ASSERT_EQ(1u, blocks.size());
  EXPECT_TRUE(blocks[0].valid);
  EXPECT_EQ((std::vector<uint8_t>{0x55, 0x5d, 0xc3}), blocks[0].data);
  // The executable PT_LOAD has p_filesz 0x12c and p_memsz 0x134.
  blocks = memory_->ReadMemoryBlocks(base_ + 0x812b, 4);
  ASSERT_EQ(1u, blocks.size());
  EXPECT_TRUE(blocks[0].valid);
  EXPECT_EQ((std::vector<uint8_t>{0xc3, 0, 0, 0}), blocks[0].data);
  blocks = memory_->ReadMemoryBlocks(base_ + 0x812c, 8);
  ASSERT_EQ(1u, blocks.size());
  EXPECT_TRUE(blocks[0].valid);
  EXPECT_EQ(std::vector<uint8_t>(8, 0), blocks[0].data);
  EXPECT_EQ(nullptr, memory_->GetMemoryRegion(base_ + 0x8134));
  EXPECT_EQ(nullptr, memory_->GetMemoryRegion(base_ + 0x9f50));  // Writable PT_LOAD.
}

TEST_F(MinidumpModuleMemory, TruncatedSegment) {
  auto region = memory_->GetMemoryRegion(base_);
  ASSERT_TRUE(region);
  uint8_t byte;
  ASSERT_TRUE(region->Read(base_, byte).ok());
  std::filesystem::resize_file(path_, 0);
  EXPECT_TRUE(region->Read(base_, byte).has_err());
}

TEST_F(MinidumpModuleMemory, CompressedFrameSurvivesTruncation) {
  auto modules = memory_->GetUnwinderModules();
  auto module = std::ranges::find(modules, base_, &unwinder::Module::load_address);
  ASSERT_NE(module, modules.end());
  ASSERT_TRUE(module->binary_memory);
  auto elf = elflib::ElfLib::Create(path_);
  ASSERT_TRUE(elf);
  auto section = elf->FindSection(".debug_frame");
  ASSERT_TRUE(section);
  uint64_t offset = elf->GetSectionHeaders()[*section].sh_offset;
  std::weak_ptr mapping = elf->mapped_file();
  elf.reset();
  EXPECT_TRUE(mapping.expired());
  std::filesystem::resize_file(path_, 0);
  // The DWARF32 CIE ID in .debug_frame follows the four-byte length.
  uint32_t cie_id = 0;
  ASSERT_TRUE(module->binary_memory->Read(base_ + offset + 4, cie_id).ok());
  EXPECT_EQ(UINT32_MAX, cie_id);
}

TEST_F(MinidumpModuleMemory, TruncatedUnwindFile) {
  auto modules = memory_->GetUnwinderModules();
  auto module = std::ranges::find(modules, base_, &unwinder::Module::load_address);
  ASSERT_NE(module, modules.end());
  ASSERT_TRUE(module->binary_memory);
  uint8_t byte;
  ASSERT_TRUE(module->binary_memory->Read(base_, byte).ok());
  // Leave EI_CLASS intact but truncate the rest of the identification bytes.
  std::filesystem::resize_file(path_, EI_CLASS + 1);
  uint8_t ident[EI_NIDENT];
  EXPECT_TRUE(module->binary_memory->Read(base_, ident).has_err());
  modules = memory_->GetUnwinderModules();
  module = std::ranges::find(modules, base_, &unwinder::Module::load_address);
  ASSERT_NE(module, modules.end());
  EXPECT_EQ(unwinder::Module::AddressSize::kUnknown, module->size);
}

TEST(MinidumpMemory, ReadBuildId) {
  crashpad::test::TestModuleSnapshot mock_snapshot;
  const std::vector<uint8_t> kBuildId = {0x1, 0x2, 0x3, 0x4, 0x5, 0x6};

  mock_snapshot.SetBuildID(kBuildId);

  std::string build_id_string = MinidumpGetBuildId(mock_snapshot);
  EXPECT_EQ(build_id_string, "010203040506");
}

}  // namespace

}  // namespace zxdb
