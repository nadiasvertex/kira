#include "src/core/verify.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "src/core/intrinsics.h"
#include "src/semantic/aggregate_shape.h"
#include "src/semantic/linear_poly.h"

/// The core verifier. Every rule in `verify.h` is checked by the function
/// named after its group: `check_type` (T), `check_place`/`walk_steps` (P),
/// `check_use`/`check_borrow`/`check_move` (A), `check_call`/`check_callee`
/// (C), the `check_*` expression functions (E), `check_stmt` (S), and
/// `check_function`/`check_static` (F). A malformed node (a null child, or a
/// node whose kind does not match its class) is reported as "F0".
namespace cinder::core {
namespace {

using semantic::field_shape;
using semantic::type_entry;
using semantic::type_kind;
using semantic::variant_shape;

/// Types nest only a few levels deep; anything deeper is a cycle.
constexpr int k_max_type_depth = 64;

/// M1 treats a longer array as an open column: its tests list every element.
constexpr std::uint64_t k_max_covered_array = 64;
/// The steps M1's coverage search takes for one match before it stops and
/// counts the arms as covering.
constexpr std::size_t k_coverage_budget = 100000;

/// How a local came into scope. Decides P4 at the root, A2 for a move from
/// it, and S2's "a whole local whose `let` had no value".
enum class local_kind : std::uint8_t {
  param,
  let_with_value,
  let_without_value,
  binding,
  alias_binding,  ///< An `alias` pattern binding: a place alias.
  capture_value,  ///< A `copy` or `move` capture.
  capture_borrow, ///< A `borrow` or `borrow_mut` capture: a place alias.
};

struct local {
  symbol_id symbol = semantic::k_invalid_symbol_id;
  type_id type = k_unknown_type;
  writability root = writability::immutable_binding;
  local_kind kind = local_kind::let_with_value;
};

/// What walking a place found: its type, its writability (P4), and why a
/// move out of it would break A2 (empty when a move is allowed). `valid` is
/// false once a step could not be followed; nothing after it is checked.
struct place_facts {
  type_id type = k_unknown_type;
  writability access = writability::writable;
  std::string_view move_block = {};
  bool valid = true;
};

/// The function or lambda body being checked: what `return` and `yield`
/// take, and how many loops enclose the current point.
struct body_frame {
  type_id return_type = k_unknown_type;
  bool generator = false;
  type_id yield_type = k_unknown_type;
  int loops = 0;
};

/// The first offending sub-type for each of T1, T2 and T3.
using type_problems = std::array<std::optional<type_id>, 3>;

/// A type read under a substitution, without interning the result: `type`
/// with each generic parameter that `env` maps replaced by its image. The
/// bound rules (B1 to B3) compare a callee's bounds, an impl's and a trait's
/// under their arguments this way, so the verifier makes no type of its own.
struct view_env;
struct view {
  type_id type = k_unknown_type;
  const view_env *env = nullptr;
};
struct view_env {
  std::unordered_map<type_id, view> images;
};

/// What the function being checked may assume of one generic parameter:
/// `subject: trait[args]`, from its bounds, a trait's `requires`, a
/// concept's constraints, or an enclosing `static_if` arm.
struct bound_fact {
  type_id subject = k_unknown_type;
  const ast::trait_decl *trait = nullptr;
  std::vector<view> args;
};

/// How deep the bound rules follow one requirement into the next (an impl's
/// bounds, a concept's constraints, a trait's `requires`) before taking it as
/// met: only a cycle goes this deep.
constexpr int k_max_bound_depth = 32;

[[nodiscard]] auto describe(writability access) -> std::string_view {
  switch (access) {
  case writability::writable:
    return "writable";
  case writability::immutable_binding:
    return "an immutable binding";
  case writability::behind_shared_ref:
    return "behind a shared reference";
  case writability::static_value:
    return "a static";
  }
  return "of unknown writability";
}

[[nodiscard]] auto describe(receiver_mode mode) -> std::string_view {
  switch (mode) {
  case receiver_mode::none:
    return "none";
  case receiver_mode::shared:
    return "shared";
  case receiver_mode::exclusive:
    return "exclusive";
  case receiver_mode::by_value:
    return "by_value";
  case receiver_mode::consuming:
    return "consuming";
  }
  return "unknown";
}

/// The node as its concrete class, or null when the kind lies about it.
template <typename T> [[nodiscard]] auto as(const node &n) -> const T * {
  return dynamic_cast<const T *>(&n);
}

[[nodiscard]] auto has_break(const node *n, bool in_loop) -> bool;

[[nodiscard]] auto has_break_in_place(const place &p, bool in_loop) -> bool {
  if (has_break(p.root.value.get(), in_loop)) {
    return true;
  }
  return std::ranges::any_of(
      p.path, [&](const projection &s) { return has_break(s.subscript.get(), in_loop); });
}

/// Whether `n` holds a `break` that leaves the loop being examined. `in_loop`
/// is true inside a loop nested in it, whose `break`s belong to that loop. A
/// `break` cannot cross a lambda, so lambda bodies are not entered.
[[nodiscard]] auto has_break(const node *n, bool in_loop) -> bool {
  if (n == nullptr) {
    return false;
  }
  const auto any = [&](const auto &nodes) {
    return std::ranges::any_of(nodes, [&](const auto &c) { return has_break(c.get(), in_loop); });
  };
  switch (n->kind) {
  case node_kind::break_stmt:
    return !in_loop;
  case node_kind::literal:
  case node_kind::value_param:
  case node_kind::function_ref:
  case node_kind::lambda:
  case node_kind::continue_stmt:
    return false;
  case node_kind::use:
    return has_break_in_place(static_cast<const use *>(n)->from, in_loop);
  case node_kind::borrow:
    return has_break_in_place(static_cast<const borrow *>(n)->of, in_loop);
  case node_kind::call: {
    const auto *c = static_cast<const call *>(n);
    return has_break(c->target.value.get(), in_loop) || any(c->args);
  }
  case node_kind::primitive:
    return any(static_cast<const primitive *>(n)->operands);
  case node_kind::cast:
    return has_break(static_cast<const cast *>(n)->operand.get(), in_loop);
  case node_kind::tuple_init:
  case node_kind::array_init:
  case node_kind::struct_init:
    return any(static_cast<const aggregate_init *>(n)->elements);
  case node_kind::variant_init:
    return any(static_cast<const variant_init *>(n)->payload);
  case node_kind::block: {
    const auto *b = static_cast<const block *>(n);
    return any(b->statements) || has_break(b->result.get(), in_loop);
  }
  case node_kind::if_expr: {
    const auto *i = static_cast<const if_expr *>(n);
    return has_break(i->condition.get(), in_loop) || has_break(i->then_branch.get(), in_loop) ||
           has_break(i->else_branch.get(), in_loop);
  }
  case node_kind::match_expr: {
    const auto *m = static_cast<const match_expr *>(n);
    return has_break_in_place(m->subject, in_loop) ||
           std::ranges::any_of(m->arms, [&](const match_arm &arm) {
             return has_break(arm.guard.get(), in_loop) || has_break(arm.body.get(), in_loop);
           });
  }
  case node_kind::await_expr:
    return has_break(static_cast<const await_expr *>(n)->task.get(), in_loop);
  case node_kind::host_call:
    return any(static_cast<const host_call *>(n)->args);
  case node_kind::let:
    return has_break(static_cast<const let *>(n)->value.get(), in_loop);
  case node_kind::assign: {
    const auto *a = static_cast<const assign *>(n);
    return has_break_in_place(a->target, in_loop) || has_break(a->value.get(), in_loop);
  }
  case node_kind::expr_stmt:
    return has_break(static_cast<const expr_stmt *>(n)->value.get(), in_loop);
  case node_kind::while_loop: {
    const auto *w = static_cast<const while_loop *>(n);
    return has_break(w->condition.get(), in_loop) || has_break(w->body.get(), true) ||
           has_break(w->step.get(), true);
  }
  case node_kind::return_stmt:
  case node_kind::yield_stmt:
    return has_break(static_cast<const jump *>(n)->value.get(), in_loop);
  case node_kind::contract_check:
    return has_break(static_cast<const contract_check *>(n)->condition.get(), in_loop);
  case node_kind::borrow_end_check:
    return false;
  }
  return false;
}

/// A loop with no condition, or the literal `true`, and no `break` of its own.
[[nodiscard]] auto never_exits(const semantic::type_table &types, const while_loop &w) -> bool {
  if (w.condition != nullptr) {
    const auto *lit = as<literal>(*w.condition);
    if (lit == nullptr || w.condition->kind != node_kind::literal || lit->spelling != "true" ||
        lit->type != types.bool_type()) {
      return false;
    }
  }
  return !has_break(w.body.get(), false) && !has_break(w.step.get(), false);
}

/// The one definition of "diverges" (`nodes.h`, `expr`).
[[nodiscard]] auto diverges(const semantic::type_table &types, const expr *e) -> bool {
  if (e == nullptr) {
    return false;
  }
  if (const auto &entry = types.entry(e->type);
      entry.kind == semantic::type_kind::builtin_kind && entry.name == "never") {
    return true;
  }
  if (const auto *b = as<block>(*e); b != nullptr && e->kind == node_kind::block) {
    if (b->result != nullptr) {
      return diverges(types, b->result.get());
    }
    if (b->statements.empty() || b->statements.back() == nullptr) {
      return false;
    }
    const auto &last = *b->statements.back();
    if (last.kind == node_kind::return_stmt || last.kind == node_kind::break_stmt ||
        last.kind == node_kind::continue_stmt) {
      return true;
    }
    if (const auto *s = as<expr_stmt>(last); s != nullptr && last.kind == node_kind::expr_stmt) {
      return diverges(types, s->value.get());
    }
    if (const auto *w = as<while_loop>(last); w != nullptr && last.kind == node_kind::while_loop) {
      return never_exits(types, *w);
    }
    return false;
  }
  if (const auto *i = as<if_expr>(*e); i != nullptr && e->kind == node_kind::if_expr) {
    return i->else_branch != nullptr && diverges(types, i->then_branch.get()) &&
           diverges(types, i->else_branch.get());
  }
  if (const auto *m = as<match_expr>(*e); m != nullptr && e->kind == node_kind::match_expr) {
    if (m->arms.empty()) {
      return false;
    }
    for (const auto &arm : m->arms) {
      if (!diverges(types, arm.body.get())) {
        return false;
      }
    }
    return true;
  }
  return false;
}

class verifier {
public:
  verifier(std::span<const module *const> program, const core::program_facts &facts)
      : program_(program), facts_(facts), types_(facts.types()) {
    for (const auto *m : program_) {
      if (m == nullptr) {
        continue;
      }
      for (const auto &s : m->statics) {
        statics_.emplace(static_key(m->name, s.name), s.type);
      }
      for (const auto &f : m->functions) {
        if (f != nullptr && f->decl != nullptr) {
          functions_.emplace(f->decl, f.get());
        }
      }
      for (const auto &d : m->intrinsics) {
        declared_intrinsics_.emplace(d.name, &d);
      }
    }
  }

  auto run() -> std::vector<violation> {
    for (const auto *m : program_) {
      if (m == nullptr) {
        report("F0", {}, "the program holds a null module");
        continue;
      }
      module_ = m->name;
      auto names = std::unordered_set<std::string_view>{};
      for (const auto &f : m->functions) {
        if (f == nullptr) {
          function_.clear();
          report("F0", {}, "the module holds a null function");
          continue;
        }
        check_function(*f);
        if (!names.insert(f->name).second) {
          report("F5", f->span,
                 std::format("another function of the module is named `{}`",
                             f->name));
        }
      }
      for (const auto &s : m->statics) {
        check_static(s);
      }
    }
    return std::move(violations_);
  }

private:
  std::span<const module *const> program_;
  core::program_facts facts_;
  const semantic::type_table &types_;
  std::unordered_map<std::string, type_id> statics_;
  std::unordered_multimap<const ast::func_decl *, const function *> functions_;
  std::unordered_multimap<std::string, const intrinsic_decl *> declared_intrinsics_;

  std::vector<violation> violations_;
  std::string module_;
  std::string function_;
  /// The function being checked runs only while compiling (E12).
  bool compile_time_ = false;
  std::unordered_set<type_id> generic_params_;
  /// The builtin types each domain-limited generic parameter ranges over
  /// here (`function::domains`, narrowed inside a `static_if` arm).
  std::unordered_map<type_id, std::vector<type_id>> domains_;
  /// The parameters the enclosing `static_if` arms know are `copy`.
  std::vector<type_id> copy_params_;
  std::unordered_set<symbol_id> introduced_; ///< F1, per function.
  std::unordered_set<const stmt *> placed_checks_; ///< `borrow_end_check`s.
  /// The steps M1's coverage search may still take for the current match.
  std::size_t coverage_budget_ = 0;
  /// What the function being checked may assume of its generic parameters
  /// (B1 to B3): its bounds and those of the enclosing `static_if` arms.
  std::vector<bound_fact> bound_facts_;
  /// The substitutions `bound_facts_` and the bound checks read through,
  /// kept for the whole function so a view never outlives its map.
  std::deque<view_env> bound_envs_;
  /// The environments of the associated types `resolve` reads off an impl.
  mutable std::deque<view_env> projection_envs_;
  /// The bound rules apply here: false in a template that is checked per
  /// instance (`function::checked_per_instance`), which states no bounds.
  bool bounds_apply_ = true;
  std::vector<local> env_;
  body_frame frame_;

  // ------------------------------------------------------------------------
  //  Reporting and type queries
  // ------------------------------------------------------------------------

  static auto static_key(std::string_view module_name, std::string_view name) -> std::string {
    return std::format("{}\x1f{}", module_name, name);
  }

  [[nodiscard]] static auto trait_name(const ast::trait_decl *trait)
      -> std::string {
    return trait != nullptr ? trait->name : std::string{};
  }

  auto report(std::string_view rule, source_span span, std::string message) -> void {
    violations_.push_back(violation{.rule = std::string(rule),
                                    .module = module_,
                                    .function = function_,
                                    .span = span,
                                    .message = std::move(message)});
  }

  /// Reports `rule` when `found` is not `expected`.
  auto expect_type(std::string_view rule, source_span span, type_id found, type_id expected,
                   std::string_view what) -> void {
    if (!same_here(found, expected)) {
      report(rule, span,
             std::format("{} has type `{}`, expected `{}`", what, show(found), show(expected)));
    }
  }

  /// `expect_type` for the value of an operand. One that diverges has none, so
  /// its type is not compared (`nodes.h`, `expr`).
  auto expect_value(std::string_view rule, source_span span, const expr &operand, type_id expected,
                    std::string_view what) -> void {
    if (!diverges(types_, &operand)) {
      expect_type(rule, span, operand.type, expected, what);
    }
  }

  /// Whether `a` and `b` are one type under the enclosing `static_if` arms: a
  /// parameter whose domain holds one type is that type (E6).
  [[nodiscard]] auto same_here(type_id a, type_id b) const -> bool {
    if (a == b) {
      return true;
    }
    auto env = view_env{};
    for (const auto &[param, members] : domains_) {
      if (members.size() == 1) {
        env.images.emplace(param, view{members.front(), nullptr});
      }
    }
    return !env.images.empty() && a != k_unknown_type && b != k_unknown_type &&
           same_view({a, &env}, {b, &env});
  }

  [[nodiscard]] auto show(type_id id) const -> std::string { return types_.spelling(id); }
  [[nodiscard]] auto entry(type_id id) const -> const type_entry & { return types_.entry(id); }

  [[nodiscard]] auto is_builtin(type_id id, std::string_view name) const -> bool {
    const auto &e = entry(id);
    return e.kind == type_kind::builtin_kind && e.name == name;
  }
  [[nodiscard]] auto is_generic(type_id id, std::string_view name) const -> bool {
    const auto &e = entry(id);
    return e.kind == type_kind::builtin_generic_kind && e.name == name;
  }
  [[nodiscard]] auto is_unit(type_id id) const -> bool { return is_builtin(id, "unit"); }
  [[nodiscard]] auto is_bool(type_id id) const -> bool { return id == types_.bool_type(); }
  [[nodiscard]] auto is_integer(type_id id) const -> bool {
    return entry(id).kind == type_kind::builtin_kind && types_.is_integer(id);
  }
  /// A builtin scalar: an integer, a float, `bool` or `char`.
  [[nodiscard]] auto is_scalar(type_id id) const -> bool {
    return entry(id).kind == type_kind::builtin_kind &&
           (types_.is_numeric(id) || is_bool(id) || is_builtin(id, "char"));
  }
  [[nodiscard]] auto is_raw_pointer(type_id id) const -> bool {
    return entry(id).kind == type_kind::ptr_kind;
  }
  /// The types `id` stands for: the members of a domain-limited parameter's
  /// domain, or `id` itself. A rule that holds of a literal, a cast or a
  /// primitive holds of one typed by such a parameter when it holds of every
  /// member (E1 to E3).
  [[nodiscard]] auto members(type_id id) const -> std::vector<type_id> {
    if (const auto found = domains_.find(id); found != domains_.end()) {
      return found->second;
    }
    return {id};
  }
  /// Whether `id` copies: `program_facts::is_copy`, or a parameter an
  /// enclosing `static_if` arm knows is `copy`.
  [[nodiscard]] auto is_copy(type_id id) const -> bool {
    return facts_.is_copy(id, copy_params_);
  }
  [[nodiscard]] auto all_members(type_id id, const auto &holds) const -> bool {
    return std::ranges::all_of(members(id), holds);
  }

