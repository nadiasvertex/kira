#include "ownership_check.h"

#include <algorithm>
#include <cstddef>
#include <format>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "src/parser/ast_traversal.h"
#include "src/semantic/ownership_cfg.h"

namespace cinder::semantic {
namespace {

using ownership::access_event;
using ownership::access_kind;
using ownership::assign_event;
using ownership::assign_owned;
using ownership::block_id;
using ownership::drop_facts;
using ownership::event;
using ownership::flow_event;
using ownership::function_cfg;
using ownership::invalid_move_event;
using ownership::k_no_loan;
using ownership::k_no_local;
using ownership::let_write_event;
using ownership::loan_id;
using ownership::loan_info;
using ownership::loan_origin;
using ownership::local_id;
using ownership::local_role;
using ownership::move_block;
using ownership::move_state;
using ownership::moved_part;
using ownership::owned_local;
using ownership::scope_exit_event;
using ownership::scope_exit_owned;
using ownership::shared_write_event;
using ownership::store_event;
using ownership::function_summary;
using ownership::stored_borrow;
using ownership::k_contents;
using ownership::k_referent;
using ownership::k_no_param;
using ownership::summary_param;
using ownership::static_write;
using ownership::static_write_event;
using ownership::task_capture_write_event;
using ownership::use_event;

using loan_set = std::vector<loan_id>; ///< Sorted, unique.
using live_set = std::vector<bool>;    ///< Indexed by `local_id`.

auto merge_into(loan_set &into, const loan_set &from) -> bool {
  if (from.empty()) {
    return false;
  }
  auto merged = loan_set{};
  merged.reserve(into.size() + from.size());
  std::ranges::set_union(into, from, std::back_inserter(merged));
  if (merged.size() == into.size()) {
    return false;
  }
  into = std::move(merged);
  return true;
}

/// The forward facts at a program point: which loans each holder carries,
/// and which locals may already have been moved from (and where).
struct forward_state {
  bool reached = false;
  std::vector<loan_set> contents;
  /// The part of `contents` that a store through the holder can write to: what
  /// it holds only behind a `&` is left out (`flow_event::read_only`).
  std::vector<loan_set> writable;
  std::vector<std::optional<source_span>> moved_at;

  /// Joins `other` into this state; returns whether anything changed.
  auto join(const forward_state &other) -> bool {
    if (!other.reached) {
      return false;
    }
    if (!reached) {
      *this = other;
      return true;
    }
    auto changed = false;
    for (std::size_t i = 0; i < contents.size(); ++i) {
      changed = merge_into(contents[i], other.contents[i]) || changed;
      changed = merge_into(writable[i], other.writable[i]) || changed;
      if (!moved_at[i].has_value() && other.moved_at[i].has_value()) {
        moved_at[i] = other.moved_at[i];
        changed = true;
      }
    }
    return changed;
  }
};

/// Live-after to live-before across one event.
auto live_step(const event &e, live_set &live) -> void {
  if (const auto *a = std::get_if<access_event>(&e)) {
    switch (a->kind) {
    case access_kind::read:
    case access_kind::move:
    case access_kind::borrow_shared:
    case access_kind::borrow_mut:
    case access_kind::write_part: // writes *through* the value it holds
      live[a->local] = true;
      break;
    case access_kind::storage_dead:
      live[a->local] = false;
      break;
    case access_kind::write_whole:
      break;
    }
  } else if (const auto *f = std::get_if<flow_event>(&e)) {
    if (f->replace) {
      live[f->dest] = false;
    }
    for (const auto source : f->sources) {
      live[source] = true;
    }
  } else if (const auto *st = std::get_if<store_event>(&e)) {
    for (const auto source : st->sources) {
      live[source] = true;
    }
  } else if (const auto *u = std::get_if<use_event>(&e)) {
    live[u->local] = true;
  }
}

/// Live-after to live-before across one event, for the drop of a value that
/// may read what the value borrows (`local_info::drop_reads`). It runs where
/// the local's scope ends and where an assignment replaces the value, and not
/// once the value has been moved out.
auto drop_live_step(const event &e, const function_cfg &cfg, live_set &live)
    -> void {
  if (const auto *a = std::get_if<access_event>(&e)) {
    if (a->kind == access_kind::storage_dead) {
      live[a->local] = cfg.locals[a->local].drop_reads;
    } else if (a->kind == access_kind::write_whole ||
               (a->kind == access_kind::move && !a->projected &&
                cfg.locals[a->local].movable)) {
      live[a->local] = false;
    }
  } else if (const auto *f = std::get_if<flow_event>(&e)) {
    if (f->replace) {
      live[f->dest] = false;
    }
  } else if (const auto *x = std::get_if<assign_event>(&e)) {
    if (x->local != k_no_local && cfg.locals[x->local].drop_reads) {
      auto root = x->local;
      while (cfg.locals[root].parent != k_no_local) {
        root = cfg.locals[root].parent;
      }
      live[root] = true;
    }
  }
}

/// Forgets that `local`, or any field path below it, was moved.
auto reset_moved(local_id local, const function_cfg &cfg,
                 std::vector<std::optional<source_span>> &moved_at) -> void {
  moved_at[local].reset();
  for (const auto child : cfg.locals[local].children) {
    reset_moved(child, cfg, moved_at);
  }
}

/// A field path below `local` that may have been moved, if any.
auto moved_below(local_id local, const function_cfg &cfg,
                 const std::vector<std::optional<source_span>> &moved_at)
    -> std::optional<local_id> {
  for (const auto child : cfg.locals[local].children) {
    if (moved_at[child].has_value()) {
      return child;
    }
    if (const auto deeper = moved_below(child, cfg, moved_at)) {
      return deeper;
    }
  }
  return std::nullopt;
}

/// The topmost field paths below `local` that may have been moved.
auto moved_parts(local_id local, const function_cfg &cfg,
                 const std::vector<std::optional<source_span>> &moved_at)
    -> std::vector<local_id> {
  auto out = std::vector<local_id>{};
  for (const auto child : cfg.locals[local].children) {
    if (moved_at[child].has_value()) {
      out.push_back(child);
      continue;
    }
    auto deeper = moved_parts(child, cfg, moved_at);
    out.insert(out.end(), deeper.begin(), deeper.end());
  }
  return out;
}

/// Which locals may have been moved from, and where, across one access. A
/// move of part of a local moves only that part's `field_path` local.
auto moved_step(const access_event &a, const function_cfg &cfg,
                std::vector<std::optional<source_span>> &moved_at) -> void {
  switch (a.kind) {
  case access_kind::move:
    if (!a.projected && cfg.locals[a.local].movable && !moved_at[a.local]) {
      moved_at[a.local] = a.span;
    }
    break;
  case access_kind::write_whole:
  case access_kind::storage_dead:
    reset_moved(a.local, cfg, moved_at);
    break;
  default:
    break;
  }
}

/// What a value made of `loans` and the current contents of `sources`
/// carries: without the `identity` token rooted at `strip`, for a value read
/// from behind that reference. `held` is the state's `contents`, or its
/// `writable`.
auto carried(const std::vector<loan_id> &loans,
             const std::vector<local_id> &sources, local_id strip,
             const function_cfg &cfg, const std::vector<loan_set> &held)
    -> loan_set {
  auto stored = loans;
  std::ranges::sort(stored);
  stored.erase(std::unique(stored.begin(), stored.end()), stored.end());
  for (const auto source : sources) {
    merge_into(stored, held[source]);
  }
  if (strip != k_no_local) {
    std::erase_if(stored, [&](loan_id loan) {
      return cfg.loans[loan].identity && cfg.loans[loan].root == strip;
    });
  }
  return stored;
}

/// Whether `part` is `whole` or a field path below it.
auto is_within(local_id part, local_id whole, const function_cfg &cfg) -> bool {
  for (auto at = part; at != k_no_local; at = cfg.locals[at].parent) {
    if (at == whole) {
      return true;
    }
  }
  return false;
}

/// What the handles of locks, channels and watches share in one graph
/// (`local_role::shared_cell`).
class cell_facts {
public:
  cell_facts(const function_cfg &cfg, const type_table &types,
             const type_classes &classes)
      : cfg_(cfg), types_(types), classes_(classes) {
    for (local_id local = 0; local < cfg.locals.size(); ++local) {
      if (cfg.locals[local].role == local_role::shared_cell) {
        cells_.push_back(local);
      }
    }
  }

  [[nodiscard]] auto cells() const -> const std::vector<local_id> & {
    return cells_;
  }

  [[nodiscard]] auto is_cell(local_id local) const -> bool {
    return cfg_.locals[local].role == local_role::shared_cell;
  }

  /// What a holder of `loans` holds, with what is in the cells it reaches.
  [[nodiscard]] auto reached(const loan_set &loans,
                             const forward_state &state) const -> loan_set {
    auto out = loans;
    if (cells_.empty()) {
      return out;
    }
    auto seen = std::set<local_id>{};
    auto pending = loans;
    while (!pending.empty()) {
      const auto root = cfg_.loans[pending.back()].root;
      pending.pop_back();
      if (!is_cell(root) || !seen.insert(root).second) {
        continue;
      }
      const auto &held = state.contents[root];
      pending.insert(pending.end(), held.begin(), held.end());
      merge_into(out, held);
    }
    return out;
  }

  /// Whether `cell` can hold `loan`: its handles' type can point at a value
  /// of the borrowed place's type, or at a part of one.
  [[nodiscard]] auto admits(local_id cell, const loan_info &loan) const
      -> bool {
    const auto &root = cfg_.locals[loan.root];
    if (loan.param != k_no_param || loan.cell ||
        root.role == local_role::parameter_storage ||
        types_.is_unknown(root.type)) {
      return true;
    }
    const auto pointees =
        classes_.pointee_types.find(cfg_.locals[cell].type);
    const auto parts = classes_.owned_components.find(root.type);
    if (pointees == classes_.pointee_types.end() ||
        parts == classes_.owned_components.end()) {
      return true;
    }
    const auto anything = [](const std::vector<type_id> &types) -> bool {
      return std::ranges::binary_search(types, k_unknown_type);
    };
    return anything(pointees->second) || anything(parts->second) ||
           std::ranges::any_of(pointees->second, [&](type_id pointee) {
             return std::ranges::binary_search(parts->second, pointee);
           });
  }

