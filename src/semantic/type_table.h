#pragma once

#include <functional>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "src/comptime/value.h"
#include "src/parser/ast.h"
#include "src/parser/source_location.h"
#include "src/semantic/linear_poly.h"

namespace cinder::semantic {

// ==========================================================================
//  Type model
//
//  Types are interned into a `type_table` so equality is id equality.
//  `unknown` deliberately unifies with everything: it is produced wherever
//  the checker cannot know a type (unannotated parameters, external modules,
//  unresolved generics) and it silences downstream diagnostics so one gap in
//  knowledge never causes cascading errors.
// ==========================================================================

/// Interned index into a `type_table`; equality is id equality.
using type_id = uint32_t;

/// The always-present "not known" type; compatible with every other type.
inline constexpr type_id k_unknown_type = 0;
/// The always-present type produced after an error has already been
/// reported for an expression, so its type doesn't need to be guessed.
inline constexpr type_id k_error_type = 1;

/// Which shape of type a `type_entry` describes; determines which of its
/// fields are meaningful.
enum class type_kind : uint8_t {
  unknown_kind,         ///< Not known; compatible with every type.
  error_kind,           ///< Produced after an error was already reported.
  builtin_kind,         ///< Scalar builtin such as `int32`, `str`, `bool`.
  builtin_generic_kind, ///< Prelude container such as `list[T]`, `option[T]`.
  tuple_kind,           ///< `(A, B, C)`.
  array_kind,           ///< `array[T, n]`.
  fn_kind,              ///< `fn(A, B) -> R`.
  ref_kind,             ///< `&T` / `&mut T`.
  ptr_kind,             ///< `*T` / `*mut T`.
  struct_kind,          ///< User struct type, possibly instantiated.
  sum_kind,             ///< User sum type, possibly instantiated.
  opaque_kind,          ///< User alias/opaque type declaration.
  existential_kind,     ///< `some Trait[Args] + Other` on a function's
                        ///< return type; see the doc comment below.
  type_param_kind,      ///< In-scope generic parameter such as `T`.
  ctor_ref_kind,        ///< An *unapplied* nominal type constructor — what
                        ///< `option` denotes as an argument to `monad[option]`
                        ///< or in `impl monad for option`, before any type
                        ///< arguments are applied. Only nominal constructors
                        ///< (prelude generics and user generic declarations)
                        ///< inhabit higher kinds; see `ctor_ref`.
  param_app_kind,       ///< An application whose head is itself an in-scope
                        ///< higher-kinded type parameter: the `F[A]` in
                        ///< `trait functor[F[_]]`'s method signatures. Kept
                        ///< abstract — the checker treats it like a type
                        ///< parameter (compatible with everything) until
                        ///< substitution re-resolves it to a concrete
                        ///< application; see `param_app`.
  type_var_kind,        ///< Fresh inference variable; see `fresh_type_var`.
  const_value_kind,     ///< A literal compile-time value used as a const
                        ///< generic argument, e.g. the `3` in `vec[T, 3]`.
  symbolic_value_kind,  ///< A compile-time value that isn't closed: a
                        ///< canonical linear polynomial over value
                        ///< parameters, e.g. the `n + 1` in `vec[T, n + 1]`.
  const_variant_kind,   ///< A sum-type variant used as a compile-time value
                        ///< argument, e.g. the `open` in `connection[open]`.
  refinement_kind,      ///< A base type constrained by a `where` predicate;
                        ///< see the doc comment below.
};

/// The three `type_kind`s that describe a compile-time *value* occupying a
/// type-argument slot, rather than a type: a closed integer, an open linear
/// polynomial, and a sum-type variant. Grouped because every value slot is
/// compared, displayed, and substituted the same way regardless of which of
/// the three it happens to be (`spec/dependent-types-design.md` §2).
[[nodiscard]] constexpr auto is_value_kind(type_kind kind) -> bool {
  return kind == type_kind::const_value_kind ||
         kind == type_kind::symbolic_value_kind ||
         kind == type_kind::const_variant_kind;
}

/// One trait requirement in an existential type's bound list
/// (`some Trait[Args] + Other`), resolved from source: the trait's bare name
/// (not a `type_id`, since traits aren't themselves interned into
/// `type_table`) plus its resolved generic arguments.
struct bound_trait_ref {
  std::string trait_name;
  const ast::trait_decl *trait = nullptr;
  std::vector<type_id> trait_args;
  /// The term is `copy`, a concept: there is no `trait`.
  bool is_copy = false;
  /// The term is any other concept, such as `integer`, whose arguments
  /// `trait_args` holds: there is no `trait`.
  const ast::concept_decl *concept_decl = nullptr;
};

/// The interned data behind one `type_id`. Which fields are meaningful
/// depends on `kind`: e.g. `args` holds tuple elements for `tuple_kind` but
/// generic arguments for `builtin_generic_kind`/`struct_kind`/`sum_kind`, and
/// `result` holds the referenced/pointed-to/array-element type for
/// `ref_kind`/`ptr_kind`/`array_kind` but the return type for `fn_kind`.
/// `existential_kind` is one `some Trait[Args]` as `written` in a function's
/// return type, at `args`, the answers for the function's type parameters.
/// Two `some show` written in two places are two types. What the type can do
/// is `existential_bound`, and `result` is the hidden type behind it, which is
/// `k_unknown_type` until the function's body is checked. The checker reads
/// the hidden type only to name what a use calls (`checker::reveal`), and the
/// emitter settles every type to the one it hides.
struct type_entry {
  type_kind kind = type_kind::unknown_kind;
  std::string name{};                     ///< Builtin/user/parameter name.
  std::string module_name{};              ///< Owning module for user types.
  const ast::type_decl *decl = nullptr; ///< Declaration for user types.
  std::vector<type_id> args{};            ///< Element/parameter/generic args.
  type_id result = k_unknown_type;      ///< fn result or ref/ptr/array inner.
  bool is_mut = false;                  ///< Mutability for ref/ptr types.
  std::optional<uint64_t> array_size{};   ///< Array length when statically known.
  /// The *kind* of a type parameter or constructor, measured as an arity —
  /// kinds are arities and nothing more (no currying, no kind polymorphism).
  /// For `type_param_kind`: 0 for an ordinary `T`, n for a declared
  /// `F[_, ...]` constructor parameter. For `ctor_ref_kind`: the number of
  /// type arguments the referenced constructor takes. 0 everywhere else.
  size_t ctor_arity = 0;
  /// For `type_param_kind`: whether this is a declared *value* parameter
  /// (`n: usize`). A value parameter is never a value slot by itself — a slot
  /// that mentions it is a `symbolic_value_kind` over its variable — so this
  /// is what lets a bare one met in type position be turned into that slot.
  bool is_value_param = false;
  /// For a `type_param_kind` that is a *projection*, the associated type
  /// `assoc` of `result`'s impl of `trait[args]` (`T.item`): the trait that
  /// declares it. Null for a declared parameter. `result` is itself a type
  /// parameter. A projection is one more unknown type of the template it is
  /// written in, so every rule for a type parameter holds for it; it is not
  /// among the template's own parameters, since `result` answers it.
  const ast::trait_decl *trait = nullptr;
  std::string assoc{};
  std::vector<bound_trait_ref> existential_bound{}; ///< `existential_kind` only.
  const ast::existential_type *written = nullptr;   ///< `existential_kind` only.
  /// The value of a `const_value_kind` / `symbolic_value_kind` slot, always
  /// in canonical form — constant for the former, open for the latter. One
  /// field rather than two so every consumer (compatibility, display,
  /// substitution, the solver) reads a value slot exactly one way regardless
  /// of whether it happened to close.
  linear_poly value{};
  /// The `where` predicate of a `refinement_kind`, an expression over `self`
  /// (the value being constrained) and the declaration's value parameters.
  /// Borrowed from the AST — never owned; refinements are checker-level
  /// facts, so nothing outlives the session that produced them.
  const ast::expr *predicate = nullptr;
};

class type_table;

/// Whether `a` and `b` are one type when each parameter in `known` is the
/// type given for it (`is_same[T.item, int64]()`). Interns nothing, for code
/// that only reads the table.
[[nodiscard]] auto
same_type_when(const type_table &types,
               const std::vector<std::pair<type_id, type_id>> &known,
               type_id a, type_id b) -> bool;

/// Owns every `type_entry` produced while checking one session, interning
/// structurally-identical types (same kind, name/decl, and arguments) to the
/// same `type_id` so type equality is just id equality.
/// The name of the type parameter that stands for the type of `param`, which
/// was written without one. No program can write the name, so it meets no
/// parameter of the program's, and a diagnostic describes it instead.
[[nodiscard]] auto implicit_param_name(std::string_view param) -> std::string;

class type_table {
  /// Who reads a rendered type (`display`, `spelling`).
  enum class audience : std::uint8_t { user, compiler };

public:
  /// Seeds the table with `k_unknown_type` and `k_error_type` at their fixed
  /// ids, plus `bool` (see `bool_type`).
  type_table();

