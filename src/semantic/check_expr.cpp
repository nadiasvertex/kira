#include "checker.h"
#include "src/parser/ast_traversal.h"

namespace cinder::semantic::detail {

// ==========================================================================
//  Field access and indexing
// ==========================================================================

/// `int32.max` / `int32.min` — constants on a numeric type name.
auto checker::infer_type_name_member(const ast::field_expr &field)
    -> std::optional<type_id> {
  if (field.object == nullptr ||
      field.object->kind != ast::node_kind::ident_expr) {
    return std::nullopt;
  }
  const auto &ident = ast::cast<const ast::ident_expr>(*field.object);
  if (lookup_value(ident.name) != nullptr ||
      !is_builtin_scalar_name(ident.name)) {
    return std::nullopt;
  }
  const auto type = session_.types_.builtin(ident.name);
  if ((field.field_name == "max" || field.field_name == "min") &&
      session_.types_.is_numeric(type)) {
    return type;
  }
  return k_unknown_type; // other type-level members (reflection, try_from)
}

/// Builds the comma-separated field-name list used in the "has the
/// fields ..." note on an unknown-field error.
auto checker::struct_field_names(const type_entry &instance) -> std::string {
  auto out = std::string{};
  if (const auto *fields = struct_fields_of(instance)) {
    for (const auto &field : *fields) {
      if (!out.empty()) {
        out += ", ";
      }
      out += std::format("`{}`", field.name);
    }
  }
  return out;
}

// ==========================================================================
//  Struct literals
// ==========================================================================

/// The type a multi-segment path names, with the module that owns it.
/// Shared by qualified type annotations (`q.holder` in a signature) and
/// qualified struct-literal heads (`q.holder { value: 7 }`) so the two
/// spellings cannot drift apart — they used to, because the literal form
/// did not parse at all.
///
/// Multi-segment paths are validated by the qualified-path pass; this
/// only recovers the declaration when the path stays in this session.
auto checker::find_type_decl_by_path(const std::vector<std::string> &path)
    -> std::optional<std::pair<const ast::type_decl *, std::string>> {
  const auto found = find_by_path(&module_members::types, path);
  return found.has_value() ? std::optional{std::pair{found->ref.decl,
                                                     found->owner->module_name}}
                           : std::nullopt;
}

/// The type a bare name means here, with the module that owns it. A type of
/// the prelude is not found: `find_prelude_type` is asked where it counts.
auto checker::find_type_decl_by_name(std::string_view name)
    -> std::optional<std::pair<const ast::type_decl *, std::string>> {
  const auto found = find_by_name(&module_members::types, name);
  return found.has_value() ? std::optional{std::pair{found->ref.decl,
                                                     found->owner->module_name}}
                           : std::nullopt;
}

auto checker::find_trait_decl(const std::vector<std::string> &path)
    -> std::optional<scope_match<trait_decl_ref>> {
  return find_declaration(&module_members::traits, path);
}

/// Resolves a struct-literal head's target type once the declaration is
/// known: `type_args` empty means the head named no explicit generic
/// arguments (`box { ... }`), in which case instantiation is left to the
/// field-driven inference below; otherwise resolves the explicit
/// arguments (`box[int32] { ... }`) exactly the way the same `[...]`
/// resolves in type position, arity-checked against the declaration.
auto checker::resolve_struct_literal_head(
    const ast::type_decl &decl, std::string_view owner_module,
    const std::vector<ast::type_arg> &type_args, source_span head_span)
    -> type_id {
  if (type_args.empty()) {
    return make_user_type(decl, owner_module, {});
  }
  const auto args =
      resolve_type_args(type_args, current_resolve_ctx(), &decl.type_params);
  if (type_args.size() != decl.type_params.size()) {
    auto diag = diagnostic(
        diagnostic_level::error,
        std::format("type `{}` expects {} type argument{}, found {}", decl.name,
                    decl.type_params.size(),
                    decl.type_params.size() == 1 ? "" : "s", type_args.size()),
        file_.file_id_);
    diag.with_label(head_span, "wrong number of type arguments");
    emit_diag(diag);
    mark_error();
    return k_error_type;
  }
  if (!check_type_bounds(decl, owner_module, args,
                         [&](size_t i) { return type_args[i].span; })) {
    return k_error_type;
  }
  return make_user_type(decl, owner_module, args);
}

/// Types a struct literal `Type { field: value, ... }` (or bare `{ ... }`
/// against an expected struct type). Reports duplicate/unknown/missing
/// fields and checks each field value's type; when the target is a
/// generic struct instantiated with no explicit arguments, infers them
/// from field values whose declared type names a bare type parameter.
auto checker::check_struct_literal(const ast::struct_expr &expr,
                                   type_id expected) -> type_id {
  auto target = k_unknown_type;

  if (expr.type_name != nullptr) {
    if (expr.type_name->kind == ast::node_kind::ident_expr) {
      const auto &ident = ast::cast<const ast::ident_expr>(*expr.type_name);
      if (const auto found = find_type_decl_by_name(ident.name)) {
        target = resolve_struct_literal_head(
            *found->first, found->second, expr.type_args, expr.type_name->span);
      } else if (!is_builtin_scalar_name(ident.name) &&
                 !builtin_generic_arity(ident.name).has_value() &&
                 find_named_import(ident.name) == nullptr) {
        if (function_.reported_undefined_
                .insert(std::format("type:{}", ident.name))
                .second) {
          error_with_help(
              expr.type_name->span,
              std::format("undefined type `{}`", ident.name),
              "no struct type with this name is in scope",
              std::format("Declare `type {} = {{ ... }}` or import it with "
                          "`use`.",
                          ident.name));
        }
        target = k_error_type;
      }
    } else if (expr.type_name->kind == ast::node_kind::module_path_expr) {
      // A module-qualified head, `q.holder { value: 7 }`. The path itself
      // is validated by the qualified-path pass; all that is needed here
      // is the declaration it names, looked up exactly the way the same
      // path resolves in type position.
      const auto &path =
          ast::cast<const ast::module_path_expr>(*expr.type_name);
      if (const auto found = find_type_decl_by_path(path.segments)) {
        check_path_visible(path.segments, expr.type_name->span);
        target = resolve_struct_literal_head(
            *found->first, found->second, expr.type_args, expr.type_name->span);
      } else {
        // Reported here rather than left to the qualified-path pass,
        // which does not cover struct-literal heads: without this the
        // literal types as unknown and the failure surfaces from lowering
        // as "no concrete checked type is available for this node" — a
        // compiler-internals message for what is an ordinary typo.
        const auto spelling = join_strings(path.segments, ".");
        if (function_.reported_undefined_
                .insert(std::format("type:{}", spelling))
                .second) {
          error_with_help(
              expr.type_name->span,
              std::format("undefined type `{}`", spelling),
              std::format("module `{}` declares no type named `{}`",
                          join_strings(
                              std::vector<std::string>(path.segments.begin(),
                                                       path.segments.end() - 1),
                              "."),
                          path.segments.back()),
              "Check the spelling, or declare the type as `pub` in that "
              "module so this one can see it.");
        }
        target = k_error_type;
      }
    }
  } else if (session_.types_.entry(strip_refs(expected)).kind ==
             type_kind::struct_kind) {
    target = strip_refs(expected);
  }
  // A type parameter the head leaves open is a leaf the fields and the
  // context solve (todo 41).
  target = open_constructor_params(target, expected, expr.span);

  const auto &entry = session_.types_.entry(target);
  const auto *fields = struct_fields_of(entry);
  if (fields == nullptr) {
    for (const auto &field : expr.fields) {
      if (field.value != nullptr) {
        infer_expr(*field.value, k_unknown_type);
      }
    }
    return target == k_error_type ? k_error_type : target;
  }

  const auto bindings = param_bindings_for_instance(entry);
  const auto member_ctx = member_resolve_ctx(entry, bindings);

  auto initialized = std::unordered_set<std::string>{};
  auto inferred_by_field = type_scope{};

  for (const auto &field : expr.fields) {
    if (!initialized.insert(field.name).second) {
      error(field.span,
            std::format("field `{}` is initialized more than once", field.name),
            "duplicate field");
      continue;
    }
    const ast::struct_field *declared = nullptr;
    for (const auto &candidate : *fields) {
      if (candidate.name == field.name) {
        declared = &candidate;
        break;
      }
    }
    if (declared == nullptr) {
      auto diag = diagnostic(
          diagnostic_level::error,
          std::format("unknown field `{}` in struct literal for `{}`",
                      field.name, entry.name),
          file_.file_id_);
      diag.with_label(field.span, "no such field");
      if (const auto names = struct_field_names(entry); !names.empty()) {
        diag.with_note(
            std::format("`{}` has the fields {}", entry.name, names));
      }
      emit_diag(diag);
      mark_error();
      if (field.value != nullptr) {
        infer_expr(*field.value, k_unknown_type);
      }
      continue;
    }
    check_field_visible(entry, field.name, field.span);
    const auto field_expected = declared->type != nullptr
                                    ? resolve_type(*declared->type, member_ctx)
                                    : k_unknown_type;
    auto found = k_unknown_type;
    if (field.value != nullptr) {
      found = infer_expr(*field.value, field_expected);
      type_mismatch(field.value->span, field_expected, found, "for this field",
                    field.value.get());
    } else if (const auto *binding = lookup_value(field.name)) {
      // Shorthand `{name}` binds the in-scope value of the same name.
      found =
          binding->generic_lambda != nullptr
              ? generic_lambda_value(
                    {.node = &field, .name = field.name, .span = field.span},
                    *binding, field_expected)
              : binding->type;
      type_mismatch(field.span, field_expected, found, "for this field");
      // A shorthand has no expression to key its conversion by.
      const auto need = settle(field_expected);
      const auto have = settle(found);
      session_.shorthand_conversions_.insert_or_assign(
          &field, conversion{.kind = classify_conversion(session_.types_,
                                                         need, have),
                             .need = need,
                             .have = have});
    }
    // Recorded unconditionally (even when neither branch above ran, in
    // which case `found` is still `k_unknown_type`) so lowering's lookup
    // is a plain `.find` — see `session_.struct_literal_field_types_`'s doc
    // comment.
    session_.struct_literal_field_types_[&field] = found;
    session_.struct_literal_field_expected_[&field] = field_expected;
    inferred_by_field.emplace(field.name, found);
  }

  auto missing = std::string{};
  for (const auto &field : *fields) {
    if (!initialized.contains(field.name)) {
      if (!missing.empty()) {
        missing += ", ";
      }
      missing += std::format("`{}`", field.name);
    }
  }
  if (!missing.empty()) {
    error_with_help(
        expr.span,
        std::format("missing field{} {} in struct literal for `{}`",
                    missing.find(',') != std::string::npos ? "s" : "", missing,
                    entry.name),
        "struct literal is incomplete",
        "Every struct field must be initialized; Cinder structs have no "
        "default field values.");
  }

  // Instantiate generic structs from the field values. A field declared as
  // a bare type parameter binds it directly; any other field type that
  // mentions a parameter (`w: wrap[T]`) is matched against the value's
  // type with the struct's own parameters as the pattern's unknowns.
  if (entry.decl != nullptr && !entry.decl->type_params.empty() &&
      entry.args.empty()) {
    auto pattern_bindings = type_scope{};
    for (const auto &param : entry.decl->type_params) {
      if (!param.name.empty() && !param.is_value_param) {
        pattern_bindings.emplace(param.name, param_id(param));
      }
    }
    const auto pattern_ctx = member_resolve_ctx(entry, pattern_bindings);
    auto args = std::vector<type_id>{};
    for (const auto &param : entry.decl->type_params) {
      auto bound = k_unknown_type;
      for (const auto &field : *fields) {
        const auto it = inferred_by_field.find(field.name);
        if (field.type == nullptr || it == inferred_by_field.end()) {
          continue;
        }
        if (field.type->kind == ast::node_kind::named_type) {
          const auto &named = ast::cast<const ast::named_type>(*field.type);
          if (named.path.size() == 1 && named.path.front() == param.name) {
            bound = it->second;
            break;
          }
        }
        if (param.is_value_param || it->second == k_unknown_type ||
            it->second == k_error_type) {
          continue;
        }
        const auto pattern = resolve_type(*field.type, pattern_ctx);
        const auto matched =
            infer::match_pattern(session_.types_, pattern, it->second);
        if (const auto solved = matched.bindings.find(param_id(param));
            solved != matched.bindings.end()) {
          bound = solved->second;
          break;
        }
      }
      args.push_back(bound);
    }
    return make_user_type(*entry.decl, entry.module_name, std::move(args));
  }

  return target;
}

// ==========================================================================
//  Blocks and body values
// ==========================================================================

/// Checks a list of body nodes in a fresh scope and returns the value type
/// of the final expression statement (`unit` otherwise).
auto checker::check_body_nodes(const std::vector<ast::ptr<ast::node>> &items,
                               type_id expected_tail) -> type_id {
  push_scope();
  // A `use` in this block ends with it.
  const auto outer_uses = file_.file_id_.uses();
  auto last = session_.types_.builtin("unit");
  // Every statement is still visited below regardless of reachability —
  // `hir::lower` walks this same list unconditionally and needs every
  // node's type/resolution recorded, so this never skips a `check_body_
  // node` call. It only tracks, for `check_static_decl`'s `assertion`
  // case, whether a *preceding sibling* in this same block is already
  // known (for this concrete instantiation) to have returned — see
  // `stmt_definitely_returns`'s doc comment for why a `static assert`
  // reached only past one of those must not be judged reachable.
  const auto saved_unreachable = function_.in_known_unreachable_code_;
  function_.in_known_unreachable_code_ = false;
  // Narrowings past a returning `static if` hold for the rest of this block
  // and no further (phase 9, rule 5).
  auto narrowed_past = size_t{0};
  for (size_t i = 0; i < items.size(); ++i) {
    if (items[i] == nullptr) {
      continue;
    }
    const auto is_last = i + 1 == items.size();
    if (function_.in_comptime_only_function_) {
      // The checker owns the rewrite of the body it is checking.
      rewrite_call_time_static(const_cast<ast::ptr<ast::node> &>(items[i]));
    }
    const auto outer_literals = open_array_places_;
    last = check_body_node(*items[i], is_last ? expected_tail : k_unknown_type);
    if (!is_last) {
      settle_statement_literals(outer_literals);
      last = function_.in_known_unreachable_code_
                 ? session_.types_.builtin("never")
                 : session_.types_.builtin("unit");
      if (stmt_definitely_returns(*items[i])) {
        function_.in_known_unreachable_code_ = true;
      }
      if (const auto past = narrowing_past(*items[i])) {
        scoped_domains_.emplace_back(past->param, *past->else_domain);
        ++narrowed_past;
        if (past->else_domain->empty()) {
          function_.in_known_unreachable_code_ = true;
        }
      }
    }
  }
  scoped_domains_.resize(scoped_domains_.size() - narrowed_past);
  function_.in_known_unreachable_code_ = saved_unreachable;
  file_.file_id_.set_uses(outer_uses);
  pop_scope();
  return last;
}

/// Types a lambda expression. Parameter types come from an explicit
/// annotation, or (failing that) from the corresponding slot of an
/// expected `fn(...)` type; the declared/expected return type is checked
/// against the body's inferred type. Always yields a concrete `fn(...)`
/// type — Cinder monomorphizes closures, so there is no separate closure
/// type distinct from the function-value type it's assigned/passed as.
/// The set of names a lambda's body may reach across the lambda boundary,
/// or `nullopt` when it declared no capture list (capture implicitly, the
/// pre-existing behavior). Note that `[]` yields an *empty set*, not
/// `nullopt`: "capture nothing" and "capture everything used" are opposite
/// answers and must not collapse.
auto checker::capture_allow_set(const ast::lambda_expr &lambda)
    -> std::optional<std::unordered_map<std::string, ast::capture_mode>> {
  if (!lambda.captures.has_value()) {
    return std::nullopt;
  }
  auto allowed = std::unordered_map<std::string, ast::capture_mode>{};
  for (const auto &entry : *lambda.captures) {
    allowed.insert_or_assign(entry.name, entry.mode);
  }
  return allowed;
}

/// Whether `name` names a function or `static` this file can already see
/// without capturing it — a module member, an import, or a prelude name.
auto checker::is_module_level_value(std::string_view name) -> bool {
  return find_module_scope_value(name).has_value() ||
         find_import(name) != nullptr || is_prelude_value_name(name);
}

/// Warns about a listed name the body never read. Runs after the body has
/// been checked, while the barrier is still on the stack.
auto checker::warn_unused_captures(const ast::lambda_expr &lambda,
                                   const capture_barrier &barrier) -> void {
  if (!lambda.captures.has_value()) {
    return;
  }
  for (const auto &entry : *lambda.captures) {
    if (barrier.used.contains(entry.name) ||
        barrier.invalid.contains(entry.name)) {
      continue;
    }
    auto diag =
        diagnostic(diagnostic_level::warning,
                   std::format("`{}` is captured but never used", entry.name),
                   file_.file_id_);
    diag.with_label(entry.span, "this capture has no effect");
    diag.with_help(std::format(
        "The lambda's body never reads `{}`, so listing it only widens "
        "what the lambda can reach. Remove it from the capture list.",
        entry.name));
    emit_diag(diag);
  }
}

/// Validates a lambda's explicit capture list against the enclosing scope.
/// Must run before the lambda's own scope and barrier are pushed, so each
/// entry resolves where the programmer wrote it.
auto checker::check_capture_list(const ast::lambda_expr &lambda)
    -> std::unordered_set<std::string> {
  auto invalid = std::unordered_set<std::string>{};
  if (!lambda.captures.has_value()) {
    return invalid;
  }

  auto seen = std::unordered_map<std::string, source_span>{};
  for (const auto &entry : *lambda.captures) {
    if (const auto it = seen.find(entry.name); it != seen.end()) {
      auto diag = diagnostic(
          diagnostic_level::error,
          std::format("`{}` is captured twice in this list", entry.name),
          file_.file_id_);
      diag.with_label(entry.span, "captured again here");
      diag.with_secondary_label(it->second, "first captured here");
      diag.with_help("Each variable may appear at most once in a capture "
                     "list; a second entry cannot mean anything the first "
                     "one didn't already say.");
      emit_diag(diag);
      mark_error();
      invalid.insert(entry.name);
      continue;
    }
    seen.emplace(entry.name, entry.span);

    const auto found = find_value_in_scopes(entry.name);
    if (found.binding == nullptr) {
      // A module-level name in a capture list is a misunderstanding of
      // what a list is for, not a typo — say which one it is.
      if (is_module_level_value(entry.name)) {
        auto diag = diagnostic(
            diagnostic_level::error,
            std::format("`{}` does not need to be captured", entry.name),
            file_.file_id_);
        diag.with_label(entry.span, "this is a module-level item");
        diag.with_help(std::format(
            "A capture list controls which *local* variables cross into "
            "the lambda. `{}` is declared at module level, so it is in "
            "scope inside the lambda whether it is listed or not — remove "
            "it from the list.",
            entry.name));
        emit_diag(diag);
        mark_error();
        invalid.insert(entry.name);
        continue;
      }
      auto diag = diagnostic(diagnostic_level::error,
                             std::format("cannot capture `{}`", entry.name),
                             file_.file_id_);
      diag.with_label(entry.span,
                      "no local variable with this name is in scope here");
      if (const auto suggestion =
              best_suggestion(entry.name, value_name_candidates())) {
        diag.with_help(std::format("did you mean `{}`?", *suggestion));
      } else {
        diag.with_help(
            "A capture list names local variables from the enclosing "
            "scope. Module-level functions and `static` bindings are "
            "always in scope and are never captured.");
      }
      emit_diag(diag);
      mark_error();
      invalid.insert(entry.name);
      continue;
    }
    if (found.blocked_by != nullptr) {
      // The name exists, but an enclosing lambda already put it out of
      // reach — capturing it here would reach through a boundary that
      // refused it.
      emit_capture_not_listed(entry.span, entry.name, *found.blocked_by);
      invalid.insert(entry.name);
      continue;
    }

    // Naming an outer local in *this* list is itself a use of it as far as
    // any enclosing capture list is concerned: the value has to reach here
    // before it can reach further in.
    note_capture_use(entry.name, found.depth);

    // Capturing by reference through an enclosing lambda that moved the same
    // name into itself would write into the value that closure holds, not
    // into the original. The move is where the chain breaks, so point at it
    // rather than letting the write silently go nowhere.
    if (ast::is_reference_capture(entry.mode)) {
      for (const auto &barrier : function_.capture_barriers_) {
        if (barrier.scope_floor <= found.depth ||
            !barrier.allowed.has_value()) {
          continue;
        }
        const auto outer = barrier.allowed->find(entry.name);
        if (outer == barrier.allowed->end() ||
            outer->second != ast::capture_mode::by_move) {
          continue;
        }
        auto diag = diagnostic(
            diagnostic_level::error,
            std::format("cannot capture `{}` by reference through an "
                        "enclosing `move` capture",
                        entry.name),
            file_.file_id_);
        diag.with_label(
            entry.span,
            std::format("this reaches `{}` by reference", entry.name));
        if (barrier.lambda != nullptr) {
          diag.with_secondary_label(
              barrier.lambda->captures_span,
              std::format("but this enclosing lambda moves `{}` into itself, "
                          "so only the value it holds is reachable here",
                          entry.name));
        }
        diag.with_help(std::format(
            "Write `&{0}` (or `&mut {0}`) in the enclosing lambda's capture "
            "list too, so the reference reaches the original binding rather "
            "than a copy of it.",
            entry.name));
        emit_diag(diag);
        mark_error();
        invalid.insert(entry.name);
        break;
      }
    }

    if (entry.mode == ast::capture_mode::by_mut_ref &&
        found.binding->origin != binding_origin::var_binding &&
        found.binding->origin != binding_origin::mut_binding) {
      auto diag = diagnostic(
          diagnostic_level::error,
          std::format("cannot capture `{}` by mutable reference", entry.name),
          file_.file_id_);
      diag.with_label(entry.span,
                      std::format("`{}` is not declared mutable", entry.name));
      diag.with_secondary_label(found.binding->span, "declared here");
      diag.with_help(std::format(
          "`&mut {0}` lets the lambda write through to the original "
          "binding, so `{0}` has to be mutable. Declare it with `var` "
          "instead of `let`, or capture it as `{0}`, which only reads it "
          "when the body does not change it.",
          entry.name));
      emit_diag(diag);
      mark_error();
      invalid.insert(entry.name);
    }
  }
  return invalid;
}

auto checker::lambda_param_types(const ast::lambda_expr &lambda,
                                 type_id expected) -> std::vector<type_id> {
  const auto &entry = session_.types_.entry(strip_refs(expected));
  const auto given = entry.kind == type_kind::fn_kind ? entry.args
                                                      : std::vector<type_id>{};
  auto types = std::vector<type_id>{};
  types.reserve(lambda.params.size());
  for (size_t i = 0; i < lambda.params.size(); ++i) {
    const auto &param = lambda.params[i];
    if (param.type_annotation != nullptr) {
      types.push_back(
          resolve_type(*param.type_annotation, current_resolve_ctx()));
      continue;
    }
    if (i < given.size() && given[i] != k_unknown_type) {
      types.push_back(given[i]);
      continue;
    }
    const auto leaf = leaf_ctxt_.fresh_type(
        "a parameter of this lambda",
        source_location{.file_id = file_.file_id_, .span = param.span});
    open_lambda_params_.push_back(open_lambda_param{
        .pattern = ast::as<const ast::pattern>(param.pattern.get()),
        .span = param.span,
        .leaf = leaf,
        .file = file_.file_id_,
        .module = file_.module_,
        .sites = session_.instantiation_sites_,
        .probe = held_.probing,
        .held = held_.id});
    types.push_back(leaf);
  }
  return types;
}

auto checker::open_lambda_params_at(type_id type)
    -> std::vector<open_lambda_param *> {
  const auto shape = strip_refs(leaf_ctxt_.zonk(type));
  auto found = std::vector<open_lambda_param *>{};
  if (session_.types_.entry(shape).kind != type_kind::type_var_kind ||
      is_probed_param(shape)) {
    return found;
  }
  const auto root = leaf_ctxt_.find(shape);
  for (auto &param : open_lambda_params_) {
    if (leaf_ctxt_.find(strip_refs(leaf_ctxt_.zonk(param.leaf))) == root) {
      found.push_back(&param);
    }
  }
  return found;
}

auto checker::is_open_value(type_id type) -> bool {
  const auto shape = settle(type);
  return session_.types_.entry(shape).kind == type_kind::type_var_kind &&
         !leaf_ctxt_.is_open_number(shape);
}

auto checker::is_probed_param(type_id open) -> bool {
  if (held_.probing == nullptr) {
    return false;
  }
  const auto params = cache_.inferred_param_types_.find(held_.probing);
  return params != cache_.inferred_param_types_.end() &&
         std::ranges::any_of(params->second, [&](type_id param) -> bool {
           return leaf_ctxt_.find(strip_refs(leaf_ctxt_.zonk(param))) ==
                  leaf_ctxt_.find(open);
         });
}

auto checker::excuse_open_lambda_params(type_id expected) -> void {
  auto vars = std::vector<type_id>{};
  auto seen = std::unordered_set<type_id>{};
  collect_type_vars(leaf_ctxt_.zonk(expected), vars, seen);
  for (const auto var : vars) {
    for (auto *param : open_lambda_params_at(var)) {
      param->done = true;
    }
  }
}

auto checker::report_open_lambda_param(const open_lambda_param &param,
                                       bool demanded) -> void {
  // Lambdas in one list share the type of each parameter.
  excuse_open_lambda_params(param.leaf);
  const auto saved_file = std::exchange(file_.file_id_, param.file);
  const auto *saved_module = std::exchange(file_.module_, param.module);
  auto saved_sites = std::exchange(session_.instantiation_sites_, param.sites);
  const auto *binding = ast::as<const ast::binding_pattern>(param.pattern);
  if (param.pattern != nullptr && binding == nullptr) {
    report_untyped_pattern_parameter(*param.pattern, /*of_lambda=*/true);
  } else if (binding != nullptr) {
    error_with_help(
        param.span,
        std::format("cannot tell the type of `{}`", binding->name),
        demanded ? "the lambda's body needs this type, and nothing before it "
                   "says what it is"
                 : "nothing says what type this parameter has",
        std::format("Write its type, as in `({}: int32) => ...`, or pass the "
                    "lambda where a function type is expected.",
                    binding->name));
  }
  file_.file_id_ = saved_file;
  file_.module_ = saved_module;
  session_.instantiation_sites_ = std::move(saved_sites);
}

auto checker::report_lambda_params_open_in(type_id type) -> bool {
  auto vars = std::vector<type_id>{};
  auto seen = std::unordered_set<type_id>{};
  collect_type_vars(leaf_ctxt_.zonk(type), vars, seen);
  auto any = false;
  for (const auto var : vars) {
    const auto params = open_lambda_params_at(var);
    any = any || !params.empty();
    if (!params.empty() &&
        std::ranges::none_of(params, &open_lambda_param::done)) {
      report_open_lambda_param(*params.front(), /*demanded=*/false);
    }
  }
  return any;
}

auto checker::report_open_lambda_params() -> void {
  for (const auto &param : open_lambda_params_) {
    const auto open = leaf_ctxt_.open_vars(settle(param.leaf));
    if (param.done ||
        std::ranges::all_of(open, [this](type_id var) -> bool {
          return reported_elements_.contains(leaf_ctxt_.find(var));
        })) {
      continue;
    }
    if (param.probe != nullptr) {
      // Each instance of an implicit generic checks its own copy of the
      // lambda.
      const auto verdict = open_param_decls_.find(param.probe);
      if (verdict != open_param_decls_.end() && verdict->second) {
        continue;
      }
    }
    report_open_lambda_param(param, /*demanded=*/false);
  }
  open_lambda_params_.clear();
  open_call_results_.clear();
  reported_elements_.clear();
}

auto checker::infer_lambda(const ast::lambda_expr &lambda, type_id expected)
    -> type_id {
  // Settled: a call in the callee's body may have said what this argument is.
  expected = settle(expected);
  const auto &expected_entry = session_.types_.entry(strip_refs(expected));
  const auto expected_is_fn = expected_entry.kind == type_kind::fn_kind;

  // A lambda body is a separate function: a loop outside it is not one its
  // `break` could reach.
  const auto saved_loop_depth = std::exchange(function_.loop_depth_, 0U);
  const auto saved_task_blocks = std::exchange(function_.task_block_depth_, 0U);
  // Its `return` hands back a value even inside a generator, and a `yield` in
  // it has no generator to suspend.
  const auto saved_in_generator = std::exchange(function_.in_generator_, false);

  // Validated *before* the barrier and the body scope go up, so each entry
  // resolves against the enclosing scope the way the programmer wrote it.
  auto invalid_captures = check_capture_list(lambda);

  push_scope();
  function_.capture_barriers_.push_back(capture_barrier{
      .scope_floor = function_.scopes_.size() - 1,
      .lambda = &lambda,
      .allowed = capture_allow_set(lambda),
      .invalid = std::move(invalid_captures),
  });
  auto param_types = std::vector<type_id>{};
  report_repeated_params(lambda.params);
  if (auto called = called_lambda_params_.extract(&lambda); !called.empty()) {
    param_types = std::move(called.mapped());
  } else {
    param_types = lambda_param_types(lambda, expected);
  }
  for (size_t i = 0; i < lambda.params.size(); ++i) {
    const auto &param = lambda.params[i];
    auto type = param_types[i];
    if (param.pattern != nullptr &&
        param.pattern->kind == ast::node_kind::binding_pattern) {
      const auto &binding =
          ast::cast<const ast::binding_pattern>(*param.pattern);
      bind_value(binding.name, type, binding_origin::parameter, param.span);
    } else if (param.pattern != nullptr) {
      if (param.type_annotation == nullptr) {
        const auto &pattern = ast::cast<const ast::pattern>(*param.pattern);
        // `_` matches a value of any shape, so a use after this may still
        // say what it is.
        const auto known = pattern.kind == ast::node_kind::wildcard_pattern
                               ? type
                               : demand_shape(type);
        const auto kind = session_.types_.entry(known).kind;
        // An error type was reported where it came from.
        if (kind == type_kind::unknown_kind ||
            (kind == type_kind::type_var_kind &&
             pattern.kind != ast::node_kind::wildcard_pattern)) {
          report_untyped_pattern_parameter(pattern, /*of_lambda=*/true);
          type = k_error_type;
        }
      }
      check_irrefutable_pattern(ast::cast<const ast::pattern>(*param.pattern),
                                type, type, binding_origin::parameter,
                                irrefutable_position::parameter);
    }
  }

  auto declared_result = k_unknown_type;
  if (lambda.return_type != nullptr) {
    declared_result = resolve_type(*lambda.return_type, current_resolve_ctx());
  } else if (expected_is_fn) {
    declared_result = expected_entry.result;
  }

  // An inferred expectation that still mentions an unsolved type parameter
  // is withheld from the body. Propagating it makes the body infer *as*
  // that parameter — a `p => if ...: @some(x) else: @none` checked against
  // `option[U]` comes back `option[U]`, not `option[int32]` — and a body
  // type that mentions `U` tells the call-site solver nothing, so `U` is
  // then reported unsolved on a call that plainly determines it. Checked
  // against no expectation the body answers concretely and `U` falls out.
  //
  // Only for an expectation the *call site* supplied: a `return_type` the
  // user wrote is theirs to be checked against, abstract or not.
  const auto body_expectation =
      lambda.return_type == nullptr && mentions_abstract_type(declared_result)
          ? k_unknown_type
          : declared_result;

  // A `return` inside a lambda body returns from the *lambda*, so it must
  // be checked against the lambda's own result, not the enclosing
  // function's. Without this a block-bodied lambda in an `int64`-returning
  // function could not `return` an `int32` even when its own declared
  // result said `int32`. (`lower_lambda` already scopes the enclosing
  // function's postconditions out for the same reason.)
  const auto saved_return =
      std::exchange(function_.return_type_, declared_result);
  const auto saved_annotated = std::exchange(function_.return_annotated_,
                                             declared_result != k_unknown_type);
  // With no result from anywhere else, the body's `return`s and its final
  // expression say what it is, as for a function without a return type.
  const auto saved_inferring = std::exchange(
      function_.inferring_return_,
      declared_result == k_unknown_type && lambda.body_expr == nullptr);
  const auto saved_inferred =
      std::exchange(function_.inferred_return_, k_unknown_type);
  const auto saved_inferred_seen =
      std::exchange(function_.inferred_return_seen_, false);
  const auto saved_exits = std::exchange(
      function_.try_exits_,
      std::make_shared<try_exits>(try_exits{.owner = "lambda"}));
  const auto restore_return = [&] -> void {
    function_.try_exits_ = saved_exits;
    function_.inferred_return_ = saved_inferred;
    function_.inferred_return_seen_ = saved_inferred_seen;
    function_.return_type_ = saved_return;
    function_.return_annotated_ = saved_annotated;
    function_.inferring_return_ = saved_inferring;
  };

  auto body_result = k_unknown_type;
  if (lambda.body_expr != nullptr) {
    body_result = infer_expr(*lambda.body_expr, body_expectation);
    if (body_expectation != k_unknown_type) {
      type_mismatch(lambda.body_expr->span, body_expectation, body_result,
                    "as the lambda result", nullptr, lambda.body_expr.get());
    }
  } else {
    const auto saved_in_function = std::exchange(function_.in_function_, true);
    body_result = check_body_nodes(
        lambda.body_stmts, function_.inferring_return_
                               ? expect_inferred_tail(lambda.body_stmts)
                               : body_expectation);
    function_.in_function_ = saved_in_function;
    require_lambda_value(lambda, body_expectation, body_result);
    if (function_.inferring_return_ && function_.inferred_return_seen_) {
      if (!session_.types_.is_unit(body_result)) {
        note_inferred_return(body_result,
                             !lambda.body_stmts.empty() &&
                                     lambda.body_stmts.back() != nullptr
                                 ? lambda.body_stmts.back()->span
                                 : lambda.span,
                             nullptr);
      }
      require_inferred_value("this lambda", lambda.body_stmts, lambda.span,
                             body_result);
      function_.inferred_return_ =
          settle_array_literals(function_.inferred_return_);
      body_result = function_.inferred_return_;
    }
    record_tail_conversions(lambda.body_stmts,
                            body_expectation != k_unknown_type
                                ? body_expectation
                                : body_result);
  }
  const auto exits = function_.try_exits_;
  restore_return();
  warn_unused_captures(lambda, function_.capture_barriers_.back());
  {
    const auto &barrier = function_.capture_barriers_.back();
    session_.carried_literals_[&lambda] =
        barrier.opaque ? nullptr
                       : std::make_shared<const std::vector<carried_value>>(
                             barrier.carried);
  }
  function_.capture_barriers_.pop_back();
  pop_scope();
  function_.loop_depth_ = saved_loop_depth;
  function_.task_block_depth_ = saved_task_blocks;
  function_.in_generator_ = saved_in_generator;

  auto result =
      declared_result != k_unknown_type ? declared_result : body_result;
  // An expected result that still mentions an unsolved type parameter
  // (the `M[B]` in `bind`'s function argument) yields to a concrete body
  // type: reporting `option[B]` back would tell rigid inference nothing
  // at a call site that plainly determines `B`.
  if (result != body_result && body_result != k_unknown_type &&
      mentions_abstract_type(result) &&
      !mentions_abstract_type(body_result, /*leaves_are_answers=*/true)) {
    result = body_result;
  }
  settle_try_exits(*exits, result);
  return session_.types_.fn_of(std::move(param_types), settle(result));
}

auto checker::require_lambda_value(const ast::lambda_expr &lambda,
                                   type_id promised, type_id tail) -> void {
  const auto known = [&](type_id type) -> bool {
    return type != k_unknown_type && type != k_error_type;
  };
  if (!known(promised) || !known(tail) || session_.types_.is_unit(promised)) {
    return;
  }
  const auto end =
      !lambda.body_stmts.empty() && lambda.body_stmts.back() != nullptr
          ? lambda.body_stmts.back()->span
          : lambda.span;
  if (!session_.types_.is_unit(tail) && !accept(tail, promised, nullptr)) {
    error(end,
          std::format("this lambda returns `{}`, but its final expression has "
                      "type `{}`",
                      session_.types_.display(demand(promised)),
                      session_.types_.display(demand(tail))),
          "mismatched final expression");
  } else if (can_end_without_value(lambda.body_stmts, tail)) {
    report_missing_value("this lambda", end, promised,
                         lambda.return_type.get());
  }
}

/// Checks an `if`/`elif` branch's condition (requiring `bool`) or, for an
/// `if let` branch, infers the scrutinee and checks the pattern against it.
/// Both callers run this with the branch's own scope already open, so the
/// names an `if let` pattern binds are visible in that branch's body and
/// nowhere else — matching how lowering scopes them (`lower_if_let_chain`,
/// `hir/lower.cpp`) and how `while let` already behaves.
auto checker::check_if_branch_header(const ast::if_branch &branch) -> void {
  if (branch.condition != nullptr) {
    require_bool(*branch.condition, "an `if` condition");
  }
  if (branch.let_expr != nullptr && branch.let_pattern != nullptr) {
    const auto subject = infer_expr(*branch.let_expr, k_unknown_type);
    record_through(*branch.let_expr, subject);
    check_owning_pattern(ast::cast<const ast::pattern>(*branch.let_pattern),
                         subject, strip_refs(subject),
                         binding_origin::pattern_binding);
  } else if (branch.let_expr != nullptr) {
    infer_expr(*branch.let_expr, k_unknown_type);
  }
}

/// Joins branch value types, diagnosing genuinely conflicting branches.
auto checker::branch_produces_value(type_id found) const -> bool {
  return !session_.types_.is_unknown(found) &&
         session_.types_.entry(found).name != "never";
}

auto checker::join_branch_type(type_id current, type_id found, source_span span,
                               std::string_view construct,
                               bool current_from_branch) -> type_id {
  // `never` is the bottom: a branch that jumps away contributes nothing,
  // whichever position it is in.
  if (session_.types_.entry(found).name == "never") {
    return session_.types_.is_unknown(current) ? found : current;
  }
  // The branches are one value, so their leaves are tied now. Without
  // this, an open leaf counts as unknown below and is simply dropped for
  // the other branch's type: `@some(v) => v` joined with `@none => 0`
  // answered with the `0`'s leaf, and a later `let w: int64 = r` never
  // reached `v`'s literal, which defaulted to `int32`.
  if (leaf_ctxt_.meta_count() != 0 &&
      session_.types_.entry(current).name != "never") {
    solve_leaves(current, found);
    current = leaf_ctxt_.zonk(current);
    found = leaf_ctxt_.zonk(found);
  }
  if (session_.types_.is_unknown(current) ||
      session_.types_.entry(current).name == "never") {
    return found;
  }
  if (session_.types_.is_unknown(found)) {
    return current;
  }
  // A `str` lends nothing that a `string` branch could own, and a `string`
  // lent as a `str` would be dropped when its branch ends, so the branches
  // must agree (ch. 7). Against an expected `str` alone, a `string` branch
  // makes the whole value a `string`, lent as one after the construct.
  const auto &types = session_.types_;
  if (!current_from_branch && types.is_str(current) &&
      types.is_owned_string(found)) {
    return found;
  }
  if ((types.is_owned_string(current) && types.is_str(found)) ||
      (types.is_str(current) && types.is_owned_string(found))) {
    error_with_help(
        span,
        std::format("{} branches have mismatched types: `{}` vs `{}`",
                    construct, types.display(current), types.display(found)),
        std::format("this branch produces `{}`", types.display(found)),
        "A `str` borrows text and a `string` owns it, so every branch must "
        "produce the same one. Make a `string` from a `str` with "
        "`.to_string()`.");
    return current;
  }
  if (!session_.types_.compatible(current, found) &&
      !session_.types_.compatible(found, current)) {
    error_with_help(
        span,
        std::format("{} branches have mismatched types: `{}` vs `{}`",
                    construct, session_.types_.display(current),
                    session_.types_.display(found)),
        std::format("this branch produces `{}`",
                    session_.types_.display(found)),
        "Every branch of a value-producing conditional must produce the "
        "same type.");
    return current;
  }
  return current;
}

/// Checks the branches of an `if`, and joins the types of their values.
///
/// Inside a branch its condition holds, and so does the refutation of every
/// condition before it, since reaching this one means those failed. The
/// `else` body is the part after the last branch.
auto checker::check_if_branches(const std::vector<ast::if_branch> &branches,
                                const ast::ptr_vec<ast::node> &else_body,
                                source_span span, type_id expected)
    -> type_id {
  auto bodies = std::vector<const ast::ptr_vec<ast::node> *>{};
  for (const auto &branch : branches) {
    bodies.push_back(&branch.body);
  }
  if (!else_body.empty()) {
    bodies.push_back(&else_body);
  }
  auto values = std::vector<const ast::node *>{};
  for (const auto *body : bodies) {
    values.push_back(body->empty() ? nullptr : body->back().get());
  }
  const auto found = check_alike(
      values, expected, part_hint::literals,
      [&](size_t part, type_id wanted) -> type_id {
        if (part == branches.size()) {
          auto refuted = fact_scope(function_.facts_);
          for (const auto &branch : branches) {
            assume_condition(branch.condition.get(), /*negated=*/true);
          }
          return check_body_nodes(else_body, wanted);
        }
        const auto &branch = branches[part];
        push_scope();
        check_if_branch_header(branch);
        auto assumed = fact_scope(function_.facts_);
        for (size_t earlier = 0; earlier < part; ++earlier) {
          assume_condition(branches[earlier].condition.get(),
                           /*negated=*/true);
        }
        assume_condition(branch.condition.get(), /*negated=*/false);
        if (branch.let_pattern != nullptr && branch.let_expr == nullptr) {
          check_pattern(ast::cast<const ast::pattern>(*branch.let_pattern),
                        k_unknown_type);
        }
        const auto type = check_body_nodes(branch.body, wanted);
        pop_scope();
        return type;
      });

  auto result = expected;
  auto from_branch = false;
  for (size_t part = 0; part < found.size(); ++part) {
    const auto at = values[part] != nullptr  ? values[part]->span
                    : part < branches.size() ? branches[part].span
                                             : span;
    result = join_branch_type(result, found[part], at, "`if`", from_branch);
    from_branch = from_branch || branch_produces_value(found[part]);
  }
  return result;
}

/// Types an `if`/`elif`/`else` expression: each branch's tail value is
/// joined via `join_branch_type`, reporting a mismatch if any two
/// branches produce genuinely incompatible types. An `if` with no `else`
/// still yields the joined branch type, since exhaustiveness for boolean
/// conditions is not enforced the way `match` exhaustiveness is.
auto checker::infer_if_expr(const ast::if_expr &expr, type_id expected)
    -> type_id {
  const auto result =
      check_if_branches(expr.branches, expr.else_body, expr.span, expected);
  for (const auto &branch : expr.branches) {
    record_tail_conversions(branch.body, result);
  }
  record_tail_conversions(expr.else_body, result);
  return result;
}

/// Types a loop head's iterable and, when it is a user type that
/// implements `std.iter`'s protocol, records the `next`-method dispatch
/// lowering needs to desugar the loop into
/// `while let @some(x) = it.next(): ...`. Returns the element type one
/// pass of the loop yields.
///
/// Shared by the statement `for` and by each clause of a `for ... =>
/// yield` comprehension: the two reach the identical loop lowerers, so
/// resolving the iterable differently for them is how a comprehension
/// over a `list` ended up with no route at all once `list` stopped being
/// a builtin.
///
/// `site` is the `for` statement, or a clause's iterable: the node the
/// route is recorded for (`record_loop_route`) and instantiation
/// diagnostics point at.
auto checker::resolve_loop_iterable(const ast::expr &iterable_expr,
                                    const ast::node &site) -> type_id {
  // The route (`into_iter`, `iter`, `next`) is chosen from the iterable's
  // head alone, so only the head is owed a default here. The *instances*
  // it names are another matter: they are named after the whole type, and
  // `list::into_iter$list___` is a function nothing ever compiles. So a
  // loop over `[1, 2]` — elements still open until the body's `t + x` with
  // `t: int64` says what they are — is routed now without naming anything
  // (a `site` of null is the resolvers' probe mode), and re-routed against
  // the settled type once the leaves are known: the deferral an ordinary
  // method call on an open receiver gets.
  const auto *written = ast::as<const ast::binary_expr>(&iterable_expr);
  if (written != nullptr && !ast::is_range(written->op)) {
    written = nullptr;
  }
  const auto iterable = demand_shape(infer_expr(iterable_expr, k_unknown_type));
  // A container indexed by a counter is read through its references.
  if (has_open_shape(iterable)) {
    const auto element = leaf_ctxt_.fresh_type(
        "what this loop reads each time",
        source_location{.file_id = file_.file_id_, .span = iterable_expr.span});
    check_when_known("a `for` loop", iterable, known_enough::shape,
                     {&iterable_expr}, std::vector<type_id>{element},
                     [this, &iterable_expr, &site, element]() -> void {
                       settle_loop_element(
                           iterable_expr, element,
                           resolve_loop_iterable(iterable_expr, site));
                     });
    return element;
  }
  record_through(iterable_expr, iterable);
  if (const auto element = range_element_type(iterable)) {
    if (!require_next_value(iterable_expr, *element)) {
      return k_error_type;
    }
    // Integers written in the loop's head are counted, with no iterator.
    const auto held = settle(*element);
    if (written != nullptr &&
        (session_.types_.is_integer(session_.types_.strip_refinement(held)) ||
         leaf_ctxt_.is_open_number(held) || is_rigid_param(held))) {
      return *element;
    }
  }
  if (reject_shared_generator(iterable_expr, iterable)) {
    return k_error_type;
  }
  auto route = iterator_loop_dispatch{};
  if (const auto element =
          only_bounds_say(iterable) && mentions_existential(iterable)
              ? bound_loop_element(iterable)
              : std::nullopt;
      element.has_value()) {
    with_revealed(iterable, [this, &iterable_expr, &site,
                             element = *element](type_id hidden) -> void {
      defer_loop_route(iterable_expr, site, hidden);
      auto routed = iterator_loop_dispatch{};
      (void)resolve_loop_route(iterable_expr, hidden, &site, routed, element);
      record_loop_route(site, std::move(routed));
    });
    return *element;
  }
  if (!mentions_type_var(iterable)) {
    defer_loop_route(iterable_expr, site, iterable);
    const auto element =
        resolve_loop_route(iterable_expr, iterable, &site, route);
    check_lent_loop(iterable_expr, iterable, route);
    const auto routed = route.decl != nullptr;
    record_loop_route(site, std::move(route));
    return routed ? element
                  : require_iterable(iterable_expr, iterable, element);
  }
  const auto element =
      resolve_loop_route(iterable_expr, iterable, nullptr, route);
  // Whether an array gives its elements away waits for what they are.
  const auto is_array =
      session_.types_.entry(session_.types_.strip_refinement(iterable)).kind ==
      type_kind::array_kind;
  if (route.decl == nullptr && !is_array) {
    return require_iterable(iterable_expr, iterable, element);
  }
  record_loop_route(site, std::move(route));
  defer_method_call("a `for` loop's iterator", iterable, std::vector<type_id>{},
                    [this, &iterable_expr, &site,
                     is_array](type_id settled) -> void {
                      if (const auto held = range_element_type(settled);
                          held.has_value() && can_be_float(*held)) {
                        return; // Reported by `require_next_value`.
                      }
                      defer_loop_route(iterable_expr, site, settled);
                      auto routed = iterator_loop_dispatch{};
                      (void)resolve_loop_route(iterable_expr, settled, &site,
                                               routed);
                      if (is_array) {
                        record_loop_route(site, std::move(routed));
                        return;
                      }
                      if (routed.decl == nullptr) {
                        // `held[int32]` can be looped over where
                        // `held[int64]`, which it became, cannot.
                        (void)require_iterable(iterable_expr, settled,
                                               k_unknown_type);
                        return;
                      }
                      check_lent_loop(iterable_expr, settled, routed);
                      record_loop_route(site, std::move(routed));
                    });
  return element;
}

auto checker::lends_shared(type_id type) -> bool {
  for (auto layer = type;
       session_.types_.entry(layer).kind == type_kind::ref_kind;
       layer = session_.types_.entry(layer).result) {
    if (!session_.types_.entry(layer).is_mut) {
      return true;
    }
  }
  return false;
}

/// A loop takes each value of a generator by running it on, which a shared
/// borrow does not allow. Whether the loop over `iterable` is refused for it.
auto checker::reject_shared_generator(const ast::expr &iterable_expr,
                                      type_id iterable) -> bool {
  const auto &generator = session_.types_.entry(strip_refs(iterable));
  if (generator.kind != type_kind::builtin_generic_kind ||
      generator.name != "generator") {
    return false;
  }
  if (!lends_shared(iterable)) {
    return false;
  }
  report_run_through_borrow(iterable_expr, iterable, "generator");
  return true;
}

auto checker::report_run_through_borrow(const ast::expr &iterable_expr,
                                        type_id iterable, std::string_view what)
    -> void {
  const auto *borrow = ast::as<const ast::unary_expr>(&iterable_expr);
  const auto *named =
      borrow != nullptr ? ast::as<const ast::ident_expr>(borrow->operand.get())
                        : nullptr;
  error_with_help(
      iterable_expr.span,
      std::format("cannot loop over {} {} through a `{}`",
                  what == "iterator" ? "an" : "a", what,
                  session_.types_.display(iterable)),
      std::format("taking its next value changes the {}", what),
      named != nullptr
          ? std::format("Lend it mutably, like `for x in &mut {}`, or loop "
                        "over the {} itself.",
                        named->name, what)
          : std::format("Lend it as a `&mut`, or loop over the {} itself.",
                        what));
}

auto checker::record_loop_route(const ast::node &site,
                                iterator_loop_dispatch route) -> void {
  if (route.decl == nullptr) {
    // An instance is given its template's route first, which can be for an
    // array whose elements move.
    session_.comprehension_iterator_dispatches_.erase(&site);
    if (site.kind == ast::node_kind::for_stmt) {
      session_.for_iterator_dispatches_.erase(
          &ast::cast<const ast::for_stmt>(site));
    }
    return;
  }
  if (site.kind == ast::node_kind::for_stmt) {
    session_.for_iterator_dispatches_[&ast::cast<const ast::for_stmt>(site)] =
        std::move(route);
  } else {
    session_.comprehension_iterator_dispatches_[&site] = std::move(route);
  }
}

auto checker::settle_loop_element(const ast::expr &iterable_expr, type_id used,
                                  type_id element) -> void {
  if (element == k_unknown_type) {
    return;
  }
  if (settle(element) == k_error_type) {
    (void)leaf_ctxt_.bind(used, k_error_type, infer::k_no_cause);
    return;
  }
  if (leaf_engine_.unify(used, element, infer::k_no_cause).has_value()) {
    return;
  }
  const auto needed = session_.types_.display(demand(used));
  const auto held = session_.types_.display(demand(element));
  error_with_help(
      iterable_expr.span,
      std::format("type mismatch: the loop uses each element as a `{}`, but "
                  "they are `{}`",
                  needed, held),
      std::format("each element is a `{}`", held),
      std::format("Use the loop's variable as a `{}`, or loop over something "
                  "else.",
                  held));
}

auto checker::require_iterable(const ast::expr &iterable_expr, type_id iterable,
                               type_id element) -> type_id {
  if (element != k_unknown_type) {
    return element;
  }
  const auto kind = session_.types_.entry(strip_refs(iterable)).kind;
  if (kind == type_kind::unknown_kind || kind == type_kind::error_kind ||
      kind == type_kind::param_app_kind) {
    return element;
  }
  // A bound says how to loop over the value itself, not over a borrow of it.
  const auto referent = strip_refs(iterable);
  if (const auto stated = iterable != referent ? bound_loop_element(referent)
                                               : std::nullopt;
      stated.has_value()) {
    const auto shown = session_.types_.display(iterable);
    auto help = std::string("Loop over the value itself.");
    if (session_.types_.entry(referent).kind == type_kind::type_param_kind) {
      const auto bound = display_fact(type_fact{
          .trait = standard_trait("into_iterator"), .args = {*stated}});
      help = std::format("Loop over the value itself. Or add `where {}: {}`, "
                         "which says how to loop over the borrow.",
                         shown, bound);
    }
    error_with_help(
        iterable_expr.span,
        std::format("cannot loop over a borrowed `{}`",
                    session_.types_.display(referent)),
        std::format("no bound says how to loop over a `{}`", shown),
        help);
    return k_error_type;
  }
  if (report_private_loop_method(iterable_expr, iterable)) {
    return k_error_type;
  }
  for (const auto *name : {"into_iterator", "iterator"}) {
    const auto found = impls_for(iterable, standard_trait(name));
    if (found.size() < 2) {
      continue;
    }
    auto elements = std::string{};
    for (const auto &match : found) {
      elements += std::format("{}`{}`", elements.empty() ? "" : " and ",
                              display_fact(type_fact{.trait = match.impl->trait,
                                                     .args = match.args}));
    }
    const auto shown = session_.types_.display(strip_refs(iterable));
    error_with_help(
        iterable_expr.span,
        std::format("`for` cannot tell which `{}` of `{}` this loop means",
                    name, shown),
        "more than one impl gives the loop its elements",
        std::format("`{}` implements {}. Call a method that returns the "
                    "iterator wanted, and loop over its result.",
                    shown, elements));
    return k_error_type;
  }
  error_with_help(
      iterable_expr.span,
      std::format("cannot iterate over a value of type `{}`",
                  session_.types_.display(strip_refs(iterable))),
      "not an iterable value",
      "Iterate over a collection or a range such as `0..10`. A type of your "
      "own can be iterated over when it implements `into_iterator` or "
      "`iterator` from `std.iter`.");
  return k_error_type;
}

/// A loop over a reference to a collection copies each element out
/// (`iterator_loop_dispatch::copy_elements`), so the elements must be
/// `copy`: a loop by value over what a reference only borrows would move
/// every element out of it. Nor can it call an `into_iter` that takes the
/// collection, or a `next` that changes what a `&` lends.
auto checker::check_lent_loop(const ast::expr &iterable_expr, type_id iterable,
                              const iterator_loop_dispatch &route) -> void {
  if (!route.copy_elements && !route.adapter_borrows &&
      route.decl != nullptr &&
      session_.types_.entry(iterable).kind == type_kind::ref_kind) {
    const auto &first =
        route.adapter_decl != nullptr ? *route.adapter_decl : *route.decl;
    const auto mode = declared_receiver(first);
    const auto referent = strip_refs(iterable);
    if (mode == receiver_mode::exclusive && lends_shared(iterable)) {
      report_run_through_borrow(iterable_expr, iterable, "iterator");
    } else if (mode == receiver_mode::consuming && !type_is_copy(referent)) {
      if (report_private_loop_method(iterable_expr, iterable)) {
        return;
      }
      const auto shown = session_.types_.display(referent);
      error_with_help(
          iterable_expr.span,
          std::format("cannot loop over a borrowed `{}`", shown),
          std::format("`{}` takes the `{}` for itself, and a `{}` only lends it",
                      first.name, shown, session_.types_.display(iterable)),
          std::format("Loop over the value itself. {}",
                      iter_method_help(referent)));
    }
    return;
  }
  if (!route.copy_elements || session_.types_.is_unknown(route.element_type) ||
      route.element_type == k_error_type || value_is_copy(route.element_type)) {
    return;
  }
  const auto *named = ast::as<const ast::ident_expr>(&iterable_expr);
  const auto spelled = named != nullptr ? std::format("`{}`", named->name)
                                        : std::string("this collection");
  error_with_help(
      iterable_expr.span,
      std::format("cannot iterate over {} by value", spelled),
      std::format("{} is a `{}`: it only borrows the collection, and a loop "
                  "over it by value would move every element out",
                  spelled, session_.types_.display(iterable)),
      named != nullptr
          ? std::format("iterate over borrowed elements instead with "
                        "`for x in {}.iter()`",
                        named->name)
          : std::string("iterate over borrowed elements instead with "
                        "`.iter()`"));
}

/// A template's loop over something written in its parameters, routed by
/// each instance: `for x in xs` on a `list[T]` calls that instance's own
/// `list::into_iter`. The dispatch lives in `session_.for_iterator_dispatches_`
/// for a `for` statement and `session_.comprehension_iterator_dispatches_` for
/// a comprehension clause, keyed on `site` either way.
auto checker::defer_loop_route(const ast::expr &iterable_expr,
                               const ast::node &site, type_id iterable)
    -> void {
  if (function_.current_template_ == nullptr ||
      !mentions_template_param(iterable)) {
    return;
  }
  // The instance's type can be a collection of other elements as well.
  const auto wanted =
      bound_loop_element(iterable)
          .or_else([&] { return bound_loop_element(strip_refs(iterable)); })
          .value_or(k_unknown_type);
  defer_to_instances(
      site,
      [this, &iterable_expr, &site, iterable,
       wanted](instance_subst &subst) -> void {
        const auto concrete = reveal(substitute_type(iterable, subst));
        if (mentions_template_param(concrete)) {
          return;
        }
        const auto &clone_site = *clone_of(subst, &site);
        auto routed = iterator_loop_dispatch{};
        (void)resolve_loop_route(*clone_of(subst, &iterable_expr), concrete,
                                 &clone_site, routed,
                                 reveal(substitute_type(wanted, subst)));
        record_loop_route(clone_site, std::move(routed));
      });
}

auto checker::is_borrowed_option(type_id type) -> bool {
  const auto &held = session_.types_.entry(strip_refs(type));
  return session_.types_.entry(settle(type)).kind == type_kind::ref_kind &&
         held.kind == type_kind::builtin_generic_kind && held.name == "option";
}

/// `resolve_loop_iterable`'s routing half, for an iterable already typed.
/// `site` null routes without requesting any instance. `wanted` is the element
/// that a bound or a promise says the loop reads, when one does.
auto checker::resolve_loop_route(const ast::expr &iterable_expr,
                                 type_id iterable, const ast::node *site,
                                 iterator_loop_dispatch &out, type_id wanted)
    -> type_id {
  auto element = element_type_of(iterable, iterable_expr.span);

  // A bound on the iterable's type comes before the type's own impls.
  if (strip_refs(iterable) != iterable &&
      (only_bounds_say(strip_refs(iterable)) ||
       loop_decided_by_bound(iterable))) {
    // A bound on the value does not say how a borrow of it is looped over.
    const auto stated = bound_loop_element(iterable);
    if (stated.has_value() && site != nullptr) {
      bound_loop_route(iterable, *stated, out);
      if (out.adapter_decl != nullptr) {
        out.adapter_borrows = true;
        record_lending(iterable_expr, iterable, /*lends_str=*/false);
      }
    }
    return stated.value_or(k_unknown_type);
  }
  if (!only_bounds_say(iterable) && loop_decided_by_bound(iterable)) {
    element = bound_loop_element(iterable).value_or(element);
    if (site != nullptr) {
      bound_loop_route(iterable, element, out);
      if (out.adapter_decl != nullptr) {
        record_lending(iterable_expr, iterable, /*lends_str=*/false);
      }
    }
    return element;
  }

  // A bare `&`/`&mut` as the *whole* iterable (`for x in &v`) asks for
  // the non-consuming `iter`/`iter_mut` route, tried before anything
  // else so it never falls back to `into_iterator`'s always-consuming
  // `into_iter` for a collection the caller explicitly did not want
  // moved (spec/todo.md #20).
  const auto *borrow =
      ast::as<const ast::unary_expr>(ast::without_groups(&iterable_expr));
  const auto is_top_level_borrow = borrow != nullptr &&
                                   borrow->operand != nullptr &&
                                   (borrow->op == ast::unary_op::addr_of ||
                                    borrow->op == ast::unary_op::addr_of_mut);
  // A bound on the borrow (`where &C: into_iterator[E]`) says what the loop
  // reads, and the route is then the one that the bound was checked for.
  auto borrowed = is_top_level_borrow && session_.types_.is_unknown(wanted)
                      ? try_resolve_iter_borrow(
                            strip_refs(iterable),
                            borrow->op == ast::unary_op::addr_of_mut, site)
                      : std::nullopt;

  // `into_iterator` next: a type that both *is* an iterator and can
  // *hand back* one should hand it back, since being consumed by a
  // loop is the more surprising of the two readings. A collection
  // reaches a loop only through this path — it has no `next` of its
  // own.
  if (borrowed) {
    element = borrowed->element_type;
    out = std::move(*borrowed);
  } else if (auto into = try_resolve_into_iterator(iterable, site, wanted)) {
    // A reference to a collection: `into_iter` would consume what the
    // reference only borrows, so the loop takes the borrowing `iter` and
    // copies each element out (todo 39).
    auto shared = !session_.types_.is_unknown(iterable) &&
                          session_.types_.entry(iterable).kind ==
                              type_kind::ref_kind
                      ? lent_loop(strip_refs(iterable), site,
                                  !session_.types_.is_unknown(wanted))
                      : std::nullopt;
    if (shared.has_value()) {
      element = shared->element_type;
      out = std::move(*shared);
    } else {
      element = into->element_type;
      out = std::move(*into);
    }
  } else if (auto iter = try_resolve_iterator(iterable, site, wanted)) {
    out = std::move(*iter);
  } else if (is_borrowed_option(iterable)) {
    // As for a reference to a list, each value is copied out.
    auto shared = try_resolve_iter_borrow(strip_refs(iterable), false, site);
    if (shared.has_value()) {
      shared->element_type = element;
      shared->copy_elements = true;
      out = std::move(*shared);
    }
  }
  if (out.adapter_decl != nullptr) {
    // The adapter takes the iterable as its receiver.
    record_lending(iterable_expr, iterable, /*lends_str=*/false);
  }
  // A template's loop over its own parameter has no impl to route through;
  // its bound says what it yields, and each instance routes its own loop.
  if (out.decl == nullptr && session_.types_.is_unknown(element)) {
    const auto param = strip_refs(iterable);
    if (const auto bounded = bound_loop_element(param)) {
      element = *bounded;
      if (site != nullptr && param == iterable) {
        bound_loop_route(param, element, out);
        if (out.adapter_decl != nullptr) {
          record_lending(iterable_expr, iterable, /*lends_str=*/false);
        }
      }
    }
  }
  return element;
}

auto checker::bound_loop_route(type_id param, type_id element,
                               iterator_loop_dispatch &out) -> void {
  const auto standard = [&](const type_fact &fact,
                            std::string_view name) -> bool {
    return fact.trait != nullptr && fact.trait == standard_trait(name) &&
           fact.args.size() == 1;
  };
  // `next` on `iterator_type`, through its own bound.
  const auto call_next = [&](type_id iterator_type) -> bool {
    for (const auto &fact : facts_of(iterator_type)) {
      if (!standard(fact, "iterator") || settle(fact.args.front()) != element) {
        continue;
      }
      auto record = bound_method_call(iterator_type, fact, "next", nullptr);
      if (!record.has_value()) {
        return false;
      }
      out.decl = record->decl;
      out.owner_module = std::move(record->owner_module);
      out.element_type = element;
      out.bound = std::move(record->bound);
      return true;
    }
    return false;
  };
  const auto facts = facts_of(param);
  // `next` is called on the iterator itself, also where the bound is on a
  // `&mut` of it.
  if (std::ranges::any_of(facts,
                          [&](const type_fact &fact) -> bool {
                            return standard(fact, "iterator");
                          }) &&
      call_next(strip_refs(param))) {
    return;
  }
  for (const auto &fact : facts) {
    if (!standard(fact, "into_iterator")) {
      continue;
    }
    const auto iterator_type = project(param, *fact.trait, fact.args, "iter");
    auto record = bound_method_call(param, fact, "into_iter", nullptr);
    if (record.has_value() && call_next(iterator_type)) {
      out.adapter_decl = record->decl;
      out.adapter_owner_module = std::move(record->owner_module);
      out.adapter_result_type = iterator_type;
      out.adapter_bound = std::move(record->bound);
    }
    return;
  }
}

auto checker::bound_loop_element(type_id param) -> std::optional<type_id> {
  if (!loop_decided_by_bound(param)) {
    return std::nullopt;
  }
  for (const auto &fact : facts_of(param)) {
    if (fact.trait != nullptr && fact.args.size() == 1 &&
        (fact.trait == standard_trait("iterator") ||
         fact.trait == standard_trait("into_iterator"))) {
      return settle(fact.args.front());
    }
  }
  return std::nullopt;
}

/// Types a `for ... => yield` comprehension expression: each clause's
/// iterable is unwrapped to its element type via `element_type_of` and
/// bound to that clause's pattern(s), the optional guard must be `bool`,
/// and the result is always `list[yield_type]`.
auto checker::infer_for_expr(const ast::for_expr &expr) -> type_id {
  push_scope();
  for (const auto &clause : expr.clauses) {
    auto element = k_unknown_type;
    if (clause.iterable != nullptr) {
      element = resolve_loop_iterable(*clause.iterable, *clause.iterable);
    }
    auto patterns = std::vector<const ast::pattern *>{};
    patterns.reserve(clause.patterns.size());
    for (const auto &pattern : clause.patterns) {
      patterns.push_back(ast::as<const ast::pattern>(pattern.get()));
    }
    check_loop_head_patterns(patterns, element,
                             irrefutable_position::comprehension_head);
  }
  if (expr.guard != nullptr) {
    require_bool(*expr.guard, "a `for` guard");
  }
  auto yield_type = k_unknown_type;
  if (expr.yield_expr != nullptr) {
    yield_type = infer_expr(*expr.yield_expr, k_unknown_type);
  }
  pop_scope();
  const auto list_type = resolve_list_type(yield_type);
  resolve_comprehension_dispatch(expr, list_type);
  return list_type;
}

/// When `operand_err` (the `?` operand's `result[_, E]` error type)
/// differs from `fn_err` (the enclosing function's declared error type),
/// requires an `impl from[operand_err] for fn_err` and records the
/// resolved conversion in
/// `session_.try_conversions_`/`session_.try_conversion_types_` for
/// `hir::lower_try` to apply — mirroring how `require_operand_trait`
/// records `session_.operator_dispatches_` for operator overloading. Identical
/// error types (including two unknowns) need no conversion and are a
/// silent no-op, matching `?`'s current same-type-only behavior.
auto checker::maybe_wire_try_conversion(const ast::try_expr &expr,
                                        type_id operand_err, type_id fn_err,
                                        type_id fn_return_type) -> void {
  // The conversion a template's `?` calls is each instance's to name: its
  // error types, or the `from` impl's instance, depend on the parameters.
  if (function_.current_template_ != nullptr &&
      (mentions_template_param(operand_err) ||
       mentions_template_param(fn_err))) {
    defer_to_instances(expr,
                       [this, &expr, operand_err, fn_err,
                        fn_return_type](instance_subst &subst) -> void {
                         maybe_wire_try_conversion(
                             *clone_of(subst, &expr),
                             substitute_type(operand_err, subst),
                             substitute_type(fn_err, subst),
                             substitute_type(fn_return_type, subst));
                       });
  }
  const auto stripped_operand_err = strip_refs(operand_err);
  const auto stripped_fn_err = strip_refs(fn_err);
  if (stripped_operand_err == stripped_fn_err ||
      session_.types_.is_unknown(stripped_operand_err) ||
      session_.types_.is_unknown(stripped_fn_err)) {
    return;
  }
  const auto *method = trait_method(stripped_fn_err, standard_trait("from"),
                                    {stripped_operand_err}, "from");
  if (method == nullptr) {
    error_with_help(
        expr.span,
        std::format("cannot propagate `{}` with `?` in a function that returns "
                    "a `result` whose error type is `{}`",
                    session_.types_.display(stripped_operand_err),
                    session_.types_.display(stripped_fn_err)),
        "no conversion from this error type exists",
        std::format("Add `impl from[{}] for {}` with a `from` method to "
                    "convert between error types.",
                    session_.types_.display(stripped_operand_err),
                    session_.types_.display(stripped_fn_err)));
    return;
  }
  const auto &fn_err_entry = session_.types_.entry(stripped_fn_err);
  const auto *callee =
      instantiate_impl_method_for(expr, *method, fn_err_entry, stripped_fn_err);
  session_.try_conversions_[&expr] = resolved_callee{
      .decl = callee != nullptr ? callee : method->decl,
      .owner_module = method->owner->module_name,
      .impl_target_type = callee != nullptr ? "" : fn_err_entry.name,
      .receiver = nullptr};
  session_.try_conversion_types_[&expr] = fn_return_type;
}

/// `o?` on a reference copies the payload out of what `o` refers to, and
/// copies the error of a failed `result` to return it, so each must be
/// `copy`. `wrapper` is the `option` or `result` behind the reference.
auto checker::require_copied_try(const ast::try_expr &expr, type_id wrapper)
    -> void {
  const auto entry = session_.types_.entry(wrapper); // copy: may intern below
  for (size_t i = 0; i < entry.args.size(); ++i) {
    const auto part = settle(entry.args[i]);
    if (mentions_type_var(part)) {
      if (!is_number_literal_leaf(part)) {
        check_when_known("`?`", wrapper, known_enough::whole, {},
                         std::vector<type_id>{},
                         [this, &expr, wrapper] -> void {
                           if (!mentions_type_var(settle(wrapper))) {
                             require_copied_try(expr, settle(wrapper));
                           }
                         });
        return;
      }
      continue;
    }
    if (type_is_copy(part)) {
      continue;
    }
    const auto shown = session_.types_.display(part);
    error_with_help(
        expr.span,
        std::format("`?` cannot take a `{}` out of a borrowed `{}`", shown,
                    entry.name),
        std::format("this is a `&{}`, and a `{}` is not `copy`",
                    session_.types_.display(wrapper), shown),
        std::format(
            "{} Use `match` to borrow what it holds, or take the `{}` by "
            "value.{}",
            i == 0 ? "The value would leave its owner without one."
                   : "A failed `?` returns the error, which its owner still "
                     "holds.",
            entry.name,
            session_.types_.entry(part).kind == type_kind::type_param_kind
                ? std::format(" A bound `{}: copy` also allows it.", shown)
                : std::string{}));
    return;
  }
}

/// Types `expr?`: the operand must be `result`/`option`, and what the body it
/// is in returns must be the same one for the early-return side of `?` to make
/// sense (`check_try_exit`). When the operand's error type differs from the enclosing function's,
/// a `from`-conversion is required and applied automatically (see
/// `maybe_wire_try_conversion`). Yields the wrapped success type.
auto checker::infer_try(const ast::try_expr &expr) -> type_id {
  if (expr.operand == nullptr) {
    return k_unknown_type;
  }
  const auto operand_have = infer_expr(*expr.operand, k_unknown_type);
  record_through(*expr.operand, operand_have);
  if (reject_task_block_exit(expr.span, "?")) {
    return k_error_type;
  }
  const auto operand = strip_refs(demand_shape(operand_have));
  if (has_open_shape(operand)) {
    return infer_when_known(expr, "`?`", operand, known_enough::shape,
                            {expr.operand.get()});
  }
  const auto &entry = session_.types_.entry(operand);

  const auto is_wrapper = entry.kind == type_kind::builtin_generic_kind &&
                          (entry.name == "result" || entry.name == "option");
  if (!is_wrapper && !session_.types_.is_unknown(operand)) {
    error_with_help(
        expr.span,
        std::format("`?` requires a `result` or `option` value, found `{}`",
                    session_.types_.display(operand)),
        "cannot propagate from this value",
        "`?` unwraps `@ok`/`@some` and returns `@err`/`@none` early; only "
        "`result` and `option` values support it.");
    return k_error_type;
  }

  if (is_wrapper && operand != demand_shape(operand_have)) {
    require_copied_try(expr, operand);
  }

  const auto success =
      is_wrapper && !entry.args.empty() ? entry.args[0] : k_unknown_type;
  if (is_wrapper) {
    check_try_exit(expr, operand);
  }
  return success;
}

auto checker::check_try_exit(const ast::try_expr &expr, type_id operand)
    -> void {
  const auto &exits = function_.try_exits_;
  if (exits == nullptr) {
    error_with_help(
        expr.span, "`?` needs a function to return from",
        "a failure here has nowhere to go",
        "`?` returns `@err` or `@none` from the function or lambda whose body "
        "it is in. Handle the failure here with `match` or `or else`.");
    return;
  }
  if (function_.return_annotated_ &&
      !mentions_type_var(settle(function_.return_type_))) {
    check_try_against(expr, operand, function_.return_type_, exits->owner);
  } else if (exits->result.has_value()) {
    check_try_against(expr, operand, *exits->result, exits->owner);
  } else {
    exits->waiting.push_back({.expr = &expr, .operand = operand});
  }
}

auto checker::settle_try_exits(try_exits &exits, type_id result) -> void {
  exits.result = result;
  for (const auto &[expr, operand] : std::exchange(exits.waiting, {})) {
    check_try_against(*expr, settle(operand), result, exits.owner);
  }
}

auto checker::check_try_against(const ast::try_expr &expr, type_id operand,
                                type_id return_type, std::string_view owner)
    -> void {
  // Through a `&` there would be nothing to point at but the failure itself,
  // which ends with the call.
  return_type = settle(return_type);
  if (has_open_shape(return_type) && !leaf_ctxt_.is_open_number(return_type)) {
    check_when_known("`?`", return_type, known_enough::shape, {},
                     std::vector<type_id>{},
                     [this, &expr, operand, return_type, owner] -> void {
                       if (!has_open_shape(return_type)) {
                         check_try_against(expr, settle(operand), return_type,
                                           owner);
                       }
                     });
    return;
  }
  if (is_absent(return_type)) {
    return;
  }
  // Copies: solving and naming a conversion may intern.
  const auto entry = session_.types_.entry(operand);
  const auto return_entry = session_.types_.entry(return_type);
  if (return_entry.kind != type_kind::builtin_generic_kind ||
      (return_entry.name != "result" && return_entry.name != "option")) {
    error_with_help(
        expr.span,
        std::format("cannot use `?` in a {} that returns `{}`", owner,
                    session_.types_.display(demand(return_type))),
        "`?` needs a `result` or `option` return type to propagate into",
        std::format("Change the {} to return `result[T, E]` (or `option[T]`), "
                    "or handle the failure here with `match`.",
                    owner));
    return;
  }
  if (entry.name != return_entry.name) {
    const auto drops_error = entry.name == "result";
    error_with_help(
        expr.span,
        std::format("cannot use `?` on `{}` in a {} that returns `{}`",
                    session_.types_.display(operand), owner,
                    session_.types_.display(demand(return_type))),
        drops_error ? "an `@err` here has no place in an `option`"
                    : "a `@none` here carries no error to return",
        std::format(
            "{}, or change the {} to return {}.",
            drops_error
                ? "Handle the `@err` here, for example with `let @ok(v) = ... "
                  "else: return @none`"
                : "Say which error a `@none` stands for, for example with `let "
                  "@some(v) = ... else: return @err(...)`",
            owner, drops_error ? "a `result`" : "an `option`"));
    return;
  }
  if (entry.name == "result" && entry.args.size() > 1 &&
      return_entry.args.size() > 1) {
    // An error type that nothing has said yet is the other one.
    if (has_open_shape(entry.args[1]) || has_open_shape(return_entry.args[1])) {
      solve_leaves(return_entry.args[1], entry.args[1]);
    }
    maybe_wire_try_conversion(expr, settle(entry.args[1]),
                              settle(return_entry.args[1]),
                              settle(return_type));
  }
}

/// Types `operand or else fallback`. The operand must be an `option[T]` or
/// a `result[T, E]`; the expression has type `T`. The fallback is checked
/// against `T` (so a literal takes `T`'s width) and is joined with it the way
/// `match` arms are: a fallback that does not return has type `never`, the
/// bottom, and constrains nothing. The operand's head (`option` or `result`)
/// is known even in a generic body, so nothing here waits for an instance.
auto checker::infer_or_else(const ast::or_else_expr &expr, type_id expected)
    -> type_id {
  if (expr.operand == nullptr) {
    return k_unknown_type;
  }
  // Choosing the `option` or `result` route reads the operand's head, so
  // this is a point of demand: a call whose result is still being settled
  // (`it.next()` on a receiver the body settles later) answers here.
  //
  // An array literal in the operand takes its type from what the whole is
  // expected to be, or else from the fallback.
  const auto literal = open_literal_type(*expr.operand);
  const auto told = is_open_value(expected) || literal_takes_type(expr, expected);
  if (literal != k_unknown_type && told) {
    solve_leaves(payload_of(literal), expected);
  }
  const auto operand_have = infer_expr(*expr.operand, settle(literal));
  record_through(*expr.operand, operand_have);
  const auto operand = strip_refs(demand_shape(operand_have));
  if (has_open_shape(operand)) {
    if (expr.fallback != nullptr) {
      infer_expr(*expr.fallback, k_unknown_type);
    }
    return infer_when_known(expr, "`or else`", operand, known_enough::shape,
                            {expr.operand.get(), expr.fallback.get()});
  }
  const auto &entry = session_.types_.entry(operand);
  const auto is_wrapper = entry.kind == type_kind::builtin_generic_kind &&
                          (entry.name == "result" || entry.name == "option");
  auto payload = payload_of(operand);

  if (!is_wrapper && !session_.types_.is_unknown(operand)) {
    error_with_help(
        expr.operand->span,
        std::format("`or else` needs an `option` or `result` on its left, "
                    "found `{}`",
                    session_.types_.display(operand)),
        "this is not an `option` or `result`",
        "`x or else y` gives the value inside an `option` or `result`, or "
        "evaluates `y` when there is none.");
    if (expr.fallback != nullptr) {
      infer_expr(*expr.fallback, k_unknown_type);
    }
    return k_error_type;
  }
  if (expr.fallback == nullptr) {
    return payload;
  }

  // A fallback with a type of its own is not told the operand's while an
  // array literal there still waits for one.
  const auto waits = literal != k_unknown_type && !told;
  auto found = infer_expr(
      *expr.fallback, waits && typed_by(*expr.fallback) == type_source::itself
                          ? k_unknown_type
                          : payload);
  if (waits) {
    if (leaf_ctxt_.is_open_number(settle(found))) {
      found = demand_shape(found); // No literal waits to be a number.
    }
    tell_open_literals(payload, found);
    solve_leaves(payload, found);
    payload = settle(settle_array_literals(payload));
  }
  record_conversion(*expr.fallback, payload, found);
  const auto &found_entry = session_.types_.entry(found);
  if (found_entry.name != "never" && !session_.types_.is_unknown(found) &&
      !session_.types_.is_unknown(payload) &&
      !session_.types_.compatible(payload, found) &&
      !session_.types_.compatible(found, payload)) {
    const auto operand_name = session_.types_.display(settle(operand));
    const auto payload_name = session_.types_.display(payload);
    const auto article = [](const std::string &name) -> std::string_view {
      return !name.empty() && std::string_view{"aeio"}.contains(name.front())
                 ? "an"
                 : "a";
    };
    error_with_help(
        expr.fallback->span,
        std::format("the fallback for {} `{}` must be {} `{}`, found `{}`",
                    article(operand_name), operand_name, article(payload_name),
                    payload_name, session_.types_.display(found)),
        std::format("this is `{}`", session_.types_.display(found)),
        "The fallback takes the place of the value the "
        "`or else` unwraps. It may also be something that does not return, "
        "such as `panic(...)` or `return`.");
    return payload;
  }
  // A fallback that does not return adds nothing, even when the payload type
  // is still open: the value is the payload, not `never`.
  if (found_entry.name == "never") {
    return payload;
  }
  return join_branch_type(payload, found, expr.fallback->span, "`or else`");
}

/// The built-in context an `on(target)` block runs on: `pool` and `cpu` name
/// the thread pool's `cpu` context, `io` names `io`. Any other target is
/// reported.
auto checker::context_of_on_target(const ast::on_expr &expr) -> type_id {
  if (expr.context_type == nullptr) {
    return k_unknown_type;
  }
  const auto *named = ast::as<const ast::named_type>(expr.context_type.get());
  const auto name = named != nullptr && named->path.size() == 1
                        ? std::string_view(named->path.front())
                        : std::string_view{};
  if (name == "pool" || name == "cpu") {
    return session_.types_.builtin("cpu");
  }
  if (name == "io") {
    return session_.types_.builtin("io");
  }
  error_with_help(
      expr.context_type->span,
      name.empty()
          ? std::string("this is not a context a task can run on")
          : std::format("`{}` is not a context a task can run on", name),
      "expected `cpu` or `io`",
      "Write `on(cpu)` for work that computes, or `on(io)` for work that "
      "waits.");
  return k_unknown_type;
}

/// Types `await expr` (or bare `await yield`, which yields `unit`).
/// Unwraps a `task[T, E, C]` operand to `result[T, E]` (or plain `T` when
/// the task cannot fail); any other operand is reported.
auto checker::infer_await(const ast::await_expr &expr) -> type_id {
  if (!function_.in_async_) {
    error_with_help(expr.span, "`await` outside an `async` function",
                    "not inside an `async` function",
                    "Mark the enclosing function `async def`, or run the "
                    "task from a `crew`.");
  }
  if (expr.operand == nullptr) {
    return session_.types_.builtin("unit"); // `await yield`
  }
  const auto operand =
      strip_refs(settle(infer_expr(*expr.operand, k_unknown_type)));
  if (has_open_shape(operand) && !leaf_ctxt_.is_open_number(operand)) {
    return infer_when_known(expr, "`await`", operand, known_enough::shape,
                            {expr.operand.get()});
  }
  // `await par:` waits for every branch and gives a tuple of their results.
  if (expr.operand->kind == ast::node_kind::par_expr &&
      session_.types_.entry(operand).kind == type_kind::tuple_kind) {
    auto results = std::vector<type_id>{};
    for (const auto branch : session_.types_.entry(operand).args) {
      results.push_back(awaited_type(branch, expr.span));
    }
    return session_.types_.tuple_of(std::move(results));
  }
  if (reject_non_task(*expr.operand, operand, "await")) {
    return k_error_type;
  }
  return awaited_type(operand, expr.span);
}

/// Checks a `crew` block. The one option is `on_error: collect`, which lets
/// the body read the errors its tasks finished with through `name.errors()`.
auto checker::check_crew(const std::string &name,
                         const std::vector<ast::crew_option> &options,
                         const std::vector<ast::ptr<ast::node>> &body,
                         source_span span) -> type_id {
  auto scope = session_state::crew_scope{};
  for (const auto &option : options) {
    if (option.name == "on_error" && option.value == "collect") {
      scope.collects = true;
    } else {
      error_with_help(option.span,
                      std::format("`crew` has no option `{}: {}`", option.name,
                                  option.value),
                      "unknown crew option",
                      "The only option is `on_error: collect`.");
    }
  }
  const auto saved = session_.crews_.find(name) != session_.crews_.end()
                         ? std::optional{session_.crews_.at(name)}
                         : std::nullopt;
  session_.crews_[name] = scope;
  push_scope();
  bind_value(name, session_.types_.builtin_generic("crew", {}),
             binding_origin::synthetic, span);
  const auto result = check_body_nodes(body, k_unknown_type);
  pop_scope();
  if (saved.has_value()) {
    session_.crews_[name] = *saved;
  } else {
    session_.crews_.erase(name);
  }
  return result;
}

auto checker::record_crew_spawn(const ast::expr &crew, type_id task,
                                source_span span) -> void {
  const auto *name = ast::as<const ast::ident_expr>(&crew);
  if (name == nullptr) {
    return;
  }
  const auto found = session_.crews_.find(name->name);
  if (found == session_.crews_.end() || !found->second.collects ||
      session_.types_.is_unknown(task)) {
    return;
  }
  if (found->second.task_type == k_unknown_type) {
    found->second.task_type = task;
  } else if (found->second.task_type != task) {
    error_with_help(
        span,
        std::format("`{}` collects errors, but this task is a `{}` and the "
                    "crew's earlier tasks are `{}`",
                    name->name, session_.types_.display(task),
                    session_.types_.display(found->second.task_type)),
        "different task type",
        "Every task in a crew that uses `on_error: collect` must return the "
        "same type, so `errors()` has one error type.");
  }
}

auto checker::check_task_body(const ast::node &key, source_span span,
                              const std::function<type_id()> &check)
    -> type_id {
  function_.task_boundaries_.push_back(
      {.scope_floor = function_.scopes_.size(), .captured = {}});
  // The block is a task of its own: a loop outside it is not one its `break`
  // could reach, and it has no function to `return` from.
  const auto saved_loop_depth = std::exchange(function_.loop_depth_, 0U);
  ++function_.task_block_depth_;
  const auto result = check();
  --function_.task_block_depth_;
  function_.loop_depth_ = saved_loop_depth;
  const auto captured = std::move(function_.task_boundaries_.back().captured);
  function_.task_boundaries_.pop_back();

  // A capture is moved into the task or borrowed by it; one borrowed may be
  // read on both threads at once, so it must be `share` as well as `send`.
  // A captured `fn` or `task` value takes what it carries along.
  auto carried = std::vector<carried_value>{};
  auto opaque = false;
  auto seen = std::unordered_set<std::string>{};
  for (const auto &capture : captured) {
    if (!seen.insert(capture.name).second) {
      continue;
    }
    if (!hides_carried(capture.type)) {
      carried.push_back(carried_value{
          .type = capture.type,
          .need_share = true,
          .span = std::nullopt,
          .label = std::format("it captures `{}`", capture.name)});
    } else if (capture.carried != nullptr) {
      for (auto value : *capture.carried) {
        value.span = std::nullopt;
        value.label = std::format("it captures `{}`", capture.name);
        carried.push_back(std::move(value));
      }
    } else {
      opaque = true;
    }
  }
  session_.carried_literals_[&key] =
      opaque ? nullptr
             : std::make_shared<const std::vector<carried_value>>(carried);
  for (const auto &capture : captured) {
    if (!seen.erase(capture.name)) {
      continue;
    }
    const auto what =
        std::format("`{}` is captured by this task", capture.name);
    if (!hides_carried(capture.type)) {
      require_sendable(capture.type, span, what, /*need_share=*/true);
    } else if (capture.carried != nullptr) {
      auto values = *capture.carried;
      for (auto &value : values) {
        value.span = std::nullopt;
      }
      require_carried_sendable(values, what, span);
    } else {
      report_hidden_carrier(capture.type, span, what);
    }
  }
  return result;
}

auto checker::hides_carried(type_id type) -> bool {
  const auto &entry =
      session_.types_.entry(session_.types_.strip_refinement(type));
  return entry.kind == type_kind::fn_kind ||
         (entry.kind == type_kind::builtin_generic_kind &&
          entry.name == "task");
}

auto checker::append_carried(const ast::expr &expr,
                             std::vector<carried_value> &out) -> bool {
  const auto it = session_.node_types_.find(&expr);
  const auto type =
      it != session_.node_types_.end() ? it->second : k_unknown_type;
  if (!hides_carried(type)) {
    out.push_back(carried_value{
        .type = type, .need_share = false, .span = expr.span, .label = {}});
    return true;
  }
  const auto carried = carried_by(expr);
  if (carried == nullptr) {
    return false;
  }
  for (auto value : *carried) {
    value.span = value.span.value_or(expr.span);
    out.push_back(std::move(value));
  }
  // A task's result comes back to whoever awaits it.
  const auto &entry =
      session_.types_.entry(session_.types_.strip_refinement(type));
  if (entry.kind == type_kind::builtin_generic_kind) {
    for (const auto arg : entry.args) {
      out.push_back(carried_value{.type = arg,
                                  .need_share = false,
                                  .span = expr.span,
                                  .label = "its result comes back"});
    }
  }
  return true;
}

auto checker::carried_by(const ast::expr &expr) -> carried_values {
  const auto none = std::make_shared<const std::vector<carried_value>>();
  hidden_carrier_ = &expr;
  switch (expr.kind) {
  case ast::node_kind::ident_expr: {
    const auto found =
        find_value_in_scopes(ast::cast<const ast::ident_expr>(expr).name);
    if (found.binding != nullptr) {
      if (found.binding->carried == nullptr) {
        hidden_carrier_ = &expr;
      }
      return found.binding->carried;
    }
    // A named function or a static: it captures nothing of this task's.
    return none;
  }
  case ast::node_kind::on_expr: {
    // `on(ctx, t)` is the task `t`; `on(ctx): body` a block of its own.
    const auto &on = ast::cast<const ast::on_expr>(expr);
    if (on.sender != nullptr) {
      return carried_by(*on.sender);
    }
    const auto it = session_.carried_literals_.find(&expr);
    if (it == session_.carried_literals_.end() || it->second == nullptr) {
      hidden_carrier_ = &expr;
      return nullptr;
    }
    return it->second;
  }
  case ast::node_kind::lambda_expr:
  case ast::node_kind::async_expr: {
    const auto it = session_.carried_literals_.find(&expr);
    if (it == session_.carried_literals_.end() || it->second == nullptr) {
      hidden_carrier_ = &expr;
      return nullptr;
    }
    return it->second;
  }
  case ast::node_kind::field_expr: {
    // `module.function` names a function; `value.field` reads a `fn` stored
    // in a value, which could hold anything.
    const auto &field = ast::cast<const ast::field_expr>(expr);
    return session_.node_types_.contains(field.object.get()) ? nullptr : none;
  }
  case ast::node_kind::call_expr: {
    const auto &call = ast::cast<const ast::call_expr>(expr);
    const auto *method = ast::called_member(call);
    // Any other function could return a value carrying data it made itself;
    // an `async def` call's task carries its arguments and nothing else.
    if (!session_.async_calls_.contains(&call)) {
      hidden_carrier_ = &expr;
      return nullptr;
    }
    auto out = std::vector<carried_value>{};
    const auto called = session_.resolved_callees_.find(&call);
    const auto *receiver =
        method == nullptr ? nullptr
        : called != session_.resolved_callees_.end() &&
                called->second.receiver != nullptr
            ? called->second.receiver
            : method->object.get();
    if (receiver != nullptr && session_.node_types_.contains(receiver)) {
      // The receiver. Only a `&` borrow (`self`, or a `&T` first parameter)
      // lets several tasks read it, which needs `share`; one moved into a
      // by-value first parameter, or lent through `mut self` or `&mut T`
      // (which moves with its referent), needs `send`, like an argument.
      const auto shared_borrow = receiver_is_shared_borrow(call);
      if (!shared_borrow.has_value()) {
        hidden_carrier_ = &expr;
        return nullptr;
      }
      const auto before = out.size();
      if (!append_carried(*receiver, out)) {
        return nullptr;
      }
      for (auto i = before; i < out.size(); ++i) {
        out[i].need_share = out[i].need_share || *shared_borrow;
        if (out[i].label.empty() && *shared_borrow) {
          out[i].label = "the task borrows it";
        }
      }
    }
    for (const auto &arg : call.args) {
      // The receiver of `shape.area(x)` is written among the arguments.
      if (arg.value != nullptr && arg.value.get() != receiver &&
          !append_carried(*arg.value, out)) {
        return nullptr;
      }
    }
    return std::make_shared<const std::vector<carried_value>>(std::move(out));
  }
  default:
    hidden_carrier_ = &expr;
    return nullptr;
  }
}

auto checker::receiver_is_shared_borrow(const ast::call_expr &call) const
    -> std::optional<bool> {
  const auto found = session_.resolved_callees_.find(&call);
  if (found == session_.resolved_callees_.end() ||
      found->second.decl == nullptr ||
      found->second.decl->params.empty()) {
    return std::nullopt;
  }
  // A call through a bound: the receiver mode the trait declares, which
  // also tells a consuming `self` from a lent one.
  if (found->second.bound.has_value()) {
    const auto entry = trait_method_signatures_.find(found->second.decl);
    if (entry == trait_method_signatures_.end() ||
        entry->second.receiver == receiver_mode::none) {
      return std::nullopt;
    }
    return entry->second.receiver == receiver_mode::shared;
  }
  if (const auto mode = declared_receiver(*found->second.decl);
      mode != receiver_mode::none) {
    return mode == receiver_mode::shared;
  }
  const auto &front = found->second.decl->params.front();
  // Auto-ref borrows the receiver only for a parameter written `&T`; a
  // receiver that is already a reference carries it as its own type.
  const auto *ref = front.type_annotation != nullptr
                        ? ast::as<const ast::ref_type>(
                              front.type_annotation.get())
                        : nullptr;
  return ref != nullptr && !ref->is_mut;
}

auto checker::require_carried_sendable(
    const std::vector<carried_value> &carried, std::string_view what,
    source_span at) -> void {
  for (const auto &value : carried) {
    require_sendable(value.type, value.span.value_or(at),
                     value.label.empty()
                         ? std::string(what)
                         : std::format("{}, and {}", what, value.label),
                     value.need_share);
  }
}

auto checker::report_hidden_carrier(type_id type, source_span span,
                                    std::string_view what) -> void {
  const auto is_task =
      session_.types_.entry(session_.types_.strip_refinement(type)).kind !=
      type_kind::fn_kind;
  error_with_help(
      span,
      std::format("cannot tell what this `{}` takes to another task",
                  session_.types_.display(type)),
      std::string(what),
      std::format(
          "A {0}'s type does not say what it carries, so the compiler follows "
          "it back to where it was made. Here that is out of sight: it came "
          "from a parameter, a field, a `var`, or a function's result. Pass "
          "{1} directly, or bind it with `let` in this function.",
          is_task ? "task" : "function value",
          is_task ? "the `async def` call or `async:` block"
                  : "the lambda or named function"));
}

auto checker::reject_task_block_exit(source_span span, std::string_view what)
    -> bool {
  if (function_.task_block_depth_ == 0) {
    return false;
  }
  error_with_help(
      span,
      std::format("`{}` cannot leave an `async:` or `on(...)` block", what),
      "inside a block that runs as its own task",
      "The block runs as a task of its own, so there is no enclosing "
      "function to return from here. Its value is its last expression; "
      "to fail, make that a `result`, or move the code into an `async def`.");
  return true;
}

auto checker::reject_non_task(const ast::expr &expr, type_id type,
                              std::string_view form) -> bool {
  // An open literal counts as unknown, but is never a task.
  const auto &entry = session_.types_.entry(strip_refs(type));
  if (type == k_unknown_type || type == k_error_type ||
      (entry.kind == type_kind::builtin_generic_kind && entry.name == "task")) {
    return false;
  }
  error_with_help(
      expr.span,
      form == "await"
          ? std::string("`await` waits for a task, and this is not one")
          : std::format("`{}` runs {}, and this is not one", form,
                        form.ends_with(':') ? "tasks" : "a task"),
      session_.types_.is_unknown(type)
          ? std::string("this is a number")
          : std::format("this is a `{}`",
                        session_.types_.display(demand(type))),
      form == "on(ctx, ...)"
          ? "Pass the call of an `async def`, or an `async:` block. To run a "
            "block of code on the context, write `on(ctx):` with the block "
            "after it."
      : form == "await"
          ? "Remove the `await`. Only the call of an `async def`, an `async:` "
            "block and an `on(...)` block have to be waited for."
          : "Pass the call of an `async def`, or an `async:` block. "
            "`t.spawn()` starts `t` and gives back nothing, so pass `t` "
            "itself.");
  return true;
}

auto checker::require_task_args_sendable(const ast::expr &task) -> void {
  const auto it = session_.node_types_.find(&task);
  if (it == session_.node_types_.end() || !hides_carried(it->second)) {
    return;
  }
  const auto carried = carried_by(task);
  if (carried == nullptr) {
    const auto *hidden = hidden_carrier_ != nullptr ? hidden_carrier_ : &task;
    const auto found = session_.node_types_.find(hidden);
    report_hidden_carrier(found != session_.node_types_.end() ? found->second
                                                              : it->second,
                          hidden->span,
                          hidden == &task ? "this task moves to another"
                                          : "this moves into the task");
    return;
  }
  require_carried_sendable(*carried, "this moves into the task", task.span);
}

auto checker::infer_crew_errors(const ast::call_expr &call,
                                const ast::expr &crew, source_span span)
    -> type_id {
  const auto *name = ast::as<const ast::ident_expr>(&crew);
  const auto found = name != nullptr ? session_.crews_.find(name->name)
                                     : session_.crews_.end();
  if (found == session_.crews_.end() || !found->second.collects) {
    error_with_help(span, "`errors()` needs a `crew` that collects errors",
                    "this crew does not collect errors",
                    "Declare it as `crew c(on_error: collect):`.");
    return k_error_type;
  }
  if (found->second.task_type == k_unknown_type) {
    error_with_help(span,
                    std::format("`{}.errors()` comes before any task is "
                                "spawned into `{}`",
                                name->name, name->name),
                    "no task spawned yet",
                    "Spawn the tasks first; `errors()` waits for them and "
                    "collects what they failed with.");
    return k_error_type;
  }
  const auto &task = session_.types_.entry(found->second.task_type);
  if (task.args.size() < 2 ||
      session_.types_.entry(task.args[1]).name == "never") {
    error_with_help(span, "the tasks in this crew cannot fail", "no error type",
                    "`errors()` collects the `err` side of a task that "
                    "returns `result[T, E]`.");
    return k_error_type;
  }
  // Each error is borrowed where its task keeps it, until the crew ends.
  const auto list_type =
      resolve_list_type(session_.types_.ref_to(task.args[1], false));
  record_new_push_dispatch(call, list_type, session_.crew_error_dispatches_);
  const auto task_type = found->second.task_type;
  session_.crew_error_task_types_[&call] = task_type;
  // In a generic body the tasks' type mentions its parameters; each instance
  // records its own call with them substituted.
  if (mentions_template_param(task_type)) {
    defer_to_instances(call,
                       [this, &call, task_type](instance_subst &subst) -> auto {
                         const auto &clone = *clone_of(subst, &call);
                         session_.crew_error_task_types_[&clone] =
                             substitute_type(task_type, subst);
                       });
  }
  return list_type;
}

/// What awaiting a value of type `operand` produces: for a `task[T, E, C]`,
/// `result[T, E]` (or plain `T` when the task cannot fail), after checking
/// that the awaiting code runs on the task's context. The caller has reported
/// an operand that is not a task.
auto checker::awaited_type(type_id operand, source_span span) -> type_id {
  // Asks what the task's error type is and not whether it is settled: an
  // error type still open (`?e` of `task[int32, ?e, io]`) is one, and a
  // failing task gives a `result`.
  const auto entry = session_.types_.entry(strip_refs(operand));
  if (entry.kind == type_kind::builtin_generic_kind && entry.name == "task") {
    if (entry.args.size() == 3 && function_.async_context_ != k_unknown_type &&
        !session_.types_.is_unknown(entry.args[2]) &&
        entry.args[2] != function_.async_context_) {
      error_with_help(
          span,
          std::format("this task needs the `{}` context, but the code "
                      "awaiting it runs on `{}`",
                      session_.types_.display(entry.args[2]),
                      session_.types_.display(function_.async_context_)),
          "awaited from the wrong context",
          "Wrap the `await` in `on(...)` to switch to the task's context.");
    }
    if (entry.args.size() >= 2 && !is_absent(entry.args[1]) &&
        session_.types_.entry(settle(entry.args[1])).name != "never") {
      return session_.types_.builtin_generic("result",
                                             {entry.args[0], entry.args[1]});
    }
    return entry.args.empty() ? k_unknown_type : entry.args[0];
  }
  return k_error_type;
}

/// Types `yield expr` — only legal inside a `generator def` body. Checks
/// the yielded value against the enclosing generator's item type
/// (`function_.generator_item_type_`), the same way a `return` statement checks
/// against `function_.return_type_`. A `yield` expression itself always has
/// type `unit` — it's a statement-shaped suspension point, not a
/// value-producing expression, even though it's grammatically an `expr`
/// so it can appear as an expression-statement without extra plumbing.
auto checker::infer_yield(const ast::yield_expr &expr) -> type_id {
  if (!function_.in_generator_) {
    error(expr.span, "`yield` outside a `generator def` body",
          "not inside a generator");
    if (expr.value != nullptr) {
      infer_expr(*expr.value, k_unknown_type);
    }
    return session_.types_.builtin("unit");
  }
  if (!statement_yields_.contains(&expr)) {
    error_with_help(expr.span,
                    "`yield` has no value, so it cannot be used as one",
                    "this hands a value to the caller and gets nothing back",
                    "Write the `yield` as a statement on a line of its own, or "
                    "as the whole value of a `match` arm.");
    if (expr.value != nullptr) {
      infer_expr(*expr.value, function_.generator_item_type_);
    }
    return k_error_type;
  }
  if (expr.value == nullptr) {
    // `yield` alone hands out `unit`, the one value of its type.
    const auto &item = function_.generator_item_type_;
    if (!session_.types_.is_unknown(item) && !session_.types_.is_unit(item)) {
      const auto shown = session_.types_.display(item);
      error_with_help(
          expr.span,
          std::format("this `yield` gives no value, but the generator yields "
                      "`{}`",
                      shown),
          std::format("expected a `{}` after `yield`", shown),
          "Write the value after `yield`. To end the generator, write "
          "`return`.");
    }
    return session_.types_.builtin("unit");
  }
  const auto found = infer_expr(*expr.value, function_.generator_item_type_);
  if (!session_.types_.is_unknown(function_.generator_item_type_)) {
    type_mismatch(expr.span, function_.generator_item_type_, found,
                  "as the yielded value", nullptr, expr.value.get());
  }
  return session_.types_.builtin("unit");
}

/// Returns the element type yielded by iterating `iterable` (array/list/
/// slice/range/option element, or `char` for `str`), used by `for`
/// loops/comprehensions. Reports a not-iterable error for a known
/// non-iterable scalar type.
/// Resolves a user type's `std.iter.iterator[T]` conformance for a `for`
/// loop: finds a `next(mut self) -> option[T]` method on `iterable` and,
/// when present, returns the dispatch a `for x in it: ...` loop needs to
/// desugar into `while let @some(x) = it.next(): ...` (`element_type` is the
/// `T`, the rest is what `hir::lower_iterator_loop` rebuilds the `it.next()`
/// call from). `nullopt` for any type that isn't shaped like an iterator —
/// including the builtin iterables (`list`/`slice`/`range`/...), which have
/// their own dedicated loop shapes and never reach this path.
/// `site`, when given, is the syntax whose iteration needs a *compiled*
/// `next` — the `for` statement. An adapter declared
/// `impl[I, T, U] iterator[U] for map_iter[I, T, U]` has no single compiled
/// `next`, exactly as a written `it.next()` call would not
/// (`name_member_instance`); the difference is only that nothing
/// in the source names the call, so the instance has to be requested from
/// here or lowering finds no such function. Passing `nullptr` answers the
/// element type without compiling anything, which is what `element_type_of`
/// wants — it is asked about types in places that are not loops at all.
/// Resolves the *borrowing* iteration route for `for x in &e` / `for x in
/// &mut e`: a UFCS free function named `iter`/`iter_mut` (the
/// `xs: &list[T]` / `xs: &mut list[T]` shape `std.iter` already declares
/// for the builtin `list`) whose first parameter accepts `operand`'s type
/// by the matching reference kind. Tried only when the loop's whole
/// iterable is a bare `&`/`&mut` borrow, and tried *before*
/// `try_resolve_into_iterator` — that adapter's `into_iter(self)` always
/// consumes, which is exactly what a written `&`/`&mut` says not to do
/// (spec/todo.md #20).
///
/// `nullopt` when no visible `iter`/`iter_mut` accepts `operand`, or what
/// it returns is not itself iterable; the caller then falls through to
/// `try_resolve_into_iterator`/`try_resolve_iterator` over the whole
/// (still-referenced) iterable, exactly as before this route existed.
auto checker::try_resolve_iter_borrow(type_id operand, bool is_mut,
                                      const ast::node *site, bool from_bound)
    -> std::optional<iterator_loop_dispatch> {
  const auto name = std::string(is_mut ? "iter_mut" : "iter");
  for (const auto &candidate : collect_ufcs_candidates(name)) {
    if (from_bound && candidate.origin != ufcs_origin::prelude) {
      continue;
    }
    const auto params = signature_params(*candidate.decl, candidate.owner,
                                         /*skip_self=*/false);
    if (params.empty()) {
      continue;
    }
    const auto &param_entry = session_.types_.entry(params.front().type);
    if (param_entry.kind != type_kind::ref_kind ||
        param_entry.is_mut != is_mut) {
      continue;
    }
    const auto bare_param = strip_refs(params.front().type);
    // The candidate's own parameters (`container[T]`'s `T`) are unsolved.
    if (!session_.types_.compatible(open_foreign_params(bare_param), operand)) {
      continue;
    }

    auto bindings = param_subst{};
    match_params(bare_param, operand, bindings);
    const auto ret_type = substitute_solved(
        signature_return_type(*candidate.decl, candidate.owner), bindings);
    if (session_.types_.is_unknown(ret_type) || ret_type == k_error_type) {
      continue;
    }

    auto inner =
        try_resolve_iterator(ret_type, site, k_unknown_type, from_bound);
    if (!inner.has_value()) {
      continue;
    }

    inner->adapter_decl = candidate.decl;
    inner->adapter_owner_module = candidate.owner->module_name;
    inner->adapter_impl_target_type = "";
    inner->adapter_result_type = ret_type;
    inner->adapter_borrows = true;
    if (function_.current_template_ != nullptr &&
        mentions_template_param(operand)) {
      auto answers = generic_solution{};
      for (const auto &[slot, answer] : bindings_by_name(bindings)) {
        if (session_.types_.entry(answer).kind ==
            type_kind::const_value_kind) {
          answers.const_slots.emplace(slot, answer);
        } else {
          answers.type_slots.emplace(slot, answer);
        }
      }
      inner->adapter_template_args =
          template_call_args(call_callee{.form = callee_form::free_function,
                                         .decl = candidate.decl,
                                         .owner = candidate.owner},
                             param_subst{}, answers)
              .value_or(std::vector<type_id>{});
    }

    // A generic `iter[T]`/`iter_mut[T]` needs its own compiled instance for
    // the reason `try_resolve_into_iterator` documents: nothing in the
    // source names this call.
    if (site != nullptr && is_generic_template(*candidate.decl) &&
        !mentions_template_param(operand)) {
      // Named by the solution, as a written `iter(&b)` names it. Named by
      // the operand, a loop over a `bag[int32]` (`T := int32`) and a call
      // `iter(&outer)` with `T := bag[int32]` were both
      // `iter$bag_int32_`, and one ran the other's body (todo 72).
      auto answers = generic_solution{};
      for (const auto &[slot, answer] : bindings_by_name(bindings)) {
        if (session_.types_.entry(answer).kind ==
            type_kind::const_value_kind) {
          answers.const_slots.emplace(slot, answer);
        } else {
          answers.type_slots.emplace(slot, answer);
        }
      }
      const auto solution = map_solution(
          *candidate.decl, answers, [](type_id type) -> type_id {
            return type;
          });
      if (solution.has_value()) {
        if (const auto *instance = find_or_check_generic_instance(
                *site, *candidate.decl, candidate.owner, candidate.file_id,
                *solution, candidate.decl->name + solution->suffix,
                &solution->type_slots)) {
          inner->adapter_decl = instance;
        }
      }
    }
    return inner;
  }
  // A method of the type's own, `iter(self)` or `iter_mut(mut self)`: what a
  // range and an `option` have.
  const auto accepts = [&](const method_entry &candidate) -> bool {
    return serves_bounds(candidate, operand);
  };
  const auto *method =
      resolve_method(operand, name,
                     from_bound ? method_filter{accepts} : method_filter{})
          .method;
  if (method == nullptr || (!from_bound && !loop_may_call(*method)) ||
      declared_receiver(*method->decl) !=
          (is_mut ? receiver_mode::exclusive : receiver_mode::shared)) {
    return std::nullopt;
  }
  if (site != nullptr && !from_bound) {
    (void)report_rival_extension(*method, operand, site->span);
  }
  auto route = iterator_from_method(*method, operand, site, from_bound);
  if (route.has_value()) {
    route->adapter_borrows = true;
  }
  return route;
}

auto checker::lent_loop(type_id referent, const ast::node *site,
                        bool from_bound)
    -> std::optional<iterator_loop_dispatch> {
  auto lent = try_resolve_iter_borrow(referent, false, site, from_bound);
  if (!lent.has_value() || session_.types_.is_unknown(lent->element_type)) {
    return std::nullopt;
  }
  const auto &yielded = session_.types_.entry(lent->element_type);
  // An iterator that makes its values, as a range's does, lends nothing.
  if (yielded.kind == type_kind::ref_kind) {
    lent->element_type = yielded.result;
    lent->copy_elements = true;
  }
  return lent;
}

auto checker::loop_may_call(const method_entry &method) const -> bool {
  return method.trait_decl != nullptr || method.from_trait != nullptr ||
         sees_function(*method.decl, method.owner->module_name,
                       method.file_id);
}

auto checker::serves_bounds(const method_entry &method, type_id type) const
    -> bool {
  if (method.trait_decl != nullptr || method.from_trait != nullptr) {
    return true;
  }
  const auto is_pub = method.decl->visibility == ast::visibility::pub;
  if (in_standard_library(method.owner->module_name)) {
    return is_pub;
  }
  const auto &entry = session_.types_.entry(type);
  if (entry.decl == nullptr ||
      entry.module_name != method.owner->module_name) {
    return false;
  }
  // A method of a type that its module keeps to itself is as visible as the
  // type.
  return is_pub || (entry.decl->visibility != ast::visibility::pub &&
                    (method.decl->visibility != ast::visibility::file ||
                     entry.decl->visibility == ast::visibility::file));
}

auto checker::report_private_loop_method(const ast::expr &iterable_expr,
                                         type_id iterable) -> bool {
  const auto type = strip_refs(iterable);
  const auto *borrow =
      ast::as<const ast::unary_expr>(ast::without_groups(&iterable_expr));
  auto names = std::vector<std::string_view>{"into_iter", "next"};
  if (session_.types_.entry(iterable).kind == type_kind::ref_kind) {
    names.insert(names.begin(),
                 borrow != nullptr && borrow->op == ast::unary_op::addr_of_mut
                     ? "iter_mut"
                     : "iter");
  }
  for (const auto name : names) {
    const auto *method = resolve_method(type, name).method;
    if (method == nullptr || method->decl->params.empty() ||
        param_name_of(method->decl->params.front()) != "self" ||
        loop_may_call(*method)) {
      continue;
    }
    (void)check_function_visible(
        *method->decl, method->owner->module_name, method->file_id,
        iterable_expr.span,
        std::format("a loop over this calls `{}`, which is not `pub`", name));
    return true;
  }
  return false;
}

/// The `next` or `into_iter` a `for` loop over `type` calls: the one of its
/// impl of the standard `trait`, or, without such an impl, any method of the
/// name that the code may call. Null when several impls give the loop different
/// elements and `wanted` does not say which.
auto checker::loop_method(type_id type, std::string_view trait_name,
                          std::string_view name, type_id wanted,
                          bool from_bound)
    -> const method_entry * {
  const auto *trait = standard_trait(trait_name);
  if (has_impl(type, trait)) {
    return trait_method(type, trait, {wanted}, name);
  }
  const auto entry = session_.types_.entry(type); // copy: may derive below
  if (from_bound) {
    return find_method(entry, name, type,
                       [&](const method_entry &candidate) -> bool {
                         return serves_bounds(candidate, type);
                       });
  }
  const auto *method = find_method(entry, name, type);
  return method != nullptr && loop_may_call(*method) ? method : nullptr;
}

/// Whether a loop over `iterable` takes the elements out of an array that it
/// owns. The elements then go through the array's iterator, which drops those
/// that the loop does not reach. A loop over a borrowed array, or one whose
/// elements copy, counts through the array instead.
auto checker::gives_away_elements(type_id iterable) -> bool {
  const auto owned = session_.types_.strip_refinement(iterable);
  const auto &entry = session_.types_.entry(owned);
  return entry.kind == type_kind::array_kind && !type_is_copy(entry.result);
}

/// Whether `type` is an iterator that is its own collection. A loop calls its
/// `next` directly. One with an impl of `into_iterator` is not: its
/// `into_iter` may do anything.
auto checker::is_own_iterator(type_id type, type_id wanted) -> bool {
  const auto made = find_impl(type, standard_trait("into_iterator"), {wanted});
  return made.has_value() && made->impl->by_rule;
}

/// Resolves a *collection*'s `std.iter.into_iterator[T]` conformance for a
/// `for` loop: finds `into_iter(self) -> I`, resolves `I`, and returns the
/// dispatch for iterating that `I` with the adapter call recorded on it.
///
/// Tried before `try_resolve_iterator`, so a type that is both a
/// collection and an iterator hands back its iterator rather than being
/// consumed — "give me your iterator" is the more specific answer.
///
/// `nullopt` when the type has no usable `into_iter`, or when what it
/// returns is not itself iterable; the caller then falls through to the
/// structural `next` path exactly as before.
auto checker::try_resolve_into_iterator(type_id iterable, const ast::node *site,
                                        type_id wanted, bool from_bound)
    -> std::optional<iterator_loop_dispatch> {
  const auto stripped = strip_refs(iterable);
  const auto &entry = session_.types_.entry(stripped);
  if (entry.decl == nullptr && !gives_away_elements(iterable)) {
    return std::nullopt;
  }
  if (is_own_iterator(stripped, wanted)) {
    return std::nullopt;
  }
  const auto *method =
      loop_method(stripped, "into_iterator", "into_iter", wanted, from_bound);
  if (method == nullptr || method->decl->params.empty() ||
      param_name_of(method->decl->params.front()) != "self") {
    return std::nullopt;
  }
  // The method of an impl for every type comes last, so an iterator is
  // looped over by its own `next`.
  if (method->impl != nullptr && is_blanket_target(method->impl->target) &&
      method->impl->trait != standard_trait("into_iterator") &&
      has_impl(stripped, standard_trait("iterator"))) {
    return std::nullopt;
  }
  if (site != nullptr) {
    (void)report_rival_extension(*method, stripped, site->span);
    note_program_override(*method, stripped, site->span);
  }
  return iterator_from_method(*method, stripped, site, from_bound);
}

auto checker::iterator_from_method(const method_entry &found, type_id stripped,
                                   const ast::node *site, bool from_bound)
    -> std::optional<iterator_loop_dispatch> {
  const auto *method = &found;
  const auto entry = session_.types_.entry(stripped); // copy: may intern below
  // The iterator type, with the impl's parameters solved from the receiver
  // — the same two-step every other generic-impl return type needs.
  auto bindings = param_subst{};
  if (method->block_type_params != nullptr) {
    match_params(method->impl_target_pattern, stripped, bindings);
    solve_impl_value_params(*method, stripped, bindings);
  }
  const auto iter_type =
      substitute_solved(signature_return_type(*method->decl, method->owner,
                                              method->block_type_params),
                        bindings);
  if (session_.types_.is_unknown(iter_type) || iter_type == k_error_type) {
    return std::nullopt;
  }

  // What `into_iter` hands back has to be iterable in its own right, or
  // there is no loop to build. Resolved with the same `site`, so the
  // iterator's `next` instance is compiled here too.
  auto inner =
      try_resolve_iterator(iter_type, site, k_unknown_type, from_bound);
  if (!inner.has_value()) {
    return std::nullopt;
  }

  inner->adapter_decl = method->decl;
  inner->adapter_owner_module = method->owner->module_name;
  inner->adapter_impl_target_type = entry.name;
  inner->adapter_result_type = iter_type;
  inner->adapter_template_args =
      dispatch_template_args(*method, stripped, generic_solution{});

  // An `into_iter` on a generic collection needs its own compiled
  // instance, for the reason `member_instance` documents:
  // nothing in the source names this call, so if the instance is not
  // requested here, lowering finds no such function.
  if (site != nullptr && impl_needs_instance(*method, entry) &&
      !mentions_template_param(stripped)) {
    auto scoped_params = method->fixed_type_params;
    scoped_params.merge(bindings_by_name(bindings));
    auto solution = generic_solution{};
    solution.suffix = std::format("${}", mangle_type_for_instance(stripped));
    carry_impl_value_slots(*method, bindings, solution);
    const auto name =
        method_instance_name(entry.name, method->decl->name, solution.suffix);
    if (const auto *instance = find_or_check_generic_instance(
            *site, *method->decl, method->owner, method->file_id, solution,
            name, &scoped_params, stripped, method->block_type_params)) {
      // The instance's name already carries the receiver, so it is a plain
      // function name rather than a `Type::method` pair to be joined.
      inner->adapter_decl = instance;
      inner->adapter_impl_target_type = "";
    }
  }
  return inner;
}

auto checker::try_resolve_iterator(type_id iterable, const ast::node *site,
                                   type_id wanted, bool from_bound)
    -> std::optional<iterator_loop_dispatch> {
  const auto stripped = strip_refs(iterable);
  const auto &entry = session_.types_.entry(stripped);
  if (entry.decl == nullptr) {
    return std::nullopt;
  }
  const auto *method =
      loop_method(stripped, "iterator", "next", wanted, from_bound);
  if (method == nullptr || method->decl->params.empty() ||
      param_name_of(method->decl->params.front()) != "self") {
    return std::nullopt;
  }
  if (site != nullptr) {
    (void)report_rival_extension(*method, stripped, site->span);
    note_program_override(*method, stripped, site->span);
  }

  // Solved unconditionally, not just when an instance is wanted: an impl
  // parameter reaching the *element* type (`-> option[U]`) leaves the
  // return type written in `U` until the receiver answers it, and an
  // unsubstituted `U` is what `hir::lower_iterator_loop` rejects as "the
  // iterator's item type did not resolve to a concrete type".
  auto bindings = param_subst{};
  if (method->block_type_params != nullptr) {
    match_params(method->impl_target_pattern, stripped, bindings);
    solve_impl_value_params(*method, stripped, bindings);
  }
  const auto ret =
      substitute_solved(signature_return_type(*method->decl, method->owner,
                                              method->block_type_params),
                        bindings);
  const auto &ret_entry = session_.types_.entry(strip_refs(ret));
  if (ret_entry.kind != type_kind::builtin_generic_kind ||
      ret_entry.name != "option" || ret_entry.args.empty()) {
    return std::nullopt;
  }

  auto dispatch =
      iterator_loop_dispatch{.decl = method->decl,
                             .owner_module = method->owner->module_name,
                             .impl_target_type = entry.name,
                             .element_type = ret_entry.args.front()};

  dispatch.template_args =
      dispatch_template_args(*method, stripped, generic_solution{});
  if (site == nullptr || !impl_needs_instance(*method, entry) ||
      mentions_template_param(stripped)) {
    return dispatch;
  }

  // Keyed on the receiver, and named after it, for the reason
  // `member_instance` documents: two impls on two
  // instantiations of one target both claim `next`, and only the
  // receiver's arguments tell them apart.
  auto scoped_params = method->fixed_type_params;
  scoped_params.merge(bindings_by_name(bindings));
  auto solution = generic_solution{};
  solution.suffix = std::format("${}", mangle_type_for_instance(stripped));
  carry_impl_value_slots(*method, bindings, solution);
  const auto name =
      method_instance_name(entry.name, method->decl->name, solution.suffix);
  const auto *instance = find_or_check_generic_instance(
      *site, *method->decl, method->owner, method->file_id, solution, name,
      &scoped_params, stripped, method->block_type_params);
  if (instance == nullptr) {
    return dispatch;
  }
  // The instance's name already carries the receiver, so it is a plain
  // function name rather than a `Type::method` pair to be joined later.
  dispatch.decl = instance;
  dispatch.impl_target_type = "";
  return dispatch;
}

auto checker::element_type_of(type_id iterable, source_span span) -> type_id {
  const auto stripped = strip_refs(iterable);
  // `for i in a..b` yields the bound type. Checked before the kind
  // switch because `range[T]` is an ordinary struct now, and the
  // `struct_kind` arm below would otherwise send it looking for an
  // `into_iterator` impl it does not have.
  if (const auto bound = range_element_type(stripped)) {
    return *bound;
  }
  const auto &entry = session_.types_.entry(stripped);
  switch (entry.kind) {
  case type_kind::array_kind:
    return entry.result;
  case type_kind::builtin_generic_kind:
    if (entry.name == "slice" || entry.name == "slice_mut" ||
        entry.name == "option" || entry.name == "generator") {
      return entry.args.empty() ? k_unknown_type : entry.args[0];
    }
    return k_unknown_type;
  case type_kind::builtin_kind:
    if (entry.name == "str") {
      return session_.types_.builtin("char");
    }
    if (session_.types_.is_numeric(stripped) ||
        session_.types_.is_boolean(stripped)) {
      error_with_help(span,
                      std::format("cannot iterate over a value of type `{}`",
                                  session_.types_.display(stripped)),
                      "not an iterable value",
                      "Iterate over a collection or a range such as `0..10`.");
      return k_error_type;
    }
    return k_unknown_type;
  default:
    // A user type that implements `std.iter.iterator[T]` iterates to `T`
    // (via `it.next() -> option[T]`); anything else has no element type.
    if (const auto iter = try_resolve_iterator(stripped)) {
      return iter->element_type;
    }
    return k_unknown_type;
  }
}

// ==========================================================================
//  Expression dispatch
// ==========================================================================

/// Records `type` as `node`'s resolved type in `session_.node_types_` and
/// returns it unchanged, so a call site can wrap its result in one expression.
auto checker::record_expr_type(const ast::node &node, type_id type) -> type_id {
  session_.node_types_[&node] = type;
  switch (node.kind) {
  case ast::node_kind::field_expr:
  case ast::node_kind::index_expr:
  case ast::node_kind::group_expr:
  case ast::node_kind::unary_expr:
  case ast::node_kind::module_path_expr:
    record_place_origin(static_cast<const ast::expr &>(node));
    break;
  default:
    break;
  }
  // Where this node was checked — see `session_.node_files_`.
  // `file_.file_id_` is the file the checker is standing in, which for a
  // per-call method instance is the method's own file rather than the
  // caller's (`method_entry::file_id`).
  session_.node_files_[&node] = file_.file_id_;
  return type;
}

/// The central expression-typing dispatcher: infers `expr`'s type given an
/// `expected` type (used to disambiguate literals, propagate generic
/// arguments into a lambda, and check tail-expression compatibility),
/// dispatching to the dedicated `infer_*`/`check_*` function for its
/// concrete node kind. Thin wrapper around `infer_expr_impl` that records
/// every visited expression's resolved type into `session_.node_types_`, so
/// this is the one place that needs to — every `infer_*` helper is reached only
/// through here (recursively, for nested expressions too).
auto checker::infer_expr(const ast::expr &expr, type_id expected) -> type_id {
  // A deferred call being re-run (`defer_open_receiver_call`): its
  // receiver and arguments were checked where they were written, in
  // scopes that are gone now, so they answer with what they were found
  // to be then.
  if (const auto replayed = replayed_exprs_.find(&expr);
      replayed != replayed_exprs_.end()) {
    if (!session_.types_.is_unknown(expected) &&
        !operand_to_await(expected, replayed->second).has_value()) {
      solve_leaves(session_.types_.strip_refinement(expected),
                   replayed->second);
    }
    return record_expr_type(expr, settle(replayed->second));
  }
  // A refined `expected` is an *obligation*, not a shape hint. Inference
  // gets the base type, so an expression only ever comes back refined by
  // actually being one (a `positive` parameter read back, a `try_from`
  // unwrapped) — never by having been asked for one. Without this,
  // `needs_positive(0 - 3)` would infer its own argument *as* a `positive`
  // and the narrowing check would find nothing left to prove.
  if (!cache_.static_for_yields_.empty()) {
    note_static_for_loop_read(expr);
  }
  // The node keeps the type as it was found, whose variables later uses may
  // solve. The caller asks what it is now.
  const auto found =
      infer_expr_impl(expr, session_.types_.strip_refinement(expected));
  const auto known = as_known_here(found);
  if (!member_chains_.empty()) {
    const auto subject = strip_refs(settle(known));
    if (member_chains_.contains(subject) && mentions_template_param(subject)) {
      member_chains_.erase(subject);
    }
  }
  if (known != found) {
    types_past_arm_.insert_or_assign(&expr, found);
  }
  return settle(record_expr_type(expr, known));
}

/// Records `expr` against every inline `static for` being checked whose
/// loop binds the name it is rooted at (`static_for_reads::loop_reads`).
auto checker::note_static_for_loop_read(const ast::expr &expr) -> void {
  const auto *root = static_for_read_root(expr);
  if (root == nullptr) {
    return;
  }
  const auto found = find_value_in_scopes(*root);
  if (found.binding == nullptr) {
    return;
  }
  for (const auto &[decl, floor] : cache_.static_for_yields_) {
    if (found.depth == floor) {
      cache_.static_for_reads_[decl].loop_reads.push_back(&expr);
    }
  }
}

/// The name `expr` reads through, when it is a name or a chain of field
/// reads on one (`f`, `f.name`, `p.x.y`); `nullptr` otherwise.
auto checker::static_for_read_root(const ast::expr &expr)
    -> const std::string * {
  const auto *current = &expr;
  while (current->kind == ast::node_kind::field_expr) {
    const auto &field = ast::cast<const ast::field_expr>(*current);
    if (field.object == nullptr) {
      return nullptr;
    }
    current = field.object.get();
  }
  if (current->kind == ast::node_kind::ident_expr) {
    return &ast::cast<const ast::ident_expr>(*current).name;
  }
  if (current->kind == ast::node_kind::module_path_expr) {
    const auto &path = ast::cast<const ast::module_path_expr>(*current);
    return path.segments.empty() ? nullptr : &path.segments.front();
  }
  return nullptr;
}

auto checker::infer_expr_impl(const ast::expr &expr, type_id expected)
    -> type_id {
  if (expr.has_error) {
    return k_unknown_type;
  }

  switch (expr.kind) {
  case ast::node_kind::ident_expr:
    return resolve_ident(ast::cast<const ast::ident_expr>(expr), expected);
  case ast::node_kind::literal_expr:
    return infer_literal(ast::cast<const ast::literal_expr>(expr), expected);
  case ast::node_kind::binary_expr:
    return infer_binary(ast::cast<const ast::binary_expr>(expr), expected);
  case ast::node_kind::unary_expr:
    return infer_unary(ast::cast<const ast::unary_expr>(expr), expected);
  case ast::node_kind::call_expr:
    return infer_call(ast::cast<const ast::call_expr>(expr), expected);
  case ast::node_kind::index_expr:
    if (const auto type = infer_bracketed_function(expr, expected)) {
      return *type;
    }
    return infer_index(ast::cast<const ast::index_expr>(expr));
  case ast::node_kind::type_form_expr:
    error_with_help(expr.span, "this is a type, not a value",
                    "expected a value here",
                    "A type is given in brackets to a generic function, method "
                    "or type. An index is a value.");
    return k_error_type;
  case ast::node_kind::field_expr:
    return infer_field(ast::cast<const ast::field_expr>(expr));
  case ast::node_kind::cast_expr:
    return infer_cast(ast::cast<const ast::cast_expr>(expr));
  case ast::node_kind::try_expr:
    return infer_try(ast::cast<const ast::try_expr>(expr));
  case ast::node_kind::or_else_expr:
    return infer_or_else(ast::cast<const ast::or_else_expr>(expr), expected);
  case ast::node_kind::tuple_expr: {
    const auto &tuple = ast::cast<const ast::tuple_expr>(expr);
    const auto &expected_entry = session_.types_.entry(strip_refs(expected));
    auto elements = std::vector<type_id>{};
    elements.reserve(tuple.elements.size());
    for (size_t i = 0; i < tuple.elements.size(); ++i) {
      const auto element_expected =
          expected_entry.kind == type_kind::tuple_kind &&
                  i < expected_entry.args.size()
              ? expected_entry.args[i]
              : k_unknown_type;
      elements.push_back(
          tuple.elements[i] != nullptr
              ? part_type(infer_expr(*tuple.elements[i], element_expected),
                          element_expected)
              : k_unknown_type);
    }
    return session_.types_.tuple_of(std::move(elements));
  }
  case ast::node_kind::array_expr:
    return infer_array(ast::cast<const ast::array_expr>(expr), expected);
  case ast::node_kind::struct_expr:
    return check_struct_literal(ast::cast<const ast::struct_expr>(expr),
                                expected);
  case ast::node_kind::lambda_expr:
    return infer_lambda(ast::cast<const ast::lambda_expr>(expr), expected);
  case ast::node_kind::match_expr: {
    const auto &match = ast::cast<const ast::match_expr>(expr);
    return check_match(match.subject.get(), match.arms, expected, match.span);
  }
  case ast::node_kind::if_expr:
    return infer_if_expr(ast::cast<const ast::if_expr>(expr), expected);
  case ast::node_kind::for_expr:
    return infer_for_expr(ast::cast<const ast::for_expr>(expr));
  case ast::node_kind::await_expr:
    return infer_await(ast::cast<const ast::await_expr>(expr));
  case ast::node_kind::yield_expr:
    return infer_yield(ast::cast<const ast::yield_expr>(expr));
  case ast::node_kind::async_expr: {
    // An `async:` block is a task on `io`, like an `async def` call, whose
    // result is the block's last expression.
    const auto saved_async = std::exchange(function_.in_async_, true);
    const auto saved_context =
        std::exchange(function_.async_context_, session_.types_.builtin("io"));
    const auto body = check_task_body(expr, expr.span, [&] -> type_id {
      return check_body_nodes(ast::cast<const ast::async_expr>(expr).body,
                              k_unknown_type);
    });
    function_.in_async_ = saved_async;
    function_.async_context_ = saved_context;
    if (body == k_unknown_type || body == k_error_type) {
      return body;
    }
    const auto task = task_of_declared_result(body);
    session_.task_types_[&expr] = task_record{.body = body, .task = task};
    return task;
  }
  case ast::node_kind::par_expr: {
    const auto &par = ast::cast<const ast::par_expr>(expr);
    auto elements = std::vector<type_id>{};
    for (const auto &branch : par.branches) {
      elements.push_back(branch != nullptr ? infer_expr(*branch, k_unknown_type)
                                           : k_unknown_type);
      if (branch != nullptr &&
          !reject_non_task(*branch, elements.back(), "par:")) {
        require_task_args_sendable(*branch);
      }
    }
    return session_.types_.tuple_of(std::move(elements));
  }
  case ast::node_kind::race_expr: {
    const auto &race = ast::cast<const ast::race_expr>(expr);
    auto result = k_unknown_type;
    for (const auto &branch : race.branches) {
      if (branch != nullptr) {
        result = infer_expr(*branch, k_unknown_type);
        if (!reject_non_task(*branch, result, "race:")) {
          require_task_args_sendable(*branch);
        }
      }
    }
    return result;
  }
  case ast::node_kind::crew_expr: {
    const auto &crew = ast::cast<const ast::crew_expr>(expr);
    return check_crew(crew.name, crew.options, crew.body, crew.span);
  }
  case ast::node_kind::on_expr: {
    const auto &on = ast::cast<const ast::on_expr>(expr);
    const auto context = context_of_on_target(on);
    if (on.sender != nullptr) {
      // `on(ctx, task)` runs a task that already exists on `ctx`; awaiting
      // it gives the task's result.
      const auto task = infer_expr(*on.sender, k_unknown_type);
      if (reject_non_task(*on.sender, task, "on(ctx, ...)")) {
        return k_error_type;
      }
      if (!on.body.empty()) {
        error(on.span, "`on(ctx, task)` takes no block",
              "the task is what runs");
      }
      // Every context, `io` included, may run the task on another thread.
      require_task_args_sendable(*on.sender);
      return task;
    }
    const auto saved_context = function_.async_context_;
    function_.async_context_ = context;
    // An expected task type expects the body to give what awaiting it reads.
    const auto body_expected = [&] {
      const auto &want = session_.types_.entry(strip_refs(expected));
      if (want.kind != type_kind::builtin_generic_kind || want.name != "task" ||
          want.args.size() < 2) {
        return k_unknown_type;
      }
      return session_.types_.is_unknown(want.args[1]) ||
                     session_.types_.entry(want.args[1]).name == "never"
                 ? want.args[0]
                 : session_.types_.builtin_generic(
                       "result", {want.args[0], want.args[1]});
    }();
    // The body runs as a task on the context's pool. Every context, `io`
    // included, may run it on another thread.
    const auto body = check_task_body(expr, on.span, [&] -> type_id {
      return check_body_nodes(on.body, body_expected);
    });
    function_.async_context_ = saved_context;
    if (body == k_unknown_type || body == k_error_type) {
      return body;
    }
    // The block is a task, typed like an `async def` call (2026-11-17). Its
    // context is the one `on` returns to, which awaits it: `on` bridges the
    // two, as `on(ctx, task)` does.
    const auto task = task_of_declared_result(body);
    session_.task_types_[&expr] = task_record{.body = body, .task = task};
    if (saved_context == k_unknown_type) {
      return task;
    }
    const auto &made = session_.types_.entry(task);
    return session_.types_.builtin_generic(
        "task", {made.args[0], made.args[1], saved_context});
  }
  case ast::node_kind::block_expr:
    return check_body_nodes(ast::cast<const ast::block_expr>(expr).stmts,
                            expected);
  case ast::node_kind::quote_expr: {
    const auto &quote = ast::cast<const ast::quote_expr>(expr);
    if (comptime_expr_depth_ == 0 && !function_.in_static_def_) {
      error_with_help(
          expr.span, "a quote exists only while the program is compiled",
          "this code runs with the program",
          "Quote inside a `static def`, a `static let` or a splice.");
      return k_error_type;
    }
    // The splices evaluating the quote resolves are code that runs then,
    // here, so they are checked here. A bare type parameter spliced into a
    // type position (`~T`) names a type; it is not a value to check.
    for (const auto *splice :
         comptime::fragment_builder::eager_splices(quote)) {
      const auto *operand =
          splice->kind == ast::node_kind::splice_expr
              ? ast::cast<const ast::splice_expr>(*splice).operand.get()
              : ast::cast<const ast::splice_type>(*splice).operand.get();
      if (operand == nullptr) {
        continue;
      }
      if (const auto *ident = ast::as<const ast::ident_expr>(operand);
          ident != nullptr && splice->kind == ast::node_kind::splice_type &&
          lookup_type_param(ident->name).has_value()) {
        continue;
      }
      infer_expr(*operand, k_unknown_type);
    }
    switch (quote.fragment_kind) {
    case ast::quote_fragment_kind::stmt:
      return session_.types_.builtin("stmt");
    case ast::quote_fragment_kind::def_expr:
      return session_.types_.builtin("def_expr");
    case ast::quote_fragment_kind::type_expr:
      return session_.types_.builtin("type_expr");
    case ast::quote_fragment_kind::expr:
      // A bare name or dotted path (`` `(int32)` ``, `` `(std.foo.bar)` ``)
      // is lexically ambiguous between an expression and a type — the
      // parser classifies it as `expr` since it has no annotation context
      // (see `parser::classify_and_parse_quote_fragment`'s doc comment).
      // When the surrounding context expects `type_expr` and the content
      // reinterprets as a named type, honor that instead of reporting a
      // spurious mismatch — this is the "deferred to the semantic layer"
      // disambiguation the parser punted on.
      if (!session_.types_.is_unknown(expected) &&
          session_.types_.entry(expected).kind == type_kind::builtin_kind &&
          session_.types_.entry(expected).name == "type_expr" &&
          quote.parsed_body != nullptr &&
          reinterpret_as_named_type(*quote.parsed_body) != nullptr) {
        return session_.types_.builtin("type_expr");
      }
      return session_.types_.builtin("expr");
    case ast::quote_fragment_kind::none:
      // `none` means the parser couldn't classify the quoted content
      // (already diagnosed at parse time, or genuinely empty) — fall back
      // to `expr` rather than `unknown` so a downstream annotation
      // mismatch still gets a concrete, if possibly wrong, type to report
      // against instead of silently unifying with everything.
      return session_.types_.builtin("expr");
    }
    return session_.types_.builtin("expr");
  }
  case ast::node_kind::splice_expr: {
    const auto &splice = ast::cast<const ast::splice_expr>(expr);
    if (splice.operand == nullptr) {
      return k_unknown_type;
    }
    const auto operand_type = as_comptime_expr(
        [&] { return infer_expr(*splice.operand, k_unknown_type); });
    require_quote_value(operand_type, splice.operand->span,
                        "a spliced expression");
    // Reification: evaluate the operand at compile time and, if it
    // resolves to a quoted expression, graft that fragment in as this
    // splice's real content — type-checking it here (so `hir::lower` has
    // a `session_.node_types_` entry to look up) and recording the splice ->
    // fragment mapping (`session_.spliced_fragments_`) so lowering can find it.
    // No hygiene pass yet (M5): the fragment is checked directly against
    // whatever scope is active at the splice site.
    const auto fragment_value = comptime_eval_.evaluate(*splice.operand);
    if (fragment_value.is_error()) {
      return k_error_type;
    }
    if (fragment_value.kind != comptime::value_kind::expr_fragment ||
        fragment_value.fragment == nullptr) {
      error_with_help(
          splice.operand->span,
          std::format("a spliced expression must resolve to a quoted "
                      "expression, found {}",
                      quote_fragment_kind_name(fragment_value.kind)),
          "this splice is used in expression position",
          "Only a value quoted as `` `(...)` `` with expression content "
          "can be spliced here; a quoted statement or definition belongs "
          "in statement or item position instead.");
      return k_error_type;
    }
    const auto *fragment_expr =
        ast::as<const ast::expr>(fragment_value.fragment);
    if (fragment_expr == nullptr) {
      return k_error_type;
    }
    const auto fragment_type = infer_expr(*fragment_expr, expected);
    session_.spliced_fragments_[&expr] = fragment_expr;
    return fragment_type;
  }
  case ast::node_kind::static_expr: {
    const auto &inner = ast::cast<const ast::static_expr>(expr);
    return inner.operand != nullptr ? infer_static_expr(inner, expected)
                                    : k_unknown_type;
  }
  case ast::node_kind::module_path_expr:
    return infer_module_path(ast::cast<const ast::module_path_expr>(expr),
                             expected);
  case ast::node_kind::group_expr: {
    const auto &group = ast::cast<const ast::group_expr>(expr);
    return group.inner != nullptr ? infer_expr(*group.inner, expected)
                                  : k_unknown_type;
  }
  case ast::node_kind::interpolated_string_expr:
    return check_interpolated_string(
        ast::cast<const ast::interpolated_string_expr>(expr));
  case ast::node_kind::where_expr: {
    const auto &where = ast::cast<const ast::where_expr>(expr);
    push_scope();
    for (const auto &binding : where.bindings) {
      auto type = k_unknown_type;
      if (binding.value != nullptr) {
        type = infer_expr(*binding.value, k_unknown_type);
      }
      bind_value(binding.name, type, binding_origin::let_binding, binding.span);
    }
    const auto result = where.inner != nullptr
                            ? infer_expr(*where.inner, expected)
                            : k_unknown_type;
    pop_scope();
    return result;
  }
  default:
    return k_unknown_type;
  }
}

/// Types an interpolated string literal (`"{expr :spec}"`,
/// `spec/string-formatting-design.md`): infers each embedded expression's
/// type, resolves the format spec's type char to a required capability
/// (a builtin primitive or a trait), checks the `.precision`-on-integer-
/// style and dynamic-width/precision-must-be-`usize` rules, and records
/// how `hir::lower` should render each segment in
/// `session_.interp_dispatches_`. The whole node always types as `str`.
/// Resolves one interpolation segment's format dispatch once its value
/// type is a concrete, settled type — either immediately (the common
/// case) or later, once a deferred call-result leaf (see
/// `pending_interp_segments_`) has been pinned by `finish_open_results`.
auto checker::finish_interp_segment(const ast::interp_segment &seg,
                                    type_id value_type,
                                    const ast::expr *value_key) -> void {
  if (value_key == nullptr) {
    value_key = seg.value.get();
    // How a `T` formats is each instance's choice — the builtin way for
    // `int32`, `show` for a user type.
    if (mentions_template_param(value_type)) {
      defer_to_instances(
          *seg.value, [this, &seg, value_type](instance_subst &subst) -> void {
            const auto concrete = reveal(substitute_type(value_type, subst));
            if (!mentions_type_param(concrete)) {
              finish_interp_segment(seg, concrete,
                                    clone_of(subst, seg.value.get()));
            }
          });
    }
  }
  // A `string` formats as the `str` it lends.
  if (session_.types_.is_owned_string(strip_refs(value_type))) {
    value_type = session_.types_.builtin("str");
  }
  // The value is read as `value_type`: through its references, and a
  // `string` lent as its `str`.
  if (const auto found = session_.node_types_.find(value_key);
      found != session_.node_types_.end()) {
    record_conversion(*value_key, value_type, reveal(found->second));
  }
  const char type_char = (seg.has_spec && seg.spec.type_char.has_value())
                             ? *seg.spec.type_char
                             : '\0';

  const bool has_precision =
      seg.has_spec &&
      !std::holds_alternative<std::monostate>(seg.spec.precision);
  const bool is_integer_style = type_char == 'd' || type_char == 'x' ||
                                type_char == 'X' || type_char == 'o' ||
                                type_char == 'b';
  if (has_precision && is_integer_style) {
    error_with_help(
        seg.spec.span,
        std::format("`.precision` is not allowed with `{}`", type_char),
        "precision is only meaningful for `s`, `?`, `f`, `e`/`E`, `g`/`G`",
        "for integer styles, use width and zero-padding instead, e.g. "
        "\"{value :04x}\"");
  }

  const auto &value_entry = session_.types_.entry(value_type);
  const bool is_builtin_int = session_.types_.is_integer(value_type);
  const bool is_builtin_float = session_.types_.is_float(value_type);
  const bool is_builtin_str =
      value_entry.kind == type_kind::builtin_kind && value_entry.name == "str";
  const bool is_builtin_bool = session_.types_.is_boolean(value_type);
  const bool is_builtin_char =
      value_entry.kind == type_kind::builtin_kind && value_entry.name == "char";
  const bool is_any_builtin = is_builtin_int || is_builtin_float ||
                              is_builtin_str || is_builtin_bool ||
                              is_builtin_char;

  auto dispatch = interp_dispatch{};
  dispatch.type_char = type_char;
  dispatch.value_type = value_type;

  const auto try_trait_dispatch =
      [&](std::string_view trait_name,
          interp_dispatch::kind_t builtin_kind_fallback,
          bool builtin_allowed) -> bool {
    if (builtin_allowed) {
      dispatch.kind = builtin_kind_fallback;
      return true;
    }
    // Formatting means the standard trait, not a module's own trait of the
    // same name.
    const auto *trait = standard_trait(trait_name);
    // A value whose type a bound is on formats as its bounds
    // allow (phase 9): through the trait if `T` has it, or the builtin way
    // if every type `T` can be here is a builtin that formats so.
    if (is_rigid_param(value_type) || decided_by_bound(value_type, trait)) {
      const auto facts = facts_of(value_type);
      if (const auto fact = std::ranges::find_if(
              facts,
              [&](const type_fact &candidate) -> bool {
                return trait != nullptr && candidate.trait == trait;
              });
          fact != facts.end()) {
        dispatch.kind = interp_dispatch::kind_t::trait_method;
        // The template calls the trait's method through the bound.
        if (auto bound = bound_method_call(value_type, *fact, trait_name,
                                           seg.value.get())) {
          dispatch.decl = bound->decl;
          dispatch.owner_module = bound->owner_module;
          dispatch.bound = std::move(bound->bound);
        }
        return true;
      }
      const auto radix =
          builtin_kind_fallback == interp_dispatch::kind_t::builtin_radix;
      if (domain_all(value_type, [&](type_id m) -> bool {
            return radix ? session_.types_.is_integer(m)
                         : session_.types_.entry(m).kind ==
                               type_kind::builtin_kind;
          })) {
        dispatch.kind = builtin_kind_fallback;
        return true;
      }
      return false;
    }
    if (!has_impl(value_type, trait)) {
      return false;
    }
    dispatch.kind = interp_dispatch::kind_t::trait_method;
    dispatch.impl_target_type = value_entry.name;
    if (const auto *method = trait_method(value_type, trait, {}, trait_name);
        method != nullptr) {
      dispatch.decl = method->decl;
      dispatch.owner_module = method->owner->module_name;
      // A method reached through an impl over a generic target only
      // exists once compiled for this receiver. Record the instance, and
      // clear `impl_target_type` so `hir::lower` uses the instance's own
      // mangled name rather than composing `wrap::show`, which is the
      // template and is never emitted.
      if (const auto *instance = instantiate_impl_method_for(
              *seg.value, *method, value_entry, value_type)) {
        dispatch.decl = instance;
        dispatch.impl_target_type.clear();
      } else {
        dispatch.template_args =
            dispatch_template_args(*method, value_type, generic_solution{});
      }
    }
    return true;
  };

  // What `value_type` actually supports — used only for the diagnostic
  // below when the requested style isn't one of them, so the message
  // never has to guess: builtins get a fixed description per category,
  // a user type gets a list of the capability traits it really
  // implements (empty if none, meaning only `impl show for T` etc. can
  // fix this).
  auto describe_supported = [&]() -> std::string {
    if (is_builtin_int) {
      return "the default/`s` style (`show`), `?` (`debug`), `d`, "
             "`x`/`X`, `o`, `b`, and `c`";
    }
    if (is_builtin_float) {
      return "the default/`s` style (`show`), `?` (`debug`), `e`/`E`, "
             "`f`, and `g`/`G`";
    }
    if (is_builtin_char) {
      return "the default/`s` style (`show`), `?` (`debug`), and `c`";
    }
    if (is_builtin_str || is_builtin_bool) {
      return "the default/`s` style (`show`) and `?` (`debug`)";
    }
    auto styles = std::vector<std::string>{};
    for (const auto &[trait_name, label] :
         {std::pair{"show", "the default/`s` style (`show`)"},
          std::pair{"debug", "`?` (`debug`)"},
          std::pair{"hex", "`x`/`X` (`hex`)"},
          std::pair{"octal", "`o` (`octal`)"},
          std::pair{"binary", "`b` (`binary`)"}}) {
      if (const auto *trait = standard_trait(trait_name);
          has_impl(value_type, trait)) {
        styles.emplace_back(label);
      }
    }
    if (styles.empty()) {
      return "no format styles yet";
    }
    auto out = std::string{};
    for (size_t i = 0; i < styles.size(); ++i) {
      if (i > 0) {
        out += ", ";
      }
      out += styles[i];
    }
    return out;
  };

  auto ok = false;
  std::string trait_hint;
  switch (type_char) {
  case '\0':
  case 's':
    ok = try_trait_dispatch("show", interp_dispatch::kind_t::builtin_show,
                            is_any_builtin);
    trait_hint = "show";
    break;
  case '?':
    ok = try_trait_dispatch("debug", interp_dispatch::kind_t::builtin_debug,
                            is_any_builtin);
    trait_hint = "debug";
    break;
  case 'x':
  case 'X':
    ok = try_trait_dispatch("hex", interp_dispatch::kind_t::builtin_radix,
                            is_builtin_int);
    trait_hint = "hex";
    break;
  case 'o':
    ok = try_trait_dispatch("octal", interp_dispatch::kind_t::builtin_radix,
                            is_builtin_int);
    trait_hint = "octal";
    break;
  case 'b':
    ok = try_trait_dispatch("binary", interp_dispatch::kind_t::builtin_radix,
                            is_builtin_int);
    trait_hint = "binary";
    break;
  case 'd':
    ok = is_builtin_int;
    dispatch.kind = interp_dispatch::kind_t::builtin_radix;
    break;
  case 'e':
  case 'E':
  case 'f':
  case 'g':
  case 'G':
    ok = is_builtin_float;
    dispatch.kind = interp_dispatch::kind_t::builtin_float;
    break;
  case 'c':
    ok = is_builtin_int;
    dispatch.kind = interp_dispatch::kind_t::builtin_char;
    break;
  default:
    break;
  }

  if (!ok) {
    auto diag = diagnostic(
        diagnostic_level::error,
        std::format("`{}` does not support {} formatting",
                    session_.types_.display(value_type),
                    type_char == '\0' ? "the requested"
                                      : std::string(1, type_char)),
        file_.file_id_);
    diag.with_label(seg.value->span,
                    std::format("`{}` does not implement a required trait",
                                session_.types_.display(value_type)));
    const auto *wanted =
        trait_hint.empty() ? nullptr : standard_trait(trait_hint);
    if (const auto *other = wanted == nullptr
                                ? nullptr
                                : same_name_impl_trait(value_type, *wanted)) {
      diag.with_note(same_name_trait_note(*other, "interpolation"));
    }
    diag.with_help(
        promise_help(value_type, trait_hint.empty() ? "show" : trait_hint)
            .value_or(std::format(
                "`{}` supports {} — implement `{} for {}` yourself "
                "if you want this style to mean something specific",
                session_.types_.display(value_type), describe_supported(),
                trait_hint.empty() ? "show" : trait_hint,
                session_.types_.display(value_type))));
    emit_diag(diag);
    mark_error();
    return;
  }

  if (dispatch.kind == interp_dispatch::kind_t::trait_method) {
    record_operand_lending(*value_key, value_type);
  }
  if (only_bounds_say(value_type) && mentions_existential(value_type)) {
    with_revealed(value_type, [this, &seg, value_key](type_id hidden) -> void {
      finish_interp_segment(
          seg, hidden, value_key == seg.value.get() ? nullptr : value_key);
    });
    return;
  }
  name_interp_helper(dispatch);
  session_.interp_dispatches_[value_key] = dispatch;
}

auto checker::name_interp_helper(interp_dispatch &dispatch) -> void {
  const auto *fmt_module = index_.find_module("std.fmt");
  if (fmt_module == nullptr) {
    return;
  }
  using kind = interp_dispatch::kind_t;
  using arg = interp_argument::kind_t;
  auto &types = session_.types_;
  const auto value_type = dispatch.value_type;
  const auto stripped = types.strip_refinement(value_type);
  const auto &entry = types.entry(stripped);
  const auto is_builtin = entry.kind == type_kind::builtin_kind;
  const auto is_signed = entry.name.starts_with("int") || entry.name == "isize";
  const auto is_wide =
      is_builtin && (entry.name == "int128" || entry.name == "uint128");
  const auto c = dispatch.type_char;
  const auto prefix = c == 'o'                ? "0o"
                      : c == 'b'              ? "0b"
                      : c == 'x' || c == 'X' ? "0x"
                                              : "";
  const auto value = [&](type_id as) -> interp_argument {
    return interp_argument{.kind = arg::value, .type = as};
  };
  const auto text = [](std::string written) -> interp_argument {
    return interp_argument{.kind = arg::text, .text = std::move(written)};
  };
  const auto flag = [](bool on) -> interp_argument {
    return interp_argument{.kind = arg::boolean, .flag = on};
  };
  // An integer `value` widened to the 64-bit helper's parameter.
  const auto widened = [&]() -> type_id {
    return types.builtin(is_signed ? "int64" : "uint64");
  };
  auto helper = std::string{};
  auto args = std::vector<interp_argument>{};
  switch (dispatch.kind) {
  case kind::trait_method:
    if (c == 'x' || c == 'X' || c == 'o' || c == 'b') {
      helper = "pad_integral";
      args.push_back(flag(false));
      args.push_back(text(prefix));
    } else {
      helper = "pad_str";
    }
    args.push_back(interp_argument{.kind = arg::rendered});
    break;
  case kind::builtin_show:
  case kind::builtin_debug:
    if (is_builtin && entry.name == "str") {
      helper = dispatch.kind == kind::builtin_debug ? "fmt_debug_str"
                                                    : "fmt_show_str";
      args.push_back(value(value_type));
    } else if (types.is_boolean(stripped)) {
      helper = "fmt_show_bool";
      args.push_back(value(value_type));
    } else if (is_builtin && entry.name == "char") {
      helper = "fmt_show_char";
      args.push_back(value(value_type));
    } else if (is_wide) {
      helper = is_signed ? "fmt_show_i128" : "fmt_show_u128";
      args.push_back(value(value_type));
    } else if (types.is_integer(stripped)) {
      helper = is_signed ? "fmt_show_i64" : "fmt_show_u64";
      args.push_back(value(widened()));
    } else if (types.is_float(stripped)) {
      helper = "fmt_float_general";
      args.push_back(value(types.builtin("float64")));
      args.push_back(interp_argument{
          .kind = arg::integer, .type = usize_type(), .number = 6});
    }
    break;
  case kind::builtin_radix:
    if (!types.is_integer(stripped)) {
      break;
    }
    helper = is_wide ? (is_signed ? "fmt_radix_i128" : "fmt_radix_u128")
                     : (is_signed ? "fmt_radix_i64" : "fmt_radix_u64");
    args.push_back(value(is_wide ? value_type : widened()));
    args.push_back(interp_argument{.kind = arg::integer,
                                   .type = types.builtin("uint8"),
                                   .number = c == 'o'   ? 8U
                                             : c == 'b' ? 2U
                                             : c == 'x' || c == 'X'
                                                 ? 16U
                                                 : 10U});
    args.push_back(flag(c == 'X'));
    args.push_back(text(prefix));
    break;
  case kind::builtin_float:
    if (!types.is_float(stripped)) {
      break;
    }
    args.push_back(value(types.builtin("float64")));
    args.push_back(interp_argument{.kind = arg::precision, .number = 6});
    if (c == 'e' || c == 'E') {
      helper = "fmt_float_sci";
      args.push_back(flag(c == 'E'));
    } else {
      helper = c == 'g' || c == 'G' ? "fmt_float_general" : "fmt_float_fixed";
    }
    break;
  case kind::builtin_char:
    if (!types.is_integer(stripped)) {
      break;
    }
    helper = "fmt_char_codepoint";
    args.push_back(value(types.builtin("uint32")));
    break;
  }
  const auto found = helper.empty() ? fmt_module->functions.end()
                                    : fmt_module->functions.find(helper);
  if (found == fmt_module->functions.end() || found->second.decl == nullptr) {
    return;
  }
  args.push_back(interp_argument{.kind = arg::spec});
  dispatch.helper = resolved_callee{.decl = found->second.decl,
                                    .owner_module = "std.fmt",
                                    .impl_target_type = {},
                                    .receiver = nullptr,
                                    .trait = nullptr};
  dispatch.helper_args = std::move(args);
}

/// Retries dispatch for every segment `check_interpolated_string` deferred.
/// Must run after `finish_open_results` has had a chance to pin each
/// segment's leaf — called right after it, both places `flush_deferred`
/// calls it. A leaf still open here (nothing ever solved it) is left
/// queued rather than dropped, so a later `flush_deferred` pass — e.g. the
/// whole-run one after every file's own — still gets a chance at it.
auto checker::finish_pending_interp_segments() -> void {
  auto pending = std::vector<pending_interp_segment>{};
  pending.swap(pending_interp_segments_);
  for (auto &item : pending) {
    const auto value_type = strip_refs(settle(item.leaf));
    if (mentions_type_var(value_type)) {
      pending_interp_segments_.push_back(std::move(item));
      continue;
    }
    if (session_.types_.is_unknown(value_type)) {
      continue;
    }
    const auto held = held_scope{*this, item.held};
    const auto saved_file = std::exchange(file_.file_id_, item.file);
    const auto *saved_module = std::exchange(file_.module_, item.module);
    const auto *saved_template =
        std::exchange(function_.current_template_, item.current_template);
    auto saved_facts =
        std::exchange(scoped_facts_, std::move(item.scoped_facts));
    auto saved_domains =
        std::exchange(scoped_domains_, std::move(item.scoped_domains));
    auto saved_sites =
        std::exchange(session_.instantiation_sites_, std::move(item.sites));
    finish_interp_segment(*item.seg, value_type);
    session_.instantiation_sites_ = std::move(saved_sites);
    scoped_domains_ = std::move(saved_domains);
    scoped_facts_ = std::move(saved_facts);
    function_.current_template_ = saved_template;
    file_.module_ = saved_module;
    file_.file_id_ = saved_file;
  }
}

/// Rejects a `"{x}"` segment whose value is a reference type
/// (spec/todo.md item 28): formatting `&T` would print the reference's
/// address, not the value it points to, which is never what a user wants
/// out of string interpolation. Suggests `*x` instead.
auto checker::reject_interpolated_reference(const ast::expr &value,
                                            type_id ref_type) -> void {
  auto diag = diagnostic(diagnostic_level::error,
                         std::format("cannot interpolate a reference (`{}`)",
                                     session_.types_.display(ref_type)),
                         file_.file_id_);
  diag.with_label(value.span,
                  "this is a reference, not the value it points to");
  diag.with_help(
      "interpolating a reference would print its address, not the value "
      "it lends — dereference it first with `*`.");
  diag.with_fix("dereference with `*`",
                source_span{.start = value.span.start, .end = value.span.start},
                "*");
  emit_diag(diag);
  mark_error();
}

auto checker::check_interpolated_string(
    const ast::interpolated_string_expr &node) -> type_id {
  const auto usize_type = session_.types_.builtin("usize");

  const auto check_dynamic_size =
      [&](const std::variant<std::monostate, size_t, ast::ptr<ast::expr>> &slot)
      -> void {
    const auto *dynamic_expr = std::get_if<ast::ptr<ast::expr>>(&slot);
    if (dynamic_expr == nullptr || *dynamic_expr == nullptr) {
      return;
    }
    const auto found = infer_expr(**dynamic_expr, usize_type);
    if (!session_.types_.is_unknown(found) &&
        !session_.types_.compatible(usize_type, found)) {
      error((*dynamic_expr)->span,
            std::format("format width must be `usize`, found `{}`",
                        session_.types_.display(found)),
            "expected usize here");
    }
  };

  for (const auto &seg : node.segments) {
    if (seg.is_literal || seg.value == nullptr) {
      continue;
    }
    // Not a point of demand. The capability check needs a type, but it
    // can wait for one: an open segment is queued below and retried once
    // the leaves settle, so `println("{a}")` followed by
    // `let c: int64 = a` formats an `int64` (phase 11, defect 2).
    const auto settled_type = settle(infer_expr(*seg.value, k_unknown_type));

    if (session_.types_.entry(settled_type).kind == type_kind::ref_kind) {
      // A reference's runtime representation is an address; interpolating
      // it directly would format that address instead of the value it
      // points to (spec/todo.md item 28). Reject rather than silently
      // stripping the reference and formatting the referent's type as if
      // it were the value in hand.
      reject_interpolated_reference(*seg.value, settled_type);
      continue;
    }

    const auto value_type = strip_refs(settled_type);

    if (seg.has_spec) {
      check_dynamic_size(seg.spec.width);
      check_dynamic_size(seg.spec.precision);
    }

    if (mentions_type_var(value_type)) {
      // Real, but not solvable yet — e.g. an implicit/explicit generic
      // whose instance body hasn't been checked. `finish_open_results`
      // (inside `flush_deferred`) pins leaves like this later; come back
      // then instead of reporting "unknown" against a type that is really
      // just not ready.
      if (seg.has_spec) {
        note_probe_unbounded(value_type);
      } else {
        note_probe_use(value_type, standard_trait("show"), "interpolation",
                       seg.value->span);
      }
      pending_interp_segments_.push_back(pending_interp_segment{
          .seg = &seg,
          .leaf = value_type,
          .probe = held_.probing,
          .held = held_.id,
          .file = file_.file_id_,
          .module = file_.module_,
          .current_template = function_.current_template_,
          .scoped_facts = scoped_facts_,
          .scoped_domains = scoped_domains_,
          .sites = session_.instantiation_sites_});
      continue;
    }

    if (session_.types_.is_unknown(value_type)) {
      continue;
    }

    finish_interp_segment(seg, value_type);
  }

  // The text is built at run time, so it is owned (ch. 7).
  return owned_string_type();
}

/// Types an array literal, either the explicit-list form `[a, b, c]` or
/// the fill form `[val; count]`. The expected type (an `array[T, n]` or a
/// `list[T]`/`slice[T]`) determines the element type and result container;
/// with no useful expectation, an explicit list defaults to `list[T]` with
/// `T` inferred from its first element, checking the rest against it.
/// The constant length of a `[value; n]` fill literal, when `n` is one.
/// `nullopt` inside a template, where `n` is still a symbol — the same
/// answer `infer_array`'s own fill branch arrives at, and for the same
/// reason.
auto checker::fill_count_of(const ast::array_expr &array)
    -> std::optional<uint64_t> {
  if (array.fill_count == nullptr) {
    return std::nullopt;
  }
  if (array.fill_count->kind == ast::node_kind::literal_expr) {
    const auto &lit = ast::cast<const ast::literal_expr>(*array.fill_count);
    if (lit.lit_kind == token_kind::int_lit) {
      return parse_integer_literal(lit.value);
    }
  }
  if (const auto folded = fixed_value_argument(*array.fill_count);
      folded.has_value() && *folded >= 0) {
    return static_cast<uint64_t>(*folded);
  }
  return std::nullopt;
}

/// `target`'s `from_array`, whichever element types it has impls for.
auto checker::from_array_method(type_id target) -> const method_entry * {
  return trait_method(target, standard_trait("from_array"), {}, "from_array");
}

/// Compiles the `from_array` instance this literal needs and points the
/// recorded conversion at it.
///
/// Nothing in the source names this call — the literal is the whole
/// syntax — so if the instance is not requested here, lowering finds only
/// the uncompiled template and both backends report "could not be resolved
/// to a function in this compiled module". The same reason
/// `try_resolve_iterator` requests its `next` instance from the loop.
auto checker::instantiate_from_array_for(const ast::array_expr &array,
                                         type_id target, uint64_t length)
    -> void {
  // A target still holding a leaf — the second `[2]` in `[[1], [2]]`, whose
  // expected type is the first element's `list[?a]` — would name an
  // instance of `list[?a]`, compiled with no concrete element type. Wait
  // for the leaf, the same way an open `new`/`push` dispatch does.
  if (mentions_type_var(target)) {
    defer_method_call("from_array", target, std::vector<type_id>{},
                      [this, &array, length](type_id settled) -> void {
                        instantiate_from_array_for(array, settled, length);
                      });
    return;
  }
  if (mentions_template_param(target)) {
    record_template_from_array(array, target, length);
    defer_to_instances(
        array, [this, &array, target, length](instance_subst &subst) -> void {
          instantiate_from_array_for(*clone_of(subst, &array),
                                     substitute_type(target, subst), length);
        });
    return;
  }
  const auto conversion = session_.array_literal_conversions_.find(&array);
  if (conversion == session_.array_literal_conversions_.end()) {
    return;
  }
  const auto &entry = session_.types_.entry(target);
  const auto *method = from_array_method(target);
  if (method == nullptr || method->decl->type_params.empty()) {
    return;
  }
  const auto &length_param = method->decl->type_params.front();
  if (!length_param.is_value_param) {
    return;
  }

  auto solution = generic_solution{};
  bind_generic_constant(solution, length_param, session_.types_.usize_type(),
                        static_cast<int64_t>(length));
  auto bindings = param_subst{};
  if (method->block_type_params != nullptr) {
    match_params(method->impl_target_pattern, target, bindings);
    solve_impl_value_params(*method, target, bindings);
  }
  auto scoped_params = method->fixed_type_params;
  scoped_params.merge(bindings_by_name(bindings));
  carry_impl_value_slots(*method, bindings, solution);
  // The receiver goes in the name as well as the length. Without it
  // `vector[int32]` and `vector[int64]` both want `vector::from_array$3`
  // and share one instance — whichever was compiled first, read at the
  // other's element width. That is a silent wrong-value bug, not a link
  // failure, which is why this name is the same shape every other
  // impl-method instance uses.
  solution.suffix += std::format("${}", mangle_type_for_instance(target));
  const auto name =
      method_instance_name(entry.name, method->decl->name, solution.suffix);
  const auto *instance = find_or_check_generic_instance(
      array, *method->decl, method->owner, method->file_id, solution, name,
      &scoped_params, target, method->block_type_params);
  if (instance == nullptr) {
    return;
  }
  // The instance's name already carries its length, so it is a plain
  // function name rather than a `Type::method` pair to be joined.
  conversion->second.callee.decl = instance;
  conversion->second.callee.impl_target_type = "";
}

/// In a template, the arguments of a list literal's call to its target's
/// `from_array` template: the target's block arguments, then the literal's
/// length.
auto checker::record_template_from_array(const ast::array_expr &array,
                                         type_id target, uint64_t length)
    -> void {
  const auto conversion = session_.array_literal_conversions_.find(&array);
  if (conversion == session_.array_literal_conversions_.end()) {
    return;
  }
  const auto *method = from_array_method(target);
  if (method == nullptr || method->decl != conversion->second.callee.decl ||
      method->decl->type_params.empty() ||
      !method->decl->type_params.front().is_value_param) {
    return;
  }
  auto own = generic_solution{};
  bind_generic_constant(own, method->decl->type_params.front(),
                        session_.types_.usize_type(),
                        static_cast<int64_t>(length));
  conversion->second.callee.template_args =
      dispatch_template_args(*method, target, own);
}

/// If `target` is a user type implementing `std.traits.from_array`,
/// records the constructor this literal should be handed to
/// (`session_.array_literal_conversions_[&array].callee`, `.array_type` left
/// for the caller to fill in once the literal's own length is known) and
/// answers the element type the literal's elements must have. Pure
/// resolution — does not itself infer the elements, so a caller that has
/// already inferred them (the no-expectation default-`list` path,
/// `infer_array` below) can call this without re-inferring.
auto checker::resolve_array_literal_conversion(const ast::array_expr &array,
                                               type_id &target)
    -> std::optional<type_id> {
  const auto entry =
      session_.types_.entry(target); // copy: leaves are minted below
  if (entry.kind != type_kind::struct_kind &&
      entry.kind != type_kind::sum_kind &&
      entry.kind != type_kind::opaque_kind) {
    return std::nullopt;
  }
  const auto *method = from_array_method(target);
  if (method == nullptr) {
    return std::nullopt;
  }
  // The element type is the impl's `T`, recovered from its target pattern
  // the same way every other generic-impl question is answered here.
  auto bindings = param_subst{};
  if (method->block_type_params != nullptr) {
    match_params(method->impl_target_pattern, target, bindings);
    fill_target_holes(array, *method, bindings, target);
  }
  // `block_type_params` passed so the impl block's `T` resolves to the
  // parameter rather than to `unknown` — `substitute_solved` can bind a
  // type parameter but has nothing to bind an unknown to. Without it the
  // element type comes back abstract and the *caller* builds the literal
  // at an 8-byte stride while the callee reads it at the real width: a
  // silent wrong-value bug, which is exactly why this path is covered by
  // an exact-output test at two element widths.
  const auto params = signature_params(*method->decl, method->owner, false,
                                       method->block_type_params);
  if (params.empty()) {
    return std::nullopt;
  }
  const auto &array_param = session_.types_.entry(
      strip_refs(substitute_solved(params.front().type, bindings)));
  if (array_param.kind != type_kind::array_kind) {
    return std::nullopt;
  }
  session_.array_literal_conversions_[&array] = array_literal_conversion{
      .callee = resolved_callee{.decl = method->decl,
                                .owner_module = method->owner->module_name,
                                .impl_target_type = std::string(entry.name)},
      // Filled in by the caller once the literal's own length is known.
      .array_type = k_unknown_type};
  return array_param.result;
}

/// Gives each impl parameter the target left open its own leaf, and
/// rewrites `target` to carry them.
///
/// A target with a hole is a generic callee's `xs: list[T]` with `T` not
/// yet solved: the argument check opens it to `list[?]`. Read as it was,
/// the element type came back as the impl's own `T`, and every element of
/// `first([5, 6])` was refused as "expected `T`, found `int32`". With a
/// leaf, the elements say what the list holds, and the call solves its
/// `T` from the `list[?a]` the literal answers with — the same path
/// `let xs = [5, 6]; first(xs)` already took.
auto checker::fill_target_holes(const ast::array_expr &array,
                                const method_entry &method,
                                param_subst &bindings, type_id &target)
    -> void {
  auto filled = false;
  for (const auto &param : *method.block_type_params) {
    if (param.is_value_param || param.name.empty()) {
      continue;
    }
    const auto id = param_id(param);
    const auto it = bindings.find(id);
    if (it != bindings.end() && it->second != k_unknown_type) {
      continue;
    }
    const auto leaf = leaf_ctxt_.fresh_type(
        "the element type of this list literal",
        source_location{.file_id = file_.file_id_, .span = array.span});
    bindings.insert_or_assign(id, leaf);
    filled = true;
    // Elements always solve the leaf; an empty `[]` (`count([])`) may
    // leave it open, and the literal that minted it is where to say so.
    if (array.elements.empty() && array.fill_value == nullptr) {
      pending_leaf_literals_.push_back(
          pending_leaf_literal{.literal = &array,
                               .element = leaf,
                               .span = array.span,
                               .file = file_.file_id_,
                               .module = file_.module_,
                               .current_template = function_.current_template_,
                               .held = held_.id,
                               .report_only = true});
    }
  }
  if (filled) {
    target = substitute_solved(method.impl_target_pattern, bindings);
  }
}

/// If `expected` is a user type implementing `std.traits.from_array`,
/// infers the literal's elements against it and records the conversion.
///
/// This is what makes `[1, 2, 3]` reach a collection other than `list[T]`.
/// The literal keeps its
/// `array[T, n]` shape all the way through lowering; the only change is
/// the call wrapped around it.
///
/// `target` is the collection the literal answers with: `expected` without
/// its references, and with any hole filled (`fill_target_holes`).
auto checker::try_wire_from_array(const ast::array_expr &array,
                                  type_id expected, type_id &target)
    -> std::optional<type_id> {
  target = strip_refs(expected);
  return resolve_array_literal_conversion(array, target);
}

/// The real `list[T]` (`std.list`, prelude-re-exported) instantiated at
/// `element` — what an unannotated `[1, 2, 3]` or `[0; 4]` literal answers
/// with (the "one rule": no expectation means `list`, for every literal
/// spelling). `list` is an ordinary generic user type, so this is exactly
/// `find_prelude_type`/`instantiate_user_type`'s path, just with the
/// element type already in hand as a `type_id` rather than an AST node —
/// `make_user_type` is the one piece of that path that takes arguments
/// directly.
auto checker::resolve_list_type(type_id element) -> type_id {
  const auto found = find_prelude_type("list");
  if (!found.has_value()) {
    return k_unknown_type;
  }
  return make_user_type(*found->first, found->second, {element});
}

/// The real `range[T]` (`std.traits`, prelude-re-exported) instantiated at
/// `element` — what `a..b` evaluates to. An ordinary struct for the same
/// reason `list` is: `impl index[range[usize]]` receives one as a value
/// and reads `.start`/`.end`, which a desugared-away builtin could not
/// provide.
///
/// A session with no stdlib (most unit tests) falls back to the interned
/// builtin shape. Nothing there can index by range or read `.start` — the
/// two things that need a real value — but `for i in a..b` and
/// range-indexing an `array`/`slice`/`str` lower the bounds directly and
/// never touch the type, so those keep working exactly as they did.
///
/// `a..=b` is a `closed_range[T]`, and `a..` a `range_from[T]`.
auto checker::resolve_range_type(type_id element,
                                 const ast::binary_expr &written) -> type_id {
  const auto *const name =
      written.rhs == nullptr                            ? "range_from"
      : written.op == ast::binary_op::range_inclusive ? "closed_range"
                                                        : "range";
  const auto found = find_prelude_type(name);
  if (!found.has_value()) {
    return session_.types_.builtin_generic(name, {element});
  }
  return make_user_type(*found->first, found->second, {element});
}

auto checker::is_range_entry(const type_entry &entry) const -> bool {
  static constexpr auto k_ranges =
      std::array<std::string_view, 3>{"range", "closed_range", "range_from"};
  if (entry.args.size() != 1 || !std::ranges::contains(k_ranges, entry.name)) {
    return false;
  }
  if (entry.decl == nullptr) {
    return entry.kind == type_kind::builtin_generic_kind;
  }
  const auto *home = index_.find_module("std.traits");
  if (home == nullptr) {
    return false;
  }
  const auto found = home->types.find(entry.name);
  return found != home->types.end() && found->second.decl == entry.decl;
}

/// The `T` of a `range[T]`, `closed_range[T]` or `range_from[T]`, or nothing
/// for any other type.
auto checker::range_element_type(type_id type) -> std::optional<type_id> {
  const auto &entry = session_.types_.entry(strip_refs(type));
  return is_range_entry(entry) ? std::optional{entry.args.front()}
                               : std::nullopt;
}

auto checker::is_range_type(type_id type) -> bool {
  return range_element_type(type).has_value();
}

/// Resolves a `for ... => yield` comprehension's `list[T]::new`/
/// `list[T]::push` calls into `session_.comprehension_dispatches_`
/// (`hir::lower_for_expr` builds the actual calls from it). Mirrors
/// `resolve_own_drop`'s `find_method`/`instantiate_impl_method_for`
/// pattern — the same shape whether the method takes `self` (`push`) or
/// not (the static `new`).
auto checker::resolve_comprehension_dispatch(const ast::for_expr &expr,
                                             type_id list_type) -> void {
  record_new_push_dispatch(expr, list_type, session_.comprehension_dispatches_);
}

/// Resolves (and instantiates) the `new`/`push` pair for `list_type`,
/// attributing the instantiation to `site`. Shared by the two desugarings
/// that build a list by repeated appending with nothing in the source
/// naming either call: a `for ... => yield` comprehension, and a `[v; n]`
/// fill whose count is only known at runtime.
auto checker::resolve_new_push_dispatch(const ast::node &site,
                                        type_id list_type)
    -> std::optional<comprehension_dispatch> {
  const auto &entry = session_.types_.entry(list_type);
  const auto *new_method = find_method(entry, "new", list_type);
  const auto *push_method = find_method(entry, "push", list_type);
  if (new_method == nullptr || push_method == nullptr) {
    return std::nullopt;
  }
  if (mentions_template_param(list_type)) {
    // A template calls the list's own `new` and `push` at its arguments
    // (`list[T]`); each instance's replay names its instances.
    if (function_.current_template_ == nullptr) {
      return std::nullopt;
    }
    auto dispatch = comprehension_dispatch{.new_callee = {},
                                           .push_callee = {},
                                           .list_type = list_type};
    for (const auto &[method, into] :
         {std::pair{new_method, &dispatch.new_callee},
          std::pair{push_method, &dispatch.push_callee}}) {
      auto args = dispatch_template_args(*method, list_type, generic_solution{});
      if (args.empty()) {
        return std::nullopt;
      }
      *into = resolved_callee{.decl = method->decl,
                              .owner_module = method->owner->module_name,
                              .impl_target_type = entry.name,
                              .receiver = nullptr,
                              .trait = method->trait_decl,
                              .template_args = std::move(args)};
    }
    return dispatch;
  }
  const auto build_callee = [&](const method_entry &method) -> resolved_callee {
    const auto *instance =
        instantiate_impl_method_for(site, method, entry, list_type);
    return resolved_callee{.decl = instance != nullptr ? instance : method.decl,
                           .owner_module = method.owner->module_name,
                           .impl_target_type =
                               instance != nullptr ? "" : entry.name};
  };
  return comprehension_dispatch{.new_callee = build_callee(*new_method),
                                .push_callee = build_callee(*push_method),
                                .list_type = list_type};
}

auto checker::note_untyped_literal(std::string_view name,
                                   const ast::expr *initializer,
                                   bool annotated) -> void {
  if (annotated || initializer == nullptr || function_.scopes_.empty() ||
      !holds_array_literal(*initializer)) {
    return;
  }
  auto &scope = function_.scopes_.back();
  if (const auto bound = scope.find(std::string(name)); bound != scope.end()) {
    bound->second.untyped_array_literal = true;
  }
}

auto checker::explain_untyped_literal(diagnostic &diag, const ast::node *value,
                                      type_id expected, type_id found) -> bool {
  const auto list = find_prelude_type("list");
  if (value == nullptr || !list.has_value()) {
    return false;
  }
  const auto differs = [&](this const auto &self, type_id want,
                           type_id have) -> bool {
    want = strip_refs(want);
    have = strip_refs(have);
    // Copies: the lookups may intern.
    const auto wanted = session_.types_.entry(want);
    const auto given = session_.types_.entry(have);
    if (given.decl == list->first) {
      return is_literal_type(want);
    }
    if (wanted.kind != given.kind || wanted.args.size() != given.args.size()) {
      return false;
    }
    for (size_t i = 0; i < wanted.args.size(); ++i) {
      if (self(wanted.args[i], given.args[i])) {
        return true;
      }
    }
    return false;
  };
  if (!differs(expected, found)) {
    return false;
  }
  auto name = std::string{};
  const value_binding *binding = nullptr;
  ast::walk(*value, [&](const ast::node &node) -> bool {
    if (binding != nullptr) {
      return false;
    }
    const auto *ident = ast::as<const ast::ident_expr>(&node);
    // `p.v`, a field of the binding `p`.
    const auto *path = ast::as<const ast::module_path_expr>(&node);
    if (ident != nullptr) {
      name = ident->name;
    } else if (path != nullptr && !path->segments.empty()) {
      name = path->segments.front();
    } else {
      return true;
    }
    if (const auto *at = find_value_in_scopes(name).binding;
        at != nullptr && at->untyped_array_literal) {
      binding = at;
    }
    return binding == nullptr;
  });
  if (binding == nullptr) {
    return false;
  }
  diag.with_secondary_label(
      binding->span,
      std::format("`{}` is bound to an array literal here, with no type", name));
  // The name itself is what has to be `expected`, so its type can be shown.
  const auto written =
      value->kind == ast::node_kind::ident_expr && !mentions_abstract_type(expected)
          ? std::format(", as in `{} {}: {} = ...`",
                        binding->origin == binding_origin::var_binding ? "var"
                                                                       : "let",
                        name, session_.types_.display(expected))
          : std::string{};
  diag.with_help(
      std::format("An array literal bound to a name without a type is a "
                  "`list`, however the name is used later. Write the type "
                  "where `{}` is bound{}.",
                  name, written));
  return true;
}

auto checker::holds_array_literal(const ast::node &written) -> bool {
  auto found = false;
  ast::walk(written, [&](const ast::node &node) -> bool {
    found = found || node.kind == ast::node_kind::array_expr;
    return !found && node.kind != ast::node_kind::lambda_expr;
  });
  return found;
}

auto checker::is_literal_type(type_id type) -> bool {
  const auto entry = session_.types_.entry(type); // copy: the lookup may intern
  if (entry.kind == type_kind::array_kind) {
    return true;
  }
  if (entry.decl == nullptr) {
    return false;
  }
  const auto list = find_prelude_type("list");
  return (!list.has_value() || list->first != entry.decl) &&
         from_array_method(type) != nullptr;
}

auto checker::names_literal_type(type_id type) -> bool {
  if (is_literal_type(type)) {
    return true;
  }
  const auto entry = session_.types_.entry(type); // copy: see above
  return std::ranges::any_of(entry.args,
                             [&](type_id arg) -> bool {
                               return names_literal_type(arg);
                             }) ||
         (entry.kind == type_kind::ref_kind &&
          names_literal_type(entry.result));
}

/// Whether `unary` is a `&x` or `&mut x`.
static auto is_borrow(const ast::unary_expr &unary) -> bool {
  return unary.operand != nullptr && (unary.op == ast::unary_op::addr_of ||
                                      unary.op == ast::unary_op::addr_of_mut);
}

/// The values that `value`, an `if`, a `match` or a value in parentheses, can
/// be: what its branches end with. Empty for any other.
static auto possible_values(const ast::node &value)
    -> std::vector<const ast::node *> {
  auto parts = std::vector<const ast::node *>{};
  const auto add_tail = [&](const ast::ptr_vec<ast::node> &body) -> void {
    if (!body.empty()) {
      parts.push_back(body.back().get());
    }
  };
  const auto add_arms = [&](const std::vector<ast::match_arm> &arms) -> void {
    for (const auto &arm : arms) {
      if (arm.body_expr != nullptr) {
        parts.push_back(arm.body_expr.get());
      } else {
        add_tail(arm.body_stmts);
      }
    }
  };
  const auto add_branches = [&](const auto &branching) -> void {
    for (const auto &branch : branching.branches) {
      add_tail(branch.body);
    }
    add_tail(branching.else_body);
  };
  switch (value.kind) {
  case ast::node_kind::group_expr:
    parts.push_back(ast::cast<const ast::group_expr>(value).inner.get());
    break;
  case ast::node_kind::expr_stmt:
    parts.push_back(ast::cast<const ast::expr_stmt>(value).expr.get());
    break;
  case ast::node_kind::if_expr:
    add_branches(ast::cast<const ast::if_expr>(value));
    break;
  case ast::node_kind::if_stmt:
    add_branches(ast::cast<const ast::if_stmt>(value));
    break;
  case ast::node_kind::match_expr:
    add_arms(ast::cast<const ast::match_expr>(value).arms);
    break;
  case ast::node_kind::match_stmt:
    add_arms(ast::cast<const ast::match_stmt>(value).arms);
    break;
  default:
    break;
  }
  return parts;
}

auto checker::typed_by(const ast::node &value) -> type_source {
  // What is written inside `value` and gives the whole its type.
  auto parts = std::vector<const ast::node *>{};
  switch (value.kind) {
  case ast::node_kind::array_expr:
    return type_source::place;
  case ast::node_kind::group_expr:
  case ast::node_kind::expr_stmt:
  case ast::node_kind::if_expr:
  case ast::node_kind::if_stmt:
  case ast::node_kind::match_expr:
  case ast::node_kind::match_stmt:
    parts = possible_values(value);
    break;
  case ast::node_kind::unary_expr: {
    const auto &unary = ast::cast<const ast::unary_expr>(value);
    if (is_borrow(unary)) {
      parts.push_back(unary.operand.get());
    }
    break;
  }
  case ast::node_kind::tuple_expr:
    for (const auto &item : ast::cast<const ast::tuple_expr>(value).elements) {
      parts.push_back(item.get());
    }
    break;
  case ast::node_kind::or_else_expr: {
    const auto &chosen = ast::cast<const ast::or_else_expr>(value);
    parts = {chosen.operand.get(), chosen.fallback.get()};
    break;
  }
  // The result may be the literal or hold it, or have nothing to do with it.
  case ast::node_kind::call_expr:
  case ast::node_kind::struct_expr:
    return holds_array_literal(value) ? type_source::both
                                      : type_source::itself;
  default:
    return type_source::itself;
  }
  auto itself = false;
  auto place = false;
  for (const auto *part : parts) {
    // A part that leaves is no value.
    if (part == nullptr || part->kind == ast::node_kind::return_stmt ||
        part->kind == ast::node_kind::break_stmt ||
        part->kind == ast::node_kind::continue_stmt) {
      continue;
    }
    const auto source = typed_by(*part);
    itself = itself || source != type_source::place;
    place = place || source != type_source::itself;
  }
  return !place   ? type_source::itself
         : itself ? type_source::both
                  : type_source::place;
}

auto checker::open_literal_type(const ast::node &value) -> type_id {
  const auto leaf = [&](std::string_view what) -> type_id {
    return leaf_ctxt_.fresh_type(
        std::string(what),
        source_location{.file_id = file_.file_id_, .span = value.span});
  };
  switch (value.kind) {
  case ast::node_kind::array_expr:
    return waits_for_type(ast::cast<const ast::array_expr>(value))
               ? leaf("the collection this array literal makes")
               : k_unknown_type;
  case ast::node_kind::tuple_expr: {
    auto parts = std::vector<type_id>{};
    auto open = false;
    for (const auto &item : ast::cast<const ast::tuple_expr>(value).elements) {
      const auto part =
          item != nullptr ? open_literal_type(*item) : k_unknown_type;
      open = open || part != k_unknown_type;
      parts.push_back(part != k_unknown_type
                          ? part
                          : leaf("the type of this tuple element"));
    }
    return open ? session_.types_.tuple_of(std::move(parts)) : k_unknown_type;
  }
  case ast::node_kind::call_expr: {
    const auto &call = ast::cast<const ast::call_expr>(value);
    const auto *made = ast::as<const ast::ident_expr>(call.callee.get());
    if (made == nullptr || !is_variant_ident(*made) || call.args.size() != 1 ||
        call.args.front().value == nullptr ||
        (made->name != "some" && made->name != "ok" && made->name != "err") ||
        find_module_variant(made->name).has_value()) {
      return k_unknown_type;
    }
    const auto payload = open_literal_type(*call.args.front().value);
    if (payload == k_unknown_type) {
      return k_unknown_type;
    }
    if (made->name == "some") {
      return session_.types_.builtin_generic("option", {payload});
    }
    const auto other = leaf(made->name == "ok" ? "the error type of this `@ok`"
                                               : "the value type of this `@err`");
    return session_.types_.builtin_generic(
        "result", made->name == "ok" ? std::vector<type_id>{payload, other}
                                     : std::vector<type_id>{other, payload});
  }
  case ast::node_kind::or_else_expr: {
    const auto &chosen = ast::cast<const ast::or_else_expr>(value);
    if (chosen.fallback != nullptr) {
      if (const auto type = open_literal_type(*chosen.fallback);
          type != k_unknown_type) {
        return type;
      }
    }
    return chosen.operand != nullptr
               ? payload_of(open_literal_type(*chosen.operand))
               : k_unknown_type;
  }
  default:
    for (const auto *part : possible_values(value)) {
      if (part == nullptr) {
        continue;
      }
      if (const auto type = open_literal_type(*part); type != k_unknown_type) {
        return type;
      }
    }
    return k_unknown_type;
  }
}

auto checker::payload_of(type_id wrapper) const -> type_id {
  const auto &entry = session_.types_.entry(wrapper);
  return entry.kind == type_kind::builtin_generic_kind &&
                 (entry.name == "result" || entry.name == "option") &&
                 !entry.args.empty()
             ? entry.args[0]
             : k_unknown_type;
}

auto checker::tell_open_literals(type_id type, type_id said) -> void {
  const auto here = settle(type);
  const auto there = settle(said);
  if (says_nothing(there) || is_open_value(there)) {
    return;
  }
  if (is_open_value(here)) {
    if (!names_literal_type(strip_refs(there))) {
      (void)settle_array_literals(here);
    }
    return;
  }
  const auto parts = session_.types_.entry(here).args; // copies: may intern
  const auto beside = session_.types_.entry(there).args;
  for (std::size_t i = 0; i < parts.size() && i < beside.size(); ++i) {
    tell_open_literals(parts[i], beside[i]);
  }
}

auto checker::check_alike(
    const std::vector<const ast::node *> &values, type_id expected,
    part_hint hint, const std::function<type_id(size_t, type_id)> &check)
    -> std::vector<type_id> {
  auto order = std::views::iota(size_t{0}, values.size()) |
               std::ranges::to<std::vector>();
  std::ranges::stable_sort(order, {}, [&](size_t part) -> type_source {
    return values[part] != nullptr ? typed_by(*values[part])
                                   : type_source::itself;
  });
  auto found = std::vector<type_id>(values.size(), k_unknown_type);
  auto known = expected;
  for (const auto part : order) {
    const auto wanted =
        hint == part_hint::all ||
                (values[part] != nullptr &&
                 typed_by(*values[part]) != type_source::itself &&
                 (literal_takes_type(*values[part], known) ||
                  is_open_value(known)))
            ? known
            : expected;
    found[part] = check(part, wanted);
    if (says_nothing(known)) {
      if (session_.types_.entry(found[part]).name != "never") {
        known = found[part];
      }
    } else if (!says_nothing(found[part]) &&
               !operand_to_await(known, found[part]).has_value()) {
      solve_leaves(known, found[part]);
    }
    known = settle(known);
  }
  for (auto &type : found) {
    type = settle(type);
  }
  return found;
}

auto checker::part_type(type_id found, type_id wanted) -> type_id {
  return session_.types_.is_never(found) && !says_nothing(wanted) ? wanted
                                                                  : found;
}

auto checker::literal_takes_type(const ast::node &expr, type_id wanted)
    -> bool {
  const auto shape = strip_refs(settle(wanted));
  if (!names_literal_type(shape)) {
    return false;
  }
  const auto entry = session_.types_.entry(shape); // copy: may intern below
  switch (expr.kind) {
  case ast::node_kind::group_expr: {
    const auto &inner = ast::cast<const ast::group_expr>(expr).inner;
    return inner != nullptr && literal_takes_type(*inner, shape);
  }
  case ast::node_kind::expr_stmt: {
    const auto &inner = ast::cast<const ast::expr_stmt>(expr).expr;
    return inner != nullptr && literal_takes_type(*inner, shape);
  }
  case ast::node_kind::unary_expr: {
    const auto &unary = ast::cast<const ast::unary_expr>(expr);
    return is_borrow(unary) && literal_takes_type(*unary.operand, shape);
  }
  case ast::node_kind::array_expr: {
    if (is_literal_type(shape)) {
      return true;
    }
    // A `list` of them: each element says for itself.
    const auto &array = ast::cast<const ast::array_expr>(expr);
    const auto element =
        entry.args.empty() ? k_unknown_type : entry.args.front();
    return (array.fill_value != nullptr &&
            literal_takes_type(*array.fill_value, element)) ||
           std::ranges::any_of(array.elements, [&](const auto &item) -> bool {
             return item != nullptr && literal_takes_type(*item, element);
           });
  }
  case ast::node_kind::tuple_expr: {
    const auto &elements = ast::cast<const ast::tuple_expr>(expr).elements;
    if (entry.kind != type_kind::tuple_kind ||
        entry.args.size() != elements.size()) {
      return false;
    }
    for (size_t i = 0; i < elements.size(); ++i) {
      if (elements[i] != nullptr &&
          literal_takes_type(*elements[i], entry.args[i])) {
        return true;
      }
    }
    return false;
  }
  // The result of a call or a branch can be a literal of its own, or hold
  // one, and is typed by what is expected of the whole.
  case ast::node_kind::call_expr:
  case ast::node_kind::struct_expr:
  case ast::node_kind::if_expr:
  case ast::node_kind::if_stmt:
  case ast::node_kind::match_expr:
  case ast::node_kind::match_stmt:
  case ast::node_kind::or_else_expr:
    return holds_array_literal(expr);
  default:
    return false;
  }
}

/// Records the `from_array` conversion for a literal whose elements have
/// already been inferred (the no-expectation default-`list` path below) —
/// `resolve_array_literal_conversion` only resolves the constructor, so
/// this fills in `.array_type`/instantiates the same way the explicit-
/// annotation path at the top of `infer_array` does, without re-inferring
/// the elements a second time.
auto checker::wire_default_list(const ast::array_expr &array, type_id element,
                                std::optional<uint64_t> count) -> type_id {
  auto target = resolve_list_type(element);
  // `[v; n]` with a count only known at runtime. `from_array` takes an
  // `array[T, n]`, which has no meaning without a compile-time `n` — so
  // there is nothing for the constructor to be handed, and wiring one
  // anyway left lowering naming an instance that was never compiled
  // ("call to `list::from_array` could not be resolved to a function in
  // this compiled module"). Fill it the way a comprehension builds its
  // result instead: `new()`, then `push(v)` `n` times.
  if (array.fill_value != nullptr && !count.has_value()) {
    record_new_push_dispatch(array, target, session_.runtime_fill_dispatches_);
    return target;
  }
  if (!resolve_array_literal_conversion(array, target).has_value()) {
    return target; // `list[T]` always has `from_array` — see std.list.
  }
  session_.array_literal_conversions_[&array].array_type = array_with_length(
      element, count.has_value() ? session_.types_.const_value(
                                       session_.types_.usize_type(), *count)
                                 : k_unknown_type);
  if (count.has_value()) {
    instantiate_from_array_for(array, target, *count);
  }
  return target;
}

/// Checks `[v; n]`'s repeat count, which must be a `usize`.
///
/// The expected type alone does not enforce this: it is a hint a literal
/// adopts, and a binding that already has a type simply ignores it. Before
/// this check, `[7; n]` for an `n: int32` type-checked silently and then
/// lowered to a counting loop whose index is a real `usize`, so the LLVM
/// tier built an `icmp` over an `i64` and an `i32` and tripped an assertion
/// inside LLVM itself — while the bytecode VM, whose values are all tagged
/// 64-bit words, ran it and produced the right answer. Cross-tier agreement
/// could not have caught it; only one tier was ever wrong.
///
/// Phrased to match the diagnostic a non-`usize` *index* already gets
/// (`cannot index ... expected an index of type `usize``), because a repeat
/// count and a subscript are the same requirement wearing different syntax.
auto checker::check_fill_count(const ast::expr &count) -> void {
  const auto found =
      strip_refs(infer_expr(count, session_.types_.builtin("usize")));
  const auto usize = session_.types_.usize_type();
  if (found == usize || session_.types_.is_unknown(found) ||
      found == k_error_type || session_.types_.is_never(found)) {
    return;
  }
  error_with_help(
      count.span,
      std::format("a repeat count must be a `usize`, but this one is `{}`",
                  session_.types_.display(found)),
      "expected a count of type `usize`",
      std::format("`[v; n]` repeats `v` exactly `n` times, and a count of "
                  "things is a `usize` here the same way a subscript is. "
                  "Give `n` type `usize`, or convert it at the literal."));
}

/// Defers a literal whose element type still carries an open leaf.
///
/// `[1, 2, 3]` and `[7; n]` alike: wiring one now names
/// `list::from_array$3$list___` or `list::new$list___`, an instance of a
/// type no value has. The empty `[]` is the same situation with the leaf
/// minted here rather than inherited from an element, so one deferral
/// covers all three. `true` when it was deferred and the caller should
/// answer with the list type and stop.
auto checker::defer_open_literal(const ast::array_expr &array, type_id element,
                                 std::optional<uint64_t> count) -> bool {
  auto seen = std::unordered_set<type_id>{};
  if (!mentions_type_var(element, seen)) {
    return false;
  }
  pending_leaf_literals_.push_back(
      pending_leaf_literal{.literal = &array,
                           .element = element,
                           .count = count,
                           .span = array.span,
                           .file = file_.file_id_,
                           .module = file_.module_,
                           .current_template = function_.current_template_,
                           .held = held_.id});
  return true;
}

auto checker::ungrouped(const ast::expr &expr) -> const ast::expr * {
  const auto *inner = &expr;
  while (const auto *group = ast::as<const ast::group_expr>(inner)) {
    inner = group->inner.get();
  }
  return inner;
}

auto checker::waits_for_type(const ast::array_expr &array) -> bool {
  // An empty literal has no default to wait with, and neither has a fill
  // whose count is known only at run time.
  return !array.elements.empty() ||
         (array.fill_value != nullptr && fill_count_of(array).has_value());
}

auto checker::infer_open_array(const ast::array_expr &array, type_id place)
    -> type_id {
  auto items = std::vector<const ast::expr *>{};
  if (array.fill_value != nullptr) {
    items.push_back(array.fill_value.get());
  }
  for (const auto &item : array.elements) {
    if (item != nullptr) {
      items.push_back(item.get());
    }
  }
  // A literal in a literal waits as well.
  auto element = k_unknown_type;
  for (const auto *item : items) {
    if (element == k_unknown_type) {
      element = open_literal_type(*item);
    }
  }
  const auto types = check_alike(
      {items.begin(), items.end()}, element, part_hint::all,
      [&](size_t part, type_id wanted) -> type_id {
        return infer_expr(*items[part], wanted);
      });
  if (std::ranges::any_of(types, [this](type_id type) -> bool {
        return is_absent(type);
      })) {
    return k_error_type; // Reported at the element.
  }
  open_array_places_.push_back(place);
  open_array_elements_[place].push_back(types.front());
  leaf_queue_.add(infer::obligation{
      .kind = infer::obligation_kind::defaulting,
      .watches = {place},
      .goal = "the collection this array literal makes",
      .why = infer::k_no_cause,
      .payload = static_cast<uint64_t>(resolve_list_type(types.front())),
  });
  check_when_known("an array literal", place, known_enough::shape, items, types,
                   [this, &array, place]() -> void {
                     const auto wanted = settle(place);
                     const auto made = infer_array(array, wanted);
                     record_expr_type(array, made);
                     type_mismatch(array.span, wanted, made,
                                   "by how it is used", &array);
                   });
  pending_method_calls_.back().accounted = true;
  return place;
}

auto checker::settle_array_literals(type_id type) -> type_id {
  std::erase_if(open_array_places_, [this](type_id place) -> bool {
    return !leaf_ctxt_.is_meta(leaf_ctxt_.shallow_resolve(place));
  });
  if (open_array_places_.empty() || !mentions_type_var(settle(type))) {
    return type;
  }
  // The result of `id([1, 2])` has the literal's type only once `id` has a
  // signature.
  classify_param_decls();
  resolve_open_param_calls();
  // A literal in one that becomes a `list` shows in the type only then.
  for (auto found = true; found;) {
    found = false;
    auto vars = std::vector<type_id>{};
    auto seen = std::unordered_set<type_id>{};
    collect_type_vars(settle(type), vars, seen);
    const auto places = open_array_places_;
    for (const auto place : places) {
      if (std::ranges::contains(vars, leaf_ctxt_.shallow_resolve(place))) {
        default_array_literal(place);
        found = found || !leaf_ctxt_.is_meta(leaf_ctxt_.shallow_resolve(place));
      }
    }
  }
  return settle(type);
}

auto checker::settle_statement_literals(const std::vector<type_id> &outer)
    -> void {
  if (open_array_places_.size() == outer.size()) {
    return;
  }
  classify_param_decls();
  resolve_open_param_calls();
  // A `return` in the statement may have given one that a later `return`
  // decides.
  auto returned = std::vector<type_id>{};
  auto seen = std::unordered_set<type_id>{};
  collect_type_vars(settle(function_.inferred_return_), returned, seen);
  const auto places = open_array_places_;
  // A literal in one of those waits with it.
  for (const auto place : places | std::views::reverse) {
    if (std::ranges::contains(returned, leaf_ctxt_.shallow_resolve(place))) {
      for (const auto element : open_array_elements_.at(place)) {
        collect_type_vars(settle(element), returned, seen);
      }
    }
  }
  for (const auto place : places) {
    if (!std::ranges::contains(outer, place) &&
        !std::ranges::contains(returned, leaf_ctxt_.shallow_resolve(place))) {
      default_array_literal(place);
    }
  }
}

auto checker::default_array_literal(type_id place) -> void {
  const auto root = leaf_ctxt_.shallow_resolve(place);
  // Each call says what an unannotated parameter is.
  if (leaf_ctxt_.is_meta(root) && !is_probed_param(root)) {
    (void)demand_shape(place);
  }
}

auto checker::infer_array(const ast::array_expr &array, type_id expected)
    -> type_id {
  if (is_open_value(expected) && waits_for_type(array)) {
    return infer_open_array(array, settle(expected));
  }
  // A user collection that says what a literal of it means: check the
  // elements against its element type, then answer with the collection.
  // Done before the builtin shapes below, because `expected` being a user
  // type rules every one of them out anyway.
  auto target = k_unknown_type;
  if (const auto from_array_element =
          try_wire_from_array(array, expected, target)) {
    // The element type is a requirement, not a hint: without the check an
    // `int64` element of a `list[int32]` was accepted and truncated, and an
    // open `list[?a]` (the second `[x]` in `[[1], [x]]`) never learned
    // `?a` from its elements.
    if (array.fill_value != nullptr) {
      const auto found = infer_expr(*array.fill_value, *from_array_element);
      type_mismatch(array.fill_value->span, *from_array_element, found,
                    "for this element", array.fill_value.get());
      if (array.fill_count != nullptr) {
        check_fill_count(*array.fill_count);
      }
    }
    for (const auto &item : array.elements) {
      if (item != nullptr) {
        const auto found = infer_expr(*item, *from_array_element);
        type_mismatch(item->span, *from_array_element, found,
                      "for this element", item.get());
      }
    }
    // The literal still *is* an `array[T, n]` underneath; record which one
    // so lowering can build it before wrapping it in the constructor call.
    const auto count = array.fill_value != nullptr
                           ? fill_count_of(array)
                           : std::optional<uint64_t>{array.elements.size()};
    // `[v; n]` for a runtime `n` has no `array[T, n]` to be: `from_array`
    // takes one, and there is no compile-time length to give it. Fill by
    // repeated appending instead, the same way a comprehension builds its
    // result — see `session_.runtime_fill_dispatches_`.
    if (array.fill_value != nullptr && !count.has_value()) {
      session_.array_literal_conversions_.erase(&array);
      // An open target (`[[1], [0; n]]`) cannot name its `new`/`push` yet;
      // `record_new_push_dispatch` waits for the leaf.
      if (mentions_type_var(target)) {
        record_new_push_dispatch(array, target,
                                 session_.runtime_fill_dispatches_);
        return target;
      }
      if (const auto dispatch = resolve_new_push_dispatch(array, target)) {
        session_.runtime_fill_dispatches_[&array] = *dispatch;
      } else if (!mentions_template_param(target)) {
        error_with_help(
            array.span,
            std::format("`{}` cannot be built from a fill whose count is "
                        "only known at runtime",
                        session_.types_.display(target)),
            "no way to fill this collection",
            "A `[value; count]` literal with a constant count becomes an "
            "`array`, which `from_array` accepts. With a runtime count "
            "there is no sized array to hand it, so the collection is "
            "filled by appending instead — which needs a `new()` and a "
            "`push(value)`. Add those, or use a constant count.");
        return k_error_type;
      }
      return target;
    }
    session_.array_literal_conversions_[&array].array_type = array_with_length(
        *from_array_element,
        count.has_value()
            ? session_.types_.const_value(session_.types_.usize_type(), *count)
            : k_unknown_type);
    if (count.has_value()) {
      instantiate_from_array_for(array, target, *count);
    }
    return target;
  }
  const auto &expected_entry = session_.types_.entry(strip_refs(expected));
  auto element_expected = k_unknown_type;
  auto expected_is_array = false;
  if (expected_entry.kind == type_kind::array_kind) {
    element_expected = expected_entry.result;
    expected_is_array = true;
  } else if (expected_entry.kind == type_kind::builtin_generic_kind &&
             expected_entry.name == "slice") {
    element_expected =
        expected_entry.args.empty() ? k_unknown_type : expected_entry.args[0];
  }

  if (array.fill_value != nullptr) {
    const auto element =
        part_type(infer_expr(*array.fill_value, element_expected),
                  element_expected);
    auto count = std::optional<uint64_t>{};
    if (array.fill_count != nullptr) {
      check_fill_count(*array.fill_count);
      if (array.fill_count->kind == ast::node_kind::literal_expr) {
        const auto &lit = ast::cast<const ast::literal_expr>(*array.fill_count);
        if (lit.lit_kind == token_kind::int_lit) {
          count = parse_integer_literal(lit.value);
        }
      } else if (const auto folded =
                     expected_is_array
                         ? explicit_value_argument(*array.fill_count,
                                                   session_.types_.usize_type())
                         : fixed_value_argument(*array.fill_count);
                 folded.has_value() && *folded >= 0) {
        // Inside a monomorphized instance the count may be a value
        // parameter (`[0; n]` in a `def zeros[n: usize]`), which is a
        // definite number here even though it isn't spelled as a literal —
        // fold it, so the array gets a known length and the backends have
        // an allocation size. In the *template* there is no constant to
        // fold to and this correctly finds none.
        count = static_cast<uint64_t>(*folded);
      }
    }
    // No expected type: a sequence literal is a `list`, exactly as the
    // element form a few lines below already was. One rule for both
    // spellings — "a literal with a constant repeat count is an array,
    // otherwise a list" would make `[0; 4]` and `[0, 0, 0, 0]` different
    // types, a distinction nothing else in the language draws
    // (`01-core/06-collections-list-array.md`: "For general-purpose code,
    // `list` is the default choice"). An `array` is spelled by asking for
    // one, which is what `expected_is_array` below serves.
    if (!expected_is_array &&
        session_.types_.is_unknown(strip_refs(expected))) {
      if (defer_open_literal(array, element, count)) {
        return resolve_list_type(element);
      }
      return wire_default_list(array, element, count);
    }
    auto length =
        count.has_value()
            ? session_.types_.const_value(session_.types_.usize_type(), *count)
            : k_unknown_type;
    // A template's `[0; n]` is an `array[int32, n]`: the count is a value
    // parameter, which is a length in its own right.
    if (!count.has_value() && array.fill_count != nullptr) {
      if (const auto poly =
              value_poly(*array.fill_count, quiet_ctx(current_resolve_ctx()),
                         session_.types_.usize_type())) {
        length =
            session_.types_.symbolic_value(session_.types_.usize_type(), *poly);
      } else if (expected_is_array) {
        report_value_arg(*array.fill_count, current_resolve_ctx(),
                         session_.types_.usize_type());
        return k_error_type;
      }
    }
    return array_with_length(element, length);
  }

  auto items = std::vector<const ast::expr *>{};
  for (const auto &item : array.elements) {
    if (item != nullptr) {
      items.push_back(item.get());
    }
  }
  const auto types = check_alike(
      {items.begin(), items.end()}, element_expected, part_hint::all,
      [&](size_t part, type_id wanted) -> type_id {
        return infer_expr(*items[part], wanted);
      });
  auto element = element_expected;
  for (size_t part = 0; part < items.size(); ++part) {
    // A leaf element is not "nothing known yet": it is a variable the
    // remaining elements must agree with, so it is kept and unified with
    // rather than replaced by the last element's own.
    if (says_nothing(element) || session_.types_.is_never(element)) {
      element = types[part];
    } else {
      type_mismatch(items[part]->span, element, types[part],
                    "for this element", items[part]);
    }
  }

  if (expected_is_array) {
    if (expected_entry.array_size.has_value() &&
        *expected_entry.array_size != array.elements.size()) {
      error(array.span,
            std::format("array literal has {} element{}, but `{}` holds "
                        "exactly {}",
                        array.elements.size(),
                        array.elements.size() == 1 ? "" : "s",
                        session_.types_.display(strip_refs(expected)),
                        *expected_entry.array_size),
            "wrong number of elements");
      // Reported; as the type its place asks for, it says nothing more.
      return strip_refs(expected);
    }
    return array_with_length(
        element, session_.types_.const_value(session_.types_.usize_type(),
                                             array.elements.size()));
  }
  // `[]` with nothing to infer from. There is no element to type it by and
  // no expected type to adopt, and inference does not run backwards from a
  // later `xs.push(v)` — so without this the literal would build a
  // `list[?]`, instantiate `list::from_array` with an unsolved `T`, and
  // surface as "cannot tell which `T` this call to `push` means" pointing
  // into `src/std/list.cn`: a diagnostic about the standard library's
  // internals for a mistake in the user's own line.
  // A literal whose element type still carries an open leaf — `[1, 2, 3]`
  // with nothing yet saying what the `1` is. Wiring it now names
  // `list::from_array$3$list___`, an instance of a type no value has; the
  // empty `[]` below is the same situation with the leaf minted here
  // rather than inherited from an element. One deferral covers both.
  if (defer_open_literal(array, element,
                         std::optional<uint64_t>{array.elements.size()})) {
    return resolve_list_type(element);
  }
  if (array.elements.empty() && session_.types_.is_unknown(element)) {
    // Phase 8: the literal stands for `list[?a]` and waits. Whatever the
    // binding later flows into — a `push`, a return, an argument — meets
    // its declared type in `type_mismatch`, which is where `?a` is solved.
    // If nothing ever does, `flush_leaf_literals` reports it against *this*
    // line rather than letting a `list[?]` reach the standard library's
    // internals and be reported there.
    const auto leaf = leaf_ctxt_.fresh_type(
        "the element type of this `[]`",
        source_location{.file_id = file_.file_id_, .span = array.span});
    pending_leaf_literals_.push_back(
        pending_leaf_literal{.literal = &array,
                             .element = leaf,
                             .span = array.span,
                             .file = file_.file_id_,
                             .module = file_.module_,
                             .current_template = function_.current_template_,
                             .held = held_.id});
    return resolve_list_type(leaf);
  }
  return wire_default_list(array, element, array.elements.size());
}

} // namespace cinder::semantic::detail