  /// The recorded shape of `id`: `facts.shapes()`, then `open_shapes` for a
  /// type that mentions a generic parameter. Null when neither has one.
  [[nodiscard]] auto shape_of(type_id id) const -> const semantic::aggregate_shape * {
    if (const auto found = facts_.shapes().find(id); found != facts_.shapes().end()) {
      return &found->second;
    }
    if (const auto found = facts_.open_shapes().find(id); found != facts_.open_shapes().end()) {
      return &found->second;
    }
    return nullptr;
  }

  /// A struct's fields, from the recorded shape; null when none is recorded.
  [[nodiscard]] auto fields_of(type_id id) const -> const std::vector<field_shape> * {
    if (entry(id).kind != type_kind::struct_kind) {
      return nullptr;
    }
    const auto *shape = shape_of(id);
    return shape == nullptr ? nullptr : &shape->fields;
  }

  /// A sum's variants. From `facts.shapes()` when recorded; for `option` and
  /// `result` without a shape, from the type's arguments in the order the
  /// checker records them (`some`, `none`; `ok`, `err`).
  [[nodiscard]] auto variants_of(type_id id) const -> std::optional<std::vector<variant_shape>> {
    const auto &e = entry(id);
    const bool prelude_sum = e.kind == type_kind::builtin_generic_kind &&
                             (e.name == "option" || e.name == "result");
    if (e.kind != type_kind::sum_kind && !prelude_sum) {
      return std::nullopt;
    }
    if (const auto *shape = shape_of(id)) {
      return shape->variants;
    }
    if (e.name == "option" && e.args.size() == 1) {
      return std::vector<variant_shape>{{.name = "some", .payload = {e.args[0]}},
                                        {.name = "none", .payload = {}}};
    }
    if (e.name == "result" && e.args.size() == 2) {
      return std::vector<variant_shape>{{.name = "ok", .payload = {e.args[0]}},
                                        {.name = "err", .payload = {e.args[1]}}};
    }
    return std::nullopt;
  }

  // ------------------------------------------------------------------------
  //  Types: T1, T2, T3
  // ------------------------------------------------------------------------

  auto find_type_problems(type_id id, int depth, type_problems &out) const -> void {
    if (depth > k_max_type_depth) {
      return;
    }
    const auto &e = entry(id);
    const auto note = [&](std::size_t rule) {
      if (!out.at(rule)) {
        out.at(rule) = id;
      }
    };
    const auto all = [&](const std::vector<type_id> &ids) {
      for (const auto arg : ids) {
        find_type_problems(arg, depth + 1, out);
      }
    };
    switch (e.kind) {
    case type_kind::unknown_kind:
    case type_kind::error_kind:
    case type_kind::type_var_kind:
      note(0);
      return;
    case type_kind::refinement_kind:
    case type_kind::existential_kind:
    case type_kind::ctor_ref_kind:
      note(1);
      return;
    case type_kind::type_param_kind:
      if (!is_own_param(id)) {
        note(2);
      }
      all(e.args);
      return;
    case type_kind::symbolic_value_kind:
      for (const auto &term : e.value.terms) {
        const auto param = semantic::poly_var_identity(term.var);
        if (!param || !generic_params_.contains(*param)) {
          note(2);
        }
      }
      return;
    case type_kind::const_value_kind:
    case type_kind::const_variant_kind:
      return;
    case type_kind::ref_kind:
    case type_kind::ptr_kind:
    case type_kind::array_kind:
    case type_kind::fn_kind:
    case type_kind::param_app_kind:
      find_type_problems(e.result, depth + 1, out);
      all(e.args);
      return;
    case type_kind::builtin_kind:
    case type_kind::builtin_generic_kind:
    case type_kind::tuple_kind:
    case type_kind::struct_kind:
    case type_kind::sum_kind:
    case type_kind::opaque_kind:
      all(e.args);
      return;
    }
  }

  [[nodiscard]] auto problems_of(type_id id) const -> type_problems {
    auto out = type_problems{};
    find_type_problems(id, 0, out);
    return out;
  }

  /// T1–T3 for one type held by a node. `call_rule` overrides the id
  /// reported for all three (C6 reports a callee's generic arguments as a
  /// call problem).
  auto check_type(type_id id, source_span span, std::string_view what,
                  std::string_view call_rule = {}) -> void {
    static constexpr std::array<std::string_view, 3> rules{"T1", "T2", "T3"};
    static constexpr std::array<std::string_view, 3> reasons{
        "is not settled",
        "is a refinement, an existential or an unapplied constructor",
        "is a parameter this function does not list in `generic_params`",
    };
    const auto found = problems_of(id);
    for (std::size_t rule = 0; rule < rules.size(); ++rule) {
      if (!found.at(rule)) {
        continue;
      }
      const auto id_for = call_rule.empty() ? rules.at(rule) : call_rule;
      report(id_for, span,
             std::format("{} has type `{}`, in which `{}` {}", what, show(id), show(*found.at(rule)),
                         reasons.at(rule)));
    }
  }

  // ------------------------------------------------------------------------
  //  Scope
  // ------------------------------------------------------------------------

  [[nodiscard]] auto lookup(symbol_id symbol) const -> const local * {
    for (auto it = env_.rbegin(); it != env_.rend(); ++it) {
      if (it->symbol == symbol) {
        return &*it;
      }
    }
    return nullptr;
  }

  /// Brings a symbol into scope. F1: once per function, never invalid.
  auto introduce(symbol_id symbol, type_id type, writability root, local_kind kind,
                 source_span span) -> void {
    if (symbol == semantic::k_invalid_symbol_id) {
      report("F1", span, "a local is introduced with the invalid symbol id");
    } else if (!introduced_.insert(symbol).second) {
      report("F1", span, std::format("symbol {} is introduced more than once", symbol));
    }
    env_.push_back(local{.symbol = symbol, .type = type, .root = root, .kind = kind});
  }

  auto leave_scope(std::size_t mark) -> void {
    env_.erase(env_.begin() + static_cast<std::ptrdiff_t>(mark), env_.end());
  }

  // ------------------------------------------------------------------------
  //  Places: P1, P2, P3, P4
  // ------------------------------------------------------------------------

  /// P1 and the root half of P4.
  auto check_root(const place_root &root, source_span span) -> place_facts {
    auto facts = place_facts{.type = root.type};
    check_type(root.type, span, "a place root");
    switch (root.kind) {
    case place_root::origin::local: {
      const auto *found = lookup(root.symbol);
      if (found == nullptr) {
        report("P1", span, std::format("a local root names symbol {}, which is not in scope here",
                                       root.symbol));
        facts.valid = false;
        return facts;
      }
      expect_type("P1", span, root.type, found->type, "a local root");
      facts.access = found->root;
      if (found->kind == local_kind::alias_binding || found->kind == local_kind::capture_borrow) {
        facts.move_block = "rooted at an alias of another place";
      }
      return facts;
    }
    case place_root::origin::global: {
      const auto found = statics_.find(static_key(root.module, root.name));
      if (found == statics_.end()) {
        report("P1", span,
               std::format("a global root names `{}.{}`, which is not a static of the program",
                           root.module, root.name));
      } else {
        expect_type("P1", span, root.type, found->second, "a global root");
      }
      facts.access = writability::static_value;
      facts.move_block = "rooted at a static";
      return facts;
    }
    case place_root::origin::temporary:
      facts.access = writability::writable;
      if (root.value == nullptr) {
        report("P1", span, "a temporary root has no value");
        facts.valid = false;
        return facts;
      }
      check_expr(*root.value);
      expect_type("P1", span, root.type, root.value->type, "a temporary root");
      return facts;
    }
    report("F0", span, "a place root has an unknown origin");
    facts.valid = false;
    return facts;
  }

  /// P2 for every step, P3 for `variant_payload`, and the step half of P4.
  /// `test` is the pattern test at the current position when the steps are a
  /// binding's path (`in_binding`), and null where no test applies.
  auto walk_steps(place_facts &facts, const std::vector<projection> &path, source_span span,
                  const pattern_test *test, bool in_binding) -> void {
    for (const auto &step : path) {
      if (!facts.valid) {
        return;
      }
      check_type(step.type, span, "a projection");
      const auto expected = step_target(facts, step, span, test, in_binding);
      if (!expected) {
        facts.valid = false;
        return;
      }
      if (!same_here(*expected, step.type)) {
        report("P2", span,
               std::format("a projection says it gives `{}`, but the step from `{}` gives `{}`",
                           show(step.type), show(facts.type), show(*expected)));
      }
      facts.type = step.type;
    }
  }

  /// The type one step gives from `facts.type`, or nullopt after reporting
  /// why the step is invalid there.
  auto step_target(place_facts &facts, const projection &step, source_span span,
                   const pattern_test *&test, bool in_binding) -> std::optional<type_id> {
    const auto base = facts.type;
    const auto &e = entry(base);
    const auto invalid = [&](std::string message) -> std::optional<type_id> {
      report("P2", span, std::move(message));
      return std::nullopt;
    };
    switch (step.kind) {
    case projection::step::field: {
      test = record_part(test, step.index);
      if (e.kind != type_kind::struct_kind) {
        return invalid(std::format("a field step on `{}`, which is not a struct", show(base)));
      }
      const auto *fields = fields_of(base);
      if (fields == nullptr) {
        return invalid(std::format("a field step on `{}`, which has no recorded shape", show(base)));
      }
      if (step.index >= fields->size()) {
        return invalid(std::format("field index {} is out of range for `{}`, which has {} fields",
                                   step.index, show(base), fields->size()));
      }
      const auto &field = (*fields)[step.index];
      if (field.name != step.name) {
        report("P2", span,
               std::format("field {} of `{}` is `{}`, but the step names `{}`", step.index,
                           show(base), field.name, step.name));
      }
      return field.type;
    }
    case projection::step::tuple_element:
      test = test != nullptr && test->kind == pattern_test::form::tuple &&
                     step.index < test->parts.size()
                 ? &test->parts[step.index]
                 : nullptr;
      if (e.kind != type_kind::tuple_kind) {
        return invalid(std::format("a tuple element step on `{}`, which is not a tuple", show(base)));
      }
      if (step.index >= e.args.size()) {
        return invalid(std::format("tuple index {} is out of range for `{}`", step.index, show(base)));
      }
      return e.args[step.index];
    case projection::step::variant_payload:
      return payload_target(step, span, base, test, in_binding);
    case projection::step::deref:
      test = test != nullptr && test->kind == pattern_test::form::deref &&
                     !test->parts.empty()
                 ? &test->parts.front()
                 : nullptr;
      if (e.kind != type_kind::ref_kind && e.kind != type_kind::ptr_kind) {
        return invalid(std::format("a deref step on `{}`, which is not a reference or raw pointer",
                                   show(base)));
      }
      facts.access = e.is_mut ? writability::writable : writability::behind_shared_ref;
      if (e.kind == type_kind::ptr_kind) {
        // What a raw pointer points at is storage of its own: nothing before
        // the pointer limits a move out of it.
        facts.move_block = {};
      } else if (facts.move_block.empty()) {
        facts.move_block = "behind a reference";
      }
      return e.result;
    case projection::step::element:
      test = element_part(test, step);
      return element_target(facts, step, span, base, in_binding);
    }
    report("F0", span, "a projection has an unknown step kind");
    return std::nullopt;
  }

  /// The part of a `record` test that tests field `index`, if any.
  [[nodiscard]] static auto record_part(const pattern_test *test, std::size_t index)
      -> const pattern_test * {
    if (test == nullptr || test->kind != pattern_test::form::record) {
      return nullptr;
    }
    for (std::size_t k = 0; k < test->field_indices.size() && k < test->parts.size(); ++k) {
      if (test->field_indices[k] == index) {
        return &test->parts[k];
      }
    }
    return nullptr;
  }

  /// The part of an `array` test that tests the element `step` names, if any.
  [[nodiscard]] static auto element_part(const pattern_test *test, const projection &step)
      -> const pattern_test * {
    if (test == nullptr || test->kind != pattern_test::form::array || !is_literal_index(step)) {
      return nullptr;
    }
    const auto &spelling = static_cast<const literal &>(*step.subscript).spelling;
    for (std::size_t k = 0; k < test->parts.size(); ++k) {
      if (std::to_string(k) == spelling) {
        return &test->parts[k];
      }
    }
    return nullptr;
  }

  [[nodiscard]] static auto is_literal_index(const projection &step) -> bool {
    return step.subscript != nullptr && step.subscript->kind == node_kind::literal;
  }

  auto payload_target(const projection &step, source_span span, type_id base,
                      const pattern_test *&test, bool in_binding) -> std::optional<type_id> {
    if (!in_binding) {
      report("P3", span, "a variant_payload step appears outside a pattern binding's path");
    }
    const auto variants = variants_of(base);
    if (!variants) {
      report("P2", span,
             std::format("a variant payload step on `{}`, which is not a sum with a known shape",
                         show(base)));
      return std::nullopt;
    }
    auto variant = variants->size();
    for (std::size_t k = 0; k < variants->size(); ++k) {
      if ((*variants)[k].name == step.name) {
        variant = k;
      }
    }
    if (variant == variants->size()) {
      report("P2", span, std::format("`{}` has no variant `{}`", show(base), step.name));
      return std::nullopt;
    }
    const auto &payload = (*variants)[variant].payload;
    if (step.index >= payload.size()) {
      report("P2", span,
             std::format("payload index {} is out of range for variant `{}` of `{}`", step.index,
                         step.name, show(base)));
      return std::nullopt;
    }
    if (in_binding) {
      const bool tested = test != nullptr && test->kind == pattern_test::form::variant &&
                          test->variant_index == variant;
      if (!tested) {
        report("P3", span,
               std::format("a payload of variant `{}` is bound without a `variant` test of `{}` "
                           "at that position",
                           step.name, step.name));
      }
      test = tested && step.index < test->parts.size() ? &test->parts[step.index] : nullptr;
    }
    return payload[step.index];
  }

  auto element_target(place_facts &facts, const projection &step, source_span span,
                      type_id base, bool in_binding) -> std::optional<type_id> {
    if (step.subscript == nullptr) {
      report("P2", span, "an element step has no subscript");
    } else {
      check_expr(*step.subscript);
      if (!is_integer(step.subscript->type) && !diverges(types_, step.subscript.get())) {
        report("P2", span,
               std::format("an element subscript has type `{}`, which is not an integer",
                           show(step.subscript->type)));
      }
    }
    // A2: an element of an array, a slice or `str` cannot be moved; an element
    // of a raw pointer or an `uninit` buffer can (the machine layer's read).
    // A pattern names an array's elements one by one, as it does a tuple's, so
    // a binding may move one.
    const auto block_move = [&] {
      if (facts.move_block.empty()) {
        facts.move_block = "an element";
      }
    };
    const auto &e = entry(base);
    if (e.kind == type_kind::array_kind) {
      if (!in_binding || !is_literal_index(step)) {
        block_move();
      }
      return e.result;
    }
    if (in_binding && !types_.is_view(base) && types_.sequence_element(base)) {
      // A list still holds the elements a pattern names.
      block_move();
      return e.args[0];
    }
    if ((is_generic(base, "slice") || is_generic(base, "slice_mut")) && e.args.size() == 1) {
      block_move();
      facts.access =
          is_generic(base, "slice_mut") ? writability::writable : writability::behind_shared_ref;
      return e.args[0];
    }
    if (is_raw_pointer(base)) {
      facts.access = e.is_mut ? writability::writable : writability::behind_shared_ref;
      facts.move_block = {};
      return e.result;
    }
    if (is_generic(base, "uninit") && !e.args.empty()) {
      facts.access = writability::writable;
      return e.args[0];
    }
    if (is_builtin(base, "str")) {
      block_move();
      facts.access = writability::behind_shared_ref;
      if (!is_builtin(step.type, "byte")) {
        report("P2", span,
               std::format("an element of `str` is `byte`, but the step says `{}`",
                           show(step.type)));
        return std::nullopt;
      }
      return step.type;
    }
    report("P2", span,
           std::format("an element step on `{}`, which is not an array, slice, `str`, raw pointer or "
                       "`uninit` buffer",
                       show(base)));
    return std::nullopt;
  }

