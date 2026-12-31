#include "checker.h"
#include "src/core/buildable.h"
#include "src/parser/ast_traversal.h"
#include "src/semantic/emit_builder.h"

#include <set>

namespace cinder::semantic {
namespace detail {

checker::checker(program_index &index, diagnostic_bag &diag,
                 std::vector<bool> &file_has_errors)
    : index_(index), diag_(diag), file_has_errors_(file_has_errors),
      comptime_eval_(diag, 0) {
  session_.types_.set_projector(
      [this](type_id subject, const ast::trait_decl &trait,
             std::vector<type_id> args, std::string_view assoc) -> type_id {
        return project(subject, trait, args, assoc);
      });
  // A default is a candidate the queue offers once everything else has
  // stalled, not a rule inside the solver. The candidate travels in the
  // obligation's payload, so this resolver does not know what `int32` is
  // for or which leaf asked — which is what keeps "an unconstrained
  // integer literal is `int32`" a statement about the language rather than
  // a branch in the unifier.
  leaf_queue_.set_resolver(
      infer::obligation_kind::defaulting,
      [this](const infer::obligation &goal) -> infer::obligation_report {
        // The literal's leaf may have been merged with another that is
        // just as open (an argument with the parameter of the call it is
        // passed to); the default then answers for both.
        const auto leaf = leaf_ctxt_.shallow_resolve(goal.watches.front());
        if (!leaf_ctxt_.is_meta(leaf)) {
          // Something real arrived while this was waiting. The default
          // loses, which is the only reason it is last.
          return {.outcome = infer::obligation_outcome::discharged};
        }
        // `5` tied to `1.5` is a float whichever of the two is asked first.
        auto candidate = static_cast<type_id>(goal.payload);
        if (leaf_ctxt_.is_open_number(leaf) &&
            !open_number_takes(leaf, candidate)) {
          candidate = default_number(leaf);
        }
        // A candidate that will not bind has simply lost — it is a *last
        // resort*, not a requirement, so "this default does not apply
        // here" is a discharge and not a failure. Reporting it as a
        // failure aborts the whole flush, and every later literal that
        // would have taken `int32` is left open by the one that could
        // not: one leaf's refusal became every leaf's.
        if (leaf_ctxt_.bind(leaf, candidate, infer::k_no_cause)) {
          defaulted_leaves_.insert(leaf);
        }
        return {.outcome = infer::obligation_outcome::discharged};
      });
}

/// Hands the session's interned types and per-expression type map to the
/// caller, once `run` has finished. Moves both out of the checker, so call
/// this at most once, after `run` returns.
/// Everything the checker synthesized that must outlive it: the compile-
/// time evaluator's quoted fragments, plus the desugared body of every
/// `try_from`. Both are pointed at by `spliced_fragments`, which lowering
/// reads long after the checker is gone.
auto checker::take_synthesized_fragments() -> ast::ptr_vec<ast::node> {
  auto fragments = comptime_eval_.take_synthesized_fragments();
  for (auto &fragment : session_.proof_fragments_) {
    fragments.push_back(std::move(fragment));
  }
  session_.proof_fragments_.clear();
  for (auto &restated : session_.restated_defaults_) {
    fragments.push_back(std::move(restated));
  }
  session_.restated_defaults_.clear();
  for (auto &retired : session_.retired_static_nodes_) {
    fragments.push_back(std::move(retired));
  }
  session_.retired_static_nodes_.clear();
  return fragments;
}

/// Supplies the module graph for validating module-rooted dotted paths
/// (see `validate_module_path`).
auto checker::set_module_graph(const module_session_index &session_index,
                               const semantic_resolution_index &semantic_index)
    -> void {
  session_.session_index_ = &session_index;
  session_.semantic_index_ = &semantic_index;
}

auto checker::report_unbuilt(core::unbuilt feature, file_id_type file,
                             source_span span) -> void {
  const auto text = core::describe(feature);
  auto diag =
      diagnostic(diagnostic_level::error,
                 std::format("{} is not supported yet", text.what), file);
  diag.with_label(span, "not supported yet");
  diag.with_note("this is a gap in the compiler, not a mistake in your "
                 "program");
  diag.with_help(std::string(text.help));
  emit_diag(diag);
  if (checking_symbolic() == nullptr &&
      static_cast<size_t>(file) < file_has_errors_.size()) {
    file_has_errors_[file] = true;
  }
}

auto checker::report_unbuilt_template(const core::emission_gap &gap,
                                      file_id_type file) -> void {
  auto diag = diagnostic(
      diagnostic_level::error,
      std::format("internal compiler error: could not check who owns what in "
                  "the generic function `{}`",
                  gap.function),
      file);
  diag.with_label(gap.span,
                  std::format("{}: {}", gap.construct, gap.detail));
  diag.with_note("this is a bug in the compiler, not in your program; please "
                 "report it with this program");
  emit_diag(diag);
  if (static_cast<size_t>(file) < file_has_errors_.size()) {
    file_has_errors_[file] = true;
  }
}

/// Reports each function the emitter could not build because something in it
/// has no type, or because it uses a feature the compiler does not build yet.
/// The ownership check reads only what was built, so a template that was not
/// is reported too, whether or not the program instantiates it: with the
/// user's mistake where there is one, and as the compiler's own failure
/// otherwise. A template that only its instances can be checked for
/// (`emission_gap::per_instance`) is not. An `intrinsic def`'s signature is
/// not code.
auto checker::report_gaps(std::span<const core::emission_gap> gaps,
                          const std::vector<parsed_module> &inputs,
                          const semantic_options &options) -> void {
  // A functor instance's module has no file of its own; its gap is reported
  // against the first input, as lowering failures were.
  const auto fallback =
      inputs.empty() ? file_id_type{0} : inputs.front().file_id;
  // A template and each of its instances can miss the same type.
  auto reported = std::set<std::pair<file_id_type, std::size_t>>{};
  for (const auto &gap : gaps) {
    if (gap.item == core::emission_gap::item_kind::intrinsic ||
        gap.per_instance) {
      continue;
    }
    const auto file = gap.file_id.value_or(fallback);
    if (gap.feature.has_value()) {
      report_unbuilt(*gap.feature, file, gap.span);
      continue;
    }
    if (!options.report_unsettled_types) {
      continue;
    }
    if (gap.unsettled == core::unsettled_part::none) {
      if (gap.in_template) {
        report_unbuilt_template(gap, file);
      }
      continue;
    }
    if (!reported.emplace(file, gap.span.start).second) {
      continue;
    }
    if (gap.unsettled == core::unsettled_part::branch) {
      auto undecided =
          diagnostic(diagnostic_level::error,
                     "cannot decide this `static if` at compile time", file);
      undecided.with_label(gap.span, gap.detail);
      undecided.with_help("The condition can use type parameters, `static` "
                          "values, and functions that can run at compile "
                          "time. Use an ordinary `if` for anything else.");
      emit_diag(undecided);
      if (static_cast<size_t>(file) < file_has_errors_.size()) {
        file_has_errors_[file] = true;
      }
      continue;
    }
    if (gap.unsettled == core::unsettled_part::endless_default) {
      auto endless = diagnostic(diagnostic_level::error, gap.detail, file);
      endless.with_label(gap.span, "this call leaves out the argument");
      endless.with_help("Each call that leaves the argument out reads the "
                        "default, and the default makes such a call itself. "
                        "Pass the argument in the default's own call.");
      emit_diag(endless);
      if (static_cast<size_t>(file) < file_has_errors_.size()) {
        file_has_errors_[file] = true;
      }
      continue;
    }
    const auto of_result = gap.unsettled == core::unsettled_part::result;
    auto diag = diagnostic(
        diagnostic_level::error,
        of_result ? std::format("cannot tell what `{}` returns", gap.function)
                  : std::string("cannot tell the type of this expression"),
        file);
    diag.with_label(gap.span, gap.detail);
    diag.with_help(
        of_result
            ? "Write the return type after the parameters, like `-> int32`."
            : "Write the type where the value is made, for example "
              "`let x: int32 = ...`. If the type is already written "
              "there, the compiler has missed it, and that is a bug "
              "worth reporting.");
    emit_diag(diag);
    if (static_cast<size_t>(file) < file_has_errors_.size()) {
      file_has_errors_[file] = true;
    }
  }
}

auto checker::finish(const std::vector<parsed_module> &inputs,
                     const semantic_options &options) -> checker_output {
  auto out = checker_output{};
  out.fmt_types = resolve_fmt_runtime_types();
  settle_interned_types();
  if (diag_.error_count() == 0) {
    report_infinite_values();
  }
  resolve_every_drop_plan();
  settle_symbolic_calls();
  // That replays template calls too (`list[T]::drop` calling
  // `mem::free[T]`), after `run_impl`'s own check ran.
  check_replayed_template_args();
  // The impl table for the core verifier's bound rules, once every impl is
  // registered.
  out.bounds = build_bound_table();

  // The records stay as the checker wrote them: a type recorded at the node
  // that minted a leaf is still the leaf, and a refinement is still there.
  // The emitter settles each type it reads (`lowering_type`), so nothing
  // after the checker sees an inference variable or a refinement. Settling
  // interns the solved types, so the shapes and the copy question are
  // answered as the emitter meets them, and the type-wide facts below are
  // computed once it is done.
  out.shapes = compute_aggregate_shapes();
  out.open_shapes = compute_open_aggregate_shapes();
  const auto tables = emit_tables{.shapes = out.shapes,
                                  .open_shapes = out.open_shapes,
                                  .classes = out.classes,
                                  .fmt_types = out.fmt_types};
  auto source = live_source(/*compile_time=*/false, tables);
  source.copy_type = [this](type_id id, std::span<const type_id> here)
      -> bool { return copies(id, here); };
  source.add_shapes = [this, &out]() -> void {
    add_aggregate_shapes(out.shapes, /*settled_only=*/false);
    add_aggregate_shapes(out.open_shapes, /*settled_only=*/false,
                         /*open=*/true);
  };
  if (diag_.error_count() == 0) {
    out.core = core::emit_program(
        source, inputs, file_has_errors_,
        core::emit_options{.contract_checks = options.contract_checks},
        &comptime_.modules);
    out.core.held_errors = comptime_eval_.held_errors();
    // A static whose value is missing would be reported as a gap.
    if (!out.core.held_errors.empty()) {
      std::ranges::move(comptime_.held_expressions,
                        std::back_inserter(out.core.compile_time_modules));
    } else {
      report_gaps(out.core.gaps, inputs, options);
      report_gaps(out.core.compile_time_gaps, inputs, options);
      report_gaps(out.core.trait_default_gaps, inputs, options);
    }
  }
  comptime_.functions.clear();
  comptime_.modules.clear();
  comptime_.held_expressions.clear();
  if (options.inspect) {
    options.inspect(session_records{.source = source,
                                    .node_files = session_.node_files_});
  }

  // A closure's drop plan does not depend on its signature, so every `fn`
  // type gets one, including those settling interned.
  for (std::size_t raw = 0; raw < session_.types_.count(); ++raw) {
    const auto id = static_cast<type_id>(raw);
    auto scratch = std::unordered_set<type_id>{};
    if (session_.types_.entry(id).kind == type_kind::fn_kind &&
        !session_.drop_plans_.contains(id) && !mentions_type_var(id, scratch)) {
      session_.drop_plans_.emplace(
          id, drop_plan{.closure_glue = session_.closure_glue_type_});
    }
  }
  source.add_shapes();
  // Which interned types carry a view, for the ownership check's view-borrow
  // lifetimes. Computed after emission, so the types it interned are
  // classified too.
  const auto type_count = session_.types_.count();
  auto own_borrow_bearing =
      compute_borrow_bearing_types(type_count, /*params_bear=*/false);
  auto reach = type_classes{};
  compute_reach_types(type_count, own_borrow_bearing, reach);
  out.classes.borrow_bearing_types = compute_borrow_bearing_types(type_count);
  out.classes.mut_bearing_types = compute_borrow_bearing_types(
      type_count, /*params_bear=*/true, /*mutable_only=*/true);
  out.classes.cell_types = compute_cell_types(type_count);
  out.classes.own_borrow_bearing_types = std::move(own_borrow_bearing);
  out.classes.classified_types = type_count;
  out.classes.pointee_types = std::move(reach.pointee_types);
  out.classes.owned_components = std::move(reach.owned_components);
  out.classes.copy_when = copies_by_parts();
  out.classes.copy_type_params = everywhere_copied();

  session_.types_.set_projector(nullptr);
  out.types = std::move(session_.types_);
  out.drop_plans = std::move(session_.drop_plans_);
  out.overrides = std::move(session_.program_overrides_);
  out.instance_sites = std::move(session_.instance_sites_);
  out.trait_method_signatures = std::move(trait_method_signatures_);
  out.impl_trait_methods = std::move(impl_trait_methods_);
  out.static_global_defs = std::move(session_.static_global_defs_);
  out.static_global_owners = std::move(session_.static_global_owners_);
  out.synthesized_decls = std::move(session_.synthesized_decls_);
  out.synthesized_lambdas = std::move(synthesized_lambdas_);
  out.synthesized_functor_nodes = std::move(functor_.synthetic_nodes_);
  out.synthesized_types = std::move(session_.synthesized_types_);
  out.synthesized_fragments = take_synthesized_fragments();
  out.static_referents = std::move(session_.static_referents_);
  out.static_conversion_literals =
      std::move(session_.static_conversion_literals_);
  if (diag_.error_count() == 0) {
    report_gaps(core::find_unbuilt(out.core, core::facts_of(out)), inputs,
                options);
  }
  return out;
}

/// Resolves `std.fmt`'s runtime-support types (`format_spec`, `align_mode`,
/// `sign_mode`) into `type_id`s for `hir::lower` — see
/// `fmt_runtime_types`'s doc comment for why this can't
/// just be a lookup lowering does itself. A no-op (all-zero) result if
/// `std.fmt` isn't part of this session at all.
auto checker::resolve_fmt_runtime_types() -> fmt_runtime_types {
  auto result = fmt_runtime_types{};
  const auto *fmt_module = index_.find_module("std.fmt");
  if (fmt_module == nullptr) {
    return result;
  }
  const auto resolve = [&](std::string_view name) -> type_id {
    const auto it = fmt_module->types.find(std::string(name));
    if (it == fmt_module->types.end() || it->second.decl == nullptr) {
      return 0;
    }
    return session_.types_.user_type(*it->second.decl, "std.fmt", {});
  };
  result.format_spec = resolve("format_spec");
  result.align_mode = resolve("align_mode");
  result.sign_mode = resolve("sign_mode");
  result.str_type = session_.types_.builtin("str");
  if (const auto string = owned_string_type();
      session_.types_.is_owned_string(string)) {
    result.string_type = string;
    if (const auto *method = find_method(session_.types_.entry(string),
                                         "as_str", string)) {
      result.string_as_str = method->decl;
    }
  }
  result.int64_type = session_.types_.builtin("int64");
  result.uint64_type = session_.types_.builtin("uint64");
  result.uint32_type = session_.types_.builtin("uint32");
  result.uint8_type = session_.types_.builtin("uint8");
  result.float64_type = session_.types_.builtin("float64");
  if (result.align_mode != 0) {
    result.option_align_mode =
        session_.types_.builtin_generic("option", {result.align_mode});
  }
  result.option_usize =
      session_.types_.builtin_generic("option", {usize_type()});
  return result;
}

/// The interned id for the builtin `usize` type — a thin wrapper so
/// `resolve_fmt_runtime_types` reads the same way regardless of whether
/// `usize` happens to already be interned (`type_table::builtin` interns
/// lazily either way, so this is just a readable spelling).
auto checker::usize_type() -> type_id {
  return session_.types_.builtin("usize");
}

auto checker::owned_string_type() -> type_id {
  if (const auto *module = index_.find_module("std.string")) {
    if (const auto it = module->types.find("string");
        it != module->types.end() && it->second.decl != nullptr) {
      return session_.types_.user_type(*it->second.decl, "std.string", {});
    }
  }
  return session_.types_.builtin("str");
}

// ==========================================================================
//  Per-file entry
// ==========================================================================

/// Checks one file's items end to end: enforces the "`main` xor top-level
/// statements" rule, recomputes the external-wildcard flag, and checks
/// every top-level item (statements via `check_body_node`, declarations
/// via `check_item`) in a fresh top-level scope.
auto checker::check_file(const ast::file &file) -> void {
  function_.reported_undefined_.clear();

  // A file may declare `main` or use top-level statements, not both.
  const ast::func_decl *main_decl = nullptr;
  const ast::node *first_statement = nullptr;
  for (const auto &item : file.items) {
    if (item == nullptr || item->has_error) {
      continue;
    }
    if (item->kind == ast::node_kind::func_decl) {
      const auto &fn = ast::cast<const ast::func_decl>(*item);
      if (fn.name == "main") {
        main_decl = &fn;
      }
    } else if (session_.item_splice_impls_.contains(item.get())) {
      // Resolved to an injected `impl` block by `resolve_item_splices` —
      // an item, not a top-level script statement.
    } else if (first_statement == nullptr &&
               (ast::as<const ast::stmt>(item.get()) != nullptr ||
                ast::as<const ast::expr>(item.get()) != nullptr)) {
      first_statement = item.get();
    }
  }
  if (main_decl != nullptr && first_statement != nullptr) {
    auto diag = diagnostic(
        diagnostic_level::error,
        "a file may declare `main` explicitly or use top-level statements, "
        "but not both",
        file_.file_id_);
    diag.with_label(first_statement->span,
                    "top-level statement in a file that declares `main`");
    diag.children.push_back(
        diagnostic(diagnostic_level::note, "`main` is declared here",
                   file_.file_id_)
            .with_label(main_decl->span, "explicit `main`"));
    diag.with_help("Move these statements into `main`, or delete the "
                   "explicit `main` and keep the script form.");
    emit_diag(diag);
    mark_error();
  }

  push_scope();
  // Functions with an unannotated parameter first: that parameter is a
  // leaf the body solves, and a caller checked before the body would meet
  // it open and, at any point needing a type, default it before the
  // body's own uses were read. Among themselves they need no order — a
  // call ties the caller's argument to the callee's leaf, and whichever
  // body is read later solves both.
  auto checked_early = std::unordered_set<const ast::node *>{};
  for (const auto &item : file.items) {
    if (item != nullptr && !item->has_error &&
        item->kind == ast::node_kind::func_decl &&
        has_unannotated_params(ast::cast<const ast::func_decl>(*item))) {
      checked_early.insert(item.get());
      check_item(*item, /*at_module_scope=*/true);
    }
  }
  for (const auto &item : file.items) {
    if (item == nullptr || item->has_error ||
        checked_early.contains(item.get())) {
      continue;
    }
    if (const auto it = session_.item_splice_impls_.find(item.get());
        it != session_.item_splice_impls_.end()) {
      // Already resolved by `resolve_item_splices` (before method-table/
      // coherence build) — check the injected impl itself, in place of
      // the splice node. Do not fall through to `check_body_node` below:
      // `splice_stmt` derives from `stmt`, so it would otherwise match
      // that branch and re-evaluate the operand a second time.
      check_item(*it->second, /*at_module_scope=*/true);
      continue;
    }
    if (ast::as<const ast::stmt>(item.get()) != nullptr ||
        ast::as<const ast::expr>(item.get()) != nullptr) {
      check_body_node(*item, k_unknown_type);
    } else {
      check_item(*item, /*at_module_scope=*/true);
    }
    if (const auto it = session_.derived_trait_impls_.find(item.get());
        it != session_.derived_trait_impls_.end()) {
      for (const auto *impl : it->second) {
        check_item(*impl, /*at_module_scope=*/true);
      }
    }
  }
  pop_scope();
}

/// Whether `name` reflects a module — matching a module's fully-qualified
/// name or its leaf segment. Lets `infer_field_call` type `M.functions()` and
/// hand it to compile-time evaluation instead of rejecting `M` as an undefined
/// value.
auto checker::names_reflectable_module(std::string_view name) const -> bool {
  return std::ranges::any_of(index_.modules, [&](const auto &entry) -> auto {
    return entry.first == name || split_module_name(entry.first).back() == name;
  });
}

/// Splices `~derive_<trait>[TypeName]()` in behind the scenes, once per
/// entry in `k_real_derive_traits` present in `decl.deriving`, for a
/// concrete (non-generic), struct-shaped `type ... deriving <trait>` —
/// M7's replacement for the old hardcoded `derived_method_result` type-
/// only rule (each derived trait stays listed there too, for a shape this
/// does not derive; the *real*
/// runtime method comes from here for `show`/`eq`/`debug`). Reuses
/// `resolve_item_splices`'s own tail exactly (evaluate, extract the
/// wrapped `impl_decl`, push into `index_.modules[...].impls`) via a
/// synthesized call — there's no literal `splice_stmt` AST node for this
/// sugar to key off, so nothing is recorded in `session_.item_splice_impls_`
/// (nothing will ever look one up for a plain `type_decl` item). A
/// generic type or a non-struct (sum/refinement) definition is left
/// entirely on the old type-only path unchanged: every `derive_<trait>
/// [T]()` body only supports a concrete, struct-shaped `T` (`T.fields()`
/// — see `reflect.cpp`), and the point of this milestone is a real,
/// working derivation, not a diagnostic regression for the shapes it
/// doesn't cover yet.
/// The span to report an impl-level diagnostic at: the impl's own span for
/// a hand-written `impl`, and the originating `deriving` clause's span for
/// one `resolve_deriving_traits` synthesized — see
/// `session_.derived_impl_origin_spans_` for why the synthesized impl's own
/// span is not usable.
auto checker::impl_report_span(const ast::impl_decl &impl) const
    -> source_span {
  const auto it = session_.derived_impl_origin_spans_.find(&impl);
  return it != session_.derived_impl_origin_spans_.end() ? it->second
                                                         : impl.span;
}

/// Synthesizes and evaluates `derive_<trait>[<decl.name>]()`, handing back
/// the `impl` block it produced — the one piece shared by the two paths
/// that derive: `resolve_deriving_traits` (concrete types, in a pre-pass)
/// and `ensure_derived_instance_impls` (generic types, once per concrete
/// instantiation).
///
/// `nullptr` means "no derivation available here", never "an error was
/// reported": the caller is expected to fall back to the type-check-only
/// `derived_method_result` path. In particular, a session that didn't
/// inject `std.derive` at all (several narrow test fixture sets don't) finds
/// no `derive_<trait>` function and degrades quietly.
///
/// Each call runs the instance `derive_<trait>[T]` for `instance_id`, the
/// concrete type being derived for (`box[int32]`, or the type's own id for a
/// non-generic type), on the VM. Every call builds a fresh fragment, so
/// `box[int32]` and `box[str]` each get their own `impl` node, registered
/// against its own target type.
auto checker::evaluate_derive_call(const ast::type_decl &decl,
                                   std::string_view trait_name,
                                   type_id instance_id)
    -> const ast::impl_decl * {
  if (decl.definition == nullptr) {
    return nullptr;
  }
  const bool is_sum_shaped =
      decl.definition->kind == ast::node_kind::sum_type_def;
  const auto derive_fn_name = is_sum_shaped
                                  ? std::format("derive_{}_sum", trait_name)
                                  : std::format("derive_{}", trait_name);
  const auto found = session_.static_functions_by_name_.find(derive_fn_name);
  const auto *derive_fn = found != session_.static_functions_by_name_.end()
                              ? found->second
                              : nullptr;
  if (derive_fn == nullptr || derive_fn->type_params.size() != 1) {
    return nullptr;
  }
  // `derive_<trait>[T]()` runs in the module declaring it (`std.derive`),
  // not the one being checked, which need not import it.
  const auto derive_owner = function_owner(*derive_fn);
  if (!derive_owner.has_value()) {
    return nullptr;
  }
  const auto &type_param = derive_fn->type_params.front();

  // The instance for this type is checked first, so the VM can run it. Any
  // problem with it is reported at the type that asked for it.
  auto solution = generic_solution{};
  bind_generic_type(solution, type_param, instance_id);
  static_cast<void>(find_or_check_generic_instance(
      decl, *derive_fn, derive_owner->first, derive_owner->second, solution,
      derive_fn->name + solution.suffix, /*fixed_type_params=*/nullptr));
  const auto fragment_value = in_module_context(
      *derive_owner->first, derive_owner->second, [&] -> comptime::value {
        return comptime_eval_.call_with_types(
            *derive_fn, decl.span,
            {{type_param.name, comptime::value::make_type_value(
                                   decl.name, &decl, instance_id)}});
      });
  if (fragment_value.is_error() ||
      fragment_value.kind != comptime::value_kind::def_expr_fragment ||
      fragment_value.fragment == nullptr) {
    return nullptr;
  }
  return ast::as<const ast::impl_decl>(fragment_value.fragment);
}

/// Whether a `type_decl` is one `derive_<trait>`/`derive_<trait>_sum` knows
/// how to reflect over: a struct or a sum, never a refinement or an alias.
auto checker::derivable_shape(const ast::type_decl &decl) -> bool {
  return decl.definition != nullptr &&
         (decl.definition->kind == ast::node_kind::struct_type_def ||
          decl.definition->kind == ast::node_kind::sum_type_def);
}

/// The `deriving`-able trait a method name belongs to, or empty for a name
/// no derivation provides. The inverse of the mapping
/// `derived_method_result` applies in the other direction; `cmp` is the one
/// entry whose method name and trait name differ.
auto checker::derive_trait_for_method(std::string_view name)
    -> std::string_view {
  if (name == "cmp") {
    return "ord";
  }
  if (name == "show" || name == "debug" || name == "eq" || name == "hash") {
    return name;
  }
  return {};
}

/// `deriving` on a *generic* type, resolved once per concrete
/// instantiation (`spec/todo.md` item 5).
///
/// A generic `type box[T] = { value: T } deriving show` cannot be derived
/// where a concrete one is — `resolve_deriving_traits` runs as a pre-pass,
/// before any instantiation is known, and every `derive_<trait>[T]()` body
/// reflects over a single `T` via `T.fields()`/`T.variants()`. So `box`
/// used to stay on the type-check-only `derived_method_result` path:
/// `b.show()` type-checked and then failed lowering with "no concrete
/// checked type is available for this node".
///
/// Instead, each *instantiation* derives its own impl, the first time a
/// lookup on it needs one. `box[int32]` and `box[str]` get separate
/// fragments from separate `evaluate_derive_call`s, registered against
/// separate target types. Everything downstream is then the ordinary
/// concrete path: a method whose `impl_target_pattern` is an applied type
/// satisfies `impl_needs_instance`, so the call pipeline (`member_instance`)
/// monomorphizes it through `find_or_check_generic_instance` — which
/// checks the body with `function_.self_type_` bound to the instantiation,
/// names it per instance, and records it in `session_.const_generic_instances_`
/// for `hir::lower_module` to emit. Nothing here has to name the applied type
/// syntactically, which is the reason the derived `impl`'s own `for_type`
/// is left exactly as the derivation wrote it (a bare `box`) and
/// `impl_target_pattern` carries the real target instead.
///
/// Returns whether anything was registered, so `find_method` knows whether
/// a second lookup is worth attempting.
auto checker::ensure_derived_instance_impls(type_id instance_id,
                                            std::string_view method_name)
    -> bool {
  const auto trait_name = derive_trait_for_method(method_name);
  if (trait_name.empty() || session_.types_.is_unknown(instance_id)) {
    return false;
  }
  const auto &entry = session_.types_.entry(instance_id);
  const auto *decl = entry.decl;
  // An *applied* generic: a `deriving` type with parameters, instantiated.
  // The bare template (`args` empty) has nothing concrete to reflect over,
  // and a non-generic type was already handled by the pre-pass.
  if (decl == nullptr || decl->type_params.empty() || entry.args.empty() ||
      !derivable_shape(*decl) ||
      !std::ranges::contains(decl->deriving, std::string(trait_name)) ||
      !std::ranges::contains(k_real_derive_traits, trait_name)) {
    return false;
  }
  if (!session_.derived_instances_
           .insert(std::format("{}#{}", instance_id, trait_name))
           .second) {
    // Already derived for this exact (instantiation, trait) pair. The
    // key is the *instantiation*, not the declaration: deriving once per
    // `box` rather than once per `box[int32]` is the bug this whole path
    // exists to avoid.
    return false;
  }
  const auto *owner = index_.find_module(entry.module_name);
  if (owner == nullptr) {
    return false;
  }
  const auto type_it = owner->types.find(decl->name);
  if (type_it == owner->types.end()) {
    return false;
  }
  const auto *impl = evaluate_derive_call(*decl, trait_name, instance_id);
  if (impl == nullptr) {
    return false;
  }
  session_.derived_impl_origin_spans_[impl] = decl->span;
  const auto *record = derived_record(*decl, trait_name);
  const auto *trait = record != nullptr ? record->trait : nullptr;
  auto &methods = cache_.method_tables_.declared[decl];
  auto registered = false;
  for (const auto &item : impl->items) {
    if (item == nullptr || item->has_error ||
        item->kind != ast::node_kind::func_decl) {
      continue;
    }
    const auto *method = ast::as<const ast::func_decl>(item.get());
    method_selves_.emplace(method,
                           method_self{.type = instance_id, .trait = trait});
    methods.push_back(method_entry{
        .decl = method,
        .owner = owner,
        .from_trait = nullptr,
        .trait_decl = trait,
        .impl = record,
        .file_id = type_it->second.file_id,
        // Non-null and empty, exactly as a hand-written non-generic `impl`
        // over an applied target registers: that combination is what marks
        // a method as needing a per-receiver instance (`impl_needs_
        // instance`), which is how the body ever gets compiled.
        .block_type_params = &impl->type_params,
        // The concrete instantiation, not the declaration's pattern, so
        // `find_method`'s `target_pattern_matches` admits this method for
        // `box[int32]` and not for `box[str]` — even though both share one
        // `cache_.method_tables_.declared` bucket, keyed by the `type_decl`.
        .impl_target_pattern = instance_id,
    });
    registered = true;
  }
  return registered;
}

auto checker::resolve_deriving_traits(const ast::type_decl &decl,
                                      file_id_type owner_file) -> void {
  if (decl.name.empty() || !decl.type_params.empty() ||
      !derivable_shape(decl)) {
    // A *generic* type derives lazily instead, once per concrete
    // instantiation — see `ensure_derived_instance_impls`. It cannot derive
    // here: this pre-pass runs before any instantiation is known, and a
    // single impl over `box[T]` is not what these derivations produce.
    return;
  }
  const auto instance_id = make_user_type(decl, file_.module_name_, {});
  for (const auto trait_name : k_real_derive_traits) {
    if (!std::ranges::contains(decl.deriving, std::string(trait_name))) {
      continue;
    }
    const auto *impl = evaluate_derive_call(decl, trait_name, instance_id);
    if (impl == nullptr) {
      continue;
    }
    add_derived_impl(decl, trait_name,
                     impl_ref{.decl = impl,
                              .module_name = file_.module_name_,
                              .file_id = owner_file});
    session_.synthesized_item_splices_.push_back(
        synthesized_item_splice{.impl = impl,
                                .owner_module = file_.module_name_,
                                .derived_from = decl.span});
    session_.derived_trait_impls_[&decl].push_back(impl);
    session_.derived_impl_origin_spans_[impl] = decl.span;
  }
}

/// Walks a file's items (recursing into inline submodules with the module
/// context switched, exactly as `resolve_item_splices` does) and materializes
/// every functor instantiation `use m[args]`, so its members — including any
/// `impl`/`extend` — are registered before the method-table/coherence build.
auto checker::discover_functor_instantiations(
    const std::vector<ast::ptr<ast::node>> &items) -> void {
  for (const auto &item : items) {
    if (item == nullptr || item->has_error) {
      continue;
    }
    if (item->kind == ast::node_kind::use_decl) {
      const auto &use = ast::cast<const ast::use_decl>(*item);
      if (!use.instantiation_args.empty()) {
        check_functor_instantiation(use);
      }
      continue;
    }
    if (item->kind == ast::node_kind::sub_module_decl) {
      const auto &sub = ast::cast<const ast::sub_module_decl>(*item);
      if (sub.items.empty() || sub.is_functor()) {
        continue; // a functor declaration itself is materialized per `use`
      }
      const auto saved_module_name = file_.module_name_;
      const auto *saved_module = file_.module_;
      file_.module_name_ = append_module_name(file_.module_name_, sub.name);
      file_.module_ = index_.find_module(file_.module_name_);
      push_scope();
      discover_functor_instantiations(sub.items);
      pop_scope();
      file_.module_name_ = saved_module_name;
      file_.module_ = saved_module;
    }
  }
}

auto checker::resolve_item_splices(
    const std::vector<ast::ptr<ast::node>> &items, file_id_type owner_file)
    -> void {
  for (const auto &item : items) {
    if (item == nullptr || item->has_error) {
      continue;
    }
    if (item->kind == ast::node_kind::type_decl) {
      resolve_deriving_traits(ast::cast<const ast::type_decl>(*item),
                              owner_file);
      continue;
    }
    if (item->kind == ast::node_kind::sub_module_decl) {
      const auto &sub = ast::cast<const ast::sub_module_decl>(*item);
      if (sub.items.empty()) {
        continue;
      }
      const auto saved_module_name = file_.module_name_;
      const auto *saved_module = file_.module_;
      file_.module_name_ = append_module_name(file_.module_name_, sub.name);
      file_.module_ = index_.find_module(file_.module_name_);
      push_scope();
      resolve_item_splices(sub.items, owner_file);
      pop_scope();
      file_.module_name_ = saved_module_name;
      file_.module_ = saved_module;
      continue;
    }
    if (item->kind != ast::node_kind::splice_stmt) {
      continue;
    }
    const auto &splice = ast::cast<const ast::splice_stmt>(*item);
    if (splice.expr == nullptr) {
      continue;
    }
    const auto operand_type = as_comptime_expr(
        [&] { return infer_expr(*splice.expr, k_unknown_type); });
    require_quote_value(operand_type, splice.expr->span,
                        "an item-level splice");
    const auto fragment_value = comptime_eval_.evaluate(*splice.expr);
    if (fragment_value.is_error()) {
      continue;
    }
    if (fragment_value.kind != comptime::value_kind::def_expr_fragment ||
        fragment_value.fragment == nullptr) {
      error_with_help(
          splice.expr->span,
          std::format("an item-level splice must resolve to a quoted "
                      "definition (`def_expr`), found {}",
                      quote_fragment_kind_name(fragment_value.kind)),
          "this splice is used in item position",
          "Only a value quoted with definition content (e.g. "
          "`` `(impl show for point: ...)` ``) can be spliced among a "
          "module's top-level items; a quoted expression or statement "
          "belongs inside a function body instead.");
      continue;
    }
    const auto *impl = ast::as<const ast::impl_decl>(fragment_value.fragment);
    if (impl == nullptr) {
      error_with_help(
          splice.expr->span,
          "an item-level splice currently only supports injecting an "
          "`impl` block",
          "this quoted definition is not an `impl`",
          "Splicing a quoted `type`/`trait`/`def` at item position is "
          "not supported yet; wrap the generated code in an `impl` "
          "block instead.");
      continue;
    }
    add_synthesized_impl(impl_ref{.decl = impl,
                                  .module_name = file_.module_name_,
                                  .file_id = owner_file});
    session_.item_splice_impls_[item.get()] = impl;
    session_.synthesized_item_splices_.push_back(synthesized_item_splice{
        .impl = impl, .owner_module = file_.module_name_});
  }
}

/// Runs impl coherence once for the whole session, then checks every
/// input file that has a valid module declaration and no already-recorded
/// error, setting up the current-file/current-module context before each.
/// Clears the parser's value-parameter mark on every `[T: Bound]` whose
/// bound names a trait or a concept, in `items` and everything nested in
/// them. The AST is the driver's, owned mutably; this is the one place the
/// checker writes to it, and only this flag, which parsing could not decide.
auto checker::settle_bounded_params(
    const std::vector<ast::ptr<ast::node>> &items,
    std::vector<std::string> local) -> void {
  // A parameterized module is no module of the program's, so its own traits
  // and concepts are found among its items.
  for (const auto &item : items) {
    if (const auto *trait = ast::as<const ast::trait_decl>(item.get())) {
      local.push_back(trait->name);
    } else if (const auto *named =
                   ast::as<const ast::concept_decl>(item.get())) {
      local.push_back(named->name);
    }
  }
  const auto is_local = [&](const ast::type_expr &bound) -> bool {
    const auto *named = ast::as<const ast::named_type>(&bound);
    return named != nullptr && named->path.size() == 1 &&
           std::ranges::contains(local, named->path.front());
  };
  const auto settle = [&](const std::vector<ast::type_param> &params) -> void {
    for (const auto &param : params) {
      if (param.is_value_param && param.bound_or_type != nullptr &&
          (names_trait_or_concept(*param.bound_or_type) ||
           is_local(*param.bound_or_type))) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
        const_cast<ast::type_param &>(param).is_value_param = false;
      }
    }
  };
  for (const auto &item : items) {
    if (item == nullptr) {
      continue;
    }
    switch (item->kind) {
    case ast::node_kind::func_decl:
      settle(ast::cast<const ast::func_decl>(*item).type_params);
      break;
    case ast::node_kind::impl_decl: {
      const auto &impl = ast::cast<const ast::impl_decl>(*item);
      settle(impl.type_params);
      settle_bounded_params(impl.items, local);
      break;
    }
    case ast::node_kind::extend_decl: {
      const auto &extend = ast::cast<const ast::extend_decl>(*item);
      settle(extend.type_params);
      settle_bounded_params(extend.items, local);
      break;
    }
    case ast::node_kind::trait_decl: {
      const auto &trait = ast::cast<const ast::trait_decl>(*item);
      settle(trait.type_params);
      settle_bounded_params(trait.items, local);
      break;
    }
    case ast::node_kind::type_decl:
      settle(ast::cast<const ast::type_decl>(*item).type_params);
      break;
    case ast::node_kind::sub_module_decl: {
      const auto &sub = ast::cast<const ast::sub_module_decl>(*item);
      const auto *inner =
          index_.find_module(append_module_name(file_.module_name_, sub.name));
      const auto scope = declaring_scope(*this, inner, std::nullopt);
      settle_bounded_params(
          sub.items, sub.is_functor() ? local : std::vector<std::string>{});
      break;
    }
    default:
      break;
    }
  }
}

auto checker::run_impl(const std::vector<parsed_module> &inputs) -> void {
  for (const auto &input : inputs) {
    if (input.ast_file != nullptr) {
      input_files_.emplace(input.file_id, input.ast_file);
    }
  }
  // Eagerly, before anything below can take a `const type_entry &`
  // reference into `type_table` and hold it across an expression: `find_
  // method`'s own lazy call to this (guarded by `cache_.methods_built_`, so it
  // only actually runs once) interns a type for every cloned trait-
  // default body it monomorphizes, which can reallocate `type_table`'s
  // backing storage. A caller like `infer_method_call` that resolved
  // `entry` just before calling `find_method` — the very first call
  // anywhere in the session, if this weren't forced early — would have
  // that reference silently dangle for the rest of its own scope once
  // `find_method` returns (see `target_type_name` ending up empty
  // instead of a real struct name, for exactly this reason).
  for (const auto &input : inputs) {
    if (input.ast_file == nullptr || input.ast_file->module_decl == nullptr ||
        input.ast_file->module_decl->has_error ||
        input.ast_file->module_decl->path.empty()) {
      continue;
    }
    if (static_cast<size_t>(input.file_id) < file_has_errors_.size() &&
        file_has_errors_[input.file_id]) {
      continue;
    }
    register_static_functions(input.ast_file->items);
  }

  // `[T: ord]` and `[n: usize]` parse alike, so the parser marks both as
  // value parameters. What the name after the colon resolves to decides —
  // a trait or a concept makes it a bounded type parameter — and it is
  // decided once, here, before anything reads the flag: a caller can reach
  // a callee's parameters long before the callee itself is checked.
  for (const auto &input : inputs) {
    if (input.ast_file == nullptr || input.ast_file->module_decl == nullptr ||
        input.ast_file->module_decl->has_error ||
        input.ast_file->module_decl->path.empty()) {
      continue;
    }
    file_.file_id_ = input.file_id;
    file_.module_name_ = join_strings(input.ast_file->module_decl->path, ".");
    file_.module_ = index_.find_module(file_.module_name_);
    file_.file_no_prelude_ = input.ast_file->no_prelude;
    settle_bounded_params(input.ast_file->items);
  }

  // Materialize every functor instantiation (`use m[args]`) before the
  // method table and coherence build below, so any `impl`/`extend` a functor
  // body declares participates in both.
  // Bodies are only *registered* here; they are *checked* by
  // `check_pending_functor_bodies` after the table is complete.
  for (const auto &input : inputs) {
    if (input.ast_file == nullptr || input.ast_file->module_decl == nullptr ||
        input.ast_file->module_decl->has_error ||
        input.ast_file->module_decl->path.empty()) {
      continue;
    }
    if (static_cast<size_t>(input.file_id) < file_has_errors_.size() &&
        file_has_errors_[input.file_id]) {
      continue;
    }
    file_.file_id_ = input.file_id;
    file_.module_name_ = join_strings(input.ast_file->module_decl->path, ".");
    file_.module_ = index_.find_module(file_.module_name_);
    file_.file_no_prelude_ = input.ast_file->no_prelude;
    push_scope();
    discover_functor_instantiations(input.ast_file->items);
    pop_scope();
  }

  build_method_table();
  validate_impl_coherence();
  if (late_blocks_.empty()) {
    validate_extend_methods();
  }
  check_type_declarations_end();
  // From here on the method table and coherence records hold every written
  // declaration, so compile-time code may check functions out of turn to run
  // them on the VM.
  bodies_phase_ = true;
  // Item-level splices and `deriving` clauses run on the VM, which checks
  // the code it runs, so they come after the method table and coherence
  // records for the written `impl`s. Each `impl` they produce is added to
  // both as it is made (`add_synthesized_impl`).
  for (const auto &input : inputs) {
    if (input.ast_file == nullptr || input.ast_file->module_decl == nullptr ||
        input.ast_file->module_decl->has_error ||
        input.ast_file->module_decl->path.empty()) {
      continue;
    }
    if (static_cast<size_t>(input.file_id) < file_has_errors_.size() &&
        file_has_errors_[input.file_id]) {
      continue;
    }
    file_.file_id_ = input.file_id;
    file_.module_name_ = join_strings(input.ast_file->module_decl->path, ".");
    file_.module_ = index_.find_module(file_.module_name_);
    file_.file_no_prelude_ = input.ast_file->no_prelude;
    push_scope();
    resolve_item_splices(input.ast_file->items, input.file_id);
    pop_scope();
  }

  read_late_headers();
  check_pending_functor_bodies();

  for (const auto &input : inputs) {
    if (input.ast_file == nullptr || input.ast_file->module_decl == nullptr ||
        input.ast_file->module_decl->has_error ||
        input.ast_file->module_decl->path.empty()) {
      continue;
    }
    if (static_cast<size_t>(input.file_id) < file_has_errors_.size() &&
        file_has_errors_[input.file_id]) {
      continue;
    }
    file_.file_id_ = input.file_id;
    file_.module_name_ = join_strings(input.ast_file->module_decl->path, ".");
    file_.module_ = index_.find_module(file_.module_name_);
    file_.file_no_prelude_ = input.ast_file->no_prelude;
    file_.sees_private_functions_ = input.ast_file->sees_private_functions;
    check_file(*input.ast_file);
    // Per file rather than once at the end. The instances this file asked
    // for are checked before the next file starts, which keeps a
    // monomorphization diagnostic next to the file that caused it instead
    // of at the end of the session — the ordering users read messages in,
    // and the one the golden corpus records.
    flush_deferred();
  }

  // Anything requested outside a file's own walk — a functor body, an
  // item-level splice — has nothing left to flush it.
  flush_deferred();
  flush_unchecked_templates();
  flush_deferred();
  finish_open_results(/*last=*/true);
  finish_pending_interp_segments();
  check_replayed_template_args();
}

} // namespace detail