  /// Interns a scalar builtin type such as `int32` or `str`.
  [[nodiscard]] auto builtin(std::string_view name) -> type_id;
  /// Interns a prelude container instantiation such as `list[T]`.
  [[nodiscard]] auto builtin_generic(std::string_view name,
                                     std::vector<type_id> args) -> type_id;
  /// Interns a tuple type `(A, B, C)` from its element types.
  [[nodiscard]] auto tuple_of(std::vector<type_id> elements) -> type_id;
  /// Interns `array[T, n]`. `length` is the *value slot* holding the length
  /// — a `const_value_kind`/`symbolic_value_kind` id, or
  /// `k_unknown_type` when the length wasn't written or fell outside the
  /// reasoning fragment. `size` mirrors `length` as a plain integer when (and
  /// only when) the length is a closed constant, because layout and both
  /// backends need a byte count, not a proof term; it is `nullopt` for a
  /// symbolic length, which is exactly the case a backend must never see (see
  /// `spec/dependent-types-design.md` §3.1 — lowering rejects a runtime type
  /// whose length is still open).
  [[nodiscard]] auto array_of(type_id element, std::optional<uint64_t> size,
                              type_id length = k_unknown_type) -> type_id;
  /// Interns a function type `fn(params...) -> result`.
  [[nodiscard]] auto fn_of(std::vector<type_id> params, type_id result)
      -> type_id;
  /// Interns a reference type `&T` (or `&mut T` when `is_mut`).
  [[nodiscard]] auto ref_to(type_id inner, bool is_mut) -> type_id;
  /// Interns a raw pointer type `*T` (or `*mut T` when `is_mut`).
  [[nodiscard]] auto ptr_to(type_id inner, bool is_mut) -> type_id;
  /// Interns an instantiation of a user `type` declaration (struct, sum, or
  /// alias/opaque) with the given generic `args`.
  [[nodiscard]] auto user_type(const ast::type_decl &decl,
                               std::string_view module_name,
                               std::vector<type_id> args) -> type_id;
  /// Interns an in-scope generic type/value parameter.
  ///
  /// `arity` is 0 for an ordinary parameter and n for a declared n-argument
  /// constructor parameter (`F[_]` is 1) — the same name declared at two
  /// different kinds interns to two distinct ids, since the kind is part of
  /// what the parameter *is*.
  ///
  /// `decl` is the `[T]` that declared it, and when given it is what the
  /// parameter is keyed on. Without it, parameters are keyed by name alone
  /// and the `T` of one declaration is the *same id* as the `T` of every
  /// other — which is not a nuisance but a soundness hole: matching a
  /// callee's `list[T]` against a caller's `list[slice[T]]` then asks for
  /// `T := slice[T]`, an infinite type, and any matcher with an occurs check
  /// must either refuse it or be wrong. Scoping is how
  /// `infer::match_pattern` puts the real unifier onto these
  /// matches at all.
  ///
  /// Passing `nullptr` is for parameters with no declaration node to name
  /// them — `self` inside a trait, an associated type — which keep the old
  /// by-name identity because there is nothing else to key them on.
  [[nodiscard]] auto type_param(std::string_view name, size_t arity = 0,
                                const ast::type_param *decl = nullptr)
      -> type_id;
  /// Interns the associated type `assoc` of the type parameter `subject`'s
  /// impl of `trait[args]`. A subject that is a reference to one is for the
  /// iterator of a loop over the borrow (`checker::project`). See
  /// `type_entry::trait`.
  [[nodiscard]] auto projection(type_id subject, const ast::trait_decl &trait,
                                std::vector<type_id> args,
                                std::string_view assoc) -> type_id;
  /// The id `ref_to` made for these, if it was asked for them.
  [[nodiscard]] auto find_ref(type_id inner, bool is_mut) const
      -> std::optional<type_id>;
  /// The id `projection` made for these, if it was asked for them.
  [[nodiscard]] auto find_projection(type_id subject,
                                     const ast::trait_decl &trait,
                                     const std::vector<type_id> &args,
                                     std::string_view assoc) const
      -> std::optional<type_id>;
  /// What the associated type `assoc` of `subject`'s impl of `trait[args]`
  /// is, for any `subject`. The checker answers it from the impls while it
  /// lives (`set_projector`), and every substitution asks here.
  [[nodiscard]] auto project(type_id subject, const ast::trait_decl &trait,
                             std::vector<type_id> args, std::string_view assoc)
      -> type_id;
  using projector =
      std::function<type_id(type_id subject, const ast::trait_decl &trait,
                            std::vector<type_id> args, std::string_view assoc)>;
  auto set_projector(projector answer) -> void {
    projector_ = std::move(answer);
  }
  /// Interns an *unapplied* nominal type constructor of the given arity —
  /// `option` as a value of kind `[_]`, passable where a higher-kinded
  /// parameter is expected. `decl` is the user declaration behind it, or
  /// `nullptr` for a prelude generic (`option`, `list`, `result`, ...).
  /// Keyed on the declaration (or builtin name) alone, so every reference to
  /// the same constructor is one id.
  [[nodiscard]] auto ctor_ref(std::string_view name,
                              std::string_view module_name,
                              const ast::type_decl *decl, size_t arity)
      -> type_id;
  /// Interns an application of an in-scope higher-kinded *parameter* to
  /// argument types — the `F[A]` in a `trait functor[F[_]]` method
  /// signature. `head` must be a `type_param_kind` id with matching arity;
  /// the head is stored in `result` and the applied arguments in `args`.
  /// Deliberately abstract: substituting a concrete constructor for the head
  /// never rewrites one of these — the checker re-resolves the written type
  /// under the substitution instead, so `F[A]` with `F := option` interns as
  /// the ordinary `option[A]` id and id-equality holds.
  [[nodiscard]] auto param_app(type_id head, std::vector<type_id> args)
      -> type_id;
  /// `head` applied to `args`: the ordinary type for a constructor
  /// (`option[int32]`), and a `param_app` for a higher-kinded parameter.
  /// `nullopt` when `head` is neither, or takes another number of arguments.
  [[nodiscard]] auto apply(type_id head, std::vector<type_id> args)
      -> std::optional<type_id>;
  /// Interns a literal compile-time value used as a const generic argument
  /// (e.g. the `3` in `vec[T, 3]`), keyed on `underlying` (the value's
  /// scalar type, e.g. `usize`) and `value` so `vec[T, 3]` and `vec[T, 5]`
  /// are distinct types while two instantiations with the same literal
  /// collapse to one id.
  [[nodiscard]] auto const_value(type_id underlying, uint64_t value) -> type_id;
  /// Interns an *open* compile-time value — a canonical linear polynomial
  /// over in-scope value parameters, e.g. the `n + 1` in `vec[T, n + 1]`.
  /// Keyed on the polynomial's canonical form, so `m + n` and `n + m` intern
  /// to the same id and the table's id-equality invariant survives symbolic
  /// arithmetic. A polynomial that turns out to be closed is *not*
  /// representable here — it degrades to `const_value` instead, so every
  /// value has exactly one representation (`spec/dependent-types-design.md`
  /// §2.1).
  [[nodiscard]] auto symbolic_value(type_id underlying, linear_poly value)
      -> type_id;
  /// Interns a sum-type variant used as a compile-time value argument (the
  /// `open` in `connection[open]`), keyed on the sum declaration and the
  /// variant name so distinct states are distinct types. Variants compare by
  /// identity and nothing else — which is all §State Machines in Types needs,
  /// and is total.
  [[nodiscard]] auto const_variant(const ast::type_decl &sum_decl,
                                   std::string_view module_name,
                                   std::string_view variant_name) -> type_id;
  /// Interns a refinement type — a `base` constrained by a `where`
  /// `predicate` over `self`. Identity is *declaration-nominal*: keyed on
  /// `decl` (plus its resolved `args`, so `index[3]` and `index[5]` differ),
  /// which makes two identically-predicated declarations distinct types to
  /// the user while the solver still sees straight through both to
  /// `(base, predicate)`. An inline refinement (`x: int32 where self > 0`,
  /// with no declaration to name it) passes `decl == nullptr` and is keyed on
  /// its predicate node instead — one type per written occurrence.
  [[nodiscard]] auto refinement_of(const ast::type_decl *decl,
                                   std::string_view display_name,
                                   std::string_view module_name, type_id base,
                                   std::vector<type_id> args,
                                   const ast::expr *predicate) -> type_id;
  /// Mints a fresh, globally-unique inference variable for local parameter
  /// inference (see `src/semantic/check.cpp`'s unification engine). Unlike
  /// every other `type_table` constructor, this never structurally interns —
  /// each call returns a distinct id, since two variables must stay
  /// independently solvable even if they happen to arise identically. A
  /// variable left unsolved after inference behaves exactly like
  /// `k_unknown_type` everywhere (`is_unknown`, `compatible`, `display`), so
  /// a var that escapes unresolved is harmless rather than a false positive.
  [[nodiscard]] auto fresh_type_var() -> type_id;
  /// The type `some Trait[Args] + Other`, written at `written`, stands for
  /// when the parameters of the function that returns it are `args`. `bound`
  /// is what it promises at those arguments.
  [[nodiscard]] auto existential(const ast::existential_type *written,
                                 std::vector<bound_trait_ref> bound,
                                 std::vector<type_id> args) -> type_id;
  /// The existential `id` with `map` applied to each of its arguments.
  [[nodiscard]] auto
  map_existential(type_id id, const std::function<type_id(type_id)> &map)
      -> type_id;

