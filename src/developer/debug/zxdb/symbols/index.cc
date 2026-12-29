// Copyright 2019 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/symbols/index.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <queue>
#include <string_view>
#include <utility>
#include <variant>

#include "src/developer/debug/shared/string_util.h"
#include "src/developer/debug/zxdb/common/adapters.h"
#include "src/developer/debug/zxdb/common/file_util.h"
#include "src/developer/debug/zxdb/common/worker_pool.h"
#include "src/developer/debug/zxdb/symbols/dwarf_binary.h"
#include "src/developer/debug/zxdb/symbols/dwarf_die.h"
#include "src/developer/debug/zxdb/symbols/dwarf_die_decoder.h"
#include "src/developer/debug/zxdb/symbols/dwarf_die_ref.h"
#include "src/developer/debug/zxdb/symbols/dwarf_die_scanner.h"
#include "src/developer/debug/zxdb/symbols/dwarf_tag.h"
#include "src/developer/debug/zxdb/symbols/dwarf_unit.h"
#include "src/developer/debug/zxdb/symbols/source_file_indexer.h"
#include "src/developer/debug/zxdb/symbols/symbol_utils.h"

namespace zxdb {

namespace {

// Workers scale with the available CPUs up to this limit. On Debug zxdb with four fast cores,
// indexing time fit about 70 ms of serial work plus 456 ms divided among the workers. Each worker
// also adds about 1.5 ms of merge work and 8 MiB of peak memory. Near 16 workers, the time that
// one more worker saves equals what it adds, so more workers don't make indexing faster.
constexpr size_t kMaxUnitWorkers = 16;

// Don't index more than this number of levels to prevent infinite recursion.
constexpr size_t kMaxParentPath = 16;

struct PathComponent {
  std::string_view name;
  IndexNode::Kind kind;

  size_t Hash(size_t seed = 0) const {
    return seed ^ (std::hash<std::string_view>{}(name) + static_cast<size_t>(kind) +
                   0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2));
  }
};

// Both insertion paths collect the components from the leaf up to the root.
IndexNode* ShardRoot(std::span<IndexNode> roots, size_t depth, auto component) {
  size_t hash = component(depth - 1).Hash();
  if (depth > 1)
    hash = component(depth - 2).Hash(hash);
  return &roots[hash % roots.size()];
}

// Stores a name with a SymbolRef for later indexing.
class NamedSymbolRef : public IndexNode::SymbolRef {
 public:
  struct Declaration {
    UnitIndex unit;
    uint32_t index = DieTable::kNoIndex;
    explicit operator bool() const { return index != DieTable::kNoIndex; }
  };

  NamedSymbolRef() = default;

  // Creates a SymbolRef we should index.
  //
  // WARNING: name is a non-owning string_view. Its backing storage must remain alive and unchanged
  // for this object's lifetime and the lifetime of every copy that borrows the same name.
  NamedSymbolRef(SymbolRef::Kind kind, int32_t dwo_index, DwarfDieRef die_ref, IndexNode::Kind k,
                 std::string_view name, const DwarfDie& declaration, bool has_abstract_origin)
      : SymbolRef(kind, dwo_index, die_ref),
        kind_(k),
        name_(name),
        declaration_(declaration ? Declaration{declaration.unit_index(), declaration.index()}
                                 : Declaration()),
        has_abstract_origin_(has_abstract_origin) {}

  bool should_index() const { return kind_ != IndexNode::Kind::kNone; }

  IndexNode::Kind kind() const { return kind_; }

  // The name associated with the DIE. Could be null.
  //
  // It's also possible for this to be valid for an otherwise !should_index() SymbolRef. In the case
  // of a function with a specification, the implementation will have should_index set, but we'll
  // traverse the specification to fill in the name. This will generate a valid but not indexable
  // item for the specification.
  std::string_view name() const {
    if (const auto* borrowed = std::get_if<std::string_view>(&name_))
      return *borrowed;
    return std::get<std::string>(name_);
  }
  void copy_name(const NamedSymbolRef& other) { name_ = other.name_; }
  void set_name(std::string n) { name_ = std::move(n); }
  // Borrows n with the same lifetime requirements as the constructor's name parameter.
  void set_name(const char* n) { name_ = std::string_view(n); }

  // A separate declaration supplies the name and lexical scope of a definition.
  const Declaration& declaration() const { return declaration_; }

  // The indexing layer uses this to cache the node found for a given thing. This allows us to
  // bypass lookup for the common case of things that are all in the same scope.
  IndexNode* index_node() const { return index_node_; }
  void set_index_node(IndexNode* n) { index_node_ = n; }
  PathComponent component() const { return {name(), kind()}; }

