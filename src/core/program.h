#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "src/core/nodes.h"
#include "src/parser/source_location.h"

/// The typed core of a whole program, as the checker emits it.
namespace cinder::core {

/// A function the emitter could not build.
struct emission_gap {
  std::string module;
  std::string function;
  /// The file `span` is in. None for a functor instance's function, whose
  /// module has no file of its own.
  std::optional<file_id_type> file_id;
  source_span span;
  /// What stopped it: an AST node kind such as "crew_expr", or
  /// "missing record: <table>" when the checker left no decision.
  std::string construct;
  std::string detail;
  /// `detail` is the message the user sees: the program uses a feature the
  /// compiler does not build yet. Otherwise the gap is the compiler's own,
  /// and the user sees `construct` and `detail` as an internal failure.
  bool feature = false;
  /// Nothing the checker read says what the type at `span` is, and no error
  /// was reported for it.
  bool unsettled = false;
  /// The function is a generic template.
  bool in_template = false;
  /// What was left out: a function, a static's value, or an `intrinsic
  /// def`'s signature (which lowering does not need).
  enum class item_kind : std::uint8_t { function, static_global, intrinsic };
  item_kind item = item_kind::function;
};

/// How the program will be compiled, where that changes the core.
struct emit_options {
  /// Whether contracts and type invariants are checked at run time. Without
  /// them the core has no `contract_check`, and none of the `let return` and
  /// `let self` bindings the checks read.
  bool contract_checks = true;
  /// The code runs only on the compile-time VM. Then a quote, a fragment
  /// builder and a read of a `static`'s syntax become `host_call`s, and the
  /// function is marked `function::compile_time`; without it they are gaps,
  /// since run-time code cannot build syntax.
  bool compile_time = false;
};

/// The core of a whole program, as the checker emits it at the end of
/// checking.
struct emitted_program {
  /// One core module per module the session lowers: each file's module, its
  /// inline submodules, and each functor instantiation. A module holds the
  /// functions HIR lowering would lower, plus generic templates.
  std::vector<ptr<module>> modules;
  std::vector<emission_gap> gaps;
  /// The module-level `static def`s (and their instances) the compile-time
  /// VM runs, one module per module that declares any: those that ran come
  /// from the compile-time cache, the rest are emitted at the end. Only the
  /// ownership check reads them; lowering never does.
  std::vector<ptr<module>> compile_time_modules;
  /// Why a `static def` could not be built. Not reported: one the emitter
  /// cannot build never ran at compile time either.
  std::vector<emission_gap> compile_time_gaps;
  /// The functions the ownership check met only by their signature: each
  /// was called but not built, so its calls use the summary its signature
  /// allows (`check_ownership`), by declared name, sorted.
  std::vector<std::string> signature_summaries;
};

} // namespace cinder::core