  /// Looks up the data behind `id`; returns the `unknown` entry for an
  /// out-of-range id.
  [[nodiscard]] auto entry(type_id id) const -> const type_entry &;
  /// Mutable access to an already-minted entry, for backfilling a field that
  /// wasn't known at mint time (currently only `existential_kind`'s `result`
  /// — see `type_entry`'s doc comment). `id` must already be a valid,
  /// in-range id; unlike `entry`, this does not fall back to `unknown`.
  [[nodiscard]] auto mutable_entry(type_id id) -> type_entry &;
  /// The number of interned entries, so a caller can enumerate every live
  /// `type_id` as `[0, count())`. Used by `check_program` to precompute which
  /// interned types can carry a borrow (`type_classes::
  /// borrow_bearing_types`). Ids are dense and never reused, so a snapshot of
  /// this taken before an enumeration stays a valid upper bound even if the
  /// walk interns further types (`std::deque` keeps existing entries stable).
  [[nodiscard]] auto count() const -> std::size_t;
  /// Renders `id` for a diagnostic (`list[int32]`, `fn(int32) -> str`). A
  /// part that no program could write, such as a type that is not known yet,
  /// is a mark that `diagnostic_bag::emit` replaces with words
  /// (`src/parser/type_words.h`).
  [[nodiscard]] auto display(type_id id) const -> std::string;
  /// Renders `id` for a dump, a key, or a program's own text (`T.name()`).
  /// This is not for diagnostics: what is not known shows as `_`.
  [[nodiscard]] auto spelling(type_id id) const -> std::string;