  // Sometimes we need to know whether an abstract origin is present for parent computations.
  //
  // When walking the dependency path, the abstract origin (if any) encodes the lexical scope.
  // As an example, DW_TAG_inlined_subroutine DIEs are inside of the function they're inlined into
  // (the calling function will be die.parent()). These will then have an abstract origin of a
  // DIE outside of the function containing the common info for all inlined instances.
  //
  // When there's no separate declaration, this abstract origin will be the scope that the function
  // was declared in where we index from. For:
  //
  //   namespace ns {
  //     inline void InlinedFunction() { ... }
  //   }
  //   void CallingFunction() {
  //     ns::InlinedFunction();
  //   }
  //
  // The DWARF would look like:
  //
  //   1: DW_TAG_namespace (name = "ns")
  //      2: DW_TAG_subprogram (name = "InlinedFunction")
  //   2: DW_TAG_subprogram (name = "CallingFunction")
  //      3: DW_TAG_inlined_subroutine (abstract_origin = 2)
  //
  // When there is a declaration, that declaration will encode the scope:
  //
  //   1: DW_TAG_namespace (name = "ns")
  //      2: DW_TAG_subprogram (name = "InlinedFunction", is_declaration = true)
  //   3: DW_TAG_subprogram (declaration = 2)
  //   2: DW_TAG_subprogram (name = "CallingFunction")
  //      3: DW_TAG_inlined_subroutine (abstract_origin = 3)
  bool has_abstract_origin() const { return has_abstract_origin_; }
  void set_has_abstract_origin(bool b) { has_abstract_origin_ = b; }

  // Set the flag that tells us we've modified the name with template types. This is primarily used
  // for dealing with symbols that have been generated without the simple-template-names compiler
  // flag, and the name already has the template types.
  bool has_modified_template_name() const { return has_modified_template_name_; }
  // Once we set this, it will never change.
  void set_has_modified_template_name() { has_modified_template_name_ = true; }

 private:
  IndexNode::Kind kind_ = IndexNode::Kind::kNone;
  // DWARF strings outlive the unit's indexing pass. Only synthesized template names need storage.
  std::variant<std::string_view, std::string> name_ = std::string_view();
  Declaration declaration_;
  IndexNode* index_node_ = nullptr;
  bool has_abstract_origin_ = false;
  bool has_modified_template_name_ = false;
};

bool HasAnyAttribute(const DwarfDie& die, std::initializer_list<DwarfAttr> attrs) {
  if (auto specs = die.attributes()) {
    for (const auto spec : *specs) {
      if (std::ranges::find(attrs, spec.attribute, [](DwarfAttr attr) {
            return static_cast<uint64_t>(attr);
          }) != attrs.end())
        return true;
    }
  }
  return false;
}

size_t RecursiveCountDies(const IndexNode& node) {
  size_t result = node.dies().size();

  for (int i = 0; i < static_cast<int>(IndexNode::Kind::kEndPhysical); i++) {
    for (const auto& pair : node.MapForKind(static_cast<IndexNode::Kind>(i)))
      result += RecursiveCountDies(pair.second);
  }
  return result;
}

// This helper class is used to index the symbols of one unit. It keeps some state to avoid
// reallocating for each call.
//
// Indexing is two passes. In the first pass we scan the DIEs in the unit. We identify which ones
// will need indexing and save information on the nesting. The parent chain information is important
// because we need to go from a DIE to its parent chain.
//
// In the second pass we actually index the items identified, using the saved parent and name
// information from the scan pass.
//
// In the second pass we can encounter some DIEs in the hierarchy chain that were not decoded in
// the first pass. An example is when going to a function declaration. We only identify the
// implementations in the first pass, but need to take the name from the declaration. These missing
// ones are filled in by FillDieInfo().
class UnitIndexer {
 public:
  // All passed-in objects must outlive this class.
  explicit UnitIndexer(const DwarfUnit& unit, int32_t dwo_index)
      : unit_(unit),
        dwo_index_(dwo_index),
        scanner_(unit),
        name_decoder_(*unit.GetBinary(), kNameAttrs),
        type_decoder_(*unit.GetBinary(), kTypeAttrs) {
    // The indexable array is 1:1 with the scanner entries.
    indexable_.resize(scanner_.die_count());

    path_.reserve(8);  // Don't want to reallocate.

    // The indexer finds names through declarations separately, so it doesn't need the attributes
    // of the DIEs that DW_AT_specification references. Not decoding them saves time.
    name_decoder_.set_follow_specifications(false);
    type_decoder_.set_follow_specifications(false);
  }

  // Forces indexing to go through the slow path (AddStandaloneEntryToIndex() instead of
  // AddEntryToIndex()) which can handle cross-unit references. This allows us to test the slow path
  // on the same data as the fast path and make sure they match.
  void set_force_slow_path(bool force) { force_slow_path_ = force; }

  // To use, first call Scan() to populate the indexable_ array, then call Index() to add the
  // items to the given index node root. The Scan pass will additionally add any entrypoint
  // functions it finds to the main_functions vector.
  void Scan(std::vector<IndexNode::SymbolRef>* main_functions, FunctionNameIndex* names,
            Index::TypeSpecifications& types);
  void Index(std::span<IndexNode> roots);

 private:
  // Returns kNone for non-indexable items.
  //
  // The kVar case is also returned for collection members. These need to be treated as variables
  // when they have const data, but not otherwise, and this function does not decode the attributes.
  IndexNode::Kind GetKindForDie(const DwarfDie& die) const;

  // Looks for spellings that the enclosing scopes do not give us. Both names refer to the
  // definition, even when a separate declaration or abstract origin gives the scope.
  void IndexFunctionNames(FunctionNameIndex& names, const DwarfDie& die, const DwarfDie& scope,
                          const DwarfDieDecoder& decoder, std::optional<const char*> name);

