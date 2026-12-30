#include "src/comptime_vm/program.h"

#include <cstdlib>
#include <deque>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_set>
#include <utility>

#include "src/bytecode_compiler/storage_compile.h"
#include "src/core/borrow_ends.h"
#include "src/core/ownership.h"
#include "src/core/verify.h"
#include "src/hir/lower_core.h"
#include "src/hir/traversal.h"
#include "src/intrinsics.h"

namespace cinder::comptime_vm {

namespace {

[[nodiscard]] auto unsupported(std::string message)
    -> std::unexpected<semantic::comptime_failure> {
  return std::unexpected(semantic::comptime_failure{
      .reason = semantic::comptime_failure::kind::unsupported,
      .message = std::move(message),
      .frames = {}});
}

[[nodiscard]] auto key_of(std::string_view module, std::string_view name)
    -> std::string {
  return std::format("{}::{}", module, name);
}

/// `CINDER_COMPTIME_CORE_LOG=<file>` appends one line per function,
/// expression and static built for compile-time code from the core: `ok` or
/// `fail`, what it is, and for a failure why. It is how the core path's
/// coverage is counted across a test run.
auto log_core(std::string_view outcome, std::string_view what,
              std::string_view name, std::string_view why = {}) -> void {
  static const auto *const path = std::getenv("CINDER_COMPTIME_CORE_LOG");
  if (path == nullptr) {
    return;
  }
  auto out = std::ofstream(path, std::ios::app);
  out << outcome << '\t' << what << '\t' << name << '\t' << why << '\n';
}

[[nodiscard]] auto describe(const hir::unsupported &why) -> std::string {
  return std::format("internal compiler error: lowering refused {} at bytes "
                     "{}..{}; this is a bug in the compiler, not in your "
                     "program",
                     why.kind, why.span.start, why.span.end);
}

/// `fn`, emitted by the checker and lowered from the core. The error says
/// why not; `not_ready` is set when the checker could not emit it yet.
struct lower_failure {
  bool not_ready = false;
  std::string message;
};

[[nodiscard]] auto lower_function(semantic::comptime_program &program,
                                  const semantic::comptime_function &fn)
    -> std::expected<hir::ptr<hir::hir_function>, lower_failure> {
  const auto key = key_of(fn.owner_module, fn.hir_name);
  auto emitted = program.emit(fn);
  if (!emitted.has_value()) {
    if (!emitted.error().not_ready) {
      log_core("fail", "function", key, emitted.error().log);
    }
    return std::unexpected(lower_failure{
        .not_ready = emitted.error().not_ready,
        .message = std::move(emitted.error().message)});
  }
  core::settle_escaping_captures(**emitted, program.facts());
  core::check_borrow_ends(**emitted, program.facts(), nullptr);
  auto lowered = hir::lower_core_comptime_function(**emitted, fn.owner_module,
                                                   program.facts());
  if (!lowered.has_value()) {
    log_core("fail", "function", key, "lowering: " + lowered.error().kind);
    return std::unexpected(lower_failure{
        .not_ready = false, .message = describe(lowered.error())});
  }
  log_core("ok", "function", key);
  return std::move(*lowered);
}

/// The reified static `name`, emitted by the checker and lowered from the
/// core.
[[nodiscard]] auto lower_static(semantic::comptime_program &program,
                                const std::string &name)
    -> std::expected<hir::hir_static_global, std::string> {
  auto emitted = program.emit_static(name);
  if (!emitted.has_value()) {
    if (!emitted.error().not_ready) {
      log_core("fail", "static", name, emitted.error().log);
    }
    return std::unexpected(std::move(emitted.error().message));
  }
  auto lowered = hir::lower_core_static(
      **emitted, program.facts(),
      hir::lowering_options{.contract_checks = true, .compile_time = true});
  if (!lowered.has_value()) {
    log_core("fail", "static", name, "lowering: " + lowered.error().kind);
    return std::unexpected(describe(lowered.error()));
  }
  log_core("ok", "static", name);
  return std::move(*lowered);
}

/// The verifier's findings on the core emitted for compile-time code, for
/// the functions in `used`, as one message, or nothing when they are well
/// formed. The whole cache is verified, since a call's rules read the
/// callee's emitted signature.
[[nodiscard]] auto
verify_core(semantic::comptime_program &program,
            const std::unordered_set<std::string> &used,
            const core::module *expression)
    -> std::optional<std::string> {
  auto modules = program.compile_time_modules();
  if (expression != nullptr) {
    modules.push_back(expression);
  }
  const auto violations = core::verify(modules, program.facts());
  auto message = std::string("internal compiler error: the core built for "
                             "compile-time code is not well formed:");
  auto any = false;
  for (const auto &v : violations) {
    const auto key = key_of(v.module, v.function);
    if (!v.function.empty() && !used.contains(key)) {
      continue;
    }
    any = true;
    message += std::format(" [{}] {}.{}: {} (at bytes {}..{});", v.rule,
                           v.module, v.function, v.message, v.span.start,
                           v.span.end);
    log_core("fail", "verify", key, v.rule);
  }
  if (!any) {
    return std::nullopt;
  }
  return message;
}

} // namespace

auto comptime_lowering::from_environment() -> comptime_lowering {
  return comptime_lowering{.verify_core =
                               std::getenv("CINDER_CORE_VERIFY") != nullptr};
}

namespace {

/// A call that cannot run because a function it reaches needs too large a
/// frame: the program's error, reported at the largest value in that frame.
[[nodiscard]] auto too_large(semantic::comptime_program &program,
                             const compiled_program &compiled,
                             const hir::frame_overflow &frame)
    -> std::unexpected<semantic::comptime_failure> {
  auto at = semantic::comptime_failure::frame{
      .function = frame.function.substr(0, frame.function.find('$')),
      .file = std::nullopt,
      .span = frame.largest.empty() ? frame.function_span
                                    : frame.largest.front().span};
  const auto declared =
      frame.function.substr(0, frame.function.find("$closure"));
  if (const auto decl = compiled.functions.find(key_of(frame.module, declared));
      decl != compiled.functions.end()) {
    at.file = program.file_of(*decl->second);
  }
  return std::unexpected(semantic::comptime_failure{
      .reason = semantic::comptime_failure::kind::failed,
      .message = frame.message(),
      .frames = {std::move(at)}});
}

/// Lowers every function `entry` reaches, transitively, and compiles them
/// with it into one module. `entry` is already lowered, named `entry_name`
/// in `entry_module`; `entry_decl` is its declaration, if it has one.
[[nodiscard]] auto
assemble(semantic::comptime_program &program, const std::string &entry_module,
         const std::string &entry_name, const ast::func_decl *entry_decl,
         hir::ptr<hir::hir_function> entry, const comptime_lowering &mode,
         const core::module *expression = nullptr)
    -> std::expected<compiled_program, semantic::comptime_failure> {
  auto result = compiled_program{};
  for (const auto &param : entry->params) {
    result.param_types.push_back(param.type);
  }
  result.return_type = entry->return_type;
  if (entry_decl != nullptr) {
    result.functions.emplace(key_of(entry_module, entry_name), entry_decl);
  }
  // Lowered functions grouped by module, the entry's module first: the
  // bytecode compiler names the entry module's functions bare and every
  // other module's `module::name`, which is how lowered calls name them.
  auto module_order = std::vector<std::string>{entry_module};
  auto by_module = std::map<std::string, hir::ptr_vec<hir::hir_function>>{};
  // Functions a lowered body names but that could not be made ready, with
  // why — reported only if compiling then finds a call to one.
  auto skipped = std::map<std::string, std::string>{};
  auto queued =
      std::unordered_set<std::string>{key_of(entry_module, entry_name)};
  auto pending = std::deque<semantic::comptime_function>{};

  // Every reified `static let` the lowered code reads, built once before the
  // call runs (`bytecode_module::static_initializers`). Its value can call a
  // `from_array` constructor, which is lowered like any other function.
  auto globals = std::vector<hir::hir_static_global>{};
  auto global_names = std::unordered_set<std::string>{};
  auto global_failure = std::optional<std::string>{};
  std::function<void(const std::string &)> add_global;
  // Every name lowered code refers to that is not one of its own locals is
  // a function in its module or the one it names. A local happens to be
  // looked up too; it finds nothing, or a function nothing calls.
  const auto enqueue_calls = [&](hir::hir_node &root,
                                 const std::string &module_name) -> void {
    hir::walk(root, [&](hir::hir_node &node) -> void {
      if (node.kind == hir::hir_node_kind::hir_global_ref) {
        add_global(static_cast<const hir::hir_global_ref &>(node).name);
        return;
      }
      if (node.kind != hir::hir_node_kind::hir_local_ref) {
        return;
      }
      const auto &ref = static_cast<const hir::hir_local_ref &>(node);
      if (ref.name.empty()) {
        return;
      }
      const auto &module = ref.owner_module.value_or(module_name);
      if (mode.verify_core) {
        program.emit_intrinsic(module, ref.name);
      }
      if (is_known_intrinsic(ref.name)) {
        return;
      }
      if (!queued.insert(key_of(module, ref.name)).second) {
        return;
      }
      if (auto callee = program.find_function(module, ref.name)) {
        pending.push_back(std::move(*callee));
      }
    });
  };
  add_global = [&](const std::string &name) -> void {
    if (!global_names.insert(name).second) {
      return;
    }
    auto lowered = lower_static(program, name);
    if (!lowered.has_value()) {
      global_failure = lowered.error();
      return;
    }
    enqueue_calls(*lowered->value, entry_module);
    globals.push_back(std::move(*lowered));
  };

  enqueue_calls(*entry->body, entry_module);
  by_module[entry_module].push_back(std::move(entry));
  while (!pending.empty()) {
    const auto fn = std::move(pending.front());
    pending.pop_front();
    if (fn.decl == nullptr || fn.decl->modifiers.is_intrinsic ||
        fn.decl == entry_decl) {
      continue;
    }
    const auto key = key_of(fn.owner_module, fn.hir_name);
    auto lowered = lower_function(program, fn);
    if (!lowered.has_value()) {
      skipped.emplace(key, std::move(lowered.error().message));
      continue;
    }
    auto &function = **lowered;
    function.name = fn.hir_name;
    result.functions.emplace(key, fn.decl);
    enqueue_calls(*function.body, fn.owner_module);
    if (!by_module.contains(fn.owner_module)) {
      module_order.push_back(fn.owner_module);
    }
    by_module[fn.owner_module].push_back(std::move(*lowered));
  }

  if (global_failure.has_value()) {
    return unsupported(*global_failure);
  }
  if (mode.verify_core) {
    auto used = std::unordered_set<std::string>{};
    for (const auto &[key, decl] : result.functions) {
      used.insert(key);
    }
    used.insert(key_of(entry_module, entry_name));
    if (auto broken = verify_core(program, used, expression)) {
      return unsupported(std::move(*broken));
    }
  }
  auto modules = hir::ptr_vec<hir::hir_module>{};
  auto seen_modules = std::unordered_set<std::string>{};
  for (const auto &name : module_order) {
    if (!seen_modules.insert(name).second) {
      continue;
    }
    auto found = by_module.find(name);
    auto functions = found != by_module.end()
                         ? std::move(found->second)
                         : hir::ptr_vec<hir::hir_function>{};
    modules.push_back(
        hir::make<hir::hir_module>(source_span{}, name, std::move(functions)));
  }
  modules.front()->statics = std::move(globals);
  auto module_pointers = std::vector<const hir::hir_module *>{};
  for (const auto &module : modules) {
    module_pointers.push_back(module.get());
  }
  // The same storage form the driver runs (spec/value-semantics.md): values
  // are inline bytes, and the compiler runs the bytecode built from it.
  auto storage =
      hir::prepare_storage_program(module_pointers, program.facts());
  if (!storage.has_value() && !storage.error().frames.empty()) {
    return too_large(program, result, storage.error().frames.front());
  }
  if (!storage.has_value()) {
    auto message = storage.error().message;
    for (const auto &[name, why] : skipped) {
      message += std::format("; `{}` could not be prepared: {}", name, why);
    }
    return unsupported(std::move(message));
  }
  auto compiled = bytecode_compiler::compile_storage_module(
      std::span<const hir::storage_module *const>((*storage)->modules),
      *(*storage)->env);
  if (!compiled.has_value()) {
    // A call of a function that was left out: what kept it out is the reason.
    if (!skipped.empty() && compiled.error().message.contains(
                                "is not a function of this program")) {
      const auto &[name, why] = *skipped.begin();
      return unsupported(std::format("`{}` cannot run yet: {}", name, why));
    }
    return unsupported(std::move(compiled.error().message));
  }
  result.module = std::move(*compiled);
  result.storage = std::move(*storage);
  result.lowered = std::move(modules);
  auto found_entry = false;
  for (std::size_t i = 0; i < result.module.functions.size(); ++i) {
    if (result.module.functions[i].name == entry_name) {
      result.entry_index = static_cast<std::uint16_t>(i);
      found_entry = true;
      break;
    }
  }
  if (!found_entry) {
    return unsupported(std::format("`{}` was not compiled", entry_name));
  }
  return result;
}

} // namespace

auto compile_program(semantic::comptime_program &program,
                     const semantic::comptime_function &entry,
                     const comptime_lowering &mode)
    -> std::expected<compiled_program, semantic::comptime_failure> {
  if (entry.decl == nullptr) {
    return unsupported("the called function has no declaration");
  }
  program.refresh_shapes();
  auto lowered = lower_function(program, entry);
  if (!lowered.has_value()) {
    return unsupported(
        lowered.error().not_ready
            ? std::format("`{}` cannot run on the VM: {}", entry.hir_name,
                          lowered.error().message)
            : std::format("`{}` cannot be lowered: {}", entry.hir_name,
                          lowered.error().message));
  }
  return assemble(program, entry.owner_module, entry.hir_name, entry.decl,
                  std::move(*lowered), mode);
}

auto compile_expression(semantic::comptime_program &program,
                        const semantic::comptime_expression &expr,
                        const comptime_lowering &mode)
    -> std::expected<compiled_program, semantic::comptime_failure> {
  if (expr.expr == nullptr) {
    return unsupported("there is no expression");
  }
  program.refresh_shapes();
  const auto name = std::string(k_expression_function);
  const auto key = key_of(expr.owner_module, name);
  auto built = program.emit_expression(expr, name);
  if (!built.has_value()) {
    if (built.error().not_ready) {
      return unsupported(built.error().message);
    }
    log_core("fail", "expression", key, built.error().log);
    return unsupported(built.error().message);
  }
  core::settle_escaping_captures(**built, program.facts());
  core::check_borrow_ends(**built, program.facts(), nullptr);
  auto lowered = hir::lower_core_comptime_function(**built, expr.owner_module,
                                                   program.facts());
  if (!lowered.has_value()) {
    log_core("fail", "expression", key, "lowering: " + lowered.error().kind);
    return unsupported(describe(lowered.error()));
  }
  log_core("ok", "expression", key);
  // The expression's function is not kept by the checker, so it is verified
  // from here.
  auto expression = core::module{.name = expr.owner_module,
                                 .file_id = std::nullopt,
                                 .functions = {},
                                 .statics = {},
                                 .intrinsics = {}};
  expression.functions.push_back(std::move(*built));
  return assemble(program, expr.owner_module, name, nullptr,
                  std::move(*lowered), mode, &expression);
}

} // namespace cinder::comptime_vm