  /// The interned id for the builtin `bool` type. Unlike every other
  /// builtin scalar (interned lazily on first use via `builtin`), `bool`
  /// is pre-interned unconditionally by the constructor, so this is a
  /// `const` lookup — no interning, no mutation. Exists for callers that
  /// hold a `const type_table&` and need a definite `bool` type_id for a
  /// type the checked program may never have happened to reference itself
  /// (lowering synthesizing a comparison for a desugared `for` loop, e.g.).
  [[nodiscard]] auto bool_type() const -> type_id;
  /// The interned id for the builtin `usize` type, pre-interned for the
  /// same reason and by the same mechanism as `bool_type` — used for a
  /// desugared indexed-container `for` loop's index/length values.
  [[nodiscard]] auto usize_type() const -> type_id;
  /// The interned id for the builtin `char` type, pre-interned for the
  /// same reason and by the same mechanism as `bool_type` — used as the
  /// element type of a desugared `for` loop over a `str`.
  [[nodiscard]] auto char_type() const -> type_id;

  /// Follows a `refinement_kind` to the type it refines, transitively (a
  /// refinement of a refinement is legal), and returns `id` unchanged for
  /// every other kind. A refinement *is* its base at runtime — the predicate
  /// is a compile-time fact, not a representation — so every question about
  /// representation, arithmetic, or layout asks it of the base. The one thing
  /// that must **not** strip is a narrowing coercion, which is precisely the
  /// place the predicate has to be discharged (`checker::check_narrowing`).
  [[nodiscard]] auto strip_refinement(type_id id) const -> type_id;