  // Computes in the name and type for a DIE entry that wasn't filled in in the first pass (see
  // class-level comment). Returns empty string if there is no name (this is important for the
  // caller, see that code for more).
  //
  // This requires that the DIE be in the current unit_ (the decoder references the unit).
  const char* GetDieName(uint32_t index);

  // Adds the entry at the given index. If the entry is not in the current compilation unit, this
  // will fall back to the slow path: AddStandaloneEntryToIndex().
  void AddEntryToIndex(uint32_t index_me, std::span<IndexNode> roots);

  // Slow path for adding an entry.
  //
  // This takes the index of a SymbolRef we want to index and adds it to the index without using
  // anything that references the compilation unit, notably the scanner_ which computes parent
  // information.
  //
  // This is used for the uncommon case of cross-unit references, where the declaration might be
  // in a different unit from the implementation. This means that the scanner's parent tree
  // doesn't cover the object we want. Walk the parent chain directly in that unit.
  void AddStandaloneEntryToIndex(uint32_t index_me, std::span<IndexNode> roots);

  const DwarfUnit& unit_;
  int32_t dwo_index_ = IndexNode::SymbolRef::kMainBinary;

  bool force_slow_path_ = false;  // See setter above.

  DwarfDieScanner scanner_;
  std::vector<NamedSymbolRef> indexable_;

  // Variable used for collecting the path of parents in AddDIE. This would make more sense as a
  // local variable but having it here prevents reallocating each time.
  std::vector<NamedSymbolRef*> path_;

  // Used to decode names for DIEs in the second pass when we find one we need that wasn't extracted
  // in the first.
  static constexpr DwarfAttr kNameAttrs[] = {DwarfAttr::kName};
  DwarfDieDecoder name_decoder_;