  auto check_place(const place &p, source_span span) -> place_facts {
    auto facts = check_root(p.root, span);
    walk_steps(facts, p.path, span, nullptr, false);
    return facts;
  }

  // ------------------------------------------------------------------------
  //  Access: A1–A5
  // ------------------------------------------------------------------------

  /// A2 for a place that is moved out of.
  auto check_move(const place_facts &facts, source_span span, std::string_view what) -> void {
    if (facts.valid && !facts.move_block.empty()) {
      report("A2", span, std::format("{} moves out of a place {}", what, facts.move_block));
    }
  }

  auto check_use(const use &u) -> void {
    const auto facts = check_place(u.from, u.span);
    expect_type("A1", u.span, u.type, u.from.type(), "a `use`");
    const bool copy = is_copy(u.from.type());
    if ((u.how == use::mode::copy) != copy) {
      report("A1", u.span,
             std::format("a `use` of `{}` is a {}, but the type is {}", show(u.from.type()),
                         u.how == use::mode::copy ? "copy" : "move",
                         copy ? "`copy`" : "not `copy`"));
    }
    if (u.how == use::mode::move) {
      check_move(facts, u.span, "a `use`");
    }
  }

  auto check_borrow(const borrow &b, bool call_argument) -> void {
    const auto facts = check_place(b.of, b.span);
    const auto &t = entry(b.type);
    if (t.kind != type_kind::ref_kind || !same_here(t.result, b.of.type()) || t.is_mut != b.is_mut) {
      report("A3", b.span,
             std::format("a {} of a place of type `{}` has type `{}`",
                         b.is_mut ? "`&mut` borrow" : "`&` borrow", show(b.of.type()),
                         show(b.type)));
    }
    if (b.is_mut && facts.valid && facts.access != writability::writable) {
      report("A4", b.span,
             std::format("a mutable borrow of a place that is {}", describe(facts.access)));
    }
    if (b.two_phase && !(call_argument && b.inserted && b.is_mut)) {
      report("A5", b.span,
             "`two_phase` is set on a borrow that is not an inserted mutable call argument");
    }
  }

  // ------------------------------------------------------------------------
  //  Calls: C1–C7
  // ------------------------------------------------------------------------

  /// C3 and F3: why `mode` does not fit a first parameter in `params`. `self`
  /// is the type a trait method is called on, when it is a reference: taking it
  /// by value takes the reference.
  [[nodiscard]] auto receiver_problem(receiver_mode mode, const std::vector<type_id> &params,
                                      type_id self = k_unknown_type) const
      -> std::optional<std::string> {
    if (mode == receiver_mode::none) {
      return std::nullopt;
    }
    if (params.empty()) {
      return std::format("receiver mode `{}` needs a first parameter, and there is none",
                         describe(mode));
    }
    const auto first = params.front();
    const auto &e = entry(first);
    const bool is_ref = e.kind == type_kind::ref_kind;
    const bool fits = mode == receiver_mode::shared      ? is_ref && !e.is_mut
                      : mode == receiver_mode::exclusive ? is_ref && e.is_mut
                      : mode == receiver_mode::by_value  ? !is_ref && is_copy(first)
                                                         : !is_ref || first == self;
    if (fits) {
      return std::nullopt;
    }
    return std::format("receiver mode `{}` does not fit a first parameter of type `{}`",
                       describe(mode), show(first));
  }

  /// The images of a callee's parameters: a template's `generic_params`, or
  /// a trait method's `Self`, trait parameters and own parameters.
  using param_map = std::unordered_map<type_id, type_id>;

  /// Whether `actual` is `pattern` with each parameter in `map` replaced by
  /// its image. A read-only structural match: it interns nothing, so it
  /// shares no code with the substitution that built `actual`. A parameter
  /// outside `map` stands for itself. Anything it cannot compare is a
  /// mismatch.
  [[nodiscard]] auto same_under(type_id pattern, type_id actual, const param_map &map,
                                int depth = 0) const -> bool {
    if (depth > k_max_type_depth) {
      return false;
    }
    const auto &p = entry(pattern);
    const auto &a = entry(actual);
    const auto args_under = [&](const std::vector<type_id> &ps, const std::vector<type_id> &as) {
      if (ps.size() != as.size()) {
        return false;
      }
      for (std::size_t k = 0; k < ps.size(); ++k) {
        if (!same_under(ps[k], as[k], map, depth + 1)) {
          return false;
        }
      }
      return true;
    };
    switch (p.kind) {
    case type_kind::unknown_kind:
    case type_kind::error_kind:
    case type_kind::type_var_kind:
    case type_kind::refinement_kind:
    case type_kind::existential_kind:
      return false;
    case type_kind::type_param_kind: {
      if (const auto image = map.find(pattern); image != map.end()) {
        return image->second == actual;
      }
      if (p.trait == nullptr || pattern == actual) {
        return pattern == actual;
      }
      auto &env = projection_envs_.emplace_back();
      for (const auto &[param, answer] : map) {
        env.images.emplace(param, view{answer, nullptr});
      }
      return same_view({pattern, &env}, {actual, nullptr});
    }
    case type_kind::symbolic_value_kind: {
      const auto value = substituted_value(p.value, map);
      return value.has_value() &&
             (a.kind == type_kind::const_value_kind || a.kind == type_kind::symbolic_value_kind) &&
             a.result == p.result && a.value == *value;
    }
    case type_kind::param_app_kind: {
      const auto head = map.find(p.result);
      if (head == map.end()) {
        return a.kind == type_kind::param_app_kind && a.result == p.result &&
               args_under(p.args, a.args);
      }
      const auto &image = entry(head->second);
      if (image.kind == type_kind::type_param_kind) {
        return a.kind == type_kind::param_app_kind && a.result == head->second &&
               args_under(p.args, a.args);
      }
      if (image.kind != type_kind::ctor_ref_kind) {
        return false;
      }
      const bool same_constructor =
          image.decl != nullptr
              ? a.decl == image.decl && (a.kind == type_kind::struct_kind ||
                                         a.kind == type_kind::sum_kind ||
                                         a.kind == type_kind::opaque_kind)
              : a.kind == type_kind::builtin_generic_kind && a.name == image.name;
      return same_constructor && args_under(p.args, a.args);
    }
    default:
      break;
    }
    if (a.kind != p.kind || a.name != p.name || a.module_name != p.module_name ||
        a.decl != p.decl || a.is_mut != p.is_mut || a.ctor_arity != p.ctor_arity ||
        a.value != p.value) {
      return false;
    }
    if ((p.result == k_unknown_type) != (a.result == k_unknown_type)) {
      return false;
    }
    if (p.result != k_unknown_type && !same_under(p.result, a.result, map, depth + 1)) {
      return false;
    }
    // An array's length is its argument; `array_size` only mirrors a closed
    // one, so it is compared when the length itself is not written.
    if (p.kind == type_kind::array_kind && !p.args.empty() && p.args.front() == k_unknown_type &&
        p.array_size != a.array_size) {
      return false;
    }
    return args_under(p.args, a.args);
  }

  /// `value` with each value parameter in `map` replaced by its image's
  /// value. Null when an image is not a value.
  [[nodiscard]] auto substituted_value(const semantic::linear_poly &value,
                                       const param_map &map) const
      -> std::optional<semantic::linear_poly> {
    auto bindings = std::unordered_map<std::string, semantic::linear_poly>{};
    for (const auto &term : value.terms) {
      const auto identity = semantic::poly_var_identity(term.var);
      if (!identity) {
        continue;
      }
      const auto image = map.find(*identity);
      if (image == map.end()) {
        continue;
      }
      const auto &e = entry(image->second);
      if (e.kind == type_kind::const_value_kind || e.kind == type_kind::symbolic_value_kind) {
        bindings.emplace(term.var, e.value);
      } else if (e.kind == type_kind::type_param_kind) {
        bindings.emplace(term.var, semantic::poly_variable(
                                       semantic::poly_param_var(e.name, image->second)));
      } else {
        return std::nullopt;
      }
    }
    return semantic::poly_substitute(value, bindings);
  }

  /// Whether `signature` is `f`'s parameters and result under `map`.
  [[nodiscard]] auto signature_of(const function &f, type_id signature,
                                  const param_map &map) const -> bool {
    const auto &e = entry(signature);
    if (e.kind != type_kind::fn_kind || e.args.size() != f.params.size() ||
        !same_under(f.return_type, e.result, map)) {
      return false;
    }
    for (std::size_t k = 0; k < e.args.size(); ++k) {
      if (!same_under(f.params[k].type, e.args[k], map)) {
        return false;
      }
    }
    return true;
  }

  // ------------------------------------------------------------------------
  //  Bounds: B1, B2, B3
  //
  //  The verifier's own satisfaction check, over `program_facts::bounds()`:
  //  a type meets a trait through an impl entry whose target it matches and
  //  whose own bounds hold, a generic parameter through the bounds of the
  //  function being checked (`bound_facts_`), and `send` and `share` through
  //  its parts. Types under a substitution are read as `view`s.
  // ------------------------------------------------------------------------

  /// Whether `id` is a generic parameter of the function being checked, or
  /// an associated type of one, or of a type written in them that a bound is
  /// on (`list[T].iter`).
  [[nodiscard]] auto is_own_param(type_id id) const -> bool {
    const auto projected = entry(id).trait != nullptr;
    for (int depth = 0; entry(id).trait != nullptr && depth < k_max_type_depth;
         ++depth) {
      id = entry(id).result;
    }
    if (projected && entry(id).kind != type_kind::type_param_kind) {
      return !problems_of(id).at(2);
    }
    return generic_params_.contains(id);
  }

  /// `v` with every mapped parameter at its head replaced by its image, and
  /// an associated type of a parameter the substitution answers by what the
  /// answer's impl sets.
  [[nodiscard]] auto resolve(view v) const -> view {
    for (int depth = 0; v.env != nullptr && depth < k_max_type_depth; ++depth) {
      if (const auto found = v.env->images.find(v.type);
          found != v.env->images.end()) {
        v = found->second;
        continue;
      }
      const auto set =
          entry(v.type).trait != nullptr ? projected(v) : std::nullopt;
      if (!set) {
        break;
      }
      v = *set;
    }
    return v;
  }

  /// What the associated type `v` is when its subject is not a parameter;
  /// none when it still is one, or no impl answers.
  [[nodiscard]] auto projected(view v) const -> std::optional<view> {
    const auto &e = entry(v.type);
    const auto subject = resolve({e.result, v.env});
    auto referent = subject.type;
    while (entry(referent).kind == type_kind::ref_kind) {
      referent = entry(referent).result;
    }
    if (is_own_param(referent) ||
        entry(subject.type).kind == type_kind::type_param_kind) {
      return std::nullopt;
    }
    const auto args = views_of(e.args, v.env);
    if (const auto impls = facts_.bounds().impls.find(e.trait);
        impls != facts_.bounds().impls.end()) {
      for (const auto &impl : impls->second) {
        auto env = view_env{};
        if (impl.any_instance_of != nullptr ||
            !bind(impl.target, subject, impl.params, env)) {
          continue;
        }
        // A parameter only the trait names is answered by the arguments.
        if (!impl.trait_args.empty()) {
          bool fits = impl.trait_args.size() == args.size();
          for (std::size_t k = 0; fits && k < args.size(); ++k) {
            fits = bind(impl.trait_args[k], args[k], impl.params, env);
          }
          if (!fits) {
            continue;
          }
        }
        if (const auto set = impl.assoc.find(e.assoc);
            set != impl.assoc.end()) {
          return view{set->second,
                      &projection_envs_.emplace_back(std::move(env))};
        }
        break;
      }
    }
    const auto trait = facts_.bounds().traits.find(e.trait);
    if (trait == facts_.bounds().traits.end()) {
      return std::nullopt;
    }
    const auto by_default = trait->second.assoc_defaults.find(e.assoc);
    if (by_default == trait->second.assoc_defaults.end()) {
      return std::nullopt;
    }
    auto &env = projection_envs_.emplace_back();
    env.images.emplace(trait->second.self, subject);
    for (std::size_t k = 0; k < trait->second.params.size() && k < args.size();
         ++k) {
      env.images.emplace(trait->second.params[k], args[k]);
    }
    return view{by_default->second, &env};
  }

  /// Whether `id` mentions a parameter `env` maps.
  [[nodiscard]] auto mentions(type_id id, const view_env &env, int depth = 0) const -> bool {
    if (depth > k_max_type_depth || id == k_unknown_type) {
      return false;
    }
    if (env.images.contains(id)) {
      return true;
    }
    const auto &e = entry(id);
    if (e.kind == type_kind::symbolic_value_kind) {
      return std::ranges::any_of(e.value.terms, [&](const auto &term) {
        const auto identity = semantic::poly_var_identity(term.var);
        return identity && env.images.contains(*identity);
      });
    }
    if (e.kind == type_kind::param_app_kind && env.images.contains(e.result)) {
      return true;
    }
    if (e.result != k_unknown_type && mentions(e.result, env, depth + 1)) {
      return true;
    }
    return std::ranges::any_of(e.args, [&](type_id arg) { return mentions(arg, env, depth + 1); });
  }

  /// The type `v` stands for when the substitution leaves nothing to
  /// replace; none when it would have to intern a new type.
  [[nodiscard]] auto closed(view v) const -> std::optional<type_id> {
    v = resolve(v);
    if (v.env == nullptr || !mentions(v.type, *v.env)) {
      return v.type;
    }
    const auto &e = entry(v.type);
    if (e.kind == type_kind::ref_kind) {
      const auto referent = closed({e.result, v.env});
      return referent ? types_.find_ref(*referent, e.is_mut) : std::nullopt;
    }
    if (e.trait == nullptr) {
      return std::nullopt;
    }
    // `U.item` in a callee's terms is `T.item` in the caller's.
    const auto subject = closed({e.result, v.env});
    auto args = std::vector<type_id>{};
    for (const auto arg : e.args) {
      const auto id = closed({arg, v.env});
      if (!id) {
        return std::nullopt;
      }
      args.push_back(*id);
    }
    return subject ? types_.find_projection(*subject, *e.trait, args, e.assoc)
                   : std::nullopt;
  }

  /// `v` spelled for a message.
  [[nodiscard]] auto show_view(view v) const -> std::string {
    const auto id = closed(v);
    return id ? show(*id) : show(resolve(v).type);
  }

  /// Whether two views are the same type. An unwritten argument
  /// (`k_unknown_type`) matches anything.
  [[nodiscard]] auto same_view(view a, view b, int depth = 0) const -> bool {
    if (depth > k_max_type_depth) {
      return false;
    }
    a = resolve(a);
    b = resolve(b);
    if (a.type == k_unknown_type || b.type == k_unknown_type) {
      return true;
    }
    const auto ca = closed(a);
    const auto cb = closed(b);
    if (ca && cb) {
      return *ca == *cb;
    }
    const auto &ea = entry(a.type);
    const auto &eb = entry(b.type);
    if (ea.kind == type_kind::symbolic_value_kind || eb.kind == type_kind::symbolic_value_kind ||
        ea.kind == type_kind::param_app_kind || eb.kind == type_kind::param_app_kind) {
      return false; // a value or an application under a substitution: not compared
    }
    // `T.item` and `U.item` are spelled apart and can be one type.
    const bool projections =
        ea.trait != nullptr && ea.trait == eb.trait && ea.assoc == eb.assoc;
    if (ea.kind != eb.kind || (ea.name != eb.name && !projections) ||
        ea.trait != eb.trait || ea.module_name != eb.module_name ||
        ea.decl != eb.decl || ea.is_mut != eb.is_mut ||
        ea.ctor_arity != eb.ctor_arity || ea.args.size() != eb.args.size() ||
        (ea.result == k_unknown_type) != (eb.result == k_unknown_type)) {
      return false;
    }
    if (ea.result != k_unknown_type &&
        !same_view({ea.result, a.env}, {eb.result, b.env}, depth + 1)) {
      return false;
    }
    for (std::size_t k = 0; k < ea.args.size(); ++k) {
      if (!same_view({ea.args[k], a.env}, {eb.args[k], b.env}, depth + 1)) {
        return false;
      }
    }
    return true;
  }

