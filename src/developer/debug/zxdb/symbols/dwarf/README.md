# DWARF reader

`zxdb_dwarf` parses DWARF records from section views. For file-backed symbols,
`DwarfBinary` fills the views from `elflib`. It also takes section views
directly from in-memory fixtures.

## Interface

- `DataReader` reads values from a byte span in the specified byte order.
- `ReadUleb`, `ReadSleb`, `SkipUleb`, and `SkipSleb` read or skip LEB128
  values at a byte pointer. `ReadFixed` reads a fixed-size value at a byte
  pointer.
- `DwarfSections` provides read-only views of the sections and their byte order.
- `ReadUnitHeader()` reads one header. `UnitHeader` gives the unit bounds and
  the parameters for decoding forms.
- `UnitList` stores the headers of one section in offset order and finds the
  header that contains an offset.
- `AbbrevTable::Parse()` reads one abbreviation table at the offset from
  `UnitHeader::abbrev_offset`. `Find()` returns the declaration for a code or
  a null pointer. Each declaration stores its tag, children flag, and attribute
  specifications in their original order. `FixedAttributeSize()` gives the
  total byte size for a unit when all attributes have a fixed size. A
  declaration's `SkipAttributes()` skips a DIE's encoded attributes.
- `DieTable::Parse()` reads one unit's DIEs in section order. It can read
  just the root entry. `Get()` finds an entry by index and `Find()` finds
  its index by exact section offset. Each entry uses an abbreviation for its
  tag and attribute specifications. Parent and sibling indices support tree
  traversal.
- `ReadForm()` reads one attribute from its specification and the unit's form
  parameters. It returns a `FormValue` or an error. `FormValue` stores the
  final form, its class, and its raw value. The form identifies the reference
  base, target string section, or index table. The caller resolves these values
  with unit and section data. `DwarfDieDecoder` uses `ReadForm()` for
  requested attributes and `SkipForm()` to advance past the others.
- `SkipForm()` moves past one value and returns false if the form or its
  bytes are invalid. It needs the form code and the unit's form parameters.
- `UnitContext::Parse()` reads the first DIE of a unit. The context gives the
  table bases, compilation directory, base address, low PC, range list
  reference, and line table offset. `ResolveString()` and `ResolveAddress()`
  resolve forms that use the unit's sections and tables. `ReadAddress()` and
  `ReadLoclistOffset()` take table indices.
- `RangeListReader` reads `.debug_ranges` in DWARF 2 through 4 and
  `.debug_rnglists` in DWARF 5. `ReadFromOffset()` takes a list offset and
  `ReadFromIndex()` takes a `DW_FORM_rnglistx` index. `ReadUnitRanges()`
  reads the root DIE's low and high PCs or its range list.
- `ArangesSet::Parse()` reads one `.debug_aranges` set. It returns the
  ranges, the compilation unit offset, the next set offset, and the
  offsets of any early terminators.
- `DebugNamesReader::Parse()` reads the contributions in `.debug_names`.
  `LookupName()` visits the entries for an exact name. `LookupHash()`
  visits the entries for all names with a given stored hash.
  `VisitNamesWithPrefix()` visits the names that start with the prefix.
  `ReadParent()` reads the parent record for one entry.
- `PackageIndex::Parse()` reads `.debug_cu_index` and `.debug_tu_index`.
  `FindByHash()` finds a row by DWO ID or type signature, and
  `FindByOffset()` finds a row by its exact unit start.
  `GetContribution()` returns the section offset and size in that row.
- `DwarfSectionBuilder` and `DwarfStringSectionBuilder` write section bytes
  for tests. `DwarfSectionBuilder` writes unit headers and abbreviation
  declarations. Write the abbreviation code and attribute values in DIE
  order. Use a zero code to end a child list. Use a raw unit length for a
  malformed header. The build compiles the builders only into `zxdb_tests`.

## Invariants

- `zxdb_dwarf` uses no LLVM headers or libraries.
- The reader treats section bytes as untrusted input. It checks each length by
  subtraction before it adds the length. It never allocates from an input count.
- A reader error is sticky. Later reads return zero or an empty view.
- `DwarfSections` borrows its bytes. For a byte fixture, finish writing the
  buffers before constructing the binary. Keep them alive while the binary
  or a reader uses them. A file-backed binary keeps the `elflib` mapping and
  any decompressed buffers alive for its readers.