  // Used to decode the types of template parameters.
  static constexpr DwarfAttr kTypeAttrs[] = {DwarfAttr::kType};
  DwarfDieDecoder type_decoder_;
};

// The symbol storage will be filled with the indexable entries.
void UnitIndexer::Scan(std::vector<IndexNode::SymbolRef>* main_functions, FunctionNameIndex* names,
                       Index::TypeSpecifications& types) {
  static constexpr DwarfAttr kCommonAttrs[] = {
      DwarfAttr::kSpecification,  DwarfAttr::kDeclaration, DwarfAttr::kConstValue,
      DwarfAttr::kMainSubprogram, DwarfAttr::kName,        DwarfAttr::kAbstractOrigin};
  static constexpr DwarfAttr kFunctionAttrs[] = {
      DwarfAttr::kSpecification,   DwarfAttr::kDeclaration, DwarfAttr::kConstValue,
      DwarfAttr::kMainSubprogram,  DwarfAttr::kName,        DwarfAttr::kAbstractOrigin,
      DwarfAttr::kMipsLinkageName, DwarfAttr::kLinkageName};
  DwarfDieDecoder common_decoder(*unit_.GetBinary(), kCommonAttrs);
  DwarfDieDecoder function_decoder(*unit_.GetBinary(), kFunctionAttrs);
  // See the constructor for why these don't follow specifications.
  common_decoder.set_follow_specifications(false);
  function_decoder.set_follow_specifications(false);

  for (; !scanner_.done(); scanner_.Advance()) {
    const DwarfDie& die = scanner_.Prepare();

    // Check whether we should consider this before decoding since decoding is slow.
    IndexNode::Kind kind = GetKindForDie(die);
    if (kind == IndexNode::Kind::kNone)
      continue;

    if (kind == IndexNode::Kind::kTemplateParameter) {
      auto parent_idx = die.parent_index();
      if (!parent_idx)
        continue;
      auto& parent = indexable_[*parent_idx];
      // Names that already contain template arguments need no parameter decoding.
      if (!parent.has_modified_template_name() && debug::StringContains(parent.name(), "<"))
        continue;

      if (!type_decoder_.Decode(die))
        continue;

      if (DwarfDie type_die = type_decoder_.GetReference(DwarfAttr::kType)) {
        std::string fixup_template_name(parent.name());
        AddTemplateParameterToName(fixup_template_name, type_die.short_name());
        parent.set_name(std::move(fixup_template_name));
        parent.set_has_modified_template_name();
      }

      continue;
    }

    // This DIE is of the type we want to index so decode.
    auto& decoder = kind == IndexNode::Kind::kFunction ? function_decoder : common_decoder;
    if (!decoder.Decode(die))
      continue;

    if (kind == IndexNode::Kind::kVar && die.tag() == DwarfTag::kMember &&
        !decoder.Has(DwarfAttr::kConstValue)) {
      // An abstract origin can supply the constant value, so confirm its presence after decoding.
      //
      // In C++ everything with a const_value will generally also be external (i.e. "static") which
      // are things we want to index. Theoretically the compiler could generated a const_value
      // member if it notices the member is never modified and optimize it. In that case, the user
      // would never expect to reference it outside of a known Collection object and it doesn't need
      // to be in the index. But that requires some extra work checking for the external flag in
      // this time-critical indexing step, and the worse thing is that "print MyClass::kMyConstant"
      // evaluates to a correct value where it might not be allowed in the actual language.
      //
      // As a result, we don't also check DW_AT_external.
      continue;
    }

    // Compute the offset of a separate declaration if this DIE has one. This can be unit-relative
    // or .debug_info-relative (global).
    DwarfDie decl = decoder.GetReference(DwarfAttr::kSpecification);

    FX_DCHECK(die.index() < indexable_.size());
    std::optional<bool> is_declaration = decoder.GetBool(DwarfAttr::kDeclaration);
    auto ref_kind = is_declaration && *is_declaration ? IndexNode::SymbolRef::kDwarfDeclaration
                                                      : IndexNode::SymbolRef::kDwarf;

    std::optional<const char*> name = decoder.GetCString(DwarfAttr::kName);
    indexable_[die.index()] =
        NamedSymbolRef(ref_kind, dwo_index_, die.ref(), kind, name ? *name : "", decl,
                       decoder.Has(DwarfAttr::kAbstractOrigin));

    if (decl && kind == IndexNode::Kind::kType && ref_kind == IndexNode::SymbolRef::kDwarf)
      types.emplace(std::tuple(&decl.binary(), decl.unit_index(), decl.offset()),
                    indexable_[die.index()]);

    if (kind == IndexNode::Kind::kFunction) {
      DwarfDie origin = decl ? DwarfDie() : decoder.GetReference(DwarfAttr::kAbstractOrigin);
      IndexFunctionNames(*names, die, decl ? decl : origin, decoder, name);
    }

    // Check for "main" function annotation.
    std::optional<bool> is_main_subprogram = decoder.GetBool(DwarfAttr::kMainSubprogram);
    if (kind == IndexNode::Kind::kFunction && is_main_subprogram && *is_main_subprogram)
      main_functions->emplace_back(IndexNode::SymbolRef::kDwarf, dwo_index_, die.ref());
  }
}

void UnitIndexer::IndexFunctionNames(FunctionNameIndex& names, const DwarfDie& die,
                                     const DwarfDie& scope, const DwarfDieDecoder& decoder,
                                     std::optional<const char*> name) {
  const NamedSymbolRef& ref = indexable_[die.index()];
  auto is_direct = [&](DwarfAttr attr) {
    const auto* value = decoder.GetValue(attr);
    return value && value->die() == die;
  };
  auto short_name = [&]() -> const char* {
    // A direct attribute wins in both the attribute decoder and the name lookup.
    if (is_direct(DwarfAttr::kName))
      return name.value_or(nullptr);
    return scope ? die.short_name() : nullptr;
  };

  // The root is the first entry in the unit's DIE table. A declaration at this level may have
  // the whole qualified name in DW_AT_name.
  if ((scope ? scope : die).parent_index() == 0) {
    if (const char* spelling = short_name(); spelling && std::string_view(spelling).contains("::"))
      names.AddQualifiedName(spelling, ref);
  } else if (!ref.name().empty() || short_name()) {
    return;  // The enclosing declarations supply the scope.
  }

  // A linkage name can be the only name available.
  const char* linkage = nullptr;
  if (is_direct(DwarfAttr::kMipsLinkageName))
    linkage = decoder.GetCString(DwarfAttr::kMipsLinkageName).value_or(nullptr);
  else if (is_direct(DwarfAttr::kLinkageName))
    linkage = decoder.GetCString(DwarfAttr::kLinkageName).value_or(nullptr);
  else if (scope)
    linkage = die.linkage_name();
  if (linkage)
    names.AddLinkageName(linkage, ref, ref.name());
}

void UnitIndexer::Index(std::span<IndexNode> roots) {
  if (force_slow_path_) {
    // Index everything with the slow path for testing purposes.
    for (uint32_t i = 0; i < indexable_.size(); i++) {
      if (indexable_[i].should_index())
        AddStandaloneEntryToIndex(i, roots);
    }
  } else {
    // Normal fast-path. This is about 6x faster than the slow path for large programs.
    for (uint32_t i = 0; i < indexable_.size(); i++) {
      if (indexable_[i].should_index())
        AddEntryToIndex(i, roots);
    }
  }
}

IndexNode::Kind UnitIndexer::GetKindForDie(const DwarfDie& die) const {
  switch (die.tag()) {
    case DwarfTag::kSubprogram:
    case DwarfTag::kInlinedSubroutine:
      if (HasAnyAttribute(die, {DwarfAttr::kLowPc, DwarfAttr::kHighPc, DwarfAttr::kRanges}))
        return IndexNode::Kind::kFunction;
      return IndexNode::Kind::kNone;  // Skip functions with no code.

    case DwarfTag::kNamespace:
      return IndexNode::Kind::kNamespace;

    case DwarfTag::kBaseType:
    case DwarfTag::kClassType:
    case DwarfTag::kEnumerationType:
    case DwarfTag::kPtrToMemberType:
    case DwarfTag::kStringType:
    case DwarfTag::kStructureType:
    case DwarfTag::kSubroutineType:
    case DwarfTag::kTypedef:
    case DwarfTag::kUnionType:
      return IndexNode::Kind::kType;

    case DwarfTag::kVariable:
      if (!scanner_.is_inside_function() && HasAnyAttribute(die, {DwarfAttr::kLocation})) {
        // Found variable storage outside of a function (variables inside functions are local so
        // don't get added to the global index).
        // TODO(bug 36671): index function-static variables.
        return IndexNode::Kind::kVar;
      }
      return IndexNode::Kind::kNone;  // Variable with no location.

    case DwarfTag::kMember:
      // Ordinary instance members are not part of the global symbol index.
      if (HasAnyAttribute(die, {DwarfAttr::kConstValue, DwarfAttr::kAbstractOrigin}))
        return IndexNode::Kind::kVar;
      return IndexNode::Kind::kNone;

    case DwarfTag::kTemplateTypeParameter:
    case DwarfTag::kTemplateValueParameter:
      return IndexNode::Kind::kTemplateParameter;

    default:
      // Don't index anything else.
      return IndexNode::Kind::kNone;
  }
}

const char* UnitIndexer::GetDieName(uint32_t index) {
  if (name_decoder_.Decode(scanner_.GetDieAtIndex(index))) {
    if (std::optional<const char*> name = name_decoder_.GetCString(DwarfAttr::kName))
      return *name;
  }
  return "";
}

// NOTE: Changes in this function may require updates in the slow path: AddStandaloneEntryToIndex().
void UnitIndexer::AddEntryToIndex(uint32_t index_me, std::span<IndexNode> roots) {
  // The path to index always ends with the last thing being indexed (the path_ is in reverse).
  path_.clear();
  path_.push_back(&indexable_[index_me]);

  uint32_t cur = index_me;
  if (const auto& declaration = indexable_[index_me].declaration()) {
    // The declaration supplies the name. Most declarations belong to the current unit.
    if (declaration.unit != unit_.GetUnitIndex()) {
      AddStandaloneEntryToIndex(index_me, roots);
      return;
    }
    cur = declaration.index;

    if (indexable_[index_me].name().empty()) {
      // When there's no name, take the name from the declaration.
      if (indexable_[cur].name().empty()) {
        // The declaration has no name because the first pass didn't need to index it. Compute
        // the name now. Caching it on both the declaration and the implementation is useful because
        // many implementation can share the same declaration and this saves multiple name
        // retrievals.
        //
        // Here GetDieName() returns the empty string if there's no name which allows us to cache
        // the lack of a name and not recompute.
        indexable_[cur].set_name(GetDieName(cur));
      }
      indexable_[index_me].copy_name(indexable_[cur]);
    }
  }

  // If at this point we still don't have a name for the thing being indexed, give up trying to
  // index it.
  if (indexable_[cur].name().empty())
    return;

  // Move to the abstract origin if present to start walking the scopes. The abstract origin (if
  // any) encodes the lexical scope (see has_abstract_origin() declaration above).
  if (indexable_[cur].has_abstract_origin()) {
    DwarfDie origin = scanner_.GetDieAtIndex(cur).abstract_origin();
    auto origin_index = unit_.GetIndexForDie(origin);
    if (!origin_index) {
      // The slow path handles an absent origin or an origin in another unit.
      AddStandaloneEntryToIndex(index_me, roots);
      return;
    }
    cur = *origin_index;
  }

  // Goes to the parent. The first item was added above, the loop below will add going up the
  // parent chain from there.
  cur = scanner_.GetParentIndex(cur);

  // Start indexing from here. We may find a cached one that will prevent us from having to
  // go to the root.
  IndexNode* index_from = roots.data();

  // Collect the path from the current item (path_[0]) to its ultimate parent (path_.back()).
  while (cur != DwarfDieScanner::kNoParent && indexable_[cur].should_index()) {
    if (path_.size() > kMaxParentPath)
      return;  // Too many components, consider this item corrupt and don't index.

    if (auto* cached = indexable_[cur].index_node()) {
      index_from = cached;
      if (cached == roots.data())
        path_.push_back(&indexable_[cur]);
      break;
    }
    path_.push_back(&indexable_[cur]);
    cur = scanner_.GetParentIndex(cur);
  }

  if (roots.size() > 1 && index_from == roots.data()) {
    index_from = ShardRoot(roots, path_.size(), [&](size_t i) { return path_[i]->component(); });
    // A top-level scope can live in several shards. Cache a root marker so its children can
    // recover the resolved prefix even when its declaration gave it a different lexical parent.
    auto* first = path_.back();
    first->set_index_node(roots.data());
    index_from = index_from->AddChild(first->kind(), first->name());
    path_.pop_back();
  }

  for (auto* part : Reversed(path_)) {
    index_from = index_from->AddChild(part->kind(), part->name());
    part->set_index_node(index_from);
  }
  // Only the entry itself contributes a reference. Intermediate scopes may be anonymous.
  index_from->AddDie(indexable_[index_me]);
}

// NOTE: Changes in this function may require updates in the fast path: AddEntryToIndex().
void UnitIndexer::AddStandaloneEntryToIndex(uint32_t index_me, std::span<IndexNode> roots) {
  // The declaration and its parent DIEs can belong to another unit.

  // Thing to add to the index.
  NamedSymbolRef& named_ref = indexable_[index_me];

  // Compute the name (avoiding GetDieName()) and the DIE to start indexing from.
  std::string name(named_ref.name());
  DwarfDie die;
  if (const auto& declaration = named_ref.declaration()) {
    // A separate declaration supplies the lexical scope.
    if (declaration.unit == unit_.GetUnitIndex()) {
      die = scanner_.GetDieAtIndex(declaration.index);
    } else if (auto unit = unit_.GetBinary()->GetUnitAtIndex(declaration.unit)) {
      die = unit->GetDieAtIndex(declaration.index);
    }
    if (!die)
      return;
    if (name.empty()) {
      // The declaration can fill in the name if the name is not present on the implementation
      // (normally it's not there).
      const char* n = die.short_name();
      name = n ? n : "";
    }
  } else {
    // When there's no declaration, the name will already have been filled in (if present) to the
    // named_ref.
    die = scanner_.GetDieAtIndex(index_me);
  }

  if (name.empty())
    return;  // This item has no name, can't index it.

  named_ref.set_name(std::move(name));

  // When walking the dependency path, the abstract origin (if any) encodes the lexical scope
  // (see has_abstract_origin() declaration above).
  if (DwarfDie origin = die.abstract_origin())
    die = std::move(origin);

  std::vector<PathComponent> parents;
  while ((die = die.parent())) {
    if (parents.size() > kMaxParentPath)
      return;  // Too deep nesting, give up.

    auto kind = GetKindForDie(die);
    if (kind == IndexNode::Kind::kNone)
      break;  // Hit the top of what we want to index (like the unit).

    const char* n = die.short_name();
    parents.emplace_back(n ? n : "", kind);
  }

  IndexNode* node = roots.data();
  if (roots.size() > 1)
    node = ShardRoot(roots, parents.size() + 1,
                     [&](size_t i) { return i == 0 ? named_ref.component() : parents[i - 1]; });
  for (const auto& part : Reversed(parents))
    node = node->AddChild(part.kind, part.name);
  node->AddChild(named_ref.kind(), named_ref.name(), named_ref);
}

// Bound both phases of the combine by the unit worker limit, including work on the caller.
void RunJobs(WorkerPool& pool, size_t workers, size_t count, auto job) {
  std::atomic<size_t> next = 0;
  auto run = [&] {
    for (;;) {
      size_t i = next.fetch_add(1, std::memory_order_relaxed);
      if (i >= count)
        return;
      job(i);
    }
  };
  WorkerPool::TaskGroup group(pool);
  for (size_t i = 1; i < std::min(workers, count); ++i)
    group.PostTask(run);
  run();
}

using Map = IndexNode::Map;
using Kind = IndexNode::Kind;
constexpr size_t kKinds = static_cast<size_t>(Kind::kEndPhysical);

// Each input has disjoint keys. One task streams them into the destination with ordered hints.
struct MapJoin {
  Map& dest;
  std::vector<Map> inputs;
  size_t keys = 0;