  /// Matches the pattern `pattern` over the parameters `params` against
  /// `actual`, binding each parameter it meets in `out`. Read-only, like
  /// `same_under`; a pattern it cannot read is no match.
  [[nodiscard]] auto bind(type_id pattern, view actual, const std::vector<type_id> &params,
                          view_env &out, int depth = 0) const -> bool {
    if (depth > k_max_type_depth) {
      return false;
    }
    const auto bind_param = [&](type_id param) {
      if (const auto found = out.images.find(param); found != out.images.end()) {
        return same_view(found->second, actual);
      }
      out.images.emplace(param, actual);
      return true;
    };
    if (std::ranges::contains(params, pattern)) {
      return bind_param(pattern);
    }
    const auto &p = entry(pattern);
    if (p.kind == type_kind::symbolic_value_kind) {
      // A value parameter (`n` in `array[T, n]`) is a one-term polynomial.
      if (p.value.constant == 0 && p.value.terms.size() == 1 && p.value.terms.front().coeff == 1) {
        if (const auto identity = semantic::poly_var_identity(p.value.terms.front().var);
            identity && std::ranges::contains(params, *identity)) {
          return bind_param(*identity);
        }
      }
      return false;
    }
    auto scope = view_env{};
    for (const auto param : params) {
      scope.images.emplace(param, view{});
    }
    if (!mentions(pattern, scope)) {
      return same_view({pattern, nullptr}, actual);
    }
    actual = resolve(actual);
    const auto &a = entry(actual.type);
    if (p.kind == type_kind::param_app_kind || a.kind != p.kind || a.name != p.name ||
        a.module_name != p.module_name || a.decl != p.decl || a.is_mut != p.is_mut ||
        a.ctor_arity != p.ctor_arity || a.args.size() != p.args.size() ||
        (p.result == k_unknown_type) != (a.result == k_unknown_type)) {
      return false;
    }
    if (p.result != k_unknown_type &&
        !bind(p.result, {a.result, actual.env}, params, out, depth + 1)) {
      return false;
    }
    for (std::size_t k = 0; k < p.args.size(); ++k) {
      if (!bind(p.args[k], {a.args[k], actual.env}, params, out, depth + 1)) {
        return false;
      }
    }
    return true;
  }

  /// The trait arguments `need` asks for are those `have` gives. An
  /// unwritten list asks for nothing.
  [[nodiscard]] auto args_agree(const std::vector<view> &need, const std::vector<view> &have) const
      -> bool {
    if (need.empty()) {
      return true;
    }
    if (need.size() != have.size()) {
      return false;
    }
    for (std::size_t k = 0; k < need.size(); ++k) {
      if (!same_view(need[k], have[k])) {
        return false;
      }
    }
    return true;
  }

  [[nodiscard]] static auto views_of(const std::vector<type_id> &ids, const view_env *env)
      -> std::vector<view> {
    auto out = std::vector<view>{};
    out.reserve(ids.size());
    for (const auto id : ids) {
      out.push_back(view{id, env});
    }
    return out;
  }

  /// A concept's parameters bound to its subject and arguments.
  [[nodiscard]] auto concept_env(const concept_entry &c, view subject,
                                 const std::vector<view> &args) -> const view_env * {
    auto &env = bound_envs_.emplace_back();
    for (std::size_t k = 0; k < c.params.size(); ++k) {
      env.images.emplace(c.params[k], k == 0 ? subject
                                       : k - 1 < args.size() ? args[k - 1]
                                                             : view{});
    }
    return &env;
  }

  /// Adds what `b`, written under `env`, lets the function being checked
  /// assume: a trait fact (with what the trait `requires`), a `copy`
  /// parameter, or a concept's constraints. `copy` and a category say
  /// something about a parameter alone.
  auto assume(const bound &b, const view_env *env, int depth = 0) -> void {
    if (depth > k_max_bound_depth) {
      return;
    }
    const auto subject = closed({b.subject, env});
    if (!subject) {
      return;
    }
    switch (b.kind) {
    case bound::form::copy:
    case bound::form::category:
      // `function::copy_params`, `function::domains` and
      // `type_classes::copy_type_params` carry them.
      return;
    case bound::form::concept_: {
      const auto found = facts_.bounds().concepts.find(b.concept_decl);
      if (found == facts_.bounds().concepts.end()) {
        return;
      }
      const auto *inner = concept_env(found->second, {*subject, nullptr}, views_of(b.args, env));
      for (const auto &constraint : found->second.constraints) {
        assume(constraint, inner, depth + 1);
      }
      return;
    }
    case bound::form::trait:
      assume_trait(*subject, b.trait, views_of(b.args, env), depth);
      return;
    }
  }

  auto assume_trait(type_id subject, const ast::trait_decl *trait, std::vector<view> args,
                    int depth) -> void {
    if (trait == nullptr || depth > k_max_bound_depth) {
      return;
    }
    const auto known = std::ranges::any_of(bound_facts_, [&](const bound_fact &f) {
      return f.subject == subject && f.trait == trait && f.args.size() == args.size() &&
             args_agree(f.args, args);
    });
    if (known) {
      return;
    }
    bound_facts_.push_back(bound_fact{.subject = subject, .trait = trait, .args = args});
    const auto found = facts_.bounds().traits.find(trait);
    if (found == facts_.bounds().traits.end()) {
      return;
    }
    auto &env = bound_envs_.emplace_back();
    for (std::size_t k = 0; k < found->second.params.size(); ++k) {
      env.images.emplace(found->second.params[k], k < args.size() ? args[k] : view{});
    }
    for (const auto &required : found->second.required) {
      if (required.kind == bound::form::trait) {
        assume_trait(subject, required.trait, views_of(required.args, &env), depth + 1);
      }
    }
    // What the trait says of its associated types. A projection the function
    // never names is not interned, and `assume` passes over it.
    env.images.emplace(found->second.self, view{subject, nullptr});
    for (const auto &term : found->second.assoc_bounds) {
      assume(term, &env, depth + 1);
    }
  }

  /// Whether a reference to `referent` reads as its referent where a bound
  /// is asked of it: a reference to a builtin scalar is an address, and has
  /// none of the scalar's traits.
  [[nodiscard]] auto transparent(view referent) const -> bool {
    if (const auto id = closed(referent)) {
      return types_.reference_is_transparent(*id);
    }
    const auto kind = entry(resolve(referent).type).kind;
    return kind != type_kind::builtin_kind;
  }

  /// Whether `subject` has an impl entry of `trait` whose trait arguments
  /// are `args` and whose own bounds hold.
  [[nodiscard]] auto has_impl(view subject, const ast::trait_decl *trait,
                              const std::vector<view> &args, int depth) -> bool {
    const auto found = facts_.bounds().impls.find(trait);
    if (found == facts_.bounds().impls.end()) {
      return false;
    }
    for (const auto &impl : found->second) {
      auto env = view_env{};
      if (impl.any_instance_of != nullptr) {
        if (entry(resolve(subject).type).decl != impl.any_instance_of) {
          continue;
        }
      } else if (!bind(impl.target, subject, impl.params, env)) {
        continue;
      }
      if (!args.empty() && !impl.trait_args.empty() &&
          !args_agree(args, views_of(impl.trait_args, &env))) {
        continue;
      }
      const auto holds = std::ranges::all_of(impl.bounds, [&](const bound &b) {
        return !unmet(b, &env, depth + 1).has_value();
      });
      if (holds) {
        return true;
      }
    }
    return false;
  }

  /// Whether `subject` meets `trait[args]` (B1, B2), or `send`/`share` (B3).
  [[nodiscard]] auto meets_trait(view subject, const ast::trait_decl *trait,
                                 const std::vector<view> &args, int depth) -> bool {
    if (depth > k_max_bound_depth) {
      return true; // only a cycle of impls reaches this deep
    }
    if (trait != nullptr && (trait == facts_.bounds().send || trait == facts_.bounds().share)) {
      auto visiting = std::unordered_set<type_id>{};
      return !carrier_offender(subject, trait == facts_.bounds().share, visiting, depth);
    }
    subject = resolve(subject);
    const auto has_fact = [&](view at) -> bool {
      const auto id = closed(at);
      return std::ranges::any_of(bound_facts_, [&](const bound_fact &f) {
        // A callee's `&list[T]` under this call's `T` need not be interned.
        return f.trait == trait &&
               (id ? f.subject == *id : same_view(at, view{f.subject, nullptr})) &&
               args_agree(args, f.args);
      });
    };
    // `where &C: into_iterator[E]` is about the reference itself.
    if (has_fact(subject)) {
      return true;
    }
    while (entry(subject.type).kind == type_kind::ref_kind) {
      const auto referent = view{entry(subject.type).result, subject.env};
      if (!transparent(referent)) {
        return false;
      }
      subject = resolve(referent);
    }
    const auto id = closed(subject);
    if (has_fact(subject)) {
      return true;
    }
    if (id && is_own_param(*id)) {
      // A parameter limited to builtin types has what every one of them has.
      if (const auto domain = domains_.find(*id); domain != domains_.end()) {
        return std::ranges::all_of(domain->second, [&](type_id member) {
          return has_impl({member, nullptr}, trait, args, depth);
        });
      }
      return false;
    }
    return has_impl(subject, trait, args, depth);
  }

  /// The part of `subject` that keeps it from crossing between tasks (B3):
  /// moving it needs every part `send`, and sharing it (`need_share`, or
  /// reading it through `&`) every part `share`. A parameter crosses by its
  /// bounds; a pointer, a function value or a task never does; a standard
  /// library type or one with an impl of the trait does, once its type
  /// arguments do.
  [[nodiscard]] auto carrier_offender(view subject, bool need_share,
                                      std::unordered_set<type_id> &visiting, int depth)
      -> std::optional<type_id> {
    if (depth > k_max_bound_depth) {
      return std::nullopt;
    }
    const auto id = closed(subject);
    if (!id) {
      return std::nullopt; // a part under a substitution: its own check covers it
    }
    const auto stripped = types_.strip_refinement(*id);
    const auto &e = entry(stripped);
    const auto any_part = [&](const std::vector<type_id> &parts, bool share) {
      for (const auto part : parts) {
        if (auto found = carrier_offender({part, nullptr}, share, visiting, depth + 1)) {
          return found;
        }
      }
      return std::optional<type_id>{};
    };
    switch (e.kind) {
    case type_kind::ptr_kind:
    case type_kind::fn_kind:
      return stripped;
    case type_kind::type_param_kind: {
      const auto crosses = std::ranges::any_of(bound_facts_, [&](const bound_fact &f) {
        return f.subject == stripped &&
               (f.trait == facts_.bounds().share ||
                (!need_share && f.trait == facts_.bounds().send && f.trait != nullptr));
      });
      return crosses ? std::nullopt : std::optional(stripped);
    }
    case type_kind::ref_kind:
      return carrier_offender({e.result, nullptr}, need_share || !e.is_mut, visiting, depth + 1);
    case type_kind::array_kind:
      return carrier_offender({e.result, nullptr}, need_share, visiting, depth + 1);
    case type_kind::tuple_kind:
      return any_part(e.args, need_share);
    case type_kind::builtin_generic_kind:
      if (e.name == "task") {
        return stripped;
      }
      return any_part(e.args, need_share);
    case type_kind::struct_kind:
    case type_kind::sum_kind:
      break;
    default:
      return std::nullopt;
    }
    if (!visiting.insert(stripped).second) {
      return std::nullopt;
    }
    // Every handle to a `shared[T]` reads the same `T`; the std.sync types
    // that hand their `T` to one task at a time need only that it moves.
    auto args_share = need_share || e.name == "shared";
    if (e.module_name == "std.sync" &&
        (e.name == "mutex" || e.name == "sender" || e.name == "receiver" ||
         e.name == "watch_writer" || e.name == "watch_reader" || e.name == "atomic")) {
      args_share = false;
    }
    if (auto found = any_part(e.args, args_share)) {
      return found;
    }
    const auto *trait = need_share ? facts_.bounds().share : facts_.bounds().send;
    if (e.module_name.starts_with("std") ||
        (trait != nullptr && has_impl({stripped, nullptr}, trait, {}, depth + 1))) {
      return std::nullopt;
    }
    if (const auto *fields = fields_of(stripped)) {
      for (const auto &field : *fields) {
        if (auto found = any_part({field.type}, need_share)) {
          return found;
        }
      }
    }
    if (const auto variants = variants_of(stripped)) {
      for (const auto &variant : *variants) {
        if (auto found = any_part(variant.payload, need_share)) {
          return found;
        }
      }
    }
    return std::nullopt;
  }

  /// Why `b`, written under `env`, does not hold; none when it does.
  [[nodiscard]] auto unmet(const bound &b, const view_env *env, int depth = 0)
      -> std::optional<std::string> {
    if (depth > k_max_bound_depth) {
      return std::nullopt;
    }
    const auto subject = resolve({b.subject, env});
    const auto spelled = show_view(subject);
    switch (b.kind) {
    case bound::form::copy: {
      const auto id = closed(subject);
      if (!id || is_copy(*id)) {
        return std::nullopt;
      }
      return std::format("`{}` is not `copy`", spelled);
    }
    case bound::form::category: {
      const auto id = closed(subject);
      if (!id) {
        return std::nullopt;
      }
      const auto in_members = [&](type_id member) {
        return std::ranges::contains(b.members, member);
      };
      if (const auto domain = domains_.find(*id); domain != domains_.end()) {
        if (std::ranges::all_of(domain->second, in_members)) {
          return std::nullopt;
        }
      } else if (in_members(*id)) {
        return std::nullopt;
      }
      return std::format("`{}` is not `{}`", spelled, b.spelled);
    }
    case bound::form::concept_: {
      const auto found = facts_.bounds().concepts.find(b.concept_decl);
      if (found == facts_.bounds().concepts.end()) {
        return std::format("concept `{}` has no definition in the bound table", b.spelled);
      }
      const auto *inner = concept_env(found->second, subject, views_of(b.args, env));
      for (const auto &constraint : found->second.constraints) {
        if (auto why = unmet(constraint, inner, depth + 1)) {
          return std::format("`{}` is not `{}`: {}", spelled, b.spelled, *why);
        }
      }
      return std::nullopt;
    }
    case bound::form::trait:
      if (meets_trait(subject, b.trait, views_of(b.args, env), depth)) {
        return std::nullopt;
      }
      return std::format("`{}` does not meet `{}`", spelled, b.spelled);
    }
    return std::nullopt;
  }

  [[nodiscard]] auto is_carrier_bound(const bound &b) const -> bool {
    return b.kind == bound::form::trait && b.trait != nullptr &&
           (b.trait == facts_.bounds().send || b.trait == facts_.bounds().share);
  }

  /// B1 and B3: a call of a template's instance or of the template itself
  /// meets the template's bounds under the call's generic arguments.
  auto check_call_bounds(const callee &t, source_span span) -> void {
    if (!bounds_apply_ || t.generic_args.empty()) {
      return;
    }
    const auto *template_decl = t.instance_of != nullptr ? t.instance_of : t.decl;
    const auto [first, last] = functions_.equal_range(template_decl);
    for (auto it = first; it != last; ++it) {
      const auto &tmpl = *it->second;
      if (tmpl.instance_of != nullptr || tmpl.generic_params.size() != t.generic_args.size()) {
        continue;
      }
      auto env = view_env{};
      for (std::size_t k = 0; k < tmpl.generic_params.size(); ++k) {
        env.images.emplace(tmpl.generic_params[k], view{t.generic_args[k], nullptr});
      }
      for (const auto &b : tmpl.bounds) {
        if (const auto why = unmet(b, &env)) {
          report(is_carrier_bound(b) ? "B3" : "B1", span,
                 std::format("callee `{}` needs `{}: {}`, and {}", t.name, show(b.subject),
                             b.spelled, *why));
        }
      }
      return;
    }
  }

