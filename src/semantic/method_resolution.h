#pragma once

#include <deque>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "src/parser/ast.h"
#include "src/semantic/program_index.h"
#include "src/semantic/type_table.h"

namespace cinder::semantic::detail {

/// What each spelling of a type parameter refers to while resolving source
/// written in those spellings — a signature, a body, a bound. A scope, not a
/// solution: it answers a question about names, which is why it is keyed by
/// them. A solution is a `param_subst`; `checker::bindings_by_name` turns one
/// into the other where an instance body is about to be resolved under it.
using type_scope = std::unordered_map<std::string, type_id>;

/// One implementation of a trait for a type: an `impl` block, or the trait a
/// `deriving` clause gives a type. The checker keeps one for each and picks
/// among them in one place (`checker::find_impl`); the address identifies the
/// impl for the whole session.
struct impl_record {
  const ast::trait_decl *trait = nullptr;
  /// The block, and where it was written. The declaration is null for a
  /// `deriving` clause whose impl has not been made, which for a generic type
  /// is always: each instance gets its own methods.
  impl_ref ref{};
  const module_members *module = nullptr;
  /// The type whose `deriving` clause this is. Every instance has the trait.
  const ast::type_decl *derived_from = nullptr;
  /// The target and the trait's arguments, over the impl's own parameters.
  /// Resolved on the first lookup, since a type written in one impl can need
  /// another impl to be read.
  type_id target = k_unknown_type;
  std::vector<type_id> args{};
  enum class stage : uint8_t { unread, reading, read } header = stage::unread;
  /// Whether the header holds a value that only compile-time code can work out
  /// and that has not been worked out yet (`checker::read_late_headers`). The
  /// target then has a hole where the value belongs.
  bool late = false;
  /// Made by the rule that an iterator is its own collection
  /// (`checker::settle_own_collections`), with no impl written.
  bool by_rule = false;
  /// Made by that rule, and then replaced by an impl that a splice wrote. No
  /// lookup finds it.
  bool withdrawn = false;
};

struct method_entry {
  const ast::func_decl *decl = nullptr; ///< The method's declaration.
  const module_members *owner =
      nullptr; ///< Module the method should resolve types in.
  const ast::trait_decl *from_trait =
      nullptr; ///< Owning trait, if this is a default method.
  bool is_extension =
      false; ///< Whether this method came from an `extend` block.
  /// The trait this method implements, when it comes from a trait impl: the
  /// trait's default body, or the impl's own. Null for an `extend` block's
  /// method. The declaration and never the name, which two modules can share.
  const ast::trait_decl *trait_decl = nullptr;
  /// The impl the method comes from, when it has a trait.
  const impl_record *impl = nullptr;
  /// Whether this is the standard library's indexing or iteration of a
  /// built-in type, or the `into_iter` that every iterator has. Such an impl
  /// is there for bounds, so a call by name finds its methods only when
  /// nothing else has the name. A program's own trait may then have an
  /// `into_iter` for `str`.
  bool gives_way = false;
  /// File the method was written in. Every per-call instance of this method
  /// is re-checked, and name resolution reads imports out of the file being
  /// checked — so an instance checked under the *caller's* file cannot see
  /// anything the method's own module imported. That made a generic method
  /// unable to call an imported function at all (`undefined name`, reported
  /// against a line in the caller's file), which is why a generic stdlib
  /// module could not depend on another one.
  file_id_type file_id = 0;
  /// Bindings that are fixed for this method independent of any call — a
  /// higher-kinded trait default copied for one impl carries its
  /// trait's constructor parameter here (`F := option`), so re-checking a
  /// per-call instance of it resolves `F[A]` the same way its own check did.
  type_scope fixed_type_params{};
  /// Type parameters of the `impl` or `extend` block this method was declared
  /// in; a trait default's copy has those of its impl. Needed because a block's *own* generic
  /// parameters (`impl[T] get_it[T] for holder[T]`, `extend[T] holder[T]`)
  /// scope the method's signature and body without appearing on the method's
  /// `type_params` — so the method looks non-generic while being anything but.
  /// A non-null pointer to an *empty* vector is meaningful: it marks a method
  /// of a non-generic block over a possibly-generic target, which still needs
  /// per-receiver instances (see `impl_needs_instance`).
  const std::vector<ast::type_param> *block_type_params = nullptr;
  /// The block's target as a *pattern*, with the block's own type parameters
  /// left as `type_param` types (`holder[T]`). Rigid-unifying this against the
  /// concrete receiver is what solves those parameters at a call site; see
  /// `impl_generic_bindings`.
  type_id impl_target_pattern = k_unknown_type;
  /// The `where` clause of the `impl` block this method was declared in, or
  /// null (an `extend` block has none). It and the block's own parameter
  /// bounds are checked at each call, with the block's parameters solved
  /// from the receiver or the target.
  const std::vector<ast::where_constraint> *block_where = nullptr;
  /// The module and file the block was written in, when they are not
  /// `owner` and `file_id`: a trait's default body copied into an impl is
  /// owned by the trait's module, and the impl's bounds name things there.
  const module_members *block_module = nullptr;
  file_id_type block_file = 0;
};

/// An extra condition on a method lookup, past the method's name — see
/// `method_resolver::resolve`. Empty means "any method with that name".
using method_filter = std::function<bool(const method_entry &)>;

// ==========================================================================
//  Method resolution — what `receiver.name` refers to
//
//  Every method a program declares is filed in one of three tables, by what
//  the impl or `extend` block targets. `method_resolver` answers one
//  question over them: given a receiver type and a method name, which
//  method is meant, and which kind of method is it. It reads the tables and
//  the type table and nothing else.
//
//  Two things a lookup can need are not here, because they change checker
//  state: building the tables (`checker::build_method_table`) and deriving
//  the methods of a generic `deriving` type for one instantiation
//  (`checker::ensure_derived_instance_impls`). The checker runs the first
//  before it asks, and runs the second and asks again when the answer is
//  `none` — see `checker::resolve_method`.
// ==========================================================================

/// The tables a lookup reads. Methods are kept in deques, and the deques
/// have to stay deques: a generic `deriving` type derives lazily, per
/// concrete instantiation, so a lookup can append to a bucket while a caller
/// still holds the `const method_entry *` an earlier lookup returned. A
/// vector would reallocate and leave that pointer dangling; a deque never
/// invalidates references to existing elements on `push_back`. Same
/// reasoning, and the same bug class, as `type_table::entries_`.
struct method_tables {
  /// Impl, trait-default, and `extend` methods of a user type, keyed by its
  /// declaration.
  std::unordered_map<const ast::type_decl *, std::deque<method_entry>> declared;
  /// `extend`-block methods on a builtin type (`str`), keyed by the
  /// builtin's type-entry name since builtins have no `type_decl`.
  std::unordered_map<std::string, std::deque<method_entry>> extend_by_builtin;
  /// Impl-block methods whose target is a *prelude constructor* (`impl monad
  /// for option`), keyed by the constructor's name, for the same reason.
  /// Consulted for a call on any instantiation of the constructor
  /// (`option[int32].bind(...)`) and for type-qualified associated calls
  /// (`option.pure(...)`).
  std::unordered_map<std::string, std::deque<method_entry>> impl_by_builtin;
  /// Methods of the impls whose target is a parameter (`impl[T] named for
  /// T`, `impl[F[_], A] named for F[A]`), which no type's own table can list.
  /// Looked at for every receiver, after everything that names its type.
  std::deque<method_entry> blanket;
};

/// Where a resolved method came from. The origin is what a caller's
/// instantiation ladder dispatches on: a declared method may belong to a
/// generic impl, a builtin's inherent method has no declaration at all.
enum class method_origin : uint8_t {
  none,             ///< No method of this name reaches the receiver.
  declared,         ///< An impl, trait default, or `extend` on a user type.
  builtin_inherent, ///< Hard-coded in the compiler (`k_builtin_methods`).
  builtin_impl,     ///< An impl on a prelude constructor (`option`).
  builtin_extend,   ///< An `extend` block on a builtin (`str`).
};

struct method_resolution {
  method_origin origin = method_origin::none;
  /// The declaration found. Null for `none`. For `builtin_inherent` it is
  /// the impl or `extend` method of the same name when there is one, and
  /// otherwise null: the compiler's own methods have no declaration.
  const method_entry *method = nullptr;

