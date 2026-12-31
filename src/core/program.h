#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "src/core/nodes.h"
#include "src/core/unbuilt.h"
#include "src/parser/diagnostic.h"
#include "src/parser/source_location.h"

/// The typed core of a whole program, as the checker emits it.
namespace cinder::core {

/// What the checker never settled, when that is what stopped the emitter.
enum class unsettled_part : std::uint8_t {
  none,
  /// The type of an expression or a binding.
  type,
  /// What a function without a declared return type returns.
  result,
  /// Which branch a `static if` takes.
  branch,
  /// A value compile-time code reads and only the running program has.
  run_time_value,
  /// A default value that needs itself: a call in it leaves it out again.
  endless_default,
};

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
  /// The feature the program uses that the compiler does not build yet.
  std::optional<unbuilt> feature;
  /// The user hears that this cannot be told, with `detail` as the label.
  /// With neither this nor `feature`, the gap is the compiler's own, and the
  /// user sees `construct` and `detail` as an internal failure.
  unsettled_part unsettled = unsettled_part::none;
  /// The function is a generic template.
  bool in_template = false;
  /// The template is checked in each of its instances and not once
  /// (`failure::per_instance`). Any other template that is not built would
  /// have escaped the ownership check, so its gap is reported.
  bool per_instance = false;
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
  /// from the compile-time cache, the rest are emitted at the end. With
  /// `held_errors`, also each compile-time expression one of them is about.
  /// Only the ownership check reads them; lowering never does.
  std::vector<ptr<module>> compile_time_modules;
  /// The default bodies of traits, with `self` a type parameter. Only the
  /// ownership check reads them: what runs is each impl's copy.
  std::vector<ptr<module>> trait_default_modules;
  /// Why a default body could not be built.
  std::vector<emission_gap> trait_default_gaps;
  /// Why a `static def` could not be built. Not reported: one the emitter
  /// cannot build never ran at compile time either.
  std::vector<emission_gap> compile_time_gaps;
  /// Compile-time code the VM could not prepare, when nothing the checker
  /// reported explains it. The ownership check reports these unless it finds
  /// the mistake that does.
  std::vector<diagnostic> held_errors;
  /// The functions the ownership check met only by their signature: each
  /// was called but not built, so its calls use the summary its signature
  /// allows (`check_ownership`), by declared name, sorted.
  std::vector<std::string> signature_summaries;
};

} // namespace cinder::core