  /// C2: a function callee's declaration and, when the program holds it, its
  /// signature (substituted by `generic_args`) and receiver. C8: the generic
  /// argument count. C10: a template callee only inside a template.
  auto check_function_callee(const callee &t, source_span span) -> void {
    if (t.decl == nullptr) {
      report("C2", span, std::format("function callee `{}` has no declaration", t.name));
      return;
    }
    if (t.value != nullptr) {
      report("C2", span, std::format("function callee `{}` also holds a value", t.name));
    }
    const auto [first, last] = functions_.equal_range(t.decl);
    if (first != last) {
      bool matched = false;
      bool compared = false;
      bool only_templates = true;
      for (auto it = first; it != last; ++it) {
        const auto &f = *it->second;
        only_templates = only_templates && !f.generic_params.empty();
        // A count C8 rejects leaves nothing to substitute with.
        if (f.generic_params.size() != t.generic_args.size() && !f.generic_params.empty()) {
          continue;
        }
        auto map = param_map{};
        for (std::size_t k = 0; k < f.generic_params.size(); ++k) {
          map.emplace(f.generic_params[k], t.generic_args[k]);
        }
        compared = true;
        matched = matched || (signature_of(f, t.signature, map) && f.receiver == t.receiver);
      }
      if (compared && !matched) {
        const auto &f = *first->second;
        report("C2", span,
               std::format("callee `{}` has signature `{}` and receiver `{}`, but no core function "
                           "for its declaration has them under its generic arguments (e.g. `{}` "
                           "has receiver `{}`)",
                           t.name, show(t.signature), describe(t.receiver), f.name,
                           describe(f.receiver)));
      }
      if (only_templates && generic_params_.empty()) {
        report("C10", span,
               std::format("callee `{}` is a template, called from a function with no generic "
                           "parameters",
                           t.name));
      }
    }
    check_call_bounds(t, span);
    const auto *template_decl = t.instance_of != nullptr ? t.instance_of : t.decl;
    const auto [tfirst, tlast] = functions_.equal_range(template_decl);
    for (auto it = tfirst; it != tlast; ++it) {
      const auto &tmpl = *it->second;
      if (tmpl.instance_of == nullptr && tmpl.generic_params.size() != t.generic_args.size()) {
        report("C8", span,
               std::format("callee `{}` has {} generic arguments, but its template `{}` has {} "
                           "parameters",
                           t.name, t.generic_args.size(), tmpl.name, tmpl.generic_params.size()));
        break;
      }
    }
  }

  /// C9: a call through a bound names a trait method of the table, inside a
  /// template, with the trait's signature under `Self`, the trait's
  /// arguments and its own.
  auto check_trait_method_callee(const callee &t, source_span span) -> void {
    const auto found = t.decl == nullptr ? facts_.trait_method_signatures().end()
                                         : facts_.trait_method_signatures().find(t.decl);
    if (found == facts_.trait_method_signatures().end()) {
      report("C9", span,
             std::format("trait method callee `{}` names no declared trait method signature",
                         t.name));
      return;
    }
    const auto &declared = found->second;
    if (declared.trait != t.trait) {
      report("C9", span,
             std::format("trait method callee `{}` says trait `{}`, but its "
                         "method is `{}`'s",
                         t.name, trait_name(t.trait), declared.trait_name));
    }
    if (t.value != nullptr || t.instance_of != nullptr) {
      report("C9", span,
             std::format("trait method callee `{}` has a value or an instance", t.name));
    }
    if (generic_params_.empty()) {
      report("C9", span,
             std::format("trait method callee `{}` in a function with no generic parameters",
                         t.name));
    }
    const auto trait_count = declared.trait == nullptr ? 0 : declared.trait->type_params.size();
    if (declared.trait == nullptr || declared.generic_params.size() < 1 + trait_count) {
      report("C9", span,
             std::format("the signature of trait method `{}` does not list `self` and its "
                         "trait's parameters",
                         t.name));
      return;
    }
    const auto own_count = declared.generic_params.size() - 1 - trait_count;
    if (t.trait_args.size() != trait_count || t.generic_args.size() != own_count) {
      report("C9", span,
             std::format("trait method callee `{}` has {} trait and {} own arguments, but its "
                         "trait has {} parameters and the method {}",
                         t.name, t.trait_args.size(), t.generic_args.size(), trait_count,
                         own_count));
      return;
    }
    auto map = param_map{};
    map.emplace(declared.generic_params.front(), t.self_type);
    for (std::size_t k = 0; k < trait_count; ++k) {
      map.emplace(declared.generic_params[1 + k], t.trait_args[k]);
    }
    for (std::size_t k = 0; k < own_count; ++k) {
      map.emplace(declared.generic_params[1 + trait_count + k], t.generic_args[k]);
    }
    if (!same_under(declared.signature, t.signature, map)) {
      report("C9", span,
             std::format("trait method callee `{}` has signature `{}`, which is not `{}` under "
                         "its arguments",
                         t.name, show(t.signature), show(declared.signature)));
    }
    if (declared.receiver != t.receiver) {
      report("C9", span,
             std::format("trait method callee `{}` has receiver `{}`, but the trait declares `{}`",
                         t.name, describe(t.receiver), describe(declared.receiver)));
    }
    // B2: the call goes through a bound the function has.
    if (bounds_apply_ &&
        !meets_trait({t.self_type, nullptr}, declared.trait, views_of(t.trait_args, nullptr), 0)) {
      report("B2", span,
             std::format("trait method callee `{}` calls through `{}: {}`, "
                         "which this function "
                         "has no bound or impl for",
                         t.name, show(t.self_type), trait_name(t.trait)));
    }
    check_call_bounds(t, span);
  }

  /// C5: a compiler operation has its shape (`intrinsics.h`); any other name
  /// is an `intrinsic def` of the program with the declared signature.
  auto check_intrinsic_callee(const callee &t, const type_entry *sig, source_span span) -> void {
    if (is_compiler_operation(t.name)) {
      if (const auto problem = check_intrinsic(t.name, t.signature, t.generic_args, facts_)) {
        report("C5", span, *problem);
      }
      return;
    }
    const auto [first, last] = declared_intrinsics_.equal_range(t.name);
    if (first == last) {
      report("C5", span,
             std::format("intrinsic `{}` is neither a compiler operation nor declared by an "
                         "`intrinsic def` of the program",
                         t.name));
      return;
    }
    if (sig == nullptr) {
      return; // C1 reports a signature that is not a `fn` type.
    }
    for (auto it = first; it != last; ++it) {
      const auto &d = *it->second;
      if (d.signature == t.signature) {
        return;
      }
      const auto &declared = entry(d.signature);
      if (d.generic && declared.kind == type_kind::fn_kind &&
          declared.args.size() == sig->args.size()) {
        return;
      }
    }
    report("C5", span,
           std::format("intrinsic `{}` has signature `{}`, which matches no declaration of it "
                       "(e.g. `{}`)",
                       t.name, show(t.signature), show(first->second->signature)));
  }

  /// The parameters `generic_args` answers: the callee's template's, or a
  /// trait method's own. Empty when the program does not hold them, or holds
  /// another number of them (C8 and C9 report that).
  [[nodiscard]] auto params_answered_by(const callee &t) const -> std::vector<type_id> {
    auto params = std::vector<type_id>{};
    if (t.kind == callee::form::trait_method) {
      const auto found = facts_.trait_method_signatures().find(t.decl);
      if (found != facts_.trait_method_signatures().end()) {
        const auto &all = found->second.generic_params;
        const auto before = 1 + t.trait_args.size();
        if (all.size() > before) {
          params.assign(all.begin() + static_cast<std::ptrdiff_t>(before), all.end());
        }
      }
    } else {
      const auto *template_decl = t.instance_of != nullptr ? t.instance_of : t.decl;
      const auto [first, last] = functions_.equal_range(template_decl);
      for (auto it = first; it != last; ++it) {
        if (it->second->instance_of == nullptr) {
          params = it->second->generic_params;
          break;
        }
      }
    }
    if (params.size() != t.generic_args.size()) {
      params.clear();
    }
    return params;
  }

  /// C6 for the argument of one parameter. A constructor (`list`) is what a
  /// higher-kinded parameter (`F[_]`) of its arity stands for, and nothing
  /// else takes one. `param` is empty when the program does not hold it.
  auto check_generic_arg(type_id arg, std::optional<type_id> param, source_span span,
                         std::string_view what) -> void {
    const auto &e = entry(arg);
    if (e.kind != type_kind::ctor_ref_kind) {
      check_type(arg, span, what, "C6");
      return;
    }
    if (param.has_value() && entry(*param).ctor_arity != e.ctor_arity) {
      report("C6", span,
             std::format("{} is the constructor `{}`, but its parameter `{}` does not stand for a "
                         "constructor of {} arguments",
                         what, show(arg), show(*param), e.ctor_arity));
    }
  }

  /// C1 (the signature is a `fn`), C2–C7, C9 and C10 for one callee. Returns the
  /// signature's entry when it is a `fn` type.
  auto check_callee(const callee &t, source_span span, bool function_ref) -> const type_entry * {
    check_type(t.signature, span, "a callee signature");
    const auto params = params_answered_by(t);
    for (std::size_t k = 0; k < t.generic_args.size(); ++k) {
      check_generic_arg(t.generic_args[k],
                        params.empty() ? std::nullopt : std::optional(params[k]), span,
                        "a generic argument");
    }
    if (t.kind == callee::form::trait_method) {
      check_type(t.self_type, span, "a trait method's `Self`", "C6");
      const auto declared = facts_.trait_method_signatures().find(t.decl);
      const auto known = declared != facts_.trait_method_signatures().end() &&
                         declared->second.generic_params.size() > t.trait_args.size();
      for (std::size_t k = 0; k < t.trait_args.size(); ++k) {
        check_generic_arg(t.trait_args[k],
                          known ? std::optional(declared->second.generic_params[1 + k])
                                : std::nullopt,
                          span, "a trait argument");
      }
    }
    const type_entry *sig = &entry(t.signature);
    if (sig->kind != type_kind::fn_kind) {
      report(function_ref ? "C7" : "C1", span,
             std::format("callee `{}` has signature `{}`, which is not a fn type", t.name,
                         show(t.signature)));
      sig = nullptr;
    }
    switch (t.kind) {
    case callee::form::function:
      check_function_callee(t, span);
      break;
    case callee::form::value:
      if (function_ref) {
        break;
      }
      if (t.decl != nullptr || t.instance_of != nullptr) {
        report("C4", span, "a value callee has a declaration");
      }
      if (t.value == nullptr) {
        report("C4", span, "a value callee has no value");
      } else {
        check_expr(*t.value);
        const auto &held = entry(t.value->type);
        const bool through_shared_ref = held.kind == type_kind::ref_kind && !held.is_mut &&
                                        same_here(held.result, t.signature);
        if (!same_here(t.value->type, t.signature) && !through_shared_ref) {
          report("C4", span,
                 std::format("a value callee's value has type `{}`, expected `{}` or a `&` of it",
                             show(t.value->type), show(t.signature)));
        }
      }
      break;
    case callee::form::trait_method:
      if (!function_ref) {
        check_trait_method_callee(t, span);
      }
      break;
    case callee::form::intrinsic:
      if (function_ref) {
        break;
      }
      if (t.name.empty()) {
        report("C5", span, "an intrinsic callee has no name");
      }
      if (t.decl != nullptr || t.instance_of != nullptr || t.value != nullptr) {
        report("C5", span,
               std::format("intrinsic callee `{}` has a declaration or a value", t.name));
      }
      if (!t.name.empty()) {
        check_intrinsic_callee(t, sig, span);
      }
      break;
    default:
      report("F0", span, "a callee has an unknown form");
      return nullptr;
    }
    if (function_ref && t.kind != callee::form::function) {
      report("C7", span, "a function_ref's callee is not a `function` callee");
    }
    if (sig != nullptr) {
      if (const auto problem = receiver_problem(
              t.receiver, sig->args,
              t.kind == callee::form::trait_method ? t.self_type : k_unknown_type)) {
        report("C3", span, std::format("callee `{}`: {}", t.name, *problem));
      }
    }
    return sig;
  }

  auto check_call(const call &c) -> void {
    const auto *sig = check_callee(c.target, c.span, false);
    for (const auto &arg : c.args) {
      if (arg == nullptr) {
        report("F0", c.span, "a call has a null argument");
      } else {
        check_expr(*arg, true);
      }
    }
    if (sig == nullptr) {
      return;
    }
    if (sig->args.size() != c.args.size()) {
      report("C1", c.span,
             std::format("a call to `{}` has {} arguments for {} parameters", c.target.name,
                         c.args.size(), sig->args.size()));
    } else {
      for (std::size_t k = 0; k < c.args.size(); ++k) {
        if (c.args[k] != nullptr && !diverges(types_, c.args[k].get())) {
          expect_type("C1", c.args[k]->span, c.args[k]->type, sig->args[k],
                      std::format("argument {} of a call to `{}`", k, c.target.name));
        }
      }
    }
    expect_type("C1", c.span, c.type, sig->result,
                std::format("a call to `{}`", c.target.name));
  }

  auto check_function_ref(const function_ref &f) -> void {
    if (check_callee(f.target, f.span, true) != nullptr) {
      expect_type("C7", f.span, f.type, f.target.signature, "a function_ref");
    }
  }

  // ------------------------------------------------------------------------
  //  Expressions: E1–E12
  // ------------------------------------------------------------------------

  /// Runs `check` on `n` as a `T`; reports F0 when the node's class does
  /// not match its kind.
  template <typename T, typename... Args>
  auto dispatch(const node &n, auto (verifier::*check)(const T &, Args...)->void, Args... args)
      -> void {
    if (const auto *typed = as<T>(n)) {
      (this->*check)(*typed, args...);
    } else {
      report("F0", n.span, "a node's kind does not match its class");
    }
  }

  auto check_expr(const expr &e, bool call_argument = false) -> void {
    check_type(e.type, e.span, "an expression");
    using k = node_kind;
    switch (e.kind) {
    case k::literal: return dispatch(e, &verifier::check_literal);
    case k::use: return dispatch(e, &verifier::check_use);
    case k::borrow: return dispatch(e, &verifier::check_borrow, call_argument);
    case k::call: return dispatch(e, &verifier::check_call);
    case k::function_ref: return dispatch(e, &verifier::check_function_ref);
    case k::primitive: return dispatch(e, &verifier::check_primitive);
    case k::cast: return dispatch(e, &verifier::check_cast);
    case k::tuple_init:
    case k::array_init:
    case k::struct_init: return dispatch(e, &verifier::check_aggregate);
    case k::variant_init: return dispatch(e, &verifier::check_variant_init);
    case k::lambda: return dispatch(e, &verifier::check_lambda);
    case k::block: return dispatch(e, &verifier::check_block);
    case k::if_expr: return dispatch(e, &verifier::check_if);
    case k::match_expr: return dispatch(e, &verifier::check_match);
    case k::await_expr: return dispatch(e, &verifier::check_await);
    case k::host_call: return dispatch(e, &verifier::check_host_call);
    case k::value_param: return dispatch(e, &verifier::check_value_param);
    default: return report("F0", e.span, "an expression node has a statement kind");
    }
  }

  auto check_literal(const literal &l) -> void {
    const auto fits_type = [&](type_id t) -> std::optional<bool> {
      switch (l.token) {
      case token_kind::int_lit:
        return is_integer(t) || (entry(t).kind == type_kind::builtin_kind && types_.is_float(t));
      case token_kind::float_lit:
        return entry(t).kind == type_kind::builtin_kind && types_.is_float(t);
      case token_kind::kw_true:
      case token_kind::kw_false:
        return is_bool(t);
      case token_kind::string_lit:
        return is_builtin(t, "str");
      case token_kind::char_lit:
        return is_builtin(t, "char");
      case token_kind::kw_unit:
        return is_unit(t);
      default:
        return std::nullopt;
      }
    };
    if (!fits_type(l.type).has_value()) {
      report("E1", l.span, std::format("literal `{}` has a token that is not a literal", l.spelling));
      return;
    }
    const auto t = l.type;
    const bool fits = all_members(t, [&](type_id m) { return fits_type(m).value_or(false); });
    if (!fits) {
      report("E1", l.span,
             std::format("literal `{}` has type `{}`, which its token cannot have", l.spelling,
                         show(t)));
    }
  }