  /// Whether `id` is a compound value: `str`, the prelude generics (`list`,
  /// `option`, `result`, ...), tuple, fixed array, struct, sum, and
  /// `fn`/closure. The numbers, `bool`, `char` and `unit` are not.
  ///
  /// A language rule, not a representation: every value is laid out inline
  /// (`runtime::value_layouts`). Typing lets a compound value be used
  /// through a `&` without a `*` (`reference_is_transparent`), and a method
  /// on a compound type borrows its `self`, where a scalar `self` that is only
  /// read is passed by value (`checker::lent_self_type`).
  [[nodiscard]] auto is_compound_value(type_id id) const -> bool;

  /// Whether a `&` to `referent` has the same runtime representation as the
  /// value itself, so typing may treat the two alike.
  ///
  /// True for everything `is_compound_value` covers — `&xs` on a `list`
  /// costs no instruction, which is why `xs.len()` through a `&list[T]`
  /// parameter is the same code as through an owned one, the transparency
  /// the borrowing chapter describes. A number is the other case: `&n`
  /// *materializes* an address, and reading the number back out is a load,
  /// spelled `*n` (`codegen_stress/042`).
  ///
  /// Typing has to know the difference. Treating a `&int32` as an `int32`
  /// anyway is not a harmless shorthand — nothing emits the load, and the
  /// address is used as the number.
  ///
  /// Also true for a still-abstract referent (`&T` in a generic body, or an
  /// open leaf), which is the one place the two predicates differ. It is
  /// not *known* to need a load, and refusing it would break every generic
  /// that borrows; the instantiated copy is checked again with a real type,
  /// which is where the question can be answered.
  [[nodiscard]] auto reference_is_transparent(type_id referent) const -> bool;

