#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "src/core/facts.h"
#include "src/hir/ids.h"
#include "src/semantic/ownership_cfg.h"

namespace cinder::hir {

/// A field path moved out of a value that is otherwise dropped. With a
/// `flag`, it was moved on some paths only, and is dropped with the value
/// when that drop flag says it is still there; without one, it was moved on
/// every path and is never dropped with the value.
struct moved_path {
  std::vector<std::string> path;
  std::optional<std::size_t> flag;
};

/// One local binding that needs a drop call inserted where it goes out of
/// scope — by the key of the core node that declares it (not
/// `semantic::symbol_id`: the schedule is computed before lowering mints its
/// own per-function symbol ids) and type (the key into
/// `core::program_facts::drop_plans`, which says what calling drop actually
/// looks like). `name` is only the spelling, for the reference the drop call
/// is made on.
struct pending_drop {
  /// What declares the binding: a `let` or `var`, a pattern binding, a
  /// parameter, the `let` of a loop's `<for iterator>`, ...
  /// (`semantic::ownership::local_info::node`).
  node_key node = node_key::none;
  std::string name;
  semantic::type_id type = 0;
  /// Set when the binding was moved on some paths to this exit only: the
  /// drop runs when this drop flag is still set.
  std::optional<std::size_t> flag;
  /// Field paths (`{"output"}`, `{"a", "b"}`) that may have been moved out
  /// of the binding: those fields are not dropped with it (or only under
  /// their flag), and every other droppable field still is (ch. 14, Moving
  /// out of places).
  std::vector<moved_path> moved_paths;
};

/// The old value an assignment overwrites. It is dropped first when
/// `drop_old`, under every flag in `when` (the target and anything it is a
/// field of that may have been moved), less the `moved_paths`. After the
/// write, the drop flags in `sets` — the target's and those of the fields
/// below it — say it holds a value again.
struct assignment_drop {
  bool drop_old = false;
  std::vector<std::size_t> when;
  std::vector<moved_path> moved_paths;
  std::vector<std::size_t> sets;
};

/// Where every synthesized drop call in one function/lambda body belongs,
/// computed once (`compute_drop_schedule`) before `lowerer` walks the same
/// tree for real.
///
/// `exits` is keyed by the core node lowering has in hand where it emits the
/// drops: the block whose scope closes normally, the function
/// (`core::function::key`) for its parameters' scope, or the `return`,
/// `break` or `continue` that leaves early. Each entry lists the bindings
/// still owned there, in the order they drop: innermost scope first, each
/// scope in reverse declaration order. A jump's entry has the temporaries of
/// the statements it leaves too, ahead of the scope they are in.
///
/// A value moved on some paths to a drop and not on others has a run-time
/// drop flag (ch. 17, When drops run), numbered `0..flag_count`. Lowering
/// declares it set where the binding is made (`binding_flags`, keyed by the
/// binding's `let`, pattern binding or parameter), clears it where an
/// expression moves the value
/// (`move_clears`, keyed by that expression), and sets it again where an
/// assignment fills it (`assignment_drop::sets`).
struct drop_schedule {
  std::unordered_map<node_key, std::vector<pending_drop>> exits;
  /// Keyed by the `core::assign`.
  std::unordered_map<node_key, assignment_drop> assignments;
  std::unordered_map<node_key, std::vector<std::size_t>> binding_flags;
  std::unordered_map<node_key, std::vector<std::size_t>> move_clears;
  std::size_t flag_count = 0;
  /// The nodes that declare a `whole` local (`local_info::node`).
  std::unordered_set<node_key> owned_bindings;
  /// The `match` arm, `let` and `if let`/`while let` patterns whose bindings
  /// overlap, so the arm owns the whole subject as a `<subject>` local.
  std::unordered_set<node_key> owning_subjects;
  /// `function_cfg::leftover_drops`, `unmatched_drops` and `lent_subjects`.
  std::unordered_set<node_key> leftover_drops;
  std::unordered_set<node_key> unmatched_drops;
  std::unordered_set<node_key> lent_subjects;
  /// The temporaries each statement or full expression still owns at its end,
  /// by its key, in the order they drop. The ones an early exit leaves alive
  /// are in `exits` with the bindings.
  std::unordered_map<node_key, std::vector<pending_drop>> temporary_exits;
  /// `function_cfg::temporaries` and `unnamed_temporary`.
  std::unordered_set<node_key> temporaries;
  std::optional<source_span> unnamed_temporary;
  /// `function_cfg::owned_captures`: what each lambda's drop glue drops.
  std::unordered_map<node_key,
                     std::vector<semantic::ownership::owned_capture>>
      owned_captures;
  /// `function_cfg::task_captures`: what each `async:` or `on(...)` block's
  /// task captures, and which captures it owns.
  std::unordered_map<node_key,
                     std::vector<semantic::ownership::task_capture>>
      task_captures;
};

/// Computes the drop schedule for one function body, including every lambda
/// and task body nested inside it (each is lowered inline, as part of its
/// enclosing function), from that function's ownership graphs
/// (`core::ownership_graphs`). What is still owned at each exit comes from
/// the ownership checker's move passes (`semantic::ownership::drop_facts_of`)
/// over the same graphs, so a value only lent to a `&`/`&mut` parameter is
/// still dropped, one moved on every path is not, and one moved on some
/// paths is dropped under a drop flag. A pattern binding has no place to set
/// a flag, so one moved on some paths only leaks on the others.
[[nodiscard]] auto compute_drop_schedule(
    const std::vector<semantic::ownership::function_cfg> &graphs,
    const core::program_facts &program) -> drop_schedule;

} // namespace cinder::hir