using detail::checker;

/// Out-of-line definition of the public entry point declared on `checker`;
/// forwards to `run_impl`.
auto checker::run(const std::vector<parsed_module> &inputs) -> void {
  run_impl(inputs);
}

auto check_program(const std::vector<parsed_module> &inputs,
                   diagnostic_bag &diag, std::vector<bool> &file_has_errors,
                   comptime_backend *comptime) -> checker_output {
  return check_program(inputs, diag, file_has_errors,
                       semantic_options{.comptime = comptime});
}

auto check_program(const std::vector<parsed_module> &inputs,
                   diagnostic_bag &diag, std::vector<bool> &file_has_errors,
                   const semantic_options &options) -> checker_output {
  const auto session_index = build_module_session_index(inputs);
  const auto semantic_index = build_semantic_resolution_index(inputs);
  return check_program(inputs, session_index, semantic_index,
                       build_program_index(inputs), diag, file_has_errors,
                       options);
}

auto check_program(const std::vector<parsed_module> &inputs,
                   const module_session_index &session_index,
                   const semantic_resolution_index &semantic_index,
                   program_index index, diagnostic_bag &diag,
                   std::vector<bool> &file_has_errors,
                   const semantic_options &options) -> checker_output {
  // `index` is the checker's own to change: the modules that instantiations
  // of parameterized modules make and the impls that splices and `deriving`
  // make are added to it. See `checker::index_`'s doc comment.
  auto session_checker = checker(index, diag, file_has_errors);
  session_checker.set_module_graph(session_index, semantic_index);
  session_checker.set_comptime_backend(options.comptime);
  session_checker.run(inputs);
  return session_checker.finish(inputs, options);
}

} // namespace cinder::semantic