  /// Rewrites `id` with every refinement inside it replaced by its base,
  /// however deeply nested — `option[index[n]]` becomes `option[usize]`,
  /// `array[positive, 4]` becomes `array[int32, 4]`.
  ///
  /// `strip_refinement` peels only the outermost layer, which is all the
  /// *checker* ever needs (an obligation is always about one value). Lowering
  /// needs more: a refinement is a compile-time fact with no runtime
  /// existence, and a backend that met one nested inside a container would
  /// have to invent a layout for something that has none. So the checker runs
  /// every type it hands downstream through this, and HIR, the VM, and LLVM
  /// never encounter a `refinement_kind` at all.
  ///
  /// Interning, so the result is an ordinary type id like any other.
  [[nodiscard]] auto erase_refinements(type_id id) -> type_id;

  /// Whether `id` is `unknown`, `error`, or a type parameter — anything the
  /// checker treats as "don't know, don't complain."
  [[nodiscard]] auto is_unknown(type_id id) const -> bool;
  /// Whether `id` is the builtin `bool`.
  [[nodiscard]] auto is_boolean(type_id id) const -> bool;
  /// Whether `id` is a builtin signed/unsigned integer type (including
  /// `byte`, `isize`, `usize`).
  [[nodiscard]] auto is_integer(type_id id) const -> bool;
  /// Whether `id` is a builtin `float32`/`float64`/`float128`.
  [[nodiscard]] auto is_float(type_id id) const -> bool;
  /// Whether `id` is an integer or float builtin.
  [[nodiscard]] auto is_numeric(type_id id) const -> bool;
  /// Whether `id` is the builtin `unit`.
  [[nodiscard]] auto is_unit(type_id id) const -> bool;
  /// Whether `id` is `never`, the type of what does not return.
  [[nodiscard]] auto is_never(type_id id) const -> bool;
  /// Whether `id` is a collection view — `slice[T]`/`mut slice[T]`, the
  /// borrowing values allowed to outlive a call. `str` is a view too, but
  /// not of elements: `bears_as_view` covers both.
  [[nodiscard]] auto is_view(type_id id) const -> bool;
  /// The element type of `id` when it is a `slice`, a `mut slice` or the
  /// standard library's `list`: a sequence whose length only the running
  /// program knows.
  [[nodiscard]] auto sequence_element(type_id id) const
      -> std::optional<type_id>;
  /// Whether `id` is the builtin `str`.
  [[nodiscard]] auto is_str(type_id id) const -> bool;
  /// Whether `id` is the standard library's owned `string` (`std.string`),
  /// which lends a `str` wherever one is expected (ch. 7).
  [[nodiscard]] auto is_owned_string(type_id id) const -> bool;
  /// Whether a value of `id` is a view for borrow tracking: a collection
  /// view or a `str`, which may borrow the `string` it was lent from.
  [[nodiscard]] auto bears_as_view(type_id id) const -> bool;
  /// Whether `id` is a mutable view (`mut slice[T]` / `mut cell[T]`).
  [[nodiscard]] auto is_mut_view(type_id id) const -> bool;
  /// Whether a value of `id` copies rather than moves (ch. 14, Copy and
  /// move): a builtin scalar (including `str`), `&T`, a raw pointer, or a
  /// read-only view. A type parameter is never `copy` here; whether its
  /// `copy` bound makes it one is the caller's to ask
  /// (`type_classes::copy_type_params`).
  [[nodiscard]] auto is_copy(type_id id) const -> bool;