- DWARF offset zero and type signature zero are valid.
- An unknown DWARF 5 unit type uses the compile unit header layout. The list
  uses the declared length to find the next header.
- A bad header stops the list at that unit. The list keeps the earlier headers
  and the error without logging it. Readers can share a parsed list across
  threads.
- An abbreviation list ends with a zero code. An attribute list ends with a
  zero attribute and a zero form. A bad or incomplete declaration causes the
  parse to return an error for that table.
- Only `DW_CHILDREN_yes` sets the children flag. For repeated codes, the first
  declaration wins. The table keeps unknown nonzero tags, attributes, and
  forms. It reads a signed constant for `DW_FORM_implicit_const` and stores
  `DW_FORM_indirect` as a form.
- The parsed table owns its declarations and is read-only. Readers can share
  the table across threads. Lookup uses a direct index for consecutive codes
  and binary search for other codes. Memory use depends on the declarations
  in the section. Each declaration with variable-width attributes owns the
  sequence used to skip attributes. The sequence combines adjacent fixed-width
  payloads and omits zero-width forms.
- The DIE table owns the entries, shares the abbreviation table, and borrows
  the section bytes. Readers can share the table across threads while the
  section bytes stay alive. `DwarfBinary` lets different units parse
  concurrently. One reader builds each unit's table while readers that
  need it wait. A full load upgrades a cached root-only table. Evicting a
  unit's table leaves existing readers' snapshots valid. During module
  loading, workers may walk these snapshots, read attributes, resolve names
  and follow references into other units. Each worker has its own scanner
  and decoders. Parse errors go to the live load diagnostics collector.
  After loading, resolve DIE names on the owning thread.
  The table uses 64-bit section offsets and
  32-bit indices. Index zero identifies the root. Large entry arrays grow in
  increments of half their capacity to limit spare capacity and reduce the
  size of the allocations they require during parsing.
- The DIE table follows children flags and null entries in a single scan.
  It skips `DW_AT_sibling` like any other attribute. Each null terminator
  is an entry with the enclosing DIE as its parent. In an empty child list it
  is the first child.
- The DIE table limits all reads to the unit. It keeps complete entries
  before malformed data or a missing terminator. LLVM 19 can keep a DIE whose
  attributes extend past the unit end. A root-only parse stops after the first
  entry and leaves its child list unread.
- `ReadForm()` and `SkipForm()` use the same encoding rules. They reject
  unknown form codes, invalid LEB128 values, missing string terminators,
  and values that extend past the reader limit. On error, the reader can
  remain partway through the value.
- `DW_FORM_addr` uses the address size. `DW_FORM_ref_addr` uses the address
  size in DWARF 2 and the offset size in DWARF 3 and later. Both functions
  accept recognized encodings in any supported unit version.
- Form decoding follows at most eight `DW_FORM_indirect` codes. A direct
  `DW_FORM_implicit_const` gets its value from the abbreviation and uses
  zero DIE bytes. If an indirect form selects `DW_FORM_implicit_const`,
  the decoder reads a signed LEB128 from the DIE as specified in the
  DWARF 5 errata.
- Blocks, inline strings, and 16-byte constants borrow the reader's input.
  Keep the input alive while using these values.
- The package index accepts GNU version 2 and DWARF 5 headers in the file's
  byte order. GNU version 2 type units use `.debug_types.dwo`. DWARF 5
  compile and type units use `.debug_info.dwo`. A zero hash is valid when
  the slot has a row. Probing is bounded by the number of slots. An absent
  section yields an empty index. An absent column yields no contribution.
  Contribution offsets and sizes use the 32-bit values stored in the file.
  LLVM 19 can recover some offsets that wrap at 4 GiB.
- Package unit abbreviation tables stay within their contribution.
  The abbreviation offset in a unit header is relative to the contribution,
  as specified in DWARF 5 section 7.3.5.3. LLVM 19 and the shared LLDB
  header reader require this offset to be zero.
- A `UnitContext` bounds the root DIE to its unit. It keeps the first value
  for each attribute, including the GNU DWO ID in DWARF 4. In DWARF 5 the
  unit header supplies the DWO ID. It resolves indexed forms after it reads
  the bases.
  Errors in section lookups affect only the values that use those sections.
- In the main file, a DWARF 5 skeleton tag or unit type identifies a
  skeleton. A GNU compile unit needs a DWO ID and a readable DWO name.
  A split compile unit in `.debug_info.dwo` can have both attributes.
