#include "src/semantic/infer/rigid_match.h"

#include <algorithm>
#include <cstdint>
#include <format>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "src/semantic/infer/infer_ctxt.h"

namespace cinder::semantic::infer {

namespace {

/// The two sides of a match. The pattern's parameters are what is solved, and
/// the concrete side's are answers, so there `T.item` counts as mentioning
/// `T`: in `f[T]`, the call `f(x.get())` solves the pattern's `T` to it.
enum class match_side : std::uint8_t { pattern, concrete };

/// Every `type_param_kind` id reachable from `id`, and every polynomial
/// variable with the scalar type its slot holds — a value parameter is not a
/// `type_param` in a value slot but a variable inside a `symbolic_value`.
///
/// A generic walk over `args`/`result` rather than a per-kind switch, for the
/// same reason `infer_ctxt::occurs` is one: a kind added later cannot quietly
/// stop being visited.
auto collect_params(const type_table &table, type_id id,
                    std::vector<type_id> &found,
                    std::unordered_map<std::string, type_id> &values,
                    std::unordered_set<type_id> &seen, match_side side)
    -> void {
  if (!seen.insert(id).second) {
    return;
  }
  const auto &entry = table.entry(id);
  if (entry.kind == type_kind::type_param_kind) {
    found.push_back(id);
    if (entry.trait == nullptr || side == match_side::pattern) {
      return; // A projection's subject is not solved from it.
    }
  }
  if (entry.kind == type_kind::symbolic_value_kind) {
    for (const auto &term : entry.value.terms) {
      values.emplace(term.var, entry.result);
    }
  }
  for (const auto arg : entry.args) {
    collect_params(table, arg, found, values, seen, side);
  }
  if (entry.result != id) {
    collect_params(table, entry.result, found, values, seen, side);
  }
}

/// The name a pattern's value parameter is solved under when it has to be
/// told apart from the concrete side's variables. See `match_pattern`.
constexpr auto k_renamed_mark = '?';

} // namespace

auto coerce_at_call_site(const type_table &table, type_id expected,
                         type_id found) -> coerced_pair {
  const auto expected_ref = table.entry(expected).kind == type_kind::ref_kind;
  const auto found_ref = table.entry(found).kind == type_kind::ref_kind;
  if (expected_ref == found_ref) {
    // `&&T` parameter, `&string` argument: the call site borrows the
    // reference once more, so the outer layers it adds say nothing of `T`.
    const auto layers = [&](type_id id) -> std::size_t {
      auto count = std::size_t{0};
      for (; table.entry(id).kind == type_kind::ref_kind;
           id = table.entry(id).result) {
        ++count;
      }
      return count;
    };
    auto inner = expected;
    for (auto extra = layers(expected); extra > layers(found); --extra) {
      inner = table.entry(inner).result;
    }
    return {.expected = inner, .found = found, .adjusted = inner != expected};
  }
  if (expected_ref) {
    // `&T` parameter, value argument: the call site borrows, and borrows
    // again for a `&&T`.
    auto inner = expected;
    while (table.entry(inner).kind == type_kind::ref_kind) {
      inner = table.entry(inner).result;
    }
    return {.expected = inner, .found = found, .adjusted = true};
  }
  // A *type parameter* is not a by-value parameter — it is willing to be a
  // reference, and binding it to the referent throws that away. `describe_
  // view[T](x: T)` called with `&n` must infer `T = &int32`, or the nested
  // `is_view[T]()` answers about the referent instead of the argument.
  if (table.entry(expected).kind == type_kind::type_param_kind) {
    return {.expected = expected, .found = found, .adjusted = false};
  }
  // By-value parameter, reference argument: the call site dereferences.
  return {.expected = expected,
          .found = table.entry(found).result,
          .adjusted = true};
}

auto match_pattern(type_table &table, type_id pattern, type_id concrete,
                   const std::unordered_map<std::string, linear_poly> &known)
    -> rigid_match_result {
  const auto coerced = coerce_at_call_site(table, pattern, concrete);
  // Nothing is rewritten in the common case: the pattern's parameters are
  // adopted in place, so this matcher interns nothing. That is not a
  // micro-optimization — every rebuilt type would be permanently in the
  // session's one table, and `resolve_drop_plans` and
  // `compute_borrow_bearing_types` walk every interned type. A matcher running
  // at tens of thousands of sites must leave no trail. (The one exception,
  // renaming value parameters apart, is below.)
  const auto left = coerced.expected;
  const auto right = coerced.found;

  auto params = std::vector<type_id>{};
  auto values = std::unordered_map<std::string, type_id>{};
  auto seen = std::unordered_set<type_id>{};
  collect_params(table, left, params, values, seen, match_side::pattern);

  // The pattern's value variables are solved under their own names, unless
  // that would be ambiguous. Two things make it so: a variable already
  // `known` (it must be replaced by its value, not solved again), and a
  // recursive call, where the concrete side mentions the *same* declaration's
  // `n` — the caller's, fixed — and the pattern's `n` must still be a
  // separate unknown. Only then is the pattern rewritten, every variable
  // either to its known value or to a marked name, so the common case
  // interns nothing.
  auto concrete_params = std::vector<type_id>{};
  auto concrete_values = std::unordered_map<std::string, type_id>{};
  auto concrete_seen = std::unordered_set<type_id>{};
  collect_params(table, right, concrete_params, concrete_values, concrete_seen,
                 match_side::concrete);
  const auto must_rename =
      std::ranges::any_of(values, [&](const auto &value) -> bool {
        return known.contains(value.first) ||
               concrete_values.contains(value.first);
      });
  auto unknown_name = [&](const std::string &var) -> std::string {
    return must_rename ? k_renamed_mark + var : var;
  };
  // Type parameters likewise: in `f[T]`, the argument of `f((x, 1))` is a
  // `(T, int32)` of the caller's `T`, which the pattern's `T` is solved to and
  // is not. An associated type is no unknown of its own.
  auto renamed_params = std::unordered_map<type_id, type_id>{};
  if (left != right) {
    for (const auto param : params) {
      const auto entry = table.entry(param); // copy: interning below can push
      if (entry.trait == nullptr &&
          std::ranges::contains(concrete_params, param)) {
        // With its id, since two declarations may both spell theirs `T`.
        renamed_params.emplace(
            param, table.type_param(std::format("{}{}{}", k_renamed_mark,
                                                entry.name, param),
                                    entry.ctor_arity));
      }
    }
  }
  const auto unknown_param = [&](type_id param) -> type_id {
    const auto renamed = renamed_params.find(param);
    return renamed == renamed_params.end() ? param : renamed->second;
  };
  const auto sort_of = [](const type_entry &entry) -> meta_sort {
    // Arity decides constructor-ness (kinds are arities, ch. 37). Every
    // arity-0 parameter here is a type: a value parameter reaches a pattern
    // only as a variable inside a polynomial, collected into `values`.
    return entry.ctor_arity > 0 ? meta_sort::ctor_sort : meta_sort::type_sort;
  };
  auto matched = left;
  if (must_rename || !renamed_params.empty()) {
    auto renamer = infer_ctxt{table};
    for (const auto &[param, renamed] : renamed_params) {
      const auto &entry = table.entry(param);
      renamer.adopt(param, sort_of(entry), entry.ctor_arity, entry.name,
                    source_location{});
      static_cast<void>(renamer.bind(param, renamed, k_no_cause));
    }
    for (const auto &[var, underlying] : values) {
      if (!must_rename) {
        break;
      }
      const auto known_value = known.find(var);
      const auto replacement = table.symbolic_value(
          underlying, known_value != known.end()
                          ? known_value->second
                          : poly_variable(unknown_name(var)));
      static_cast<void>(
          renamer.bind(renamer.value_param(var, underlying, source_location{}),
                       replacement, k_no_cause));
    }
    matched = renamer.zonk(left);
  }

  // Local, and that is load-bearing: a `type_param` id is interned by name,
  // so the `T` of one signature is the same id as the `T` of another.
  // Adopting one in a store that outlived this call would make two unrelated
  // unknowns the same unknown.
  auto ctx = infer_ctxt{table};
  auto engine = unifier{table, ctx};

  for (const auto param : params) {
    const auto &entry = table.entry(param);
    ctx.adopt(unknown_param(param), sort_of(entry), entry.ctor_arity,
              entry.name, source_location{});
  }

  // The pattern's value parameters are unknowns too; the concrete side's
  // are the caller's own, fixed for the match, and stay rigid.
  for (const auto &[var, underlying] : values) {
    if (!known.contains(var)) {
      ctx.declare_value_param(unknown_name(var));
    }
  }

  auto result = rigid_match_result{};
  if (auto unified = engine.unify(matched, right, k_no_cause);
      !unified.has_value()) {
    result.failure = std::move(unified.error());
  }

  for (const auto param : params) {
    const auto solved = ctx.zonk(unknown_param(param));
    // `T.item` matches anything, and its answer comes from `T`'s impl.
    if (solved == unknown_param(param) || table.entry(param).trait != nullptr) {
      continue;
    }
    result.bindings.emplace(param, solved);
  }
  for (const auto &[var, underlying] : values) {
    if (known.contains(var)) {
      continue;
    }
    const auto minted = ctx.value_param_named(unknown_name(var));
    if (!minted.has_value()) {
      continue; // Declared, but nothing solved it.
    }
    const auto solved = ctx.zonk(*minted);
    const auto &entry = table.entry(solved);
    if (entry.kind != type_kind::const_value_kind &&
        entry.kind != type_kind::symbolic_value_kind) {
      continue;
    }
    result.values.emplace(var, entry.value);
  }
  return result;
}

} // namespace cinder::semantic::infer