  /// Whether a value of `found` is acceptable where `expected` is required.
  /// Unknown and error types are compatible with everything by design.
  ///
  /// This is *structural* compatibility only. Refinements are compared by
  /// their base — a `positive` is structurally an `int32` and vice versa —
  /// because the predicate is not a shape question: narrowing an `int32` to a
  /// `positive` is a **proof obligation**, raised and discharged by the
  /// checker (`check_narrowing`), not a type mismatch to report here. Were
  /// this to return `false` for the narrowing direction, every such site would
  /// report "type mismatch" and the solver would never get to prove anything.
  ///
  /// Value slots (`vec[T, n + 1]` against `vec[T, 3]`) compare by asking
  /// whether the equation between their polynomials is *satisfiable*, not
  /// whether they are identical — see `equation_satisfiable`. So a value slot
  /// that could still be solved stays compatible, exactly as an unsolved `T`
  /// does, while one that provably cannot (`n + 1 = 0` for `n: usize`) is
  /// rejected.
  ///
  /// The conversions a single value can undergo — lending a `T` as a `&T`,
  /// reading through an aggregate's `&T`, and weakening `&mut T` to `&T` or
  /// `*mut T` to `*T` — apply only at the top. Inside a type's arguments
  /// (`list[&mut int32]` against `list[&int32]`) no single value is there to
  /// convert, so reference-ness and mutability must match exactly
  /// (`nested_compatible`).
  [[nodiscard]] auto compatible(type_id expected, type_id found) const -> bool;

  /// How two value slots are compared: whether they could denote the same
  /// value.
  using value_slot_rule = std::function<bool(type_id expected, type_id found)>;