  void Take(Map& source) {
    keys += source.size();
    inputs.emplace_back().swap(source);
  }

  void Run() {
    if (inputs.size() == 1) {
      dest.swap(inputs.front());
      return;
    }
    auto later = [](Map* a, Map* b) { return a->begin()->first > b->begin()->first; };
    std::priority_queue<Map*, std::vector<Map*>, decltype(later)> queue(later);
    for (auto& input : inputs)
      queue.push(&input);
    while (!queue.empty()) {
      Map* source = queue.top();
      queue.pop();
      auto node = source->extract(source->begin());
      dest.insert(dest.end(), std::move(node));
      FX_DCHECK(!node);
      if (!source->empty())
        queue.push(source);
    }
  }
};

void JoinShards(WorkerPool& pool, size_t workers, std::span<IndexNode> shards, IndexNode& root) {
  std::map<Map*, MapJoin> joins;
  auto collect = [&](Map& dest, Map& source) {
    auto& job = joins.try_emplace(&dest, dest).first->second;
    if (!dest.empty())
      job.Take(dest);
    job.Take(source);
  };

  // A top-level name's own shard holds all its references. Other shards can contain that
  // name only as a parent. Gather their child maps at the canonical node and erase the copies.
  // Each child key belongs to just one shard because its first two typed components are fixed.
  for (auto& shard : shards) {
    for (size_t k = 0; k < kKinds; ++k) {
      auto kind = static_cast<Kind>(k);
      auto& map = shard.MapForKind(kind);
      for (auto it = map.begin(); it != map.end();) {
        auto entry = it++;
        auto& [name, node] = *entry;
        if (!node.dies().empty())
          continue;
        auto& owner = shards[PathComponent{name, kind}.Hash() % shards.size()];
        if (&owner == &shard)
          continue;
        auto* parent = owner.AddChild(kind, name);
        for (size_t c = 0; c < kKinds; ++c) {
          auto child_kind = static_cast<Kind>(c);
          if (!std::as_const(node).MapForKind(child_kind).empty())
            collect(parent->MapForKind(child_kind), node.MapForKind(child_kind));
        }
        map.erase(entry);
      }
    }
  }

  // The root keys are now disjoint too. Moving a root map node keeps its separately allocated
  // child maps alive, so jobs can fill those maps while other jobs move their parents.
  for (size_t k = 0; k < kKinds; ++k) {
    auto kind = static_cast<Kind>(k);
    for (auto& shard : shards) {
      auto& source = shard.MapForKind(kind);
      if (!source.empty())
        collect(root.MapForKind(kind), source);
    }
  }
  std::vector<MapJoin*> jobs;
  for (auto& [dest, job] : joins)
    jobs.push_back(&job);
  std::ranges::sort(jobs, std::greater{}, &MapJoin::keys);
  RunJobs(pool, workers, jobs.size(), [&](size_t i) { jobs[i]->Run(); });
}

void RecursiveFindExact(const IndexNode* node, const Identifier& input, size_t input_index,
                        std::vector<IndexNode::SymbolRef>* result) {
  if (input_index == input.components().size()) {
    result->insert(result->end(), node->dies().begin(), node->dies().end());
    return;
  }

  // Recursively search each category in this node.
  const std::string name = input.components()[input_index].GetName(false);
  for (auto* map : {&node->namespaces(), &node->types(), &node->functions(), &node->vars()}) {
    auto found = map->find(name);
    if (found != map->end())  // Got a match for this category.
      RecursiveFindExact(&found->second, input, input_index + 1, result);
  }

  // Also implicitly search anonymous namespaces (without advancing the input index).
  auto found = node->namespaces().find("");
  if (found != node->namespaces().end())
    RecursiveFindExact(&found->second, input, input_index, result);
}

}  // namespace

