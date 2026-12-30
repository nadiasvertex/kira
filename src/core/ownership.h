#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <unordered_map>
#include <vector>

#include "src/semantic/emit.h"
#include "src/core/facts.h"
#include "src/core/nodes.h"
#include "src/parser/diagnostic.h"
#include "src/semantic/ownership_cfg.h"

/// The ownership graph, built from the typed core (ch. 14, ch. 15, ch. 17;
/// `spec/unified-checker-plan.md`, phase 7).
///
/// One `function_cfg` is built per core function and per lambda or task body
/// in it. Places are the core's places: a loan is rooted at the deepest
/// field path of the place it borrows (`p.a.b`, stopping at a `deref`, an
/// element or a variant payload), so borrows of different fields of one
/// local do not conflict. A `self` parameter is a reference: moving a part
/// that is not `copy` out of it is rejected, in every method, generated or
/// written. The ownership checker (`semantic::ownership`) runs its dataflow
/// over these graphs, and drop scheduling (`hir::compute_drop_schedule`)
/// reads the same graphs.
namespace cinder::core {

/// The points of one function where an invariant can be checked after a borrow
/// has ended (`check_borrow_ends`), as the graphs' events number them.
struct check_points {
  struct point {
    enum class where : std::uint8_t {
      before, ///< Before statement `at` of `in`; null for the end of the
              ///< statements, before the block's result.
      result, ///< After the result of `in`.
      returned, ///< After the value of the `return` `at`, a statement of `in`.
    };
    const block *in = nullptr;
    const stmt *at = nullptr;
    where form = where::before;
  };
  std::vector<point> points;
  /// For each `borrow_guard::pointer`, by its id, where its pointer is
  /// declared: `before` a statement around the borrow.
  std::map<std::uint32_t, point> holders;
};

/// What building one function's graphs reads and records beyond the core:
/// the summaries of the functions it calls, and what it finds.
struct graph_context {
  /// The inferred summaries (`semantic::ownership::function_summary`); a
  /// call to a function without one uses the summary its signature allows.
  const semantic::ownership::summary_table *summaries = nullptr;
  /// The functions whose inferred summaries the graphs read.
  std::set<const ast::func_decl *> consulted;
  /// Every lambda built, by its `closure_key`, and every task block's body,
  /// by its `key`.
  std::unordered_map<node_key, const lambda *> lambdas;
  /// Called with a callee before its summary is read, so the fixed point
  /// can infer callees before their callers.
  std::function<void(const ast::func_decl *)> ensure;
  /// Where to add each callee whose calls use the summary its signature
  /// allows because it was not built (a template the emitter could not
  /// build, say); null to not record them.
  std::set<const ast::func_decl *> *signature_summaries = nullptr;
  /// The types asked about so far, and whether dropping a value of each may
  /// read through a borrow it holds.
  std::unordered_map<type_id, bool> drop_reads{};
  /// The body is a trait's own default body. Each impl's copy is checked on
  /// its own, so this reports only what is wrong whatever the impl does: a
  /// call through a bound is taken to store nothing.
  bool trait_default = false;
  /// Set to have the graphs say where borrows with a `borrow_guard` end.
  check_points *ends = nullptr;
};

/// The graphs of `fn`: its body first, then one per lambda or task body
/// written in it. Calls use the summaries `context` holds; without one,
/// each call uses the summary its callee's signature allows.
[[nodiscard]] auto ownership_graphs(const function &fn,
                                    const program_facts &facts,
                                    graph_context *context = nullptr)
    -> std::vector<semantic::ownership::function_cfg>;

/// Moves what the escaping closures of `fn` would borrow (ch. 16), for a
/// function that compile-time code runs before `check_ownership` has seen the
/// program. A call is taken to do what its callee's signature allows, since
/// the callee may not be built yet.
auto settle_escaping_captures(function &fn, const program_facts &facts) -> void;

/// Checks every function of `program` the ownership rules apply to: each
/// template and ordinary function once, and generated impls (a `deriving`
/// clause, an item splice) as well. Modules whose file id is at or past
/// `skip_from_fileid` are skipped, as are files that already have errors. A
/// file that gets an error here is marked in `file_has_errors`.
///
/// First each function's summary is inferred, to a fixed point over the
/// whole program (skipped modules included, since their functions are
/// called). Then a closure found to escape has its borrow-or-move captures
/// changed to moves in `program`, which lowering reads (ch. 16). The
/// summaries are returned, keyed by declaration, for the module metadata.
auto check_ownership(emitted_program &program, const program_facts &facts,
                     diagnostic_bag &diag, std::vector<bool> &file_has_errors,
                     unsigned skip_from_fileid)
    -> semantic::ownership::summary_table;

} // namespace cinder::core