  /// Whether `loan` is of a value declared after `cell` was made. A loan
  /// rooted at a reference or view is of what that points at, whose own loan
  /// comes with it.
  [[nodiscard]] auto is_later(local_id cell, const loan_info &loan) const
      -> bool {
    const auto &borrowed = cfg_.locals[loan.root];
    if (loan.cell || borrowed.role == local_role::parameter_storage ||
        is_cell(loan.root) ||
        (!types_.is_unknown(borrowed.type) &&
         (types_.entry(borrowed.type).kind == type_kind::ref_kind ||
          types_.bears_as_view(borrowed.type)))) {
      return false;
    }
    auto root = loan.root;
    while (cfg_.locals[root].parent != k_no_local) {
      root = cfg_.locals[root].parent;
    }
    return root > cell;
  }

private:
  const function_cfg &cfg_;
  const type_table &types_;
  const type_classes &classes_;
  std::vector<local_id> cells_;
};

/// The storage a store reaches from `through`, one reference level at a
/// time (`store_event`): the roots of the `&mut` loans each level carries,
/// and of those of what the handles of a lock, channel or watch share. A
/// `shared` store has a `&` at its first level, so only the latter; what a
/// lock holds is reached through its guard, so it may be written.
auto store_targets(const store_event &st, const function_cfg &cfg,
                   const forward_state &state) -> std::vector<local_id> {
  auto reached = std::vector<local_id>{};
  auto level = st.through;
  auto exclusive = !st.shared;
  const auto levels = st.transitive ? cfg.locals.size() : st.depth;
  for (std::size_t k = 0; k < levels && !level.empty(); ++k) {
    auto next = std::vector<local_id>{};
    for (const auto place : level) {
      // What a part of a local holds is recorded for the whole of it.
      auto holder = place;
      while (cfg.locals[holder].parent != k_no_local) {
        holder = cfg.locals[holder].parent;
      }
      for (const auto loan : state.contents[holder]) {
        const auto &info = cfg.loans[loan];
        if (!info.cell &&
            (!exclusive || (!info.is_mut && !info.reserved_mut) ||
             !std::ranges::binary_search(state.writable[holder], loan))) {
          continue;
        }
        if (std::ranges::find(reached, info.root) != reached.end() ||
            std::ranges::find(next, info.root) != next.end()) {
          continue;
        }
        next.push_back(info.root);
      }
    }
    reached.insert(reached.end(), next.begin(), next.end());
    level = std::move(next);
    exclusive = true;
  }
  return reached;
}

/// A borrow a store would put in a lock, channel or watch made before the
/// borrowed value was declared (ch. 29).
struct late_borrow {
  loan_id loan = k_no_loan;
  local_id cell = k_no_local;
};

/// The late borrows among `stored`, each with the first cell it comes after.
auto late_borrows(const loan_set &stored, const std::vector<local_id> &targets,
                  const function_cfg &cfg, const cell_facts &cells)
    -> std::vector<late_borrow> {
  auto out = std::vector<late_borrow>{};
  auto reached = std::vector<local_id>{};
  std::ranges::copy_if(targets, std::back_inserter(reached),
                       [&](local_id at) { return cells.is_cell(at); });
  std::ranges::sort(reached);
  for (const auto loan : stored) {
    const auto &info = cfg.loans[loan];
    const auto first = std::ranges::find_if(reached, [&](local_id cell) {
      return cells.is_later(cell, info) && cells.admits(cell, info);
    });
    if (first != reached.end()) {
      out.push_back(late_borrow{.loan = loan, .cell = *first});
    }
  }
  return out;
}

auto store_step(const store_event &st, const function_cfg &cfg,
                const cell_facts &cells, forward_state &state) -> void {
  const auto targets = store_targets(st, cfg, state);
  // A store never makes storage borrow itself. What a parameter holds may go
  // from one part of it to another (`self.list.push(c)` with `c` from
  // `self`): its summary says so.
  const auto itself = [&](loan_id loan) -> bool {
    const auto root = cfg.loans[loan].root;
    if (cfg.locals[root].role == local_role::parameter_storage &&
        !cfg.loans[loan].identity) {
      return false;
    }
    return std::ranges::any_of(targets, [&](local_id target) {
      return is_within(root, target, cfg) || is_within(target, root, cfg);
    });
  };
  auto stored = carried(st.loans, st.sources, st.strip, cfg, state.contents);
  std::erase_if(stored, itself);
  if (stored.empty()) {
    return;
  }
  auto writable =
      st.read_only
          ? loan_set{}
          : carried(st.loans, st.sources, st.strip, cfg, state.writable);
  std::erase_if(writable, itself);
  for (const auto holder : st.through) {
    merge_into(state.contents[holder], stored);
    merge_into(state.writable[holder], writable);
  }
  // A value's borrows are read from the whole of it, so a part's are its too.
  for (const auto target : targets) {
    if (cells.is_cell(target)) {
      const auto refused = [&](loan_id loan) {
        return !cells.admits(target, cfg.loans[loan]);
      };
      auto kept = stored;
      std::erase_if(kept, refused);
      merge_into(state.contents[target], kept);
      auto kept_writable = writable;
      std::erase_if(kept_writable, refused);
      merge_into(state.writable[target], kept_writable);
      continue;
    }
    for (auto at = target; at != k_no_local; at = cfg.locals[at].parent) {
      merge_into(state.contents[at], stored);
      merge_into(state.writable[at], writable);
    }
  }
}

auto forward_step(const event &e, const function_cfg &cfg,
                  const cell_facts &cells, forward_state &state) -> void {
  if (const auto *a = std::get_if<access_event>(&e)) {
    moved_step(*a, cfg, state.moved_at);
    if (a->kind == access_kind::storage_dead) {
      state.contents[a->local].clear();
      state.writable[a->local].clear();
      // Whatever still reads a cell with a borrow of it was reported. In a
      // loop, the local's next value is another one.
      for (const auto cell : cells.cells()) {
        const auto ended = [&](loan_id loan) {
          return is_within(cfg.loans[loan].root, a->local, cfg);
        };
        std::erase_if(state.contents[cell], ended);
        std::erase_if(state.writable[cell], ended);
      }
    }
  } else if (const auto *f = std::get_if<flow_event>(&e)) {
    auto stored = carried(f->loans, f->sources, f->strip, cfg, state.contents);
    auto writable =
        f->read_only
            ? loan_set{}
            : carried(f->loans, f->sources, f->strip, cfg, state.writable);
    if (f->replace) {
      state.contents[f->dest] = std::move(stored);
      state.writable[f->dest] = std::move(writable);
    } else {
      merge_into(state.contents[f->dest], stored);
      merge_into(state.writable[f->dest], writable);
    }
  } else if (const auto *st = std::get_if<store_event>(&e)) {
    store_step(*st, cfg, cells, state);
  }
}

/// Whether an access of `kind` may not happen while `loan` is live.
auto conflicts(access_kind kind, const loan_info &loan) -> bool {
  switch (kind) {
  case access_kind::read:
  case access_kind::borrow_shared:
    return loan.is_mut;
  default:
    return true;
  }
}

/// How strongly a holder names the reason a loan is still live: a binding
/// the user wrote reads best, a compiler temporary worst.
auto holder_rank(local_role role) -> int {
  switch (role) {
  case local_role::binding:
    return 0;
  case local_role::loop_source:
    return 1;
  case local_role::return_slot:
    return 2;
  default:
    return 3;
  }
}

using moved_set = std::vector<std::optional<source_span>>;

/// The forward "maybe moved" facts at the entry of each block, and whether
/// the block is reached at all.
struct moved_facts {
  std::vector<bool> reached;
  std::vector<moved_set> in;
};

auto compute_moved_facts(const function_cfg &cfg) -> moved_facts {
  const auto blocks = cfg.blocks.size();
  auto facts = moved_facts{
      .reached = std::vector<bool>(blocks, false),
      .in = std::vector<moved_set>(blocks, moved_set(cfg.locals.size()))};
  facts.reached[0] = true;
  auto changed = true;
  while (changed) {
    changed = false;
    for (std::size_t b = 0; b < blocks; ++b) {
      if (!facts.reached[b]) {
        continue;
      }
      auto moved = facts.in[b];
      for (const auto &e : cfg.blocks[b].events) {
        if (const auto *a = std::get_if<access_event>(&e)) {
          moved_step(*a, cfg, moved);
        }
      }
      for (const auto s : cfg.blocks[b].successors) {
        if (!facts.reached[s]) {
          facts.reached[s] = true;
          facts.in[s] = moved;
          changed = true;
          continue;
        }
        for (std::size_t i = 0; i < moved.size(); ++i) {
          if (moved[i].has_value() && !facts.in[s][i].has_value()) {
            facts.in[s][i] = moved[i];
            changed = true;
          }
        }
      }
    }
  }
  return facts;
}

/// "Moved on every path" facts in the shape `moved_step` updates: a
/// placeholder span stands for "moved".
auto must_as_moved_set(const std::vector<bool> &must) -> moved_set {
  auto out = moved_set(must.size());
  for (std::size_t i = 0; i < must.size(); ++i) {
    if (must[i]) {
      out[i] = source_span::dummy();
    }
  }
  return out;
}

/// The forward "moved on every path" facts at the entry of each block: the
/// same transfer as "maybe moved", met by intersection instead of union.
auto compute_must_moved(const function_cfg &cfg, const moved_facts &maybe)
    -> std::vector<std::vector<bool>> {
  const auto blocks = cfg.blocks.size();
  const auto locals = cfg.locals.size();
  // Every block starts at "everything moved", the top of the lattice, and
  // only falls; the entry starts with nothing moved.
  auto in =
      std::vector<std::vector<bool>>(blocks, std::vector<bool>(locals, true));
  if (blocks == 0) {
    return in;
  }
  in[0].assign(locals, false);
  auto changed = true;
  while (changed) {
    changed = false;
    for (std::size_t b = 0; b < blocks; ++b) {
      if (!maybe.reached[b]) {
        continue;
      }
      auto moved = must_as_moved_set(in[b]);
      for (const auto &e : cfg.blocks[b].events) {
        if (const auto *a = std::get_if<access_event>(&e)) {
          moved_step(*a, cfg, moved);
        }
      }
      for (const auto s : cfg.blocks[b].successors) {
        for (std::size_t i = 0; i < locals; ++i) {
          if (in[s][i] && !moved[i].has_value()) {
            in[s][i] = false;
            changed = true;
          }
        }
      }
    }
  }
  return in;
}

class ownership_checker {
public:
  ownership_checker(const function_cfg &cfg, const type_table &types,
                    const type_classes &classes,
                    diagnostic_bag &diag, file_id_type file_id)
      : cfg_(cfg), types_(types), classes_(classes), diag_(diag),
        file_id_(file_id), cells_(cfg, types, classes) {}

  auto run() -> ownership::graph_result {
    live_in_ = compute_liveness(&live_step_of);
    drop_live_in_ = compute_liveness(&drop_live_step);
    compute_forward();
    must_moved_in_ = compute_must_moved(cfg_, compute_moved_facts(cfg_));
    report();
    auto out = ownership::graph_result{};
    out.summary = summarize();
    if (!cfg_.is_function) {
      report_closure_spawns();
      report_closure_parameter_stores();
      out.capture_stores = capture_stores();
    }
    out.escaping = std::move(escaping_);
    return out;
  }

  /// `borrow_ends_of`.
  auto borrow_ends() -> std::vector<ownership::borrow_end> {
    live_in_ = compute_liveness(&live_step_of);
    drop_live_in_ = compute_liveness(&drop_live_step);
    compute_forward();
    guarded_loans_.assign(cfg_.loans.size(), false);
    for (const auto &guard : cfg_.guards) {
      guarded_loans_[guard.loan] = true;
    }
    // What each guard waits for at the start of each block, to a fixed point.
    auto in = std::vector<std::vector<waiting>>(
        cfg_.blocks.size(),
        std::vector<waiting>(cfg_.guards.size(), waiting::nothing));
    auto out = std::vector<ownership::borrow_end>{};
    auto changed = true;
    while (changed) {
      changed = false;
      out.clear();
      for (std::size_t b = 0; b < cfg_.blocks.size(); ++b) {
        if (!in_[b].reached) {
          continue;
        }
        const auto state = guards_after(static_cast<block_id>(b), in[b], out);
        for (const auto s : cfg_.blocks[b].successors) {
          for (std::size_t g = 0; g < state.size(); ++g) {
            if (state[g] > in[s][g]) {
              in[s][g] = state[g];
              changed = true;
            }
          }
        }
      }
    }
    return out;
  }

private:
  const function_cfg &cfg_;
  const type_table &types_;
  const type_classes &classes_;
  diagnostic_bag &diag_;
  file_id_type file_id_;
  cell_facts cells_;
  std::vector<live_set> live_in_;
  std::vector<live_set> drop_live_in_; ///< By `drop_live_step`.
  std::vector<std::vector<bool>> must_moved_in_;
  std::vector<forward_state> in_;
  std::set<local_id> reported_moves_;
  std::set<std::pair<local_id, loan_id>> reported_conflicts_;
  std::set<node_key> escaping_;

  /// By loan: a guard waits for it, so it lets its place change.
  std::vector<bool> guarded_loans_;

  /// Whether a guard's object is to be checked. In a join the later one wins.
  enum class waiting : std::uint8_t {
    nothing,
    check, ///< Once the borrow has ended.
    lost,  ///< The name the check has for the object is not valid any more.
  };

  /// The state of each guard after block `b`, which starts with `state`. Adds
  /// the checks made in it to `out`.
  auto guards_after(block_id b, std::vector<waiting> state,
                    std::vector<ownership::borrow_end> &out) const
      -> std::vector<waiting> {
    using namespace ownership;
    const auto live = live_after_events(b, &live_step_of, live_in_);
    const auto drop_live = live_after_events(b, &drop_live_step, drop_live_in_);
    auto facts = in_[b];
    const auto &events = cfg_.blocks[b].events;
    for (std::size_t i = 0; i < events.size(); ++i) {
      const auto &e = events[i];
      if (const auto *a = std::get_if<access_event>(&e)) {
        for (std::size_t g = 0; g < state.size(); ++g) {
          if (state[g] == waiting::check &&
              invalidates(*a, cfg_.guards[g], facts)) {
            state[g] = waiting::lost;
          }
        }
      }
      forward_step(e, cfg_, cells_, facts);
      const auto in_use = [&]() -> loan_set {
        auto held = loan_set{};
        for (std::size_t at = 0; at < cfg_.locals.size(); ++at) {
          if (live[i][at] || drop_live[i][at]) {
            merge_into(held, facts.contents[at]);
          }
        }
        return cells_.reached(held, facts);
      };
      if (const auto *started = std::get_if<scope_start_event>(&e)) {
        for (std::size_t g = 0; g < state.size(); ++g) {
          if (cfg_.guards[g].scope == started->scope &&
              !cfg_.guards[g].made_before_scope) {
            state[g] = waiting::nothing;
          }
        }
      } else if (const auto *made = std::get_if<guard_event>(&e)) {
        if (!made->if_kept ||
            std::ranges::binary_search(in_use(),
                                       cfg_.guards[made->guard].loan)) {
          state[made->guard] = waiting::check;
        }
      } else if (const auto *at = std::get_if<check_point_event>(&e)) {
        if (std::ranges::find(state, waiting::check) == state.end()) {
          continue;
        }
        const auto held = in_use();
        for (std::size_t g = 0; g < state.size(); ++g) {
          const auto &guard = cfg_.guards[g];
          if (state[g] == waiting::check && names_object(guard, *at) &&
              is_whole(guard.object, facts) && !may_change(guard, held)) {
            out.push_back(borrow_end{.point = at->point, .guard = guard.id});
            state[g] = waiting::nothing;
          }
        }
      }
    }
    return state;
  }