  auto check_primitive(const primitive &p) -> void {
    if (p.binary.has_value() == p.unary.has_value()) {
      report("E2", p.span, "a primitive must have exactly one operator");
      return;
    }
    for (const auto &operand : p.operands) {
      if (operand == nullptr) {
        report("F0", p.span, "a primitive has a null operand");
        return;
      }
      check_expr(*operand);
      if (!diverges(types_, operand.get()) &&
          !all_members(operand->type, [&](type_id m) { return is_scalar(m); }) &&
          !is_raw_pointer(operand->type)) {
        report("E2", operand->span,
               std::format("a primitive operand has type `{}`, which is not a builtin scalar or "
                           "raw pointer",
                           show(operand->type)));
      }
    }
    const std::size_t arity = p.binary ? 2 : 1;
    if (p.operands.size() != arity) {
      report("E2", p.span,
             std::format("a primitive has {} operands, expected {}", p.operands.size(), arity));
      return;
    }
    // An operand that diverges fits beside any other, so it is read as having
    // the type of the one beside it.
    const auto beside = [&](std::size_t at) {
      const auto other = arity - 1 - at;
      return p.operands[diverges(types_, p.operands[at].get()) ? other : at]->type;
    };
    const auto a = beside(0);
    const auto b = arity == 2 ? beside(1) : a;
    if (is_raw_pointer(a) && p.binary != ast::binary_op::eq_eq &&
        p.binary != ast::binary_op::bang_eq) {
      report("E2", p.span, "raw pointers have only `==` and `!=`");
    }
    const auto both = [&](type_id t) {
      expect_type("E2", p.span, a, t, "the first operand");
      expect_type("E2", p.span, b, t, "the second operand");
    };
    if (p.unary) {
      switch (*p.unary) {
      case ast::unary_op::neg:
        if (!all_members(a, [&](type_id m) {
              return !is_integer(m) ||
                     semantic::is_signed_integer_name(entry(m).name);
            })) {
          report("E2", p.span, std::format("`-` negates an unsigned `{}`", show(a)));
        }
        expect_type("E2", p.span, a, p.type, "the operand");
        return;
      case ast::unary_op::bit_not:
        expect_type("E2", p.span, a, p.type, "the operand");
        return;
      case ast::unary_op::logical_not:
        both(types_.bool_type());
        expect_type("E2", p.span, p.type, types_.bool_type(), "`not`");
        return;
      default:
        report("E2", p.span,
               std::format("`{}` is not a primitive operator", ast::unary_op_name(*p.unary)));
        return;
      }
    }
    switch (*p.binary) {
    case ast::binary_op::add:
    case ast::binary_op::sub:
    case ast::binary_op::mul:
    case ast::binary_op::div:
    case ast::binary_op::mod:
    case ast::binary_op::add_wrap:
    case ast::binary_op::sub_wrap:
    case ast::binary_op::mul_wrap:
    case ast::binary_op::add_sat:
    case ast::binary_op::sub_sat:
    case ast::binary_op::mul_sat:
    case ast::binary_op::bit_and:
    case ast::binary_op::bit_or:
    case ast::binary_op::bit_xor:
      both(p.type);
      return;
    case ast::binary_op::shl:
    case ast::binary_op::shr:
      expect_type("E2", p.span, a, p.type, "a shift's first operand");
      if (!all_members(a, [&](type_id m) { return is_integer(m); }) ||
          !all_members(b, [&](type_id m) { return is_integer(m); })) {
        report("E2", p.span,
               std::format("a shift of `{}` by `{}` needs two integers", show(a), show(b)));
      }
      return;
    case ast::binary_op::eq_eq:
    case ast::binary_op::bang_eq:
    case ast::binary_op::lt:
    case ast::binary_op::lt_eq:
    case ast::binary_op::gt:
    case ast::binary_op::gt_eq:
      expect_type("E2", p.span, b, a, "a comparison's second operand");
      expect_type("E2", p.span, p.type, types_.bool_type(), "a comparison");
      return;
    case ast::binary_op::logical_and:
    case ast::binary_op::logical_or:
      both(types_.bool_type());
      expect_type("E2", p.span, p.type, types_.bool_type(), "`and`/`or`");
      return;
    default:
      report("E2", p.span,
             std::format("`{}` is not a primitive operator", ast::binary_op_name(*p.binary)));
      return;
    }
  }

  /// `&mut T` as `*mut T`: the address of a place whose borrow has ended
  /// (`borrow_guard::hold`).
  [[nodiscard]] auto address_of_place(type_id from, type_id to) const -> bool {
    return entry(from).kind == semantic::type_kind::ref_kind && entry(from).is_mut &&
           is_raw_pointer(to) && entry(from).result == entry(to).result;
  }

  auto check_cast(const cast &c) -> void {
    if (c.operand == nullptr) {
      report("F0", c.span, "a cast has no operand");
      return;
    }
    check_expr(*c.operand);
    const auto from = c.operand->type;
    const auto to = c.type;
    const auto usize = types_.usize_type();
    const auto scalars = [&](type_id t) {
      return all_members(t, [&](type_id m) { return is_scalar(m); });
    };
    const bool ok = (scalars(from) && scalars(to)) ||
                    (is_raw_pointer(from) && to == usize) || (from == usize && is_raw_pointer(to)) ||
                    (is_raw_pointer(from) && is_raw_pointer(to)) || address_of_place(from, to);
    if (!ok) {
      report("E3", c.span,
             std::format("a cast from `{}` to `{}` is not between builtin scalars or between a raw "
                         "pointer and `usize`, or between raw pointers",
                         show(from), show(to)));
    }
  }

  /// E4: one element per member, in order, each of the member's type.
  auto check_members(const expr &at, const ptr_vec<expr> &elements,
                     const std::vector<type_id> &members, std::string_view what) -> void {
    for (const auto &element : elements) {
      if (element == nullptr) {
        report("F0", at.span, std::format("{} has a null element", what));
      } else {
        check_expr(*element);
      }
    }
    if (elements.size() != members.size()) {
      report("E4", at.span,
             std::format("{} of `{}` has {} elements, expected {}", what, show(at.type),
                         elements.size(), members.size()));
      return;
    }
    for (std::size_t k = 0; k < elements.size(); ++k) {
      if (elements[k] != nullptr && !diverges(types_, elements[k].get())) {
        expect_type("E4", elements[k]->span, elements[k]->type, members[k],
                    std::format("element {} of {}", k, what));
      }
    }
  }

  auto check_aggregate(const aggregate_init &a) -> void {
    const auto &e = entry(a.type);
    if (a.kind != node_kind::struct_init && (!a.field_names.empty() || !a.field_indices.empty())) {
      report("E4", a.span, "only a struct construction has field names or indices");
    }
    if (a.kind != node_kind::array_init && (a.repeat || a.count != nullptr)) {
      report("E4", a.span, "only an array construction has `repeat` or `count`");
    }
    if (a.kind == node_kind::tuple_init) {
      if (e.kind != type_kind::tuple_kind) {
        report("E4", a.span, std::format("a tuple construction has type `{}`", show(a.type)));
        return;
      }
      check_members(a, a.elements, e.args, "a tuple");
      return;
    }
    if (a.kind == node_kind::array_init && a.count != nullptr) {
      check_counted_array(a, e);
      return;
    }
    if (a.kind == node_kind::array_init) {
      if (e.kind != type_kind::array_kind || !e.array_size) {
        report("E4", a.span,
               std::format("an array construction has type `{}`, which is not an array of known "
                           "length",
                           show(a.type)));
        return;
      }
      if (a.repeat && *a.repeat != *e.array_size) {
        report("E4", a.span,
               std::format("an array repeat count is {}, but `{}` has length {}", *a.repeat,
                           show(a.type), *e.array_size));
      }
      const auto count = a.repeat ? std::size_t{1} : static_cast<std::size_t>(*e.array_size);
      check_members(a, a.elements, std::vector<type_id>(count, e.result), "an array");
      return;
    }
    const auto *fields = fields_of(a.type);
    if (fields == nullptr) {
      report("E4", a.span,
             std::format("a struct construction has type `{}`, which is not a struct with a "
                         "recorded shape",
                         show(a.type)));
      return;
    }
    check_struct_members(a, *fields);
  }

  /// E4 for a struct: `field_indices` name each field once, `field_names`
  /// agree with them, and element `i` has the type of field `field_indices[i]`.
  auto check_struct_members(const aggregate_init &a, const std::vector<field_shape> &fields)
      -> void {
    const auto n = fields.size();
    bool sound = a.field_indices.size() == n && a.field_names.size() == n && a.elements.size() == n;
    if (!sound) {
      report("E4", a.span,
             std::format("a construction of `{}` has {} elements, {} field names and {} field "
                         "indices for {} fields",
                         show(a.type), a.elements.size(), a.field_names.size(),
                         a.field_indices.size(), n));
    } else {
      auto seen = std::vector<bool>(n, false);
      for (std::size_t k = 0; k < n; ++k) {
        const auto index = a.field_indices[k];
        if (index >= n) {
          report("E4", a.span,
                 std::format("a construction of `{}` initializes field index {}, which is out of "
                             "range",
                             show(a.type), index));
          sound = false;
        } else if (seen[index]) {
          report("E4", a.span,
                 std::format("a construction of `{}` initializes field `{}` more than once",
                             show(a.type), fields[index].name));
          sound = false;
        } else {
          seen[index] = true;
          if (a.field_names[k] != fields[index].name) {
            report("E4", a.span,
                   std::format("field index {} of `{}` is `{}`, but the construction names `{}`",
                               index, show(a.type), fields[index].name, a.field_names[k]));
          }
        }
      }
    }
    for (const auto &element : a.elements) {
      if (element == nullptr) {
        report("F0", a.span, "a struct has a null element");
      } else {
        check_expr(*element);
      }
    }
    if (!sound) {
      return;
    }
    for (std::size_t k = 0; k < n; ++k) {
      if (a.elements[k] != nullptr && !diverges(types_, a.elements[k].get())) {
        expect_type("E4", a.elements[k]->span, a.elements[k]->type, fields[a.field_indices[k]].type,
                    std::format("the initializer of field `{}` of a struct", a.field_names[k]));
      }
    }
  }

  auto check_variant_init(const variant_init &v) -> void {
    const auto variants = variants_of(v.type);
    if (!variants) {
      report("E4", v.span,
             std::format("a variant construction has type `{}`, which is not a sum with a known "
                         "shape",
                         show(v.type)));
      for (const auto &part : v.payload) {
        if (part != nullptr) {
          check_expr(*part);
        }
      }
      return;
    }
    if (v.variant_index >= variants->size()) {
      report("E4", v.span,
             std::format("variant index {} is out of range for `{}`", v.variant_index, show(v.type)));
      return;
    }
    const auto &variant = (*variants)[v.variant_index];
    if (variant.name != v.variant) {
      report("E4", v.span,
             std::format("variant {} of `{}` is `{}`, but the construction names `{}`",
                         v.variant_index, show(v.type), variant.name, v.variant));
    }
    check_members(v, v.payload, variant.payload, std::format("variant `{}`", variant.name));
  }

  auto check_block(const block &b) -> void {
    const auto mark = env_.size();
    for (const auto &s : b.statements) {
      if (s == nullptr) {
        report("F0", b.span, "a block has a null statement");
      } else {
        check_stmt(*s);
      }
    }
    if (b.result != nullptr) {
      check_expr(*b.result);
    }
    leave_scope(mark);
    if (diverges(types_, &b)) {
      return;
    }
    if (b.result == nullptr) {
      if (!is_unit(b.type)) {
        report("E5", b.span,
               std::format("a block without a result has type `{}`, expected `unit`", show(b.type)));
      }
    } else if (!diverges(types_, b.result.get())) {
      expect_type("E5", b.span, b.type, b.result->type, "a block (compared with its result)");
    }
  }

  /// Checks `arm` under what its `static_if` condition gives it (E6).
  auto check_static_arm(const block &arm, const arm_facts &facts) -> void {
    const auto saved_domains = domains_;
    const auto saved_copy = copy_params_.size();
    for (const auto &domain : facts.domains) {
      if (!is_own_param(domain.param)) {
        report("E6", arm.span,
               std::format("a `static_if` arm narrows `{}`, which this function does not list in "
                           "`generic_params`",
                           show(domain.param)));
        continue;
      }
      domains_.insert_or_assign(domain.param, domain.members);
    }
    copy_params_.insert(copy_params_.end(), facts.copy_params.begin(), facts.copy_params.end());
    const auto saved_facts = bound_facts_.size();
    for (const auto &b : facts.bounds) {
      if (!is_own_param(b.subject)) {
        report("E6", arm.span,
               std::format("a `static_if` arm bounds `{}`, which this function does not list in "
                           "`generic_params`",
                           show(b.subject)));
        continue;
      }
      assume(b, nullptr);
    }
    check_expr(arm);
    bound_facts_.erase(bound_facts_.begin() + static_cast<std::ptrdiff_t>(saved_facts),
                       bound_facts_.end());
    copy_params_.resize(saved_copy);
    domains_ = saved_domains;
  }

  auto check_if(const if_expr &i) -> void {
    if (i.static_if.has_value()) {
      if (i.condition != nullptr) {
        report("E6", i.span, "a `static_if` has a run-time condition");
      }
      if (generic_params_.empty()) {
        report("E6", i.span, "a `static_if` outside a template: an instance holds only its arm");
      }
      if (i.then_branch == nullptr) {
        report("F0", i.span, "a `static_if` has no then arm");
        return;
      }
      check_static_arm(*i.then_branch, i.static_if->then_facts);
      if (i.else_branch != nullptr) {
        check_static_arm(*i.else_branch, i.static_if->else_facts);
      }
      check_if_types(i);
      return;
    }
    if (i.condition == nullptr) {
      report("F0", i.span, "an `if` has no condition");
    } else {
      check_expr(*i.condition);
      expect_value("E6", i.condition->span, *i.condition, types_.bool_type(), "an `if` condition");
    }
    if (i.then_branch == nullptr) {
      report("F0", i.span, "an `if` has no then branch");
      return;
    }
    check_expr(*i.then_branch);
    if (i.else_branch != nullptr) {
      check_expr(*i.else_branch);
    }
    check_if_types(i);
  }

  /// E6 for the branches' types, checked already.
  auto check_if_types(const if_expr &i) -> void {
    if (i.else_branch == nullptr) {
      if (!is_unit(i.type)) {
        report("E6", i.span,
               std::format("an `if` without `else` has type `{}`, expected `unit`", show(i.type)));
      }
      if (!diverges(types_, i.then_branch.get()) && !is_unit(i.then_branch->type)) {
        report("E6", i.then_branch->span,
               std::format("the branch of an `if` without `else` has type `{}`, expected `unit`",
                           show(i.then_branch->type)));
      }
      return;
    }
    for (const auto *branch : {i.then_branch.get(), i.else_branch.get()}) {
      if (!diverges(types_, branch)) {
        expect_type("E6", branch->span, branch->type, i.type, "an `if` branch");
      }
    }
  }

  /// E7: a test has the type of the part it tests, and its parts fit.
  auto check_test(const pattern_test &t, type_id part) -> void {
    check_type(t.subject_type, t.span, "a pattern test");
    expect_type("E7", t.span, t.subject_type, part, "a pattern test");
    const auto bad = [&](std::string message) { report("E7", t.span, std::move(message)); };
    const auto each = [&](const std::vector<type_id> &members) {
      if (t.parts.size() != members.size()) {
        bad(std::format("a test of `{}` has {} parts, expected {}", show(part), t.parts.size(),
                        members.size()));
        return;
      }
      for (std::size_t k = 0; k < members.size(); ++k) {
        check_test(t.parts[k], members[k]);
      }
    };
    const auto &e = entry(part);
    switch (t.kind) {
    case pattern_test::form::any:
      return;
    case pattern_test::form::literal:
    case pattern_test::form::range:
      if (t.kind == pattern_test::form::literal && t.low == nullptr) {
        bad("a literal test has no value");
      }
      if (t.kind == pattern_test::form::range && t.low == nullptr && t.high == nullptr) {
        bad("a range test has neither a low nor a high bound");
      }
      for (const auto *bound : {t.low.get(), t.high.get()}) {
        if (bound != nullptr) {
          check_expr(*bound);
          expect_type("E7", t.span, bound->type, part, "a pattern bound");
        }
      }
      if (t.kind == pattern_test::form::range &&
          !all_members(part, [&](type_id m) { return is_scalar(m); })) {
        bad(std::format("a range test of `{}`, which is not a builtin scalar", show(part)));
      }
      return;
    case pattern_test::form::variant: {
      const auto variants = variants_of(part);
      if (!variants) {
        bad(std::format("a variant test of `{}`, which is not a sum with a known shape", show(part)));
      } else if (t.variant_index >= variants->size()) {
        bad(std::format("variant index {} is out of range for `{}`", t.variant_index, show(part)));
      } else {
        each((*variants)[t.variant_index].payload);
      }
      return;
    }
    case pattern_test::form::deref:
      if (e.kind != type_kind::ref_kind) {
        bad(std::format("a deref test of `{}`, which is not a reference", show(part)));
      } else {
        each({e.result});
      }
      return;
    case pattern_test::form::tuple:
      if (e.kind != type_kind::tuple_kind) {
        bad(std::format("a tuple test of `{}`", show(part)));
      } else {
        each(e.args);
      }
      return;
    case pattern_test::form::record: {
      const auto *fields = fields_of(part);
      if (fields == nullptr) {
        bad(std::format("a record test of `{}`, which is not a struct with a recorded shape",
                        show(part)));
        return;
      }
      if (t.field_indices.size() != t.parts.size()) {
        bad("a record test has a different number of field indices and parts");
        return;
      }
      for (std::size_t k = 0; k < t.parts.size(); ++k) {
        if (t.field_indices[k] >= fields->size()) {
          bad(std::format("field index {} is out of range for `{}`", t.field_indices[k], show(part)));
        } else {
          check_test(t.parts[k], (*fields)[t.field_indices[k]].type);
        }
      }
      return;
    }
    case pattern_test::form::any_of:
      if (t.parts.empty()) {
        bad("a test of no alternatives");
      }
      for (const auto &alternative : t.parts) {
        check_test(alternative, part);
      }
      return;
    case pattern_test::form::array:
      if (const auto element = types_.sequence_element(part)) {
        each(std::vector<type_id>(t.parts.size(), *element));
      } else if (e.kind != type_kind::array_kind || !e.array_size) {
        bad(std::format("an array test of `{}`, which is not an array of known length", show(part)));
      } else {
        each(std::vector<type_id>(static_cast<std::size_t>(*e.array_size), e.result));
      }
      return;
    }
    report("F0", t.span, "a pattern test has an unknown form");
  }

