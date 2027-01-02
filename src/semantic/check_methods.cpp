#include <cstdio>
#include "checker.h"
#include "src/parser/ast_traversal.h"

namespace cinder::semantic::detail {

auto checker::trait_of_impl(const impl_ref &impl) -> const ast::trait_decl * {
  const auto *named =
      ast::as<const ast::named_type>(impl.decl->trait_type.get());
  if (named == nullptr || named->path.empty()) {
    return nullptr;
  }
  if (const auto known = cache_.trait_of_impl_.find(impl.decl);
      known != cache_.trait_of_impl_.end()) {
    return known->second;
  }
  const auto *trait = resolve_trait_decl_from(
      named->path, index_.find_module(impl.module_name), impl.file_id);
  cache_.trait_of_impl_.emplace(impl.decl, trait);
  return trait;
}

/// A stable string key identifying a type for impl-coherence bookkeeping:
/// the declaration's address for user types, or the type's display name
/// otherwise.
///
/// Deliberately *declaration*-level: every instantiation of a generic type
/// shares one key. Whether two impls sharing a key actually conflict is a
/// finer question, and `impl_targets_overlap` answers it.
auto checker::type_key_of(const type_entry &entry) -> std::string {
  if (entry.decl != nullptr) {
    return std::format("u:{}", static_cast<const void *>(entry.decl));
  }
  // Tuples of different lengths are different type constructors: a pair's
  // `eq` is not a triple's.
  if (entry.kind == type_kind::tuple_kind) {
    return std::format("n:tuple/{}", entry.args.size());
  }
  return std::format("n:{}", entry.name);
}

auto checker::in_standard_library(std::string_view module) -> bool {
  return module == "prelude" || module == "std" || module.starts_with("std.");
}

auto checker::is_blanket_target(type_id target) -> bool {
  const auto &entry = session_.types_.entry(target);
  return entry.kind == type_kind::param_app_kind ||
         (entry.kind == type_kind::type_param_kind && entry.trait == nullptr);
}

/// The parameters of the two headers are the unknowns of one unification
/// over the target and every trait argument together, so `own[A, int32]` and
/// `own[A, str]` are apart, and so are `own[A, A]` and `own[B, list[B]]`. A
/// bound plays no part: a type that does not meet it today may tomorrow, in
/// a module neither impl knows of. What unification cannot decide counts as
/// an overlap.
auto checker::impl_headers_overlap(const std::vector<type_id> &first,
                                   const std::vector<type_id> &second)
    -> bool {
  if (first.size() != second.size()) {
    return false;
  }
  auto &types = session_.types_;
  auto ctx = infer::infer_ctxt{types};
  auto engine = infer::unifier{types, ctx};
  auto seen = std::unordered_set<type_id>{};
  const auto open_params = [&](this const auto &open, type_id id) -> void {
    if (!seen.insert(id).second) {
      return;
    }
    const auto entry = types.entry(id); // copy: adopting may intern
    if (entry.kind == type_kind::type_param_kind) {
      // An associated type (`I.item`) can be any type at all, so it is an
      // unknown of its own.
      ctx.adopt(id,
                entry.ctor_arity > 0 ? infer::meta_sort::ctor_sort
                                     : infer::meta_sort::type_sort,
                entry.ctor_arity, entry.name, source_location{});
      return;
    }
    if (entry.kind == type_kind::symbolic_value_kind) {
      for (const auto &term : entry.value.terms) {
        ctx.declare_value_param(term.var);
      }
      return;
    }
    for (const auto arg : entry.args) {
      open(arg);
    }
    open(entry.result);
  };
  for (const auto &header : {first, second}) {
    for (const auto part : header) {
      open_params(part);
    }
  }
  for (size_t i = 0; i < first.size(); ++i) {
    const auto one = types.entry(first[i]);
    const auto other = types.entry(second[i]);
    // An impl on a bare constructor serves every type made with it.
    if ((one.kind == type_kind::ctor_ref_kind) !=
            (other.kind == type_kind::ctor_ref_kind) &&
        one.kind != type_kind::type_param_kind &&
        other.kind != type_kind::type_param_kind) {
      if (one.decl != other.decl ||
          (one.decl == nullptr && one.name != other.name)) {
        return false;
      }
      continue;
    }
    if (!engine.unify(first[i], second[i], infer::k_no_cause).has_value()) {
      return false;
    }
  }
  for (auto moved = true; moved && !engine.deferred().empty();) {
    const auto retried = engine.retry_deferred();
    if (!retried.has_value()) {
      return false;
    }
    moved = *retried;
  }
  return true;
}

/// Finds a trait declaration named `name` in the auto-imported prelude —
/// module `prelude` itself, or one of the stdlib modules it re-exports
/// (currently `std.traits`, home of `from`/`drop`) — without requiring an
/// explicit `use`. Every real invocation of the compiler injects
/// `prelude.cn`/`std/traits.cn` into the session (`compile_sources`,
/// `src/driver/driver.cpp`); a file that writes `no_prelude` opts out.
/// Absent from a session that never included those files (most unit
/// tests), this is simply inert.
auto checker::find_prelude_trait(std::string_view name) const
    -> std::optional<scope_match<trait_decl_ref>> {
  return find_in_prelude(&module_members::traits, name);
}

auto checker::standard_trait(std::string_view name)
    -> const ast::trait_decl * {
  static constexpr auto k_iteration = std::array<std::string_view, 5>{
      "iterator", "into_iterator", "from_iter", "double_ended", "exact_size"};
  const auto home =
      std::ranges::contains(k_iteration, name) ? "std.iter" : "std.traits";
  if (const auto *module = index_.find_module(home)) {
    const auto found = module->traits.find(std::string(name));
    return found == module->traits.end() ? nullptr : found->second.decl;
  }
  const auto found = find_trait_decl({std::string(name)});
  return found.has_value() ? found->ref.decl : nullptr;
}

auto checker::standard_concept(std::string_view name)
    -> const ast::concept_decl * {
  if (const auto *traits_module = index_.find_module("std.traits")) {
    const auto found = traits_module->concepts.find(std::string(name));
    return found == traits_module->concepts.end() ? nullptr
                                                  : found->second.decl;
  }
  const auto found = find_concept_decl({std::string(name)});
  return found.has_value() ? found->decl : nullptr;
}

/// Finds a `type` declaration named `name` in the auto-imported prelude.
/// Mirrors `find_prelude_trait`, one map over instead of `traits`, and
/// returns the declaring module because a user type's identity includes it
/// — interning it under the *current* module would mint a second `ordering`
/// distinct from the one `cmp` returns.
auto checker::find_prelude_type(std::string_view name)
    -> std::optional<std::pair<const ast::type_decl *, std::string>> {
  const auto found = find_in_prelude(&module_members::types, name);
  return found.has_value() ? std::optional{std::pair{found->ref.decl,
                                                     found->owner->module_name}}
                           : std::nullopt;
}

auto checker::find_prelude_variant(std::string_view name)
    -> std::optional<prelude_variant_ref> {
  if (file_.file_no_prelude_) {
    return std::nullopt;
  }
  for (const auto module_name : k_prelude_reexport_modules) {
    if (const auto *source = index_.find_module(module_name)) {
      if (const auto it = source->variants.find(std::string(name));
          it != source->variants.end()) {
        return prelude_variant_ref{.sum_decl = it->second.sum_decl,
                                   .variant = it->second.variant,
                                   .module_name = source->module_name};
      }
    }
  }
  return std::nullopt;
}

/// Finds a free function named `name` in the auto-imported prelude —
/// currently just `std.console` (home of `println`/`print`/`eprintln`/
/// `eprint`) — without requiring an explicit `use`. Mirrors
/// `find_prelude_trait` exactly, one module list for functions instead of
/// traits, except it also returns the declaring module (`fn_type_of`/
/// `check_call` need it as the function's "owner", the same
/// way the `find_import` call branch a few lines below passes its own
/// resolved `source` module through); see `find_prelude_trait`'s doc
/// comment for the auto-injection mechanism (`inject_stdlib_prelude`,
/// `src/driver/driver.cpp`) this depends on.
auto checker::find_prelude_function(std::string_view name)
    -> std::optional<std::pair<func_decl_ref, const module_members *>> {
  if (file_.file_no_prelude_) {
    return std::nullopt;
  }
  // `std.iter` joins `std.console` because the iteration entry points are
  // prelude-level vocabulary in the same way `println` is: §5.2's families
  // (`iter`, `iter_mut`, `into_iter`) and `collect` are meant to be written
  // unqualified, and under UFCS `xs.iter().collect()` is the spelling the
  // design assumes throughout. Traits from `std.iter` were already reachable
  // via `find_prelude_trait`; its free functions were not, so `collect` was
  // an undefined name in every module that did not import it by hand.
  // `std.algo` joins them for the same reason: the whole catalog is free
  // functions reached by UFCS, so `xs.iter().map(f).filter(p)` only reads
  // that way if `map` and `filter` resolve unqualified.
  // `std.traits` joins them for a narrower reason: its `ord_cmp`/`ord_then`/
  // `ord_equal` (and, for `deriving hash`, `hash_seed`/`hash_combine`/
  // `hash_value`/`hash_tag`) are the combinators a *generated* body calls
  // (`src/std/deriving.cn`), and that body is spliced into the user's own
  // module, where those names have to resolve without an import the user
  // never wrote.
  // `std.panic` joins them because `panic(...)` is written unqualified
  // everywhere (chapter 11): without it a bare `panic` reached the checker's
  // built-in fallback, which types the call `never` but resolves no callee,
  // so lowering failed with "no concrete checked type is available".
  static constexpr std::array<std::string_view, 5> k_prelude_function_modules =
      {"std.console", "std.iter", "std.algo", "std.traits", "std.panic"};
  for (const auto module_name : k_prelude_function_modules) {
    if (const auto *source = index_.find_module(module_name)) {
      if (const auto it = source->functions.find(std::string(name));
          it != source->functions.end()) {
        return std::pair{it->second, source};
      }
    }
  }
  return std::nullopt;
}

auto checker::resolve_trait_decl_from(const std::vector<std::string> &path,
                                      const module_members *home,
                                      file_id_type file)
    -> const ast::trait_decl * {
  const auto scope = declaring_scope(*this, home, file);
  const auto saved_no_prelude = std::exchange(file_.file_no_prelude_, false);
  const auto found = find_trait_decl(path);
  file_.file_no_prelude_ = saved_no_prelude;
  return found.has_value() ? found->ref.decl : nullptr;
}

/// The arity of the trait's constructor parameter when `impl`'s trait
/// abstracts over a type constructor (`trait monad[M[_]]`) — the fact
/// that makes a *bare* generic name legal as the impl's `for` target
/// (`impl monad for option` names the constructor, not an instantiation).
/// `nullopt` for ordinary traits and trait-less inherent impls.
auto checker::impl_expected_ctor_arity(const impl_ref &impl)
    -> std::optional<size_t> {
  const auto *trait_decl = trait_of_impl(impl);
  if (trait_decl == nullptr || trait_decl->type_params.empty()) {
    return std::nullopt;
  }
  const auto arity = trait_decl->type_params.front().higher_kinded_arity;
  return arity > 0 ? std::optional<size_t>{arity} : std::nullopt;
}

/// Resolves the concrete type an impl block targets (its `for` clause),
/// against the impl's own generic parameters. For an impl of a
/// higher-kinded trait the target resolves to the unapplied constructor
/// (`ctor_ref_kind`) rather than an instantiation.
auto checker::resolve_impl_target(const impl_ref &impl) -> type_id {
  if (impl.decl->for_type == nullptr) {
    return k_unknown_type;
  }
  note_impl_projections(impl);
  auto param_bindings = type_scope{};
  for (const auto &param : impl.decl->type_params) {
    if (!param.name.empty()) {
      param_bindings.emplace(
          param.name, session_.types_.type_param(
                          param.name, param.higher_kinded_arity, &param));
    }
  }
  const auto *home = index_.find_module(impl.module_name);
  const auto scope = declaring_scope(*this, home, impl.file_id);
  const auto ctx =
      resolve_ctx{.module = home,
                  .param_bindings = &param_bindings,
                  .use_type_param_stack = false,
                  .quiet = true,
                  .expected_ctor_arity = impl_expected_ctor_arity(impl)};
  return resolve_type(*impl.decl->for_type, ctx);
}

/// Resolves the type an extend block targets (its `extend` clause) as a
/// *pattern*: a parameterized block's own parameters resolve to rigid
/// `type_param` stand-ins, so `extend[T] holder[T]` yields `holder[T]` for
/// later unification against a concrete receiver, exactly as
/// `resolve_impl_target` does for `impl`.
auto checker::resolve_extend_target(const extend_ref &ext) -> type_id {
  if (ext.decl->for_type == nullptr) {
    return k_unknown_type;
  }
  auto param_bindings = type_scope{};
  for (const auto &param : ext.decl->type_params) {
    if (!param.name.empty()) {
      param_bindings.emplace(
          param.name, session_.types_.type_param(
                          param.name, param.higher_kinded_arity, &param));
    }
  }
  const auto *home = index_.find_module(ext.module_name);
  const auto scope = declaring_scope(*this, home, ext.file_id);
  const auto ctx = resolve_ctx{.module = home,
                               .param_bindings = &param_bindings,
                               .use_type_param_stack = false,
                               .quiet = true};
  return resolve_type(*ext.decl->for_type, ctx);
}

/// Builds `cache_.method_tables_.declared` once per session (idempotent via
/// `cache_.methods_built_`): for every impl block in every module, records its
/// methods against the impl's target type declaration, plus — for a trait impl
/// — the target trait's default-bodied methods, so calling a non-overridden
/// default method through the impl works without duplicating its body per type.
/// Also records every `extend` block's methods, against the target's
/// `type_decl` when it names a user type or against the target's builtin
/// name (`cache_.method_tables_.extend_by_builtin`) otherwise.
///
/// An impl's copies of its trait's defaults are registered with its written
/// methods, and their bodies are checked in a second pass (`defaults`,
/// below) rather than inline as each impl is visited: checking one can
/// itself call `find_method`/`build_method_table` reentrantly (e.g. a
/// default `read_to_end` calling `list[byte].push`).
/// `cache_.methods_built_` is already `true` by then, so a reentrant call would
/// see whatever subset of
/// `cache_.method_tables_.declared`/`cache_.method_tables_.extend_by_builtin`
/// this loop happened to have populated so far — order-dependent on
/// `index_.modules`'s (unordered) iteration order, i.e. on which module
/// the compile's entry point happens to be (spec/todo.md item 18). Doing
/// every registration for every module first, then checking the default
/// bodies, means a reentrant lookup always sees the fully built table.
auto checker::build_method_table() -> void {
  if (cache_.methods_built_) {
    return;
  }
  cache_.methods_built_ = true;

  auto defaults = std::vector<const ast::func_decl *>{};

  for (const auto &[module_name, members] : index_.modules) {
    for (const auto &ext : members.extends) {
      const auto missing_before = cache_.missing_constants_;
      const auto target = strip_refs(resolve_extend_target(ext));
      if (cache_.missing_constants_ != missing_before) {
        late_blocks_.push_back(late_block{
            .members = &members, .extend = ext, .target = target});
        continue;
      }
      register_extend_methods(members, ext);
    }

    for (const auto &impl : members.impls) {
      if (!put_off_late_impl(members, impl)) {
        register_impl_methods(members, impl, defaults);
      }
    }
  }
  settle_own_collections();

  if (!late_blocks_.empty()) {
    late_defaults_ = std::move(defaults);
    return;
  }
  for (const auto *decl : defaults) {
    check_trait_default(*decl);
  }
}

auto checker::register_extend_methods(const module_members &members,
                                      const extend_ref &ext) -> void {
  const auto target = strip_refs(resolve_extend_target(ext));
  const auto &target_entry = session_.types_.entry(target);
  auto extend_methods = std::deque<method_entry>{};
  for (const auto &item : ext.decl->items) {
    if (item == nullptr || item->has_error ||
        item->kind != ast::node_kind::func_decl) {
      continue;
    }
    const auto *method = ast::as<const ast::func_decl>(item.get());
    method_selves_.emplace(method, method_self{.type = target});
    extend_methods.push_back(method_entry{
        .decl = method,
        .owner = &members,
        .from_trait = nullptr,
        .is_extension = true,
        // An `extend` block is an inherent impl, and gets the same
        // per-receiver instance discipline: without these two an
        // `extend` on a generic type type-checked and then compiled
        // nothing at all (spec/todo.md items 7 and 11).
        .file_id = ext.file_id,
        .block_type_params = &ext.decl->type_params,
        .impl_target_pattern = target,
    });
  }
  if (extend_methods.empty()) {
    return;
  }
  if (target_entry.decl != nullptr) {
    auto &methods = cache_.method_tables_.declared[target_entry.decl];
    methods.insert(methods.end(), extend_methods.begin(),
                   extend_methods.end());
  } else if (!target_entry.name.empty()) {
    auto &methods =
        cache_.method_tables_.extend_by_builtin[target_entry.name];
    methods.insert(methods.end(), extend_methods.begin(),
                   extend_methods.end());
  }
}

/// Registers one `impl` block's methods in the method table: its own methods
/// and, for a trait impl, the trait's methods it does not override. Each
/// copy of a default is added to `defaults`, for the caller to check its body
/// — see `build_method_table`.
auto checker::register_impl_methods(
    const module_members &members, const impl_ref &impl,
    std::vector<const ast::func_decl *> &defaults) -> void {
  const auto *trait_decl = trait_of_impl(impl);
  const auto target = strip_refs(resolve_impl_target(impl));
  const auto &target_entry = session_.types_.entry(target);
  // An impl of a higher-kinded trait for a *prelude* constructor
  // (`impl monad for option`) has no `type_decl` to key
  // `cache_.method_tables_.declared` by; its methods go in the
  // constructor-name-keyed table instead.
  const auto is_builtin_ctor_target =
      target_entry.kind == type_kind::ctor_ref_kind &&
      target_entry.decl == nullptr;
  // An impl for an *applied* prelude generic (`impl from_iter[int32]
  // for list[int32]`). Like the bare-constructor case it has no
  // `type_decl` to key `cache_.method_tables_.declared` by, and it used to fall
  // into the `continue` below: the impl was parsed and coherence-checked, then
  // silently never registered, so its members did not exist as far as
  // every lookup was concerned. `collect`'s collector impls are all
  // this shape, which is why `list[int32].from_iter(...)` reported no
  // such static member however it was written.
  const auto is_builtin_applied_target =
      target_entry.kind == type_kind::builtin_generic_kind &&
      target_entry.decl == nullptr && !target_entry.name.empty();
  // An impl for a builtin *scalar* (`impl zero for int32`). The third
  // instance of the same shape: no `type_decl`, so it fell into the
  // `continue` and was parsed, coherence-checked, and then silently
  // never registered. `int32` and friends are where the numeric
  // identity traits have to land, since nothing else can name a zero.
  const auto is_builtin_scalar_target =
      target_entry.kind == type_kind::builtin_kind &&
      target_entry.decl == nullptr && !target_entry.name.empty();
  // An impl for a tuple, an array or a raw pointer (`impl[A, B] eq for
  // (A, B)`): a structural type, with no declaration either. Its methods
  // share the table of every tuple, array or pointer; lookup keeps the ones whose
  // target has the receiver's shape (`resolve_builtin_impl`).
  const auto is_structural_target =
      target_entry.kind == type_kind::tuple_kind ||
      target_entry.kind == type_kind::array_kind ||
      target_entry.kind == type_kind::ptr_kind ||
      target_entry.kind == type_kind::fn_kind;
  // An impl for a parameter (`impl[T] named for T`) serves every type its
  // bounds admit, so no type's own table can list it.
  const auto is_blanket = is_blanket_target(target) && trait_decl != nullptr;
  if (target_entry.decl == nullptr && !is_builtin_ctor_target &&
      !is_builtin_applied_target && !is_builtin_scalar_target &&
      !is_structural_target && !is_blanket) {
    return;
  }
  auto &methods = is_blanket ? cache_.method_tables_.blanket
                  : (is_builtin_ctor_target || is_builtin_applied_target ||
                   is_builtin_scalar_target || is_structural_target)
                      ? cache_.method_tables_.impl_by_builtin[target_entry.name]
                      : cache_.method_tables_.declared[target_entry.decl];
  const auto already = methods.size();
  auto overridden_names = std::unordered_set<std::string>{};
  // Owned: `target_entry` is a reference into `type_table`, which reading
  // the impl's header can grow.
  const auto target_type_name = std::string(target_entry.name);

  // Trait methods with default bodies are callable through the impl. Each
  // method names the impl it comes from, which is how a lookup that has
  // chosen the impl finds it.
  const auto *record = add_impl_record(members, impl);
  auto trait_args = std::vector<type_id>{};
  if (record != nullptr && read_impl_header(*impl_of_decl_.at(impl.decl))) {
    trait_args = record->args;
  }
  for (const auto &item : impl.decl->items) {
    if (item == nullptr || item->has_error ||
        item->kind != ast::node_kind::func_decl) {
      continue;
    }
    const auto *decl = ast::as<const ast::func_decl>(item.get());
    overridden_names.insert(decl->name);
    method_selves_.emplace(decl, method_self{.type = target,
                                             .trait = trait_decl,
                                             .trait_args = trait_args});
    methods.push_back(method_entry{
        .decl = decl,
        .owner = &members,
        .from_trait = nullptr,
        .is_extension = false,
        .trait_decl = trait_decl,
        .impl = record,
        .file_id = impl.file_id,
        .block_type_params = &impl.decl->type_params,
        .impl_target_pattern = target,
        .block_where = &impl.decl->where_constraints,
    });
  }

  if (trait_decl == nullptr) {
    return;
  }
  const auto [trait_module, trait_file_id] = trait_home(*trait_decl);
  for (const auto &item : trait_decl->items) {
    if (item == nullptr || item->kind != ast::node_kind::func_decl) {
      continue;
    }
    const auto *decl = ast::as<const ast::func_decl>(item.get());
    const auto action = classify_trait_item(*decl, overridden_names);
    if (action == trait_item_action::overridden) {
      continue;
    }
    if (action == trait_item_action::register_as_declared) {
      methods.push_back(method_entry{
          .decl = decl,
          .owner = trait_module,
          .from_trait = trait_decl,
          .trait_decl = trait_decl,
          .impl = record,
          .file_id = trait_file_id,
      });
      continue;
    }
    const auto *copy = register_trait_default(
        *decl, target, target_type_name,
        trait_default{.trait_decl = trait_decl,
                      .impl = record,
                      .trait_module = trait_module,
                      .trait_file_id = trait_file_id,
                      .impl_type_params = &impl.decl->type_params,
                      .impl_where = &impl.decl->where_constraints,
                      .impl_module = &members,
                      .impl_file_id = impl.file_id,
                      .fixed_type_params = trait_default_bindings(
                          session_.types_, trait_decl, target)},
        methods);
    if (copy != nullptr) {
      defaults.push_back(copy);
    }
  }
  static constexpr auto k_for_bounds = std::array<std::string_view, 7>{
      "index",         "index_ref", "index_mut",    "index_view_mut",
      "index_set",     "iterator",  "into_iterator"};
  if ((record != nullptr && record->by_rule) ||
      (!is_blanket && session_.types_.entry(target).decl == nullptr &&
       in_standard_library(members.module_name) &&
       std::ranges::any_of(k_for_bounds, [&](std::string_view name) -> bool {
         return trait_decl == standard_trait(name);
       }))) {
    for (auto i = already; i < methods.size(); ++i) {
      methods[i].gives_way = methods[i].impl == record;
    }
  }
}

/// The impl a `deriving` clause produced is of the trait the clause means.
/// The name written in the impl is not looked up where the type is declared,
/// since a module can have a trait of its own called `eq`.
auto checker::add_derived_impl(const ast::type_decl &type,
                               std::string_view trait, impl_ref impl) -> void {
  if (auto *record = derived_record(type, trait)) {
    cache_.trait_of_impl_.insert_or_assign(impl.decl, record->trait);
    impl_of_decl_.emplace(impl.decl, record);
    record->ref = impl;
    record->header = impl_record::stage::unread;
  }
  add_synthesized_impl(std::move(impl));
}

/// Adds an `impl` a splice or a `deriving` clause produced to the program.
/// Splices run on the VM once the method table and coherence records for
/// the written `impl`s exist, so the new one is added to both directly.
/// Compile-time code that ran before it was added did not see it.
auto checker::add_synthesized_impl(impl_ref impl) -> void {
  build_method_table();
  auto &members = index_.modules[impl.module_name];
  members.impls.push_back(std::move(impl));
  const auto &added = members.impls.back();
  if (put_off_late_impl(members, added)) {
    return;
  }
  auto defaults = std::vector<const ast::func_decl *>{};
  register_impl_methods(members, added, defaults);
  if (late_blocks_.empty()) {
    for (const auto *decl : defaults) {
      check_trait_default(*decl);
    }
  } else {
    std::ranges::copy(defaults, std::back_inserter(late_defaults_));
  }
  record_impl_coherence(added);
  settle_own_collections();
}

/// The copy exists so that its body can be checked with `self` as the impl's
/// target, e.g. `file`. The trait's own body is checked once, with `self` as
/// a parameter (`check_trait_decl`), and its records can never resolve
/// `self.write(buf)` to a real declaration. Everything after the copy is the
/// path of a method the impl writes: a `method_entry` with the impl's
/// parameters, and a place in `session_.synthesized_trait_defaults_` so that
/// the emitter plans it. A body `ast::clone_func_decl` cannot copy is
/// reported here rather than left uncallable.
auto checker::register_trait_default(const ast::func_decl &decl, type_id target,
                                     const std::string &target_type_name,
                                     trait_default origin,
                                     std::deque<method_entry> &methods)
    -> const ast::func_decl * {
  auto cloned = ast::clone_func_decl(decl);
  if (!cloned.has_value()) {
    auto diag = diagnostic(
        diagnostic_level::error,
        std::format("cannot make `{}` callable on `{}`: its default body "
                    "in `{}` uses a construct trait-default monomorphization "
                    "doesn't support yet",
                    decl.name, target_type_name,
                    origin.trait_module->module_name),
        origin.trait_file_id);
    diag.with_label(cloned.error().span, cloned.error().message);
    emit_diag(diag);
    return nullptr;
  }
  const auto *copy = cloned->get();
  session_.synthesized_decls_.push_back(std::move(*cloned));

  method_selves_.emplace(
      copy, method_self{.type = target,
                        .trait = origin.trait_decl,
                        .trait_args = origin.impl != nullptr
                                          ? origin.impl->args
                                          : std::vector<type_id>{},
                        .is_default = true});
  methods.push_back(method_entry{
      .decl = copy,
      .owner = origin.trait_module,
      .from_trait = nullptr,
      .trait_decl = origin.trait_decl,
      .impl = origin.impl,
      .file_id = origin.trait_file_id,
      .fixed_type_params = origin.fixed_type_params,
      .block_type_params = origin.impl_type_params,
      .impl_target_pattern = target,
      .block_where = origin.impl_where,
      .block_module = origin.impl_module,
      .block_file = origin.impl_file_id,
  });
  session_.synthesized_trait_defaults_.push_back(synthesized_method{
      .decl = copy,
      .target_type_name = target_type_name,
      .owner_module = origin.trait_module->module_name,
      .block_type_params = origin.impl_type_params->empty()
                               ? nullptr
                               : origin.impl_type_params});
  trait_defaults_.emplace(copy, std::move(origin));
  return copy;
}

/// The body is checked as a written method of the impl is: under the impl's
/// parameters and facts, with nothing of the code that asked in scope. The
/// names in it are read where the trait is written.
auto checker::check_trait_default(const ast::func_decl &decl) -> void {
  auto &found = trait_defaults_.at(&decl);
  if (std::exchange(found.checked, true)) {
    return;
  }
  const auto origin = found; // copy: checking can register more
  auto context = body_context{};
  swap_body_context(context);
  auto saved_values = std::exchange(session_.const_param_values_, {});
  const auto *saved_template =
      std::exchange(function_.current_template_, nullptr);
  auto saved_facts = std::exchange(scoped_facts_, {});
  auto saved_domains = std::exchange(scoped_domains_, {});
  const auto saved_no_prelude = file_.file_no_prelude_;
  session_.enclosing_block_type_params_ = origin.impl_type_params;
  // The impl's `where` names resolve where the impl was written.
  (void)in_module_context(
      *origin.impl_module, origin.impl_file_id, [&] -> bool {
        push_type_params(*origin.impl_type_params);
        record_declared_facts(*origin.impl_type_params, origin.impl_where);
        return true;
      });
  (void)in_module_context(
      *origin.trait_module, origin.trait_file_id, [&] -> bool {
        if (const auto file = input_files_.find(origin.trait_file_id);
            file != input_files_.end()) {
          file_.file_no_prelude_ = file->second->no_prelude;
        }
        if (!default_serves_self(decl)) {
          std::ranges::find(session_.synthesized_trait_defaults_, &decl,
                            &synthesized_method::decl)
              ->unusable = true;
          return true;
        }
        read_self_of(decl);
        if (!origin.fixed_type_params.empty()) {
          function_.type_params_.push_back(origin.fixed_type_params);
        }
        function_.type_params_.push_back(
            default_trait_params(method_selves_.at(&decl)));
        function_.default_of_ = origin.impl;
        push_scope();
        check_function(decl, /*at_module_scope=*/false);
        pop_scope();
        return true;
      });
  file_.file_no_prelude_ = saved_no_prelude;
  scoped_facts_ = std::move(saved_facts);
  scoped_domains_ = std::move(saved_domains);
  function_.current_template_ = saved_template;
  session_.const_param_values_ = std::move(saved_values);
  swap_body_context(context);
}

namespace {

/// How far an imported module and one of the prelude's are, behind every
/// module around the code (`checker::extension_distance`), and a method of
/// theirs that is not `pub`.
constexpr auto k_used_module = 1000;
constexpr auto k_prelude_module = 1001;
constexpr auto k_private_method = 1002;

/// The modules whose `extend` blocks the prelude brings in.
constexpr auto k_prelude_extension_modules = std::array<std::string_view, 6>{
    "std.iter",   "std.list",   "std.option",
    "std.result", "std.shared", "std.string"};

} // namespace

auto checker::method_lookup() -> method_resolver {
  return method_resolver{
      session_.types_, cache_.method_tables_, &has_builtin_inherent_method,
      [this](const method_entry &method, type_id type) -> bool {
        return std::ranges::contains(impls_for(type, method.impl->trait),
                                     method.impl, &impl_match::impl);
      },
      [this](const method_entry &method) -> std::optional<int> {
        auto away = extension_distance(*method.owner);
        // A block beside its type goes where the type does, as far off as a
        // used module's.
        if (!away.has_value() &&
            method.impl_target_pattern != k_unknown_type &&
            session_.types_.entry(strip_refs(method.impl_target_pattern))
                    .module_name == method.owner->module_name) {
          away = k_used_module;
        }
        // A method the code may not call is meant only when no other is, so
        // that the call is reported as one of a private method.
        const auto is_private =
            away.has_value() && *away >= k_used_module &&
            method.decl->visibility != ast::visibility::pub;
        return is_private ? std::optional{k_private_method} : away;
      }};
}

auto checker::extension_distance(const module_members &home) const
    -> std::optional<int> {
  const auto &path = scope_path();
  if (&home == file_.module_ || home.module_name == path) {
    return 0;
  }
  if (is_same_or_descendant_module(path, home.module_name)) {
    return static_cast<int>(std::ranges::count(path, '.') -
                            std::ranges::count(home.module_name, '.'));
  }
  if (file_.module_ != nullptr &&
      home.module_name == file_.module_->functor_owner) {
    return 1;
  }
  if (used_modules().contains(home.module_name)) {
    return k_used_module;
  }
  const auto file = input_files_.find(file_.file_id_);
  const auto has_prelude =
      file == input_files_.end() || !file->second->no_prelude;
  return has_prelude && std::ranges::contains(k_prelude_extension_modules,
                                              home.module_name)
             ? std::optional{k_prelude_module}
             : std::nullopt;
}

auto checker::used_modules() const -> const std::unordered_set<std::string> & {
  const auto [entry, added] = cache_.used_modules_.try_emplace(
      std::tuple{file_.file_id_.uses(), file_.module_,
                 static_cast<file_id_type>(file_.file_id_)});
  auto &used = entry->second;
  if (!added) {
    return used;
  }
  auto expanded = std::unordered_set<const module_members *>{};
  auto waiting = std::vector<import_binding>{};
  for (const auto *binding : imports_in_scope()) {
    waiting.push_back(*binding);
  }
  while (!waiting.empty()) {
    const auto binding = std::move(waiting.back());
    waiting.pop_back();
    const auto named = join_strings(import_target(binding), ".");
    const auto *whole = index_.find_module(named);
    // `use lib.parse` uses `lib`, and `use lib` uses `lib` with what it
    // re-exports.
    used.insert(whole != nullptr ? named : join_strings(binding.path, "."));
    if (whole == nullptr || !expanded.insert(whole).second) {
      continue;
    }
    for (const auto &reexport : whole->reexports) {
      waiting.append_range(index_.settle_import(reexport, file_.file_id_));
    }
  }
  return used;
}

auto checker::hidden_extension_help(const type_entry &entry, type_id instance,
                                    std::string_view name)
    -> std::optional<std::string> {
  const auto *method = method_lookup().hidden_extension(entry, instance, name);
  if (method == nullptr) {
    return std::nullopt;
  }
  const auto &home = *method->owner;
  const auto shown = session_.types_.display(method->impl_target_pattern);
  if (!home.functor_path.empty()) {
    return std::format("An `extend {}:` in `{}` has a `{}`. Import that module "
                       "with its arguments to call it.",
                       shown, home.functor_path, name);
  }
  return std::format("`{0}` gives `{1}` a method `{2}`. To call it here, "
                     "write `use {0}`.",
                     home.module_name, shown, name);
}

auto checker::report_rival_extension(const method_entry &chosen,
                                     type_id receiver, source_span span)
    -> bool {
  const auto type = strip_refs(settle(receiver));
  const auto *rival = method_lookup().rival_extension(type, chosen);
  if (rival == nullptr) {
    return false;
  }
  const auto &name = chosen.decl->name;
  auto both = std::array{&chosen, rival};
  std::ranges::sort(both, {}, [](const method_entry *method) -> std::string {
    return method->owner->module_name;
  });
  auto diag = diagnostic(diagnostic_level::error,
                         std::format("`{}` is ambiguous on `{}`", name,
                                     session_.types_.display(type)),
                         file_.file_id_);
  diag.with_label(span, "more than one `extend` block provides this method");
  for (const auto *method : both) {
    diag.children.push_back(
        diagnostic(diagnostic_level::note,
                   std::format("`{}` declares `{}` here",
                               method->owner->module_name, name),
                   method->file_id)
            .with_label(method->decl->span, "one of the methods"));
  }
  diag.with_help(std::format("Remove the `use` of `{}` or of `{}`, or move it "
                             "into the functions that need it.",
                             both[0]->owner->module_name,
                             both[1]->owner->module_name));
  emit_diag(diag);
  mark_error();
  return true;
}

auto checker::note_program_override(const method_entry &method,
                                    type_id receiver, source_span call)
    -> void {
  if (file_.module_ == nullptr ||
      !in_standard_library(file_.module_->module_name)) {
    return;
  }
  const auto &home = method.impl != nullptr ? method.impl->ref.module_name
                                            : method.owner->module_name;
  if (in_standard_library(home) ||
      (method.trait_decl != nullptr &&
       in_standard_library(trait_home(*method.trait_decl).first->module_name))) {
    return;
  }
  auto noted = program_override{.library_file = file_.file_id_,
                                .call = call,
                                .function = call,
                                .method = method.decl->name,
                                .receiver = session_.types_.display(
                                    strip_refs(settle(receiver)))};
  if (method.impl != nullptr && method.impl->ref.decl != nullptr) {
    const auto &impl = *method.impl->ref.decl;
    noted.program_file = method.impl->ref.file_id;
    noted.source = display_impl(*method.impl);
    noted.block = impl.trait_type->span;
  } else {
    noted.program_file = method.file_id;
    noted.source =
        std::format("impl {}",
                    session_.types_.display(method.impl_target_pattern));
    noted.block = method.decl->span;
  }
  if (const auto file = input_files_.find(file_.file_id_);
      file != input_files_.end()) {
    const auto look = [&](const ast::node &node) -> bool {
      const auto around =
          node.span.start <= call.start && call.end <= node.span.end;
      if (around && node.kind == ast::node_kind::func_decl) {
        noted.function = node.span;
      }
      return around || &node == file->second;
    };
    ast::walk(*file->second, look);
  }
  session_.program_overrides_.push_back(std::move(noted));
}

/// The receiver is `instance`, whose own `type_id` is `id`; `id` is used to
/// pick between impls on different instantiations of one generic
/// declaration, and passing `k_unknown_type` keeps the declaration-level
/// behavior for callers that have only a `type_entry` in hand.
auto checker::resolve_method(const type_entry &instance, type_id id,
                             std::string_view name,
                             const method_filter &accepts)
    -> method_resolution {
  build_method_table();
  need_late_methods(instance, name);
  const auto found = method_lookup().resolve(instance, id, name, accepts);
  // A derived method comes before a blanket impl's, as a written one does.
  const auto blanket = found.method != nullptr &&
                       found.method->impl != nullptr &&
                       is_blanket_target(found.method->impl->target);
  if (found.found() && !blanket) {
    return found;
  }
  // A refined type with no method of its own has its base's.
  if (!found.found() && instance.kind == type_kind::refinement_kind) {
    return resolve_method(session_.types_.strip_refinement(id), name, accepts);
  }
  // Nothing provides `name` for this receiver. If the receiver is a
  // concrete instantiation of a generic `deriving` type, this is the point
  // at which that instantiation's methods get derived — lazily, because no
  // earlier phase can know which instantiations exist. Ordering the two
  // this way is what gives a hand-written `impl` priority over a derived
  // one for free: a type that already had the method never reaches the
  // derivation at all.
  if (!ensure_derived_instance_impls(id, name)) {
    return found;
  }
  return method_lookup().resolve(session_.types_.entry(id), id, name, accepts);
}

auto checker::resolve_method(type_id receiver, std::string_view name,
                             const method_filter &accepts)
    -> method_resolution {
  // A copy: deriving can intern types, and the table may move its entries.
  const auto entry = session_.types_.entry(receiver);
  return resolve_method(entry, receiver, name, accepts);
}

auto checker::find_method(const type_entry &instance, std::string_view name,
                          type_id instance_id, const method_filter &accepts)
    -> const method_entry * {
  const auto found = resolve_method(instance, instance_id, name, accepts);
  return found.origin == method_origin::declared ? found.method : nullptr;
}

/// Whether `name` is one of `k_builtin_methods`' entries for `object`.
/// Asked by name rather than through `builtin_method_result`, whose answer
/// for an element-typed method is the element — an open leaf, which
/// `is_unknown` cannot tell from "no such method".
auto checker::has_builtin_inherent_method(const type_entry &object,
                                          std::string_view name) -> bool {
  const auto owner = builtin_method_owner(object);
  return !owner.empty() && std::ranges::any_of(k_builtin_methods,
                                               [&](const auto &method) -> bool {
                                                 return method.owner == owner &&
                                                        method.name == name;
                                               });
}

/// Rigid pattern unification (higher-kinded traits, Strategy #3): matches
/// `pattern` — a declared type mentioning the callee's own type parameters
/// — against the `concrete` type an argument actually has, binding each
/// parameter it meets to the corresponding concrete piece. Rigid means the
/// *shape* must already match: only the outermost nominal constructor is
/// consulted, two different constructors never unify, and nothing is
/// invented — a failed match simply binds nothing (argument checking has
/// its own diagnostics). First binding wins; later occurrences are left to
/// ordinary compatibility checking.
///
/// `allow_override` is for the one caller (`solve_from_bounds`) whose
/// `concrete` is not a heuristic but ground truth: a `where I: iterator[T]`
/// bound names T's one true value (I's actual element type), not merely a
/// type some argument's shape happens to suggest. A prior argument-derived
/// guess for the same name is replaced rather than left to silently win —
/// see the `&int32`-vs-`int32` `max_by`/`min_by` bug this was added for.
/// Solves `pattern`'s type parameters against `concrete`, adding what it
/// learns to `bindings`.
///
/// The structural walk this used to
/// be is gone, and the work is done by the one unifier
/// (`infer/rigid_match.h`). Every call site keeps the same
/// name-keyed-map interface, so this step swaps the algorithm and nothing
/// else — which the phase 0 golden is what verifies.
///
/// Two of the old walk's three defects are already gone with the swap:
/// an array's length now solves, and `&T` no longer matches `&mut T`.
/// Neither changed a single recorded decision, which is what the phase 0
/// golden was for.
///
/// The third — a reference meeting its target — is still switched on, and
/// is not a defect that can simply be turned off: `cli_test`, `std_test`
/// and `ownership_check_test` all depend on it, because the checker relies on
/// this matcher to absorb the auto-borrow at call sites that nothing else
/// performs. Removing it means giving that job to an explicit coercion
/// step, which is its own piece of work.
auto checker::match_params(type_id pattern, type_id concrete,
                           param_subst &bindings, bool allow_override) -> void {
  // An open leaf is an answer, not a gap: `iterator[U]` against the
  // `iterator[?a]` a literal-element list's iterator implements solves
  // `U := ?a`, which settles when the literal does. `is_unknown` counts a
  // leaf as unknown, so it is ruled out by kind here. So is `M[int32]` of
  // the caller's own `M`, which answers a parameter as any type does.
  if (pattern == concrete || says_nothing(concrete)) {
    return;
  }
  const auto matched = infer::match_pattern(session_.types_, pattern, concrete);
  // The failure is deliberately dropped: nearly every caller matches
  // speculatively (does this impl's target fit? what does the expected
  // type suggest?) and a miss there is an answer, not an error. The one
  // place a miss is the user's mistake — a generic call's arguments —
  // matches again and reports through blame (`report_argument_conflicts`).
  for (const auto &[param, solved] : matched.bindings) {
    if (allow_override) {
      // An answer still open (the leaf of a literal, or a list of them) is
      // told what it is, since the argument keeps its own type.
      if (const auto guess = bindings.find(param);
          guess != bindings.end() && guess->second != solved) {
        solve_leaves(solved, guess->second);
      }
      bindings.insert_or_assign(param, solved);
    } else {
      bindings.try_emplace(param, solved);
    }
  }
}

auto checker::says_nothing(type_id id) -> bool {
  const auto kind = session_.types_.entry(id).kind;
  return kind == type_kind::unknown_kind || kind == type_kind::error_kind;
}

/// Whether `id` mentions something still abstract — an unknown, a type
/// parameter, a parameter application — anywhere in its structure.
/// `is_unknown` answers the same question shallowly; this recurses, so
/// `option[B]` and `fn(int32) -> option[B]` count as abstract too.
///
/// `leaves_are_answers`: a metavariable counts as concrete. For a caller
/// comparing two candidate answers, `option[?a]` (the `?a` a later
/// statement will say) is an answer and `option[U]` is not.
auto checker::mentions_abstract_type(type_id id, bool leaves_are_answers)
    -> bool {
  if (leaves_are_answers &&
      session_.types_.entry(id).kind == type_kind::type_var_kind) {
    return false;
  }
  const auto entry =
      session_.types_.entry(id); // copy: callers may intern after
  // `M[int32]` of this body's own `M` is as settled as its `T`; one of a
  // callee's `M` stands for nothing until the call solves it.
  const auto own_application = entry.kind == type_kind::param_app_kind &&
                               is_rigid_param(entry.result);
  if (session_.types_.is_unknown(id) && !own_application) {
    return true;
  }
  for (const auto arg : entry.args) {
    if (mentions_abstract_type(arg, leaves_are_answers)) {
      return true;
    }
  }
  // `result` only means "component type" for these kinds; elsewhere it is
  // an unused default (`k_unknown_type`), which must not read as abstract.
  if (entry.kind == type_kind::fn_kind || entry.kind == type_kind::ref_kind ||
      entry.kind == type_kind::ptr_kind ||
      entry.kind == type_kind::array_kind) {
    return mentions_abstract_type(entry.result, leaves_are_answers);
  }
  return false;
}

/// Whether `id` is, or contains, an in-scope generic parameter — `J`,
/// `option[J]`, `fn(J) -> bool`.
///
/// Deliberately separate from `mentions_abstract_type`, which does not
/// look at `type_param_kind` at all and so reads a bare `J` as concrete.
/// Widening that one would change what every one of its callers means by
/// "abstract"; this asks the narrower question its callers actually need:
/// is this type still written in parameters, i.e. are we looking at a
/// template rather than at something instantiable?
/// Whether `id` is written in a template's parameters at all — a type
/// parameter, an application of one, or an open value (`n + 1`) — and so
/// means something different in each instance.
auto checker::mentions_template_param(type_id id) -> bool {
  const auto entry =
      session_.types_.entry(id); // copy: callers may intern after
  if (entry.trait != nullptr) { // an associated type, as abstract as its parts
    return mentions_template_param(entry.result) ||
           std::ranges::any_of(entry.args, [this](type_id arg) -> bool {
             return mentions_template_param(arg);
           });
  }
  if (entry.kind == type_kind::type_param_kind ||
      entry.kind == type_kind::param_app_kind ||
      entry.kind == type_kind::symbolic_value_kind) {
    return true;
  }
  for (const auto arg : entry.args) {
    if (mentions_template_param(arg)) {
      return true;
    }
  }
  if (entry.kind == type_kind::fn_kind || entry.kind == type_kind::ref_kind ||
      entry.kind == type_kind::ptr_kind ||
      entry.kind == type_kind::array_kind ||
      entry.kind == type_kind::refinement_kind) {
    return entry.result != k_unknown_type &&
           mentions_template_param(entry.result);
  }
  return false;
}

auto checker::mentions(type_id id, type_id part) -> bool {
  if (id == part) {
    return true;
  }
  const auto &entry = session_.types_.entry(id);
  return (entry.result != k_unknown_type &&
          entry.kind != type_kind::existential_kind &&
          mentions(entry.result, part)) ||
         std::ranges::any_of(entry.args, [&](type_id arg) -> bool {
           return mentions(arg, part);
         });
}

auto checker::mentions_type_param(type_id id) -> bool {
  const auto entry =
      session_.types_.entry(id); // copy: callers may intern after
  if (entry.trait != nullptr) { // an associated type, as abstract as its parts
    return mentions_type_param(entry.result) ||
           std::ranges::any_of(entry.args, [this](type_id arg) -> bool {
             return mentions_type_param(arg);
           });
  }
  if (entry.kind == type_kind::type_param_kind ||
      entry.kind == type_kind::param_app_kind) {
    return true;
  }
  for (const auto arg : entry.args) {
    if (mentions_type_param(arg)) {
      return true;
    }
  }
  if (entry.kind == type_kind::fn_kind || entry.kind == type_kind::ref_kind ||
      entry.kind == type_kind::ptr_kind ||
      entry.kind == type_kind::array_kind) {
    return mentions_type_param(entry.result);
  }
  return false;
}

/// Whether `id` has an `unknown` anywhere inside it, not only at the top.
/// `session_.types_.is_unknown` answers for the outermost type alone, which
/// reads a half-resolved `slice[_]` as resolved — it is not, and a caller that
/// stops there hands lowering a type with no element in it.
auto checker::mentions_unknown(type_id id) -> bool {
  const auto entry =
      session_.types_.entry(id); // copy: callers may intern after
  if (session_.types_.is_unknown(id)) {
    return true;
  }
  for (const auto arg : entry.args) {
    if (mentions_unknown(arg)) {
      return true;
    }
  }
  if (entry.kind == type_kind::fn_kind || entry.kind == type_kind::ref_kind ||
      entry.kind == type_kind::ptr_kind ||
      entry.kind == type_kind::array_kind) {
    return mentions_unknown(entry.result);
  }
  return false;
}

/// Rewrites `id` with every solved type parameter replaced by its
/// binding, re-interning bottom-up — so `M[B]` under `{M := option,
/// B := str}` comes back as *the* `option[str]` id, indistinguishable
/// from one written in source (the id-equality invariant substitution
/// must preserve). Unsolved parameters and unrepresentable corners pass
/// through unchanged, degrading to today's loosely-typed behavior rather
/// than erring.
auto checker::substitute_solved(type_id id, const param_subst &bindings)
    -> type_id {
  if (bindings.empty()) {
    return id;
  }
  // Keyed by the parameter's own id, so a parameter is replaced wherever it
  // stands — a bare `T`, or a constructor parameter `F` written unapplied.
  if (const auto it = bindings.find(id); it != bindings.end()) {
    return it->second;
  }
  const auto item = session_.types_.entry(id); // copy: interning below can push
  if (item.trait != nullptr) {
    const auto subject = substitute_solved(item.result, bindings);
    auto args = std::vector<type_id>{};
    for (const auto arg : item.args) {
      args.push_back(substitute_solved(arg, bindings));
    }
    return subject == item.result && args == item.args
               ? id
               : project(subject, *item.trait, args, item.assoc);
  }
  if (item.kind == type_kind::existential_kind) {
    return session_.types_.map_existential(id, [&](type_id arg) -> type_id {
      return substitute_solved(arg, bindings);
    });
  }
  if (item.kind == type_kind::symbolic_value_kind) {
    // A value parameter lives inside a polynomial, not as a slot of its
    // own, so its binding is applied to each variable it keys.
    auto values = std::unordered_map<std::string, linear_poly>{};
    for (const auto &term : item.value.terms) {
      const auto param = poly_var_identity(term.var);
      const auto it =
          param.has_value() ? bindings.find(*param) : bindings.end();
      if (it == bindings.end()) {
        continue;
      }
      if (const auto poly = slot_poly(session_.types_, it->second)) {
        values.emplace(term.var, *poly);
      }
    }
    return values.empty()
               ? id
               : session_.types_.symbolic_value(
                     item.result, poly_substitute(item.value, values));
  }
  if (item.kind == type_kind::param_app_kind) {
    // The head may be answered with a constructor, or with the caller's own
    // `N` in `def f[N[_]: monad]`; the arguments are answered either way.
    const auto it = bindings.find(item.result);
    auto args = std::vector<type_id>{};
    args.reserve(item.args.size());
    for (const auto arg : item.args) {
      args.push_back(substitute_solved(arg, bindings));
    }
    return session_.types_
        .apply(it != bindings.end() ? it->second : item.result, std::move(args))
        .value_or(id);
  }

  auto args = std::vector<type_id>{};
  args.reserve(item.args.size());
  auto changed = false;
  for (const auto arg : item.args) {
    const auto rewritten = substitute_solved(arg, bindings);
    changed = changed || rewritten != arg;
    args.push_back(rewritten);
  }
  const auto result = item.result != k_unknown_type
                          ? substitute_solved(item.result, bindings)
                          : item.result;
  changed = changed || result != item.result;
  if (!changed) {
    return id;
  }
  switch (item.kind) {
  case type_kind::builtin_generic_kind:
    return session_.types_.builtin_generic(item.name, std::move(args));
  case type_kind::tuple_kind:
    return session_.types_.tuple_of(std::move(args));
  case type_kind::fn_kind:
    return session_.types_.fn_of(std::move(args), result);
  case type_kind::ref_kind:
    return session_.types_.ref_to(result, item.is_mut);
  case type_kind::ptr_kind:
    return session_.types_.ptr_to(result, item.is_mut);
  case type_kind::array_kind:
    return args.empty() ? session_.types_.array_of(result, item.array_size,
                                                   k_unknown_type)
                        : array_with_length(result, args.front());
  case type_kind::struct_kind:
  case type_kind::sum_kind:
  case type_kind::opaque_kind:
    return item.decl != nullptr
               ? session_.types_.user_type(*item.decl, item.module_name,
                                           std::move(args))
               : id;
  default:
    return id;
  }
}

auto checker::same_name_impl_trait(type_id type, const ast::trait_decl &trait)
    -> const ast::trait_decl * {
  index_impls();
  auto found = std::vector<const ast::trait_decl *>{};
  for (const auto &[other, records] : impls_by_trait_) {
    if (other != &trait && other->name == trait.name) {
      found.push_back(other);
    }
  }
  // The table has no order of its own; a message names the same one each time.
  std::ranges::sort(found, {}, [](const ast::trait_decl *other) {
    return other->span.start;
  });
  const auto held =
      std::ranges::find_if(found, [&](const ast::trait_decl *other) -> bool {
        return has_impl(type, other);
      });
  return held == found.end() ? nullptr : *held;
}

/// Solves type parameters that a bound relates to an already-solved one.
///
/// `def map[I, T, U](it: I, f: fn(T) -> U) where I: iterator[T]` is the
/// shape every adapter in `spec/collections-algorithms-design.md` §5.3 is
/// built from, and the arguments alone cannot solve it: `it` answers `I`,
/// the lambda is what `T` is needed *for*, and nothing else mentions `T`.
/// The bound is the missing link — `I := counter` plus
/// `impl iterator[int32] for counter` gives `T := int32`.
///
/// Bounds are otherwise advisory in this compiler (they are not enforced at
/// the call site), and this does not change that: an unsatisfied bound
/// still says nothing here, it merely fails to contribute a binding.
/// Existing bindings are never overwritten, so a bound can turn an
/// unsolvable call into a solved one and never re-answer a call the
/// arguments already settled.
auto checker::solve_from_bounds(const ast::func_decl &decl,
                                const module_members *owner,
                                param_subst &bindings) -> void {
  auto pattern_params =
      generic_param_bindings(decl, /*enclosing_block_params=*/nullptr);
  const auto pattern_ctx = resolve_ctx{.module = owner,
                                       .param_bindings = &pattern_params,
                                       .use_type_param_stack = false,
                                       .quiet = true};

  const auto apply = [&](std::string_view subject_name,
                         const ast::type_expr &bound_expr) -> void {
    const auto subject = pattern_params.find(std::string(subject_name));
    if (subject == pattern_params.end()) {
      return;
    }
    const auto solved = bindings.find(subject->second);
    if (solved == bindings.end()) {
      return;
    }
    // A `+`-joined list contributes from each term independently; a bare
    // `Trait[Args]` is the one-term case of the same thing. Only a term
    // with arguments (`iterator[T]`) has anything to solve.
    auto terms = std::vector<const ast::named_type *>{};
    const auto add_term = [&](const ast::type_expr *term) -> void {
      if (term == nullptr || term->kind != ast::node_kind::named_type) {
        return;
      }
      const auto &named = ast::cast<const ast::named_type>(*term);
      if (!named.path.empty() && !named.type_args.empty()) {
        terms.push_back(&named);
      }
    };
    if (bound_expr.kind == ast::node_kind::bound_type) {
      for (const auto &term :
           ast::cast<const ast::bound_type>(bound_expr).value.terms) {
        add_term(term.type.get());
      }
    } else {
      add_term(&bound_expr);
    }
    if (terms.empty()) {
      return;
    }
    // The impl that answers the bound is chosen by the subject's head, so
    // a head still open (the result of a call waiting on its receiver) is
    // owed its answer now.
    if (solved->second != k_unknown_type) {
      solved->second = demand_shape(solved->second);
    }
    // Only the head has to be known: `list_iter[?a]` answers
    // `iterator[&?a]`, and the leaf travels on into `T`.
    if (session_.types_.is_unknown(solved->second) ||
        mentions_abstract_type(solved->second,
                               /*leaves_are_answers=*/true)) {
      return;
    }

    for (const auto *term : terms) {
      const auto &named = *term;
      const auto trait = in_declaring_context(
          decl, [&] { return find_trait_decl(named.path); });
      if (!trait.has_value()) {
        continue;
      }
      auto impl = find_impl(solved->second, trait->ref.decl);
      if (!impl.has_value()) {
        // Several impls at different arguments: the ones the call has
        // already solved choose among them.
        auto known = std::vector<type_id>{};
        for (const auto &arg : named.type_args) {
          const auto *type = ast::as<const ast::type_expr>(arg.value.get());
          const auto written = type == nullptr
                                   ? k_unknown_type
                                   : in_declaring_context(decl, [&] {
                                       return resolve_type(*type, pattern_ctx);
                                     });
          const auto open =
              std::ranges::any_of(pattern_params, [&](const auto &param) {
                return !bindings.contains(param.second) &&
                       mentions(written, param.second);
              });
          known.push_back(open ? k_unknown_type
                               : substitute_solved(written, bindings));
        }
        impl = find_impl(solved->second, trait->ref.decl, known);
      }
      if (!impl.has_value()) {
        continue;
      }
      const auto &concrete_args = impl->args;
      for (size_t i = 0; i < named.type_args.size() && i < concrete_args.size();
           ++i) {
        const auto *arg_type =
            ast::as<const ast::type_expr>(named.type_args[i].value.get());
        if (arg_type == nullptr) {
          continue;
        }
        const auto resolved_arg = in_declaring_context(
            decl, [&] { return resolve_type(*arg_type, pattern_ctx); });
        match_params(resolved_arg, concrete_args[i], bindings,
                     /*allow_override=*/true);
      }
    }
  };

  for (const auto &param : decl.type_params) {
    if (!param.is_value_param && param.bound_or_type != nullptr) {
      apply(param.name, *param.bound_or_type);
    }
  }
  for (const auto &constraint : decl.where_constraints) {
    if (constraint.subject == nullptr || constraint.bound_or_type == nullptr ||
        constraint.subject->kind != ast::node_kind::named_type) {
      continue;
    }
    const auto &subject = ast::cast<const ast::named_type>(*constraint.subject);
    if (!subject.path.empty()) {
      apply(subject.path.back(), *constraint.bound_or_type);
    }
  }
}

/// Result types of methods derived through `deriving` or prelude traits.
auto checker::derived_method_result(type_id instance, std::string_view name)
    -> std::optional<type_id> {
  const auto *decl = session_.types_.entry(instance).decl;
  const auto has = [&](std::string_view trait_name) -> bool {
    // The clause itself, so that a session without the standard library,
    // where the trait has no declaration, types the method too.
    return (decl != nullptr &&
            std::ranges::contains(decl->deriving, trait_name)) ||
           has_impl(instance, standard_trait(trait_name));
  };
  if (name == "show" && has("show")) {
    return session_.types_.builtin("str");
  }
  if (name == "debug" && has("debug")) {
    return session_.types_.builtin("str");
  }
  if (name == "hash" && has("hash")) {
    return session_.types_.builtin("uint64");
  }
  if (name == "cmp" && has("ord")) {
    // `ordering` is a real sum type in `std.traits`, not a builtin scalar,
    // so it has to be looked up rather than named. A session without the
    // standard library has no `ordering` at all; `k_unknown_type` is the
    // honest answer there, and unifies with whatever the caller expects
    // rather than inventing a second type with the same spelling.
    if (const auto found =
            find_type_decl_by_path({"std", "traits", "ordering"})) {
      return session_.types_.user_type(*found->first, found->second, {});
    }
    return k_unknown_type;
  }
  if (name == "eq" && has("eq")) {
    return session_.types_.builtin("bool");
  }
  return std::nullopt;
}

// ==========================================================================
//  Member lookup through `deref`
// ==========================================================================

/// Whether `type` itself provides `name` — a field, a method (declared,
/// trait, `extend`, or derived), or for a builtin its own method. Only
/// when it does not is `deref` consulted (spec ch. 18: the receiver's own
/// member wins). A type parameter or an existential is reported as having
/// it: bounds decide what those offer, and `deref` never guesses past
/// them.
auto checker::type_has_member(type_id type, std::string_view name) -> bool {
  const auto &entry = session_.types_.entry(type);
  switch (entry.kind) {
  case type_kind::struct_kind:
    return struct_field_type(entry, name).has_value() ||
           find_method(entry, name, type) != nullptr ||
           derived_method_result(type, name).has_value();
  case type_kind::sum_kind:
  case type_kind::opaque_kind:
    return find_method(entry, name, type) != nullptr ||
           derived_method_result(type, name).has_value();
  case type_kind::tuple_kind:
    return tuple_index_of(name).has_value() ||
           resolve_method(entry, type, name).found();
  case type_kind::builtin_kind:
  case type_kind::builtin_generic_kind:
  case type_kind::fn_kind:
    return resolve_method(entry, type, name).found();
  default:
    return true;
  }
}

/// `type`'s `std.traits.deref` method, when `type` is a struct, sum, or
/// opaque type that implements it.
auto checker::deref_method_of(type_id type) -> const method_entry * {
  const auto &entry = session_.types_.entry(type);
  if (entry.kind != type_kind::struct_kind &&
      entry.kind != type_kind::sum_kind &&
      entry.kind != type_kind::opaque_kind) {
    return nullptr;
  }
  return trait_method(type, standard_trait("deref"), {}, "deref");
}

/// Resolves one implicit `receiver.deref()` on a receiver of type
/// `handle`, through the same route a written `handle.deref()` takes, so
/// a generic impl (`impl[T] deref for shared[T]`) gets its per-receiver
/// instance. The call is built only to drive that route; what it resolved
/// to is moved into the returned step, and nothing keyed by the probe is
/// left behind for lowering to find.
///
/// Inside a template, a handle that is still written in the template's
/// parameters has no instance to name: only the result type is worked
/// out, and each instance resolves its own step (`defer_deref_steps`).
auto checker::resolve_deref_step(const ast::expr &receiver, type_id handle,
                                 source_span span)
    -> std::optional<deref_step> {
  return resolve_handle_step(receiver, handle, span, deref_method_of(handle));
}

/// `type`'s `std.traits.deref_mut` method, when it implements it.
auto checker::deref_mut_method_of(type_id type) -> const method_entry * {
  const auto &entry = session_.types_.entry(type);
  if (entry.kind != type_kind::struct_kind &&
      entry.kind != type_kind::sum_kind &&
      entry.kind != type_kind::opaque_kind) {
    return nullptr;
  }
  return trait_method(type, standard_trait("deref_mut"), {}, "deref_mut");
}

/// `resolve_deref_step` for a given handle method (`deref` or `deref_mut`).
auto checker::resolve_handle_step(const ast::expr &receiver, type_id handle,
                                  source_span span,
                                  const method_entry *method)
    -> std::optional<deref_step> {
  if (method == nullptr) {
    return std::nullopt;
  }
  const auto &entry = session_.types_.entry(handle);
  const auto callee_type = fn_type_of(*method->decl, method->owner);
  if (function_.current_template_ != nullptr &&
      mentions_template_param(handle)) {
    auto bindings = param_subst{};
    match_params(method->impl_target_pattern, handle, bindings);
    // The template's own `deref`, at the handle's arguments, when they are
    // all known; otherwise no callee, and the step is left to instances.
    auto template_callee = resolved_callee{};
    if (auto args = dispatch_template_args(*method, handle, generic_solution{});
        !args.empty()) {
      template_callee =
          resolved_callee{.decl = method->decl,
                          .owner_module = method->owner->module_name,
                          .impl_target_type = entry.name,
                          .receiver = nullptr,
                          .trait = method->trait_decl,
                          .template_args = std::move(args)};
    }
    return deref_step{.callee = std::move(template_callee),
                      .callee_type = callee_type,
                      .result = substitute_solved(
                          signature_return_type(*method->decl, method->owner,
                                                method->block_type_params),
                          bindings)};
  }
  auto block = param_subst{};
  if (method->block_type_params != nullptr) {
    match_params(method->impl_target_pattern, handle, block);
    solve_impl_value_params(*method, handle, block);
  }
  const auto result =
      substitute_solved(signature_return_type(*method->decl, method->owner,
                                              method->block_type_params),
                        block);
  auto callee = resolved_callee{.decl = method->decl,
                                .owner_module = method->owner->module_name,
                                .impl_target_type = entry.name,
                                .receiver = nullptr,
                                .trait = method->trait_decl};
  if (!impl_needs_instance(*method, entry)) {
    return deref_step{.callee = std::move(callee),
                      .callee_type = callee_type,
                      .result = result};
  }
  for (const auto &type_param : *method->block_type_params) {
    if (!type_param.name.empty() && !block.contains(param_id(type_param))) {
      report_block_param_not_on_receiver(span, type_param,
                                         method->decl->name,
                                         /*trait_method=*/true);
      return std::nullopt;
    }
  }
  // A `deref` step is not a call expression, but its instance is named by
  // the call pipeline's naming stage, so it is the one a written
  // `h.deref()` would name. The probe is the node that stage records
  // against and points its diagnostics at.
  auto probe = std::make_unique<ast::call_expr>();
  probe->span = span;
  const auto &call = *probe;
  session_.deref_probe_calls_.push_back(std::move(probe));
  const auto stage_callee =
      call_callee{.form = callee_form::member,
                  .decl = method->decl,
                  .owner = method->owner,
                  .decl_file = method->file_id,
                  .method = method,
                  .receiver = receiver_use::self_param,
                  .receiver_expr = &receiver,
                  .self_type = handle,
                  .target_name = std::string(entry.name),
                  .display_name = method->decl->name};
  const auto *instance =
      name_member_instance(call, stage_callee, handle, block,
                           generic_solution{}, /*check_bounds=*/true);
  session_.resolved_callees_.erase(&call);
  if (instance == nullptr) {
    return std::nullopt;
  }
  callee.decl = instance;
  callee.impl_target_type = "";
  return deref_step{.callee = std::move(callee),
                    .callee_type = callee_type,
                    .result = result};
}

/// The `deref` steps that take a receiver of type `object` to one that
/// has `name`, and the type they reach — or `nullopt` when `object` has
/// `name` itself, or no chain of `deref` impls reaches a type that does.
///
/// Never a guess: a receiver whose type still has open leaves is not
/// looked through (spec ch. 18), so a call waiting on its receiver is not
/// resolved against a target the receiver may turn out not to have.
auto checker::deref_chain(const ast::expr &receiver, type_id object,
                          std::string_view name, source_span span,
                          const trait_prefix *prefix)
    -> std::optional<std::pair<std::vector<deref_step>, type_id>> {
  const auto has_member = [&](type_id type) -> bool {
    return bound_provides(type, name, prefix) ||
           (prefix != nullptr ? has_prefixed_method(type, *prefix)
                              : type_has_member(type, name));
  };
  // Deep enough for a handle to a handle; a cycle of `deref` impls stops
  // here rather than looping.
  static constexpr size_t k_max_deref_depth = 8;
  auto current = strip_refs(settle(object));
  auto steps = std::vector<deref_step>{};
  // The first step's receiver is read through its references; each later
  // one is the referent of the reference the step before returned.
  auto receiver_derefs = reference_depth(session_.types_, settle(object));
  while (steps.size() < k_max_deref_depth) {
    if (mentions_type_var(current) || has_member(current)) {
      break;
    }
    auto step = resolve_deref_step(receiver, current, span);
    if (!step.has_value()) {
      break;
    }
    step->receiver_derefs = receiver_derefs;
    const auto returned = reference_depth(session_.types_, settle(step->result));
    receiver_derefs = static_cast<std::uint8_t>(returned > 0 ? returned - 1 : 0);
    current = strip_refs(settle(step->result));
    steps.push_back(std::move(*step));
  }
  if (steps.empty() || mentions_type_var(current) || !has_member(current)) {
    return std::nullopt;
  }
  return std::pair{std::move(steps), current};
}

/// Stores `steps` for `site`, where lowering and the ownership checker
/// read them.
auto checker::record_deref_steps(const deref_site &site,
                                 std::vector<deref_step> steps) -> void {
  // After the steps the place is the referent of the last one's result.
  if (!steps.empty()) {
    const auto &returned = session_.types_.entry(settle(steps.back().result));
    if (returned.kind == type_kind::ref_kind) {
      record_place_through(site, returned.result);
    }
  }
  if (site.path != nullptr) {
    auto &segments = session_.places_[site.path].segments;
    if (segments.size() < site.path->segments.size()) {
      segments.resize(site.path->segments.size());
    }
    segments[site.segment].deref = std::move(steps);
    return;
  }
  session_.places_[site.receiver].base.deref = std::move(steps);
}

/// In a template, where each instance records its own steps, how many
/// `deref` steps `site` takes, so a write through it can still be checked
/// in the template (`record_handle_deref_mut`).
auto checker::record_template_deref_count(const deref_site &site,
                                          std::size_t count) -> void {
  if (site.path != nullptr) {
    auto &segments = session_.template_path_deref_counts_[site.path];
    if (segments.size() < site.path->segments.size()) {
      segments.resize(site.path->segments.size());
    }
    segments[site.segment] = count;
    return;
  }
  session_.template_deref_counts_[site.receiver] = count;
}

/// The `deref` steps recorded for the place `node`, or null when it has
/// none.
auto checker::deref_steps_of(const ast::node *node) const
    -> const std::vector<deref_step> * {
  const auto found = session_.places_.find(node);
  if (found == session_.places_.end() || found->second.base.deref.empty()) {
    return nullptr;
  }
  return &found->second.base.deref;
}

/// Records that whatever uses the place `node` reads through the reference
/// layers of `have`, the type the place has after its `deref` steps.
auto checker::record_through(const ast::node &node, type_id have) -> void {
  session_.places_[&node].base.through =
      classify_lending(session_.types_, lending{.have = settle(have),
                                                .derefs = 0,
                                                .lends_str = false,
                                                .pending = true});
}

/// `record_through` for a field access's receiver or a dotted path's
/// segment.
auto checker::record_place_through(const deref_site &site, type_id have)
    -> void {
  if (site.path == nullptr) {
    if (site.receiver != nullptr) {
      record_through(*site.receiver, have);
    }
    return;
  }
  auto &segments = session_.places_[site.path].segments;
  if (segments.size() < site.path->segments.size()) {
    segments.resize(site.path->segments.size());
  }
  segments[site.segment].through =
      classify_lending(session_.types_, lending{.have = settle(have),
                                                .derefs = 0,
                                                .lends_str = false,
                                                .pending = true});
}

/// Whether `deref` steps are recorded for any segment of `path`.
auto checker::path_deref_steps_recorded(const ast::module_path_expr &path) const
    -> bool {
  const auto found = session_.places_.find(&path);
  return found != session_.places_.end() &&
         std::ranges::any_of(found->second.segments,
                             [](const place_reach &segment) -> bool {
                               return !segment.deref.empty();
                             });
}

/// Records `step` as segment `segment`'s `deref_mut` step of `path`, which
/// has `size` segments; no other segment of the path is written through.
auto checker::set_segment_deref_mut(const ast::module_path_expr &path,
                                    std::size_t size, std::size_t segment,
                                    deref_step step) -> void {
  auto &segments = session_.places_[&path].segments;
  if (segments.size() < size) {
    segments.resize(size);
  }
  for (auto &each : segments) {
    each.deref_mut.clear();
  }
  segments[segment].deref_mut = {std::move(step)};
}

/// How many `deref` steps `node` takes: recorded, or in a template,
/// counted (`record_template_deref_count`).
auto checker::deref_step_count(const ast::expr *node) const -> std::size_t {
  if (const auto *steps = deref_steps_of(node); steps != nullptr) {
    return steps->size();
  }
  if (const auto found = session_.template_deref_counts_.find(node);
      found != session_.template_deref_counts_.end()) {
    return found->second;
  }
  return 0;
}

/// `deref_step_count` for each segment of a dotted path.
auto checker::path_deref_step_counts(const ast::module_path_expr &path) const
    -> std::vector<std::size_t> {
  if (path_deref_steps_recorded(path)) {
    const auto found = session_.places_.find(&path);
    auto counts = std::vector<std::size_t>{};
    for (const auto &segment : found->second.segments) {
      counts.push_back(segment.deref.size());
    }
    return counts;
  }
  if (const auto found = session_.template_path_deref_counts_.find(&path);
      found != session_.template_path_deref_counts_.end()) {
    return found->second;
  }
  return {};
}

/// The receiver a deref chain at `site` is resolved against: the
/// `field_expr`'s object, or the path itself for a dotted path (whose
/// prefix has no node of its own; the probe only needs one for spans).
auto checker::deref_site_receiver(const deref_site &site) -> const ast::expr & {
  if (site.receiver != nullptr) {
    return *site.receiver;
  }
  return *site.path;
}

/// Looks `name` up through `deref` from a receiver of type `object` at
/// `site`, recording the steps when it is found there. Returns the type
/// the member is found on (stripped of references), or `nullopt` when
/// `object` has `name` itself or `deref` does not reach it.
///
/// In a template the steps are each instance's to resolve: the instance
/// is substituted from the template's records, which do not include
/// these (a step names a concrete `deref` instance), so the decision is
/// replayed against the instance's own receiver type.
auto checker::lookup_through_deref(const deref_site &site, type_id object,
                                   std::string_view name, source_span span,
                                   const trait_prefix *prefix)
    -> std::optional<type_id> {
  if (!site.active()) {
    return std::nullopt;
  }
  auto chain = deref_chain(deref_site_receiver(site), object, name, span, prefix);
  if (function_.current_template_ != nullptr) {
    defer_deref_steps(site, object, std::string(name), span, prefix);
  }
  if (!chain.has_value()) {
    return std::nullopt;
  }
  const auto target = chain->second;
  if (function_.current_template_ == nullptr) {
    record_deref_steps(site, std::move(chain->first));
  } else {
    record_template_deref_count(site, chain->first.size());
    // Steps through the template's own `deref` at known arguments are
    // recorded for the template too; the instances still record theirs.
    if (std::ranges::all_of(chain->first, [](const deref_step &step) -> bool {
          return step.callee.decl != nullptr;
        })) {
      record_deref_steps(site, std::move(chain->first));
    }
  }
  return target;
}

/// `lookup_through_deref`'s template half: each instance resolves the
/// steps against its own clone of the site.
auto checker::defer_deref_steps(const deref_site &site, type_id object,
                                std::string name, source_span span,
                                const trait_prefix *prefix) -> void {
  const auto *anchor = site.path != nullptr
                           ? static_cast<const ast::node *>(site.path)
                           : static_cast<const ast::node *>(site.receiver);
  defer_to_instances(
      *anchor,
      [this, site, object, name = std::move(name), span,
       of_trait = prefix != nullptr
                      ? std::optional<trait_prefix>{*prefix}
                      : std::nullopt](instance_subst &subst) -> void {
        auto clone = deref_site{.receiver = clone_of(subst, site.receiver),
                                .path = clone_of(subst, site.path),
                                .segment = site.segment};
        const auto concrete = substitute_type(object, subst);
        auto named = of_trait;
        if (named.has_value()) {
          for (auto &arg : named->args) {
            arg = substitute_type(arg, subst);
          }
        }
        auto chain = deref_chain(deref_site_receiver(clone), concrete, name,
                                 span, named.has_value() ? &*named : nullptr);
        if (chain.has_value()) {
          record_deref_steps(clone, std::move(chain->first));
        } else {
          record_place_through(clone, concrete);
        }
      });
}

/// The type `*operand` reads when `operand`'s type `handle` implements
/// `deref`: the target of the `&target` that `deref()` returns. Records
/// the one implicit `deref()` call as `operand`'s adjustment, which
/// lowering and the ownership checker read the same way they do for a
/// member found through `deref`. `nullopt` when `handle` does not
/// implement `deref` or is not yet known.
auto checker::deref_operator_target(const ast::expr &operand, type_id handle,
                                    source_span span)
    -> std::optional<type_id> {
  handle = settle(handle);
  if (deref_method_of(handle) == nullptr) {
    return std::nullopt;
  }
  if (mentions_type_var(handle)) {
    // What `*h` reads is the impl's `target`, which depends on the
    // handle's arguments (`mutex.new(5)`'s element), so they are owed now.
    const auto open = handle;
    handle = settle(demand_until(
        open, [&]() -> bool { return !mentions_type_var(settle(open)); }));
    if (mentions_type_var(handle)) {
      return std::nullopt;
    }
  }
  auto step = resolve_deref_step(operand, handle, span);
  if (function_.current_template_ != nullptr) {
    defer_to_instances(
        operand,
        [this, operand = &operand, handle,
         span](instance_subst &subst) -> void {
          const auto *clone = clone_of(subst, operand);
          const auto substituted = substitute_type(handle, subst);
          const auto concrete = strip_refs(substituted);
          if (auto instance = resolve_deref_step(*clone, concrete, span)) {
            instance->receiver_derefs =
                reference_depth(session_.types_, substituted);
            session_.places_[clone].base.deref = {std::move(*instance)};
          }
        });
  }
  if (!step.has_value()) {
    return std::nullopt;
  }
  const auto result = settle(step->result);
  if (function_.current_template_ == nullptr) {
    session_.places_[&operand].base.deref = {std::move(*step)};
  } else {
    session_.template_deref_counts_[&operand] = 1;
    // The template calls its own `deref` at the handle's arguments when
    // they are known (`mutex_guard[T]`); each instance names its own.
    if (step->callee.decl != nullptr) {
      session_.places_[&operand].base.deref = {*step};
    }
  }
  const auto &result_entry = session_.types_.entry(result);
  return result_entry.kind == type_kind::ref_kind ? result_entry.result
                                                  : result;
}

/// Whether a value whose type has head `entry` is certainly not something
/// `*` reads through: not a reference, pointer, cell, or `deref` handle.
/// Heads still open, and type parameters, are left to later checks.
auto checker::cannot_be_dereferenced(const type_entry &entry) -> bool {
  switch (entry.kind) {
  case type_kind::builtin_kind:
  case type_kind::builtin_generic_kind:
  case type_kind::tuple_kind:
  case type_kind::array_kind:
  case type_kind::fn_kind:
  case type_kind::struct_kind:
  case type_kind::sum_kind:
  case type_kind::opaque_kind:
    return true;
  default:
    return false;
  }
}

/// Reports `*x` where `x` is neither a reference, a raw pointer, a cell,
/// nor a type that implements `deref`.
auto checker::report_deref_of_non_reference(const ast::unary_expr &unary,
                                            type_id type) -> void {
  const auto shown = session_.types_.display(type);
  auto diag =
      diagnostic(diagnostic_level::error,
                 std::format("cannot dereference a value of type `{}`", shown),
                 file_.file_id_);
  diag.with_label(unary.span, std::format("`{}` is not a reference", shown));
  diag.with_note(
      "`*` reads the value a reference (`&T`, `&mut T`), a raw pointer, or "
      "a handle that implements `deref` points to");
  diag.with_help(std::format(
      "A value of type `{}` is not a reference to anything; use it without "
      "`*`. To make a type usable with `*`, implement `deref` for it.",
      shown));
  emit_diag(diag);
  mark_error();
}

/// A note naming the `deref` target that was searched as well, for a
/// member lookup that failed on a handle type. `nullopt` when `type`
/// does not implement `deref`.
auto checker::deref_search_note(type_id type) -> std::optional<std::string> {
  const auto stripped = strip_refs(settle(type));
  if (mentions_type_var(stripped)) {
    return std::nullopt;
  }
  const auto *method = deref_method_of(stripped);
  if (method == nullptr) {
    return std::nullopt;
  }
  auto bindings = param_subst{};
  match_params(method->impl_target_pattern, stripped, bindings);
  const auto target = strip_refs(
      substitute_solved(signature_return_type(*method->decl, method->owner,
                                              method->block_type_params),
                        bindings));
  return std::format("`{}` implements `deref`, so its target `{}` was "
                     "searched as well",
                     session_.types_.display(stripped),
                     session_.types_.display(target));
}

/// The record of the place `target` (`place_origin`): the binding it is
/// rooted at and the handle it is reached through. A name is its own root.
auto checker::place_of(const ast::expr &target) const -> place_origin {
  if (const auto *ident = ast::as<const ast::ident_expr>(&target)) {
    return place_origin{
        .root = ident->name, .handle = nullptr, .shared_handle = {}};
  }
  if (const auto found = session_.places_.find(&target);
      found != session_.places_.end()) {
    return found->second.origin;
  }
  return {};
}

/// Records what the place expression `place` is reached from, from its
/// base's record, once the base and its `deref` steps are known. Called as
/// each expression is typed (`record_expr_type`).
auto checker::record_place_origin(const ast::expr &place) -> void {
  auto origin = place_origin{};
  // A member of, or `*` on, `base`: the handle is `base` when it has
  // `deref` steps, else whatever `base` was reached through.
  const auto through = [&](const ast::expr &base) -> place_origin {
    const auto inner = place_of(base);
    origin.handle = deref_step_count(&base) != 0 ? &base : inner.handle;
    if (deref_steps_of(&base) != nullptr) {
      const auto found = session_.node_types_.find(&base);
      origin.shared_handle =
          found != session_.node_types_.end() ? found->second : k_unknown_type;
    } else {
      origin.shared_handle = inner.shared_handle;
    }
    return inner;
  };
  switch (place.kind) {
  case ast::node_kind::field_expr: {
    const auto &field = ast::cast<const ast::field_expr>(place);
    if (field.object == nullptr) {
      return;
    }
    origin.root = through(*field.object).root;
    break;
  }
  case ast::node_kind::index_expr: {
    const auto &index = ast::cast<const ast::index_expr>(place);
    if (index.object == nullptr) {
      return;
    }
    origin = place_of(*index.object);
    break;
  }
  case ast::node_kind::group_expr: {
    const auto &group = ast::cast<const ast::group_expr>(place);
    if (group.inner == nullptr) {
      return;
    }
    origin = place_of(*group.inner);
    break;
  }
  case ast::node_kind::unary_expr: {
    // A write through `*r` needs no mutable binding: no root.
    const auto &unary = ast::cast<const ast::unary_expr>(place);
    if (unary.op != ast::unary_op::deref || unary.operand == nullptr) {
      return;
    }
    (void)through(*unary.operand);
    break;
  }
  case ast::node_kind::module_path_expr: {
    // A segment's own handle is written through `deref_mut` by
    // `record_path_write_through_deref_mut`; only the shared one is kept.
    const auto &path = ast::cast<const ast::module_path_expr>(place);
    const auto found = session_.places_.find(&path);
    const auto types = session_.value_path_types_.find(&path);
    if (found == session_.places_.end() ||
        types == session_.value_path_types_.end()) {
      return;
    }
    // Rooted at the binding the path starts from, as a member chain is.
    origin.root = path.segments.front();
    const auto &segments = found->second.segments;
    for (size_t i = 1; i < segments.size(); ++i) {
      if (!segments[i].deref.empty() && i - 1 < types->second.size()) {
        origin.shared_handle = types->second[i - 1];
        break;
      }
    }
    break;
  }
  default:
    return;
  }
  if (!origin.root.empty() || origin.handle != nullptr ||
      origin.shared_handle.has_value()) {
    session_.places_[&place].origin = origin;
  } else if (const auto found = session_.places_.find(&place);
             found != session_.places_.end()) {
    found->second.origin = {};
  }
}

/// Whether the place `target` is reached through an implicit `deref()`
/// (`config.port`, `h.inner.x`), which only lends a shared reference.
/// Returns the receiver's handle type when it is (`place_origin`).
auto checker::place_through_deref(const ast::expr &target)
    -> std::optional<type_id> {
  const auto handle = place_of(target).shared_handle;
  if (!handle.has_value()) {
    return std::nullopt;
  }
  return strip_refs(settle(*handle));
}

/// A place written through a handle (`*g += 1`) whose type implements
/// `deref_mut` reaches the value through `deref_mut(&mut g)`. Records that
/// step and returns true; returns false when the handle has no `deref_mut`
/// (a `shared[T]`), which leaves the write to be reported. The handle is
/// borrowed mutably, so a `let`-bound handle is reported here.
auto checker::record_write_through_deref_mut(const ast::expr &target,
                                             std::string_view what)
    -> bool {
  if (target.kind == ast::node_kind::module_path_expr) {
    return record_path_write_through_deref_mut(
        ast::cast<const ast::module_path_expr>(target), what);
  }
  const auto *node = place_of(target).handle;
  if (node == nullptr) {
    return false;
  }
  return record_handle_deref_mut(*node, target.span, what);
}

/// `record_write_through_deref_mut` for the handle `node` itself: its one
/// `deref` step is replaced by a `deref_mut` step. Also used for a
/// `mut self` method called on the handle's target (`guard.push(1)`).
auto checker::record_handle_deref_mut(const ast::expr &handle_node,
                                      source_span span, std::string_view what)
    -> bool {
  const auto *node = &handle_node;
  if (deref_step_count(node) != 1) {
    return false;
  }
  const auto typed = session_.node_types_.find(node);
  if (typed == session_.node_types_.end()) {
    return false;
  }
  const auto typed_handle = settle(typed->second);
  const auto handle = strip_refs(typed_handle);
  const auto *method = deref_mut_method_of(handle);
  if (method == nullptr) {
    return false;
  }
  const auto derefs = reference_depth(session_.types_, typed_handle);
  if (function_.current_template_ != nullptr) {
    // Each instance resolves the step against its own handle type.
    defer_to_instances(
        *node,
        [this, node, typed_handle, span](instance_subst &subst) -> void {
          const auto *clone = clone_of(subst, node);
          const auto substituted = substitute_type(typed_handle, subst);
          const auto concrete = strip_refs(substituted);
          if (auto step = resolve_handle_step(*clone, concrete, span,
                                              deref_mut_method_of(concrete))) {
            step->receiver_derefs =
                reference_depth(session_.types_, substituted);
            session_.places_[clone].base.deref_mut = {std::move(*step)};
          }
        });
    if (auto step = resolve_handle_step(*node, handle, span, method);
        step.has_value() && step->callee.decl != nullptr &&
        deref_steps_of(node) != nullptr) {
      step->receiver_derefs = derefs;
      session_.places_[node].base.deref_mut = {std::move(*step)};
    }
  } else {
    auto step = resolve_handle_step(*node, handle, span, method);
    if (!step.has_value()) {
      return false;
    }
    step->receiver_derefs = derefs;
    session_.places_[node].base.deref_mut = {std::move(*step)};
  }
  // A name that holds a reference to the handle does not change with it.
  if (const auto *ident = ast::as<const ast::ident_expr>(node);
      ident != nullptr && derefs == 0) {
    if (const auto *binding = lookup_value(ident->name);
        binding != nullptr &&
        (binding->origin == binding_origin::let_binding ||
         binding->origin == binding_origin::pattern_binding ||
         binding->origin == binding_origin::pattern_alias ||
         binding->origin == binding_origin::ref_pattern)) {
      error_with_help(
          span,
          std::format("cannot {} a value reached through `{}`", what,
                      ident->name),
          std::format("`deref_mut` borrows `{}` mutably, but it is {}",
                      ident->name,
                      binding_origin_description(binding->origin)),
          binding->origin == binding_origin::pattern_binding
              ? std::format("Bind it as `mut {}` in the pattern.", ident->name)
              : std::format("Declare it with `var {}`.", ident->name));
    }
  }
  return true;
}

/// `record_write_through_deref_mut` for a dotted path (`g.x = v`): the
/// first segment reached through `deref` is reached through `deref_mut`
/// instead. A path through more than one handle is left to be reported.
auto checker::record_path_write_through_deref_mut(
    const ast::module_path_expr &path, std::string_view what) -> bool {
  const auto counts = path_deref_step_counts(path);
  const auto types = session_.value_path_types_.find(&path);
  if (counts.empty() || types == session_.value_path_types_.end()) {
    return false;
  }
  auto segment = std::size_t{0};
  for (std::size_t i = 1; i < counts.size(); ++i) {
    if (counts[i] == 0) {
      continue;
    }
    if (segment != 0 || counts[i] != 1) {
      return false;
    }
    segment = i;
  }
  if (segment == 0 || segment - 1 >= types->second.size()) {
    return false;
  }
  const auto typed_handle = settle(types->second[segment - 1]);
  const auto handle = strip_refs(typed_handle);
  const auto *method = deref_mut_method_of(handle);
  if (method == nullptr) {
    return false;
  }
  const auto derefs = reference_depth(session_.types_, typed_handle);
  if (function_.current_template_ != nullptr) {
    // Each instance resolves the step against its own handle type.
    defer_to_instances(path, [this, path = &path, typed_handle, segment,
                              size = counts.size()](
                                 instance_subst &subst) -> void {
      const auto *clone = clone_of(subst, path);
      const auto substituted = substitute_type(typed_handle, subst);
      const auto concrete = strip_refs(substituted);
      if (auto step = resolve_handle_step(*clone, concrete, clone->span,
                                          deref_mut_method_of(concrete))) {
        step->receiver_derefs = reference_depth(session_.types_, substituted);
        set_segment_deref_mut(*clone, size, segment, std::move(*step));
      }
    });
    // A path whose `deref` steps the template recorded gets its
    // `deref_mut` step too, as `record_handle_deref_mut` does.
    if (auto step = resolve_handle_step(path, handle, path.span, method);
        step.has_value() && step->callee.decl != nullptr &&
        path_deref_steps_recorded(path)) {
      step->receiver_derefs = derefs;
      set_segment_deref_mut(path, counts.size(), segment, std::move(*step));
    }
  } else {
    auto step = resolve_handle_step(path, handle, path.span, method);
    if (!step.has_value()) {
      return false;
    }
    step->receiver_derefs = derefs;
    set_segment_deref_mut(path, counts.size(), segment, std::move(*step));
  }
  if (segment == 1 && derefs == 0) {
    const auto &root = path.segments.front();
    if (const auto *binding = lookup_value(root);
        binding != nullptr &&
        (binding->origin == binding_origin::let_binding ||
         binding->origin == binding_origin::pattern_binding ||
         binding->origin == binding_origin::pattern_alias ||
         binding->origin == binding_origin::ref_pattern)) {
      error_with_help(
          path.span,
          std::format("cannot {} a value reached through `{}`", what, root),
          std::format("`deref_mut` borrows `{}` mutably, but it is {}", root,
                      binding_origin_description(binding->origin)),
          binding->origin == binding_origin::pattern_binding
              ? std::format("Bind it as `mut {}` in the pattern.", root)
              : std::format("Declare it with `var {}`.", root));
    }
  }
  return true;
}

/// Reports a write through `deref` (`config.port = 1`, `&mut config.port`)
/// — `deref` lends only a shared reference, and the handle has no
/// `deref_mut`.
auto checker::report_write_through_deref(source_span span, type_id handle,
                                         std::string_view what) -> void {
  const auto shown = session_.types_.display(handle);
  auto diag =
      diagnostic(diagnostic_level::error,
                 std::format("cannot {} a value reached through `{}`'s `deref`",
                             what, shown),
                 file_.file_id_);
  diag.with_label(span, "reached through `deref`, which is read-only");
  diag.with_note(std::format(
      "this place is part of the value `{}` lends through `deref()`, which "
      "returns a shared reference",
      shown));
  diag.with_help(
      std::format(
          "`{}` does not implement `deref_mut`. What a handle like "
          "`shared[T]` refers to may be seen by every other handle, so it "
          "is read-only through any of them. To change a shared value, "
          "share a `mutex[T]` and change it through the guard `lock()` "
          "returns, or build a new value and replace the handle.",
          shown));
  emit_diag(diag);
  mark_error();
}

/// Whether `method`, found on the `deref` target of a receiver of type
/// `handle`, may be called through the shared reference `deref()` lends.
/// `trait` is the trait that declares it, if one does. A `mut self` method
/// would write through the reference, and one that takes `self` by value
/// would move `target` out of it; both are reported here.
auto checker::method_callable_through_deref(const ast::call_expr &call,
                                            const ast::field_expr &field,
                                            const ast::expr &receiver,
                                            const ast::func_decl &method,
                                            const ast::trait_decl *trait,
                                            type_id target,
                                            type_id handle) -> bool {
  if (is_standard_drop(trait)) {
    return true; // `check_call` refuses it, on any receiver.
  }
  const auto mode = declared_receiver(method);
  const auto mutates = mode == receiver_mode::exclusive;
  const auto consumes =
      mode == receiver_mode::consuming && !value_is_copy(target);
  if (!mutates && !consumes) {
    return true;
  }
  // A handle with `deref_mut` lends the receiver mutably.
  if (mutates &&
      record_handle_deref_mut(
          receiver, call.span,
          std::format("call `{}` on", field.field_name))) {
    return true;
  }
  const auto shown = session_.types_.display(handle);
  auto diag = diagnostic(diagnostic_level::error,
                         std::format("cannot call `{}` through `{}`'s `deref`",
                                     field.field_name, shown),
                         file_.file_id_);
  diag.with_label(
      call.span,
      mutates ? std::format("`{}` takes `mut self`", field.field_name)
              : std::format("`{}` consumes its receiver", field.field_name));
  diag.with_note(std::format(
      "`{}` has no method `{}` of its own, so it was looked up on the "
      "target of `deref()`, which returns a shared reference",
      shown, field.field_name));
  diag.with_help(
      mutates ? std::string(
                    "There is no `deref_mut`: what a handle like `shared[T]` "
                    "refers to may be seen by every other handle, so it is "
                    "read-only through any of them. To change a shared value, "
                    "share a `mutex[T]` and change it while holding the lock.")
              : std::string("A value reached through `deref` is only "
                            "borrowed, so it cannot be moved out. Call a "
                            "method that borrows its receiver, or loop over "
                            "a borrow of the value."));
  emit_diag(diag);
  mark_error();
  return false;
}

/// The type of one element of `T.fields()`: a compile-time descriptor of
/// one struct field, built by `comptime::make_field_descriptor`.
auto checker::field_info_type() -> type_id {
  return session_.types_.builtin("field_info");
}

/// The type of `info.name` on a `field_info`. `type_of` is a type
/// fragment, which has no checked type of its own.
auto checker::field_info_member_type(std::string_view name, source_span span)
    -> type_id {
  if (name == "name" || name == "type_name") {
    return session_.types_.builtin("str");
  }
  if (name == "is_data_member") {
    return session_.types_.builtin("bool");
  }
  if (name == "type_of") {
    return k_unknown_type;
  }
  error_with_help(
      span, std::format("no field `{}` on a `field_info`", name),
      "unknown field",
      "A `field_info` from `T.fields()` has the fields `name`, `type_name`, "
      "`type_of`, and `is_data_member`.");
  return k_error_type;
}

/// The type a `static for` binds its loop variable to: `field_info` over
/// `T.fields()` (a type or a type parameter), else the iterable's element
/// type.
auto checker::static_for_element_type(const ast::expr &iterable) -> type_id {
  const auto type = infer_expr(iterable, k_unknown_type);
  if (const auto element = list_element_type(type); element != k_unknown_type) {
    return element;
  }
  // Without the standard library, `T.fields()` has no `list[field_info]`
  // type, and its loop variable is the builtin descriptor.
  if (iterable.kind == ast::node_kind::call_expr) {
    const auto &call = ast::cast<const ast::call_expr>(iterable);
    const auto *callee = ast::as<const ast::field_expr>(call.callee.get());
    if (callee != nullptr && callee->field_name == "fields" &&
        callee->object != nullptr &&
        callee->object->kind == ast::node_kind::ident_expr) {
      const auto &name = ast::cast<const ast::ident_expr>(*callee->object).name;
      if (lookup_type_param(name).has_value() || find_type_decl_by_name(name)) {
        return field_info_type();
      }
    }
  }
  if (const auto element = list_element_type(type); element != k_unknown_type) {
    return element;
  }
  return element_type_of(type, iterable.span);
}

/// What has to be known before the member `name` of `object` can be found,
/// when something is: the kind of type `object` is, or, for a handle that may
/// reach `name` through `deref`, the whole of it.
auto checker::open_member_owner(type_id object, std::string_view name)
    -> std::optional<std::pair<type_id, known_enough>> {
  const auto shaped = demand_shape(object);
  if (has_open_shape(shaped)) {
    return std::pair{shaped, known_enough::shape};
  }
  const auto owner = strip_refs(shaped);
  if (mentions_type_var(owner) && !type_has_member(owner, name) &&
      deref_method_of(owner) != nullptr) {
    return std::pair{shaped, known_enough::whole};
  }
  return std::nullopt;
}

/// Shared field-access typing for `expr.name`, whether it arrived as a
/// `field_expr` or as a value-rooted dotted path. `site` names the
/// receiver, so a field found only through `deref` can record the steps
/// that reach it; without one, `deref` is not consulted.
auto checker::field_access_type(type_id object, std::string_view name,
                                source_span span, const deref_site &site)
    -> type_id {
  // A field is chosen by what kind of value this is, so a head still open
  // (the result of a call waiting on its receiver) is owed its answer now.
  const auto shaped = demand_shape(object);
  const auto stripped = strip_refs(shaped);
  // The field is read through the receiver's references, or through the
  // `deref` steps found below, which record their own.
  if (site.active()) {
    record_place_through(site, shaped);
  }
  // Looked up from the receiver as it is, references and all: the first
  // `deref` step reads through them.
  if (const auto target = lookup_through_deref(site, shaped, name, span)) {
    return field_access_type(*target, name, span);
  }
  const auto &entry = session_.types_.entry(stripped);
  if (stripped == field_info_type()) {
    return field_info_member_type(name, span);
  }

  switch (entry.kind) {
  case type_kind::struct_kind: {
    if (const auto field_type = struct_field_type(entry, name)) {
      if (!check_field_visible(entry, name, span)) {
        return k_error_type;
      }
      return *field_type;
    }
    if (const auto *method = find_method(entry, name, stripped)) {
      return fn_type_of(*method->decl, method->owner);
    }
    auto diag = diagnostic(
        diagnostic_level::error,
        std::format("no field `{}` on struct `{}`", name, entry.name),
        file_.file_id_);
    diag.with_label(span, "unknown field");
    if (const auto fields = struct_field_names(entry); !fields.empty()) {
      diag.with_note(std::format("`{}` has the fields {}", entry.name, fields));
    }
    if (const auto searched = deref_search_note(stripped)) {
      diag.with_note(*searched);
    }
    emit_diag(diag);
    mark_error();
    return k_error_type;
  }
  case type_kind::sum_kind: {
    if (const auto *method = find_method(entry, name, stripped)) {
      return fn_type_of(*method->decl, method->owner);
    }
    if (derived_method_result(stripped, name)) {
      return k_unknown_type;
    }
    error_with_help(
        span, std::format("no field `{}` on sum type `{}`", name, entry.name),
        "sum types have no fields",
        "Inspect a sum-type value with `match` to reach the data inside "
        "its variants.");
    return k_error_type;
  }
  case type_kind::existential_kind: {
    // Plain (non-call) field/method-value access — `infer_method_call`'s
    // own `existential_kind` case handles the call-syntax form
    // (`x.method(...)`) with the same restriction; this covers
    // `x.method` used as a value and any attempt to reach a field. Both
    // are rejected outright rather than falling through to a silent
    // `k_unknown_type` (the `default` case's builtin-method fallback)
    // that would otherwise cascade into a confusing, undiagnosed lowering
    // failure later — the whole point of existential opacity is that
    // only the bound traits' methods (and only by calling them) are
    // reachable.
    error_with_help(
        span,
        std::format("no field `{}` on the existential type `{}`", name,
                    entry.name),
        "existential types have no accessible fields",
        std::format("`{}` only exposes {} — call one of its methods "
                    "instead.",
                    entry.name, existential_bound_names(entry)));
    return k_error_type;
  }
  case type_kind::tuple_kind: {
    // `t.0` — a tuple's elements are selected by position, and the parser
    // hands the position through as the field name's text (see its
    // `int_lit` case in `parse_postfix_suffix`).
    const auto shown = session_.types_.display(stripped);
    const auto index = tuple_index_of(name);
    if (!index.has_value()) {
      error_with_help(
          span, std::format("no field `{}` on tuple `{}`", name, shown),
          "a tuple's elements have positions, not names",
          std::format("Select an element by position instead, like `.0` "
                      "through `.{}`.",
                      entry.args.empty() ? 0 : entry.args.size() - 1));
      return k_error_type;
    }
    if (*index >= entry.args.size()) {
      error_with_help(
          span,
          std::format("tuple `{}` has no element at position {}", shown,
                      *index),
          std::format("this tuple has {} element(s)", entry.args.size()),
          entry.args.empty()
              ? std::string("This tuple has no elements to select.")
              : std::format("Its positions run from `.0` to `.{}`.",
                            entry.args.size() - 1));
      return k_error_type;
    }
    return entry.args[*index];
  }
  case type_kind::fn_kind: {
    // `helper.x` where `helper` is a function. Used to fall through to
    // the builtin arm, which knows no methods on `fn` types and returned
    // `unknown` without a word, so the mistake type-checked.
    if (const auto found = resolve_method(entry, stripped, name);
        found.found()) {
      return fn_type_of(*found.method->decl, found.method->owner);
    }
    error_with_help(
        span,
        std::format("no field `{}` on a function of type `{}`", name,
                    session_.types_.display(stripped)),
        "a function has no fields",
        std::format("To read `{}` from what the function returns, call it "
                    "first: `f().{}`.",
                    name, name));
    return k_error_type;
  }
  case type_kind::ptr_kind:
    // `.` does not read through a raw pointer, so that every raw read and
    // write is spelled `*p` or `p[i]`.
    error_with_help(
        span,
        std::format("no field `{}` on the raw pointer `{}`", name,
                    session_.types_.display(stripped)),
        "a raw pointer has no fields or methods",
        std::format("To reach `{0}` of the value it points at, dereference it "
                    "first: `(*p).{0}`.",
                    name));
    return k_error_type;
  case type_kind::type_param_kind:
    // A body may use only what the bounds promise, and a bound promises
    // methods, not fields.
    if (is_rigid_param(stripped)) {
      const auto shown = session_.types_.display(stripped);
      auto diag = diagnostic(diagnostic_level::error,
                             std::format("no field `{}` on `{}`", name, shown),
                             file_.file_id_);
      diag.with_label(span, "a type parameter has no fields");
      diag.with_note(facts_note(shown, facts_of(stripped)));
      diag.with_help(
          "Read the field through a method that a bound promises, or take a "
          "value of the type that has the field.");
      emit_diag(diag);
      mark_error();
      return k_error_type;
    }
    return k_unknown_type;
  default: {
    const auto builtin_result = builtin_method_result(entry, name);
    if (!has_builtin_inherent_method(entry, name)) {
      if (const auto found = resolve_method(entry, stripped, name);
          found.origin == method_origin::builtin_extend) {
        return fn_type_of(*found.method->decl, found.method->owner);
      }
      if (const auto reported =
              report_unknown_builtin_field(name, span, entry, object)) {
        return *reported;
      }
    }
    return builtin_result;
  }
  }
}

/// Reports plain (non-call) field access `object.name` naming nothing on a
/// *builtin* receiver, once every lookup — builtin inherent method,
/// `extend` — has failed.
///
/// This case used to fall through silently, returning `k_unknown_type`
/// with no diagnostic at all: `s.nonsense` on a `slice[T]`/`option[T]`/
/// `cell[T]` type-checked, and `k_unknown_type` unified with whatever the
/// caller expected, so the mistake only surfaced later at lowering as
/// "no concrete checked type is available for this node ... this is a gap
/// in the compiler, not a mistake in your code" — a confidently wrong
/// diagnostic for a misspelled field. `field_access_type`'s `struct_kind`
/// and `sum_kind` arms have always reported "no field `x` on ..." here;
/// the builtin-generic default arm did not.
///
/// Returns `nullopt` rather than reporting when the receiver's method set
/// is not actually known (see `report_unknown_builtin_method`'s doc
/// comment for why that matters).
auto checker::report_unknown_builtin_field(std::string_view name,
                                           source_span span,
                                           const type_entry &entry,
                                           type_id object)
    -> std::optional<type_id> {
  if (entry.kind != type_kind::builtin_kind &&
      entry.kind != type_kind::builtin_generic_kind) {
    return std::nullopt;
  }

  build_method_table();
  auto candidates = builtin_method_names(entry);
  for (auto &declared : method_lookup().declared_names(entry)) {
    candidates.push_back(std::move(declared));
  }
  std::ranges::sort(candidates);
  candidates.erase(std::ranges::unique(candidates).begin(), candidates.end());

  const auto display = session_.types_.display(settle(object));
  auto diag = diagnostic(
      diagnostic_level::error,
      std::format("no field `{}` on type `{}`", name, display), file_.file_id_);
  diag.with_label(span, "unknown field");
  if (const auto suggestion = best_suggestion(name, candidates)) {
    diag.with_help(std::format("did you mean `{}`?", *suggestion));
  } else if (!candidates.empty()) {
    auto listed = std::string{};
    for (const auto &candidate : candidates) {
      if (!listed.empty()) {
        listed += ", ";
      }
      listed += std::format("`{}`", candidate);
    }
    diag.with_note(
        std::format("`{}` provides the methods {}", display, listed));
    diag.with_help(std::format(
        "`{}` has no field named `{}` — did you mean to call one of its "
        "methods instead?",
        display, name));
  } else {
    diag.with_help(std::format("`{}` has no fields or methods.", display));
  }
  emit_diag(diag);
  mark_error();
  return k_error_type;
}

/// Types a plain (non-call) field access `object.name`.
auto checker::infer_field(const ast::field_expr &field) -> type_id {
  if (field.object == nullptr) {
    return k_unknown_type;
  }
  if (const auto type_constant = infer_type_name_member(field)) {
    return *type_constant;
  }
  if (const auto static_type = infer_module_static_field(field)) {
    return *static_type;
  }
  const auto object = infer_expr(*field.object, k_unknown_type);
  const auto site = deref_site{.receiver = field.object.get()};
  if (const auto open = open_member_owner(object, field.field_name)) {
    return infer_when_known(field, std::format("`{}`", field.field_name),
                            open->first, open->second, {field.object.get()});
  }
  return field_access_type(object, field.field_name, field.span, site);
}

/// `t.m.xs` when the parser split it as a field access on the module path
/// `t.m`. It does that whenever the last segment is followed by `[`, so a
/// module-qualified `static` used with an index (`t.m.xs[1]`) arrives
/// here rather than in `infer_module_path`. The field node is recorded as
/// the static reference, exactly as the whole path would have been, so
/// lowering and the ownership check read it as the static itself.
auto checker::infer_module_static_field(const ast::field_expr &field)
    -> std::optional<type_id> {
  auto segments = std::vector<std::string>{};
  if (const auto *ident = ast::as<const ast::ident_expr>(field.object.get())) {
    segments = {ident->name};
  } else if (const auto *path =
                 ast::as<const ast::module_path_expr>(field.object.get())) {
    segments = path->segments;
  }
  if (segments.empty() || dotted_root_is_value(segments.front())) {
    return std::nullopt;
  }
  segments.push_back(field.field_name);
  const auto found = find_by_path(&module_members::statics, segments);
  if (!found.has_value()) {
    return std::nullopt;
  }
  if (const auto *path =
          ast::as<const ast::module_path_expr>(field.object.get());
      path != nullptr && !validate_module_path(*path)) {
    return k_error_type;
  }
  const auto type = static_binding_type(*found->ref.decl, found->owner);
  record_static_read(field, *found->ref.decl, {}, type, found->owner);
  return type;
}

/// The one rule for what `a.b.c` means — the "Dotted Names" section of
/// `spec/specification/01-core/12-modules-and-imports.md`: field access
/// when `a` is a binding in an enclosing lexical scope (including one a
/// capture list puts out of reach: that is still the local, and deserves
/// the capture diagnostic, not a module lookup) or `self` in a method;
/// a module reference when `a` is the module's own root or `std`; field
/// access on a module-level value when `a` names a `def`/`static` of this
/// module or an imported one; a module reference otherwise. A local always
/// wins, so no library body can be broken by whatever module names a user
/// program declares, and a module-level value can never meet a visible
/// module of the same name (`validate_module_name_conflicts`), so the
/// order of the last two readings only matters for the root and `std`.
///
/// `root_is_local` is whether `a` is a lexical binding where the path is
/// read. The checker passes its own scopes (`dotted_root_is_value`); the
/// compile-time evaluator, which runs `static def` bodies with a frame
/// stack of its own, passes its frames — the rest of the rule is this
/// function either way.
auto checker::classify_dotted_root(std::string_view root, bool root_is_local)
    -> dotted_root {
  if (root_is_local) {
    return dotted_root::local_value;
  }
  if (root_visible_without_import(visibility_module(), root)) {
    return dotted_root::module;
  }
  if (find_module_scope_value(root).has_value()) {
    return dotted_root::module_value;
  }
  return dotted_root::module;
}

/// `classify_dotted_root` against the checker's own scopes. Every site
/// that has to tell the two readings apart asks this, and
/// `infer_value_rooted_path` records the answer for lowering, so no later
/// pass decides again.
auto checker::dotted_root_is_value(std::string_view root) -> bool {
  const auto is_local =
      find_value_in_scopes(root).binding != nullptr ||
      (root == "self" && function_.self_type_ != k_unknown_type);
  return classify_dotted_root(root, is_local) != dotted_root::module;
}

auto checker::infer_module_path(const ast::module_path_expr &path,
                                type_id expected) -> type_id {
  if (path.segments.empty()) {
    return k_unknown_type;
  }
  const auto &root = path.segments.front();
  if (dotted_root_is_value(root)) {
    return infer_value_rooted_path(path);
  }
  if (path.segments.size() == 2 && is_builtin_scalar_name(root)) {
    const auto type = session_.types_.builtin(root);
    const auto &member = path.segments.back();
    if ((member == "max" || member == "min") &&
        session_.types_.is_numeric(type)) {
      return type;
    }
    return k_unknown_type;
  }
  if (!validate_module_path(path)) {
    return k_error_type;
  }

  // A module-qualified `static` binding (`main.inner.limit`, or
  // `r.limit` after `use p.r`). Resolving it here is what gives the
  // reference a concrete type *and* a literal for lowering to embed —
  // without both, the path typed as unknown and the program died in
  // codegen with "only a two-segment `value.field` path is lowered".
  if (const auto found =
          find_by_path(&module_members::statics, path.segments)) {
    check_path_visible(path.segments, path.span);
    const auto type = static_binding_type(*found->ref.decl, found->owner);
    record_static_read(path, *found->ref.decl, {}, type, found->owner);
    return type;
  }
  // A module-qualified function named as a plain value rather than called
  // (`app.geometry.tests.test_area` passed to `case(...)`). The bare-name
  // spelling records this in `resolve_ident`; recording it here is what
  // lets `hir::lower_module_path` build the same owner-carrying reference
  // instead of failing as an unsupported long path.
  if (const auto found =
          find_by_path(&module_members::functions, path.segments)) {
    return infer_function_value(path, *found->ref.decl, found->owner, expected);
  }
  const auto projected = infer_module_static_projection(path);
  if (projected == k_unknown_type) {
    auto module_path = path.segments;
    const auto member = module_path.back();
    module_path.pop_back();
    if (!module_path.empty() &&
        report_missing_member(module_path, member, path.span)) {
      return k_error_type;
    }
    if (!is_type_like_name(root) && !lookup_type_param(root).has_value() &&
        find_import(root) == nullptr && !session_owns_path_root({root}) &&
        readings_of_path(path.segments).empty()) {
      emit_undefined_name(path.span, root);
      return k_error_type;
    }
  }
  return projected;
}

auto checker::find_module_static_prefix(
    const std::vector<std::string> &segments) const
    -> std::optional<module_static_prefix> {
  for (auto end = segments.size(); end >= 2; --end) {
    const auto prefix = std::vector<std::string>(
        segments.begin(), segments.begin() + static_cast<std::ptrdiff_t>(end));
    if (const auto found = find_by_path(&module_members::statics, prefix)) {
      return module_static_prefix{
          .decl = found->ref.decl, .owner = found->owner, .first_field = end};
    }
  }
  return std::nullopt;
}

/// `geo.origin.y`: a module path to a `static`, then field access on it
/// (spec "Dotted Names", rule 3).
auto checker::infer_module_static_projection(const ast::module_path_expr &path)
    -> type_id {
  const auto found = find_module_static_prefix(path.segments);
  if (!found.has_value() || found->first_field == path.segments.size()) {
    return k_unknown_type;
  }
  check_name_visible(found->owner, found->decl->name, path.span);
  auto type = static_binding_type(*found->decl, found->owner);
  for (auto i = found->first_field; i < path.segments.size(); ++i) {
    type = field_access_type(type, path.segments[i], path.span);
  }
  record_static_read(
      path, *found->decl,
      std::span(path.segments).subspan(found->first_field), type,
      found->owner);
  return type;
}

/// The module and file declaring `fn`, when it is a module-level
/// function or a method of an `impl`/`extend` block; `nullopt` for
/// anything else (a synthesized declaration), which then runs in its
/// caller's context.
auto checker::default_trait_params(const method_self &self) -> type_scope {
  auto params = type_scope{};
  if (!self.is_default || self.trait == nullptr) {
    return params;
  }
  // An impl of a trait over constructors names its constructor after `for`,
  // and gives the trait no arguments.
  if (!self.trait->type_params.empty() &&
      self.trait->type_params.front().higher_kinded_arity > 0) {
    params.emplace(self.trait->type_params.front().name, self.type);
    return params;
  }
  if (self.trait_args.size() != self.trait->type_params.size()) {
    return params;
  }
  for (size_t i = 0; i < self.trait_args.size(); ++i) {
    const auto &param = self.trait->type_params[i];
    if (!param.name.empty() && !param.is_value_param) {
      params.emplace(param.name, self.trait_args[i]);
    }
  }
  return params;
}

auto checker::read_self_of(const ast::func_decl &decl) -> void {
  const auto found = method_selves_.find(&decl);
  if (found == method_selves_.end()) {
    return;
  }
  const auto self = found->second; // copy: projecting can add methods
  function_.self_type_ = self.type;
  function_.self_assoc_types_.clear();
  if (self.trait != nullptr) {
    function_.self_assoc_types_ =
        assoc_types_for(self.type, *self.trait, self.trait_args);
  }
}

auto checker::function_owner(const ast::func_decl &fn)
    -> std::optional<std::pair<const module_members *, file_id_type>> {
  // Rescanned when the index has grown: an instantiated functor adds a
  // module mid-session.
  if (cache_.function_owners_modules_ != index_.modules.size()) {
    cache_.function_owners_modules_ = index_.modules.size();
    for (const auto &[module_name, members] : index_.modules) {
      for (const auto &ref : members.all_functions()) {
        cache_.function_owners_.emplace(ref.decl,
                                        std::pair{&members, ref.file_id});
      }
      // Methods too: a compile-time method call (`s.trim()`) runs its body
      // where it was written, so `std.string`'s own `rt_str_*` resolve.
      const auto add_methods = [&](const auto &items, file_id_type file) {
        for (const auto &item : items) {
          if (const auto *method = ast::as<const ast::func_decl>(item.get())) {
            cache_.function_owners_.emplace(method, std::pair{&members, file});
          }
        }
      };
      for (const auto &ref : members.impls) {
        add_methods(ref.decl->items, ref.file_id);
      }
      for (const auto &ref : members.extends) {
        add_methods(ref.decl->items, ref.file_id);
      }
    }
  }
  const auto it = cache_.function_owners_.find(&fn);
  if (it == cache_.function_owners_.end()) {
    return std::nullopt;
  }
  return it->second;
}

/// `a.b.c` where `a` is a binding in scope, or a module-level `def`/
/// `static`: a chain of field accesses. Records each prefix's type in
/// `session_.value_path_types_` — lowering builds the projection chain from
/// exactly these, whatever the chain's length.
auto checker::infer_value_rooted_path(const ast::module_path_expr &path)
    -> type_id {
  const auto &root = path.segments.front();
  auto base = k_unknown_type;
  auto module_value = std::optional<module_value_ref>{};
  if (const auto *binding = lookup_value(root)) {
    if (reject_parameter_in_default(root, path.span)) {
      return k_error_type;
    }
    if (binding->generic_lambda != nullptr) {
      // No member of a closure could say which copy is meant.
      return generic_lambda_value(
          {.node = &path, .name = root, .span = path.span}, *binding,
          k_unknown_type);
    }
    base = binding->type;
  } else if (const auto *barrier = capture_barrier_blocking(root)) {
    emit_capture_not_listed(path.span, root, *barrier);
    return k_error_type;
  } else if (root == "self" && function_.self_type_ != k_unknown_type) {
    report_self_is_no_value(path.span);
    return k_error_type;
  } else {
    module_value = find_module_scope_value(root);
    if (!module_value.has_value()) {
      return k_unknown_type;
    }
    base = module_value->function != nullptr
               ? fn_type_of(*module_value->function, module_value->owner)
               : static_binding_type(*module_value->static_binding,
                                     module_value->owner);
  }
  auto segment_types = std::vector<type_id>{base};
  for (size_t i = 1; i < path.segments.size(); ++i) {
    if (const auto open = open_member_owner(base, path.segments[i])) {
      return infer_when_known(path, std::format("`{}`", path.segments[i]),
                              open->first, open->second, {});
    }
    base = field_access_type(base, path.segments[i], path.span,
                             deref_site{.path = &path, .segment = i});
    segment_types.push_back(base);
  }
  session_.value_path_types_.insert_or_assign(&path, std::move(segment_types));
  if (module_value.has_value() && module_value->static_binding != nullptr) {
    record_static_read(path, *module_value->static_binding,
                       std::span(path.segments).subspan(1), base,
                       module_value->owner);
  }
  return base;
}

/// The module whose "Visible Modules" set applies to the code being
/// checked: the declaring module for a functor's instance, whose own name
/// the module graph has never heard of.
auto checker::visibility_module() const -> const std::string & {
  return file_.module_ == nullptr || file_.module_->functor_owner.empty()
             ? file_.module_name_
             : file_.module_->functor_owner;
}

auto checker::scope_path() const -> const std::string & {
  if (file_.module_ == nullptr) {
    return file_.module_name_;
  }
  return file_.module_->functor_path.empty() ? file_.module_->module_name
                                             : file_.module_->functor_path;
}

auto checker::graph() const -> module_graph {
  return module_graph{.session = *session_.session_index_,
                      .semantic = *session_.semantic_index_,
                      .program = index_};
}

/// Validates a module-rooted dotted path against the module graph, once
/// per node. Returns false after reporting it.
auto checker::validate_module_path(const ast::module_path_expr &path) -> bool {
  if (session_.session_index_ == nullptr ||
      session_.semantic_index_ == nullptr ||
      !session_.validated_module_paths_.insert(&path).second) {
    return true;
  }
  const auto aliases = module_aliases(imports_in_scope());
  return validate_module_reference(path, scope_path(), file_.file_id_, graph(),
                                   &aliases, diag_, file_has_errors_);
}

/// Whether an identifier in callee/index position names a function or type
/// rather than a runtime value (so `name[T]` is generic instantiation).
auto checker::ident_names_callable_decl(const ast::ident_expr &ident) -> bool {
  if (lookup_value(ident.name) != nullptr) {
    return false;
  }
  if (file_.module_ != nullptr &&
      (file_.module_->functions.contains(ident.name) ||
       file_.module_->types.contains(ident.name) ||
       file_.module_->traits.contains(ident.name) ||
       file_.module_->concepts.contains(ident.name))) {
    return true;
  }
  return is_prelude_value_name(ident.name) ||
         is_builtin_scalar_name(ident.name) ||
         builtin_generic_arity(ident.name).has_value() ||
         find_import(ident.name) != nullptr;
}

/// Tries to prove `i < len(v)` for an indexing expression, and records the
/// answer. This is the payoff the whole feature is for: an index the
/// compiler can *prove* in bounds needs no runtime bounds check, so a
/// `safe_get(v: array[T, n], i: index[n])` compiles to a bare load.
///
/// A *refuted* index (`v[9]` into an `array[T, 4]`) is an error — the code
/// cannot run correctly. An index that is merely unproven is silent: the
/// bounds check stays, which is the status quo and perfectly safe. Only the
/// deliberate act of writing a dependent signature buys the elision, and
/// failing to buy it costs nothing.
auto checker::check_index_in_bounds(const ast::index_expr &index,
                                    type_id object, type_id key) -> void {
  if (index.key() == nullptr || index.object == nullptr ||
      !session_.types_.is_integer(key)) {
    return;
  }
  const auto &entry = session_.types_.entry(object);
  if (entry.kind != type_kind::array_kind || entry.args.empty()) {
    return;
  }
  const auto length = slot_poly(session_.types_, entry.args.front());
  const auto position = solver_poly(*index.key(), predicate_subst{});
  if (!length.has_value() || !position.has_value()) {
    return;
  }

  // `i < len(v)`, as `len(v) - i - 1 >= 0`.
  auto poly = poly_sub(poly_sub(*length, *position), poly_constant(1));
  const auto subst = predicate_subst{};
  const auto goal = goal_form{fact_set{constraint{
      .poly = std::move(poly),
      .rel = relation::ge,
      .label = std::format("{} < {}", describe(*index.key(), subst),
                           length->display()),
  }}};

  switch (solve(function_.facts_, goal)) {
  case proof_result::proved:
    session_.proven_in_bounds_.insert(&index);
    return;
  case proof_result::refuted: {
    auto diag =
        diagnostic(diagnostic_level::error,
                   std::format("index out of bounds: `{}` is never true",
                               goal_label(goal, "the index bound")),
                   file_.file_id_);
    diag.with_label(
        index.key()->span,
        std::format("indexing a `{}`", session_.types_.display(object)));
    if (const auto known = known_facts_note(goal)) {
      diag.children.emplace_back(diagnostic_level::note, *known,
                                 file_.file_id_);
    }
    diag.with_help(
        "This access is out of range on every execution that reaches it — "
        "it is not a check the compiler failed to prove, but one it "
        "disproved.");
    emit_diag(diag);
    mark_error();
    return;
  }
  case proof_result::unknown:
    // The bounds check stays. Nothing to say: not every index needs to be
    // proved, and nagging about the ones that aren't would make the feature
    // a tax on code that never asked for it.
    return;
  }
}

/// Whether `trait` declares a method item named `name` — used to check
/// whether a method call on an existential-typed receiver is within its
/// bound (`infer_method_call`'s `existential_kind` case). Supertrait
/// requirements aren't walked; a method only reachable through a
/// supertrait isn't yet considered part of the bound.
auto checker::trait_declares_method(const ast::trait_decl &trait,
                                    std::string_view name) -> bool {
  for (const auto &item : trait.items) {
    if (item != nullptr && item->kind == ast::node_kind::func_decl &&
        ast::cast<const ast::func_decl>(*item).name == name) {
      return true;
    }
  }
  return false;
}

} // namespace cinder::semantic::detail