  [[nodiscard]] auto overlap(local_id a, local_id b) const -> bool {
    return is_within(a, b, cfg_) || is_within(b, a, cfg_);
  }

  /// Something that holds the loans `held` can still change the object.
  [[nodiscard]] auto may_change(const ownership::guarded_loan &guard,
                                const loan_set &held) const -> bool {
    return std::ranges::any_of(held, [&](loan_id loan) {
      const auto &info = cfg_.loans[loan];
      return (info.is_mut || info.reserved_mut || guarded_loans_[loan]) &&
             overlap(info.root, guard.object);
    });
  }

  /// No part of `local`, and nothing it is a part of, may have moved.
  [[nodiscard]] auto is_whole(local_id local, const forward_state &facts) const
      -> bool {
    for (auto at = local; at != k_no_local; at = cfg_.locals[at].parent) {
      if (facts.moved_at[at].has_value()) {
        return false;
      }
    }
    return !moved_below(local, cfg_, facts.moved_at).has_value();
  }

  /// The check's name for the object can be used at `at`.
  [[nodiscard]] auto names_object(const ownership::guarded_loan &guard,
                                  const ownership::check_point_event &at) const
      -> bool {
    if (guard.scope == ownership::k_no_scope) {
      return !at.block_value;
    }
    if (at.block_value) {
      return guard.scope == at.scope;
    }
    for (auto scope = at.scope; scope != ownership::k_no_scope;
         scope = cfg_.scopes[scope]) {
      if (scope == guard.scope) {
        return true;
      }
    }
    return false;
  }

  /// After the access `a`, the address or name the check has for the object
  /// may not lead to it: what the object was reached through has changed.
  [[nodiscard]] auto invalidates(const access_event &a,
                                 const ownership::guarded_loan &guard,
                                 const forward_state &facts) const -> bool {
    if (!guard.by_address || a.kind == access_kind::read ||
        a.kind == access_kind::borrow_shared) {
      return false;
    }
    const auto reached = [&](loan_id loan) -> bool {
      return overlap(a.local, cfg_.loans[loan].root) && a.exempt != loan &&
             !std::ranges::contains(a.apart, loan);
    };
    return reached(guard.loan) ||
           std::ranges::any_of(facts.contents[guard.object], reached);
  }

  [[nodiscard]] auto local_count() const -> std::size_t {
    return cfg_.locals.size();
  }

  using step_fn = auto(const event &, const function_cfg &, live_set &) -> void;

  static auto live_step_of(const event &e, const function_cfg & /*cfg*/,
                           live_set &live) -> void {
    live_step(e, live);
  }

  [[nodiscard]] auto live_out(block_id b,
                              const std::vector<live_set> &live_in) const
      -> live_set {
    auto live = live_set(local_count(), false);
    for (const auto s : cfg_.blocks[b].successors) {
      for (std::size_t i = 0; i < live.size(); ++i) {
        live[i] = live[i] || live_in[s][i];
      }
    }
    return live;
  }

  /// The locals live at the start of each block, by `step`.
  [[nodiscard]] auto compute_liveness(step_fn *step) const
      -> std::vector<live_set> {
    auto live_in = std::vector<live_set>(cfg_.blocks.size(),
                                         live_set(local_count(), false));
    auto changed = true;
    while (changed) {
      changed = false;
      for (auto b = cfg_.blocks.size(); b > 0; --b) {
        const auto id = static_cast<block_id>(b - 1);
        auto live = live_out(id, live_in);
        const auto &events = cfg_.blocks[id].events;
        for (const auto &event : std::views::reverse(events)) {
          step(event, cfg_, live);
        }
        if (live != live_in[id]) {
          live_in[id] = std::move(live);
          changed = true;
        }
      }
    }
    return live_in;
  }

  /// The locals live after each event of block `b`, by `step`.
  [[nodiscard]] auto live_after_events(block_id b, step_fn *step,
                                       const std::vector<live_set> &live_in)
      const -> std::vector<live_set> {
    const auto &events = cfg_.blocks[b].events;
    auto after = std::vector<live_set>(events.size());
    auto live = live_out(b, live_in);
    for (auto i = events.size(); i > 0; --i) {
      after[i - 1] = live;
      step(events[i - 1], cfg_, live);
    }
    return after;
  }

  auto compute_forward() -> void {
    in_.assign(cfg_.blocks.size(), forward_state{});
    for (auto &state : in_) {
      state.contents.assign(local_count(), {});
      state.writable.assign(local_count(), {});
      state.moved_at.assign(local_count(), std::nullopt);
    }
    in_[0].reached = true;
    auto changed = true;
    while (changed) {
      changed = false;
      for (std::size_t b = 0; b < cfg_.blocks.size(); ++b) {
        if (!in_[b].reached) {
          continue;
        }
        auto state = in_[b];
        for (const auto &e : cfg_.blocks[b].events) {
          forward_step(e, cfg_, cells_, state);
        }
        for (const auto s : cfg_.blocks[b].successors) {
          changed = in_[s].join(state) || changed;
        }
      }
    }
  }

  auto report() -> void {
    // First, so that a borrow stored too early is not reported as one that
    // outlives its local.
    for (std::size_t b = 0; b < cfg_.blocks.size() && !cells_.cells().empty();
         ++b) {
      if (!in_[b].reached) {
        continue;
      }
      auto state = in_[b];
      for (const auto &e : cfg_.blocks[b].events) {
        if (const auto *st = std::get_if<store_event>(&e)) {
          check_store(*st, state);
        }
        forward_step(e, cfg_, cells_, state);
      }
    }
    for (std::size_t b = 0; b < cfg_.blocks.size(); ++b) {
      if (!in_[b].reached) {
        continue;
      }
      const auto &events = cfg_.blocks[b].events;
      const auto id = static_cast<block_id>(b);
      const auto live_after = live_after_events(id, &live_step_of, live_in_);
      const auto drop_live_after =
          live_after_events(id, &drop_live_step, drop_live_in_);
      auto state = in_[b];
      auto must_moved = must_as_moved_set(must_moved_in_[b]);
      for (std::size_t i = 0; i < events.size(); ++i) {
        if (const auto *a = std::get_if<access_event>(&events[i])) {
          check_move(*a, state);
          check_conflict(*a, state, live_after[i], drop_live_after[i],
                         must_moved);
          moved_step(*a, cfg_, must_moved);
        } else if (const auto *m =
                       std::get_if<invalid_move_event>(&events[i])) {
          report_invalid_move(*m);
        } else if (const auto *w =
                       std::get_if<static_write_event>(&events[i])) {
          report_static_write(*w);
        } else if (const auto *l = std::get_if<let_write_event>(&events[i])) {
          report_let_write(*l);
        } else if (const auto *r =
                       std::get_if<shared_write_event>(&events[i])) {
          report_shared_write(*r);
        } else if (const auto *t =
                       std::get_if<task_capture_write_event>(&events[i])) {
          report_task_capture_write(*t);
        }
        forward_step(events[i], cfg_, cells_, state);
      }
    }
  }

  /// Reports a use of `a.local` after it, a field path above it, or (for a
  /// use of the whole) a field path below it may have been moved.
  auto check_move(const access_event &a, const forward_state &state) -> void {
    if (a.kind == access_kind::write_whole ||
        a.kind == access_kind::storage_dead) {
      return;
    }
    auto moved = std::optional<local_id>{};
    if (state.moved_at[a.local].has_value() && cfg_.locals[a.local].movable) {
      moved = a.local;
    }
    // A use of a part is a use of everything it is a part of: the field
    // paths above it and the local at its root.
    for (auto up = cfg_.locals[a.local].parent;
         !moved.has_value() && up != k_no_local; up = cfg_.locals[up].parent) {
      if (state.moved_at[up].has_value()) {
        moved = up;
      }
    }
    auto partly = false;
    if (!moved.has_value() && !a.projected) {
      moved = moved_below(a.local, cfg_, state.moved_at);
      partly = moved.has_value();
    }
    if (!moved.has_value() || !reported_moves_.insert(a.local).second) {
      return;
    }
    if (partly && a.invariant_of.has_value()) {
      report_unchecked_invariant(
          a, cfg_.locals[a.local].name, *state.moved_at[*moved],
          std::format("`{}` was moved out", cfg_.locals[*moved].name),
          std::format("`{}` moved here", cfg_.locals[*moved].name),
          std::format("give `{0}` a new value (`{0} = ...`) before this write",
                      cfg_.locals[*moved].name));
      return;
    }
    if (partly) {
      report_use_after_partial_move(cfg_.locals[a.local].name,
                                    cfg_.locals[*moved].name, a.span,
                                    *state.moved_at[*moved]);
      return;
    }
    if (report_generic_lambda_moves_twice(a, cfg_.locals[*moved].name,
                                          *state.moved_at[*moved])) {
      return;
    }
    report_use_after_move(cfg_.locals[*moved],
                          a.span, *state.moved_at[*moved]);
  }

  /// A generic lambda that moves a captured value, used more than once: each
  /// use made its own copy of the lambda, so its own closure, and each
  /// closure moves the value again. The second capture's span is the first
  /// one's, since the copies are clones. Reported in terms of the copies,
  /// because the source shows one lambda and one capture.
  auto report_generic_lambda_moves_twice(const access_event &a,
                                         const std::string &name,
                                         source_span moved_at) -> bool {
    if (a.generic_copy == nullptr || a.generic_copy->name.empty() ||
        moved_at != a.span) {
      return false;
    }
    // The copy made just before this one is the closure that already took
    // the value.
    const auto &earlier = a.generic_copy->previous_use;
    const auto &lambda = a.generic_copy->name;
    auto d = diagnostic(
        diagnostic_level::error,
        std::format("each use of `{}` makes a closure that moves `{}`", lambda,
                    name),
        file_id_);
    d.with_label(a.span,
                 std::format("`{}` is moved into the closure here", name));
    if (earlier.has_value()) {
      d.with_secondary_label(*earlier,
                             std::format("this use of `{}` makes one closure, "
                                         "which takes `{}`",
                                         lambda, name));
    }
    d.with_secondary_label(a.generic_copy->use,
                           std::format("this use makes another, which needs "
                                       "`{}` too",
                                       name));
    d.with_note(std::format(
        "a parameter of `{0}` has no annotation, so `{0}` is generic: each "
        "use compiles its own copy of the lambda, and each copy is a "
        "separate closure with its own captures. `{1}` can be moved into "
        "only one of them",
        lambda, name));
    d.with_help(std::format(
        "capture `{1}` by reference (`[&{1}]`) so every closure borrows it, "
        "or annotate the parameters of `{0}` so it has one type and one "
        "closure, used everywhere",
        lambda, name));
    diag_.emit(d);
    return true;
  }

  /// Whether `a` and `b` are the same place, or one is a field path below
  /// the other: a loan of `p.a` conflicts with an access to `p` or to
  /// `p.a.b`, and not with one to `p.b`.
  [[nodiscard]] auto overlaps(local_id a, local_id b) const -> bool {
    const auto below = [&](local_id part, local_id whole) -> bool {
      for (auto at = part; at != k_no_local; at = cfg_.locals[at].parent) {
        if (at == whole) {
          return true;
        }
      }
      return false;
    };
    return below(a, b) || below(b, a);
  }

  /// Whether `part` is `whole` or a field path below it.
  [[nodiscard]] auto overlaps_below(local_id part, local_id whole) const
      -> bool {
    for (auto at = part; at != k_no_local; at = cfg_.locals[at].parent) {
      if (at == whole) {
        return true;
      }
    }
    return false;
  }

  /// Whether dropping what is left of `local`'s value may read a borrow: the
  /// parts in `moved` have surely been moved out.
  [[nodiscard]] auto still_reads(local_id local, const moved_set &moved) const
      -> bool {
    const auto &info = cfg_.locals[local];
    if (!info.drop_reads || moved[local].has_value()) {
      return false;
    }
    return info.drop_reads_rest ||
           std::ranges::any_of(info.children, [&](local_id child) -> bool {
             return still_reads(child, moved);
           });
  }