void Index::IndexSourceFiles(DwarfBinary& binary) {
  SourceFileIndexer source_files(binary);
  LineFilePathResolver resolver;
  for (uint32_t unit = 0; unit < binary.GetNormalUnitCount(); ++unit)
    source_files.ScanUnit(UnitIndex(false, unit), resolver);
  source_files.MergeInto(&files_);
  IndexFileNames();
}

void Index::CreateIndex(WorkerPool& pool, DwarfBinary& binary, int32_t dwo_index,
                        IndexOptions options) {
  SourceFileIndexer source_files(binary);
  std::array<LineFilePathResolver, kMaxUnitWorkers> resolvers;
  std::vector<WorkItem> items;
  for (bool split : {false, true}) {
    uint32_t count = split ? binary.GetDWOUnitCount() : binary.GetNormalUnitCount();
    for (uint32_t i = 0; i < count; ++i) {
      UnitIndex unit(split, i);
      items.push_back(
          {binary.GetUnitSize(unit).value(), [&, unit](const IndexUnit& index, size_t worker) {
             index(*binary.GetUnitAtIndex(unit), dwo_index);
             source_files.ScanUnit(unit, resolvers[worker]);
           }});
    }
  }
  const auto& sections = binary.GetSections();
  RunPass(pool, items, options, sections.line.size() + sections.line_dwo.size());
  source_files.MergeInto(&files_);
  IndexFileNames();
}