- Split indexing can read DIEs before the skeleton provides an address table.
  Workers share the package and read its compile and type units concurrently.
  After they join, the caller clears the package and individual DWO caches
  before it links each matched compile unit to its skeleton.
  Individual DWO type units use that file's skeleton. Shared package type
  units have no single skeleton and stay unlinked.
- A linked split unit uses its skeleton's address table and base address. For
  DWARF 4 split units, the skeleton can supply GNU address and range bases.
  The GNU range base applies only to the split unit. A DWARF 4 split unit
  uses its own headerless string offsets table. A DWARF 5 split unit uses
  its own string, range, and location list contributions.
- Address indices must fit in the address section. String indices must fit
  in the string offsets contribution. A location list index must fit in the
  offset array, and its target must follow that array in the same
  contribution. For both direct and indexed location list references, the
  final offset must be less than the size of the location list section view.
  Package contribution bounds come from the caller.
  `ResolveString()` leaves supplementary strings unresolved, as LLDB does.
- A DWARF 5 range list index must fit in the offset array. The list must
  start after the array and end within the same contribution. A direct
  offset also uses these bounds when the unit identifies its contribution.
  Without a table base, a direct offset in a main unit uses section bounds
  and an index uses the first table.
- A split DWARF 4 unit reads the skeleton's `.debug_ranges` section.
  A split DWARF 5 unit reads its own `.debug_rnglists.dwo` contribution.
  In a package, direct offsets are relative to the start of the contribution.
- Range lists end with a terminator. A bad entry or address overflow causes
  an error for the list. The reader skips empty ranges, reversed ranges, and
  tombstones. It keeps the other ranges in input order.
- An aranges set aligns tuples to the tuple size relative to the set start.
  It accepts versions 2 through 5 and address sizes of 2, 4, and 8 bytes.
  Both the aranges and range list readers require a zero segment selector
  size. An aranges set requires a zero tuple at its end. The reader skips
  earlier zero tuples, empty ranges, and tuples with overflowing end addresses.
- A name index uses the declared contribution length to bound its tables and
  entry pool. The reader keeps the earlier contributions and records the first
  parse error. An invalid entry ends its list. Other lists stay available.
- The name index reads fields in the byte order of the file and uses the
  DWARF32 or DWARF64 offset width. It reads CU and local TU offsets, foreign
  TU signatures, and entry pool offsets from validated table spans.
- A zero bucket count means that the index has no hash table. A zero bucket
  value means that the bucket is empty. Exact lookup scans a hashless index
  by name. Hash lookup uses the stored hashes and skips hashless indexes.
  Exact lookup compares the original spelling after a case-folded hash match.
- The reader decodes entry attributes with `ReadForm()`. A TU index takes
  precedence over a CU index. TU indexes start with the local TU offsets
  and continue into the foreign TU signatures. For a foreign TU, the CU
  index identifies its skeleton. A single CU is implicit when the entry omits
  its CU index. The DIE offset is relative to the indexed CU or TU. Parent
  offsets are relative to the entry pool.
  A unit index encoded as `DW_FORM_flag` uses the raw byte, as in LLVM 19.
  `DW_FORM_flag_present` means that the parent has no entry in the pool.
- The parsed name indexes have no lazy state. Lookups can share the reader
  across threads while the section bytes stay alive. CU, local TU, and string
  offsets come directly from the section bytes.
- A parsed context has no lazy state. It borrows the section bytes, including
  the skeleton's address and range sections when applicable. Readers can
  share the context across threads while the section bytes stay alive.
- The caller can supply an abbreviation table from its cache. The context
  uses the table during parsing. After parsing, the context only depends on
  the section bytes. Any thread can call `DwarfBinary::GetUnitContext()` to
  borrow the cached result. Copy its shared pointer to retain the context
  across a cache clear or a change to the unit's skeleton link.

## Side Effects

Reads change only the reader's cursor and error state.

## Verification

Tests check expected values from the DWARF standard or the fixture data.

- Build with `cmake --build build --target zxdb_dwarf zxdb_tests`.
- Run `FUCHSIA_ANALYTICS_DISABLED=1 ./build/zxdb_tests --gtest_filter='AbbrevTable.*:ArangesReader.*:DataReader.*:DebugNamesReader.*:DieTable.*:DwarfSectionBuilder.*:FormValue.*:Dwarf2To5/FormEncodingTest.*:PackageIndex.*:RangeListReader.*:UnitContext.*:UnitHeader.*:UnitList.*'`.