  /// A holder is live while it is used later (`live`), and while its drop,
  /// still to come (`drop_live`), may read what it borrows. One that is used
  /// later is the better reason to report.
  auto check_conflict(const access_event &a, const forward_state &state,
                      const live_set &live, const live_set &drop_live,
                      const moved_set &must_moved) -> void {
    constexpr auto k_no_rank = 8;
    constexpr auto k_only_dropped = 4; ///< Added to the rank of such a holder.
    auto best_loan = k_no_loan;
    auto best_holder = local_id{0};
    auto best_rank = k_no_rank;
    for (std::size_t h = 0; h < live.size(); ++h) {
      const auto holder = static_cast<local_id>(h);
      if (!live[h] && (!drop_live[h] || !still_reads(holder, must_moved))) {
        continue;
      }
      for (const auto l : cells_.reached(state.contents[h], state)) {
        const auto &loan = cfg_.loans[l];
        if (!overlaps(loan.root, a.local) || l == a.exempt ||
            (a.variable_only && loan.beyond) ||
            std::ranges::contains(a.apart, l) ||
            !conflicts(a.kind, loan)) {
          continue;
        }
        const auto rank = holder_rank(cfg_.locals[h].role) +
                          (live[h] ? 0 : k_only_dropped);
        if (rank < best_rank || (rank == best_rank && l < best_loan)) {
          best_loan = l;
          best_holder = holder;
          best_rank = rank;
        }
      }
    }
    if (best_loan == k_no_loan ||
        !reported_conflicts_.emplace(a.local, best_loan).second) {
      return;
    }
    if (best_rank >= k_only_dropped) {
      report_drop_reads(a, cfg_.loans[best_loan], best_holder);
      return;
    }
    report_conflict(a, cfg_.loans[best_loan], best_holder);
  }

  /// What `holder` holds when the body exits, with what is in the locks,
  /// channels and watches it reaches.
  [[nodiscard]] auto held_at_exit(local_id holder) const -> loan_set {
    const auto &exit = in_[cfg_.exit];
    return cells_.reached(exit.contents[holder], exit);
  }

  /// Reports a store into a lock, channel or watch of a borrow of a value
  /// declared after it.
  auto check_store(const store_event &st, const forward_state &state) -> void {
    const auto stored =
        carried(st.loans, st.sources, st.strip, cfg_, state.contents);
    for (const auto &late :
         late_borrows(stored, store_targets(st, cfg_, state), cfg_, cells_)) {
      const auto &loan = cfg_.loans[late.loan];
      if (loan.origin == loan_origin::capture && loan.implicit &&
          loan.closure != node_key::none &&
          may_hold_closure(cfg_.locals[late.cell].type)) {
        // The closure is what is stored, so it escapes, and moves the value
        // instead (ch. 16).
        escaping_.insert(loan.closure);
      }
      auto root = loan.root;
      while (cfg_.locals[root].parent != k_no_local) {
        root = cfg_.locals[root].parent;
      }
      if (reported_conflicts_.emplace(root, late.loan).second) {
        report_late_borrow(st, loan, cfg_.locals[late.cell], root);
      }
    }
  }

  // ------------------------------------------------------------------
  //  Summary.
  // ------------------------------------------------------------------

  /// Which parameter's argument a loan at the exit stands for, and which
  /// part of it: a token is the part it was made for; a borrow of a
  /// reference parameter's referent is its `referent`, or its `contents`
  /// when it reaches through a second reference (`loan_info::deep`).
  [[nodiscard]] auto part_of(loan_id loan) const
      -> std::optional<std::pair<std::uint32_t, std::uint8_t>> {
    const auto &info = cfg_.loans[loan];
    if (info.param != k_no_param) {
      return std::pair{info.param,
                       info.identity ? ownership::k_referent
                                     : ownership::k_contents};
    }
    for (std::size_t j = 0; j < cfg_.parameters.size(); ++j) {
      const auto &p = cfg_.parameters[j];
      if (p.local == k_no_local || !overlaps_below(info.root, p.local)) {
        continue;
      }
      const auto part = p.by_reference && !info.deep ? ownership::k_referent
                                                     : ownership::k_contents;
      return std::pair{static_cast<std::uint32_t>(j), part};
    }
    return std::nullopt;
  }

  /// The summary of a function's own graph, read off the state at its exit:
  /// what reaches the returned value, what reaches each parameter's storage,
  /// and what a task spawned outside a `crew` holds.
  auto summarize() -> function_summary {
    auto out = function_summary{};
    out.params.resize(cfg_.parameters.size());
    for (std::size_t j = 0; j < cfg_.parameters.size(); ++j) {
      out.params[j].by_reference = cfg_.parameters[j].by_reference;
      if (cfg_.coroutine && cfg_.parameters[j].storage != k_no_local) {
        // The frame holds the argument for as long as the result lives.
        out.params[j].result =
            ownership::k_contents |
            (cfg_.parameters[j].by_reference ? ownership::k_referent : 0);
      }
    }
    if (cfg_.parameters.empty() || cfg_.exit >= in_.size() ||
        !in_[cfg_.exit].reached) {
      return out;
    }
    for (const auto loan : held_at_exit(cfg_.return_slot)) {
      if (const auto part = part_of(loan)) {
        out.params[part->first].result |= part->second;
      }
    }
    if (cfg_.spawned != k_no_local) {
      for (const auto loan : held_at_exit(cfg_.spawned)) {
        if (const auto part = part_of(loan)) {
          out.params[part->first].escapes |= part->second;
        }
      }
    }
    for (std::size_t i = 0; i < cfg_.parameters.size(); ++i) {
      const auto &into = cfg_.parameters[i];
      if (into.storage == k_no_local) {
        continue;
      }
      for (const auto loan : held_at_exit(into.storage)) {
        const auto part = part_of(loan);
        if (!part.has_value()) {
          continue;
        }
        if (part->first == i &&
            (part->second != ownership::k_contents ||
             cfg_.loans[loan].param == k_no_param)) {
          if (cfg_.loans[loan].param == k_no_param &&
              part->second == ownership::k_referent) {
            report_self_store(loan, i);
          }
          continue;
        }
        const auto from = part->first;
        const auto at = std::ranges::find_if(out.stores, [&](const auto &s) {
          return s.into == i && s.from == from;
        });
        if (at != out.stores.end()) {
          at->parts |= part->second;
        } else {
          out.stores.push_back(stored_borrow{
              .into = static_cast<std::uint32_t>(i),
              .from = from,
              .parts = part->second});
        }
      }
    }
    std::ranges::sort(out.stores, [](const auto &a, const auto &b) {
      return std::pair{a.into, a.from} < std::pair{b.into, b.from};
    });
    return out;
  }

  /// A task spawned outside a `crew` by a closure or task body that
  /// borrows what the body was given. No summary records what a closure's
  /// call lets escape, so the caller could not keep the borrowed value
  /// alive for the task.
  auto report_closure_spawns() -> void {
    if (cfg_.spawned == k_no_local || cfg_.exit >= in_.size() ||
        !in_[cfg_.exit].reached) {
      return;
    }
    for (const auto loan : held_at_exit(cfg_.spawned)) {
      const auto &info = cfg_.loans[loan];
      const auto &storage = cfg_.locals[info.root];
      if (storage.role != local_role::parameter_storage ||
          !reported_conflicts_.emplace(info.root, loan).second) {
        continue;
      }
      auto d = diagnostic(
          diagnostic_level::error,
          std::format("a task started with `spawn()` in a closure borrows "
                      "`{}`, which the closure does not own",
                      storage.name),
          file_id_);
      d.with_label(info.span,
                   std::format("`{}` comes from outside the closure here",
                               storage.name));
      d.with_note("a task started with `spawn()` outside a `crew` may run "
                  "after the closure returns, and the closure's caller "
                  "cannot tell that the task still borrows the value");
      d.with_help("spawn the task into a `crew` (`crew c: c.spawn(t)`), or "
                  "move the value into the task");
      diag_.emit(d);
    }
  }

  /// The borrows of a lambda's captures that its body stores in another
  /// capture, read off the state at its exit.
  [[nodiscard]] auto capture_stores() const -> std::vector<stored_borrow> {
    auto out = std::vector<stored_borrow>{};
    if (cfg_.exit >= in_.size() || !in_[cfg_.exit].reached) {
      return out;
    }
    const auto &captures = cfg_.closure_captures;
    for (std::uint32_t into = 0; into < captures.size(); ++into) {
      if (captures[into].storage == k_no_local) {
        continue;
      }
      const auto stored = held_at_exit(captures[into].storage);
      for (std::uint32_t from = 0; from < captures.size(); ++from) {
        auto parts = std::uint8_t{0};
        for (const auto loan : stored) {
          const auto &info = cfg_.loans[loan];
          if (captures[from].storage != k_no_local &&
              info.root == captures[from].storage) {
            parts |= info.identity ? k_referent : k_contents;
          } else if (overlaps_below(info.root, captures[from].root)) {
            parts |= info.deep ? k_contents : k_referent;
          }
        }
        if (from == into) {
          // Only what it holds, from one part of it to another.
          parts &= k_contents;
        }
        if (parts != 0) {
          out.push_back(
              stored_borrow{.into = into, .from = from, .parts = parts});
        }
      }
    }
    return out;
  }

  /// A closure that stores a borrow its caller gave it in a captured
  /// place. A call through a function value assumes the closure keeps
  /// nothing it is given (`graph_builder::call_summary`), so the caller
  /// could change or drop the argument while the capture still borrows it.
  auto report_closure_parameter_stores() -> void {
    if (cfg_.exit >= in_.size() || !in_[cfg_.exit].reached) {
      return;
    }
    for (local_id holder = 0; holder < cfg_.locals.size(); ++holder) {
      const auto &into = cfg_.locals[holder];
      if (into.role != local_role::parameter_storage || !into.capture) {
        continue;
      }
      for (const auto loan : held_at_exit(holder)) {
        const auto &info = cfg_.loans[loan];
        const auto &from = cfg_.locals[info.root];
        if (from.role != local_role::parameter_storage || from.capture ||
            !reported_conflicts_.emplace(info.root, loan).second) {
          continue;
        }
        auto d = diagnostic(
            diagnostic_level::error,
            std::format("the closure stores a borrow from its parameter `{}` "
                        "in the captured `{}`",
                        from.name, into.name),
            file_id_);
        d.with_label(info.span,
                     std::format("`{}` is given to the closure here",
                                 from.name));
        d.with_note("a caller of the closure cannot tell that the captured "
                    "value now borrows its argument, and could change or "
                    "drop the argument while the borrow is still held");
        d.with_help("return the borrow, or pass the place it goes in as "
                    "another parameter");
        diag_.emit(d);
      }
    }
  }

  /// A borrow of what a parameter points at, stored where the parameter
  /// points: the caller's value would borrow part of itself.
  auto report_self_store(loan_id loan, std::size_t param) -> void {
    const auto &info = cfg_.loans[loan];
    if (!reported_conflicts_.emplace(info.root, loan).second) {
      return;
    }
    const auto &name = cfg_.locals[cfg_.parameters[param].local].name;
    auto d = diagnostic(
        diagnostic_level::error,
        std::format("cannot store a borrow of `{0}` in what `{0}` points at",
                    name),
        file_id_);
    d.with_label(info.span,
                 std::format("this borrows part of what `{}` points at, and "
                             "the borrow is stored there too",
                             name));
    d.with_note("the caller's value would then borrow part of itself, and "
                "could never be moved or changed while it does");
    d.with_help("store an index or a copy of the value instead of a borrow "
                "of it");
    diag_.emit(d);
  }

  // ------------------------------------------------------------------
  //  Diagnostics.
  // ------------------------------------------------------------------

  [[nodiscard]] auto type_kind_of(type_id type) const
      -> std::optional<type_kind> {
    if (types_.is_unknown(type)) {
      return std::nullopt;
    }
    return types_.entry(type).kind;
  }

  /// Whether `info` holds the value of an assignment, which is evaluated
  /// before the place it is stored in is reached.
  [[nodiscard]] static auto
  is_assigned_value(const ownership::local_info &info) -> bool {
    return info.name == "<assigned value>";
  }

  /// "the view `s` of `xs`", "the closure `a`", "the reference `r` to `x`",
  /// "the `for` loop over `xs`", or "`t`, which borrows `n`," — chosen from
  /// how the borrow was made, then what holds it.
  [[nodiscard]] auto describe_holder(local_id holder, const loan_info &loan,
                                     const std::string &root) const
      -> std::string {
    const auto &info = cfg_.locals[holder];
    if (info.role == local_role::loop_source) {
      return std::format("the `for` loop over `{}`", root);
    }
    if (info.role == local_role::crew_tasks) {
      return std::string("a task spawned into this crew");
    }
    if (is_assigned_value(info)) {
      return std::string("the value of this assignment");
    }
    if (loan.origin == loan_origin::capture && !loan.carrier.empty()) {
      return std::format("the closure `{}`", loan.carrier);
    }
    if (loan.origin == loan_origin::capture ||
        type_kind_of(info.type) == type_kind::fn_kind) {
      return std::format("the closure `{}`", info.name);
    }
    if (loan.origin == loan_origin::pattern) {
      return std::format("`{}`, a pattern's name for part of it,", info.name);
    }
    auto referent = info.type;
    while (type_kind_of(referent) == type_kind::ref_kind) {
      referent = types_.entry(referent).result;
    }
    if (loan.origin == loan_origin::view || types_.is_view(referent)) {
      return std::format("the view `{}` of `{}`", info.name, root);
    }
    if (type_kind_of(info.type) == type_kind::ref_kind) {
      return std::format("the reference `{}` to `{}`", info.name, root);
    }
    return std::format("`{}`, which borrows `{}`,", info.name, root);
  }