void Index::RunPass(WorkerPool& pool, std::vector<WorkItem>& items, IndexOptions options,
                    uint64_t line_bytes) {
  uint64_t total_bytes = line_bytes;
  for (const auto& item : items)
    total_bytes += item.bytes;
  std::stable_sort(items.begin(), items.end(),
                   [](const auto& a, const auto& b) { return a.bytes > b.bytes; });
  size_t worker_count = std::min({items.size(), pool.max_threads(), kMaxUnitWorkers,
                                  options.max_workers.value_or(kMaxUnitWorkers)});
  if (worker_count == 0 || total_bytes < options.min_parallel_bytes)
    worker_count = 1;

  // Merge the four root maps directly on small passes. Sharding costs time on 5.1 MiB of DWO
  // files, but pays off on larger C++ indexes with shared scopes across many units.
  constexpr uint64_t kMinShardedBytes = 6 * 1024 * 1024;
  size_t shard_count = total_bytes < kMinShardedBytes ? 1 : (worker_count < 4 ? worker_count : 32);
  if (worker_count > 1 && options.shard_count_for_testing)
    shard_count = options.shard_count_for_testing;
  std::vector<IndexNode> trees(worker_count == 1 ? 0 : worker_count * shard_count);
  std::vector<std::unique_ptr<Index>> partials;
  if (worker_count > 1) {
    for (size_t i = 0; i < worker_count; ++i)
      partials.push_back(std::make_unique<Index>(function_names_.function_name_parser()));
  }
  {
    std::atomic<size_t> next = 0;
    auto run = [&](size_t worker) {
      Index& partial = worker_count == 1 ? *this : *partials[worker];
      std::span<IndexNode> roots(&root_, 1);
      if (worker_count > 1)
        roots = std::span(trees).subspan(worker * shard_count, shard_count);
      IndexUnit index = [&](const DwarfUnit& unit, int32_t file_index) {
        partial.IndexCompileUnit(unit, file_index, options.force_slow_path, roots);
      };
      for (;;) {
        size_t i = next.fetch_add(1, std::memory_order_relaxed);
        if (i >= items.size())
          return;
        items[i].run(index, worker);
      }
    };
    WorkerPool::TaskGroup group(pool);
    for (size_t i = 0; i < worker_count; ++i) {
      if (worker_count == 1)
        run(i);
      else
        group.PostTask([&run, i] { run(i); });
    }
  }

  if (worker_count == 1)
    return;
  if (shard_count == 1) {
    auto& maps = root_.child_maps();
    RunJobs(pool, worker_count, maps.size(), [&](size_t k) {
      for (auto& tree : trees)
        tree.MergeInto(static_cast<Kind>(k), maps[k]);
    });
  } else {
    RunJobs(pool, worker_count, shard_count, [&](size_t shard) {
      for (size_t worker = 1; worker < worker_count; ++worker)
        trees[shard].MergeFrom(trees[worker * shard_count + shard]);
    });
    JoinShards(pool, worker_count, std::span(trees).first(shard_count), partials.front()->root_);
  }
  for (auto& partial : partials)
    MergeFrom(*partial);
}