  [[nodiscard]] auto found() const -> bool {
    return origin != method_origin::none;
  }
};

class method_resolver {
public:
  /// Whether the compiler itself defines `name` on this builtin receiver.
  /// A plain function: the table it reads belongs to the checker.
  using builtin_probe = bool (*)(const type_entry &, std::string_view);
  /// Whether a blanket impl's own bounds hold for a receiver. The checker
  /// answers it; without a probe they are taken to hold.
  using blanket_probe = std::function<bool(const method_entry &, type_id)>;

  /// How far the module of an `extend` block is from the code that asks:
  /// the nearest module's method is the one meant. Nothing when the block is
  /// not visible there. Without a probe every block is, and as near.
  using extension_probe =
      std::function<std::optional<int>(const method_entry &)>;

  method_resolver(const type_table &types, const method_tables &tables,
                  builtin_probe has_inherent, blanket_probe serves = {},
                  extension_probe distance = {})
      : types_(&types), tables_(&tables), has_inherent_(has_inherent),
        serves_(std::move(serves)), distance_(std::move(distance)) {}

  /// Resolves `name` on `receiver`.
  ///
  /// A receiver with a declaration is searched in `tables.declared`.
  /// Inherent and impl-provided methods take priority over trait defaults,
  /// which take priority over `extend`-block methods; among the first, an
  /// impl whose target names this exact instantiation beats one that covers
  /// it generically. `receiver` being unknown keeps the declaration-level
  /// behavior, for callers that have only a `type_entry`'s declaration.
  ///
  /// A receiver without one (a builtin) answers, in order: the compiler's
  /// own methods, an impl on its constructor, an `extend` block. A blanket
  /// impl comes last on both. A name the
  /// compiler defines is reported as `builtin_inherent`, since that is what
  /// a call dispatches to.
  ///
  /// `accepts`, when set, narrows the search past the name: a type may
  /// carry several impls of the same parameterized trait (`index[usize]`
  /// and `index[range[usize]]`), each contributing a method of the same
  /// name, and only the caller knows which one this use site means. A
  /// caller that picks an `extend` block's method this way finds it wherever
  /// the block is: it did not get there by the method's name.
  [[nodiscard]] auto resolve(type_id receiver, std::string_view name,
                             const method_filter &accepts = {}) const
      -> method_resolution;