  /// Whether a value of `type` may hold a closure: what its references and
  /// views point at includes a callable's environment, or nothing is known
  /// about it.
  [[nodiscard]] auto may_hold_closure(type_id type) const -> bool {
    if (type == k_unknown_type || type == k_error_type ||
        type >= classes_.classified_types) {
      return true;
    }
    if (!classes_.own_borrow_bearing_types.contains(type)) {
      return false;
    }
    const auto found = classes_.pointee_types.find(type);
    return found == classes_.pointee_types.end() ||
           std::ranges::binary_search(found->second, k_unknown_type);
  }

  [[nodiscard]] static auto is_in_flight(local_role role) -> bool {
    return role == local_role::call_temp || role == local_role::join_temp ||
           role == local_role::subject_temp;
  }

  auto report_conflict(const access_event &a, const loan_info &loan,
                       local_id holder) -> void {
    // The place both touch: the one of the two that contains the other.
    const auto &root = overlaps_below(a.local, loan.root)
                           ? cfg_.locals[loan.root].name
                           : cfg_.locals[a.local].name;
    const auto role = cfg_.locals[holder].role;
    if (loan.origin == loan_origin::guard) {
      report_change_in_guard(a, loan, root);
      return;
    }
    if (a.kind == access_kind::storage_dead) {
      if (cfg_.locals[a.local].role == local_role::temporary) {
        report_temporary_dropped(a, loan, holder);
        return;
      }
      if (loan.origin == loan_origin::capture && loan.implicit &&
          loan.closure != node_key::none &&
          (role != local_role::binding ||
           may_hold_closure(cfg_.locals[holder].type))) {
        // The closure outlives what it borrows by the borrow-or-move rule:
        // it escapes, and moves the value instead (ch. 16). A value made
        // from the closure (a call's `str` result) that cannot hold the
        // closure itself only outlives the borrow: it is reported below.
        // Any other holder (a parameter's storage a callee may store into,
        // the returned value) is taken to hold the closure.
        escaping_.insert(loan.closure);
      }
      if (cfg_.task_block && cfg_.locals[a.local].capture &&
          cfg_.locals[a.local].role == local_role::binding) {
        report_task_copy_borrow(a, loan, root);
      } else if (role == local_role::return_slot) {
        report_returned_borrow(a, loan, root,
                               /*yielded=*/holder != cfg_.return_slot);
      } else if (role == local_role::parameter_storage) {
        const auto &storage = cfg_.locals[holder];
        auto d = diagnostic(
            diagnostic_level::error,
            std::format("cannot store a borrow of the local `{}` through {} "
                        "`{}`",
                        root, storage.capture ? "the captured" : "parameter",
                        storage.name),
            file_id_);
        d.with_label(loan.span, std::format("`{}` is borrowed here", root));
        d.with_secondary_label(a.span, "this local is dropped when its scope ends");
        d.with_note(storage.capture
                        ? std::string("the stored borrow stays where the "
                                      "closure's caller can read it after the "
                                      "closure returns")
                        : std::string("the caller can still read the stored "
                                      "borrow after the function returns"));
        diag_.emit(d);
      } else if (role == local_role::spawned_tasks) {
        auto d = diagnostic(
            diagnostic_level::error,
            std::format("a task started with `spawn()` borrows `{}`, which is "
                        "dropped while the task may still run",
                        root),
            file_id_);
        d.with_label(loan.span, std::format("`{}` is borrowed here", root));
        d.with_secondary_label(a.span, std::format("`{}` is dropped here", root));
        d.with_note("a task started with `spawn()` outside a `crew` runs until "
                    "it finishes or the program ends, so it may outlive any "
                    "local it borrows");
        d.with_help("spawn the task into a `crew` (`crew c: c.spawn(t)`), "
                    "which waits for its tasks before the borrowed values "
                    "are dropped, or move the values into the task");
        diag_.emit(d);
      } else {
        report_outlived(a, loan, holder, root);
      }
      return;
    }
    if (is_in_flight(role)) {
      if (a.kind == access_kind::borrow_shared ||
          a.kind == access_kind::borrow_mut) {
        report_same_call(a, loan, root);
      } else {
        report_access_while_lent(a, loan, root);
      }
      return;
    }
    report_access_while_held(a, loan, holder, root);
  }

  /// An access that conflicts with a loan only because a value that holds the
  /// loan is dropped later, and its drop may read what it borrows.
  auto report_drop_reads(const access_event &a, const loan_info &loan,
                         local_id holder) -> void {
    const auto &info = cfg_.locals[holder];
    const auto &accessed = cfg_.locals[a.local];
    const auto &root = overlaps_below(a.local, loan.root)
                           ? cfg_.locals[loan.root].name
                           : accessed.name;
    const auto ends = a.kind == access_kind::storage_dead;
    const auto of_temporary = accessed.role == local_role::temporary;
    if (ends && loan.origin == loan_origin::capture && loan.implicit &&
        loan.closure != node_key::none &&
        (info.role != local_role::binding || may_hold_closure(info.type))) {
      // The closure outlives what it borrows: it escapes, and moves the
      // value instead (ch. 16).
      escaping_.insert(loan.closure);
    }
    // A name the compiler made (`<for iterator>`, `<subject>`) is not one the
    // user can look for.
    const auto named = (info.role == local_role::binding ||
                        info.role == local_role::loop_source) &&
                       !info.name.starts_with('<');
    const auto value = named ? std::format("`{}`", info.name)
                             : std::string("a value that borrows it");
    const auto borrowed = of_temporary ? std::string("a temporary value")
                                       : std::format("`{}`", root);
    const auto *verb = a.kind == access_kind::borrow_shared ||
                               a.kind == access_kind::borrow_mut
                           ? "borrow"
                       : a.kind == access_kind::move ? "move"
                       : a.kind == access_kind::read ? "use"
                                                     : "assign to";
    auto d = diagnostic(
        diagnostic_level::error,
        ends ? std::format("{} is dropped before {}, whose own drop may read "
                           "it",
                           borrowed, value)
             : std::format("cannot {} {} before {} is dropped, since that drop "
                           "may read it",
                           verb, borrowed, value),
        file_id_);
    if (ends) {
      d.with_label(loan.span, std::format("{} is borrowed here", borrowed));
      d.with_secondary_label(
          a.span,
          of_temporary
              ? temporary_end(cfg_.locals[a.local])
              : std::format("`{}` is declared here", root));
    } else {
      d.with_label(a.span, std::format("{} is still borrowed here", borrowed));
      d.with_secondary_label(loan.span,
                             std::format("{} is borrowed here", borrowed));
    }
    if (named) {
      d.with_secondary_label(info.span,
                             std::format("`{}` is declared here", info.name));
    }
    const auto type = types_.is_unknown(info.type)
                          ? std::string{}
                          : std::format(", a `{}`,", types_.display(info.type));
    d.with_note(std::format(
        "a value drops at the end of its scope even when nothing uses it "
        "again, and the drop of {}{} may read what the value borrows",
        value, type));
    if (ends && !of_temporary) {
      d.with_note("the names of a scope drop in reverse order of declaration, "
                  "and an inner scope's before an outer one's");
      d.with_help(std::format("declare `{}` before {}, so that it drops after "
                              "it",
                              root, value));
    } else if (ends) {
      d.with_help("store the value in a local with `let` first, and borrow "
                  "the local");
    } else {
      d.with_help(std::format("drop {} first{}, or end its scope before this",
                              value,
                              named ? std::format(" (`drop({})`)", info.name)
                                    : std::string{}));
    }
    diag_.emit(d);
  }

  /// A guard that changes the value its `match` is about.
  auto report_change_in_guard(const access_event &a, const loan_info &loan,
                              const std::string &root) -> void {
    auto d = diagnostic(
        diagnostic_level::error,
        std::format("cannot {} `{}` inside a guard of a `match` on it",
                    a.kind == access_kind::move         ? "move"
                    : a.kind == access_kind::borrow_mut ? "mutably borrow"
                                                        : "assign to",
                    root),
        file_id_);
    d.with_label(a.span, std::format("this can change `{}`", root));
    d.with_secondary_label(loan.span, "this is the value being matched");
    d.with_note("the arm's names, and the arms tried when the guard is false, "
                "need the value as the patterns found it");
    d.with_help("only read the value in the guard, and change it in the arm's "
                "body");
    diag_.emit(d);
  }

  /// The method whose call moves the receiver written at `span`, when it is
  /// such a move.
  [[nodiscard]] auto consuming_method_at(source_span span) const
      -> std::optional<std::string> {
    const auto found =
        std::ranges::find(cfg_.consumed_receivers, span,
                          &function_cfg::consumed_receiver::span);
    return found == cfg_.consumed_receivers.end() ? std::nullopt
                                                  : std::optional{found->method};
  }

  auto report_use_after_move(const ownership::local_info &moved, source_span span,
                             source_span moved_at) -> void {
    const auto &name = moved.name;
    const auto type = moved.type;
    auto d = diagnostic(diagnostic_level::error,
                        std::format("use of moved value `{}`", name), file_id_);
    d.with_label(span, std::format("`{}` used here after being moved", name));
    const auto taker = consuming_method_at(moved_at);
    d.with_secondary_label(
        moved_at, taker.has_value()
                      ? std::format("`{}` takes ownership of `{}` here", *taker,
                                    name)
                      : std::format("`{}` moved here", name));
    const auto is_param =
        types_.entry(type).kind == type_kind::type_param_kind;
    d.with_note(
        is_param
            ? std::format("`{0}` is a `{1}`, and a type parameter's values "
                          "move unless it is bounded by `copy`: `{1}` could "
                          "be a type that owns something, such as a `list`",
                          name, types_.display(type))
        : moved.hides_copy
            ? std::format("`{}` is, or holds, a value that its function "
                          "returns as `some`. Such a value moves unless the "
                          "`some` promises `copy`, whatever the type behind "
                          "it is",
                          name)
            : std::string("a value's owner may use it once more before it "
                          "goes out of scope; moving it transfers that "
                          "ownership away, and only `copy` types (the "
                          "scalars, `str`, `&T`, raw pointers and read-only "
                          "views) are copied implicitly"));
    if (std::ranges::find(cfg_.escaping_lambdas, moved_at) !=
        cfg_.escaping_lambdas.end()) {
      d.with_note(std::format(
          "the closure made here outlives `{0}` (it is returned, or stored "
          "somewhere that lives longer), so it takes `{0}` instead of "
          "borrowing it",
          name));
    }
    d.with_note("a move inside a loop, or in only one branch of an `if` or "
                "`match`, still counts: the use is rejected if any path to "
                "it has already moved the value");
    d.with_help(
        taker.has_value()
            ? std::format("`{0}` takes `self` by value, so nothing is left in "
                          "`{1}` after the call. Do what you need with `{1}` "
                          "first, or, if `{0}` only reads or changes the "
                          "value, declare it with `self` or `mut self`",
                          *taker, name)
        : is_param
            ? std::format("borrow it instead with `&{0}` if the callee only "
                          "needs to read it, or add `where {1}: copy` if "
                          "every `{1}` this is used with is a scalar or "
                          "another `copy` type",
                          name, types_.display(type))
        : moved.hides_copy
            ? std::format("borrow it instead with `&{}` if the callee only "
                          "needs to read it, or add `+ copy` to the `some` "
                          "in the function's return type if its values are "
                          "always `copy`",
                          name)
            : std::format("borrow it instead with `&{0}` (or `&mut {0}`) if "
                          "the callee only needs to read or modify it, or "
                          "restructure the code so `{0}` is only used once",
                          name));
    diag_.emit(d);
  }

  auto report_use_after_partial_move(const std::string &name,
                                     const std::string &part, source_span span,
                                     source_span moved_at) -> void {
    auto d = diagnostic(diagnostic_level::error,
                        std::format("use of partly moved value `{}`", name),
                        file_id_);
    d.with_label(span, std::format("`{}` used here after `{}` was moved out "
                                   "of it",
                                   name, part));
    d.with_secondary_label(moved_at, std::format("`{}` moved here", part));
    d.with_note("moving a field out of a value leaves its other fields "
                "usable, but not the value as a whole");
    d.with_help(std::format("give `{0}` a new value (`{0} = ...`) before "
                            "using `{1}` again, or use only its other fields",
                            part, name));
    diag_.emit(d);
  }

