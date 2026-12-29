// Copyright 2026 Brett Wilson. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/lib/elflib/elflib.h"

#include <sys/stat.h>
#include <zlib.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <thread>

#include <gtest/gtest.h>

#include "src/lib/elflib/elflib_test_support.h"
#include "src/lib/elflib/mapped_file.h"
#include "src/lib/files/file.h"
#include "src/lib/files/scoped_temp_dir.h"

namespace elflib {
namespace {

constexpr uint8_t kPayload[] = {1, 2, 3};

std::unique_ptr<ElfLib> OpenTestElf(const std::string& bytes) {
  return ElfLib::Create(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
}

template <typename Chdr>
std::vector<uint8_t> ZlibSection(Chdr header) {
  std::vector<uint8_t> bytes(sizeof(header) + compressBound(sizeof(kPayload)));
  std::memcpy(bytes.data(), &header, sizeof(header));
  uLongf size = bytes.size() - sizeof(header);
  EXPECT_EQ(Z_OK, compress(bytes.data() + sizeof(header), &size, kPayload, sizeof(kPayload)));
  bytes.resize(sizeof(header) + size);
  return bytes;
}

TEST(ElfLib, GetSegmentDataBounds) {
  auto bytes = test::MakeElf({});
  auto reader = OpenTestElf(bytes);
  ASSERT_TRUE(reader);
  ASSERT_TRUE(reader->GetSegmentHeaders().empty());
  for (size_t index : {0u, 1u}) {
    auto segment = reader->GetSegmentData(index);
    EXPECT_EQ(nullptr, segment.ptr);
    EXPECT_EQ(0u, segment.size);
  }
}

TEST(ElfLib, FindAndReadUncompressedSection) {
  // The fixture puts .sample first after the ELF null section.
  auto elf = test::MakeElf({{".sample", kPayload}});
  auto reader = OpenTestElf(elf);
  ASSERT_TRUE(reader);
  EXPECT_EQ(".sample", reader->GetSectionName(1));
  EXPECT_TRUE(reader->GetSectionName(999).empty());
  EXPECT_EQ(1u, reader->FindSection(".sample"));
  EXPECT_FALSE(reader->FindSection(".missing"));

  auto section = reader->ReadSection(1);
  ASSERT_TRUE(section.is_ok());
  EXPECT_EQ(sizeof(kPayload), section.value().size());
  // The fixture stores this section immediately after the ELF header.
  EXPECT_EQ(reinterpret_cast<const uint8_t*>(elf.data()) + sizeof(Elf64_Ehdr),
            section.value().data());
  EXPECT_TRUE(reader->ReadSection(999).is_error());
}

TEST(ElfLib, GNUDebuglink) {
  // The GNU format pads the NUL-terminated name to four bytes, then stores a four-byte CRC.
  const uint8_t valid[] = {'a', '.', 'd', 'b', 'g', 0, 0, 0, 1, 2, 3, 4};
  auto elf = test::MakeElf({{".gnu_debuglink", valid}});
  EXPECT_EQ("a.dbg", OpenTestElf(elf)->GetGNUDebuglink());

  elf = test::MakeElf({});
  EXPECT_FALSE(OpenTestElf(elf)->GetGNUDebuglink());

  const uint8_t empty_name[8] = {};
  const uint8_t unterminated[] = {'n', 'a', 'm', 'e', 0, 0, 0, 0};
  const uint8_t path[] = {'/', 'a', 0, 0, 1, 2, 3, 4};
  const std::span<const uint8_t> malformed[] = {
      std::span(valid).first(8),   // Missing CRC.
      std::span(valid).first(11),  // Truncated CRC.
      empty_name,
      unterminated,
      path,
  };
  for (auto bytes : malformed) {
    elf = test::MakeElf({{".gnu_debuglink", bytes}});
    EXPECT_FALSE(OpenTestElf(elf)->GetGNUDebuglink());
  }
}

TEST(ElfLib, ReadsZlibFromElf32AndElf64) {
  // ELF defines a distinct compression header for each class. Both encode the same payload.
  auto check = []<typename Ehdr, typename Chdr>() {
    auto compressed = ZlibSection(
        Chdr{.ch_type = ELFCOMPRESS_ZLIB, .ch_size = sizeof(kPayload), .ch_addralign = 1});
    auto elf = test::MakeElf<Ehdr>({{".sample", compressed, SHT_PROGBITS, SHF_COMPRESSED}});
    auto reader = OpenTestElf(elf);
    ASSERT_TRUE(reader);
    auto section = reader->ReadSection(1);
    ASSERT_TRUE(section.is_ok()) << section.error_value();
    EXPECT_TRUE(std::ranges::equal(kPayload, section.value()));
  };
  check.operator()<Elf32_Ehdr, Elf32_Chdr>();
  check.operator()<Elf64_Ehdr, Elf64_Chdr>();
}

TEST(ElfLib, ExtendedSectionNumbering) {
  // ELF uses section zero's sh_size for e_shnum == 0 and sh_link for SHN_XINDEX.
  auto elf = test::MakeElf({{".debug_info", kPayload}}, true);
  auto reader = OpenTestElf(elf);
  ASSERT_TRUE(reader);
  EXPECT_EQ(0u, reader->GetEhdr()->e_shnum);
  EXPECT_EQ(SHN_XINDEX, reader->GetEhdr()->e_shstrndx);
  EXPECT_EQ(3u, reader->GetSectionHeaders().size());
  EXPECT_EQ(1u, reader->FindSection(".debug_info"));
  EXPECT_TRUE(reader->ProbeHasDebugInfo());
  EXPECT_FALSE(reader->ProbeHasProgramBits());
}

TEST(ElfLib, TruncatedExtendedSectionTable) {
  // The extended count still includes the final header after its last byte is removed.
  auto elf = test::MakeElf({{".sample", kPayload}}, true);
  elf.pop_back();
  auto reader = ElfLib::Create(
      [&elf](uint64_t offset, std::vector<uint8_t>* bytes) {
        // A failed extent check must keep later reads from requesting the whole table.
        EXPECT_LE(bytes->size(), sizeof(Elf64_Shdr));
        if (offset > elf.size() || bytes->size() > elf.size() - offset)
          return false;
        std::memcpy(bytes->data(), elf.data() + offset, bytes->size());
        return true;
      },
      0, ElfLib::AddressMode::kFile);
  ASSERT_TRUE(reader);
  EXPECT_TRUE(reader->GetSectionHeaders().empty());
  EXPECT_TRUE(reader->GetSectionHeaders().empty());
}

TEST(ElfLib, ReadSectionCompressionErrors) {
  const uint8_t truncated[] = {ELFCOMPRESS_ZLIB};  // Shorter than an Elf64_Chdr.
  // The stream produces three bytes. ELF requires ch_size to match that size.
  auto wrong_size = ZlibSection(
      Elf64_Chdr{.ch_type = ELFCOMPRESS_ZLIB, .ch_size = sizeof(kPayload) + 1, .ch_addralign = 1});
  auto elf = test::MakeElf({{".truncated", truncated, SHT_PROGBITS, SHF_COMPRESSED},
                            {".wrong_size", wrong_size, SHT_PROGBITS, SHF_COMPRESSED}});
  auto reader = OpenTestElf(elf);
  ASSERT_TRUE(reader);
  auto bad_header = reader->ReadSection(1);
  ASSERT_TRUE(bad_header.is_error());
  EXPECT_STREQ("truncated ELF compression header", bad_header.error_value());
  auto bad_size = reader->ReadSection(2);
  ASSERT_TRUE(bad_size.is_error());
  EXPECT_STREQ("decompressed size differs from the section header size", bad_size.error_value());
}

TEST(MappedFile, ShareUntilLastReaderCloses) {
  files::ScopedTempDir dir;
  std::string path;
  ASSERT_TRUE(dir.NewTempFileWithData(test::MakeElf({{".sample", kPayload}}), &path));
  auto alias = std::filesystem::path(dir.path()) / "alias";
  std::filesystem::create_hard_link(path, alias);

  std::weak_ptr<const MappedFile> previous;
  {
    std::unique_ptr<ElfLib> reader;
    std::thread worker([&] { reader = ElfLib::Create(path); });
    auto file = MappedFile::Open(alias);
    worker.join();
    ASSERT_TRUE(reader);
    ASSERT_TRUE(file.is_ok());
    ASSERT_EQ(file.value(), reader->mapped_file());
    previous = file.value();
    file.value().reset();

    auto section = reader->ReadSection(1);
    ASSERT_TRUE(section.is_ok());
    EXPECT_EQ(section.value().data(), reader->mapped_file()->bytes().data() + sizeof(Elf64_Ehdr));
    EXPECT_TRUE(std::ranges::equal(kPayload, section.value()));
  }
  EXPECT_TRUE(previous.expired());
  auto reopened = MappedFile::Open(path);
  ASSERT_TRUE(reopened.is_ok());
  EXPECT_TRUE(previous.owner_before(reopened.value()) || reopened.value().owner_before(previous));
}

TEST(MappedFile, RewriteInPlace) {
  files::ScopedTempDir dir;
  std::string path;
  ASSERT_TRUE(dir.NewTempFileWithData("A", &path));
  struct stat before;
  ASSERT_EQ(0, stat(path.c_str(), &before));
  auto old = MappedFile::Open(path);
  ASSERT_TRUE(old.is_ok());

  auto mtime = std::filesystem::last_write_time(path) + std::chrono::seconds(1);
  ASSERT_TRUE(files::WriteFile(path, "AB"));
  std::filesystem::last_write_time(path, mtime);
  struct stat after;
  ASSERT_EQ(0, stat(path.c_str(), &after));
  ASSERT_EQ(before.st_dev, after.st_dev);
  ASSERT_EQ(before.st_ino, after.st_ino);

  auto current = MappedFile::Open(path);
  ASSERT_TRUE(current.is_ok());
  EXPECT_NE(old.value()->bytes().data(), current.value()->bytes().data());
  ASSERT_EQ(2u, current.value()->bytes().size());
  EXPECT_EQ('B', current.value()->bytes().back());
  ASSERT_EQ(1u, old.value()->bytes().size());
  EXPECT_EQ('A', old.value()->bytes().front());

  // Keep the inode and modification time so only the file size distinguishes the mapping.
  std::filesystem::resize_file(path, 1);
  std::filesystem::last_write_time(path, mtime);
  auto shorter = MappedFile::Open(path);
  ASSERT_TRUE(shorter.is_ok());
  EXPECT_NE(current.value(), shorter.value());
  ASSERT_EQ(1u, shorter.value()->bytes().size());
  EXPECT_EQ('A', shorter.value()->bytes().front());
}

TEST(MappedFile, ReplacementAtSamePath) {
  files::ScopedTempDir dir;
  std::string path, replacement;
  ASSERT_TRUE(dir.NewTempFileWithData("A", &path));
  ASSERT_TRUE(dir.NewTempFileWithData("B", &replacement));
  auto old = MappedFile::Open(path);
  ASSERT_TRUE(old.is_ok());
  std::filesystem::rename(replacement, path);
  auto current = MappedFile::Open(path);
  ASSERT_TRUE(current.is_ok());
  EXPECT_NE(old.value(), current.value());
  EXPECT_EQ('A', old.value()->bytes().front());
  EXPECT_EQ('B', current.value()->bytes().front());
}

TEST(ElfLib, MappedLoaderRejectsNonNativeByteOrder) {
  // ELF's EI_DATA identifies big-endian encoding, which the host loader rejects.
  auto elf = test::MakeElf({});
  elf[EI_DATA] = ELFDATA2MSB;
  files::ScopedTempDir temp_dir;
  std::string path;
  ASSERT_TRUE(temp_dir.NewTempFileWithData(elf, &path));
  EXPECT_TRUE(ElfLib::CreateMapped(path).is_error());
}

}  // namespace
}  // namespace elflib
