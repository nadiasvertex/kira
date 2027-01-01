#include "checker.h"
#include "src/parser/ast_clone.h"

// ==========================================================================
//  Iterators as collections
//
//  A type that implements `iterator[E]` implements `into_iterator[E]`, with
//  an `into_iter` that returns the iterator itself, unless the program says
//  otherwise in an impl of its own (ch. 21). An impl for every iterator could
//  not be written in the library: bounds do not keep two impls apart, so it
//  would overlap every other impl of the trait.
//
//  The compiler writes one impl of `into_iterator` for each impl of
//  `iterator` that has no other. It is an impl like any other from there on:
//  bounds, projections, method calls and both backends need to know nothing
//  of it. A type parameter bounded by `iterator[E]` has the trait as a fact
//  (`checker::facts_of`), and what its `iter` is stays open, since the type
//  it stands for may have an impl of its own.
// ==========================================================================

namespace cinder::semantic::detail {

namespace {

auto pattern_of(const impl_record &one) -> std::vector<type_id> {
  auto header = std::vector<type_id>{one.target};
  header.insert(header.end(), one.args.begin(), one.args.end());
  return header;
}

auto named(std::string name, source_span span) -> ast::ptr<ast::named_type> {
  auto type = ast::make<ast::named_type>();
  type->span = span;
  type->path.push_back(std::move(name));
  return type;
}

/// `type iter = self` and `def into_iter(self: self) -> self: self`.
auto own_collection_items(source_span span) -> std::vector<ast::ptr<ast::node>> {
  auto iter = ast::make<ast::associated_type_def_node>();
  iter->span = span;
  iter->value.span = span;
  iter->value.name = "iter";
  iter->value.type = named("self", span);

  auto self = ast::make<ast::binding_pattern>();
  self->span = span;
  self->name = "self";
  auto param = ast::param{};
  param.span = span;
  param.pattern = std::move(self);
  param.type_annotation = named("self", span);
  auto value = ast::make<ast::ident_expr>();
  // A name longer in the source than it is spelled is a variant's (`@none`).
  value->span = source_span{span.start, span.start};
  value->name = "self";
  auto method = ast::make<ast::func_decl>();
  method->span = span;
  method->name = "into_iter";
  method->params.push_back(std::move(param));
  method->return_type = named("self", span);
  method->body_expr = std::move(value);

  auto items = std::vector<ast::ptr<ast::node>>{};
  items.push_back(std::move(iter));
  items.push_back(std::move(method));
  return items;
}

} // namespace

auto checker::own_collections_on() -> bool {
  return index_.find_module("std.iter") != nullptr &&
         standard_trait("iterator") != nullptr &&
         standard_trait("into_iterator") != nullptr;
}

auto checker::is_own_collection(const ast::impl_decl &impl) const -> bool {
  const auto record = impl_of_decl_.find(&impl);
  return record != impl_of_decl_.end() && record->second->by_rule;
}

auto checker::settle_own_collections() -> void {
  if (!own_collections_on()) {
    return;
  }
  index_impls();
  // Copies: an impl made here joins the second list.
  auto iterators = impls_by_trait_[standard_trait("iterator")];
  const auto collections = impls_by_trait_[standard_trait("into_iterator")];
  std::erase_if(iterators, [](const impl_record *one) -> bool {
    return one->ref.decl == nullptr;
  });
  std::ranges::sort(iterators, {}, [](const impl_record *one) {
    return std::tuple{static_cast<file_id_type>(one->ref.file_id),
                      one->ref.decl->span.start, one->ref.module_name};
  });
  for (auto *iterator : iterators) {
    if (!read_impl_header(*iterator) ||
        session_.types_.entry(iterator->target).kind ==
            type_kind::unknown_kind ||
        session_.types_.entry(iterator->target).kind == type_kind::error_kind ||
        is_blanket_target(iterator->target) || iterator->args.size() != 1 ||
        session_.types_.entry(iterator->args.front()).kind ==
            type_kind::unknown_kind ||
        iterator->args.front() == k_error_type) {
      continue; // late, or reported where it is written
    }
    impl_record *own = nullptr;
    auto waits = false;
    for (auto *one : collections) {
      if (one->by_rule || one->ref.decl == nullptr) {
        continue;
      }
      if (!read_impl_header(*one)) {
        waits = waits || may_be_type(one->target, iterator->target);
      } else if (own == nullptr &&
                 impl_headers_overlap(pattern_of(*one), pattern_of(*iterator))) {
        own = one;
      }
    }
    if (waits) {
      continue;
    }
    const auto known = own_collections_.find(iterator->ref.decl);
    if (known != own_collections_.end() &&
        (known->second == nullptr || own == nullptr)) {
      continue;
    }
    if (known != own_collections_.end()) {
      withdraw_own_collection(*known->second);
    }
    own_collections_.insert_or_assign(
        iterator->ref.decl,
        own == nullptr ? add_own_collection(*iterator) : nullptr);
    if (own != nullptr && !covers_iterator(*own, *iterator)) {
      report_partial_collection(*own, *iterator);
    }
  }
}

auto checker::add_own_collection(const impl_record &iterator) -> impl_record * {
  auto header = ast::clone_impl_header(*iterator.ref.decl);
  if (!header.has_value()) {
    auto diag = diagnostic(
        diagnostic_level::error,
        std::format("cannot make `{}` a collection of its own elements",
                    session_.types_.display(iterator.target)),
        iterator.ref.file_id);
    diag.with_label(header.error().span, header.error().message);
    emit_diag(diag);
    return nullptr;
  }
  auto &impl = **header;
  auto *trait = ast::as<ast::named_type>(impl.trait_type.get());
  trait->path = {"into_iterator"};
  impl.documentation = {};
  impl.items = own_collection_items(trait->span);
  const auto *decl = header->get();
  functor_.synthetic_nodes_.push_back(ast::ptr<ast::node>(std::move(*header)));

  auto &members = index_.modules[iterator.ref.module_name];
  const auto ref = impl_ref{.decl = decl,
                            .module_name = iterator.ref.module_name,
                            .file_id = iterator.ref.file_id};
  members.impls.push_back(ref);
  cache_.trait_of_impl_.emplace(decl, standard_trait("into_iterator"));
  auto *record = add_impl_record(members, ref);
  record->by_rule = true;
  // First, since a value in the header may run code that looks at every impl,
  // and must find this one being read.
  static_cast<void>(read_impl_header(*record));
  // Its only method is written, so there is no default to check.
  auto defaults = std::vector<const ast::func_decl *>{};
  register_impl_methods(members, ref, defaults);
  session_.synthesized_item_splices_.push_back(synthesized_item_splice{
      .impl = decl, .owner_module = iterator.ref.module_name});
  return record;
}

auto checker::withdraw_own_collection(impl_record &made) -> void {
  made.withdrawn = true;
  std::erase(impls_by_trait_[made.trait], &made);
  std::erase_if(index_.modules[made.ref.module_name].impls,
                [&](const impl_ref &one) { return one.decl == made.ref.decl; });
  std::erase_if(session_.synthesized_item_splices_,
                [&](const synthesized_item_splice &one) {
                  return one.impl == made.ref.decl;
                });
}

auto checker::covers_iterator(impl_record &collection,
                              const impl_record &iterator) -> bool {
  const auto &decl = *iterator.ref.decl;
  return in_module_context(
      *iterator.module, iterator.ref.file_id, [&] -> bool {
        push_type_params(decl.type_params);
        const auto own_facts = declaration_facts{*this};
        record_declared_facts(decl.type_params, &decl.where_constraints);
        const auto match =
            match_impl(collection, iterator.target, iterator.args);
        const auto covers = match.has_value() && match->certain &&
                            !unmet_impl_bound(*match).has_value();
        pop_type_params();
        return covers;
      });
}

auto checker::report_partial_collection(const impl_record &collection,
                                        const impl_record &iterator) -> void {
  const auto shown = session_.types_.display(iterator.target);
  const auto spelled = display_fact(
      type_fact{.trait = collection.trait, .args = iterator.args});
  auto diag = diagnostic(
      diagnostic_level::error,
      std::format("this impl of `into_iterator` is for only a part of what is "
                  "an iterator as `{}`",
                  shown),
      collection.ref.file_id);
  diag.with_label(impl_report_span(*collection.ref.decl),
                  "does not serve all of them");
  diag.children.push_back(
      diagnostic(diagnostic_level::note,
                 std::format("`{}` is an iterator by this impl", shown),
                 iterator.ref.file_id)
          .with_label(iterator.ref.decl->trait_type->span, "declared here"));
  diag.with_note("An iterator is its own collection unless an impl of "
                 "`into_iterator` says otherwise, and generic code relies on "
                 "every iterator being a collection. One impl has to say it "
                 "for all that an impl of `iterator` is for.");
  diag.with_help(std::format("Write `impl {} for {}` with the parameters and "
                             "the bounds of the impl of `iterator`, or remove "
                             "this impl.",
                             spelled, shown));
  emit_diag(diag);
  if (static_cast<size_t>(collection.ref.file_id) < file_has_errors_.size()) {
    file_has_errors_[collection.ref.file_id] = true;
  }
}

auto checker::check_impl_item(const ast::impl_decl &decl) -> void {
  const auto whole = only_method_ == nullptr;
  const auto errors_before = diag_.error_count();
  check_impl_decl(decl);
  const auto made = own_collections_.find(&decl);
  // What is wrong with the header was reported for the impl itself.
  if (whole && diag_.error_count() == errors_before &&
      made != own_collections_.end() && made->second != nullptr) {
    check_item(*made->second->ref.decl, /*at_module_scope=*/true);
  }
}

} // namespace cinder::semantic::detail