  /// Like `resolve`, for a caller that has only a `type_entry` and, perhaps,
  /// the instantiation it came from (`k_unknown_type` when it does not).
  [[nodiscard]] auto resolve(const type_entry &entry, type_id instance,
                             std::string_view name,
                             const method_filter &accepts = {}) const
      -> method_resolution;

  /// The impl method `name` of a prelude constructor, looked up by the
  /// constructor's spelling alone (`option.pure(...)`), where no
  /// `type_entry` exists to resolve against.
  [[nodiscard]] auto constructor_method(std::string_view constructor,
                                        std::string_view name) const
      -> const method_entry *;

  /// Every method `name` that a trait impl gives `receiver` (or any instance
  /// of its declaration, when `instance` is unknown), in no useful order.
  [[nodiscard]] auto trait_methods(const type_entry &entry, type_id instance,
                                   std::string_view name) const
      -> std::vector<const method_entry *>;

  /// The method of another visible `extend` block that has as good a claim to
  /// a call of `chosen` on `receiver`, or null.
  [[nodiscard]] auto rival_extension(type_id receiver,
                                     const method_entry &chosen) const
      -> const method_entry *;

  /// A `pub` method `name` for the receiver in an `extend` block that the code
  /// asking does not see, or null.
  [[nodiscard]] auto hidden_extension(const type_entry &entry,
                                      type_id instance,
                                      std::string_view name) const
      -> const method_entry *;