  /// A move out of a place the rules forbid moving out of.
  auto report_invalid_move(const invalid_move_event &m) -> void {
    auto message = std::string{};
    auto label = std::string{};
    auto help = std::string{};
    switch (m.reason) {
    case move_block::element:
      if (m.owner == "<for container>") {
        message = "cannot move an element out of the array or slice a loop "
                  "goes over";
        label = "the loop's variable names the element where it is, and does "
                "not own it";
        help = "borrow the element instead of moving it (write `&` before "
               "it), or loop over the array or `list` itself, which gives each "
               "element away";
        break;
      }
      message = std::format("cannot move out of an element of `{}`", m.owner);
      label = std::format("this element is still owned by `{}`", m.owner);
      help = "borrow the element instead of moving it (write `&` before it), "
             "take it out with a method that removes it from the collection, "
             "such as `pop`, or exchange it for another value with "
             "`replace(&mut place, new_value)`";
      break;
    case move_block::pattern_name:
      message = std::format("cannot move out of `{}`", m.place);
      label = std::format("a pattern gave the name `{}` to a value it "
                          "reached through a reference, so `{}` only borrows it",
                          m.owner, m.owner);
      help = "match the value itself, without the reference, to move the part "
             "out of it, or, if its type implements `clone`, make an owned "
             "copy with `.clone()`";
      break;
    case move_block::element_call: {
      const auto named = m.owner == "the collection"
                             ? m.owner
                             : std::format("`{}`", m.owner);
      message = std::format("cannot take an element out of {} with `index_at`",
                            named);
      label = std::format(
          "`index_at` copies the element, and a `{}` is not `copy`", m.place);
      help = std::format(
          "borrow the element with `&{}[i]`, take it out with a method that "
          "removes it from the collection, such as `pop`, or, if its type "
          "implements `clone`, make an owned copy with `.clone()`",
          m.owner == "the collection" ? std::string_view("xs")
                                      : std::string_view(m.owner));
      break;
    }
    case move_block::deref:
      message = std::format("cannot move out of `{}`", m.place);
      // A subject the compiler named (`<param 0>`) has no spelling.
      label = m.owner.starts_with('<')
                  ? std::string("this value is behind a reference, which does "
                                "not own it")
                  : std::format("this value is behind `{}`, which does not "
                                "own it",
                                m.owner);
      help = "borrow the value instead of moving it, or take it with "
             "`replace(&mut place, new_value)`, which leaves a new value "
             "behind";
      break;
    case move_block::through_deref:
      message = std::format("cannot move out of `{}`", m.place);
      label = std::format("this value is reached through `{}`'s `deref()`, "
                          "which only lends it",
                          m.owner);
      help = std::format("borrow it instead with `&{}`, or, if its type "
                         "implements `clone`, make an owned copy with "
                         "`.clone()`",
                         m.place);
      break;
    case move_block::borrowed:
      message = std::format("cannot move out of `{}`", m.place);
      label = m.owner == "self"
                  ? std::string("`self` is only borrowed by this method, so "
                                "its fields stay with the caller")
                  : std::format("`{}` only borrows its value, so its fields "
                                "stay with their owner",
                                m.owner);
      help = std::format("borrow it instead with `&{0}`, or take it with "
                         "`replace(&mut {0}, new_value)`, which leaves a new "
                         "value behind",
                         m.place);
      break;
    case move_block::fill:
      message = std::format("`[v; n]` needs a `copy` value, and `{}` is not "
                            "one",
                            m.owner);
      label = "this value would be duplicated into every element";
      help = "build the elements one at a time instead, for example with a "
             "loop that pushes a fresh value each time";
      break;
    case move_block::overlapping:
      message =
          std::format("cannot move `{}` out of the matched value", m.place);
      label = std::format("`{}` is not `copy`, and a pattern with an `as` "
                          "alias, a `|` that binds names, or an array pattern "
                          "on a list binds only copies",
                          m.place);
      help = "match a borrow of the value instead (`match &value:`), or "
             "bind the parts without the alias";
      break;
    case move_block::guard:
      message = std::format("cannot move `{}` inside a guard", m.place);
      label =
          std::format("the arm takes `{}` only once its guard holds", m.owner);
      help = std::format("borrow it here with `&{}`, or move it in the arm's "
                         "body",
                         m.place);
      break;
    case move_block::own_drop:
      message = std::format("cannot move out of `{}`", m.place);
      label = std::format("`{}` implements `drop`, which needs all of its "
                          "fields when it runs",
                          m.owner);
      help = std::format("borrow the field instead with `&{}`", m.place);
      break;
    case move_block::captured:
      message = std::format("cannot move `{}` out of the closure", m.place);
      label = std::format("`{}` is captured by this closure, which keeps it "
                          "between calls",
                          m.owner);
      help = std::format("borrow it instead with `&{}`, or pass the value to "
                         "the closure as a parameter",
                         m.place);
      break;
    }
    auto d = diagnostic(diagnostic_level::error, message, file_id_);
    d.with_label(m.span, label);
    d.with_note(m.reason == move_block::fill
                    ? "a value that is not `copy` has one owner, so it cannot "
                      "be in several elements at once"
                : m.reason == move_block::guard
                    ? "when a guard is false the arms after it are tried, and "
                      "they need the whole value"
                : m.reason == move_block::captured
                    ? "a closure can be called more than once, and every call "
                      "uses the same captured value, so no call can take it"
                    : "moving it out would give the value two owners, and the "
                      "one it was taken from would still drop it");
    if (const auto taker = consuming_method_at(m.span)) {
      d.with_note(std::format("`{}` takes `self` by value, so calling it moves "
                              "its receiver",
                              *taker));
    }
    d.with_help(help);
    diag_.emit(d);
  }

  /// A write, `&mut`, or move through a `static`.
  auto report_static_write(const static_write_event &w) -> void {
    auto message = std::string{};
    auto label = std::string{};
    auto help = std::string{};
    switch (w.kind) {
    case static_write::assign:
      message = std::format("cannot assign to `{}` — it is a `static`", w.name);
      label = "this changes the static";
      help = std::format("copy it into a local first (`var local = {}`) and "
                         "change the copy",
                         w.name);
      break;
    case static_write::borrow_mut:
      message =
          std::format("cannot borrow `{}` mutably — it is a `static`", w.name);
      label = "this would let the static be changed";
      help = std::format("copy it into a local first (`var local = {}`) and "
                         "borrow the copy, or borrow it with `&` if it is "
                         "only read",
                         w.name);
      break;
    case static_write::receiver:
      message = std::format("cannot call `{}` on `{}` — it is a `static`",
                            w.method, w.name);
      label = std::format("`{}` changes its receiver", w.method);
      help = std::format("copy it into a local first (`var local = {}`) and "
                         "call `{}` on the copy",
                         w.name, w.method);
      break;
    case static_write::move:
      message = std::format(
          "cannot move a value out of `{}` — it is a `static`", w.name);
      label = "this would take the value out of the static";
      help = "borrow it with `&` instead, or make an owned copy with "
             "`.clone()`";
      break;
    }
    auto d = diagnostic(diagnostic_level::error, message, file_id_);
    d.with_label(w.span, label);
    d.with_note("a `static` is computed at compile time and frozen; every "
                "function and every task shares the same value, so it can "
                "never change");
    d.with_help(help);
    diag_.emit(d);
  }

  /// A `&mut` of, or a `mut self` call on, a `let` binding.
  /// A change of a name that holds a copy of a part behind a reference.
  auto report_copied_part_write(const let_write_event &w) -> void {
    auto d = diagnostic(
        diagnostic_level::error,
        w.kind == static_write::receiver
            ? std::format("cannot call `{}` on `{}` — it is a copy", w.method,
                          w.name)
        : w.kind == static_write::borrow_mut
            ? std::format("cannot borrow `{}` mutably — it is a copy", w.name)
            : std::format("cannot assign to `{}` — it is a copy", w.name),
        file_id_);
    d.with_label(w.span, "this would not change the value the pattern matched");
    d.children.push_back(
        diagnostic(diagnostic_level::note,
                   std::format("`{}` is `copy`, so the pattern copies it out "
                               "of the reference",
                               w.name),
                   file_id_)
            .with_label(w.declared, "binding declared here"));
    d.with_help(std::format(
        "To change the value, write to it through the reference, such as "
        "`r.field = v` or `*r = v`. To change the copy, bind it as `mut {}`.",
        w.name));
    diag_.emit(d);
  }

  auto report_let_write(const let_write_event &w) -> void {
    const auto receiver = w.kind == static_write::receiver;
    if (w.copied_part) {
      report_copied_part_write(w);
      return;
    }
    if (w.in_guard) {
      auto d = diagnostic(
          diagnostic_level::error,
          receiver ? std::format("cannot call `{}` on `{}` inside a guard",
                                 w.method, w.name)
                   : std::format("cannot borrow `{}` mutably inside a guard",
                                 w.name),
          file_id_);
      d.with_label(w.span,
                   receiver ? std::format("`{}` changes its receiver", w.method)
                            : std::string("this would let it be changed"));
      d.with_note("when a guard is false the arms after it are tried, and they "
                  "need the value as it was");
      d.with_help(std::format("only read `{}` here, and change it in the arm's "
                              "body",
                              w.name));
      diag_.emit(d);
      return;
    }
    const auto bound = w.below_ref ? std::string_view("bound by a `&` pattern")
                       : w.by_pattern ? std::string_view("bound by a pattern")
                                      : std::string_view("bound with `let`");
    auto d = diagnostic(
        diagnostic_level::error,
        receiver ? std::format("cannot call `{}` on `{}` — it is {}", w.method,
                               w.name, bound)
                 : std::format("cannot borrow `{}` mutably — it is {}", w.name,
                               bound),
        file_id_);
    d.with_label(w.span,
                 receiver ? std::format("`{}` changes its receiver", w.method)
                          : std::string("this would let it be changed"));
    d.children.push_back(
        diagnostic(
            diagnostic_level::note,
            std::format("`{}` is {}, so it cannot change", w.name, bound),
            file_id_)
            .with_label(w.declared, "binding declared here"));
    d.with_help(
        w.below_ref
            ? std::string("A name below a `&` pattern only reads what the "
                          "reference points at. To change the value, bind the "
                          "reference itself, without the `&`.")
        : w.by_pattern
            ? std::format("Bind it as `mut {}` in the pattern to allow "
                          "changing it.",
                          w.name)
            : std::format("Declare `{}` with `var` to allow changing it.",
                          w.name));
    diag_.emit(d);
  }

  /// A change, inside a task block, to a value it only borrows.
  auto report_task_capture_write(const task_capture_write_event &w) -> void {
    auto message = std::string{};
    auto label = std::string{};
    switch (w.kind) {
    case static_write::receiver:
      message = std::format("cannot call `{}` on `{}` inside a task block",
                            w.method, w.name);
      label = std::format("`{}` changes its receiver", w.method);
      break;
    case static_write::borrow_mut:
      message =
          std::format("cannot borrow `{}` mutably inside a task block", w.name);
      label = "this would let the task change it";
      break;
    default:
      message =
          std::format("cannot assign to `{}` inside a task block", w.name);
      label = "this writes to the enclosing function's variable";
      break;
    }
    auto d = diagnostic(diagnostic_level::error, message, file_id_);
    d.with_label(w.span, label);
    d.with_note(std::format(
        "an `async:` or `on(...)` block runs as a task of its own, and it "
        "only borrows `{}` from the enclosing function to read it",
        w.name));
    d.with_help(std::format(
        "Make the new value the block's last expression and assign it after "
        "the task finishes, or borrow it explicitly before the block (`let r "
        "= &mut {}`) and change it through `r`.",
        w.name));
    diag_.emit(d);
  }

  /// A change to something behind a read-only reference, pointer or view.
  auto report_shared_write(const shared_write_event &w) -> void {
    const auto place = w.place.empty() ? std::string("this place")
                                       : std::format("`{}`", w.place);
    auto message = std::string{};
    auto label = std::string{};
    switch (w.kind) {
    case static_write::assign:
      message = std::format("cannot assign to {} — it is behind a `{}`", place,
                            w.through);
      label = std::format("this writes through a read-only {}",
                          w.raw_pointer ? "pointer" : "reference");
      break;
    case static_write::receiver:
      message = std::format("cannot call `{}` on {} — it is behind a `{}`",
                            w.method, place, w.through);
      label = std::format("`{}` changes its receiver", w.method);
      break;
    case static_write::borrow_mut:
    case static_write::move:
      message = std::format("cannot borrow {} mutably — it is behind a `{}`",
                            place, w.through);
      label = "this would let it be changed";
      break;
    }
    auto d = diagnostic(diagnostic_level::error, message, file_id_);
    d.with_label(w.span, label);
    d.with_note(std::format("a `{}` only permits reads", w.through));
    d.with_help(w.raw_pointer
                    ? "To change the value, use a `*mut` pointer instead, for "
                      "example one from `.as_mut_ptr()` rather than "
                      "`.as_ptr()`."
                    : "To change the value, take it by `&mut` (or `*mut`) "
                      "instead, and pass `&mut` where it comes from.");
    diag_.emit(d);
  }

