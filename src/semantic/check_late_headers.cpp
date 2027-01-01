#include "checker.h"

// ==========================================================================
//  Late headers — `extend array[int32, n()]:`
//
//  The headers of `impl` and `extend` blocks say which methods a type has, so
//  they are read before any body is checked. One with a value that only
//  compile-time code can work out cannot be read then: the code has to be
//  checked, and that needs the other headers. So these come last.
//
//  The code may not depend on a block that is itself still to be read, since
//  what it saw would depend on the order. Every lookup that such a block might
//  answer says so (`need_late_impls`, `need_late_methods`), and that is an
//  error.
// ==========================================================================

namespace cinder::semantic::detail {

auto checker::put_off_late_impl(const module_members &members,
                                const impl_ref &impl) -> bool {
  if (late_headers_read_) {
    return false;
  }
  const auto waited = std::exchange(cache_.values_wait_, true);
  auto *record = add_impl_record(members, impl);
  const auto late =
      record != nullptr && !read_impl_header(*record) && record->late;
  cache_.values_wait_ = waited;
  if (late) {
    late_blocks_.push_back(late_block{
        .members = &members, .impl = record, .target = record->target});
  }
  return late;
}

auto checker::header_of(const late_block &block) -> source_location {
  if (block.impl == nullptr) {
    return source_location{.file_id = block.extend.file_id,
                           .span = block.extend.decl->for_type->span};
  }
  const auto &decl = *block.impl->ref.decl;
  return source_location{
      .file_id = block.impl->ref.file_id,
      .span = decl.for_type != nullptr
                  ? decl.trait_type->span.merge(decl.for_type->span)
                  : decl.trait_type->span};
}

auto checker::may_be_type(type_id pattern, type_id concrete) -> bool {
  if (pattern == concrete) {
    return true;
  }
  const auto open = [this](type_id type) -> bool {
    const auto kind = session_.types_.entry(type).kind;
    return type == k_error_type || session_.types_.is_unknown(type) ||
           kind == type_kind::type_param_kind ||
           kind == type_kind::param_app_kind ||
           kind == type_kind::symbolic_value_kind;
  };
  return open(pattern) || open(concrete) ||
         may_be_type(session_.types_.entry(pattern),
                     session_.types_.entry(concrete));
}

auto checker::may_be_type(const type_entry &pattern, const type_entry &concrete)
    -> bool {
  if (pattern.decl != concrete.decl ||
      (pattern.decl == nullptr && pattern.name != concrete.name)) {
    return false;
  }
  if (pattern.kind == type_kind::ctor_ref_kind ||
      concrete.kind == type_kind::ctor_ref_kind) {
    return true;
  }
  if (pattern.kind != concrete.kind ||
      pattern.kind == type_kind::const_value_kind ||
      pattern.args.size() != concrete.args.size()) {
    return false;
  }
  for (std::size_t i = 0; i < pattern.args.size(); ++i) {
    if (!may_be_type(pattern.args[i], concrete.args[i])) {
      return false;
    }
  }
  return may_be_type(pattern.result, concrete.result);
}

auto checker::need_late_block(const late_block &block) -> void {
  if (cache_.surveying_types_) {
    // The survey is taken again; what it says of the type is not kept.
    ++cache_.missing_constants_;
    return;
  }
  auto need = late_need{.block = header_of(block),
                        .keyword = block.impl != nullptr ? "impl" : "extend",
                        .reader = reading_late_};
  if (!std::ranges::contains(late_needs_, need)) {
    late_needs_.push_back(std::move(need));
  }
}

auto checker::need_late_impls(type_id type, const ast::trait_decl *trait)
    -> void {
  if (late_headers_read_ || trait == nullptr) {
    return;
  }
  // An iterator is its own collection, so an impl of `iterator` may be one.
  if (trait == standard_trait("into_iterator")) {
    need_late_impls(type, standard_trait("iterator"));
  }
  const auto known = impls_by_trait_.find(trait);
  if (known == impls_by_trait_.end()) {
    return;
  }
  // By the records and not by `late_blocks_`, which is still being filled when
  // one header asks for an impl of another. A copy: reading a header can add
  // the impls of another module.
  const auto records = known->second;
  for (auto *record : records) {
    if (record->ref.decl != nullptr && !read_impl_header(*record) &&
        record->late && may_be_type(record->target, type)) {
      need_late_block(late_block{.members = record->module,
                                 .impl = record,
                                 .target = record->target});
    }
  }
}

auto checker::need_late_methods(const type_entry &type, std::string_view name)
    -> void {
  const auto declares = [&](const auto &items) -> bool {
    return std::ranges::any_of(items, [&](const auto &item) -> bool {
      const auto *method = ast::as<const ast::func_decl>(item.get());
      return method != nullptr && method->name == name;
    });
  };
  for (const auto &block : late_blocks_) {
    const auto has_method =
        block.impl != nullptr ? declares(block.impl->trait->items)
                              : declares(block.extend.decl->items);
    if (has_method &&
        (session_.types_.is_unknown(block.target) ||
         may_be_type(session_.types_.entry(block.target), type))) {
      need_late_block(block);
    }
  }
}

auto checker::report_late_needs() -> void {
  for (const auto &need : std::exchange(late_needs_, {})) {
    auto diag = diagnostic(
        diagnostic_level::error,
        std::format("this `{}` is needed before its first line can be read",
                    need.keyword),
        need.block.file_id);
    diag.with_label(need.block.span,
                    "a value here has to be computed, so this block is added "
                    "after the others");
    if (need.reader.has_value()) {
      diag.children.push_back(
          diagnostic(diagnostic_level::note, "it is needed to compute a value "
                                             "in this line",
                     need.reader->file_id)
              .with_label(need.reader->span, "computed first"));
    }
    diag.with_help(std::format(
        "Write the value as a number or as a `static let` made of numbers, or "
        "compute it with code that does not use what this `{}` adds.",
        need.keyword));
    emit_diag(diag);
    if (static_cast<std::size_t>(need.block.file_id) <
        file_has_errors_.size()) {
      file_has_errors_[need.block.file_id] = true;
    }
  }
}

auto checker::read_late_headers() -> void {
  report_late_needs();
  std::ranges::sort(late_blocks_, {}, [](const late_block &block) {
    const auto header = header_of(block);
    return std::pair(header.file_id, header.span.start);
  });
  for (std::size_t i = 0; i < late_blocks_.size(); ++i) {
    const auto block = late_blocks_[i];
    reading_late_ = header_of(block);
    const auto before = diag_.mark();
    const auto failing_before = file_has_errors_;
    const auto needs_before = late_needs_.size();
    if (block.impl != nullptr) {
      // A copy: the block stays as it was until every value is known.
      auto record = *block.impl;
      static_cast<void>(resolve_impl_header(record));
    } else {
      static_cast<void>(resolve_extend_target(block.extend));
    }
    if (late_needs_.size() != needs_before) {
      // What was reported follows from the missing block. The file is not
      // failing yet either, or the values after this one would go unchecked.
      diag_.take_back_to(before);
      file_has_errors_ = failing_before;
    }
    reading_late_.reset();
  }
  report_late_needs();

  late_headers_read_ = true;
  const auto blocks = std::exchange(late_blocks_, {});
  if (blocks.empty()) {
    return;
  }
  for (const auto &block : blocks) {
    if (block.impl != nullptr) {
      block.impl->late = false;
      block.impl->header = impl_record::stage::unread;
    }
  }
  for (const auto &block : blocks) {
    if (block.impl != nullptr) {
      const auto ref = block.impl->ref;
      register_impl_methods(*block.members, ref, late_defaults_);
    } else {
      register_extend_methods(*block.members, block.extend);
    }
  }
  // The facts about each type were worked out without these blocks.
  comptime_.bound_table_impls = static_cast<std::size_t>(-1);
  comptime_.derived_type_count = 0;
  validate_extend_methods();
  for (const auto &block : blocks) {
    if (block.impl != nullptr) {
      const auto ref = block.impl->ref;
      record_impl_coherence(ref);
    }
  }
  settle_own_collections();
  for (const auto *decl : std::exchange(late_defaults_, {})) {
    check_trait_default(*decl);
  }
}

} // namespace cinder::semantic::detail
