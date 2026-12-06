// Copyright 2025 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/client/elf_memory_region.h"

#include <fcntl.h>

#include <algorithm>

#include "src/developer/debug/zxdb/client/file_memory_region.h"
#include "src/developer/debug/zxdb/common/checked_math.h"
#include "src/lib/elflib/elflib.h"
#include "src/lib/elflib/mapped_file.h"

namespace zxdb {

ElfMemoryRegion::ElfMemoryRegion(uint64_t load_address, const std::string& path,
                                 bool linux_image_base)
    : load_address_(load_address) {
  auto fd = std::make_shared<fbl::unique_fd>(open(path.c_str(), O_RDONLY | O_CLOEXEC));
  if (!fd->is_valid())
    return;
  // Parse the same inode that later preads will use, even if the path is replaced.
  auto mapping = elflib::MappedFile::Open(fd->get());
  if (mapping.is_error())
    return;
  auto elf = elflib::ElfLib::Create(mapping.value());
  if (!elf)
    return;
  fd_ = std::move(fd);
  file_size_ = mapping.value()->bytes().size();
  segment_headers_ = elf->GetSegmentHeaders();
  // Crashpad's BaseOfImage is the runtime address of the first PT_LOAD. zxdb
  // relocates ELF virtual addresses by the load bias (zero for a typical ET_EXEC).
  if (linux_image_base) {
    auto first = std::ranges::find(segment_headers_, PT_LOAD, &Elf64_Phdr::p_type);
    if (first != segment_headers_.end())
      load_address_ -= first->p_vaddr;
  }
  const auto& ehdr = *elf->GetEhdr();
  const auto& sections = elf->GetSectionHeaders();
  AddressRanges::RangeVector raw;
  auto add_raw = [&](uint64_t offset, uint64_t size) {
    if (auto end = CheckedAdd(offset, size); end && size)
      raw.emplace_back(offset, *end);
  };
  add_raw(0, ehdr.e_ehsize);
  add_raw(ehdr.e_phoff, segment_headers_.size() * ehdr.e_phentsize);
  add_raw(ehdr.e_shoff, sections.size() * ehdr.e_shentsize);
  for (const auto& segment : segment_headers_)
    add_raw(segment.p_offset, segment.p_filesz);
  for (size_t i = 0; i < sections.size(); ++i) {
    const auto& hdr = sections[i];
    if (hdr.sh_type == SHT_NULL || hdr.sh_type == SHT_NOBITS)
      continue;
    if (!(hdr.sh_flags & SHF_COMPRESSED)) {
      add_raw(hdr.sh_offset, hdr.sh_size);
      continue;
    }
    auto end = CheckedAdd(hdr.sh_offset, hdr.sh_size);
    if (!end)
      continue;
    auto& section = compressed_.emplace_back();
    section.name = elf->GetSectionName(i);
    section.file_range = AddressRange(hdr.sh_offset, *end);
    // .eh_frame can encode addresses relative to the linked position of each field.
    auto begin =
        CheckedAdd(load_address_, section.name == ".eh_frame" ? hdr.sh_addr : hdr.sh_offset);
    section.begin = begin.value_or(0);
    auto data = elf->ReadCompressedSection(hdr);
    if (begin && data.is_ok() && CheckedAdd(*begin, data->size()))
      section.bytes = std::move(data).value();
  }
  raw_ranges_ = AddressRanges(AddressRanges::kNonCanonical, std::move(raw));
}

std::optional<unwinder::Memory::Section> ElfMemoryRegion::GetDecompressedSection(
    std::string_view name) {
  auto it = std::ranges::find(compressed_, name, &CompressedSection::name);
  if (it == compressed_.end())
    return std::nullopt;
  return Section{&*it, it->begin, it->begin + it->bytes.size()};
}

unwinder::Error ElfMemoryRegion::CompressedSection::ReadBytes(uint64_t addr, uint64_t size,
                                                              void* dst) {
  if (addr < begin)
    return unwinder::Error("Read before section.");
  return ReadFromOffset(addr - begin, size, dst);
}

unwinder::Error ElfMemoryRegion::CompressedSection::ReadFromOffset(uint64_t offset, uint64_t size,
                                                                   void* dst) const {
  if (offset > bytes.size() || size > bytes.size() - offset)
    return unwinder::Error("Read outside decompressed section.");
  if (size)
    memcpy(dst, bytes.data() + offset, size);
  return unwinder::Success();
}

unwinder::Error ElfMemoryRegion::ReadBytes(uint64_t addr, uint64_t size, void* dst) {
  if (!fd_ || addr < load_address_ || !CheckedAdd(addr, size))
    return unwinder::Error("Invalid file address.");
  uint64_t offset = addr - load_address_;
  if (!raw_ranges_.InRange(offset)) {
    // File-offset reads can continue into the next compressed section's disk range.
    // A named section view disambiguates overlapping ranges for the unwinder.
    if (last_section_) {
      const auto& last = compressed_[*last_section_];
      if (offset >= last.file_range.begin() && offset - last.file_range.begin() < last.bytes.size())
        return last.ReadFromOffset(offset - last.file_range.begin(), size, dst);
    }
    for (size_t i = 0; i < compressed_.size(); ++i) {
      const auto& section = compressed_[i];
      if (section.file_range.InRange(offset)) {
        last_section_ = i;
        return section.ReadFromOffset(offset - section.file_range.begin(), size, dst);
      }
    }
  }
  if (offset > file_size_ || size > file_size_ - offset)
    return unwinder::Error("Read outside file.");
  return ReadFileRange(fd_->get(), offset, size, dst);
}

}  // namespace zxdb