  /// Every method name `entry` has through an impl or a visible `extend`, for
  /// the "did you mean" suggestion on an unknown method. Unsorted, with
  /// repeats.
  [[nodiscard]] auto declared_names(const type_entry &entry) const
      -> std::vector<std::string>;

  /// Whether `pattern` — an impl's target, with the block's own parameters
  /// left as parameters — can stand for `concrete`.
  ///
  /// `impl get_it for boxed[int32]` and `impl get_it for boxed[int64]` share
  /// a declaration, which is all method lookup used to consult, so a
  /// `boxed[int64]` receiver could resolve to the `int32` impl's body and be
  /// compiled under the wrong types.
  [[nodiscard]] auto target_pattern_matches(type_id pattern,
                                            type_id concrete) const -> bool;

  /// Whether a blanket impl's method applies to `instance`: its target has
  /// that shape and its bounds hold there.
  [[nodiscard]] auto blanket_applies(const method_entry &method,
                                     type_id instance) const -> bool;

  /// Whether `id` mentions a type parameter anywhere inside it — i.e.
  /// whether it is a *pattern* standing for many concrete types
  /// (`holder[T]`) rather than one (`holder[int32]`).
  [[nodiscard]] auto mentions_param(type_id id) const -> bool;

private:
  [[nodiscard]] auto resolve_declared(const type_entry &entry, type_id instance,
                                      std::string_view name,
                                      const method_filter &accepts) const
      -> const method_entry *;
  [[nodiscard]] auto resolve_builtin_impl(const type_entry &entry,
                                          type_id instance,
                                          std::string_view name,
                                          const method_filter &accepts) const
      -> const method_entry *;
  [[nodiscard]] auto resolve_blanket(type_id instance, std::string_view name,
                                     const method_filter &accepts) const
      -> const method_entry *;
  /// What each parameter of a pattern stands for, so far.
  struct matched_params {
    std::unordered_map<type_id, type_id> types;
    std::unordered_map<std::string, int64_t> values;
  };
  [[nodiscard]] auto pattern_matches(type_id pattern, type_id concrete,
                                     matched_params &matched) const -> bool;
  [[nodiscard]] auto mentions_open(type_id id) const -> bool;
  /// Whether `method` is called `name` and still there.
  [[nodiscard]] static auto is_named(const method_entry &method,
                                     std::string_view name) -> bool;
  /// The methods of the `extend` blocks for the receiver, visible or not. An
  /// empty `name` asks for all of them.
  [[nodiscard]] auto extensions(const type_entry &entry, type_id instance,
                                std::string_view name) const
      -> std::vector<const method_entry *>;
  [[nodiscard]] auto distance(const method_entry &method) const
      -> std::optional<int>;
  /// The order between `extend` blocks: the nearest module first, and then a
  /// block for this very instantiation (`extend cell[int32]`) before one for
  /// every instantiation.
  using extension_rank = std::pair<int, bool>;
  [[nodiscard]] auto rank_of(const method_entry &method,
                             const method_filter &accepts) const
      -> std::optional<extension_rank>;
  [[nodiscard]] auto resolve_extension(const type_entry &entry,
                                       type_id instance, std::string_view name,
                                       const method_filter &accepts) const
      -> const method_entry *;

  const type_table *types_;
  const method_tables *tables_;
  builtin_probe has_inherent_;
  blanket_probe serves_;
  extension_probe distance_;
};

} // namespace cinder::semantic::detail
