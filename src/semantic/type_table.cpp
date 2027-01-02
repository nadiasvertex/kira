#include "src/semantic/type_table.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <utility>

#include "src/parser/type_words.h"

namespace cinder::semantic {
namespace {

/// Every scalar name recognized as a builtin type (numeric family, `bool`,
/// `str`, quote-value types, and the two built-in execution contexts).
/// `ordering` is deliberately absent: it is a real sum type declared in
/// `std.traits` (`@less | @equal | @greater`). As a builtin scalar it had no
/// variants and no runtime representation, so `ord`'s `cmp` could be declared
/// but never called or matched on, and a user declaring their own `ordering`
/// collided with it and got `expected `ordering`, found `ordering``.
constexpr std::array<std::string_view, 27> k_builtin_scalar_names = {
    "bool",     "char",     "str",       "unit",    "never",   "byte",
    "int8",     "int16",    "int32",     "int64",   "int128",  "uint8",
    "uint16",   "uint32",   "uint64",    "uint128", "float32", "float64",
    "float128", "isize",    "usize",     "io",      "cpu",     "expr",
    "stmt",     "def_expr", "type_expr",
};

/// One prelude container name and its accepted generic-argument count
/// range (inclusive).
struct generic_arity_entry {
  std::string_view name;
  size_t min_args;
  size_t max_args;
};

/// Prelude container names and their allowed generic-argument arities.
constexpr std::array<generic_arity_entry, 13> k_builtin_generic_arities = {{
    {.name = "option", .min_args = 1, .max_args = 1},
    {.name = "result", .min_args = 2, .max_args = 2},
    {.name = "box", .min_args = 1, .max_args = 1},
    {.name = "slice", .min_args = 1, .max_args = 1},
    {.name = "slice_mut", .min_args = 1, .max_args = 1},
    {.name = "task", .min_args = 1, .max_args = 3},
    // The handle a `crew` block binds: the set of tasks spawned into it.
    // Never written in source; `check_crew` builds it.
    {.name = "crew", .min_args = 0, .max_args = 0},
    {.name = "channel", .min_args = 1, .max_args = 1},
    {.name = "watch", .min_args = 1, .max_args = 1},
    {.name = "mutex", .min_args = 1, .max_args = 1},
    {.name = "atomic", .min_args = 1, .max_args = 1},
    // The concrete type backing a `generator def`'s `some iterator[T]`
    // return value — see `check_function`'s generator handling in
    // `src/semantic/check.cpp`. `T` is the generator's item type.
    {.name = "generator", .min_args = 1, .max_args = 1},
    // `uninit[T, N]` — a fixed-capacity, alignment-correct stack buffer of
    // `N` slots sized for `T`, carrying no guarantee that any slot holds a
    // valid `T` (spec/specification/03-advanced/38-machine-layer.md). `N` is
    // a const-generic *value* argument, not a type, which is why this is the
    // one entry here whose second argument is a `const_value_kind`.
    {.name = "uninit", .min_args = 2, .max_args = 2},
}};

/// Appends a bracketed, comma-separated list of `args` ids to `key`, for
/// building a unique intern key that distinguishes generic instantiations.
auto append_args_key(std::string &key, const std::vector<type_id> &args)
    -> void {
  key += '[';
  for (const auto arg : args) {
    key += std::to_string(arg);
    key += ',';
  }
  key += ']';
}

} // namespace

/// Reserves ids 0 and 1 for `k_unknown_type` and `k_error_type`, then
/// pre-interns `bool`/`usize`/`char` (see `bool_type`'s doc comment for why).
type_table::type_table() {
  entries_.push_back(
      type_entry{.kind = type_kind::unknown_kind, .name = "<unknown>"});
  entries_.push_back(
      type_entry{.kind = type_kind::error_kind, .name = "<error>"});
  [[maybe_unused]] const auto bool_id = builtin("bool");
  [[maybe_unused]] const auto usize_id = builtin("usize");
  [[maybe_unused]] const auto char_id = builtin("char");
}

/// Structural interning keyed on `key`: identical keys always produce the
/// same id, so callers build `key` to encode everything that should make
/// two types distinct (kind tag, name/declaration identity, arguments).
auto type_table::intern(std::string key, type_entry entry) -> type_id {
  if (const auto it = interned_.find(key); it != interned_.end()) {
    return it->second;
  }
  const auto id = static_cast<type_id>(entries_.size());
  entries_.push_back(std::move(entry));
  interned_.emplace(std::move(key), id);
  return id;
}

/// Interns using name alone as the key — every `int32` is the same type.
auto type_table::builtin(std::string_view name) -> type_id {
  return intern(
      std::format("b:{}", name),
      type_entry{.kind = type_kind::builtin_kind, .name = std::string(name)});
}

/// Interns using name plus argument ids as the key, so `list[int32]` and
/// `list[str]` are distinct but any two `list[int32]`s are the same type.
auto type_table::builtin_generic(std::string_view name,
                                 std::vector<type_id> args) -> type_id {
  auto key = std::format("g:{}", name);
  append_args_key(key, args);
  return intern(std::move(key),
                type_entry{.kind = type_kind::builtin_generic_kind,
                           .name = std::string(name),
                           .args = std::move(args)});
}

/// Interns using element ids as the key, so tuple identity is purely
/// structural (element types and arity), independent of source location.
auto type_table::tuple_of(std::vector<type_id> elements) -> type_id {
  auto key = std::string("t:");
  append_args_key(key, elements);
  return intern(std::move(key), type_entry{.kind = type_kind::tuple_kind,
                                           .name = "tuple",
                                           .args = std::move(elements)});
}

/// Interns on the element id plus the *length value slot* — not on `size`,
/// which is only a mirror of a closed length: two arrays with the same
/// element and the same symbolic length (`array[T, n]` in two places) must be
/// the same type, and two with different symbolic lengths (`array[T, n]` vs
/// `array[T, m]`) must not be.
auto type_table::array_of(type_id element, std::optional<uint64_t> size,
                          type_id length) -> type_id {
  auto key = std::format("a:{}:{}", element, length);
  return intern(std::move(key), type_entry{.kind = type_kind::array_kind,
                                           .name = "array",
                                           .args = {length},
                                           .result = element,
                                           .array_size = size});
}

/// Interns using parameter ids and the result id as the key.
auto type_table::fn_of(std::vector<type_id> params, type_id result) -> type_id {
  auto key = std::string("f:");
  append_args_key(key, params);
  key += std::format("->{}", result);
  return intern(std::move(key), type_entry{.kind = type_kind::fn_kind,
                                           .name = "fn",
                                           .args = std::move(params),
                                           .result = result});
}

namespace {

/// A reference's key: the inner id and mutability.
auto ref_key(type_id inner, bool is_mut) -> std::string {
  return std::format("r:{}:{}", inner, is_mut);
}

} // namespace

auto type_table::find_ref(type_id inner, bool is_mut) const
    -> std::optional<type_id> {
  const auto found = interned_.find(ref_key(inner, is_mut));
  return found != interned_.end() ? std::optional(found->second) : std::nullopt;
}

auto type_table::ref_to(type_id inner, bool is_mut) -> type_id {
  return intern(ref_key(inner, is_mut),
                type_entry{.kind = type_kind::ref_kind,
                           .name = "ref",
                           .result = inner,
                           .is_mut = is_mut});
}

/// Interns using the inner id and mutability as the key.
auto type_table::ptr_to(type_id inner, bool is_mut) -> type_id {
  return intern(std::format("p:{}:{}", inner, is_mut),
                type_entry{.kind = type_kind::ptr_kind,
                           .name = "ptr",
                           .result = inner,
                           .is_mut = is_mut});
}

/// Interns using the declaration's address and argument ids as the key, so
/// two instantiations of the same generic `type` declaration with the same
/// arguments are the same type, while distinct declarations with the same
/// name (in different modules) never collide. The concrete `type_kind` is
/// inferred from the declaration's body (struct, sum, or opaque/alias).
auto type_table::user_type(const ast::type_decl &decl,
                           std::string_view module_name,
                           std::vector<type_id> args) -> type_id {
  auto kind = type_kind::opaque_kind;
  if (decl.definition != nullptr) {
    if (decl.definition->kind == ast::node_kind::struct_type_def) {
      kind = type_kind::struct_kind;
    } else if (decl.definition->kind == ast::node_kind::sum_type_def) {
      kind = type_kind::sum_kind;
    }
  }
  auto key = std::format("u:{}", static_cast<const void *>(&decl));
  append_args_key(key, args);
  return intern(std::move(key),
                type_entry{.kind = kind,
                           .name = decl.name,
                           .module_name = std::string(module_name),
                           .decl = &decl,
                           .args = std::move(args)});
}

/// Interns using name plus kind (arity) as the key, so same-named type
/// parameters of the same kind collapse to one id while `T` and a
/// (pathological) constructor parameter `T[_]` stay distinct. Arity 0 keeps
/// the historical bare key so ordinary parameters intern exactly as before.
auto type_table::type_param(std::string_view name, size_t arity,
                            const ast::type_param *decl) -> type_id {
  // Keyed on the declaration when there is one, so two parameters that happen
  // to share a spelling are two parameters. See the header for why that is
  // load-bearing rather than tidy.
  auto key =
      decl != nullptr
          ? std::format("vd:{}/{}", static_cast<const void *>(decl), arity)
      : arity == 0 ? std::format("v:{}", name)
                   : std::format("v:{}/{}", name, arity);
  return intern(
      std::move(key),
      type_entry{.kind = type_kind::type_param_kind,
                 .name = std::string(name),
                 .ctor_arity = arity,
                 .is_value_param = decl != nullptr && decl->is_value_param});
}

namespace {

auto projection_key(type_id subject, const ast::trait_decl &trait,
                    const std::vector<type_id> &args, std::string_view assoc)
    -> std::string {
  auto key = std::format("pr:{}/{}/{}", static_cast<const void *>(&trait),
                         assoc, subject);
  for (const auto arg : args) {
    key += std::format(",{}", arg);
  }
  return key;
}

} // namespace

auto type_table::find_projection(type_id subject, const ast::trait_decl &trait,
                                 const std::vector<type_id> &args,
                                 std::string_view assoc) const
    -> std::optional<type_id> {
  const auto found =
      interned_.find(projection_key(subject, trait, args, assoc));
  return found != interned_.end() ? std::optional(found->second) : std::nullopt;
}

auto type_table::projection(type_id subject, const ast::trait_decl &trait,
                            std::vector<type_id> args, std::string_view assoc)
    -> type_id {
  auto key = projection_key(subject, trait, args, assoc);
  const auto shown = spelling(subject);
  auto name = entry(subject).kind == type_kind::ref_kind
                  ? std::format("({}).{}", shown, assoc)
                  : std::format("{}.{}", shown, assoc);
  return intern(std::move(key), type_entry{.kind = type_kind::type_param_kind,
                                           .name = std::move(name),
                                           .args = std::move(args),
                                           .result = subject,
                                           .trait = &trait,
                                           .assoc = std::string(assoc)});
}

auto type_table::project(type_id subject, const ast::trait_decl &trait,
                         std::vector<type_id> args, std::string_view assoc)
    -> type_id {
  if (projector_) {
    return projector_(subject, trait, std::move(args), assoc);
  }
  return entry(subject).kind == type_kind::type_param_kind
             ? projection(subject, trait, std::move(args), assoc)
             : k_unknown_type;
}

/// Interns on the declaration's address (user constructors) or the builtin
/// name (prelude constructors), so every unapplied reference to one
/// constructor is one id — and distinct from every *applied* instantiation
/// of it, which interns under the applied keys above.
auto type_table::ctor_ref(std::string_view name, std::string_view module_name,
                          const ast::type_decl *decl, size_t arity) -> type_id {
  auto key = decl != nullptr
                 ? std::format("k:{}", static_cast<const void *>(decl))
                 : std::format("k:{}", name);
  return intern(std::move(key),
                type_entry{.kind = type_kind::ctor_ref_kind,
                           .name = std::string(name),
                           .module_name = std::string(module_name),
                           .decl = decl,
                           .ctor_arity = arity});
}

/// Interns on the head parameter's id plus the argument ids, so `F[A]`
/// written twice is one type while `F[A]` and `F[B]` are two.
auto type_table::param_app(type_id head, std::vector<type_id> args) -> type_id {
  auto key = std::format("app:{}", head);
  append_args_key(key, args);
  return intern(std::move(key), type_entry{.kind = type_kind::param_app_kind,
                                           .name = entry(head).name,
                                           .args = std::move(args),
                                           .result = head});
}

auto type_table::apply(type_id head, std::vector<type_id> args)
    -> std::optional<type_id> {
  const auto applied = entry(head); // copy: interning below can push
  if (applied.ctor_arity == 0 || applied.ctor_arity != args.size()) {
    return std::nullopt;
  }
  if (applied.kind == type_kind::type_param_kind) {
    return param_app(head, std::move(args));
  }
  if (applied.kind != type_kind::ctor_ref_kind) {
    return std::nullopt;
  }
  return applied.decl != nullptr
             ? user_type(*applied.decl, applied.module_name, std::move(args))
             : builtin_generic(applied.name, std::move(args));
}

/// Interns using the underlying type id and the value as the key, so two
/// const generic arguments are the same type iff they carry the same
/// literal value of the same underlying type.
auto type_table::const_value(type_id underlying, uint64_t value) -> type_id {
  // A `bool` index is the value 0 or 1, so it compares by the same rule as
  // any other closed value; only its spelling differs.
  auto name = underlying == bool_type() ? std::string(value != 0 ? "true"
                                                                 : "false")
                                        : std::to_string(value);
  return intern(
      std::format("c:{}:{}", underlying, value),
      type_entry{.kind = type_kind::const_value_kind,
                 .name = std::move(name),
                 .result = underlying,
                 .value = poly_constant(static_cast<int64_t>(value))});
}

/// Interns on the polynomial's canonical key, which is what makes `m + n` and
/// `n + m` one type rather than two. A closed polynomial is redirected to
/// `const_value` so no value has two representations — see the header.
auto type_table::symbolic_value(type_id underlying, linear_poly value)
    -> type_id {
  if (value.is_constant()) {
    return const_value(underlying, static_cast<uint64_t>(value.constant));
  }
  auto key = std::format("s:{}:{}", underlying, value.key());
  auto name = value.display();
  return intern(std::move(key),
                type_entry{.kind = type_kind::symbolic_value_kind,
                           .name = std::move(name),
                           .result = underlying,
                           .value = std::move(value)});
}

/// Interns on the sum declaration's address plus the variant name, so two
/// same-named variants of different sum types never collide.
auto type_table::const_variant(const ast::type_decl &sum_decl,
                               std::string_view module_name,
                               std::string_view variant_name) -> type_id {
  return intern(std::format("cv:{}:{}", static_cast<const void *>(&sum_decl),
                            variant_name),
                type_entry{.kind = type_kind::const_variant_kind,
                           .name = std::string(variant_name),
                           .module_name = std::string(module_name),
                           .decl = &sum_decl});
}

/// Declaration-nominal when `decl` is given (keyed on the declaration plus its
/// arguments), occurrence-nominal otherwise (keyed on the predicate node) —
/// see the header for why refinements are named to the user but structural to
/// the solver.
auto type_table::refinement_of(const ast::type_decl *decl,
                               std::string_view display_name,
                               std::string_view module_name, type_id base,
                               std::vector<type_id> args,
                               const ast::expr *predicate) -> type_id {
  auto key = decl != nullptr
                 ? std::format("w:{}", static_cast<const void *>(decl))
                 : std::format("wi:{}", static_cast<const void *>(predicate));
  append_args_key(key, args);
  return intern(std::move(key), type_entry{
                                    .kind = type_kind::refinement_kind,
                                    .name = std::string(display_name),
                                    .module_name = std::string(module_name),
                                    .decl = decl,
                                    .args = std::move(args),
                                    .result = base,
                                    .predicate = predicate,
                                });
}

/// Always pushes a new entry rather than consulting `interned_`, so every
/// call yields a distinct, never-shared `type_id`.
auto type_table::fresh_type_var() -> type_id {
  const auto id = static_cast<type_id>(entries_.size());
  entries_.push_back(type_entry{.kind = type_kind::type_var_kind,
                                .name = std::format("?{}", id)});
  return id;
}

/// Interned on the node that writes it, so `some show` in two return types is
/// two types.
auto type_table::existential(const ast::existential_type *written,
                             std::vector<bound_trait_ref> bound,
                             std::vector<type_id> args) -> type_id {
  auto key = std::format("some:{}", static_cast<const void *>(written));
  for (const auto arg : args) {
    key += std::format(",{}", arg);
  }
  auto name = render_existential(bound, audience::compiler);
  return intern(std::move(key),
                type_entry{.kind = type_kind::existential_kind,
                           .name = std::move(name),
                           .args = std::move(args),
                           .existential_bound = std::move(bound),
                           .written = written});
}

auto type_table::map_existential(type_id id,
                                 const std::function<type_id(type_id)> &map)
    -> type_id {
  if (entry(id).args.empty()) {
    return id;
  }
  auto item = entry(id); // copy: mapping can intern
  std::ranges::transform(item.args, item.args.begin(), map);
  for (auto &required : item.existential_bound) {
    std::ranges::transform(required.trait_args, required.trait_args.begin(),
                           map);
  }
  return existential(item.written, std::move(item.existential_bound),
                     std::move(item.args));
}

/// Bounds-checks `id`, falling back to the `unknown` entry rather than
/// indexing out of range.
auto type_table::entry(type_id id) const -> const type_entry & {
  if (static_cast<size_t>(id) >= entries_.size()) {
    return entries_[k_unknown_type];
  }
  return entries_[id];
}

/// See the header: no bounds fallback, `id` must already be valid.
auto type_table::mutable_entry(type_id id) -> type_entry & {
  return entries_[id];
}

auto type_table::count() const -> std::size_t { return entries_.size(); }

auto type_table::bool_type() const -> type_id {
  const auto it = interned_.find("b:bool");
  return it != interned_.end() ? it->second : k_unknown_type;
}

auto type_table::usize_type() const -> type_id {
  const auto it = interned_.find("b:usize");
  return it != interned_.end() ? it->second : k_unknown_type;
}

auto type_table::char_type() const -> type_id {
  const auto it = interned_.find("b:char");
  return it != interned_.end() ? it->second : k_unknown_type;
}

namespace {

/// The start of the name that `implicit_param_name` gives.
constexpr auto k_implicit_param = std::string_view{"typeof("};

/// Whether `item` is the type of a parameter written without one, in a
/// function that is compiled for the types of each call.
auto is_implicit_param(const type_entry &item) -> bool {
  return item.kind == type_kind::type_param_kind &&
         item.name.starts_with(k_implicit_param);
}

auto words_for_implicit_param(const type_entry &item) -> std::string {
  const auto of = std::string_view(item.name).substr(
      k_implicit_param.size(), item.name.size() - k_implicit_param.size() - 1);
  return of.empty() || of.front() == '_'
             ? "a type that each call gives"
             : std::format("the type of parameter `{}`", of);
}

} // namespace

auto implicit_param_name(std::string_view param) -> std::string {
  return std::format("{}{})", k_implicit_param, param);
}

auto type_table::display(type_id id) const -> std::string {
  return render(id, audience::user);
}

auto type_table::spelling(type_id id) const -> std::string {
  return render(id, audience::compiler);
}

/// Recursively renders `id` into Cinder's own type syntax: `list[int32]`,
/// `fn(int32) -> str`, `&mut T`.
auto type_table::render(type_id id, audience reader) const -> std::string {
  const auto &item = entry(id);
  const auto for_user = reader == audience::user;
  switch (item.kind) {
  case type_kind::unknown_kind:
  case type_kind::type_var_kind:
    return for_user ? unknown_mark(unwritable::type, id) : "_";
  case type_kind::error_kind:
    return for_user ? unknown_mark(unwritable::type, k_unknown_type)
                    : "<error>";
  case type_kind::type_param_kind:
    if (for_user && item.trait != nullptr) {
      return render_projection(item);
    }
    return for_user && is_implicit_param(item)
               ? described_mark(words_for_implicit_param(item))
               : item.name;
  case type_kind::builtin_kind:
  case type_kind::ctor_ref_kind:
    return item.name;
  case type_kind::existential_kind:
    return render_existential(item.existential_bound, reader);
  case type_kind::builtin_generic_kind:
    // `crew` opens a block, and names no type.
    if (for_user && item.name == "crew") {
      return described_mark("a crew");
    }
    [[fallthrough]];
  case type_kind::param_app_kind:
  case type_kind::struct_kind:
  case type_kind::sum_kind:
  case type_kind::opaque_kind: {
    if (item.args.empty()) {
      return item.name;
    }
    return item.name + render_args(item.args, reader);
  }
  case type_kind::tuple_kind: {
    auto out = std::string("(");
    for (size_t i = 0; i < item.args.size(); ++i) {
      if (i != 0) {
        out += ", ";
      }
      out += render(item.args[i], reader);
    }
    out += item.args.size() == 1 ? ",)" : ")";
    return out;
  }
  case type_kind::array_kind:
    return std::format("array[{}, {}]", render(item.result, reader),
                       render_length(item, reader));
  case type_kind::fn_kind: {
    auto out = std::string("fn(");
    for (size_t i = 0; i < item.args.size(); ++i) {
      if (i != 0) {
        out += ", ";
      }
      out += render(item.args[i], reader);
    }
    out += std::format(") -> {}", render(item.result, reader));
    return out;
  }
  case type_kind::ref_kind:
    return std::format("&{}{}", item.is_mut ? "mut " : "",
                       render(item.result, reader));
  case type_kind::ptr_kind:
    return std::format("*{}{}", item.is_mut ? "mut " : "",
                       render(item.result, reader));
  case type_kind::const_value_kind:
  case type_kind::symbolic_value_kind:
  case type_kind::const_variant_kind:
    return item.name;
  case type_kind::refinement_kind:
    if (for_user && item.decl == nullptr) {
      return described_mark(std::format("`{}` with a `where` condition",
                                        render(item.result, reader)));
    }
    return item.args.empty() || item.decl == nullptr
               ? item.name
               : item.decl->name + render_args(item.args, reader);
  }
  std::unreachable();
}

/// Type arguments in brackets.
auto type_table::render_args(const std::vector<type_id> &args,
                             audience reader) const -> std::string {
  auto out = std::string{};
  for (const auto arg : args) {
    out += (out.empty() ? "[" : ", ") + render(arg, reader);
  }
  return out + "]";
}

auto type_table::render_existential(const std::vector<bound_trait_ref> &bound,
                                    audience reader) const -> std::string {
  auto out = std::string("some ");
  for (const auto &required : bound) {
    out += (&required == &bound.front() ? "" : " + ") + required.trait_name;
    for (const auto arg : required.trait_args) {
      out += (arg == required.trait_args.front() ? "[" : ", ") +
             render(arg, reader);
    }
    out += required.trait_args.empty() ? "" : "]";
  }
  return out;
}

/// The length of the array type `item`, which may not be known.
auto type_table::render_length(const type_entry &item, audience reader) const
    -> std::string {
  const auto length = item.args.empty() ? k_unknown_type : item.args.front();
  const auto known = entry(length).kind != type_kind::unknown_kind &&
                     entry(length).kind != type_kind::type_var_kind;
  return reader == audience::user && !known
             ? unknown_mark(unwritable::number, length)
             : render(length, reader);
}

/// An associated type. Only one of a parameter has a spelling (`T.item`,
/// `T.item.iter`), so one of a `&C` is described.
auto type_table::render_projection(const type_entry &item) const
    -> std::string {
  const auto &subject = entry(item.result);
  const auto shown = display(item.result);
  const auto of_param = [this](const type_entry &at) -> bool {
    const auto *root = &at;
    while (root->kind == type_kind::type_param_kind && root->trait != nullptr) {
      root = &entry(root->result);
    }
    return root->kind == type_kind::type_param_kind &&
           !is_implicit_param(*root);
  };
  if (of_param(subject)) {
    return std::format("{}.{}", shown, item.assoc);
  }
  if (item.trait->name == "into_iterator" && item.assoc == "iter") {
    return described_mark(
        std::format("the iterator of a loop over `{}`", shown));
  }
  return described_mark(std::format("the `{}` of `{}`", item.assoc, shown));
}

/// See the header for semantics.
auto type_table::strip_refinement(type_id id) const -> type_id {
  const auto *item = &entry(id);
  while (item->kind == type_kind::refinement_kind) {
    id = item->result;
    item = &entry(id);
  }
  return id;
}

/// Rebuilds the type bottom-up, re-interning as it goes, so the result is a
/// first-class id and not a special "erased" view. Types with no arguments to
/// rewrite (the overwhelming majority) are returned unchanged without
/// interning anything.
auto type_table::erase_refinements(type_id id) -> type_id {
  const auto stripped = strip_refinement(id);

  // Copied, not referenced: interning below can push new entries, and while
  // `std::deque` keeps existing references valid, the recursion also reads
  // fields after those calls — a copy makes that independent of the table's
  // storage guarantees rather than reliant on them.
  const auto item = entry(stripped);

  auto args = std::vector<type_id>{};
  args.reserve(item.args.size());
  auto changed = false;
  for (const auto arg : item.args) {
    const auto erased = erase_refinements(arg);
    changed = changed || erased != arg;
    args.push_back(erased);
  }
  const auto result = item.result != k_unknown_type
                          ? erase_refinements(item.result)
                          : item.result;
  changed = changed || result != item.result;
  if (!changed) {
    return stripped;
  }

  switch (item.kind) {
  case type_kind::builtin_generic_kind:
    return builtin_generic(item.name, std::move(args));
  case type_kind::tuple_kind:
    return tuple_of(std::move(args));
  case type_kind::array_kind:
    return array_of(result, item.array_size,
                    args.empty() ? k_unknown_type : args.front());
  case type_kind::fn_kind:
    return fn_of(std::move(args), result);
  case type_kind::ref_kind:
    return ref_to(result, item.is_mut);
  case type_kind::ptr_kind:
    return ptr_to(result, item.is_mut);
  case type_kind::struct_kind:
  case type_kind::sum_kind:
  case type_kind::opaque_kind:
    if (item.decl == nullptr) {
      return stripped;
    }
    return user_type(*item.decl, item.module_name, std::move(args));
  default:
    // Scalars, value slots, type parameters, existentials: nothing inside to
    // rewrite, so `changed` can't have been set and this is unreachable in
    // practice — but returning the stripped id is the right answer anyway.
    return stripped;
  }
}

/// See the header for semantics.
auto type_table::is_unknown(type_id id) const -> bool {
  const auto kind = entry(id).kind;
  // A type parameter is *not* unknown: inside the body that declares it, `T`
  // is one fixed type whose facts are its bounds, and `T` against `int32` is
  // a mismatch (ch. 19, Bounded Generics). It used to count, which
  // is what let a generic body type-check almost nothing it did with a `T`.
  //
  // `param_app_kind` still counts: `F[A]` under an abstract higher-kinded
  // `F` has no facts of its own to be checked against yet.
  return kind == type_kind::unknown_kind || kind == type_kind::error_kind ||
         kind == type_kind::param_app_kind || kind == type_kind::type_var_kind;
}

// Every scalar-family predicate below strips refinements first: a `positive`
// *is* an `int32` for every purpose except discharging its own predicate, so
// it must be numeric, comparable, and formattable exactly like one.

/// See the header for semantics.
auto type_table::is_boolean(type_id id) const -> bool {
  const auto &item = entry(strip_refinement(id));
  return item.kind == type_kind::builtin_kind && item.name == "bool";
}

/// See the header for semantics.
auto type_table::is_integer(type_id id) const -> bool {
  const auto &item = entry(strip_refinement(id));
  if (item.kind != type_kind::builtin_kind) {
    return false;
  }
  return item.name.starts_with("int") || item.name.starts_with("uint") ||
         item.name == "byte" || item.name == "isize" || item.name == "usize";
}

/// See the header for semantics.
auto type_table::is_float(type_id id) const -> bool {
  const auto &item = entry(strip_refinement(id));
  return item.kind == type_kind::builtin_kind && item.name.starts_with("float");
}

/// See the header for semantics.
auto type_table::is_numeric(type_id id) const -> bool {
  return is_integer(id) || is_float(id);
}

/// See the header for semantics.
auto type_table::is_never(type_id id) const -> bool {
  const auto &item = entry(strip_refinement(id));
  return item.kind == type_kind::builtin_kind && item.name == "never";
}

auto type_table::is_unit(type_id id) const -> bool {
  const auto &item = entry(strip_refinement(id));
  return item.kind == type_kind::builtin_kind && item.name == "unit";
}

auto type_table::is_view(type_id id) const -> bool {
  const auto &item = entry(strip_refinement(id));
  return item.kind == type_kind::builtin_generic_kind &&
         (item.name == "slice" || item.name == "slice_mut");
}

auto type_table::sequence_element(type_id id) const -> std::optional<type_id> {
  const auto &item = entry(strip_refinement(id));
  const auto is_list =
      item.name == "list" &&
      (item.kind == type_kind::builtin_generic_kind ||
       (item.kind == type_kind::struct_kind && item.module_name == "std.list"));
  if (item.args.size() != 1 || (!is_list && !is_view(id))) {
    return std::nullopt;
  }
  return item.args.front();
}

auto type_table::is_str(type_id id) const -> bool {
  const auto &item = entry(strip_refinement(id));
  return item.kind == type_kind::builtin_kind && item.name == "str";
}

auto type_table::is_owned_string(type_id id) const -> bool {
  const auto &item = entry(strip_refinement(id));
  return item.kind == type_kind::struct_kind && item.name == "string" &&
         item.module_name == "std.string" && item.args.empty();
}

auto type_table::bears_as_view(type_id id) const -> bool {
  return is_view(id) || is_str(id);
}

auto type_table::is_mut_view(type_id id) const -> bool {
  const auto &item = entry(strip_refinement(id));
  return item.kind == type_kind::builtin_generic_kind &&
         item.name == "slice_mut";
}

auto type_table::is_copy(type_id id) const -> bool {
  const auto &item = entry(strip_refinement(id));
  switch (item.kind) {
  case type_kind::builtin_kind:
  case type_kind::ptr_kind:
    return true;
  case type_kind::ref_kind:
    return !item.is_mut;
  case type_kind::builtin_generic_kind:
    return item.name == "slice";
  default:
    return false;
  }
}

/// Whether the unknowns of a value slot range over an unsigned type, which is
/// the fact that refutes `n + 1 = 0`. Read off the slot's underlying type
/// (`result`), so `n: usize` constrains and `n: int32` doesn't.
auto type_table::value_vars_non_negative(const type_entry &slot) const -> bool {
  const auto &underlying = entry(slot.result);
  return underlying.kind == type_kind::builtin_kind &&
         (underlying.name.starts_with("uint") || underlying.name == "usize" ||
          underlying.name == "byte");
}

/// Compatibility of two *value* slots, per `spec/dependent-types-design.md`
/// §2.2: satisfiability of the equation between them, not identity. Identical
/// ids were already handled by `compatible`'s first line, so reaching here
/// means the two slots differ syntactically and the question is whether they
/// could still denote the same value.
auto type_table::values_compatible(type_id expected, type_id found) const
    -> bool {
  const auto &expected_entry = entry(expected);
  const auto &found_entry = entry(found);

  // A variant value is an identity, not a quantity: distinct ids are distinct
  // states, which is exactly what makes `send(c: connection[open])` reject a
  // `connection[closed]`.
  if (expected_entry.kind == type_kind::const_variant_kind ||
      found_entry.kind == type_kind::const_variant_kind) {
    return false;
  }

  return equation_satisfiable(expected_entry.value, found_entry.value,
                              value_vars_non_negative(expected_entry) ||
                                  value_vars_non_negative(found_entry));
}

/// Structural compatibility: identical ids always match; `unknown`/`error`/
/// type-parameter types match anything; `never` (from `panic` or an early
/// return) matches any expected type; a reference on either side compares
/// against its target type; and same-kind types compare their
/// declaration/name identity plus recursively-compatible arguments.
/// See the header: the scalars are the only values that are not compound.
auto type_table::is_compound_value(type_id id) const -> bool {
  const auto &target = entry(strip_refinement(id));
  switch (target.kind) {
  case type_kind::tuple_kind:
  case type_kind::array_kind:
  case type_kind::struct_kind:
  case type_kind::sum_kind:
  case type_kind::builtin_generic_kind:
  case type_kind::fn_kind:
    return true;
  case type_kind::builtin_kind:
    return target.name == "str";
  default:
    return false;
  }
}

/// See the header: whether a `&` to this type is the same bits as the value.
auto type_table::reference_is_transparent(type_id referent) const -> bool {
  if (is_compound_value(referent)) {
    return true;
  }
  const auto kind = entry(strip_refinement(referent)).kind;
  return kind == type_kind::type_param_kind || kind == type_kind::type_var_kind;
}

auto type_table::compatible(type_id expected, type_id found) const -> bool {
  return compatible_impl(expected, found, nullptr);
}

auto type_table::compatible_under(type_id expected, type_id found,
                                  const value_slot_rule &values) const -> bool {
  return compatible_impl(expected, found, &values);
}

auto type_table::compatible_impl(type_id expected, type_id found,
                                 const value_slot_rule *values) const -> bool {
  if (expected == found) {
    return true;
  }
  // Two applications of one parameter agree when what they are applied to
  // does; of two parameters, or of one against a type, nothing is known.
  if (entry(expected).kind == type_kind::param_app_kind &&
      entry(found).kind == type_kind::param_app_kind &&
      entry(expected).result == entry(found).result) {
    const auto &wanted = entry(expected).args;
    const auto &have = entry(found).args;
    return std::ranges::equal(wanted, have, [&](type_id a, type_id b) -> bool {
      return nested_compatible(a, b, values);
    });
  }
  if (is_unknown(expected) || is_unknown(found)) {
    return true;
  }

  // Refinements compare as their base in *both* directions. Widening
  // (`positive` where `int32` is wanted) is genuinely free. Narrowing
  // (`int32` where `positive` is wanted) is structurally fine too — what it
  // owes is a *proof*, not a different shape, and `checker::check_narrowing`
  // is where that debt is collected. See the header.
  if (entry(expected).kind == type_kind::refinement_kind ||
      entry(found).kind == type_kind::refinement_kind) {
    return compatible_impl(strip_refinement(expected), strip_refinement(found),
                           values);
  }

  const auto &expected_entry = entry(expected);
  const auto &found_entry = entry(found);

  if (is_value_kind(expected_entry.kind) && is_value_kind(found_entry.kind)) {
    return values != nullptr ? (*values)(expected, found)
                             : values_compatible(expected, found);
  }

  // `never` (panic, propagating return) is acceptable anywhere.
  if (found_entry.kind == type_kind::builtin_kind &&
      found_entry.name == "never") {
    return true;
  }

  if (expected_entry.kind != found_entry.kind) {
    // A `string` lends its `str` view wherever a `str` is expected (ch. 7).
    if (is_str(expected) && is_owned_string(found)) {
      return true;
    }
    // A `&T` argument position accepts a lent `T`; the borrow checker owns
    // the deeper rules, so typing treats the reference as its target here.
    if (expected_entry.kind == type_kind::ref_kind) {
      return compatible_impl(expected_entry.result, found, values);
    }
    // A borrow used where the borrowed type is expected. Free for an
    // aggregate, whose value already *is* the address — but a `&int32` is a
    // materialized address and reading it back is a load, spelled `*n`. Let
    // that through and nothing emits the load: the address is used as the
    // number. See `reference_is_transparent`.
    if (found_entry.kind == type_kind::ref_kind) {
      return reference_is_transparent(found_entry.result) &&
             compatible_impl(expected, found_entry.result, values);
    }
    return false;
  }

  switch (expected_entry.kind) {
  case type_kind::builtin_generic_kind:
  case type_kind::struct_kind:
  case type_kind::sum_kind:
  case type_kind::opaque_kind: {
    const auto same_declaration = expected_entry.decl != nullptr
                                      ? expected_entry.decl == found_entry.decl
                                      : expected_entry.name == found_entry.name;
    if (!same_declaration ||
        expected_entry.args.size() != found_entry.args.size()) {
      return false;
    }
    for (size_t i = 0; i < expected_entry.args.size(); ++i) {
      if (!nested_compatible(expected_entry.args[i], found_entry.args[i],
                             values)) {
        return false;
      }
    }
    return true;
  }
  case type_kind::existential_kind:
    return expected_entry.written == found_entry.written &&
           std::ranges::equal(expected_entry.args, found_entry.args,
                              [&](type_id a, type_id b) -> bool {
                                return nested_compatible(a, b, values);
                              });
  case type_kind::tuple_kind: {
    if (expected_entry.args.size() != found_entry.args.size() ||
        !nested_compatible(expected_entry.result, found_entry.result,
                           values)) {
      return false;
    }
    for (size_t i = 0; i < expected_entry.args.size(); ++i) {
      if (!nested_compatible(expected_entry.args[i], found_entry.args[i],
                             values)) {
        return false;
      }
    }
    return true;
  }
  case type_kind::fn_kind: {
    // A function value's parameters and result are passed as they are:
    // nothing borrows or dereferences between a caller of `fn(&int32)` and
    // a body written for `fn(int32)`, so being a reference has to match
    // exactly here, unlike at a direct call.
    const auto same_ref = [this](type_id want, type_id got) -> bool {
      if (is_unknown(want) || is_unknown(got)) {
        return true;
      }
      const auto want_ref =
          entry(strip_refinement(want)).kind == type_kind::ref_kind;
      const auto got_ref =
          entry(strip_refinement(got)).kind == type_kind::ref_kind;
      return want_ref == got_ref;
    };
    if (expected_entry.args.size() != found_entry.args.size() ||
        !same_ref(expected_entry.result, found_entry.result) ||
        !nested_compatible(expected_entry.result, found_entry.result,
                           values)) {
      return false;
    }
    for (size_t i = 0; i < expected_entry.args.size(); ++i) {
      if (!same_ref(expected_entry.args[i], found_entry.args[i]) ||
          !nested_compatible(expected_entry.args[i], found_entry.args[i],
                             values)) {
        return false;
      }
    }
    return true;
  }
  case type_kind::array_kind:
    // The length is an ordinary value slot, so `array[T, n + 1]` against
    // `array[T, 0]` is refuted by the same arithmetic that refutes it for a
    // user `vec[T, n + 1]` — a written-out length and a const generic are the
    // same mechanism.
    return nested_compatible(expected_entry.result, found_entry.result,
                             values) &&
           (expected_entry.args.empty() || found_entry.args.empty() ||
            compatible_impl(expected_entry.args.front(),
                             found_entry.args.front(), values));
  case type_kind::ref_kind:
  case type_kind::ptr_kind:
    // Through a `&mut &T` the reference itself can be changed, so it takes
    // the place of a reference, not of a `T`.
    if (expected_entry.is_mut &&
        entry(expected_entry.result).kind == type_kind::ref_kind &&
        !is_unknown(found_entry.result) &&
        entry(found_entry.result).kind != type_kind::ref_kind) {
      return false;
    }
    return compatible_impl(expected_entry.result, found_entry.result,
                           values) &&
           (found_entry.is_mut || !expected_entry.is_mut);
  default:
    return false;
  }
}

auto type_table::nested_compatible(type_id expected, type_id found,
                                   const value_slot_rule *values) const
    -> bool {
  if (expected == found || is_unknown(expected) || is_unknown(found)) {
    return true;
  }
  // A `string` lends a `str` only as a whole value: inside a `list`, an
  // `option`, a tuple or a function type there is no place to lend from,
  // and a `&mut list[str]` made from a `list[string]` could store a view
  // where the caller drops an owner.
  if (is_str(expected) && is_owned_string(found)) {
    return false;
  }
  const auto &want = entry(strip_refinement(expected));
  const auto &got = entry(strip_refinement(found));
  const auto indirect = [](const type_entry &e) -> bool {
    return e.kind == type_kind::ref_kind || e.kind == type_kind::ptr_kind;
  };
  if (indirect(want) || indirect(got)) {
    return want.kind == got.kind && want.is_mut == got.is_mut &&
           nested_compatible(want.result, got.result, values);
  }
  return compatible_impl(expected, found, values);
}

/// Linear search over `k_builtin_scalar_names`.
auto same_type_when(const type_table &types,
                    const std::vector<std::pair<type_id, type_id>> &known,
                    type_id a, type_id b) -> bool {
  const auto answer = [&](type_id id) -> type_id {
    const auto found =
        std::ranges::find(known, id, &std::pair<type_id, type_id>::first);
    return found != known.end() ? found->second : id;
  };
  a = answer(a);
  b = answer(b);
  if (a == b) {
    return true;
  }
  const auto &one = types.entry(a);
  const auto &other = types.entry(b);
  // Two values, or two parameters, are the same only when they are one entry.
  if (one.kind != other.kind || is_value_kind(one.kind) ||
      one.kind == type_kind::type_param_kind || one.name != other.name ||
      one.module_name != other.module_name || one.decl != other.decl ||
      one.is_mut != other.is_mut || one.array_size != other.array_size ||
      one.ctor_arity != other.ctor_arity || one.predicate != other.predicate ||
      one.written != other.written ||
      (one.args.empty() && one.result == k_unknown_type)) {
    return false;
  }
  return std::ranges::equal(one.args, other.args,
                            [&](type_id left, type_id right) -> bool {
                              return same_type_when(types, known, left, right);
                            }) &&
         same_type_when(types, known, one.result, other.result);
}

auto is_builtin_scalar_name(std::string_view name) -> bool {
  return std::ranges::any_of(
      k_builtin_scalar_names,
      [name](std::string_view candidate) -> bool { return candidate == name; });
}

auto tuple_index_of(std::string_view name) -> std::optional<std::size_t> {
  if (name.empty() || !std::ranges::all_of(name, [](char c) -> bool {
        return c >= '0' && c <= '9';
      })) {
    return std::nullopt;
  }
  auto value = std::size_t{0};
  const auto result =
      std::from_chars(name.data(), name.data() + name.size(), value);
  if (result.ec != std::errc{} || result.ptr != name.data() + name.size()) {
    return std::nullopt;
  }
  return value;
}

/// Linear search over `k_builtin_generic_arities`.
auto builtin_generic_arity(std::string_view name)
    -> std::optional<std::pair<size_t, size_t>> {
  for (const auto &candidate : k_builtin_generic_arities) {
    if (candidate.name == name) {
      return std::pair{candidate.min_args, candidate.max_args};
    }
  }
  return std::nullopt;
}

auto integer_max_value(std::string_view name)
    -> std::optional<unsigned __int128> {
  constexpr auto k_uint128_max = ~static_cast<unsigned __int128>(0);
  if (name == "int128") {
    return k_uint128_max >> 1;
  }
  if (name == "uint128") {
    return k_uint128_max;
  }
  if (name == "int8") {
    return 127u;
  }
  if (name == "int16") {
    return 32767u;
  }
  if (name == "int32") {
    return 2147483647u;
  }
  if (name == "int64" || name == "isize") {
    return 9223372036854775807u;
  }
  if (name == "uint8" || name == "byte") {
    return 255u;
  }
  if (name == "uint16") {
    return 65535u;
  }
  if (name == "uint32") {
    return 4294967295u;
  }
  if (name == "uint64" || name == "usize") {
    return 18446744073709551615u;
  }
  return std::nullopt;
}

auto is_signed_integer_name(std::string_view name) -> bool {
  return name == "int8" || name == "int16" || name == "int32" ||
         name == "int64" || name == "int128" || name == "isize";
}

auto signed_type_for(std::string_view name) -> std::string_view {
  return name == "usize"                     ? "isize"
         : name == "uint8" || name == "byte" ? "int16"
         : name == "uint16"                  ? "int32"
         : name == "uint32"                  ? "int64"
                                             : "int128";
}

} // namespace cinder::semantic
