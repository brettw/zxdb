// Copyright 2020 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/symbols/dwarf_binary.h"

#include <lib/fit/defer.h>
#include <lib/syslog/cpp/macros.h>

#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <string_view>
#include <unordered_set>

#include "src/developer/debug/shared/logging/logging.h"
#include "src/developer/debug/zxdb/common/checked_math.h"
#include "src/developer/debug/zxdb/common/file_util.h"
#include "src/developer/debug/zxdb/symbols/dwarf/aranges_reader.h"
#include "src/developer/debug/zxdb/symbols/dwarf/data_reader.h"
#include "src/developer/debug/zxdb/symbols/dwarf/range_list_reader.h"
#include "src/developer/debug/zxdb/symbols/symbol_load_diagnostics.h"
#include "src/lib/elflib/elflib.h"

namespace zxdb {

namespace {

// Some system ELF headers don't define the compact relocation section type.
constexpr uint32_t kCompactRelocationSection = 0x40000014;

const UnitContextResult& UnknownUnitContext() {
  static const auto& error = *new UnitContextResult(Err("Unknown DWARF unit."));
  return error;
}

uint64_t ComputeMappedLength(elflib::ElfLib& elf) {
  uint64_t max = 0;
  for (const Elf64_Phdr& header : elf.GetSegmentHeaders()) {
    // Only check segments that are loaded. Some segments contain things like DWARF symbols that
    // won't be loaded. Here we only want the size in-memory to resolve addresses in the program's
    // address space.
    if (header.p_type == PT_LOAD)
      max = std::max(max, header.p_vaddr + header.p_memsz);
  }
  return max;
}

DwarfBinary::ElfTableSymbol MakeElfTableSymbol(const Elf64_Sym& sym) {
  DwarfBinary::ElfTableSymbol result;
  switch (ELF64_ST_TYPE(sym.st_info)) {
    case STT_OBJECT:
      result.type = DwarfBinary::ElfTableSymbol::Type::kObject;
      break;
    case STT_FUNC:
      result.type = DwarfBinary::ElfTableSymbol::Type::kFunction;
      break;
    case STT_TLS:
      result.type = DwarfBinary::ElfTableSymbol::Type::kTls;
      break;
    default:
      break;
  }
  result.is_defined = sym.st_shndx != SHN_UNDEF;
  result.value = sym.st_value;
  result.size = sym.st_size;
  return result;
}

// Merges the "symbols" and "dynamic symbols" into a single map. Returns an empty map if the symbols
// couldn't be loaded.
//
// The ".dynsym" table is normally described as containing a subset of the information (just the
// global symbols) in the ".symtab" section. But in a stripped binary, there will be only a
// ".dynsym" section. To handle all the cases, this merges both tables. If a name is the same, this
// assumes the symbols are the same. The dynamic one will be used in the case of duplicates.
std::map<std::string, DwarfBinary::ElfTableSymbol> GetMergedElfSymbols(elflib::ElfLib& elf) {
  std::map<std::string, DwarfBinary::ElfTableSymbol> result;

  // A later symbol replaces an earlier symbol with the same name, in a table and between the
  // tables. Thus the dynamic symbols, which are visited last, take precedence.
  auto add_symbol = [&result](std::string name, const Elf64_Sym& symbol) {
    result.insert_or_assign(std::move(name), MakeElfTableSymbol(symbol));
  };
  elf.VisitAllSymbols(add_symbol);
  elf.VisitAllDynamicSymbols(add_symbol);

  return result;
}

// GNU compression changes the prefix but preserves the DWARF section kind.
std::optional<std::string_view> DwarfSectionKind(std::string_view name) {
  if (name.starts_with(".debug_"))
    return name.substr(std::string_view(".debug_").size());
  if (name.starts_with(".zdebug_"))
    return name.substr(std::string_view(".zdebug_").size());
  return std::nullopt;
}

// Reject repeated DWARF sections and find the lowest executable section address. Separate debug
// files preserve section addresses and flags.
ErrOr<uint64_t> InspectElfSections(elflib::ElfLib& elf, const std::string& path) {
  std::optional<uint64_t> first;
  std::unordered_set<std::string_view> dwarf_sections;
  const auto& headers = elf.GetSectionHeaders();
  for (size_t i = 0; i < headers.size(); ++i) {
    const auto& section = headers[i];
    if (section.sh_flags & SHF_EXECINSTR)
      first = std::min(first.value_or(std::numeric_limits<uint64_t>::max()), section.sh_addr);

    auto kind = DwarfSectionKind(elf.GetSectionName(i));
    if (kind && !dwarf_sections.insert(*kind).second) {
      return Err(
          "The object \"%s\" has more than one .debug_%s section. "
          "This usually means a relocatable (.o) file. Link it first. "
          "zxdb reads linked executables, shared libraries, and their separate debug files.",
          path.c_str(), std::string(*kind).c_str());
    }
  }

  if (elf.GetEhdr()->e_type == ET_REL) {
    // Split DWARF files can be ET_REL. Reject sections that would need debug relocations.
    for (const auto& section : headers) {
      if (section.sh_size && (section.sh_type == SHT_REL || section.sh_type == SHT_RELA ||
                              section.sh_type == kCompactRelocationSection)) {
        auto target = elf.GetSectionName(section.sh_info);
        if (DwarfSectionKind(target)) {
          return Err("The object \"%s\" has relocations for %s. Link it first.", path.c_str(),
                     std::string(target).c_str());
        }
      }
    }
  }
  return first.value_or(0);
}

}  // namespace

DwarfSections DwarfBinary::ReadDwarfSections() const {
  auto read = [this](std::string_view name) -> std::span<const uint8_t> {
    auto index = object_->FindSection(name);
    if (!index)
      return {};
    auto section = object_->ReadSection(*index);
    if (section.is_error()) {
      ReportProblem(std::string(name) + ": " + section.error_value());
      return {};
    }
    return section.value();
  };

  // As in LLDB's ObjectFileELF, only sections with SHF_COMPRESSED are decompressed. Legacy GNU
  // .zdebug_* names still participate in the duplicate check but provide no DWARF bytes.
  return {
      .info = read(".debug_info"),
      .abbrev = read(".debug_abbrev"),
      .str = read(".debug_str"),
      .str_offsets = read(".debug_str_offsets"),
      .line = read(".debug_line"),
      .line_str = read(".debug_line_str"),
      .addr = read(".debug_addr"),
      .ranges = read(".debug_ranges"),
      .rnglists = read(".debug_rnglists"),
      .loc = read(".debug_loc"),
      .loclists = read(".debug_loclists"),
      .aranges = read(".debug_aranges"),
      .names = read(".debug_names"),
      .types = read(".debug_types"),
      .info_dwo = read(".debug_info.dwo"),
      .abbrev_dwo = read(".debug_abbrev.dwo"),
      .str_dwo = read(".debug_str.dwo"),
      .str_offsets_dwo = read(".debug_str_offsets.dwo"),
      .line_dwo = read(".debug_line.dwo"),
      .loclists_dwo = read(".debug_loclists.dwo"),
      .rnglists_dwo = read(".debug_rnglists.dwo"),
      .types_dwo = read(".debug_types.dwo"),
      .cu_index = read(".debug_cu_index"),
      .tu_index = read(".debug_tu_index"),
  };
}

// Maps code addresses to compilation units using .debug_aranges and root DIE ranges.
// Omit ranges that start at zero because linkers can leave these behind for discarded code.
class DwarfBinary::DebugAranges {
 public:
  explicit DebugAranges(const DwarfBinary& binary) {
    const auto& sections = binary.GetSections();
    std::unordered_set<uint64_t> parsed_units;

    // Extract aranges from .debug_aranges section first.
    for (uint64_t aranges_offset = 0; aranges_offset < sections.aranges.size();) {
      auto decoded = ArangesSet::Parse(sections.aranges, aranges_offset, sections.endian);
      if (decoded.has_error()) {
        LOGS(Error) << decoded.err().msg();
        break;
      }
      const ArangesSet& set = decoded.value();
      for (uint64_t offset : set.premature_terminators()) {
        LOGS(Warn) << Err("DWARF address range set at offset 0x%" PRIx64
                          " has a premature terminator at offset 0x%" PRIx64,
                          aranges_offset, offset)
                          .msg();
      }
      for (const auto& range : set.ranges()) {
        if (range.begin() != 0)
          ranges_.push_back({range.begin(), range.end(), set.unit_offset()});
      }
      parsed_units.insert(set.unit_offset());
      aranges_offset = set.next_offset();
    }

    // Generate aranges from compile units because .debug_aranges could be incomplete.
    // But we can skip those units that we have parsed.
    for (uint32_t i = 0; i < binary.info_units_.size(); ++i) {
      const auto& header = binary.info_units_[i];
      if (header.is_type_unit())
        continue;
      uint64_t offset = header.offset;
      if (parsed_units.insert(offset).second) {
        auto unit = binary.GetUnitContext(UnitIndex(false, i));
        if (unit.has_error()) {
          LOGS(Error) << unit.err().msg();
          continue;
        }
        auto ranges = RangeListReader::ReadUnitRanges(*unit.value());
        if (ranges.has_error()) {
          LOGS(Error) << ranges.err().msg();
          continue;
        }
        for (const auto& range : ranges.value()) {
          if (range.begin() != 0)
            ranges_.push_back({range.begin(), range.end(), offset});
        }
      }
    }

    std::sort(ranges_.begin(), ranges_.end(),
              [](const Range& first, const Range& second) { return first.begin < second.begin; });
    // Clip overlapping ranges so the lookup can search by end address.
    Range* prev = nullptr;
    for (Range& range : ranges_) {
      if (prev && prev->end > range.begin) {
        // This could happen when the linker resolves the same symbol in different CUs to the same
        // address in the final executable.
        prev->end = range.begin;
      }
      prev = &range;
    }
  }