void Index::MergeFrom(Index& from) {
  root_.MergeFrom(from.root_);
  function_names_.MergeFrom(from.function_names_);
  type_specifications_.merge(from.type_specifications_);
  main_functions_.insert(main_functions_.end(), from.main_functions_.begin(),
                         from.main_functions_.end());
  size_t middle = dwo_refs_.size();
  std::ranges::move(from.dwo_refs_, std::back_inserter(dwo_refs_));
  if (middle && middle < dwo_refs_.size() &&
      dwo_refs_[middle].unit_index < dwo_refs_[middle - 1].unit_index)
    std::ranges::inplace_merge(dwo_refs_, dwo_refs_.begin() + middle, {},
                               &SkeletonUnit::unit_index);
}

void Index::Finalize() {
  function_names_.SortDwarfRefs();
  std::ranges::sort(main_functions_);
}

void Index::DumpFileIndex(std::ostream& out) const {
  for (const auto& [filename, file_index_entry] : file_name_index_) {
    const auto& [filepath, compilation_units] = *file_index_entry;
    out << filename << " -> " << filepath << " -> " << compilation_units.size() << " units\n";
  }
}

std::vector<IndexNode::SymbolRef> Index::FindExact(const Identifier& input) const {
  std::vector<IndexNode::SymbolRef> result;
  RecursiveFindExact(&root_, input, 0, &result);
  return result;
}

std::vector<std::string> Index::FindFileMatches(std::string_view name) const {
  std::string_view name_last_comp = ExtractLastFileComponent(name);

  std::vector<std::string> result;

  // Search all files whose last component matches (the input may contain more than one component).
  FileNameIndex::const_iterator iter = file_name_index_.lower_bound(name_last_comp);
  while (iter != file_name_index_.end() && iter->first == name_last_comp) {
    const auto& pair = *iter->second;
    if (PathEndsWith(pair.first, name))
      result.push_back(pair.first);
    ++iter;
  }

  return result;
}

std::vector<std::string> Index::FindFilePrefixes(const std::string& prefix) const {
  std::vector<std::string> result;

  auto found = file_name_index_.lower_bound(prefix);
  while (found != file_name_index_.end() && debug::StringStartsWith(found->first, prefix)) {
    result.push_back(std::string(found->first));
    ++found;
  }
  return result;
}

const std::vector<UnitIndex>* Index::FindFileUnitIndices(const std::string& name) const {
  auto found = files_.find(name);
  if (found == files_.end())
    return nullptr;
  return &found->second;
}

size_t Index::CountSymbolsIndexed() const { return RecursiveCountDies(root_); }

void Index::IndexCompileUnit(const DwarfUnit& unit, int32_t dwo_index, bool force_slow_path) {
  IndexCompileUnit(unit, dwo_index, force_slow_path, std::span(&root_, 1));
}

void Index::IndexCompileUnit(const DwarfUnit& unit, int32_t dwo_index, bool force_slow_path,
                             std::span<IndexNode> roots) {
  DwarfDie unit_die = unit.GetUnitDie(DwarfDie::Load::kRootOnly);
  if (!unit_die.is_valid())
    return;

  auto context = unit.GetBinary()->GetUnitContext(unit_die);
  if (context && context.value()->is_skeleton()) {
    // The companion supplies the symbols, even when the skeleton has children.
    const auto& skeleton = *context.value();
    if (auto name = skeleton.dwo_name()) {
      auto index = unit.GetUnitIndex();
      auto pos = dwo_refs_.end();
      if (!dwo_refs_.empty() && index < dwo_refs_.back().unit_index)
        pos = std::ranges::upper_bound(dwo_refs_, index, {}, &SkeletonUnit::unit_index);
      dwo_refs_.insert(pos, {.unit_index = index,
                             .dwo_id = skeleton.dwo_id(),
                             .dwo_name = std::string(*name),
                             .comp_dir = std::string(skeleton.compilation_dir().value_or(""))});
    }
  } else {
    // Normal compilation unit.
    UnitIndexer indexer(unit, dwo_index);
    indexer.set_force_slow_path(force_slow_path);

    indexer.Scan(&main_functions_, &function_names_, type_specifications_);
    indexer.Index(roots);
  }

  // Evict the unit's DIE table immediately after indexing so transient parse structures do not
  // accumulate across all compilation units during indexing.
  unit.ClearDieCache();
}

void Index::IndexFileNames() {
  for (FileIndex::const_iterator iter = files_.begin(); iter != files_.end(); ++iter)
    file_name_index_.insert(std::make_pair(ExtractLastFileComponent(iter->first), iter));
}

}  // namespace zxdb