  /// Two borrows made for calls still being evaluated.
  auto report_same_call(const access_event &a, const loan_info &loan,
                        const std::string &root) -> void {
    const auto earlier_mut = loan.is_mut || loan.reserved_mut;
    const auto later_mut = a.kind == access_kind::borrow_mut;
    auto message =
        earlier_mut && later_mut
            ? std::format("cannot borrow `{}` as mutable more than once in the "
                          "same call",
                          root)
            : std::format("cannot borrow `{}` as mutable and immutable at the "
                          "same time",
                          root);
    auto d = diagnostic(diagnostic_level::error, std::move(message), file_id_);
    d.with_label(a.span, std::format("`{}` borrowed as {} here", root,
                                     later_mut ? "mutable" : "immutable"));
    d.with_secondary_label(loan.span,
                           std::format("`{}` already borrowed as {} here", root,
                                       earlier_mut ? "mutable" : "immutable"));
    d.with_note("a borrow made for a call lasts until that call returns — "
                "including while its other arguments, and any calls nested "
                "in them, are evaluated");
    d.with_note("at most one `&mut` borrow of a value may exist at a time, and "
                "a `&mut` borrow cannot coexist with any `&` borrow; any "
                "number of `&` borrows are fine");
    d.with_help(std::format(
        "pass a single borrow of `{0}` to this call, or compute the other "
        "argument into a local first so the two borrows no longer overlap",
        root));
    diag_.emit(d);
  }

  /// A read, write, or move of a value a call in progress has borrowed.
  auto report_access_while_lent(const access_event &a, const loan_info &loan,
                                const std::string &root) -> void {
    const auto *verb = a.kind == access_kind::move   ? "move"
                       : a.kind == access_kind::read ? "use"
                                                     : "assign to";
    auto d = diagnostic(diagnostic_level::error,
                        std::format("cannot {} `{}` while it is {}borrowed",
                                    verb, root, loan.is_mut ? "mutably " : ""),
                        file_id_);
    d.with_label(a.span,
                 std::format("`{}` {} here", root,
                             a.kind == access_kind::move   ? "moved"
                             : a.kind == access_kind::read ? "used"
                                                           : "assigned"));
    d.with_secondary_label(
        loan.span,
        std::format("`{}` is borrowed here, until this call returns", root));
    d.with_note("a borrow made for a call lasts until that call returns, so "
                "the value cannot be moved, replaced, or — while the borrow "
                "is `&mut` — even read in the call's other arguments");
    // A value of a type parameter moves unless a bound says it is `copy`,
    // so `x + x` with only `T: add` lends `x` and moves it at once.
    const auto type = cfg_.locals[a.local].type;
    if (a.kind == access_kind::move && !a.projected &&
        types_.entry(type).kind == type_kind::type_param_kind) {
      d.with_note(std::format(
          "`{0}` is a `{1}`, and a type parameter's values move unless it is "
          "bounded by `copy`: `{1}` could be a type that owns something, such "
          "as a `list`",
          root, types_.display(type)));
      d.with_help(std::format(
          "add `copy` to the bounds of `{0}` (`where {0}: copy`) if every "
          "`{0}` this is used with is a scalar or another `copy` type, or "
          "bound it by `clone` and pass `{1}.clone()`",
          types_.display(type), root));
    } else {
      d.with_help(std::format(
          "compute this argument into a local before the call, so it no "
          "longer overlaps the borrow of `{}`",
          root));
    }
    diag_.emit(d);
  }

  /// A read, write, move, or borrow of a value a live view, closure,
  /// reference, or `for` loop still borrows.
  [[nodiscard]] auto is_crew(type_id type) const -> bool {
    if (types_.is_unknown(type)) {
      return false;
    }
    const auto &e = types_.entry(type);
    return e.kind == type_kind::builtin_generic_kind && e.name == "crew";
  }

  /// The crew ends, which ends its handle, while the list `c.errors()` gave
  /// is still used: each error is a borrow of what its task keeps until then.
  auto report_errors_outlive_crew(const access_event &a, const loan_info &loan,
                                  const std::string &crew) -> void {
    auto d = diagnostic(
        diagnostic_level::error,
        std::format("the errors `{}.errors()` gives are used after the crew "
                    "`{}` ends",
                    crew, crew),
        file_id_);
    d.with_label(loan.span,
                 std::format("these errors borrow from `{}`'s tasks", crew));
    d.with_secondary_label(a.span, std::format("`{}` ends here", crew));
    d.with_note("a crew's tasks keep their results until the crew ends; "
                "`errors()` lends their errors rather than moving them out, "
                "so the list it gives lives only inside the crew's body");
    d.with_help("use the errors inside the crew's body, or return what you "
                "need from them, such as a count or a copy");
    diag_.emit(d);
  }

  /// A write to a part of `root` whose check of an invariant cannot read all
  /// of `root`, because of `why`, which `cause` at `where` explains.
  auto report_unchecked_invariant(const access_event &a,
                                  const std::string &root, source_span where,
                                  const std::string &why,
                                  const std::string &cause,
                                  const std::string &help) -> void {
    const auto type = types_.display(*a.invariant_of);
    auto d = diagnostic(
        diagnostic_level::error,
        std::format("cannot check the invariant of `{}` after this write: {}",
                    type, why),
        file_id_);
    d.with_label(a.span, std::format("this write changes a part of `{}`", root));
    d.with_secondary_label(where, cause);
    d.with_note(std::format(
        "`{}` has an `invariant`, which is checked after each write to a part "
        "of it. The check reads the whole value, so all of it must be there "
        "and free to read",
        type));
    d.with_help(help);
    diag_.emit(d);
  }

  auto report_access_while_held(const access_event &a, const loan_info &loan,
                                local_id holder, const std::string &root)
      -> void {
    const auto &info = cfg_.locals[holder];
    // Only the crew's end moves a crew, and only `c.errors()` gives a value
    // that borrows one beyond a statement.
    if (a.kind == access_kind::move && is_crew(cfg_.locals[loan.root].type)) {
      report_errors_outlive_crew(a, loan, root);
      return;
    }
    const auto description = describe_holder(holder, loan, root);
    const auto is_loop = info.role == local_role::loop_source;
    if (a.invariant_of.has_value()) {
      report_unchecked_invariant(
          a, root, loan.span,
          std::format("{} is {}", description,
                      is_loop ? "still running" : "still in use"),
          std::format("`{}` is borrowed here", root),
          is_loop ? std::string("make this write before or after the loop")
                  : std::string("make this write before that borrow, or after "
                                "its last use"));
      return;
    }
    const auto is_capture = loan.origin == loan_origin::capture;
    const auto *verb = a.kind == access_kind::borrow_shared ||
                               a.kind == access_kind::borrow_mut
                           ? "borrow"
                       : a.kind == access_kind::move ? "move"
                       : a.kind == access_kind::read ? "use"
                                                     : "assign to";
    const auto *still = is_loop                               ? "still running"
                        : info.role == local_role::crew_tasks ? "still running"
                                                              : "still in use";
    auto d = diagnostic(diagnostic_level::error,
                        std::format("cannot {} `{}` while {} is {}", verb, root,
                                    description, still),
                        file_id_);
    switch (a.kind) {
    case access_kind::borrow_shared:
    case access_kind::borrow_mut:
      d.with_label(a.span, std::format("`{}` borrowed as {} here", root,
                                       a.kind == access_kind::borrow_mut
                                           ? "mutable"
                                           : "immutable"));
      break;
    case access_kind::move:
      d.with_label(a.span, std::format("`{}` moved here", root));
      break;
    case access_kind::read:
      d.with_label(a.span, std::format("`{}` read here", root));
      break;
    default:
      d.with_label(a.span, std::format("`{}` assigned here", root));
      break;
    }
    if (info.role == local_role::crew_tasks) {
      d.with_secondary_label(
          loan.span,
          std::format("a task spawned into this crew borrows `{}` here", root));
      d.with_note(std::format(
          "the tasks of a `crew` run side by side until the crew ends, so "
          "`{0}` allows any number of `&{0}` borrows, or one `&mut {0}`, "
          "across all of them — never both, and `{0}` cannot be moved or "
          "assigned while a task holds it",
          root));
      d.with_help(std::format(
          "give each task its own piece of `{0}` (for example a different "
          "slice) or run the tasks one after another",
          root));
      diag_.emit(d);
      return;
    }
    if (is_loop) {
      d.with_secondary_label(
          loan.span,
          std::format("the loop borrows `{}` here, for the whole body", root));
      d.with_note(std::format(
          "a `for` loop over `&{0}`, `&mut {0}`, or a view or iterator of "
          "`{0}` keeps `{0}` borrowed until the loop ends; while it does, "
          "`{0}` allows at most one `&mut` and no `&mut` alongside any `&`, "
          "and cannot be moved or replaced",
          root));
      d.with_help(std::format("collect what the loop needs to change and "
                              "apply it to `{}` after the loop ends",
                              root));
      diag_.emit(d);
      return;
    }
    if (is_assigned_value(info)) {
      d.with_secondary_label(
          loan.span,
          std::format("this value borrows `{}`, and is stored after", root));
      d.with_note(std::format("the value on the right is evaluated first, and "
                              "then the place on the left is reached through "
                              "`{}`",
                              root));
      d.with_help(std::format("make a value on the right that does not borrow "
                              "`{}`, such as an owned copy",
                              root));
      diag_.emit(d);
      return;
    }
    // A closure's borrow can outlive the closure through a value made from
    // it (a call result): name both.
    const auto carried_on = is_capture && !loan.carrier.empty() &&
                            loan.carrier != info.name;
    d.with_secondary_label(
        loan.span,
        carried_on
            ? std::format("the closure `{}` borrows `{}` here, and `{}` keeps "
                          "that borrow and is still used later",
                          loan.carrier, root, info.name)
            : std::format("{} borrows `{}` here, and is still used later",
                          is_capture ? std::format("the closure `{}`", info.name)
                                     : std::format("`{}`", info.name),
                          root));
    if (is_capture && loan.implicit) {
      d.with_note(std::format(
          "a closure that is not `move` borrows each value it uses, for as "
          "long as the closure is live (mutably when its body changes the "
          "value); while it does, `{}` allows at most one `&mut` and no "
          "`&mut` alongside any `&`, exactly like a direct borrow",
          root));
      d.with_help(std::format(
          "finish using the closure before touching `{0}` again, or mark the "
          "lambda `move` so the closure owns `{0}` instead of borrowing it",
          root));
    } else if (is_capture) {
      d.with_note("a `&`/`&mut` entry in a capture list borrows that variable "
                  "for as long as the closure is live; while it is, the "
                  "variable allows at most one `&mut` and no `&mut` alongside "
                  "any `&`, exactly like a direct borrow");
      d.with_help(std::format(
          "finish using the closure before touching `{0}` again, or write "
          "`move [{0}]` so the closure owns a value of its own",
          root));
    } else if (loan.origin == loan_origin::pattern) {
      d.with_note(std::format(
          "a pattern copies a `copy` part and borrows any other part it "
          "reaches through a reference or in a list, so `{0}` borrows `{1}` "
          "for as long as `{0}` is used, and `{1}` cannot be changed or moved "
          "while it does",
          info.name, root));
      d.with_help(std::format("finish using `{0}` before changing `{1}`, or "
                              "make the change through `{0}`",
                              info.name, root));
    } else {
      d.with_note("a view (`slice`/`mut slice`, `cell`/`mut cell`) keeps its "
                  "source borrowed for as long as the view is live; while it "
                  "is, the source allows at most one `&mut` and no `&mut` "
                  "alongside any `&`, and cannot be moved or replaced — and "
                  "while the view is `mut`, not even read directly");
      d.with_note("a value that stores or returns a view — including one built "
                  "by a call — keeps every collection it was traced back to "
                  "borrowed for as long as that value lives");
      d.with_help(std::format(
          "finish using `{0}` before touching `{1}` again, or copy the data "
          "so `{0}` no longer aliases `{1}`",
          info.name, root));
    }
    diag_.emit(d);
  }

  /// What the user calls the storage the handles in `type` share.
  [[nodiscard]] auto cell_noun(type_id type) const -> std::string {
    auto pending = std::vector<type_id>{type};
    while (!pending.empty()) {
      const auto at = pending.back();
      pending.pop_back();
      if (types_.is_unknown(at)) {
        continue;
      }
      const auto &e = types_.entry(at);
      if (e.kind == type_kind::struct_kind && e.module_name == "std.sync") {
        if (e.name.starts_with("mutex")) {
          return "mutex";
        }
        if (e.name == "sender" || e.name == "receiver") {
          return "channel";
        }
        return e.name.starts_with("watch") ? "watch" : "rwlock";
      }
      if (e.result != k_unknown_type) {
        pending.push_back(e.result);
      }
      pending.insert(pending.end(), e.args.rbegin(), e.args.rend());
    }
    return std::format("lock, channel or watch inside the `{}`",
                       types_.display(type));
  }