  /// E8 (with P2, P3, A2) for one binding of an alternative.
  auto check_binding(const pattern_binding &b, const place_facts &subject,
                     const pattern_test &test) -> void {
    check_type(b.type, b.span, std::format("binding `{}`", b.name));
    if (!subject.valid) {
      return;
    }
    auto facts = subject;
    walk_steps(facts, b.path, b.span, &test, true);
    if (!facts.valid) {
      return;
    }
    expect_type("E8", b.span, b.type, facts.type, std::format("binding `{}`", b.name));
    switch (b.how) {
    case pattern_binding::mode::copy:
      if (!is_copy(b.type)) {
        report("E8", b.span,
               std::format("binding `{}` copies `{}`, which is not `copy`", b.name, show(b.type)));
      }
      return;
    case pattern_binding::mode::move:
      check_move(facts, b.span, std::format("binding `{}`", b.name));
      return;
    case pattern_binding::mode::alias:
      if (b.writable && facts.access != writability::writable) {
        report("E8", b.span,
               std::format("binding `{}` is a writable alias of a part that is {}", b.name,
                           describe(facts.access)));
      }
      return;
    }
  }

  /// E7: every alternative binds what the first does.
  auto check_alternatives_agree(const match_arm &arm) -> void {
    const auto &first = arm.alternatives.front().bindings;
    for (std::size_t k = 1; k < arm.alternatives.size(); ++k) {
      const auto &other = arm.alternatives[k].bindings;
      bool same = other.size() == first.size();
      for (const auto &b : first) {
        bool found = false;
        for (const auto &o : other) {
          found = found || (o.symbol == b.symbol && o.type == b.type && o.how == b.how &&
                            o.writable == b.writable);
        }
        same = same && found;
      }
      if (!same) {
        report("E7", arm.span,
               std::format("alternative {} of a match arm does not bind the same symbols, types, "
                           "modes and writability as the first",
                           k));
      }
    }
  }

  // ------------------------------------------------------------------------
  //  Exhaustiveness: M1
  // ------------------------------------------------------------------------

  /// One row of the coverage matrix: a test per column, null for a column
  /// the row leaves untested.
  using coverage_row = std::vector<const pattern_test *>;

  /// How a column's values divide (M1). An `open` column has more values
  /// than tests can list (an integer, a `str`, a parameter), so only an
  /// untested row covers it. The others list their constructors, each with
  /// the types of its parts: a sum's variants, `bool`'s two values, and the
  /// one constructor of a tuple, struct, array, reference or `unit`.
  struct column_split {
    enum class form : std::uint8_t { open, sum, boolean, product };
    form kind = form::open;
    std::vector<std::vector<type_id>> parts;
  };

  [[nodiscard]] auto split_of(type_id id) const -> column_split {
    using f = column_split::form;
    const auto &e = entry(id);
    if (const auto variants = variants_of(id)) {
      auto split = column_split{.kind = f::sum, .parts = {}};
      for (const auto &v : *variants) {
        split.parts.push_back(v.payload);
      }
      return split;
    }
    if (is_bool(id)) {
      return {.kind = f::boolean, .parts = {{}, {}}};
    }
    if (is_builtin(id, "never")) {
      return {.kind = f::sum, .parts = {}};
    }
    if (is_unit(id)) {
      return {.kind = f::product, .parts = {{}}};
    }
    switch (e.kind) {
    case type_kind::ref_kind:
      return {.kind = f::product, .parts = {{e.result}}};
    case type_kind::tuple_kind:
      return {.kind = f::product, .parts = {e.args}};
    case type_kind::struct_kind:
      if (const auto *fields = fields_of(id)) {
        auto members = std::vector<type_id>{};
        for (const auto &field : *fields) {
          members.push_back(field.type);
        }
        return {.kind = f::product, .parts = {std::move(members)}};
      }
      break;
    case type_kind::array_kind:
      if (e.array_size && *e.array_size <= k_max_covered_array) {
        return {.kind = f::product,
                .parts = {std::vector<type_id>(static_cast<std::size_t>(*e.array_size), e.result)}};
      }
      break;
    default:
      break;
    }
    return {};
  }

  /// Which constructor of `split` the test `t` names, or none for a test
  /// that names none of them (`any`, or a literal or range of an open
  /// type). A test of a product names its one constructor.
  [[nodiscard]] static auto constructor_of(const column_split &split, const pattern_test &t)
      -> std::optional<std::size_t> {
    using f = column_split::form;
    switch (split.kind) {
    case f::open:
      return std::nullopt;
    case f::sum:
      return t.kind == pattern_test::form::variant ? std::optional(t.variant_index) : std::nullopt;
    case f::boolean:
      if (t.kind == pattern_test::form::literal && t.low != nullptr) {
        if (t.low->spelling == "true") {
          return 0;
        }
        if (t.low->spelling == "false") {
          return 1;
        }
      }
      return std::nullopt;
    case f::product:
      return t.kind == pattern_test::form::any ? std::nullopt : std::optional<std::size_t>(0);
    }
    return std::nullopt;
  }

  /// Whether `t` tests a fixed array of type `id` that is too long to split
  /// into its parts, and every part matches anything.
  [[nodiscard]] auto covers_long_array(type_id id, const pattern_test &t) const -> bool {
    const auto &e = entry(id);
    return e.kind == type_kind::array_kind && e.array_size &&
           *e.array_size > k_max_covered_array && t.parts.size() == *e.array_size &&
           std::ranges::all_of(t.parts, [](const pattern_test &part) {
             return part.kind == pattern_test::form::any;
           });
  }

  /// The rows that match constructor `c` of the first column, each with
  /// that column replaced by the tests of `c`'s `arity` parts.
  [[nodiscard]] static auto specialize(const std::vector<coverage_row> &rows,
                                       const column_split &split, std::size_t c,
                                       std::size_t arity) -> std::vector<coverage_row> {
    auto out = std::vector<coverage_row>{};
    for (const auto &row : rows) {
      const auto *t = row.front();
      auto next = coverage_row{};
      if (t == nullptr || t->kind == pattern_test::form::any) {
        next.assign(arity, nullptr);
      } else if (constructor_of(split, *t) != c) {
        continue;
      } else if (t->kind == pattern_test::form::record) {
        next.assign(arity, nullptr);
        for (std::size_t k = 0; k < t->field_indices.size() && k < t->parts.size(); ++k) {
          if (t->field_indices[k] < arity) {
            next[t->field_indices[k]] = &t->parts[k];
          }
        }
      } else if (t->parts.size() == arity) {
        for (const auto &part : t->parts) {
          next.push_back(&part);
        }
      } else if (arity == 0) {
        // `unit`'s literal, `bool`'s and a payload-free variant's test.
      } else {
        continue; // E7 reports a test whose parts do not fit.
      }
      next.insert(next.end(), row.begin() + 1, row.end());
      out.push_back(std::move(next));
    }
    return out;
  }

  /// The rows whose first column is untested, without that column.
  [[nodiscard]] static auto default_rows(const std::vector<coverage_row> &rows)
      -> std::vector<coverage_row> {
    auto out = std::vector<coverage_row>{};
    for (const auto &row : rows) {
      if (row.front() == nullptr || row.front()->kind == pattern_test::form::any) {
        out.emplace_back(row.begin() + 1, row.end());
      }
    }
    return out;
  }

  /// How constructor `c` of the column of type `id` reads in a pattern, with
  /// `parts` for its parts.
  [[nodiscard]] auto spell(type_id id, const column_split &split, std::size_t c,
                           std::span<const std::string> parts) const -> std::string {
    const auto joined = [&] {
      auto out = std::string{};
      for (const auto &part : parts) {
        out += out.empty() ? part : ", " + part;
      }
      return out;
    };
    const auto &e = entry(id);
    switch (split.kind) {
    case column_split::form::open:
      return "_";
    case column_split::form::boolean:
      return c == 0 ? "true" : "false";
    case column_split::form::sum: {
      const auto variants = variants_of(id);
      const auto name = variants && c < variants->size() ? (*variants)[c].name : "?";
      return parts.empty() ? "@" + name : std::format("@{}({})", name, joined());
    }
    case column_split::form::product:
      break;
    }
    if (is_unit(id)) {
      return "()";
    }
    switch (e.kind) {
    case type_kind::ref_kind:
      return parts.empty() ? "_" : parts.front();
    case type_kind::tuple_kind:
      return std::format("({})", joined());
    case type_kind::array_kind:
      return std::format("[{}]", joined());
    case type_kind::struct_kind: {
      const auto *fields = fields_of(id);
      auto out = std::string{};
      for (std::size_t k = 0; fields != nullptr && k < fields->size() && k < parts.size(); ++k) {
        out += std::format("{}{}: {}", out.empty() ? "" : ", ", (*fields)[k].name, parts[k]);
      }
      return std::format("{{ {} }}", out);
    }
    default:
      return "_";
    }
  }

  /// `rows` with a row for each alternative of an `any_of` in the first column.
  [[nodiscard]] static auto one_test_each(std::vector<coverage_row> rows)
      -> std::vector<coverage_row> {
    auto out = std::vector<coverage_row>{};
    const auto add = [&](const auto &self, coverage_row row) -> void {
      const auto *front = row.front();
      if (front == nullptr || front->kind != pattern_test::form::any_of) {
        out.push_back(std::move(row));
        return;
      }
      for (const auto &alternative : front->parts) {
        auto one = row;
        one.front() = &alternative;
        self(self, std::move(one));
      }
    };
    for (auto &row : rows) {
      add(add, std::move(row));
    }
    return out;
  }

  /// A value of `columns` that no row of `rows` matches, spelled one pattern
  /// per column, or none when the rows cover every value (Maranget's
  /// usefulness of the all-wildcard row). Each call spends one unit of
  /// `coverage_budget_`; once it is spent the rows count as covering.
  [[nodiscard]] auto uncovered(std::vector<coverage_row> rows,
                               const std::vector<type_id> &columns)
      -> std::optional<std::vector<std::string>> {
    if (coverage_budget_ == 0) {
      return std::nullopt;
    }
    --coverage_budget_;
    if (columns.empty()) {
      return rows.empty() ? std::optional(std::vector<std::string>{}) : std::nullopt;
    }
    rows = one_test_each(std::move(rows));
    const auto first = columns.front();
    const auto rest = std::vector<type_id>(columns.begin() + 1, columns.end());
    const auto split = split_of(first);
    for (auto &row : rows) {
      if (row.front() != nullptr && covers_long_array(first, *row.front())) {
        row.front() = nullptr;
      }
    }
    auto used = std::vector<bool>(split.parts.size(), false);
    for (const auto &row : rows) {
      if (row.front() != nullptr) {
        if (const auto c = constructor_of(split, *row.front()); c && *c < used.size()) {
          used[*c] = true;
        }
      }
    }
    const bool complete = split.kind == column_split::form::product
                              ? !split.parts.empty()
                              : split.kind != column_split::form::open &&
                                    std::ranges::all_of(used, [](bool u) { return u; });
    if (complete) {
      for (std::size_t c = 0; c < split.parts.size(); ++c) {
        const auto &parts = split.parts[c];
        auto sub_columns = parts;
        sub_columns.insert(sub_columns.end(), rest.begin(), rest.end());
        auto found = uncovered(specialize(rows, split, c, parts.size()), sub_columns);
        if (found) {
          auto out = std::vector<std::string>{
              spell(first, split, c, std::span(*found).first(parts.size()))};
          out.insert(out.end(), found->begin() + static_cast<std::ptrdiff_t>(parts.size()),
                     found->end());
          return out;
        }
      }
      return std::nullopt;
    }
    auto found = uncovered(default_rows(rows), rest);
    if (!found) {
      return std::nullopt;
    }
    auto head = std::string{"_"};
    if (const auto missing = std::ranges::find(used, false);
        split.kind != column_split::form::open && missing != used.end()) {
      const auto c = static_cast<std::size_t>(missing - used.begin());
      const auto blanks = std::vector<std::string>(split.parts[c].size(), "_");
      head = spell(first, split, c, blanks);
    }
    found->insert(found->begin(), std::move(head));
    return found;
  }

  /// M1: the arms without a guard cover every value of the subject's type.
  auto check_exhaustive(const match_expr &m) -> void {
    auto rows = std::vector<coverage_row>{};
    for (const auto &arm : m.arms) {
      if (arm.guard != nullptr) {
        continue;
      }
      for (const auto &alternative : arm.alternatives) {
        rows.push_back(coverage_row{&alternative.test});
      }
    }
    coverage_budget_ = k_coverage_budget;
    const auto missing = uncovered(std::move(rows), {m.subject.type()});
    if (missing && !missing->empty()) {
      report("M1", m.span,
             std::format("a match on `{}` does not cover `{}`", show(m.subject.type()),
                         missing->front()));
    }
  }

  auto check_match(const match_expr &m) -> void {
    check_exhaustive(m);
    const auto subject = check_place(m.subject, m.span);
    for (const auto &arm : m.arms) {
      if (arm.alternatives.empty()) {
        report("E7", arm.span, "a match arm has no alternatives");
      }
      for (const auto &alternative : arm.alternatives) {
        check_test(alternative.test, m.subject.type());
        for (const auto &b : alternative.bindings) {
          check_binding(b, subject, alternative.test);
        }
      }
      const auto mark = env_.size();
      if (!arm.alternatives.empty()) {
        check_alternatives_agree(arm);
        for (const auto &b : arm.alternatives.front().bindings) {
          const auto root = b.writable ? writability::writable : writability::immutable_binding;
          const auto kind = b.how == pattern_binding::mode::alias ? local_kind::alias_binding
                                                                  : local_kind::binding;
          introduce(b.symbol, b.type, root, kind, b.span);
        }
      }
      if (arm.guard != nullptr) {
        check_expr(*arm.guard);
        expect_value("E9", arm.guard->span, *arm.guard, types_.bool_type(), "a match guard");
      }
      if (arm.body == nullptr) {
        report("F0", arm.span, "a match arm has no body");
      } else {
        check_expr(*arm.body);
        if (!diverges(types_, arm.body.get())) {
          expect_type("E9", arm.body->span, arm.body->type, m.type, "a match arm body");
        }
      }
      leave_scope(mark);
    }
  }

