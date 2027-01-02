#include "checker.h"
#include "src/parser/ast_traversal.h"

namespace cinder::semantic::detail {

/// The resolve context for types written in the body of the
/// function/type/impl currently being checked: current module plus the
/// live generic-parameter scope stack.
auto checker::current_resolve_ctx() -> resolve_ctx {
  return resolve_ctx{.module = file_.module_,
                     .param_bindings = nullptr,
                     .use_type_param_stack = true,
                     .quiet = false};
}

/// The context of a type written where a bound belongs.
auto checker::bound_resolve_ctx() -> resolve_ctx {
  auto ctx = current_resolve_ctx();
  ctx.names_bound = true;
  return ctx;
}

/// The context of a declared type that nothing completes later.
auto checker::declared_resolve_ctx() -> resolve_ctx {
  auto ctx = current_resolve_ctx();
  ctx.needs_arguments = true;
  return ctx;
}

/// What a trait's name resolves to: nothing where a bound belongs, and an
/// error where a type does.
auto checker::unresolved_trait_name(const ast::named_type &named,
                                    const resolve_ctx &ctx) -> type_id {
  if (ctx.quiet || ctx.names_bound) {
    return k_unknown_type;
  }
  const auto name = join_strings(named.path, ".");
  error_with_help(named.span, std::format("`{}` is a trait, not a type", name),
                  "expected a type here",
                  std::format("Take a value of any type that implements it "
                              "through a type parameter, as in "
                              "`def f[T: {0}](x: T)`.",
                              name));
  return k_error_type;
}

/// Reports a generic type written without its arguments where nothing can
/// tell them.
auto checker::missing_type_arguments(const ast::named_type &named,
                                     std::size_t wanted, const resolve_ctx &ctx)
    -> bool {
  if (ctx.quiet || !ctx.needs_arguments || !named.type_args.empty() ||
      wanted == 0 || ctx.expected_ctor_arity.has_value()) {
    return false;
  }
  const auto name = join_strings(named.path, ".");
  error_with_help(named.span,
                  std::format("type `{}` needs {} type argument{}", name,
                              wanted, wanted == 1 ? "" : "s"),
                  "its arguments are missing",
                  std::format("Write them in brackets, as in `{}[int32{}]`.",
                              name, wanted == 1 ? "" : ", ..."));
  return true;
}

// ==========================================================================
//  Compile-time value slots (`spec/dependent-types-design.md` §2)
//
//  A type-argument slot may hold a *value* rather than a type: the `3` in
//  `vec[T, 3]`, the `n + 1` in `vec[T, n + 1]`, the `open` in
//  `connection[open]`. Closed values fold; open ones become canonical
//  linear polynomials; variants stay identities. Everything else leaves the
//  fragment and resolves to `unknown`, which unifies with everything and
//  diagnoses nothing — the standing policy for "I don't know".
// ==========================================================================

/// Looks up the value slot an in-scope name denotes — a value
/// type-parameter (`n`), or whatever a caller already substituted for it.
auto checker::lookup_value_binding(std::string_view name,
                                   const resolve_ctx &ctx)
    -> std::optional<type_id> {
  if (ctx.param_bindings != nullptr) {
    if (const auto it = ctx.param_bindings->find(std::string(name));
        it != ctx.param_bindings->end()) {
      return it->second;
    }
  }
  if (ctx.use_type_param_stack) {
    if (const auto param = lookup_type_param(name)) {
      return *param;
    }
  }
  return std::nullopt;
}

/// The polynomial a bare name contributes. An unsubstituted value parameter
/// is the unknown `n` itself; a substituted one contributes whatever the
/// caller passed (a constant, or another polynomial — which is what makes
/// `concat`'s `vec[T, m + n]` compose when `m` is itself `k + 1`).
auto checker::name_poly(std::string_view name, const resolve_ctx &ctx)
    -> std::optional<linear_poly> {
  const auto slot = lookup_value_binding(name, ctx);
  if (!slot.has_value()) {
    return std::nullopt;
  }
  const auto &entry = session_.types_.entry(*slot);
  switch (entry.kind) {
  case type_kind::type_param_kind:
    return poly_variable(value_var(*slot));
  case type_kind::const_value_kind:
  case type_kind::symbolic_value_kind:
    return entry.value;
  default:
    return std::nullopt;
  }
}

/// Builds the canonical polynomial denoted by a compile-time value
/// expression, or `nullopt` when the expression falls outside the linear
/// fragment (`m * n`, `n / 2` — see the design doc §2.1 and §4.4) or has no
/// value. A bare name arrives here as a `named_type` rather than
/// an `ident_expr`, because `vec[T, n]`'s `n` parses as a type before the
/// parser has any way to know the slot wants a value; both spellings are
/// accepted.
auto checker::value_poly(const ast::node &node, const resolve_ctx &ctx,
                         type_id declared) -> std::optional<linear_poly> {
  return linear_poly_of(
      node, [&](const ast::node &leaf) -> std::optional<linear_poly> {
        const auto name = value_arg_name(leaf);
        if (name.has_value() && lookup_value_binding(*name, ctx).has_value()) {
          return name_poly(*name, ctx);
        }
        const auto value = constant_in_type(leaf, ctx, declared);
        if (!value.has_value()) {
          return std::nullopt;
        }
        if (value->kind == comptime::value_kind::boolean) {
          return poly_constant(value->boolean ? 1 : 0);
        }
        if (value->kind != comptime::value_kind::integer) {
          return std::nullopt;
        }
        return poly_constant(static_cast<int64_t>(value->integer));
      });
}

namespace {

/// The names `node` is made of, when it is a name or a dotted path.
auto dotted_name(const ast::node &node) -> std::vector<std::string> {
  switch (node.kind) {
  case ast::node_kind::ident_expr:
    return {ast::cast<const ast::ident_expr>(node).name};
  case ast::node_kind::module_path_expr:
    return ast::cast<const ast::module_path_expr>(node).segments;
  case ast::node_kind::named_type: {
    const auto &named = ast::cast<const ast::named_type>(node);
    return named.type_args.empty() ? named.path : std::vector<std::string>{};
  }
  default:
    return {};
  }
}

} // namespace

auto checker::open_name_in(const ast::node &node, const resolve_ctx &ctx)
    -> open_name {
  auto found = open_name::none;
  ast::walk(node, [&](const ast::node &part) -> bool {
    const auto path = dotted_name(part);
    if (path.empty() || found == open_name::local) {
      return found != open_name::local;
    }
    // The locals in scope are those of the type's own function only where
    // its parameters are: a declaration elsewhere is read without either.
    if (ctx.use_type_param_stack && is_local_name(path.front()) &&
        !lookup_value_binding(path.front(), ctx).has_value()) {
      found = open_name::local;
    } else if (lookup_value_binding(path.front(), ctx).has_value()) {
      found = open_name::parameter;
    }
    return true;
  });
  return found;
}

auto checker::names_static(const std::vector<std::string> &path) -> bool {
  if (path.size() > 1 &&
      (find_by_path(&module_members::statics, path).has_value() ||
       find_module_static_prefix(path).has_value())) {
    return true;
  }
  const auto value = find_module_scope_value(path.front());
  return value.has_value() && value->static_binding != nullptr &&
         (path.size() == 1 || dotted_root_is_value(path.front()));
}

auto checker::file_holding(const ast::node &node, const module_members &module)
    -> file_id_type {
  auto files = std::vector<std::pair<file_id_type, const ast::file *>>{};
  for (const auto &[id, file] : input_files_) {
    if (file->module_decl == nullptr) {
      continue;
    }
    const auto name = join_strings(file->module_decl->path, ".");
    const auto &wanted = module.functor_owner.empty() ? module.module_name
                                                      : module.functor_owner;
    if (wanted == name || wanted.starts_with(name + ".")) {
      files.emplace_back(id, file);
    }
  }
  if (files.size() < 2) {
    return files.empty() ? file_id_type{file_.file_id_} : files.front().first;
  }
  for (const auto &[id, file] : files) {
    auto inside = false;
    for (const auto &item : file->items) {
      if (item == nullptr || inside) {
        continue;
      }
      ast::walk(*item, [&](const ast::node &part) -> bool {
        inside = inside || &part == &node;
        return !inside;
      });
    }
    if (inside) {
      return id;
    }
  }
  return files.front().first;
}

auto checker::early_constant(const ast::node &node, int depth)
    -> std::optional<int64_t> {
  const auto poly = linear_poly_of(
      node, [&](const ast::node &leaf) -> std::optional<linear_poly> {
        const auto path = dotted_name(leaf);
        if (path.empty() || depth > 64) {
          return std::nullopt;
        }
        const ast::static_decl *decl = nullptr;
        const module_members *owner = nullptr;
        if (path.size() == 1) {
          if (const auto value = find_module_scope_value(path.front())) {
            decl = value->static_binding;
            owner = value->owner;
          }
        } else if (const auto found =
                       find_by_path(&module_members::statics, path)) {
          decl = found->ref.decl;
          owner = found->owner;
        }
        if (decl == nullptr || decl->initializer == nullptr ||
            owner == nullptr) {
          return std::nullopt;
        }
        const auto value = in_module_context(
            *owner, static_file(*decl, owner), [&] -> std::optional<int64_t> {
              return early_constant(*decl->initializer, depth + 1);
            });
        return value.has_value() ? std::optional{poly_constant(*value)}
                                 : std::nullopt;
      });
  return poly.has_value() && poly->is_constant() ? std::optional{poly->constant}
                                                 : std::nullopt;
}

auto checker::constant_in_type(const ast::node &node, const resolve_ctx &ctx,
                               type_id declared)
    -> std::optional<comptime::value> {
  if (const auto known = cache_.type_constants_.find(&node);
      known != cache_.type_constants_.end()) {
    if (!known->second.has_value()) {
      mark_error();
    }
    return known->second;
  }
  if (ctx.module != nullptr && ctx.module != file_.module_) {
    return in_module_context(
        *ctx.module, file_holding(node, *ctx.module),
        [&] -> std::optional<comptime::value> {
          return constant_in_type(node, ctx, declared);
        });
  }
  if (node.kind == ast::node_kind::literal_expr ||
      open_name_in(node, ctx) != open_name::none) {
    return std::nullopt;
  }
  const auto path = dotted_name(node);
  if (!path.empty() && !names_static(path)) {
    return std::nullopt;
  }
  if (!bodies_phase_ || cache_.values_wait_) {
    if (const auto early = early_constant(node)) {
      return comptime::value::make_int(*early);
    }
    ++cache_.missing_constants_;
    return std::nullopt;
  }
  if (is_being_evaluated(node)) {
    if (cache_.surveying_types_) {
      ++cache_.missing_constants_;
      return std::nullopt;
    }
    report_cycle(node, node.span, file_.file_id_);
    return std::nullopt;
  }
  const auto *written = ast::as<const ast::expr>(&node);
  if (!path.empty() && written == nullptr) {
    auto made = ast::ptr<ast::expr>{};
    if (path.size() == 1) {
      auto ident = ast::make<ast::ident_expr>();
      ident->name = path.front();
      made = std::move(ident);
    } else {
      auto dotted = ast::make<ast::module_path_expr>();
      dotted->segments = path;
      made = std::move(dotted);
    }
    made->span = node.span;
    written = made.get();
    cache_.names_in_types_.push_back(std::move(made));
  }
  if (written == nullptr) {
    return std::nullopt;
  }
  auto result = std::optional<comptime::value>{};
  out_of_turn([&] -> void {
    const auto guard = evaluation_guard(*this, node, file_.file_id_);
    const auto errors_before = errors_emitted_;
    const auto found = strip_refs(as_comptime_expr(
        [&] -> type_id { return infer_expr(*written, declared); }));
    if (errors_emitted_ != errors_before) {
      return;
    }
    if (declared != k_unknown_type && found != declared &&
        session_.types_.is_integer(found) &&
        session_.types_.is_integer(declared)) {
      const auto wanted = session_.types_.display(declared);
      error_with_help(
          node.span,
          std::format("a `{}` belongs here, and this is `{}`", wanted,
                      session_.types_.display(found)),
          std::format("not a `{}`", wanted),
          path.empty()
              ? std::format("Convert it: `(...) as {}`.", wanted)
              : std::format("Give `{0}` the type `{1}` where it is declared, "
                            "or convert it here: `{0} as {1}`.",
                            join_strings(path, "."), wanted));
    } else if (declared != k_unknown_type) {
      type_mismatch(node.span, declared, found, "for this value", written);
    }
    if (errors_emitted_ != errors_before ||
        cache_.type_constants_.contains(&node)) {
      return;
    }
    comptime_eval_.set_file(file_.file_id_);
    auto value = comptime_eval_.evaluate(*written);
    if (value.is_error()) {
      return;
    }
    if (value.kind == comptime::value_kind::integer &&
        (value.integer > std::numeric_limits<int64_t>::max() ||
         value.integer < std::numeric_limits<int64_t>::min())) {
      error_with_help(node.span, "this number is too large for a type",
                      "does not fit in 64 bits", "Use a smaller number.");
      return;
    }
    result = std::move(value);
  });
  if (!result.has_value()) {
    mark_error();
  }
  cache_.type_constants_.insert_or_assign(&node, result);
  return result;
}

/// The bare name a value-argument node spells, if it is one — the `open` in
/// `connection[open]` (a `named_type`, since it looks like a type) or in
/// `connection[@open]` (an `ident_expr`, since `@` makes it unambiguously a
/// variant). Both spellings mean the same state.
auto checker::value_arg_name(const ast::node &node)
    -> std::optional<std::string> {
  if (node.kind == ast::node_kind::ident_expr) {
    return ast::cast<const ast::ident_expr>(node).name;
  }
  if (node.kind == ast::node_kind::named_type) {
    const auto &named = ast::cast<const ast::named_type>(node);
    if (named.path.size() == 1 && named.type_args.empty()) {
      return named.path.front();
    }
  }
  return std::nullopt;
}

namespace {

/// Whether `node` is the literal `true` or `false`.
auto is_bool_literal(const ast::node &node) -> bool {
  if (node.kind != ast::node_kind::literal_expr) {
    return false;
  }
  const auto kind = ast::cast<const ast::literal_expr>(node).lit_kind;
  return kind == token_kind::kw_true || kind == token_kind::kw_false;
}

} // namespace

/// Resolves one argument written for a declared *value* parameter
/// (`n: usize`, `S: conn_state`). A sum-typed parameter takes a variant
/// name; an integer-typed one takes an expression in the linear fragment.
auto checker::resolve_value_arg(const ast::node &node,
                                const ast::type_param &param,
                                const resolve_ctx &ctx, source_span span)
    -> type_id {
  const auto declared = param.bound_or_type != nullptr
                            ? resolve_type(*param.bound_or_type, quiet_ctx(ctx))
                            : session_.types_.usize_type();

  const auto &declared_entry = session_.types_.entry(declared);
  if (declared_entry.kind == type_kind::sum_kind &&
      declared_entry.decl != nullptr) {
    const auto &sum =
        ast::cast<const ast::sum_type_def>(*declared_entry.decl->definition);
    const auto variant_named = [&](std::string_view wanted) -> bool {
      return std::ranges::contains(sum.body.variants, wanted,
                                   &ast::sum_variant::name);
    };
    auto name = value_arg_name(node);
    if (!name.has_value() || !variant_named(*name)) {
      const auto value = constant_in_type(node, ctx, declared);
      if (value.has_value() &&
          value->kind == comptime::value_kind::variant_instance &&
          value->elements.empty()) {
        name = value->variant_tag;
      } else if (cache_.type_constants_.contains(&node) && !value.has_value()) {
        return k_error_type;
      }
    }
    if (!name.has_value()) {
      if (!ctx.quiet) {
        error_with_help(span,
                        std::format("the `{}` parameter takes a state of `{}`",
                                    param.name, declared_entry.name),
                        "not the name of a variant",
                        std::format("Write one of the variants of `{}` here.",
                                    declared_entry.name));
      }
      return k_error_type;
    }
    if (variant_named(*name)) {
      return session_.types_.const_variant(*declared_entry.decl,
                                           declared_entry.module_name, *name);
    }
    if (!ctx.quiet) {
      auto names = std::vector<std::string>{};
      for (const auto &variant : sum.body.variants) {
        names.push_back(variant.name);
      }
      auto diag = diagnostic(diagnostic_level::error,
                             std::format("`{}` is not a state of `{}`", *name,
                                         declared_entry.name),
                             file_.file_id_);
      diag.with_label(span, "not a variant of this parameter's type");
      diag.with_help(std::format(
          "The `{}` parameter of this type ranges over `{}`, whose states "
          "are {}.",
          param.name, declared_entry.name, join_strings(names, ", ")));
      emit_diag(diag);
      mark_error();
    }
    return k_error_type;
  }

  if (session_.types_.is_boolean(declared)) {
    return resolve_bool_value_arg(node, param, ctx, span);
  }

  if (!value_poly(node, ctx, declared).has_value()) {
    if (is_bool_literal(node) && session_.types_.is_integer(declared)) {
      if (!ctx.quiet) {
        auto diag = diagnostic(
            diagnostic_level::error,
            std::format("the `{}` parameter takes a `{}`, not a `bool`",
                        param.name, session_.types_.display(declared)),
            file_.file_id_);
        diag.with_label(span, "this is a `bool`");
        emit_diag(diag);
        mark_error();
      }
      return k_error_type;
    }
  }
  return value_slot_of(node, declared, ctx);
}

/// The value slot `node` denotes for an integer of type `declared`: a
/// constant or a linear expression over value parameters. Anything else is
/// an error where it is written, since a slot nothing is known about would
/// match every length.
auto checker::value_slot_of(const ast::node &node, type_id declared,
                            const resolve_ctx &ctx) -> type_id {
  const auto poly = value_poly(node, ctx, declared);
  if (!poly.has_value()) {
    if (!ctx.quiet) {
      report_value_arg(node, ctx, declared);
    }
    return k_error_type;
  }
  const auto &wanted = session_.types_.entry(declared);
  if (poly->is_constant() && poly->constant < 0 &&
      session_.types_.is_integer(declared) &&
      !is_signed_integer_name(wanted.name)) {
    if (!ctx.quiet) {
      error_with_help(
          node.span,
          std::format("`{}` does not fit in `{}`", poly->constant, wanted.name),
          "negative", "A length or a value of this type cannot be negative.");
    }
    return k_error_type;
  }
  return session_.types_.symbolic_value(declared, *poly);
}

/// What a name written in a type's value slot is, when it is not a value
/// parameter in scope.
auto checker::name_in_value_arg(const std::vector<std::string> &path,
                                source_span span, const resolve_ctx &ctx)
    -> value_arg_problem {
  const auto name = join_strings(path, ".");
  const auto slot = lookup_value_binding(path.front(), ctx);
  if (slot.has_value() && path.size() == 1 &&
      name_poly(name, ctx).has_value()) {
    return value_arg_problem::none;
  }
  if (ctx.use_type_param_stack && is_local_name(path.front())) {
    error_with_help(span,
                    std::format("the value of `{}` is not known at compile "
                                "time",
                                name),
                    "a type cannot depend on it",
                    "Write a number here, the name of a `static let`, or a "
                    "value parameter such as the `n` of `def f[n: usize]`.");
    return value_arg_problem::reported;
  }
  if (names_static(path)) {
    return bodies_phase_ ? value_arg_problem::reported
                         : value_arg_problem::too_early;
  }
  if (slot.has_value() || (path.size() == 1 && is_type_like_name(name))) {
    error_with_help(span, std::format("`{}` is a type, not a value", name),
                    "expected a number here",
                    "This position takes a whole number, such as an array's "
                    "length, or a value parameter.");
    return value_arg_problem::reported;
  }
  if (find_module_scope_value(path.front()).has_value() ||
      find_by_path(&module_members::functions, path).has_value()) {
    error_with_help(span, std::format("`{}` is a function, not a number", name),
                    "expected a number here",
                    std::format("Call it to use what it returns: `{}()`.",
                                name));
    return value_arg_problem::reported;
  }
  emit_undefined_name(span, name);
  return value_arg_problem::reported;
}

/// Why `value_poly` refuses `node`. A part that is wrong by itself is
/// reported here, at that part.
auto checker::value_arg_problem_of(const ast::node &node,
                                   const resolve_ctx &ctx, type_id declared)
    -> value_arg_problem {
  using problem = value_arg_problem;
  if (value_poly(node, ctx, declared).has_value()) {
    return problem::none;
  }
  if (cache_.type_constants_.contains(&node)) {
    return problem::reported;
  }
  switch (node.kind) {
  case ast::node_kind::ident_expr:
    return name_in_value_arg({ast::cast<const ast::ident_expr>(node).name},
                             node.span, ctx);
  case ast::node_kind::named_type: {
    const auto &named = ast::cast<const ast::named_type>(node);
    if (named.type_args.empty() && !named.path.empty()) {
      return name_in_value_arg(named.path, node.span, ctx);
    }
    break;
  }
  case ast::node_kind::binary_expr: {
    const auto &binary = ast::cast<const ast::binary_expr>(node);
    if (binary.lhs == nullptr || binary.rhs == nullptr) {
      return problem::reported;
    }
    const auto left = value_arg_problem_of(*binary.lhs, ctx, declared);
    const auto right = value_arg_problem_of(*binary.rhs, ctx, declared);
    if (left != problem::none) {
      return left;
    }
    if (right != problem::none) {
      return right;
    }
    return !bodies_phase_ && open_name_in(node, ctx) == open_name::none
               ? problem::too_early
               : problem::open;
  }
  case ast::node_kind::unary_expr: {
    const auto &unary = ast::cast<const ast::unary_expr>(node);
    if (unary.operand != nullptr) {
      const auto inner = value_arg_problem_of(*unary.operand, ctx, declared);
      return inner == problem::none ? problem::open : inner;
    }
    return problem::reported;
  }
  case ast::node_kind::group_expr: {
    const auto &group = ast::cast<const ast::group_expr>(node);
    return group.inner != nullptr ? value_arg_problem_of(*group.inner, ctx,
                                                         declared)
                                  : problem::reported;
  }
  case ast::node_kind::literal_expr:
    if (ast::cast<const ast::literal_expr>(node).lit_kind ==
        token_kind::int_lit) {
      error_with_help(node.span, "this number is too large for a type",
                      "does not fit in 64 bits", "Write a smaller number.");
      return problem::reported;
    }
    break;
  case ast::node_kind::call_expr:
  case ast::node_kind::field_expr:
  case ast::node_kind::index_expr:
  case ast::node_kind::cast_expr:
  case ast::node_kind::module_path_expr:
  case ast::node_kind::if_expr:
  case ast::node_kind::match_expr: {
    if (const auto path = dotted_name(node); !path.empty()) {
      return name_in_value_arg(path, node.span, ctx);
    }
    const auto open = open_name_in(node, ctx);
    if (open == open_name::parameter) {
      return problem::open;
    }
    if (open == open_name::none) {
      return problem::too_early;
    }
    // A run-time value in it can never be computed here.
    auto found = problem::too_early;
    ast::walk(node, [&](const ast::node &part) -> bool {
      const auto path = dotted_name(part);
      if (!path.empty() && found == problem::too_early &&
          is_local_name(path.front())) {
        found = name_in_value_arg({path.front()}, part.span, ctx);
      }
      return found == problem::too_early;
    });
    return problem::reported;
  }
  default:
    break;
  }
  error_with_help(node.span, "this is not a whole number",
                  "expected a number here",
                  "This position takes a whole number, such as an array's "
                  "length, or a value parameter.");
  return problem::reported;
}

/// Reports a value in a type that `value_poly` cannot read.
auto checker::report_value_arg(const ast::node &node, const resolve_ctx &ctx,
                               type_id declared) -> void {
  switch (value_arg_problem_of(node, ctx, declared)) {
  case value_arg_problem::too_early:
    report_unbuilt(core::unbuilt::early_value_in_type, file_.file_id_,
                   node.span);
    mark_error();
    return;
  case value_arg_problem::open:
    error_with_help(
        node.span, "a type cannot hold this arithmetic on value parameters",
        "not a sum of parameters",
        "In a type, a value parameter can be added, subtracted, or "
        "multiplied by a number, and it cannot be passed to a call. Take the "
        "result as another value parameter instead.");
    return;
  case value_arg_problem::none:
  case value_arg_problem::reported:
    return;
  }
}

/// `found`, resolved from `node` where a type belongs; an error when it is a
/// value.
auto checker::require_type_arg(type_id found, const ast::node &node,
                               const resolve_ctx &ctx) -> type_id {
  const auto kind = session_.types_.entry(found).kind;
  const auto is_type = ast::as<const ast::type_expr>(&node) != nullptr;
  const auto is_value = kind == type_kind::const_value_kind ||
                        kind == type_kind::symbolic_value_kind ||
                        kind == type_kind::const_variant_kind ||
                        (found == k_unknown_type && !is_type);
  if (!is_value) {
    return found;
  }
  if (!ctx.quiet) {
    error_with_help(node.span, "this is a value, not a type",
                    "expected a type here",
                    "Write a type name in this position, such as `int32` or "
                    "a declared `type`.");
  }
  return k_error_type;
}

/// A `bool` value argument is `true`, `false`, the name of a `bool` value
/// parameter, or a constant to work out. It is interned as the closed value 1 or
/// 0, so `conn[true]` and `conn[false]` are two types and compare by the
/// same value rule as a `usize` index. Arithmetic has no meaning here, so
/// anything else is an error rather than an unknown slot that would match
/// every index.
auto checker::resolve_bool_value_arg(const ast::node &node,
                                     const ast::type_param &param,
                                     const resolve_ctx &ctx, source_span span)
    -> type_id {
  const auto bool_type = session_.types_.bool_type();
  if (is_bool_literal(node)) {
    const auto &literal = ast::cast<const ast::literal_expr>(node);
    return session_.types_.const_value(
        bool_type, literal.lit_kind == token_kind::kw_true ? 1 : 0);
  }
  if (value_arg_name(node).has_value()) {
    if (const auto poly = value_poly(node, ctx, bool_type)) {
      return session_.types_.symbolic_value(bool_type, *poly);
    }
  } else if (const auto value = constant_in_type(node, ctx, bool_type);
             value.has_value() &&
             value->kind == comptime::value_kind::boolean) {
    return session_.types_.const_value(bool_type, value->boolean ? 1 : 0);
  }
  if (cache_.type_constants_.contains(&node)) {
    return k_error_type;
  }
  if (!ctx.quiet) {
    auto diag = diagnostic(
        diagnostic_level::error,
        std::format("the `{}` parameter takes a `bool`, written `true` or "
                    "`false`",
                    param.name),
        file_.file_id_);
    diag.with_label(span, "not `true`, `false` or a `bool` parameter");
    emit_diag(diag);
    mark_error();
  }
  return k_error_type;
}

/// A copy of `ctx` that reports nothing — used when resolving a type purely
/// to inspect it (a value parameter's declared type, say), where any
/// diagnostic would be a duplicate of one the declaration's own check emits.
auto checker::quiet_ctx(const resolve_ctx &ctx) -> resolve_ctx {
  auto quiet = ctx;
  quiet.quiet = true;
  return quiet;
}

/// The length slot of an `array[T, n]`: the same value grammar as any const
/// generic argument, over `usize` (an array length has no other type).
auto checker::resolve_length_arg(const ast::node &node, const resolve_ctx &ctx)
    -> type_id {
  return value_slot_of(node, session_.types_.usize_type(), ctx);
}

/// The closed length of a value slot, when it has one — what layout and
/// both backends need. `nullopt` for a symbolic length, which is a length
/// no runtime representation can have.
auto checker::closed_length(type_id length) -> std::optional<uint64_t> {
  const auto &entry = session_.types_.entry(length);
  if (entry.kind != type_kind::const_value_kind || entry.value.constant < 0) {
    return std::nullopt;
  }
  return static_cast<uint64_t>(entry.value.constant);
}

/// Interns `array[T, <length>]` from a resolved length value slot, keeping
/// the plain integer size in sync for the backends.
auto checker::array_with_length(type_id element, type_id length) -> type_id {
  return session_.types_.array_of(element, closed_length(length), length);
}

/// Resolves each generic argument slot of a named type. A slot declared as
/// a *value* parameter routes through `resolve_value_arg` (see the section
/// comment above). A slot declared as — or, absent `decl_params`, simply
/// looking like — a type resolves structurally.
///
/// `decl_params` is the target declaration's own type parameters, which is
/// what tells a value slot from a type slot; it may be shorter than
/// `named`'s argument list (arity mismatches are diagnosed by the caller).
/// Without it — a prelude container, whose parameters are all types — the
/// old positional heuristics still apply, so a bare integer literal or an
/// in-scope value parameter still lands as a value.
auto checker::resolve_type_args(const std::vector<ast::type_arg> &type_args,
                                const resolve_ctx &ctx,
                                const std::vector<ast::type_param> *decl_params,
                                bool takes_types) -> std::vector<type_id> {
  auto args = std::vector<type_id>{};
  args.reserve(type_args.size());
  for (size_t i = 0; i < type_args.size(); ++i) {
    const auto &arg = type_args[i];
    if (arg.value == nullptr) {
      args.push_back(k_unknown_type);
      continue;
    }

    const auto *param = decl_params != nullptr && i < decl_params->size()
                            ? &(*decl_params)[i]
                            : nullptr;
    if (param != nullptr && param->is_value_param) {
      args.push_back(resolve_value_arg(*arg.value, *param, ctx, arg.span));
      continue;
    }

    // A type argument slot may hold a type or a compile-time value; only
    // type expressions resolve to types here.
    switch (arg.value->kind) {
    case ast::node_kind::tuple_type:
    case ast::node_kind::slice_type:
    case ast::node_kind::array_type:
    case ast::node_kind::ref_type:
    case ast::node_kind::ptr_type:
    case ast::node_kind::fn_type:
    case ast::node_kind::quote_type:
    case ast::node_kind::union_type:
    case ast::node_kind::refinement_type:
    case ast::node_kind::bound_type:
      args.push_back(
          resolve_type(ast::cast<const ast::type_expr>(*arg.value), ctx));
      break;
    case ast::node_kind::named_type:
      // A bare name resolves through the ordinary type path, which already
      // consults `param_bindings` and the type-parameter stack — so a slot
      // a caller has substituted a value into comes back as that value.
      args.push_back(as_value_slot(
          resolve_type(ast::cast<const ast::named_type>(*arg.value), ctx)));
      break;
    case ast::node_kind::ident_expr: {
      const auto &ident = ast::cast<const ast::ident_expr>(*arg.value);
      const auto slot = lookup_value_binding(ident.name, ctx);
      args.push_back(slot.has_value() ? as_value_slot(*slot) : k_unknown_type);
      break;
    }
    case ast::node_kind::literal_expr:
    case ast::node_kind::unary_expr:
    case ast::node_kind::binary_expr:
      // An unlabelled value slot (a prelude container, or a declaration
      // whose parameter list we couldn't consult): the value's own type
      // isn't declared anywhere, so it takes the `usize` the language uses
      // for every unannotated compile-time count.
      args.push_back(
          resolve_length_arg(*arg.value, takes_types ? quiet_ctx(ctx) : ctx));
      break;
    default:
      args.push_back(k_unknown_type);
      break;
    }
    if (param != nullptr || takes_types) {
      const auto found =
          args.back() == k_error_type &&
                  ast::as<const ast::type_expr>(arg.value.get()) == nullptr
              ? k_unknown_type
              : args.back();
      args.back() = require_type_arg(found, *arg.value, ctx);
    }
  }
  return args;
}

auto checker::resolve_trait_args(const ast::trait_decl &trait,
                                 const ast::named_type &named,
                                 const resolve_ctx &ctx)
    -> std::vector<type_id> {
  return resolve_type_args(named.type_args, ctx, &trait.type_params);
}

// ==========================================================================
//  Struct / sum member queries with generic substitution
// ==========================================================================

/// Maps an instantiated user type's declared generic-parameter names to
/// the concrete argument ids it was instantiated with, for substituting
/// into field/variant-payload type expressions.
auto checker::param_bindings_for_instance(const type_entry &instance)
    -> type_scope {
  auto bindings = type_scope{};
  if (instance.decl == nullptr) {
    return bindings;
  }
  const auto &params = instance.decl->type_params;
  for (size_t i = 0; i < params.size(); ++i) {
    bindings.emplace(params[i].name, i < instance.args.size() ? instance.args[i]
                                                              : k_unknown_type);
  }
  return bindings;
}

/// Builds the resolve context for a struct field or sum variant payload
/// type: the instance's owning module, plus its generic-parameter
/// substitution.
auto checker::member_resolve_ctx(const type_entry &instance,
                                 const type_scope &bindings) -> resolve_ctx {
  return resolve_ctx{.module = index_.find_module(instance.module_name),
                     .param_bindings = &bindings,
                     .use_type_param_stack = false,
                     .quiet = true};
}

/// A member type can be written with a name its file imports (`inner:
/// shared[noisy]` under `use std.shared.shared`) or its module gives a
/// meaning (a functor's `DB.conn`). Read from wherever the checker last
/// stood, such a type is unknown, which leaves the type undroppable.
auto checker::declaring_scope_of(const ast::type_decl *decl,
                                 std::string_view module_name)
    -> declaring_scope {
  const auto *module =
      decl != nullptr ? index_.find_module(module_name) : nullptr;
  auto file = std::optional<file_id_type>{};
  if (module != nullptr) {
    if (const auto it = module->types.find(decl->name);
        it != module->types.end() && it->second.decl == decl) {
      file = it->second.file_id;
    }
  }
  if (module != nullptr && !decl->type_params.empty()) {
    note_type_projections(*decl, *module, file);
  }
  return {*this, module, file};
}

/// Returns the field list of a struct-kind instance, or `nullptr` if
/// `instance` is not a struct.
auto checker::struct_fields_of(const type_entry &instance)
    -> const std::vector<ast::struct_field> * {
  if (instance.kind != type_kind::struct_kind || instance.decl == nullptr ||
      instance.decl->definition == nullptr ||
      instance.decl->definition->kind != ast::node_kind::struct_type_def) {
    return nullptr;
  }
  return &ast::cast<const ast::struct_type_def>(*instance.decl->definition)
              .body.fields;
}

/// Looks up a field by name on a struct instance, resolving its declared
/// type with the instance's generic substitution applied. `nullopt` when
/// the field does not exist (distinct from `k_unknown_type`, which means
/// the field exists but has no annotation).
auto checker::struct_field_type(const type_entry &instance,
                                std::string_view name)
    -> std::optional<type_id> {
  const auto *fields = struct_fields_of(instance);
  if (fields == nullptr) {
    return std::nullopt;
  }
  for (const auto &field : *fields) {
    if (field.name == name) {
      if (field.type == nullptr) {
        return k_unknown_type;
      }
      const auto bindings = param_bindings_for_instance(instance);
      const auto scope =
      declaring_scope_of(instance.decl, instance.module_name);
      return member_type(instance, *field.type,
                         member_resolve_ctx(instance, bindings));
    }
  }
  return std::nullopt;
}

auto checker::struct_field_decl(const type_entry &instance,
                                std::string_view name)
    -> const ast::struct_field * {
  const auto *fields = struct_fields_of(instance);
  if (fields == nullptr) {
    return nullptr;
  }
  for (const auto &field : *fields) {
    if (field.name == name) {
      return &field;
    }
  }
  return nullptr;
}

/// Whether the code being checked may name what `module_name` declares
/// without `pub`: it is in that module or a descendant. A functor
/// instance's body is in two modules at once, the instance (whose own
/// declarations it uses) and the module that wrote the functor.
auto checker::sees_privates_of(std::string_view module_name) const -> bool {
  return is_same_or_descendant_module(file_.module_name_, module_name) ||
         is_same_or_descendant_module(visibility_module(), module_name);
}

auto checker::check_field_visible(const type_entry &instance,
                                  std::string_view name, source_span span)
    -> bool {
  const auto *field = struct_field_decl(instance, name);
  if (field == nullptr || field->visibility == ast::visibility::pub ||
      instance.decl == nullptr) {
    return true;
  }
  auto visible = false;
  if (field->visibility == ast::visibility::file) {
    const auto here = file_.file_id_;
    const auto scope =
      declaring_scope_of(instance.decl, instance.module_name);
    visible = file_.file_id_ == here;
  } else {
    visible = sees_privates_of(instance.module_name);
  }
  if (visible) {
    return true;
  }
  auto diag = diagnostic(
      diagnostic_level::error,
      std::format("the field `{}` of `{}` is private to {}", name,
                  instance.name,
                  field->visibility == ast::visibility::file
                      ? std::string("the file that declares it")
                      : std::format("module `{}`", instance.module_name)),
      file_.file_id_);
  diag.with_label(span, "this field is not `pub`");
  diag.with_note(
      "a field without `pub` can be read and written only by the module that "
      "declares its type, so that code elsewhere cannot break what the "
      "type's own functions keep true about it");
  diag.with_help(std::format("use the functions `{}` provides, or mark the "
                             "field `pub` in its declaration",
                             instance.name));
  emit_diag(diag);
  mark_error();
  return false;
}

auto checker::check_name_visible(const module_members *owner,
                                 const std::string &name, source_span span)
    -> bool {
  if (owner == nullptr || session_.semantic_index_ == nullptr) {
    return true;
  }
  const auto &index = *session_.semantic_index_;
  const auto sees = [&](std::string_view module) -> bool {
    return names_visible_member(index, owner->module_name, name, module,
                                file_.file_id_);
  };
  if (sees(file_.module_name_) || sees(visibility_module())) {
    return true;
  }
  auto found = diagnostic_bag{};
  emit_private_name(
      *find_module_scope_symbol(index, owner->module_name, name),
      owner->module_name,
      source_location{.file_id = file_.file_id_, .span = span}, found,
      file_has_errors_);
  for (const auto &hidden : found.diagnostics()) {
    emit_diag(hidden);
  }
  mark_error();
  return false;
}

auto checker::check_path_visible(const std::vector<std::string> &path,
                                 source_span span) -> bool {
  for (const auto &[owner, member] : readings_of_path(path)) {
    if (owner->declares(member)) {
      return check_name_visible(owner, member, span);
    }
  }
  return true;
}

namespace {

/// The module whose code, with that of its descendants, may call `decl` when
/// it is not `pub`. An `intrinsic def` is the runtime substrate its whole
/// library is built on (`std.mem` over `rt_alloc`, `std.fmt` over
/// `rt_str_concat`), so one is shared by the root module and every descendant:
/// all of `std`, and nothing outside it.
auto private_scope_of(const ast::func_decl &decl, std::string_view module_name)
    -> std::string_view {
  return decl.modifiers.is_intrinsic
             ? module_name.substr(0, module_name.find('.'))
             : module_name;
}

} // namespace

auto checker::sees_function(const ast::func_decl &decl,
                            std::string_view module_name,
                            file_id_type decl_file) const -> bool {
  switch (decl.visibility) {
  case ast::visibility::pub:
    return true;
  case ast::visibility::file:
    return file_.file_id_ == decl_file;
  default:
    return sees_privates_of(private_scope_of(decl, module_name));
  }
}

auto checker::check_function_visible(const ast::func_decl &decl,
                                     const std::string &module_name,
                                     file_id_type decl_file, source_span span,
                                     std::string_view why) -> bool {
  if (sees_function(decl, module_name, decl_file)) {
    return true;
  }
  const auto scope = private_scope_of(decl, module_name);
  auto diag = diagnostic(
      diagnostic_level::error,
      std::format("`{}` is private to {}", decl.name,
                  decl.visibility == ast::visibility::file
                      ? std::string("the file that declares it")
                      : std::format("module `{}`", scope)),
      file_.file_id_);
  diag.with_label(span, why.empty() ? std::string("this function is not `pub`")
                                    : std::string(why));
  diag.with_note(
      "a function without `pub` can be called only by the module that "
      "declares it, which may rely on what its callers there promise; a "
      "`machine` helper's bounds, for example");
  diag.with_help(
      decl.modifiers.is_intrinsic
          ? std::format("call the `{}` function built on it, or declare "
                        "`intrinsic def {}` in this module",
                        scope, decl.name)
          : std::format("call a `pub` function of `{}` instead, or mark "
                        "`{}` `pub` in its declaration",
                        module_name, decl.name));
  emit_diag(diag);
  mark_error();
  return false;
}

/// Returns the variant list of a sum-kind instance, or `nullptr` if
/// `instance` is not a sum type.
auto checker::sum_variants_of(const type_entry &instance)
    -> const std::vector<ast::sum_variant> * {
  if (instance.kind != type_kind::sum_kind || instance.decl == nullptr ||
      instance.decl->definition == nullptr ||
      instance.decl->definition->kind != ast::node_kind::sum_type_def) {
    return nullptr;
  }
  return &ast::cast<const ast::sum_type_def>(*instance.decl->definition)
              .body.variants;
}

/// Looks up a variant by name on a sum-type instance.
auto checker::find_variant(const type_entry &instance, std::string_view name)
    -> const ast::sum_variant * {
  const auto *variants = sum_variants_of(instance);
  if (variants == nullptr) {
    return nullptr;
  }
  for (const auto &variant : *variants) {
    if (variant.name == name) {
      return &variant;
    }
  }
  return nullptr;
}

/// Resolves a variant's payload types with the instance's generic
/// substitution applied.
auto checker::variant_payload_types(const type_entry &instance,
                                    const ast::sum_variant &variant)
    -> std::vector<type_id> {
  auto payload = std::vector<type_id>{};
  payload.reserve(variant.payload_types.size());
  const auto bindings = param_bindings_for_instance(instance);
  const auto ctx = member_resolve_ctx(instance, bindings);
  const auto scope =
      declaring_scope_of(instance.decl, instance.module_name);
  for (const auto &type : variant.payload_types) {
    payload.push_back(type != nullptr ? member_type(instance, *type, ctx)
                                      : k_unknown_type);
  }
  return payload;
}

/// Whether the fields or payloads of the struct or sum `instance` are written
/// with its type parameter at `index`. One they do not mention says something
/// about the value that its parts do not.
auto checker::parts_mention_param(const type_entry &instance,
                                  std::size_t index) -> bool {
  if (instance.decl == nullptr ||
      index >= instance.decl->type_params.size() ||
      instance.module_name == "std.sync") {
    return false;
  }
  const auto &name = instance.decl->type_params[index].name;
  auto found = false;
  const auto look = [&](const ast::node &node) -> bool {
    const auto *named = ast::as<const ast::named_type>(&node);
    found = found || (named != nullptr && !named->path.empty() &&
                      named->path.front() == name);
    return !found;
  };
  if (instance.kind == type_kind::struct_kind) {
    if (const auto *fields = struct_fields_of(instance)) {
      for (const auto &field : *fields) {
        if (field.type != nullptr) {
          ast::walk(*field.type, look);
        }
      }
    }
  } else if (instance.kind == type_kind::sum_kind) {
    if (const auto *variants = sum_variants_of(instance)) {
      for (const auto &variant : *variants) {
        for (const auto &payload : variant.payload_types) {
          if (payload != nullptr) {
            ast::walk(*payload, look);
          }
        }
      }
    }
  }
  return found;
}

/// Whether values of `id` can carry a borrow — see `type_classes::
/// borrow_bearing_types`: a view, a reference, a callable (a closure may
/// hold `&`/`&mut` captures), a generator or task (its frame holds its arguments'
/// borrows), or a type parameter other than one a category bounds to
/// builtin scalars (`T: numeric`), directly or through a
/// pointer inner type, array/tuple element, generic argument, struct
/// field, or sum-variant payload. A `str` is a view: it may borrow the
/// `string` it was lent from.
/// `visited` breaks recursive types (`type tree = { kids: list[tree] }`);
/// a genuine borrow is always reachable on an acyclic path, so cycle
/// edges may safely report "no borrow". With `params_bear` false, a type
/// parameter counts as carrying nothing: the question becomes whether the
/// type carries a borrow of its own, whatever its parameters turn out to be.
/// With `mutable_only`, the question is whether a value can hold a way to
/// change storage it does not own: a `&mut`, a mutable view, a callable or
/// coroutine (which may hold one), or a type parameter. A `&T` or shared
/// view counts as nothing, since nothing can be written through it.
auto checker::type_carries_borrow(type_id id,
                                  std::unordered_set<type_id> &visited,
                                  bool params_bear, bool mutable_only,
                                  const borrow_answers *known) -> bool {
  if (session_.types_.is_unknown(id) || id == k_error_type) {
    return false;
  }
  if (known != nullptr && known->bearing.contains(id)) {
    return true;
  }
  if ((known != nullptr && known->clear.contains(id)) ||
      !visited.insert(id).second) {
    return false;
  }
  if (session_.types_.entry(id).kind == type_kind::existential_kind) {
    const auto hidden = hidden_type(id);
    return session_.types_.is_unknown(hidden) ||
           type_carries_borrow(hidden, visited, params_bear, mutable_only,
                               known);
  }
  const auto &e = session_.types_.entry(id);
  if (e.kind == type_kind::type_param_kind) {
    // A parameter bounded by a category (`T: numeric`) is one of the builtin
    // scalars the category names, and those carry no borrow.
    if (const auto facts = declared_facts_.find(id);
        params_bear && facts != declared_facts_.end() &&
        facts->second.domain.has_value()) {
      const auto domain = *facts->second.domain;
      return std::ranges::any_of(domain, [&](type_id member) -> bool {
        return type_carries_borrow(member, visited, params_bear,
                                   mutable_only, known);
      });
    }
    return params_bear;
  }
  if (mutable_only &&
      ((e.kind == type_kind::ref_kind && !e.is_mut) ||
       (session_.types_.bears_as_view(id) &&
        !session_.types_.is_mut_view(id)))) {
    return false;
  }
  if (session_.types_.bears_as_view(id) || e.kind == type_kind::ref_kind ||
      e.kind == type_kind::fn_kind || e.kind == type_kind::param_app_kind ||
      (e.kind == type_kind::builtin_generic_kind &&
       (e.name == "generator" || e.name == "task"))) {
    return true;
  }
  if (e.result != k_unknown_type &&
      type_carries_borrow(e.result, visited, params_bear, mutable_only, known)) {
    return true;
  }
  for (std::size_t i = 0; i < e.args.size(); ++i) {
    // What a value holds of `T` can stand behind a `&` (`src: &list[T]`),
    // which the fields and payloads below say.
    if (mutable_only && parts_mention_param(e, i)) {
      continue;
    }
    if (type_carries_borrow(e.args[i], visited, params_bear, mutable_only,
                            known)) {
      return true;
    }
  }
  if (e.kind == type_kind::struct_kind) {
    if (const auto *fields = struct_fields_of(e)) {
      for (const auto &field : *fields) {
        const auto ft = struct_field_type(e, field.name);
        if (ft.has_value() &&
            type_carries_borrow(*ft, visited, params_bear, mutable_only, known)) {
          return true;
        }
      }
    }
  } else if (e.kind == type_kind::sum_kind) {
    if (const auto *variants = sum_variants_of(e)) {
      for (const auto &variant : *variants) {
        for (const auto payload : variant_payload_types(e, variant)) {
          if (type_carries_borrow(payload, visited, params_bear,
                                  mutable_only, known)) {
            return true;
          }
        }
      }
    }
  }
  return false;
}

/// Classifies every interned `type_id` with `type_carries_borrow`, for
/// `type_classes::borrow_bearing_types`. Snapshots the table size first: a
/// struct/sum query may intern further types via `resolve_type`, but ids are
/// dense and existing entries are stable, and no expression the ownership
/// checker queries can have a type minted only during this walk.
/// With `params_bear` false, computes `type_classes::
/// own_borrow_bearing_types` instead. `snapshot` is the table size to
/// classify up to, shared by both sets.
auto checker::compute_borrow_bearing_types(std::size_t snapshot,
                                           bool params_bear, bool mutable_only)
    -> std::unordered_set<type_id> {
  // A walk that finds no borrow has seen every part of the type, so none of
  // those parts carries one either. Without this, a chain of types costs the
  // square of its length.
  auto known = borrow_answers{};
  for (std::size_t raw = 0; raw < snapshot; ++raw) {
    const auto id = static_cast<type_id>(raw);
    auto visited = std::unordered_set<type_id>{};
    if (type_carries_borrow(id, visited, params_bear, mutable_only, &known)) {
      known.bearing.insert(id);
    } else {
      known.clear.insert(visited.begin(), visited.end());
    }
  }
  return std::move(known.bearing);
}

auto checker::type_holds_cell(type_id id, std::unordered_set<type_id> &visited)
    -> bool {
  if (session_.types_.is_unknown(id) || id == k_error_type ||
      !visited.insert(id).second) {
    return false;
  }
  const auto e = session_.types_.entry(id); // copy: resolving may intern
  if (e.kind == type_kind::struct_kind && e.module_name == "std.sync" &&
      // Its value is an integer, though only its methods say so.
      e.name != "atomic") {
    return std::ranges::any_of(e.args, [&](type_id arg) -> bool {
      auto seen = std::unordered_set<type_id>{};
      return type_carries_borrow(arg, seen, /*params_bear=*/true,
                                 /*mutable_only=*/false);
    });
  }
  const auto holds = [&](type_id part) -> bool {
    return type_holds_cell(part, visited);
  };
  if ((e.result != k_unknown_type && holds(e.result)) ||
      std::ranges::any_of(e.args, holds)) {
    return true;
  }
  if (e.kind == type_kind::struct_kind) {
    if (const auto *fields = struct_fields_of(e)) {
      for (const auto &field : *fields) {
        const auto type = struct_field_type(e, field.name);
        if (type.has_value() && holds(*type)) {
          return true;
        }
      }
    }
  } else if (e.kind == type_kind::sum_kind) {
    if (const auto *variants = sum_variants_of(e)) {
      for (const auto &variant : *variants) {
        if (std::ranges::any_of(variant_payload_types(e, variant), holds)) {
          return true;
        }
      }
    }
  }
  return false;
}

auto checker::compute_cell_types(std::size_t snapshot)
    -> std::unordered_set<type_id> {
  auto result = std::unordered_set<type_id>{};
  for (std::size_t raw = 0; raw < snapshot; ++raw) {
    const auto id = static_cast<type_id>(raw);
    auto visited = std::unordered_set<type_id>{};
    if (type_holds_cell(id, visited)) {
      result.insert(id);
    }
  }
  return result;
}

/// Adds to `out` what the references and views in `id`'s own structure may
/// point at (`type_classes::pointee_types`).
auto checker::collect_pointees(type_id id, std::unordered_set<type_id> &visited,
                               std::vector<type_id> &out) -> void {
  // An implicit generic's parameter types (`def first(a, b)`) are type
  // variables, and stand for its type parameters.
  if (session_.types_.entry(id).kind == type_kind::type_var_kind) {
    return;
  }
  if (session_.types_.is_unknown(id) || id == k_error_type) {
    out.push_back(k_unknown_type);
    return;
  }
  if (!visited.insert(id).second) {
    return;
  }
  const auto &e = session_.types_.entry(id);
  if (e.kind == type_kind::type_param_kind) {
    return;
  }
  if (e.kind == type_kind::fn_kind || e.kind == type_kind::param_app_kind ||
      (e.kind == type_kind::builtin_generic_kind &&
       (e.name == "generator" || e.name == "task"))) {
    out.push_back(k_unknown_type);
    return;
  }
  if (e.kind == type_kind::ref_kind) {
    out.push_back(e.result);
    collect_pointees(e.result, visited, out);
    return;
  }
  // A `str` views the bytes of a `string` (or static bytes).
  if (session_.types_.is_str(id)) {
    out.push_back(session_.types_.builtin("byte"));
    return;
  }
  if (session_.types_.is_view(id)) {
    if (e.args.empty()) {
      out.push_back(k_unknown_type);
    }
    for (const auto arg : e.args) {
      out.push_back(arg);
      collect_pointees(arg, visited, out);
    }
    return;
  }
  if (e.result != k_unknown_type) {
    collect_pointees(e.result, visited, out);
  }
  const auto args = e.args; // copy: resolving fields may intern
  for (const auto arg : args) {
    collect_pointees(arg, visited, out);
  }
  if (e.kind == type_kind::struct_kind) {
    if (const auto *fields = struct_fields_of(e)) {
      for (const auto &field : *fields) {
        if (const auto ft = struct_field_type(session_.types_.entry(id),
                                              field.name)) {
          collect_pointees(*ft, visited, out);
        }
      }
    }
  } else if (e.kind == type_kind::sum_kind) {
    if (const auto *variants = sum_variants_of(e)) {
      for (const auto &variant : *variants) {
        for (const auto payload :
             variant_payload_types(session_.types_.entry(id), variant)) {
          collect_pointees(payload, visited, out);
        }
      }
    }
  }
}

/// Adds to `out` `id` and every type a value of it owns
/// (`type_classes::owned_components`).
auto checker::collect_components(type_id id,
                                 std::unordered_set<type_id> &visited,
                                 std::vector<type_id> &out) -> void {
  if (session_.types_.entry(id).kind == type_kind::type_var_kind) {
    out.push_back(id);
    return;
  }
  if (session_.types_.is_unknown(id) || id == k_error_type) {
    out.push_back(k_unknown_type);
    return;
  }
  if (!visited.insert(id).second) {
    return;
  }
  out.push_back(id);
  const auto &e = session_.types_.entry(id);
  // What a callable or coroutine owns is reachable only by running it.
  if (e.kind == type_kind::type_param_kind || e.kind == type_kind::ref_kind ||
      e.kind == type_kind::fn_kind || session_.types_.bears_as_view(id) ||
      (e.kind == type_kind::builtin_generic_kind &&
       (e.name == "generator" || e.name == "task"))) {
    return;
  }
  if (e.kind == type_kind::param_app_kind) {
    out.push_back(k_unknown_type);
    return;
  }
  if (e.result != k_unknown_type) {
    collect_components(e.result, visited, out);
  }
  const auto args = e.args; // copy: resolving fields may intern
  for (const auto arg : args) {
    collect_components(arg, visited, out);
  }
  if (e.kind == type_kind::struct_kind) {
    if (const auto *fields = struct_fields_of(e)) {
      for (const auto &field : *fields) {
        if (const auto ft = struct_field_type(session_.types_.entry(id),
                                              field.name)) {
          collect_components(*ft, visited, out);
        }
      }
    }
  } else if (e.kind == type_kind::sum_kind) {
    if (const auto *variants = sum_variants_of(e)) {
      for (const auto &variant : *variants) {
        for (const auto payload :
             variant_payload_types(session_.types_.entry(id), variant)) {
          collect_components(payload, visited, out);
        }
      }
    }
  }
}

auto checker::compute_reach_types(
    std::size_t snapshot, const std::unordered_set<type_id> &own_bearing,
    type_classes &out) -> void {
  out.pointee_types.clear();
  out.owned_components.clear();
  const auto sorted = [](std::vector<type_id> v) {
    std::ranges::sort(v);
    const auto [first, last] = std::ranges::unique(v);
    v.erase(first, last);
    return v;
  };
  for (std::size_t raw = 0; raw < snapshot; ++raw) {
    const auto id = static_cast<type_id>(raw);
    if (own_bearing.contains(id)) {
      auto visited = std::unordered_set<type_id>{};
      auto pointees = std::vector<type_id>{};
      collect_pointees(id, visited, pointees);
      out.pointee_types.emplace(id, sorted(std::move(pointees)));
    }
    auto visited = std::unordered_set<type_id>{};
    auto components = std::vector<type_id>{};
    collect_components(id, visited, components);
    out.owned_components.emplace(id, sorted(std::move(components)));
  }
}

/// Whether `id`'s own `impl drop` resolves, and if so to what — the leaf
/// case `resolve_drop_plan` recurses down to. Mirrors `require_operand_
/// trait`'s struct/sum handling (`trait_method`, then
/// `instantiate_impl_method_for` for a per-instance generic impl), but
/// unconditionally rather than gated on an operator expression's
/// `wire_dispatch` — every droppable type's own drop must be resolved
/// here, not just the ones an operator happens to touch.
auto checker::resolve_own_drop(type_id id) -> std::optional<resolved_callee> {
  const auto entry = session_.types_.entry(id); // copy: may intern below
  const auto *method =
      entry.decl != nullptr
          ? trait_method(id, standard_trait("drop"), {}, "drop")
          : nullptr;
  if (method == nullptr || method->decl->params.empty() ||
      param_name_of(method->decl->params.front()) != "self") {
    return std::nullopt;
  }
  const auto *callee =
      instantiate_impl_method_for(*entry.decl, *method, entry, id);
  return resolved_callee{.decl = callee != nullptr ? callee : method->decl,
                         .owner_module = method->owner->module_name,
                         .impl_target_type =
                             callee != nullptr ? "" : entry.name};
}

/// Whether `id` is droppable — has its own `impl drop`, or (struct only) a
/// field that is; see `drop_plan` in types.h. `visiting` is the current
/// recursion path, not a global "already seen" set — a sibling field of
/// the same type as an earlier one must still be evaluated on its own, so
/// entries are erased on the way back out, unlike `type_carries_borrow`'s
/// `visited` (safe there only because that query is monotonic: once any
/// branch answers "true", nothing downstream needs re-exploring). Cycle
/// detection here is defense-in-depth rather than an expected case — a
/// struct cannot directly contain itself by value, only through `*T`/
/// `ref`, neither of which is ever droppable.
auto checker::resolve_drop_plan(type_id id,
                                std::unordered_set<type_id> &visiting)
    -> std::optional<drop_plan> {
  if (session_.types_.is_unknown(id) || id == k_error_type) {
    return std::nullopt;
  }
  const auto &entry = session_.types_.entry(id);
  if (entry.kind == type_kind::builtin_generic_kind &&
      (entry.name == "generator" || entry.name == "task")) {
    // What a generator's body still owns depends on where it is
    // suspended, so every generator (and task, which is one) is dropped by
    // cancelling it.
    return drop_plan{.cancels_generator = true};
  }
  if (entry.kind == type_kind::fn_kind) {
    // What a closure's environment owns depends on the lambda that made
    // it, so every `fn` value is dropped through the glue it carries.
    return drop_plan{.closure_glue = session_.closure_glue_type_};
  }
  if (entry.kind == type_kind::array_kind) {
    // An array owns its elements, so it needs a drop exactly when they do.
    if (!entry.array_size.has_value() || *entry.array_size == 0 ||
        !visiting.insert(id).second) {
      return std::nullopt;
    }
    const auto element = entry.result;
    const auto length = *entry.array_size;
    const auto inner = resolve_drop_plan(element, visiting);
    visiting.erase(id);
    if (!inner.has_value()) {
      return std::nullopt;
    }
    return drop_plan{.element = element,
                     .element_pointer = session_.types_.ptr_to(element, true),
                     .length = length};
  }
  if (entry.kind == type_kind::tuple_kind) {
    // A tuple owns its members, so it needs a drop exactly when one of them
    // does. Members are named by position ("0", "1", ...), as `t.0` names
    // them in a moved path.
    if (!visiting.insert(id).second) {
      return std::nullopt;
    }
    auto plan = drop_plan{};
    const auto members = entry.args; // copy: resolving may intern
    for (std::size_t i = 0; i < members.size(); ++i) {
      if (resolve_drop_plan(members[i], visiting).has_value()) {
        plan.droppable_fields.emplace_back(std::to_string(i), members[i]);
      }
    }
    visiting.erase(id);
    if (plan.droppable_fields.empty()) {
      return std::nullopt;
    }
    return plan;
  }
  const auto is_prelude_sum =
      entry.kind == type_kind::builtin_generic_kind &&
      ((entry.name == "option" && entry.args.size() == 1) ||
       (entry.name == "result" && entry.args.size() == 2));
  if (entry.kind != type_kind::struct_kind &&
      entry.kind != type_kind::sum_kind && !is_prelude_sum) {
    return std::nullopt;
  }
  if (!visiting.insert(id).second) {
    return std::nullopt;
  }
  auto plan = drop_plan{.own_drop = resolve_own_drop(id)};
  if (plan.own_drop.has_value()) {
    const auto &own = *plan.own_drop;
    plan.own_drop_name = function_name(
        *own.decl, own.owner_module,
        own.impl_target_type.empty()
            ? own.decl->name
            : std::format("{}::{}", own.impl_target_type, own.decl->name));
  }
  if (is_prelude_sum) {
    // `option`/`result` have no declaration to read variants from; their
    // payloads are the generic arguments. `some`/`ok` hold `args[0]`,
    // `err` holds `args[1]`.
    const auto variants =
        entry.name == "option"
            ? std::vector<std::pair<std::string, type_id>>{{"some",
                                                            entry.args[0]}}
            : std::vector<std::pair<std::string, type_id>>{
                  {"ok", entry.args[0]}, {"err", entry.args[1]}};
    for (const auto &[variant, payload] : variants) {
      if (resolve_drop_plan(payload, visiting).has_value()) {
        plan.variant_drops.push_back(
            variant_drop{.variant = variant,
                         .arity = 1,
                         .droppable_payloads = {{0, payload}}});
      }
    }
  }
  if (entry.kind == type_kind::sum_kind) {
    if (const auto *variants = sum_variants_of(entry)) {
      for (const auto &variant : *variants) {
        auto vd = variant_drop{.variant = variant.name,
                               .arity = variant.payload_types.size()};
        const auto payloads = variant_payload_types(entry, variant);
        for (size_t i = 0; i < payloads.size(); ++i) {
          if (resolve_drop_plan(payloads[i], visiting).has_value()) {
            vd.droppable_payloads.emplace_back(i, payloads[i]);
          }
        }
        if (!vd.droppable_payloads.empty()) {
          plan.variant_drops.push_back(std::move(vd));
        }
      }
    }
  }
  if (entry.kind == type_kind::struct_kind) {
    if (const auto *fields = struct_fields_of(entry)) {
      for (const auto &field : *fields) {
        const auto field_type = struct_field_type(entry, field.name);
        if (field_type.has_value() &&
            resolve_drop_plan(*field_type, visiting).has_value()) {
          plan.droppable_fields.emplace_back(field.name, *field_type);
        }
      }
    }
  }
  visiting.erase(id);
  if (!plan.own_drop.has_value() && plan.droppable_fields.empty() &&
      plan.variant_drops.empty()) {
    return std::nullopt;
  }
  return plan;
}

/// Populates `session_.drop_plans_` for `checker_output::drop_plans`. Run once,
/// over the whole type table, from `checker::finish` — mirroring `compute_
/// borrow_bearing_types` immediately above: a struct/sum type's droppability
/// depends on its fields' resolved types, which needs the same per-
/// instance generic substitution `struct_field_type` does, so this can't
/// run any earlier than the type table being essentially final.
/// Whether `id` mentions an inference variable anywhere inside it.
///
/// Such a type is not a type of the program. It is a `list[?a]` the checker
/// built while an empty `[]` was waiting to be pinned (phase 8), and it
/// stays interned afterwards even though the variable it names has since
/// been solved. Anything that enumerates *every* interned type has to skip
/// it, or it asks for the drop plan of a type no value ever has — which
/// mints `list::drop$list___`, a function the backends are told to compile
/// and nothing ever compiles.
auto checker::mentions_type_var(type_id id, std::unordered_set<type_id> &seen)
    -> bool {
  if (!seen.insert(id).second) {
    return false;
  }
  const auto entry = session_.types_.entry(id); // copy: recursion may intern
  if (entry.kind == type_kind::type_var_kind) {
    return true;
  }
  for (const auto arg : entry.args) {
    if (mentions_type_var(arg, seen)) {
      return true;
    }
  }
  return entry.result != id && mentions_type_var(entry.result, seen);
}

/// `mentions_type_var` without the caller having to supply the scratch set.
auto checker::mentions_type_var(type_id id) -> bool {
  auto seen = std::unordered_set<type_id>{};
  return mentions_type_var(id, seen);
}

/// Every metavariable `id` mentions, in first-seen order — what an
/// obligation watches, so it is retried exactly when one of them gains a
/// solution and never otherwise.
auto checker::collect_type_vars(type_id id, std::vector<type_id> &out,
                                std::unordered_set<type_id> &seen) -> void {
  if (!seen.insert(id).second) {
    return;
  }
  const auto entry = session_.types_.entry(id); // copy: recursion may intern
  if (entry.kind == type_kind::type_var_kind &&
      std::ranges::find(out, id) == out.end()) {
    out.push_back(id);
  }
  for (const auto arg : entry.args) {
    collect_type_vars(arg, out, seen);
  }
  if (entry.result != id) {
    collect_type_vars(entry.result, out, seen);
  }
}

/// Interns the settled form of every type that still names an inference
/// variable.
///
/// The records keep the types as the checker wrote them, and the emitter
/// settles each one it reads. A type whose settled form nothing interned
/// while checking (`bag[list[?a]]` for `bag { v: [3] }`, solved to
/// `bag[list[int32]]` only once the literal's leaf defaults) would then
/// first appear during emission, after the drop plans were computed, and
/// a value of it would never be dropped. Settling them here, before
/// `resolve_every_drop_plan`, gives each one its plan.
auto checker::settle_interned_types() -> void {
  const auto snapshot = session_.types_.count();
  for (std::size_t raw = 0; raw < snapshot; ++raw) {
    const auto id = static_cast<type_id>(raw);
    if (mentions_type_var(id) || mentions_existential(id)) {
      static_cast<void>(lowering_type(id));
    }
  }
}

/// Resolves the drop plan of every type, and checks the functions the plans
/// call. The body of a `drop` may use types nothing named before
/// (`mk[T](x: &T)` making an `h[&T]`), which need plans of their own, so this
/// repeats until a round adds no type.
auto checker::resolve_every_drop_plan() -> void {
  // Each round is one more `drop` that led to a new type. The chain ends in
  // a few, unless each one makes a larger type than the last.
  constexpr auto k_max_rounds = 32;
  auto first = std::size_t{0};
  for (auto round = 0; first != session_.types_.count(); ++round) {
    const auto start = first;
    first = session_.types_.count();
    if (round == k_max_rounds) {
      report_endless_drops(start);
      return;
    }
    resolve_members_from(start);
    if (!nesting_reported_) {
      resolve_drop_plans_from(start);
    }
    if (nesting_reported_) {
      return; // The functions would be checked at types that are errors.
    }
    // Nothing else flushes what these requests queue: `run_impl` has
    // finished, and a function named here and never checked would reach the
    // backends without a body.
    flush_deferred();
    settle_interned_types();
  }
}

/// Resolves the drop plan of every type interned from `first` on — the
/// part of the table compile-time lowering has not seen yet, when it calls
/// this in the middle of checking.
auto checker::resolve_drop_plans_from(std::size_t first) -> void {
  session_.closure_glue_type_ =
      session_.types_.fn_of({}, session_.types_.builtin("unit"));
  const auto snapshot = session_.types_.count();
  for (std::size_t raw = first; raw < snapshot; ++raw) {
    const auto id = static_cast<type_id>(raw);
    auto scratch = std::unordered_set<type_id>{};
    if (mentions_type_var(id, scratch)) {
      continue;
    }
    auto visiting = std::unordered_set<type_id>{};
    const auto missing_before = cache_.missing_constants_;
    if (auto plan = resolve_drop_plan(id, visiting);
        plan.has_value() && cache_.missing_constants_ == missing_before) {
      session_.drop_plans_.emplace(id, std::move(*plan));
    }
  }
}

/// Records the concrete members of every closed struct and sum instance.
/// Resolving a member can intern a type the table has not seen (a field typed
/// `list[pair[int32]]` names an instance nothing else used), so the walk
/// re-reads the table size each step and covers those too.
///
/// Types that mention an inference variable or a generic parameter are
/// skipped: they are not types of the program, and a layout query for one is
/// reported as an unresolved type rather than answered from a template.
auto checker::compute_aggregate_shapes() -> aggregate_shapes {
  auto shapes = aggregate_shapes{};
  add_aggregate_shapes(shapes, /*settled_only=*/false);
  return shapes;
}

/// The members of every struct and sum type that mentions a template
/// parameter and no inference variable (`pair[T]` inside a generic body),
/// in terms of those parameters, for `checker_output::open_shapes`. Only the
/// typed core reads them. Run after `compute_aggregate_shapes`.
auto checker::compute_open_aggregate_shapes() -> aggregate_shapes {
  auto shapes = aggregate_shapes{};
  add_aggregate_shapes(shapes, /*settled_only=*/false, /*open=*/true);
  return shapes;
}

auto checker::add_aggregate_shapes(aggregate_shapes &shapes, bool settled_only,
                                   bool open) -> void {
  const auto surveying = std::exchange(cache_.surveying_types_, true);
  for (std::size_t raw = 0; raw < session_.types_.count(); ++raw) {
    const auto id = static_cast<type_id>(raw);
    if (shapes.contains(id)) {
      continue;
    }
    const auto entry = session_.types_.entry(id); // copy: resolving may intern
    const auto is_prelude_sum =
        entry.kind == type_kind::builtin_generic_kind &&
        ((entry.name == "option" && entry.args.size() == 1) ||
         (entry.name == "result" && entry.args.size() == 2));
    if (entry.kind != type_kind::struct_kind &&
        entry.kind != type_kind::sum_kind && !is_prelude_sum) {
      continue;
    }
    if (mentions_type_var(id) || mentions_template_param(id) != open) {
      continue;
    }
    auto shape = aggregate_shape{};
    const auto missing_before = cache_.missing_constants_;
    if (is_prelude_sum) {
      const auto settled = [&](type_id arg) -> type_id {
        return lowering_type(arg);
      };
      if (entry.name == "option") {
        shape.variants.push_back(
            variant_shape{.name = "some", .payload = {settled(entry.args[0])}});
        shape.variants.push_back(variant_shape{.name = "none", .payload = {}});
      } else {
        shape.variants.push_back(
            variant_shape{.name = "ok", .payload = {settled(entry.args[0])}});
        shape.variants.push_back(
            variant_shape{.name = "err", .payload = {settled(entry.args[1])}});
      }
    } else if (entry.kind == type_kind::struct_kind) {
      const auto *fields = struct_fields_of(entry);
      if (fields == nullptr) {
        continue;
      }
      shape.packed = entry.decl != nullptr && entry.decl->modifiers.is_packed;
      for (const auto &field : *fields) {
        const auto type = struct_field_type(entry, field.name);
        shape.fields.push_back(
            field_shape{.name = field.name,
                        .type = lowering_type(type.value_or(k_unknown_type))});
      }
    } else {
      const auto *variants = sum_variants_of(entry);
      if (variants == nullptr) {
        continue;
      }
      for (const auto &variant : *variants) {
        auto payload = variant_payload_types(entry, variant);
        for (auto &type : payload) {
          type = lowering_type(type);
        }
        shape.variants.push_back(
            variant_shape{.name = variant.name, .payload = std::move(payload)});
      }
    }
    if (settled_only) {
      const auto is_open = [&](type_id type) {
        return session_.types_.is_unknown(type);
      };
      const auto open_field =
          std::ranges::any_of(shape.fields, is_open, &field_shape::type);
      const auto open_variant = std::ranges::any_of(
          shape.variants, [&](const variant_shape &variant) {
            return std::ranges::any_of(variant.payload, is_open);
          });
      if (open_field || open_variant) {
        continue;
      }
    }
    if (cache_.missing_constants_ == missing_before) {
      shapes.emplace(id, std::move(shape));
    }
  }
  cache_.surveying_types_ = surveying;
}

// ==========================================================================
//  Function signatures
// ==========================================================================

/// Returns a parameter's bound name if it is a simple identifier
/// pattern, or an empty string for a destructuring parameter pattern.
auto checker::param_name_of(const ast::param &param) -> std::string {
  if (param.pattern != nullptr &&
      param.pattern->kind == ast::node_kind::binding_pattern) {
    return ast::cast<const ast::binding_pattern>(*param.pattern).name;
  }
  return {};
}

/// Returns `decl`'s parameter types with unannotated, non-`self`
/// parameters filled in from local body-usage inference where possible
/// (`param_usage_inferrer` above); indices align 1:1 with `decl.params`.
/// Annotated parameters and `self` are untouched by this cache — callers
/// still resolve those the way they always have. Generic functions,
/// `pub` functions (which must annotate everything already), and a
/// function already being inferred higher up the call stack (recursion
/// guard) skip inference and simply report `k_unknown_type`, identical
/// to today's behavior.
auto checker::param_types_for(const ast::func_decl &decl,
                              const module_members *owner)
    -> const std::vector<type_id> & {
  if (const auto it = cache_.inferred_param_types_.find(&decl);
      it != cache_.inferred_param_types_.end()) {
    return it->second;
  }
  auto &stored = cache_.inferred_param_types_
                     .emplace(&decl, std::vector<type_id>(decl.params.size(),
                                                          k_unknown_type))
                     .first->second;
  (void)owner;
  if (!has_unannotated_params(decl)) {
    return stored;
  }
  // One leaf per unannotated parameter, in the session store. The body's
  // own uses solve it — the same solver every other leaf has — and a
  // caller that meets it earlier ties its argument to it. Nothing here
  // walks the body.
  for (size_t i = 0; i < decl.params.size(); ++i) {
    const auto &param = decl.params[i];
    const auto name = param_name_of(param);
    if (param.type_annotation != nullptr || name.empty() ||
        (i == 0 && name == "self")) {
      continue;
    }
    stored[i] = leaf_ctxt_.fresh_type(
        std::format("the type of parameter `{}`", name),
        source_location{.file_id = file_.file_id_, .span = param.span});
  }
  return stored;
}

/// Whether `decl` has an unannotated, non-`self` parameter to infer from
/// its body. `pub` functions must annotate everything.
auto checker::has_unannotated_params(const ast::func_decl &decl) -> bool {
  if (decl.visibility == ast::visibility::pub) {
    return false;
  }
  for (size_t i = 0; i < decl.params.size(); ++i) {
    const auto name = param_name_of(decl.params[i]);
    if (decl.params[i].type_annotation == nullptr && !name.empty() &&
        !(i == 0 && name == "self")) {
      return true;
    }
  }
  return false;
}

/// The rigid `type_param` stand-ins a declaration's signature resolves
/// against: its own parameters, plus — when it is a method — those of the
/// `impl` or `extend` block enclosing it, which are equally in scope over the
/// signature and are the only thing distinguishing `impl[T] ... for
/// holder[T]` from an impl for one concrete instantiation.
auto checker::generic_param_bindings(
    const ast::func_decl &decl,
    const std::vector<ast::type_param> *enclosing_block_params) -> type_scope {
  note_projections(decl, enclosing_block_params);
  // A trait's parameters in its default are what the impl gives them, also
  // where the impl's block has a parameter of the same name.
  auto bindings = type_scope{};
  if (const auto self = method_selves_.find(&decl);
      self != method_selves_.end()) {
    bindings = default_trait_params(self->second);
  }
  const auto seed = [&](const ast::type_param &type_param) -> void {
    if (!type_param.name.empty()) {
      bindings.emplace(
          type_param.name,
          session_.types_.type_param(
              type_param.name, type_param.higher_kinded_arity, &type_param));
    }
  };
  if (enclosing_block_params != nullptr) {
    for (const auto &type_param : *enclosing_block_params) {
      seed(type_param);
    }
  }
  // Order between the two is immaterial: a method parameter shadowing an
  // impl one of the same name resolves to a `type_param` stand-in that is
  // interned identically either way. What matters is only that both sets
  // are present.
  for (const auto &type_param : decl.type_params) {
    seed(type_param);
  }
  return bindings;
}

/// Normalizes a function declaration's parameter list into
/// `fn_param_info`s with their types resolved against the function's own
/// generic parameters. `skip_self` drops a leading `self` parameter,
/// since call-argument checking never expects the caller to pass it.
///
/// `enclosing_block_params` seeds the enclosing `impl`/`extend` block's
/// parameters as well. A method of `impl[T] get_it[T] for holder[T]`
/// mentions `T` in its signature without declaring it — the parameter
/// belongs to the block — so resolving the signature against
/// `decl.type_params` alone leaves `T` unresolvable, and the method reads as
/// if it had no generic content at all.
auto checker::signature_params(
    const ast::func_decl &decl, const module_members *owner, bool skip_self,
    const std::vector<ast::type_param> *enclosing_block_params)
    -> std::vector<fn_param_info> {
  auto param_bindings = generic_param_bindings(decl, enclosing_block_params);
  const auto ctx = resolve_ctx{.module = owner,
                               .param_bindings = &param_bindings,
                               .use_type_param_stack = false,
                               .quiet = true};

  const auto &inferred = param_types_for(decl, owner);
  auto params = std::vector<fn_param_info>{};
  params.reserve(decl.params.size());
  for (size_t i = 0; i < decl.params.size(); ++i) {
    const auto &param = decl.params[i];
    auto name = param_name_of(param);
    if (i == 0 && skip_self && name == "self") {
      continue;
    }
    auto type = k_unknown_type;
    if (param.type_annotation != nullptr) {
      type = in_declaring_context(decl, [&] -> type_id {
        return resolve_type(*param.type_annotation, ctx);
      });
    } else if (i < inferred.size()) {
      type = inferred[i];
      // A caller gets its own copy of an unannotated parameter's leaf, so
      // `double(3)` and `double(3.5)` each choose at their own call rather
      // than the first pinning the shared one the body is checked against.
      // Always, once the body is known to leave it open: the body's leaf
      // is then the implicit type parameter, and a later default of it
      // answers nothing about a call.
      if (type != k_unknown_type && !name.empty()) {
        const auto settled = leaf_ctxt_.zonk(type);
        const auto classified = open_param_decls_.find(&decl);
        const auto generic =
            classified != open_param_decls_.end() && classified->second;
        type = !generic && !mentions_type_var(settled)
                   ? settled
                   : leaf_ctxt_.fresh_type(
                         std::format("the type of parameter `{}` at this call",
                                     name),
                         source_location{.file_id = file_.file_id_,
                                         .span = param.span});
      }
    }
    params.push_back(fn_param_info{
        .name = name,
        .type = type,
        .has_default = param.default_value != nullptr,
        .span = param.span,
        .default_value = param.default_value.get(),
    });
  }
  return params;
}

/// Folds one returned value's type into the inferred return type. The
/// first fixes it; each later one must agree, which also pins a literal's
/// leaf to the width an earlier `return` gave it. A `never` path says
/// nothing about the result.
auto checker::note_inferred_return(type_id found, source_span span,
                                   const ast::node *site) -> void {
  if (session_.types_.entry(found).name == "never") {
    return;
  }
  if (!function_.inferred_return_seen_) {
    function_.inferred_return_seen_ = true;
    function_.inferred_return_ = found;
    return;
  }
  tell_open_literals(function_.inferred_return_, found);
  type_mismatch(span, function_.inferred_return_, found,
                "as a result of this function, like its other returns",
                nullptr, site);
}

auto checker::expect_inferred_return(const ast::node &value) -> type_id {
  if (!function_.inferring_return_ ||
      typed_by(value) == type_source::itself) {
    return k_unknown_type;
  }
  if (!function_.inferred_return_seen_) {
    return open_literal_type(value);
  }
  const auto known = settle(function_.inferred_return_);
  return is_open_value(known) || mentions_type_var(known) ||
                 literal_takes_type(value, known)
             ? known
             : k_unknown_type;
}

auto checker::expect_inferred_tail(const ast::ptr_vec<ast::node> &stmts)
    -> type_id {
  if (stmts.empty() || stmts.back() == nullptr ||
      stmts.back()->kind == ast::node_kind::return_stmt ||
      !block_provides_function_value(stmts)) {
    return k_unknown_type;
  }
  const auto expected = expect_inferred_return(*stmts.back());
  if (expected != k_unknown_type) {
    function_.inferred_return_seen_ = true;
    function_.inferred_return_ = expected;
  }
  return expected;
}

/// The return type of a function declared without one, taken from its
/// body (`spec/specification/01-core/04-functions.md`). A callee written
/// after its caller is checked now, in its own module and file, and skipped
/// when its turn comes; a call back into a body still being checked, or into
/// one that waits for it, sees a leaf that the body's returns answer.
auto checker::inferred_return_of(const ast::func_decl &decl,
                                 const module_members *owner) -> type_id {
  const auto found = inferred_returns_.find(&decl);
  if (found != inferred_returns_.end()) {
    return found->second;
  }
  if (owner == nullptr || decl.modifiers.is_generator ||
      decl.modifiers.is_intrinsic || decl.has_error ||
      (decl.body_expr == nullptr && decl.body_stmts.empty())) {
    return k_unknown_type;
  }
  if (bodies_in_progress_.contains(&decl) ||
      !return_inference_started_.insert(&decl).second) {
    // What a call gives depends on whether the body can fail, which is not
    // known while the body is being checked.
    if (decl.modifiers.is_async && !is_entry_main(decl)) {
      if (cyclic_tasks_.insert(&decl).second) {
        error_with_help(
            decl.span,
            std::format("`{}` needs a return type, because its body calls "
                        "`{}` again",
                        decl.name, decl.name),
            "what this returns depends on itself",
            "Write what the function returns, like `-> int32`, or `-> unit` "
            "if it returns nothing.");
      }
      return k_error_type;
    }
    // The body that asks belongs to the callee's group.
    if (!result_frames_.empty()) {
      auto &reaches = result_frames_.back().reaches;
      const auto frame =
          std::ranges::find(result_frames_, &decl, &result_frame::decl);
      const auto waiting =
          std::ranges::find(group_results_, &decl, &group_result::decl);
      if (frame != result_frames_.end()) {
        reaches = std::min(reaches, static_cast<std::size_t>(
                                        frame - result_frames_.begin()));
      } else if (waiting != group_results_.end()) {
        reaches = std::min(reaches, waiting->reaches);
      }
    }
    // A call from inside the body being checked: its result is whatever the
    // body's own returns turn out to be, so it waits as a leaf that they
    // pin (`return n * fact(n - 1)` beside `return 1`).
    const auto [slot, added] = recursive_returns_.try_emplace(&decl, 0);
    if (added) {
      slot->second = leaf_ctxt_.fresh_type(
          std::format("the result of `{}`, called from its own body",
                      decl.name),
          source_location{.file_id = file_.file_id_, .span = decl.span});
    }
    return slot->second;
  }
  if (!check_body_early(decl, owner)) {
    return k_unknown_type;
  }
  const auto result = inferred_returns_.find(&decl);
  return result != inferred_returns_.end() ? result->second : k_unknown_type;
}

auto checker::check_body_early(const ast::func_decl &decl,
                               const module_members *owner) -> bool {
  if (owner == nullptr || bodies_in_progress_.contains(&decl) ||
      early_checked_.contains(&decl)) {
    return false;
  }
  // Checked at its own module's level: neither the scope of the body that
  // asked, nor its type parameters or their answers, are this one's.
  const auto *listed = owner->function_of(decl);
  const auto home = listed != nullptr ? item_home{.item = &decl,
                                                  .owner = owner,
                                                  .file = listed->file_id}
                                      : home_of(decl);
  if (listed != nullptr ? !input_files_.contains(home.file)
                        : !can_check_out_of_turn(home)) {
    return false;
  }
  early_checked_.insert(&decl);
  const auto outer_held = std::exchange(held_, {});
  // A method is checked in its block, for what `self` and the block's
  // parameters are.
  const auto *const outer_only =
      std::exchange(only_method_, listed != nullptr ? nullptr : &decl);
  check_out_of_turn(home);
  only_method_ = outer_only;
  held_ = outer_held;
  return true;
}

auto checker::result_under(const ast::func_decl &decl,
                           const module_members *owner,
                           const std::vector<ast::type_param> *block_params,
                           const param_subst &answers) -> type_id {
  const auto declared =
      settle(signature_return_type(decl, owner, block_params));
  // A call within the callee's group reads the result as a leaf that the
  // body's returns answer in its own parameters. That is this call's result
  // only when it passes those parameters on as they are; at other types
  // (`f((x, x))` in `f[T](x: T)`) the call restates the answer once it is
  // known.
  if (decl.return_type == nullptr && mentions_type_var(declared) &&
      std::ranges::any_of(answers, [](const auto &answer) -> bool {
        return answer.first != answer.second;
      })) {
    const auto result = leaf_ctxt_.fresh_type(
        std::format("the result of `{}`, called while it is not known",
                    decl.name),
        source_location{.file_id = file_.file_id_, .span = decl.span});
    restated_results_.push_back(restated_result{
        .callee = &decl, .answers = answers, .result = result});
    return result;
  }
  return substitute_solved(declared, answers);
}

auto checker::settle_restated_results(bool with_leaves) -> void {
  const auto unfinished = [&](const ast::func_decl *decl) -> bool {
    return (bodies_in_progress_.contains(decl) &&
            decl != result_frames_.back().decl) ||
           std::ranges::contains(group_results_, decl, &group_result::decl);
  };
  // One answer can hold another's result.
  for (auto progress = true; progress;) {
    progress = false;
    auto pending = std::exchange(restated_results_, {});
    for (auto &item : pending) {
      const auto answer = settle(recursive_returns_.at(item.callee));
      const auto known =
          !mentions_type_var(answer) ||
          (with_leaves && !unfinished(item.callee) &&
           (leaf_ctxt_.is_open_number(answer) ||
            session_.types_.entry(answer).kind != type_kind::type_var_kind));
      if (!known) {
        restated_results_.push_back(std::move(item));
        continue;
      }
      progress = true;
      (void)leaf_engine_.unify(item.result,
                               substitute_solved(answer, item.answers),
                               infer::k_no_cause);
    }
  }
}

auto checker::settle_group_results() -> void {
  const auto index = result_frames_.size() - 1;
  settle_restated_results(/*with_leaves=*/false);
  if (result_frames_.back().reaches < index) {
    return;
  }
  auto group = std::vector<group_result>{};
  std::erase_if(group_results_, [&](const group_result &item) -> bool {
    if (item.reaches < index) {
      return false;
    }
    group.push_back(item);
    return true;
  });
  if (group.empty()) {
    return;
  }
  settle_restated_results(/*with_leaves=*/true);
  const auto saved_file = file_.file_id_;
  const auto *saved_module = file_.module_;
  for (const auto &item : group) {
    file_.file_id_ = item.file;
    file_.module_ = item.module;
    const auto result = demand(item.result);
    settle_restated_results(/*with_leaves=*/true);
    store_inferred_return(*item.decl, result);
  }
  file_.file_id_ = saved_file;
  file_.module_ = saved_module;
}

auto checker::store_inferred_return(const ast::func_decl &decl, type_id result)
    -> void {
  // An answer still open (`return forever()`) is no answer: the function
  // keeps no inferred return type, and lowering says so. One open on the
  // parameters is the implicit generic's result type, kept for its
  // signature (`classify_param_decls`).
  const auto open = mentions_type_var(result);
  inferred_returns_[&decl] = open ? k_unknown_type : result;
  if (open) {
    open_returns_[&decl] = result;
  }
  require_trait_result(decl);
}

/// Resolves a function's declared return type against its own generic
/// parameters; `unknown` for an unannotated return type (inferred from the
/// body, never guessed from this signature alone).
auto checker::signature_return_type(
    const ast::func_decl &decl, const module_members *owner,
    const std::vector<ast::type_param> *enclosing_block_params) -> type_id {
  if (decl.return_type == nullptr) {
    return inferred_return_of(decl, owner);
  }
  auto param_bindings = generic_param_bindings(decl, enclosing_block_params);
  const auto ctx =
      resolve_ctx{.module = owner,
                  .param_bindings = &param_bindings,
                  .use_type_param_stack = false,
                  .quiet = true,
                  .existential_allowed = true,
                  .returned_by = &decl,
                  .returned_block = enclosing_block_params,
                  .is_generator_return = decl.modifiers.is_generator};
  const auto declared = in_declaring_context(decl, [&] -> type_id {
    return resolve_type(*decl.return_type, ctx);
  });
  return decl.modifiers.is_async && !is_entry_main(decl)
             ? task_of_declared_result(declared)
             : declared;
}

/// The type a caller sees from an `async def` whose body returns `declared`:
/// `result[T, E]` becomes `task[T, E, io]` and any other type becomes the
/// infallible `task[declared, never, io]`. The body itself is still checked
/// against `declared`.
auto checker::task_of_declared_result(type_id declared) -> type_id {
  auto &types = session_.types_;
  const auto &entry = types.entry(declared);
  const auto value = entry.kind == type_kind::builtin_generic_kind &&
                             entry.name == "result" && entry.args.size() == 2
                         ? std::pair{entry.args[0], entry.args[1]}
                         : std::pair{declared, types.builtin("never")};
  return types.builtin_generic(
      "task", {value.first, value.second, types.builtin("io")});
}

/// Builds the `fn(...)` value type of a function declaration, used when
/// a function name is referenced as a value (passed as an argument,
/// assigned to a binding) rather than called directly.
auto checker::fn_type_of(const ast::func_decl &decl,
                         const module_members *owner) -> type_id {
  auto params = std::vector<type_id>{};
  for (const auto &param : signature_params(decl, owner, false)) {
    params.push_back(param.type);
  }
  auto result = signature_return_type(decl, owner);
  if (result == k_unknown_type && decl.return_type == nullptr &&
      decl.body_expr == nullptr && decl.body_stmts.empty()) {
    result = session_.types_.builtin("unit");
  }
  return session_.types_.fn_of(std::move(params), result);
}

/// Comma-separated `` `Trait[Args]` `` list for an existential type's
/// bound, used in "only exposes ..." diagnostics.
auto checker::existential_bound_names(const type_entry &entry) -> std::string {
  auto out = std::string{};
  for (const auto &required : entry.existential_bound) {
    if (!out.empty()) {
      out += ", ";
    }
    out += std::format("`{}`", required.trait_name);
  }
  return out;
}

} // namespace cinder::semantic::detail