  /// A borrow stored in a lock, channel or watch that was made before the
  /// borrowed value was declared (ch. 29).
  auto report_late_borrow(const store_event &st, const loan_info &loan,
                          const ownership::local_info &cell, local_id root)
      -> void {
    const auto &borrowed = cfg_.locals[root];
    const auto noun = cell_noun(cell.type);
    const auto temporary = borrowed.role != local_role::binding ||
                           borrowed.name.empty() ||
                           borrowed.name.starts_with('<');
    const auto what = temporary ? std::string("a temporary value")
                                : std::format("`{}`", borrowed.name);
    auto d = diagnostic(
        diagnostic_level::error,
        std::format("cannot store a borrow of {} in {} {} made before it",
                    what, noun == "rwlock" ? "an" : "a", noun),
        file_id_);
    d.with_label(st.span, std::format("this stores a borrow of {}", what));
    if (loan.span.start != st.span.start || loan.span.end != st.span.end) {
      d.with_secondary_label(
          loan.span, temporary
                         ? std::string("the temporary value is borrowed here")
                         : std::format("{} is borrowed here", what));
    }
    d.with_secondary_label(cell.span,
                           std::format("the {} is made here", noun));
    if (!temporary) {
      d.with_secondary_label(
          borrowed.span,
          std::format("`{}` is declared here, after it", borrowed.name));
    }
    d.with_note("a lock, channel or watch keeps what is stored in it for "
                "every handle to it to read, and a value declared later is "
                "dropped earlier, so it may hold borrows only of values "
                "declared before it is made");
    d.with_help(temporary
                    ? std::format("store an owned value instead of a borrow, "
                                  "or keep the value in a local declared "
                                  "before the {}",
                                  noun)
                    : std::format("declare `{}` before the {}, or store an "
                                  "owned value instead of a borrow",
                                  borrowed.name, noun));
    diag_.emit(d);
  }

  /// A local going out of scope while something that borrows it lives on.
  auto report_outlived(const access_event &a, const loan_info &loan,
                       local_id holder, const std::string &root) -> void {
    const auto &info = cfg_.locals[holder];
    auto d = diagnostic(diagnostic_level::error,
                        std::format("`{}` does not live long enough", root),
                        file_id_);
    const auto named = info.role == local_role::binding ||
                       info.role == local_role::loop_source;
    d.with_label(loan.span,
                 named ? std::format("{} borrows `{}` here",
                                     describe_holder(holder, loan, root), root)
                       : std::format("`{}` is borrowed here", root));
    d.with_secondary_label(
        a.span, std::format("`{}` is declared here, and dropped at the end "
                            "of its block",
                            root));
    d.with_note(named ? std::format("`{}` is still used after that block "
                                    "ends, when `{}` no longer exists",
                                    info.name, root)
                      : std::format("the block's value still borrows `{}` "
                                    "after the block ends, when `{}` no "
                                    "longer exists",
                                    root, root));
    d.with_help(std::format("declare `{}` in a scope that lasts as long as "
                            "the borrow, or copy the data out of it",
                            root));
    diag_.emit(d);
  }

  /// Where a temporary is made, and when it ends.
  [[nodiscard]] static auto temporary_end(const ownership::local_info &temporary)
      -> std::string {
    return std::format("the temporary value is created here, and dropped at "
                       "the end of the {}",
                       temporary.ends_with_block ? "block" : "statement");
  }

  /// A borrow of a temporary still in use after the statement that made
  /// the temporary, or the block that holds its `let`, ends.
  auto report_temporary_dropped(const access_event &a, const loan_info &loan,
                                local_id holder) -> void {
    const auto &info = cfg_.locals[holder];
    const auto returned = info.role == local_role::return_slot;
    auto d = diagnostic(diagnostic_level::error,
                        returned ? std::string("cannot return a borrow of a "
                                               "temporary value")
                                 : std::string("temporary value dropped while "
                                               "still borrowed"),
                        file_id_);
    d.with_label(loan.span, "this borrows a temporary value");
    const auto &temporary = cfg_.locals[a.local];
    const auto *const end = temporary.ends_with_block ? "block" : "statement";
    d.with_secondary_label(a.span, temporary_end(temporary));
    if (returned) {
      d.with_note("the returned value still borrows the temporary, which "
                  "no longer exists once the function returns");
    } else if (info.role == local_role::binding) {
      d.with_note(std::format("`{}` still borrows the temporary after the "
                              "{} ends",
                              info.name, end));
    } else {
      d.with_note(
          std::format("the borrow is still in use after the {} ends", end));
    }
    if (temporary.ends_with_block) {
      d.with_help(returned ? "return the value itself instead of a borrow of it"
                           : "store the value in a local with `let` outside "
                             "the block, and borrow the local");
      diag_.emit(d);
      return;
    }
    // A `string` made for one statement and used where a `str` is wanted
    // lends that `str` only until the statement ends (ch. 7).
    if (types_.is_owned_string(temporary.type)) {
      d.with_help("this text is a new `string`, lent here as a `str` "
                  "until the end of the statement. Keep the `string` itself: "
                  "declare it `string` instead of `str`, or store it in a "
                  "local with `let` and borrow the local");
    } else {
      d.with_help("store the value in a local with `let` first, and borrow "
                  "the local: a local lives until the end of its block");
    }
    diag_.emit(d);
  }

  /// A borrow of a task block's own copy of a captured value that is kept
  /// after the task ends: its result, or stored where the task was given.
  auto report_task_copy_borrow(const access_event &a, const loan_info &loan,
                               const std::string &root) -> void {
    auto d = diagnostic(
        diagnostic_level::error,
        std::format("a borrow of `{}` outlives the task that copied it", root),
        file_id_);
    d.with_label(loan.span,
                 std::format("this borrows the task's own copy of `{}`", root));
    d.with_secondary_label(
        a.span, std::format("the copy of `{}` ends with this task", root));
    d.with_note("an `async:` or `on(...)` block copies each `copy` value it "
                "uses from the enclosing function, and borrows or moves any "
                "other");
    d.with_help(std::format("borrow the enclosing function's `{0}` before the "
                            "block (`let r = &{0}`), and use `r` inside it",
                            root));
    diag_.emit(d);
  }

  /// A returned value that borrows one of the function's own locals.
  /// `yielded`: the value is handed out by `yield`, not `return`.
  auto report_returned_borrow(const access_event &a, const loan_info &loan,
                              const std::string &root, bool yielded) -> void {
    const auto is_capture = loan.origin == loan_origin::capture;
    const auto *verb = yielded ? "yield" : "return";
    // A value the closure owns, which its body returns a borrow of.
    if (!is_capture && cfg_.locals[a.local].capture &&
        cfg_.locals[a.local].role == local_role::binding) {
      auto d = diagnostic(
          diagnostic_level::error,
          std::format("cannot {} a borrow of `{}`, which the closure owns",
                      verb, root),
          file_id_);
      d.with_label(loan.span,
                   std::format("`{}` is borrowed here, and the borrow is "
                               "part of the {} value",
                               root, yielded ? "yielded" : "returned"));
      d.with_secondary_label(
          a.span, std::format("this closure owns `{}`: it is moved into the "
                              "closure, which is `move` or outlives `{}`'s "
                              "scope",
                              root, root));
      d.with_note("a closure's result can outlive the closure, which drops "
                  "what it owns when it is dropped, so the result cannot "
                  "borrow what the closure owns");
      d.with_help(std::format(
          "return an owned value instead (a `string` rather than a `str`, a "
          "copy of the elements rather than a view), or keep `{}` in the "
          "enclosing function and let the closure borrow it, with the "
          "closure used only while `{}` is alive",
          root, root));
      diag_.emit(d);
      return;
    }
    auto d = diagnostic(
        diagnostic_level::error,
        is_capture
            ? std::format("cannot {} a closure that borrows `{}`", verb, root)
            : std::format("cannot {} a borrow of the local `{}`", verb, root),
        file_id_);
    d.with_label(loan.span,
                 std::format("`{}` is borrowed here, and the borrow is "
                             "part of the {} value",
                             root, yielded ? "yielded" : "returned"));
    d.with_secondary_label(
        a.span, std::format("`{}` belongs to this function, and is dropped "
                            "when it returns",
                            root));
    d.with_note(yielded
                    ? "a yielded value can be kept after the generator "
                      "resumes or finishes, so it cannot borrow one of the "
                      "generator's locals"
                    : "a returned value outlives every local of the function "
                      "that returns it, so it cannot borrow one of them");
    d.with_help(
        is_capture && loan.implicit
            ? std::format("mark the lambda `move` so the closure owns `{0}` "
                          "instead of borrowing it; a closure without a "
                          "capture list borrows the values it uses unless it "
                          "is `move`",
                          root)
        : is_capture
            ? std::format("capture `{0}` by value — list it without `&` in the "
                          "capture list, or mark the lambda `move` — so the "
                          "closure owns what it uses",
                          root)
        : root == "self"
            ? std::format("return an owned value instead, or write `self: "
                          "&{}`, so that the method borrows the caller's "
                          "value and may return a borrow of it",
                          types_.display(cfg_.locals[a.local].type))
            : std::format("return an owned value instead (copy the elements "
                          "into a new collection), or take `{}` as a `&` "
                          "parameter so the view borrows the caller's data",
                          root));
    diag_.emit(d);
  }
};

} // namespace

auto ownership::check_graph(const function_cfg &cfg,
                            const type_table &types,
                            const type_classes &classes, diagnostic_bag &diag,
                            file_id_type file_id) -> ownership::graph_result {
  return ownership_checker(cfg, types, classes, diag, file_id).run();
}

namespace {

auto state_of(local_id local, const moved_set &maybe, const moved_set &must)
    -> move_state {
  if (!maybe[local].has_value()) {
    return move_state::owned;
  }
  return must[local].has_value() ? move_state::moved : move_state::maybe_moved;
}

/// The topmost field paths below `local` that may have been moved, with
/// whether they surely were.
auto moved_part_states(local_id local, const function_cfg &cfg,
                       const moved_set &maybe, const moved_set &must)
    -> std::vector<moved_part> {
  auto out = std::vector<moved_part>{};
  for (const auto part : moved_parts(local, cfg, maybe)) {
    out.push_back(
        moved_part{.local = part, .state = state_of(part, maybe, must)});
  }
  return out;
}

} // namespace

auto ownership::borrow_ends_of(const function_cfg &cfg,
                               const type_table &types,
                               const type_classes &classes)
    -> std::vector<borrow_end> {
  if (cfg.guards.empty()) {
    return {};
  }
  auto unreported = diagnostic_bag{};
  return ownership_checker(cfg, types, classes, unreported, file_id_type{})
      .borrow_ends();
}

auto ownership::drop_facts_of(const function_cfg &cfg) -> drop_facts {
  auto facts = drop_facts{};
  const auto maybe = compute_moved_facts(cfg);
  const auto must_in = compute_must_moved(cfg, maybe);
  for (std::size_t b = 0; b < cfg.blocks.size(); ++b) {
    if (!maybe.reached[b]) {
      continue;
    }
    auto may = maybe.in[b];
    auto must = must_as_moved_set(must_in[b]);
    for (const auto &e : cfg.blocks[b].events) {
      if (const auto *x = std::get_if<scope_exit_event>(&e)) {
        auto owned = scope_exit_owned{
            .key = x->key, .groups = {}, .temporaries = x->temporaries};
        for (const auto &group : x->groups) {
          auto &kept = owned.groups.emplace_back();
          for (const auto local : group) {
            kept.push_back(owned_local{
                .local = local,
                .state = state_of(local, may, must),
                .moved_parts = moved_part_states(local, cfg, may, must)});
          }
        }
        facts.exits.push_back(std::move(owned));
      } else if (const auto *assign = std::get_if<assign_event>(&e)) {
        auto owned = assign_owned{.key = assign->key,
                                  .local = assign->local,
                                  .state = move_state::owned,
                                  .moved_parts = {}};
        if (assign->local != k_no_local) {
          // The target, or anything it is a field of, may have been moved.
          for (auto at = assign->local; at != k_no_local;
               at = cfg.locals[at].parent) {
            const auto state = state_of(at, may, must);
            if (state == move_state::moved ||
                (state == move_state::maybe_moved &&
                 owned.state == move_state::owned)) {
              owned.state = state;
            }
          }
          owned.moved_parts = moved_part_states(assign->local, cfg, may, must);
        }
        facts.assignments.push_back(std::move(owned));
      }
      if (const auto *a = std::get_if<access_event>(&e)) {
        moved_step(*a, cfg, may);
        moved_step(*a, cfg, must);
      }
    }
  }
  return facts;
}

} // namespace cinder::semantic