  auto check_lambda(const lambda &l) -> void {
    check_type(l.return_type, l.span, "a lambda's return type");
    for (const auto &c : l.captures) {
      check_type(c.type, l.span, "a capture");
      const auto facts = check_place(c.from, l.span);
      if (facts.valid) {
        expect_type("E10", l.span, c.from.type(), c.type, "a capture's place");
      }
      if (c.how == capture::mode::copy && !is_copy(c.type)) {
        report("E10", l.span, std::format("a `copy` capture of `{}`, which is not `copy`", show(c.type)));
      }
      if (c.how == capture::mode::borrow_mut && facts.valid &&
          facts.access != writability::writable) {
        report("E10", l.span,
               std::format("a `borrow_mut` capture of a place that is {}", describe(facts.access)));
      }
      if (c.how == capture::mode::move) {
        check_move(facts, l.span, "a `move` capture");
      }
    }
    const auto &t = entry(l.type);
    bool fits = t.kind == type_kind::fn_kind && same_here(t.result, l.return_type) &&
                t.args.size() == l.params.size();
    for (std::size_t k = 0; fits && k < l.params.size(); ++k) {
      fits = same_here(t.args[k], l.params[k].type);
    }
    if (!fits) {
      report("E10", l.span,
             std::format("a lambda has type `{}`, which is not `fn` of its parameters to `{}`",
                         show(l.type), show(l.return_type)));
    }
    auto saved_env = std::exchange(env_, {});
    auto saved_frame = std::exchange(frame_, body_frame{.return_type = l.return_type});
    for (const auto &p : l.params) {
      check_type(p.type, l.span, std::format("lambda parameter `{}`", p.name));
      introduce(p.symbol, p.type, writability::writable, local_kind::param, l.span);
    }
    for (const auto &c : l.captures) {
      const bool borrowed = c.how == capture::mode::borrow || c.how == capture::mode::borrow_mut;
      const bool writable = c.how != capture::mode::borrow;
      introduce(c.symbol, c.type, writable ? writability::writable : writability::immutable_binding,
                borrowed ? local_kind::capture_borrow : local_kind::capture_value, l.span);
    }
    if (l.body == nullptr) {
      report("F0", l.span, "a lambda has no body");
    } else {
      check_expr(*l.body);
      if (!diverges(types_, l.body.get())) {
        expect_type("E10", l.body->span, l.body->type, l.return_type, "a lambda body");
      }
    }
    env_ = std::move(saved_env);
    frame_ = saved_frame;
  }

  /// E11. A `task[T, E, C]` awaits to `result[T, E]` unless `E` is `never`
  /// (or absent), and to `T` then; this is the checker's `awaited_type`.
  auto check_await(const await_expr &a) -> void {
    if (a.task == nullptr) {
      report("E11", a.span, "an `await` has no task");
      return;
    }
    check_expr(*a.task);
    const auto &t = entry(a.task->type);
    if (t.kind != type_kind::builtin_generic_kind || t.name != "task" || t.args.empty()) {
      report("E11", a.span,
             std::format("`await` takes a value of type `{}`, which is not a task",
                         show(a.task->type)));
      return;
    }
    if (t.args.size() >= 2 && !is_builtin(t.args[1], "never")) {
      if (!task_awaits(types_, a.task->type, a.type)) {
        report("E11", a.span,
               std::format("awaiting `{}` has type `{}`, expected `result[{}, {}]`",
                           show(a.task->type), show(a.type), show(t.args[0]), show(t.args[1])));
      }
      return;
    }
    expect_type("E11", a.span, a.type, t.args[0], "an `await`");
  }

  // ------------------------------------------------------------------------
  //  Statements: S1–S5
  // ------------------------------------------------------------------------

  auto check_stmt(const stmt &s) -> void {
    using k = node_kind;
    switch (s.kind) {
    case k::let: return dispatch(s, &verifier::check_let);
    case k::assign: return dispatch(s, &verifier::check_assign);
    case k::expr_stmt: return dispatch(s, &verifier::check_expr_stmt);
    case k::while_loop: return dispatch(s, &verifier::check_while);
    case k::break_stmt:
    case k::continue_stmt:
    case k::return_stmt:
    case k::yield_stmt: return dispatch(s, &verifier::check_jump);
    case k::contract_check: return dispatch(s, &verifier::check_contract);
    case k::borrow_end_check:
      return dispatch(s, &verifier::check_borrow_end);
    default: return report("F0", s.span, "a statement node has an expression kind");
    }
  }

  auto check_expr_stmt(const expr_stmt &s) -> void {
    if (s.value == nullptr) {
      report("F0", s.span, "an expression statement has no value");
    } else {
      check_expr(*s.value);
    }
  }

  auto check_borrow_end(const borrow_end_check &e) -> void {
    if (e.check == nullptr) {
      report("F0", e.span, "the check at the end of a borrow has no check");
      return;
    }
    // One check may stand in several places. Its own locals are introduced
    // once.
    if (placed_checks_.insert(e.check).second) {
      check_stmt(*e.check);
      return;
    }
    const auto introduced = std::exchange(introduced_, {});
    check_stmt(*e.check);
    introduced_ = introduced;
  }

  auto check_contract(const contract_check &c) -> void {
    if (c.condition == nullptr) {
      report("F0", c.span, "a contract check has no condition");
      return;
    }
    check_expr(*c.condition);
    expect_value("S5", c.span, *c.condition, types_.bool_type(), "a contract check's condition");
  }

  auto check_let(const let &l) -> void {
    check_type(l.type, l.span, std::format("`let {}`", l.name));
    if (l.value != nullptr) {
      check_expr(*l.value);
      if (!diverges(types_, l.value.get())) {
        expect_type("S1", l.span, l.value->type, l.type, std::format("the value of `let {}`", l.name));
      }
    }
    introduce(l.symbol, l.type, l.is_mut ? writability::writable : writability::immutable_binding,
              l.value != nullptr ? local_kind::let_with_value : local_kind::let_without_value,
              l.span);
  }

  auto check_assign(const assign &a) -> void {
    const auto facts = check_place(a.target, a.span);
    if (a.value == nullptr) {
      report("F0", a.span, "an assignment has no value");
    } else {
      check_expr(*a.value);
      if (!diverges(types_, a.value.get())) {
        expect_type("S2", a.span, a.value->type, a.target.type(), "an assigned value");
      }
    }
    if (!facts.valid || facts.access == writability::writable) {
      return;
    }
    const auto *root = a.target.root.kind == place_root::origin::local && a.target.path.empty()
                           ? lookup(a.target.root.symbol)
                           : nullptr;
    if (root == nullptr || root->kind != local_kind::let_without_value) {
      report("S2", a.span,
             std::format("an assignment to a place that is {}", describe(facts.access)));
    }
  }

  auto check_while(const while_loop &w) -> void {
    if (w.condition != nullptr) {
      check_expr(*w.condition);
      expect_value("S3", w.condition->span, *w.condition, types_.bool_type(), "a loop condition");
    }
    ++frame_.loops;
    if (w.body == nullptr) {
      report("F0", w.span, "a loop has no body");
    } else {
      check_expr(*w.body);
    }
    if (w.step != nullptr) {
      check_expr(*w.step);
    }
    --frame_.loops;
  }

  auto check_jump(const jump &j) -> void {
    switch (j.kind) {
    case node_kind::break_stmt:
    case node_kind::continue_stmt:
      if (frame_.loops == 0) {
        report("S3", j.span, "a `break` or `continue` is not inside a loop of this body");
      }
      if (j.value != nullptr) {
        report("F0", j.span, "a `break` or `continue` carries a value");
      }
      return;
    case node_kind::return_stmt:
      if (j.value == nullptr) {
        if (!is_unit(frame_.return_type)) {
          report("S4", j.span,
                 std::format("a `return` without a value in a body of type `{}`",
                             show(frame_.return_type)));
        }
        return;
      }
      check_expr(*j.value);
      if (!diverges(types_, j.value.get())) {
        expect_type("S4", j.span, j.value->type, frame_.return_type, "a returned value");
      }
      return;
    default:
      if (!frame_.generator) {
        report("S4", j.span, "a `yield` outside a generator");
      }
      if (j.value == nullptr) {
        report("S4", j.span, "a `yield` has no value");
        return;
      }
      check_expr(*j.value);
      if (frame_.generator && !diverges(types_, j.value.get())) {
        expect_type("S4", j.span, j.value->type, frame_.yield_type, "a yielded value");
      }
      return;
    }
  }

  // ------------------------------------------------------------------------
  //  Functions and statics: F1–F4
  // ------------------------------------------------------------------------

  /// F2's relation between `return_type` and `body_type` (`nodes.h`).
  auto check_coroutine_types(const function &f) -> void {
    const auto &r = entry(f.return_type);
    switch (f.coroutine) {
    case coroutine_kind::none:
      expect_type("F2", f.span, f.body_type, f.return_type, "the body type of a plain function");
      return;
    case coroutine_kind::generator:
      if (!is_unit(f.body_type)) {
        report("F2", f.span, std::format("a generator's body type is `{}`, expected `unit`",
                                         show(f.body_type)));
      }
      if (!is_generic(f.return_type, "generator") || r.args.size() != 1 ||
          r.args[0] != f.yield_type) {
        report("F2", f.span,
               std::format("a generator returns `{}`, expected `generator[{}]`", show(f.return_type),
                           show(f.yield_type)));
      }
      return;
    case coroutine_kind::task: {
      const auto &b = entry(f.body_type);
      const bool fallible = is_generic(f.body_type, "result") && b.args.size() == 2;
      const bool fits =
          is_generic(f.return_type, "task") && r.args.size() >= 2 &&
          (fallible ? r.args[0] == b.args[0] && r.args[1] == b.args[1]
                    : r.args[0] == f.body_type && is_builtin(r.args[1], "never"));
      if (!fits) {
        report("F2", f.span,
               std::format("an async function returns `{}`, which is not the task of body type `{}`",
                           show(f.return_type), show(f.body_type)));
      }
      return;
    }
    }
  }

  /// `[v; n]` whose length is the template's value parameter `n`: the
  /// count reads `n`, and the array's length slot is `n` itself.
  auto check_counted_array(const aggregate_init &a, const type_entry &e) -> void {
    if (a.repeat) {
      report("E4", a.span, "an array construction has both `repeat` and `count`");
    }
    check_expr(*a.count);
    const auto *read = a.count->kind == node_kind::value_param ? as<value_param>(*a.count) : nullptr;
    const auto length = e.kind == type_kind::array_kind && e.args.size() == 1
                            ? &entry(e.args.front())
                            : nullptr;
    const auto names_param = [&]() -> bool {
      if (read == nullptr || length == nullptr ||
          length->kind != type_kind::symbolic_value_kind || length->value.constant != 0 ||
          length->value.terms.size() != 1 || length->value.terms.front().coeff != 1) {
        return false;
      }
      const auto identity = semantic::poly_var_identity(length->value.terms.front().var);
      return identity.has_value() && type_id{*identity} == read->param;
    };
    if (!names_param()) {
      report("E4", a.span,
             std::format("an array construction of `{}` counts its elements by something other "
                         "than the value parameter its length is",
                         show(a.type)));
      return;
    }
    check_members(a, a.elements, std::vector<type_id>(1, e.result), "an array");
  }

  auto check_value_param(const value_param &v) -> void {
    if (!generic_params_.contains(v.param) || !entry(v.param).is_value_param) {
      report("E13", v.span,
             std::format("`{}` is read as a value parameter, but this function has no such "
                         "parameter",
                         v.name));
    }
    if (!is_integer(v.type) && !is_bool(v.type)) {
      report("E13", v.span,
             std::format("the value parameter `{}` is read as a `{}`, not an integer or `bool`",
                         v.name, show(v.type)));
    }
  }

  /// E12. Only compile-time code builds syntax; what the host makes of the
  /// arguments is checked when it runs.
  auto check_host_call(const host_call &h) -> void {
    if (!compile_time_) {
      report("E12", h.span,
             std::format("a host call `{}` in a function that is not compile-time code",
                         h.operation));
    }
    const auto &op = h.operation;
    if (op == "quote" || op == "static") {
      if (h.subject == nullptr) {
        report("E12", h.span, std::format("a host call `{}` has no subject", op));
      }
    } else if (op.starts_with("expr.") && op.size() > 5) {
      if (h.subject != nullptr) {
        report("E12", h.span, std::format("the builder `{}` has a subject", op));
      }
    } else {
      report("E12", h.span, std::format("`{}` is not a host operation", op));
    }
    for (const auto &arg : h.args) {
      if (arg == nullptr) {
        report("E12", h.span, std::format("a host call `{}` has a null argument", op));
        continue;
      }
      check_expr(*arg);
    }
  }

  auto check_function(const function &f) -> void {
    function_ = f.name;
    compile_time_ = f.compile_time;
    generic_params_ = {f.generic_params.begin(), f.generic_params.end()};
    domains_.clear();
    for (const auto &domain : f.domains) {
      if (!is_own_param(domain.param)) {
        report("T3", f.span,
               std::format("a domain is given for `{}`, which this function does not list in "
                           "`generic_params`",
                           show(domain.param)));
        continue;
      }
      domains_.insert_or_assign(domain.param, domain.members);
    }
    copy_params_.clear();
    for (const auto param : f.copy_params) {
      if (problems_of(param).at(2)) {
        report("T3", f.span,
               std::format("`{}` is said to copy, and this function does not "
                           "list it in `generic_params`",
                           show(param)));
        continue;
      }
      copy_params_.push_back(param);
    }
    bound_facts_.clear();
    bound_envs_.clear();
    projection_envs_.clear();
    bounds_apply_ = !f.checked_per_instance;
    for (const auto &b : f.bounds) {
      if (problems_of(b.subject).at(2)) {
        report("T3", f.span,
               std::format("a bound is given for `{}`, whose parameters this function does not "
                           "list in `generic_params`",
                           show(b.subject)));
        continue;
      }
      assume(b, nullptr);
    }
    introduced_.clear();
    env_.clear();
    frame_ = body_frame{.return_type = f.body_type,
                        .generator = f.coroutine == coroutine_kind::generator,
                        .yield_type = f.yield_type};
    check_type(f.return_type, f.span, "the return type");
    check_type(f.body_type, f.span, "the body type");
    if (frame_.generator) {
      check_type(f.yield_type, f.span, "the yield type");
    }
    auto param_types = std::vector<type_id>{};
    for (const auto &p : f.params) {
      check_type(p.type, f.span, std::format("parameter `{}`", p.name));
      introduce(p.symbol, p.type, writability::writable, local_kind::param, f.span);
      param_types.push_back(p.type);
    }
    if (const auto problem = receiver_problem(f.receiver, param_types)) {
      report("F3", f.span, *problem);
    }
    check_coroutine_types(f);
    if (f.body == nullptr) {
      report("F0", f.span, "a function has no body");
      return;
    }
    check_expr(*f.body);
    if (!diverges(types_, f.body.get())) {
      expect_type("F2", f.body->span, f.body->type, f.body_type, "the function body");
    }
  }

  /// F4: the first node of a static's value that is not a literal, the name
  /// of a function, a lambda without captures, an aggregate or variant
  /// construction, a call, or a shared borrow of a whole static.
  [[nodiscard]] static auto non_constant_part(const expr &e) -> const expr * {
    const auto first_of = [](const ptr_vec<expr> &parts) -> const expr * {
      for (const auto &part : parts) {
        if (part == nullptr) {
          continue;
        }
        if (const auto *bad = non_constant_part(*part)) {
          return bad;
        }
      }
      return nullptr;
    };
    switch (e.kind) {
    case node_kind::literal:
    case node_kind::function_ref:
      return nullptr;
    case node_kind::lambda: {
      const auto *made = as<lambda>(e);
      return made == nullptr || !made->captures.empty() ? &e : nullptr;
    }
    case node_kind::borrow: {
      const auto *lent = as<borrow>(e);
      return lent == nullptr || lent->is_mut ||
                     lent->of.root.kind != place_root::origin::global ||
                     !lent->of.path.empty()
                 ? &e
                 : nullptr;
    }
    case node_kind::tuple_init:
    case node_kind::array_init:
    case node_kind::struct_init: {
      const auto *a = as<aggregate_init>(e);
      return a == nullptr ? &e : first_of(a->elements);
    }
    case node_kind::variant_init: {
      const auto *v = as<variant_init>(e);
      return v == nullptr ? &e : first_of(v->payload);
    }
    case node_kind::call: {
      const auto *c = as<call>(e);
      if (c == nullptr) {
        return &e;
      }
      if (c->target.value != nullptr) {
        if (const auto *bad = non_constant_part(*c->target.value)) {
          return bad;
        }
      }
      return first_of(c->args);
    }
    default:
      return &e;
    }
  }

  auto check_static(const static_global &s) -> void {
    function_.clear();
    compile_time_ = false;
    generic_params_.clear();
    domains_.clear();
    introduced_.clear();
    env_.clear();
    frame_ = body_frame{};
    check_type(s.type, {}, std::format("static `{}`", s.name));
    const auto *value = s.value();
    if (value == nullptr) {
      report("F4", {}, std::format("static `{}` has no value", s.name));
      return;
    }
    check_expr(*value);
    if (!diverges(types_, value)) {
      expect_type("F4", value->span, value->type, s.type,
                  std::format("the value of static `{}`", s.name));
    }
    if (const auto *bad = non_constant_part(*value)) {
      report("F4", bad->span,
             std::format("the value of static `{}` contains a node that is not a literal, "
                         "function name, lambda without captures, construction, call or "
                         "borrow of a static",
                         s.name));
    }
  }
};

} // namespace

auto verify(std::span<const module *const> program, const core::program_facts &facts)
    -> std::vector<violation> {
  return verifier(program, facts).run();
}

} // namespace cinder::core