  std::optional<uint64_t> FindAddress(uint64_t address) const {
    auto it = std::partition_point(ranges_.begin(), ranges_.end(),
                                   [address](const Range& range) { return range.end <= address; });
    // it is the first range that has end > address.
    if (it != ranges_.end() && it->begin <= address) {
      return it->cu_offset;
    }
    return std::nullopt;
  }

 private:
  struct Range {
    uint64_t begin;
    uint64_t end;
    uint64_t cu_offset;
  };
  std::vector<Range> ranges_;
};

DwarfBinary::DwarfBinary(const std::string& name, const std::string& binary_name,
                         const std::string& build_id, ProgramTableSource program_table_source)
    : name_(name),
      binary_name_(binary_name),
      build_id_(build_id),
      program_table_source_(program_table_source),
      weak_factory_(this) {}

DwarfBinary::DwarfBinary(DwarfSections sections) : sections_(sections), weak_factory_(this) {
  InitUnitLists();
}

DwarfBinary::~DwarfBinary() { *unit_binary_ = nullptr; }

const std::string& DwarfBinary::GetName() const { return name_; }

const std::string& DwarfBinary::GetBuildID() const { return build_id_; }

std::time_t DwarfBinary::GetModificationTime() const { return modification_time_; }

const DwarfSymbolFactory* DwarfBinary::GetSymbolFactory() const { return symbol_factory_.get(); }

bool DwarfBinary::HasBinary() const {
  return !binary_name_.empty() || (object_ && object_->ProbeHasProgramBits());
}

std::unique_ptr<DwarfBinary> DwarfBinary::LoadCompanion(const std::string& path,
                                                        fxl::WeakPtr<ModuleSymbols> module) const {
  auto binary = std::make_unique<DwarfBinary>(path, "", "");
#ifndef NDEBUG
  // An individual DWO can load on a worker before the module takes ownership of it.
  binary->module_thread_ = module_thread_;
#endif
  if (auto err = binary->Load(std::move(module), DwarfSymbolFactory::kDWO, load_diagnostics_);
      err.has_error()) {
    ReportProblem(err.msg());
    return nullptr;
  }
  return binary;
}

std::shared_ptr<SymbolLoadDiagnostics> DwarfBinary::CollectLoadDiagnostics() {
  FX_DCHECK(load_diagnostics_.expired());
  auto diagnostics = std::make_shared<SymbolLoadDiagnostics>();
  load_diagnostics_ = diagnostics;
  return diagnostics;
}

#ifndef NDEBUG
fit::deferred_callback DwarfBinary::CheckCacheAccess() const {
  FX_DCHECK(!exclusive_cache_access_.test_and_set(std::memory_order_acquire))
      << "Conflicting DWARF cache access";
  return fit::defer_callback([this] { exclusive_cache_access_.clear(std::memory_order_release); });
}
#endif

void DwarfBinary::ReportProblem(const std::string& message) const {
  std::string problem = name_.empty() ? message : name_ + ": " + message;
  if (auto diagnostics = load_diagnostics_.lock()) {
    diagnostics->Report(std::move(problem));
  } else {
#ifndef NDEBUG
    FX_DCHECK(std::this_thread::get_id() == module_thread_)
        << "Index workers need a live load diagnostics collector";
#endif
    LOGS(Error) << problem;
  }
}

std::string DwarfBinary::FormatLoadError(const std::string& path, const std::string& reason) {
  return "Error loading symbols for \"" + path + "\": " + reason;
}

Err DwarfBinary::Load(fxl::WeakPtr<ModuleSymbols> module, DwarfSymbolFactory::FileType file_type,
                      std::weak_ptr<SymbolLoadDiagnostics> diagnostics) {
  load_diagnostics_ = std::move(diagnostics);
  symbol_factory_ = fxl::MakeRefCounted<DwarfSymbolFactory>(weak_factory_.GetWeakPtr(),
                                                            std::move(module), file_type);

  auto object = elflib::ElfLib::CreateMapped(name_);
  if (object.is_error())
    return Err(FormatLoadError(name_, object.error_value()));
  auto elf = std::move(object).value();
  auto first_code_address = InspectElfSections(*elf, name_);
  if (first_code_address.has_error())
    return first_code_address.err();

  auto load_program_tables = [this](elflib::ElfLib& program) {
    plt_symbols_ = program.GetPLTOffsets();
    elf_symbols_ = GetMergedElfSymbols(program);
    mapped_length_ = ComputeMappedLength(program);
  };
  if (binary_name_ == name_ ||
      (program_table_source_ == ProgramTableSource::kSymbolFileIfHasProgramBits &&
       elf->ProbeHasProgramBits())) {
    load_program_tables(*elf);
  } else if (!binary_name_.empty()) {
    auto binary = elflib::ElfLib::CreateMapped(binary_name_);
    if (binary.is_ok())
      load_program_tables(*binary.value());
    else
      ReportProblem("Can't read program file " + binary_name_ + ": " + binary.error_value());
  }

  modification_time_ = GetFileModificationTime(name_);
  first_code_address_ = first_code_address.value();
  object_ = std::move(elf);
  sections_ = ReadDwarfSections();
  debug_names_ = DebugNamesReader::Parse(sections_);
  if (debug_names_->error().has_error())
    ReportProblem(debug_names_->error().msg());
  InitUnitLists();
  return Err();
}

void DwarfBinary::InitUnitLists() {
  auto parse_units = [this](auto bytes, UnitSection kind, const char* name) {
    auto list = UnitList::Parse(bytes, sections_.endian, kind);
    if (list.error().has_error())
      ReportProblem(std::string(name) + ": " + list.error().msg());
    return list;
  };
  info_units_ = parse_units(sections_.info, UnitSection::kInfo, ".debug_info");
  types_units_ = parse_units(sections_.types, UnitSection::kTypes, ".debug_types");
  info_dwo_units_ = parse_units(sections_.info_dwo, UnitSection::kInfo, ".debug_info.dwo");
  types_dwo_units_ = parse_units(sections_.types_dwo, UnitSection::kTypes, ".debug_types.dwo");
  InitPackageUnits();
  for (bool is_dwo : {false, true}) {
    uint32_t count = is_dwo ? GetDWOUnitCount() : GetNormalUnitCount();
    unit_contexts_.slots_[is_dwo] = std::vector<UnitContextCache::Slot>(count);
    die_tables_[is_dwo].resize(count);
    function_address_maps_[is_dwo].resize(count);
    line_tables_[is_dwo].resize(count);

    // A unit can release its abbreviations with its DIEs if no other header uses the table.
    std::map<UnitContextCache::AbbrevKey, DieTableSlot*> first_user;
    for (uint32_t i = 0; i < count; ++i) {
      UnitIndex index(is_dwo, i);
      auto section = GetAbbrevSection(index, GetUnitHeader(index)->header);
      if (!section)
        continue;
      auto& slot = die_tables_[is_dwo][i];
      auto [it, inserted] = first_user.try_emplace(section->key(is_dwo), &slot);
      if (inserted)
        slot.private_abbrevs = true;
      else
        it->second->private_abbrevs = false;
    }
  }
}

void DwarfBinary::InitPackageUnits() {
  if (sections_.cu_index.empty() && sections_.tu_index.empty())
    return;
  auto cu_index =
      PackageIndex::Parse(sections_.cu_index, sections_.endian, PackageIndex::Kind::kCu);
  auto tu_index =
      PackageIndex::Parse(sections_.tu_index, sections_.endian, PackageIndex::Kind::kTu);

  if (!cu_index)
    ReportProblem(".debug_cu_index: " + cu_index.err().msg());
  if (!tu_index)
    ReportProblem(".debug_tu_index: " + tu_index.err().msg());

  package_units_.reserve(GetDWOUnitCount());
  for (UnitSection section : {UnitSection::kInfo, UnitSection::kTypes}) {
    for (const auto& header : GetUnitList(true, section)) {
      const auto& index = header.is_type_unit() ? tu_index : cu_index;
      auto unit = ReadPackageUnit(index, header, section);
      if (index && !unit)
        ReportProblem(unit.err().msg());
      package_units_.push_back(std::move(unit));
    }
  }
}

DwarfBinary::PackageUnitResult DwarfBinary::ReadPackageUnit(
    const ErrOr<PackageIndex>& package_index, const UnitHeader& header, UnitSection kind) const {
  if (!package_index)
    return package_index.err();
  const auto& index = package_index.value();
  auto abbrev_bytes = sections_.abbrev_dwo;
  using Section = PackageIndex::Section;
  auto id = header.is_type_unit() ? header.type_signature : header.dwo_id;
  auto row = id ? index.FindByHash(*id) : std::nullopt;
  bool matched_by_hash = row.has_value();
  if (!row)
    row = index.FindByOffset(header.offset);
  if (!row)
    return std::optional<PackageUnit>();

  auto unit =
      index.GetContribution(*row, kind == UnitSection::kInfo ? Section::kInfo : Section::kTypes);
  // Check that the row describes this unit before using any of its other contributions.
  if (!unit || unit->offset != header.offset ||
      unit->size != header.next_unit_offset() - header.offset) {
    return Err("Inconsistent DWARF package unit contribution.");
  }
  auto abbrev = index.GetContribution(*row, Section::kAbbrev);
  // The header's abbreviation offset is relative to the contribution (DWARF 5 section 7.3.5.3).
  // LLVM 19 and LLDB reject a nonzero offset.
  if (!abbrev || header.abbrev_offset >= abbrev->size || abbrev->Slice(abbrev_bytes).empty())
    return Err("Invalid DWARF package abbreviation contribution.");

  return std::optional(PackageUnit{
      .matched_by_hash = matched_by_hash,
      .abbrev = {abbrev_bytes.first(abbrev->offset + abbrev->size),
                 abbrev->offset + header.abbrev_offset},
      .contributions = {index.GetContribution(*row, Section::kStrOffsets),
                        index.GetContribution(*row, Section::kLoclists),
                        index.GetContribution(*row, Section::kRnglists)},
      .line = index.GetContribution(*row, Section::kLine),
  });
}

const DwarfSections& DwarfBinary::GetSections() const { return sections_; }

uint64_t DwarfBinary::GetMappedLength() const { return mapped_length_; }

const std::map<std::string, DwarfBinary::ElfTableSymbol>& DwarfBinary::GetELFSymbols() const {
  return elf_symbols_;
}

const std::map<std::string, uint64_t>& DwarfBinary::GetPLTSymbols() const { return plt_symbols_; }

uint32_t DwarfBinary::GetNormalUnitCount() const {
  return info_units_.size() + types_units_.size();
}

uint32_t DwarfBinary::GetDWOUnitCount() const {
  return info_dwo_units_.size() + types_dwo_units_.size();
}

const UnitList& DwarfBinary::GetUnitList(bool is_dwo, UnitSection section) const {
  if (section == UnitSection::kInfo)
    return is_dwo ? info_dwo_units_ : info_units_;
  return is_dwo ? types_dwo_units_ : types_units_;
}

std::optional<DwarfBinary::IndexedUnit> DwarfBinary::GetUnitHeader(UnitIndex index) const {
  // Match LLVM's section order for both normal and DWO units.
  const UnitList& info = GetUnitList(index.is_dwo, UnitSection::kInfo);
  if (index.index < info.size())
    return IndexedUnit{info[index.index], UnitSection::kInfo};

  const UnitList& types = GetUnitList(index.is_dwo, UnitSection::kTypes);
  size_t types_index = index.index - info.size();
  if (types_index < types.size())
    return IndexedUnit{types[types_index], UnitSection::kTypes};
  return std::nullopt;
}

DwarfDieRef DwarfBinary::GetUnitRef(UnitIndex index, std::optional<uint64_t> offset) const {
  auto unit = GetUnitHeader(index);
  if (!unit)
    return {};
  uint64_t value = offset.value_or(unit->header.offset);
  return unit->section == UnitSection::kInfo ? DwarfDieRef::Main(value) : DwarfDieRef::Type(value);
}

std::optional<uint64_t> DwarfBinary::GetUnitSize(UnitIndex index) const {
  if (auto unit = GetUnitHeader(index))
    return unit->header.next_unit_offset() - unit->header.offset;
  return std::nullopt;
}

std::optional<DwarfUnit> DwarfBinary::GetUnitAtIndex(UnitIndex index) {
  if (index.index >= (index.is_dwo ? GetDWOUnitCount() : GetNormalUnitCount()))
    return std::nullopt;
  return DwarfUnit(*this, index);
}

DwarfBinary::SplitUnits DwarfBinary::ReadSplitUnits() const {
  SplitUnits units;
  for (uint32_t i = 0; i < GetDWOUnitCount(); ++i) {
    UnitIndex index(true, i);
    const UnitHeader& header = GetUnitHeader(index)->header;
    if (header.is_type_unit()) {
      units.type_units.push_back(index);
      continue;
    }
    auto id = header.dwo_id;
    if (header.version == 4) {
      // GNU split DWARF stores the unit tag and DWO ID in the root DIE.
      auto root = GetDieAtIndex(index, 0, DwarfDie::Load::kRootOnly);
      if (!root || root.tag() != DwarfTag::kCompileUnit)
        continue;
      auto context = GetUnitContext(index);
      if (!context)
        continue;
      id = context.value()->dwo_id();
    } else if (header.unit_type != kUnitTypeSplitCompile) {
      continue;
    }

    units.compile_units.emplace(id, index);
  }
  return units;
}

ErrOr<UnitIndex> DwarfBinary::SplitUnits::FindCompileUnit(std::optional<uint64_t> dwo_id) const {
  auto [begin, end] = dwo_id ? compile_units.equal_range(dwo_id)
                             : std::pair(compile_units.begin(), compile_units.end());
  if (begin == end)
    return Err("No split compile unit matches the skeleton.");
  if (std::next(begin) != end)
    return Err("Multiple split compile units match the skeleton.");
  return begin->second;
}

void DwarfBinary::SetSkeletonUnit(UnitIndex split, UnitContextSource skeleton) {
  [[maybe_unused]] auto access = CheckCacheAccess();
  FX_DCHECK(split.is_dwo && split.index < GetDWOUnitCount());
  if (external_skeletons_.empty())
    external_skeletons_.resize(GetDWOUnitCount());
  external_skeletons_[split.index] = skeleton;
  unit_contexts_.slots_[true][split.index].Reset();
}

UnitContextSource DwarfBinary::GetSkeletonUnit(UnitIndex split) const {
  return split.is_dwo && split.index < external_skeletons_.size() ? external_skeletons_[split.index]
                                                                  : UnitContextSource{};
}

std::optional<DwarfUnit> DwarfBinary::UnitForRelativeAddress(uint64_t relative_address) {
  [[maybe_unused]] auto access = CheckCacheAccess();
  if (!debug_aranges_) {
    debug_aranges_ = std::make_unique<DebugAranges>(*this);
  }
  auto offset = debug_aranges_->FindAddress(relative_address);
  if (!offset)
    return std::nullopt;
  auto index = info_units_.FindIndexForOffset(*offset);
  if (!index || info_units_[*index].is_type_unit())
    return std::nullopt;
  return GetUnitAtIndex(UnitIndex(false, *index));
}

std::optional<uint64_t> DwarfBinary::GetDebugAddrEntry(uint64_t addr_base, uint64_t index) const {
  // DW_AT_addr_base gives the byte offset of the first entry after the header. The index counts
  // entries from that offset. This lookup assumes 8-byte addresses.
  constexpr uint64_t kEntrySize = 8;
  constexpr uint64_t kMaxOffset = std::numeric_limits<uint64_t>::max();
  if (index > kMaxOffset / kEntrySize)
    return std::nullopt;
  uint64_t entry_offset = index * kEntrySize;
  if (addr_base > kMaxOffset - entry_offset)
    return std::nullopt;

  const DwarfSections& sections = GetSections();
  DataReader reader(sections.addr, sections.endian);
  reader.Seek(addr_base + entry_offset);
  uint64_t result = reader.Address(kEntrySize);
  if (!reader.ok())
    return std::nullopt;
  return result;
}

std::optional<UnitIndex> DwarfBinary::FindUnitForRef(DwarfDieRef die_ref, bool is_dwo) const {
  if (!die_ref)
    return std::nullopt;
  UnitSection section =
      die_ref.section() == DwarfDieRef::Section::kMain ? UnitSection::kInfo : UnitSection::kTypes;
  auto index = GetUnitList(is_dwo, section).FindIndexForOffset(die_ref.offset());
  if (!index)
    return std::nullopt;
  return UnitIndex(is_dwo, section == UnitSection::kInfo
                               ? *index
                               : GetUnitList(is_dwo, UnitSection::kInfo).size() + *index);
}

std::optional<UnitContextCache::AbbrevSection> DwarfBinary::GetAbbrevSection(
    UnitIndex index, const UnitHeader& header) const {
  if (index.is_dwo && !package_units_.empty()) {
    const auto& package = package_units_[index.index];
    if (!package)
      return std::nullopt;
    if (package.value())
      return package.value()->abbrev;
  }
  return UnitContextCache::AbbrevSection{index.is_dwo ? sections_.abbrev_dwo : sections_.abbrev,
                                         header.abbrev_offset};
}

std::shared_ptr<const DwarfDie::UnitTable> DwarfBinary::GetDieTable(UnitIndex index,
                                                                    DwarfDie::Load load) const {
  auto& entries = die_tables_[index.is_dwo];
  if (index.index >= entries.size())
    return nullptr;

  auto& slot = entries[index.index];
  {
    std::unique_lock lock(die_cache_mutex_);
    for (;;) {
      if (slot.table &&
          (load == DwarfDie::Load::kRootOnly || slot.table->load == DwarfDie::Load::kAllDies))
        return slot.table;
      if (!slot.building)
        break;
      die_table_ready_.wait(lock);
    }
    slot.building = true;
    ++die_table_parse_count_;
  }

  const auto unit = GetUnitHeader(index);
  auto abbrev_section = GetAbbrevSection(index, unit->header);
  auto abbrevs =
      abbrev_section ? unit_contexts_.GetDieAbbrevs(index.is_dwo, *abbrev_section) : nullptr;

  auto bytes = unit->section == UnitSection::kInfo
                   ? (index.is_dwo ? sections_.info_dwo : sections_.info)
                   : (index.is_dwo ? sections_.types_dwo : sections_.types);
  auto parsed = DieTable::Parse(bytes, unit->header, sections_.endian, std::move(abbrevs), load);
  auto snapshot = std::make_shared<const DwarfDie::UnitTable>(
      this, index, unit->section, std::move(parsed), sections_.endian, load);
  {
    std::lock_guard lock(die_cache_mutex_);
    slot.table = snapshot;
    slot.building = false;
  }
  die_table_ready_.notify_all();
  if (snapshot->error().has_error())
    ReportProblem(snapshot->error().msg());
  return snapshot;
}

DwarfDie DwarfBinary::GetDieAtIndex(UnitIndex index, uint64_t die_index,
                                    DwarfDie::Load load) const {
  auto table = GetDieTable(index, load);
  return table && table->Get(die_index) ? DwarfDie(std::move(table), die_index) : DwarfDie();
}

DwarfDie DwarfBinary::GetDieAtOffset(UnitIndex index, uint64_t die_offset) const {
  auto table = GetDieTable(index, DwarfDie::Load::kAllDies);
  if (table) {
    if (auto die_index = table->Find(die_offset))
      return DwarfDie(std::move(table), *die_index);
  }
  return {};
}

void DwarfBinary::ClearDieCache(UnitIndex index) const {
  auto& slot = die_tables_[index.is_dwo][index.index];
  {
    std::lock_guard lock(die_cache_mutex_);
    // An in-flight build can still publish its snapshot after this eviction.
    slot.table.reset();
  }
  if (slot.private_abbrevs) {
    auto section = GetAbbrevSection(index, GetUnitHeader(index)->header);
    unit_contexts_.ClearAbbrevs(index.is_dwo, *section);
  }
}

DwarfDie DwarfBinary::GetDieAtOffset(DwarfDieRef die_ref, bool is_dwo) const {
  if (auto unit = FindUnitForRef(die_ref, is_dwo))
    return GetDieAtOffset(*unit, die_ref.offset());
  return {};
}

DwarfDie DwarfBinary::GetUnitDieForRef(DwarfDieRef die_ref, bool is_dwo) const {
  auto unit = FindUnitForRef(die_ref, is_dwo);
  return unit ? GetDieAtIndex(*unit, 0, DwarfDie::Load::kRootOnly) : DwarfDie();
}

void DwarfBinary::EnsureSignatureMap() const {
  if (signature_to_die_)
    return;

  auto& maps = signature_to_die_.emplace();
  for (bool is_dwo : {false, true}) {
    uint32_t count = is_dwo ? GetDWOUnitCount() : GetNormalUnitCount();
    for (uint32_t i = 0; i < count; ++i) {
      UnitIndex index(is_dwo, i);
      const auto& header = GetUnitHeader(index)->header;
      if (!header.type_signature)
        continue;
      // For a package, use the TU contribution selected by signature at load time.
      // A row found only by section offset can serve direct DIE reads.
      if (is_dwo && !sections_.tu_index.empty()) {
        const auto& row = package_units_[i];
        if (!row || !row.value() || !row.value()->matched_by_hash)
          continue;
      }
      maps[is_dwo][*header.type_signature] = GetUnitRef(index, header.offset + *header.type_offset);
    }
  }
}

DwarfDieRef DwarfBinary::FindSignature(uint64_t signature, bool is_dwo) const {
  std::lock_guard lock(die_cache_mutex_);
  EnsureSignatureMap();
  const auto& map = (*signature_to_die_)[is_dwo];
  auto found = map.find(signature);
  return found == map.end() ? DwarfDieRef() : found->second;
}

DwarfDie DwarfBinary::GetDieForSignature(uint64_t signature, bool is_dwo) const {
  if (DwarfDieRef ref = FindSignature(signature, is_dwo))
    return GetDieAtOffset(ref, is_dwo);
  return GetDieAtOffset(FindSignature(signature, !is_dwo), !is_dwo);
}

const DebugNamesReader* DwarfBinary::GetDebugNames() const {
  return debug_names_ && debug_names_->index_count() != 0 ? &*debug_names_ : nullptr;
}

const UnitContextResult& DwarfBinary::GetUnitContext(UnitIndex index) const {
  const auto& slots = unit_contexts_.slots_[index.is_dwo];
  if (index.index >= slots.size())
    return UnknownUnitContext();
  if (const auto* result = slots[index.index].result.load(std::memory_order_acquire))
    return *result;
  return unit_contexts_.Create(*this, index);
}

const UnitContextResult& DwarfBinary::GetUnitContext(const DwarfDie& die) const {
  return die.belongs_to(*this) ? GetUnitContext(die.unit_index()) : UnknownUnitContext();
}

std::optional<LineProgramSource> DwarfBinary::GetLineProgramSource(UnitIndex index) const {
  auto context = GetUnitContext(index);
  if (!context || !context.value()->stmt_list())
    return std::nullopt;
  uint64_t offset = *context.value()->stmt_list();
  auto line = index.is_dwo ? sections_.line_dwo : sections_.line;
  if (index.is_dwo && !package_units_.empty()) {
    const auto& entry = package_units_[index.index];
    if (!entry)
      return std::nullopt;
    if (const auto& package = entry.value()) {
      const auto& contribution = package->line;
      if (!contribution || offset >= contribution->size)
        return std::nullopt;
      auto absolute = CheckedAdd(contribution->offset, offset);
      if (!absolute)
        return std::nullopt;
      offset = *absolute;
    }
  }
  if (offset >= line.size())
    return std::nullopt;

  LineStringSections strings = GetLineStringSections(sections_);
  if (index.is_dwo)
    strings.str = AsStringView(sections_.str_dwo);
  if (auto contribution = context.value()->string_offsets()) {
    auto bytes = index.is_dwo ? sections_.str_offsets_dwo : sections_.str_offsets;
    strings.str_offsets = AsStringView(bytes.first(contribution->end));
    strings.str_offsets_base = contribution->base;
    strings.str_offset_size = contribution->entry_size;
  }
  return LineProgramSource{AsStringView(line), offset, sections_.endian, strings};
}

std::shared_ptr<const LineFileTable> DwarfBinary::GetLineFileTable(UnitIndex unit,
                                                                   uint64_t file_index) const {
  [[maybe_unused]] auto access = CheckCacheAccess();
  auto source = GetLineProgramSource(unit);
  return source ? line_file_tables_.GetFileTable(*source, file_index) : nullptr;
}

const LineTable& DwarfBinary::GetLineTable(UnitIndex index) const {
  [[maybe_unused]] auto access = CheckCacheAccess();
  auto& table = line_tables_[index.is_dwo][index.index];
  if (!table) {
    auto source = GetLineProgramSource(index);
    if (source)
      table.emplace(line_file_tables_.DecodeLineTable(*source, first_code_address_));
    else
      table.emplace();
  }
  return *table;
}

LazySymbol DwarfBinary::FunctionForRelativeAddress(UnitIndex index,
                                                   uint64_t relative_address) const {
  [[maybe_unused]] auto access = CheckCacheAccess();
  if (!symbol_factory_)
    return {};

  auto& map = function_address_maps_[index.is_dwo][index.index];
  if (!map) {
    auto root = GetDieAtIndex(index, 0, DwarfDie::Load::kAllDies);
    map.emplace(root, *this);
  }
  if (auto offset = map->Lookup(relative_address))
    return symbol_factory_->MakeLazy(GetUnitRef(index, *offset));
  return {};
}

void DwarfBinary::ClearDwarfCaches() {
  [[maybe_unused]] auto unit_access = CheckCacheAccess();
  for (bool is_dwo : {false, true}) {
    for (auto& map : function_address_maps_[is_dwo])
      map.reset();
    for (auto& table : line_tables_[is_dwo])
      table.reset();
  }
  line_file_tables_.Clear();

  // A cross-unit reference can reload a previously indexed unit. Release those tables too.
  std::lock_guard lock(die_cache_mutex_);
  for (auto& entries : die_tables_) {
    for (auto& slot : entries)
      slot.table.reset();
  }
  signature_to_die_.reset();
  unit_contexts_.Clear();
}

}  // namespace zxdb