  /// `compatible`, with every pair of value slots compared by `values`
  /// instead of by satisfiability alone. `checker::accept` passes the rule
  /// that holds the enclosing declaration's value parameters rigid.
  [[nodiscard]] auto compatible_under(type_id expected, type_id found,
                                      const value_slot_rule &values) const
      -> bool;

private:
  [[nodiscard]] auto render(type_id id, audience reader) const -> std::string;
  [[nodiscard]] auto render_args(const std::vector<type_id> &args,
                                 audience reader) const -> std::string;
  [[nodiscard]] auto render_existential(
      const std::vector<bound_trait_ref> &bound, audience reader) const
      -> std::string;
  [[nodiscard]] auto render_length(const type_entry &item,
                                   audience reader) const -> std::string;
  [[nodiscard]] auto render_projection(const type_entry &item) const
      -> std::string;
  [[nodiscard]] auto compatible_impl(type_id expected, type_id found,
                                     const value_slot_rule *values) const
      -> bool;
  /// `compatible` for a type argument: a reference or raw pointer must meet
  /// one of the same kind and mutability. See `compatible`.
  [[nodiscard]] auto nested_compatible(type_id expected, type_id found,
                                       const value_slot_rule *values) const
      -> bool;
  /// Returns the existing id for `key` if already interned, otherwise
  /// stores `entry` and returns its new id.
  [[nodiscard]] auto intern(std::string key, type_entry entry) -> type_id;
  /// Whether two value slots could denote the same value — see `compatible`.
  [[nodiscard]] auto values_compatible(type_id expected, type_id found) const
      -> bool;
  /// Whether a value slot's unknowns are unsigned (so `>= 0`).
  [[nodiscard]] auto value_vars_non_negative(const type_entry &slot) const
      -> bool;

  // A `std::deque`, not `std::vector`: `entry()` returns `const type_entry &`
  // that callers routinely hold across further calls into this table (e.g.
  // `infer_method_call` holding its own `entry` across `find_method`/
  // `fn_type_of`, which can themselves intern new types). A `std::vector`
  // reallocates its backing storage on `push_back`, silently invalidating
  // every such reference the moment capacity is exceeded — a real,
  // previously-hit bug (a struct's own name reading back empty mid-
  // expression). `std::deque` never invalidates references to existing
  // elements on `push_back`, only iterators (which nothing here holds
  // across a mutation), while keeping the same O(1) indexed access
  // `entry()`/`intern()` rely on — a direct, representation-only fix for
  // the whole class of bug at once, rather than auditing every call site
  // that takes a `const type_entry &`.
  projector projector_;
  std::deque<type_entry> entries_;
  std::unordered_map<std::string, type_id> interned_;
};

/// Whether `name` is a builtin scalar type (`int32`, `str`, `bool`, ...).
[[nodiscard]] auto is_builtin_scalar_name(std::string_view name) -> bool;

/// The tuple element position `name` denotes, for the positional field
/// access `t.0` — or `nullopt` if `name` is not a plain decimal position.
///
/// The parser carries a tuple index through as a `field_expr`'s name text
/// (see its `int_lit` case in `parse_postfix_suffix`), so both the checker
/// and lowering need to recover the number from it, and must agree on
/// exactly which spellings count. Only plain decimal digits do: `t.0x1`,
/// `t.1_000`, and a suffixed `t.0u8` are all rejected rather than being
/// quietly reinterpreted, since a tuple position is a syntactic offset
/// rather than a numeric value.
[[nodiscard]] auto tuple_index_of(std::string_view name)
    -> std::optional<std::size_t>;

/// Expected generic-argument arity for a prelude container name, as an
/// inclusive [min, max] pair; `nullopt` when the name is not a prelude
/// container.
[[nodiscard]] auto builtin_generic_arity(std::string_view name)
    -> std::optional<std::pair<size_t, size_t>>;

/// Inclusive unsigned upper bound of a builtin integer type, up to
/// `uint128`'s; `nullopt` for non-integers.
[[nodiscard]] auto integer_max_value(std::string_view name)
    -> std::optional<unsigned __int128>;

/// True for the signed builtin integer type names (`int8`..`int128`,
/// `isize`); false for unsigned integer names and non-integer names.
[[nodiscard]] auto is_signed_integer_name(std::string_view name) -> bool;

/// The signed integer type to suggest for a value of the unsigned one `name`:
/// one that holds all its values (`int64` for `uint32`), except `isize` for
/// `usize` and `int128` for `uint128`.
[[nodiscard]] auto signed_type_for(std::string_view name) -> std::string_view;

} // namespace cinder::semantic
