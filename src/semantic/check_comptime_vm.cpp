#include "checker.h"
#include "src/core/buildable.h"
#include "src/core/print.h"
#include "src/parser/ast_traversal.h"
#include "src/semantic/emit_builder.h"

#include <cstdlib>
#include <tuple>
#include <print>
#include <utility>

// Compile-time code on the VM: the checker emits the core of each function
// compile-time code runs, from its records as they are when the function is
// needed, and keeps it (the compile-time cache). The emitter reads the live
// tables; each type it reads is settled then (`live_source`), and a type
// still open makes the function not ready yet. Run-time emission at the end
// of checking emits run-time code again; only the module-level `static def`s
// the VM ran are taken from the cache, for the ownership check.

namespace cinder::semantic {
namespace detail {

namespace {

/// Records `index`'s reverse in `names`, keeping the first name a
/// declaration was indexed under.
auto index_names(
    const std::unordered_map<
        std::string, std::unordered_map<std::string, const ast::func_decl *>>
        &index,
    std::unordered_map<const ast::func_decl *,
                       std::pair<std::string, std::string>> &names) -> void {
  for (const auto &[module, functions] : index) {
    for (const auto &[name, decl] : functions) {
      names.emplace(decl, std::pair{module, name});
    }
  }
}

} // namespace

/// The comptime program the VM backend talks to: a thin layer over the
/// checker's compile-time emission (`emit_for_comptime` and its
/// neighbours).
class checker::vm_program final : public comptime_program {
public:
  explicit vm_program(checker &owner) : owner_(owner) {}

  [[nodiscard]] auto facts() -> core::program_facts override {
    return owner_.comptime_facts();
  }

  auto refresh_shapes() -> void override {
    owner_.add_aggregate_shapes(owner_.comptime_.shapes,
                                /*settled_only=*/true);
  }

  [[nodiscard]] auto emit(const comptime_function &fn)
      -> std::expected<core::function *, comptime_emit_failure>
      override {
    return owner_.emit_for_comptime(fn);
  }

  [[nodiscard]] auto emit_expression(const comptime_expression &expr,
                                     std::string name)
      -> std::expected<core::ptr<core::function>, comptime_emit_failure>
      override {
    return owner_.emit_expression_for_comptime(expr, std::move(name));
  }

  [[nodiscard]] auto emit_static(std::string_view name)
      -> std::expected<const core::static_global *, comptime_emit_failure>
      override {
    return owner_.emit_static_for_comptime(name);
  }

  auto emit_intrinsic(std::string_view module, std::string_view name)
      -> void override {
    owner_.emit_intrinsic_for_comptime(module, name);
  }

  [[nodiscard]] auto compile_time_modules()
      -> std::vector<const core::module *> override {
    auto out = std::vector<const core::module *>{};
    for (const auto &[name, module] : owner_.comptime_.modules) {
      out.push_back(&module);
    }
    return out;
  }

  [[nodiscard]] auto find_function(std::string_view owner_module,
                                   std::string_view hir_name)
      -> std::optional<comptime_function> override {
    return owner_.find_lowered_function(owner_module, hir_name);
  }

  [[nodiscard]] auto host_call(std::string_view operation, const void *subject,
                               std::span<const comptime::value> args,
                               source_span span)
      -> std::expected<comptime::value, std::string> override {
    auto &fragments = owner_.comptime_eval_.fragments();
    auto built = std::expected<comptime::value, comptime::fragment_error>{};
    if (operation == "static" && subject != nullptr) {
      const auto found = owner_.cache_.static_binding_values_.find(
          static_cast<const ast::static_decl *>(subject));
      if (found == owner_.cache_.static_binding_values_.end() ||
          !found->second.has_value()) {
        return std::unexpected(std::string("the static has no value"));
      }
      return *found->second;
    }
    if (operation == "quote" && subject != nullptr) {
      built =
          fragments.quote(*static_cast<const ast::quote_expr *>(subject), args);
    } else if (operation.starts_with("expr.")) {
      const auto spans = std::vector<source_span>(args.size(), span);
      built = fragments.build(operation.substr(5), args, spans, span);
    } else {
      return std::unexpected(
          std::format("`{}` is not a compile-time operation", operation));
    }
    if (!built.has_value()) {
      return std::unexpected(std::move(built.error().message));
    }
    return *std::move(built);
  }

  [[nodiscard]] auto file_of(const ast::func_decl &fn)
      -> std::optional<file_id_type> override {
    if (const auto owner = owner_.function_owner(fn); owner.has_value()) {
      return owner->second;
    }
    return std::nullopt;
  }

  [[nodiscard]] auto struct_fields(type_id id)
      -> std::optional<std::vector<std::pair<std::string, type_id>>> override {
    const auto entry = owner_.session_.types_.entry(id); // copy: may intern
    const auto *fields = owner_.struct_fields_of(entry);
    if (fields == nullptr) {
      return std::nullopt;
    }
    auto result = std::vector<std::pair<std::string, type_id>>{};
    for (const auto &field : *fields) {
      const auto type = owner_.struct_field_type(entry, field.name);
      if (!type.has_value()) {
        return std::nullopt;
      }
      result.emplace_back(field.name, owner_.lowering_type(*type));
    }
    return result;
  }

  [[nodiscard]] auto variant_payload(type_id id, std::string_view variant)
      -> std::optional<std::vector<type_id>> override {
    const auto entry = owner_.session_.types_.entry(id); // copy: may intern
    if (entry.kind == type_kind::builtin_generic_kind) {
      if (entry.name == "option" && entry.args.size() == 1) {
        if (variant == "some") {
          return std::vector<type_id>{entry.args[0]};
        }
        if (variant == "none") {
          return std::vector<type_id>{};
        }
      }
      if (entry.name == "result" && entry.args.size() == 2) {
        if (variant == "ok") {
          return std::vector<type_id>{entry.args[0]};
        }
        if (variant == "err") {
          return std::vector<type_id>{entry.args[1]};
        }
      }
      return std::nullopt;
    }
    const auto *found = owner_.find_variant(entry, variant);
    if (found == nullptr) {
      return std::nullopt;
    }
    auto payload = owner_.variant_payload_types(entry, *found);
    for (auto &type : payload) {
      type = owner_.lowering_type(type);
    }
    return payload;
  }

private:
  checker &owner_;
};

checker::~checker() = default;

namespace {

/// The outcome of a run whose code could not be prepared, because of
/// `message`.
[[nodiscard]] auto not_prepared(std::string message, bool errors_reported)
    -> comptime::evaluator::vm_call_outcome {
  using outcome = comptime::evaluator::vm_call_outcome;
  const auto internal = message.contains("internal compiler error");
  return outcome{.outcome = outcome::kind::not_run,
                 .message = std::move(message),
                 .already_reported = errors_reported,
                 .held = internal};
}

} // namespace

auto checker::set_comptime_backend(comptime_backend *backend) -> void {
  comptime_backend_ = backend;
  if (backend == nullptr) {
    comptime_eval_.set_vm_call({});
    comptime_eval_.set_vm_eval({});
    return;
  }
  if (vm_program_ == nullptr) {
    vm_program_ = std::make_unique<vm_program>(*this);
  }
  comptime_eval_.set_vm_call(
      [this](const ast::func_decl &fn, std::span<const comptime::value> args,
             std::span<const std::pair<std::string, comptime::value>> type_args)
          -> comptime::evaluator::vm_call_outcome {
        return run_comptime_call_on_vm(fn, args, type_args);
      });
  comptime_eval_.set_vm_eval(
      [this](const ast::expr &expr) -> comptime::evaluator::vm_call_outcome {
        return run_comptime_expr_on_vm(expr);
      });
}

auto checker::comptime_instance(
    const ast::func_decl &fn,
    std::span<const std::pair<std::string, comptime::value>> type_args)
    -> const ast::func_decl * {
  // Named the way `find_or_check_generic_instance` names it: the template's
  // name and one `$<type>` per type parameter, in declaration order.
  auto name = fn.name;
  auto solution = generic_solution{};
  for (const auto &param : fn.type_params) {
    const auto bound =
        std::ranges::find_if(type_args, [&](const auto &arg) -> bool {
          return arg.first == param.name;
        });
    if (param.is_value_param || bound == type_args.end() ||
        bound->second.kind != comptime::value_kind::type_value ||
        bound->second.checked_type == k_unknown_type) {
      return nullptr;
    }
    const auto type = settle(bound->second.checked_type);
    name += "$" + mangle_type_for_instance(type);
    solution.type_slots.emplace(param.name, type);
  }
  const auto found = session_.hk_instance_cache_.find(
      instance_key(fn, name, solution, /*fixed_type_params=*/nullptr,
                   k_unknown_type, /*param_types=*/nullptr));
  return found != session_.hk_instance_cache_.end() ? found->second : nullptr;
}

auto checker::run_comptime_call_on_vm(
    const ast::func_decl &template_fn, std::span<const comptime::value> args,
    std::span<const std::pair<std::string, comptime::value>> type_args)
    -> comptime::evaluator::vm_call_outcome {
  using outcome = comptime::evaluator::vm_call_outcome;
  if (const auto reason = comptime_unavailable()) {
    return outcome{.outcome = outcome::kind::not_run, .message = *reason};
  }
  const auto *instance = type_args.empty()
                             ? &template_fn
                             : comptime_instance(template_fn, type_args);
  if (instance == nullptr) {
    return outcome{.outcome = outcome::kind::not_run,
                   .message = "no instance was made for its type arguments"};
  }
  const auto &fn = *instance;
  if (instances_.queued_template(fn) != nullptr) {
    make_instance_now(fn);
  }
  refresh_function_index();
  const auto named = comptime_.names_by_decl.find(&fn);
  if (named == comptime_.names_by_decl.end()) {
    return outcome{.outcome = outcome::kind::not_run,
                   .message = "it is not a function the compiler can lower"};
  }
  // Copied: running the call can grow the index, which rebuilds it.
  const auto callee = comptime_function{.decl = &fn,
                                        .owner_module = named->second.first,
                                        .hir_name = named->second.second};
  auto result = comptime_backend_->call(*vm_program_, callee, args);
  // `CINDER_COMPTIME_TRACE` lists each call and whether the VM ran it.
  static const auto trace = std::getenv("CINDER_COMPTIME_TRACE") != nullptr;
  if (trace) {
    std::println(stderr, "comptime vm: `{}`: {}", callee.hir_name,
                 result.has_value() ? std::string("ran")
                 : result.error().reason == comptime_failure::kind::unsupported
                     ? "not run: " + result.error().message
                     : "failed: " + result.error().message);
  }
  if (result.has_value()) {
    return outcome{.outcome = outcome::kind::returned,
                   .result = *std::move(result)};
  }
  if (result.error().reason == comptime_failure::kind::unsupported) {
    return not_prepared(std::move(result.error().message), diag_.has_errors());
  }
  return outcome{.outcome = outcome::kind::failed,
                 .result = {},
                 .message = std::move(result.error().message),
                 .notes = vm_failure_notes(result.error())};
}

auto checker::comptime_unavailable() const -> std::optional<std::string> {
  if (comptime_backend_ == nullptr) {
    return "no compile-time backend is installed";
  }
  if (!bodies_phase_) {
    return "compile-time code runs only once every declaration is known";
  }
  return std::nullopt;
}

auto checker::vm_failure_notes(const comptime_failure &failure)
    -> std::vector<diagnostic> {
  auto notes = std::vector<diagnostic>{};
  auto first = true;
  for (const auto &frame : failure.frames) {
    if (!frame.file.has_value() || frame.span.empty()) {
      continue;
    }
    notes.push_back(
        diagnostic(diagnostic_level::note,
                   first
                       ? std::format("it failed here, in `{}`", frame.function)
                       : std::format("called from `{}`", frame.function),
                   *frame.file)
            .with_label(frame.span, first ? "failed here" : "called here"));
    first = false;
  }
  return notes;
}

auto checker::run_comptime_expr_on_vm(const ast::expr &expr)
    -> comptime::evaluator::vm_call_outcome {
  using outcome = comptime::evaluator::vm_call_outcome;
  if (const auto reason = comptime_unavailable()) {
    return outcome{.outcome = outcome::kind::not_run, .message = *reason};
  }
  if (file_.module_ == nullptr) {
    return outcome{.outcome = outcome::kind::not_run,
                   .message = "it is outside any module"};
  }
  // The bindings the expression reads that only the evaluator has a value
  // for — a `static for` loop variable, a compile-time `let` — become its
  // parameters. A binding it has none for is known only when the program
  // runs, so the expression cannot run now.
  auto request = comptime_expression{.expr = &expr,
                                     .owner_module = file_.module_->module_name,
                                     .file = file_.file_id_,
                                     .captures = {}};
  auto args = std::vector<comptime::value>{};
  auto seen = std::unordered_set<std::string>{};
  auto blocked = std::optional<std::string>{};
  // `at_type` is the binding's type as the expression reads it.
  const auto read = [&](const std::string &name, type_id at_type) -> void {
    if (blocked.has_value() || !seen.insert(name).second) {
      return;
    }
    if (const auto *held = comptime_eval_.local_value(name)) {
      // A type parameter is a type, not a value; lowering reads the types
      // it names from the records.
      if (held->kind == comptime::value_kind::type_value) {
        return;
      }
      const auto type = lowering_type(at_type);
      if (session_.types_.is_unknown(type)) {
        blocked = std::format("the type of `{}` is not known", name);
        return;
      }
      request.captures.emplace_back(name, type);
      args.push_back(*held);
      return;
    }
    if (find_value_in_scopes(name).binding != nullptr) {
      blocked = std::format("`{}` is known only when the program runs", name);
    }
  };
  ast::walk(expr, [&](const ast::node &node) -> bool {
    switch (node.kind) {
    case ast::node_kind::quote_expr:
      return false;
    case ast::node_kind::ident_expr: {
      const auto found = session_.node_types_.find(&node);
      read(ast::cast<const ast::ident_expr>(node).name,
           found == session_.node_types_.end() ? k_unknown_type
                                               : found->second);
      break;
    }
    case ast::node_kind::module_path_expr: {
      // A value-rooted path (`f.name`) records each segment's type, its
      // root's first.
      const auto &path = ast::cast<const ast::module_path_expr>(node);
      const auto found = session_.value_path_types_.find(&path);
      if (!path.segments.empty() && found != session_.value_path_types_.end() &&
          !found->second.empty()) {
        read(path.segments.front(), found->second.front());
      }
      break;
    }
    default:
      break;
    }
    return true;
  });
  static const auto trace = std::getenv("CINDER_COMPTIME_TRACE") != nullptr;
  if (blocked.has_value()) {
    if (trace) {
      std::println(stderr, "comptime vm: expression at {}: not run: {}",
                   expr.span.start, *blocked);
    }
    return outcome{.outcome = outcome::kind::not_run, .message = *blocked};
  }
  auto result = comptime_backend_->evaluate(*vm_program_, request, args);
  if (trace) {
    for (const auto &[name, type] : request.captures) {
      std::println(stderr, "comptime vm: expression at {} reads `{}`: {}",
                   expr.span.start, name, session_.types_.spelling(type));
    }
    std::println(stderr, "comptime vm: expression at {}: {}", expr.span.start,
                 result.has_value() ? std::string("ran")
                 : result.error().reason == comptime_failure::kind::unsupported
                     ? "not run: " + result.error().message
                     : "failed: " + result.error().message);
  }
  if (result.has_value()) {
    return outcome{.outcome = outcome::kind::returned,
                   .result = *std::move(result)};
  }
  if (result.error().reason == comptime_failure::kind::unsupported) {
    auto unprepared =
        not_prepared(std::move(result.error().message), diag_.has_errors());
    if (unprepared.held) {
      hold_expression(request);
    }
    return unprepared;
  }
  // An expression that is one call fails as that call.
  auto what = std::string("compile-time evaluation");
  if (const auto *call = ast::as<const ast::call_expr>(&expr);
      call != nullptr && call->callee != nullptr) {
    const auto *brackets = ast::as<const ast::index_expr>(call->callee.get());
    const auto &callee =
        brackets != nullptr ? *brackets->object : *call->callee;
    auto name = std::string{};
    if (const auto *ident = ast::as<const ast::ident_expr>(&callee)) {
      name = ident->name;
    } else if (const auto *field = ast::as<const ast::field_expr>(&callee)) {
      name = field->field_name;
    } else if (const auto *path = ast::as<const ast::module_path_expr>(&callee);
               path != nullptr && !path->segments.empty()) {
      name = path->segments.back();
    }
    if (!name.empty()) {
      what = std::format("compile-time call to `{}`", name);
    }
  }
  return outcome{.outcome = outcome::kind::failed,
                 .result = {},
                 .message =
                     std::format("{} failed: {}", what, result.error().message),
                 .notes = vm_failure_notes(result.error())};
}

namespace {

/// What the user sees when the emitter refuses a construct: the message of a
/// feature the compiler does not build yet, or an internal failure.
[[nodiscard]] auto describe_failure(const core::failure &why) -> std::string {
  if (why.feature.has_value()) {
    return std::format("{} is not supported yet",
                       core::describe(*why.feature).what);
  }
  if (why.unsettled != core::unsettled_part::none) {
    return why.detail;
  }
  return std::format("internal compiler error: the core could not be built "
                     "for {} ({}) at bytes {}..{}; this is a bug in the "
                     "compiler, not in your program",
                     why.construct, why.detail, why.span.start, why.span.end);
}

[[nodiscard]] auto refused(const core::failure &why)
    -> std::unexpected<comptime_emit_failure> {
  return std::unexpected(comptime_emit_failure{
      .not_ready = false,
      .message = describe_failure(why),
      .log = std::format("{}\t{}\t{}", why.construct, why.detail,
                         why.span.start)});
}

[[nodiscard]] auto not_ready(std::string why)
    -> std::unexpected<comptime_emit_failure> {
  return std::unexpected(comptime_emit_failure{
      .not_ready = true, .message = std::move(why), .log = {}});
}

/// The refusal of a function that uses a feature the later stages do not
/// build, if it uses one.
[[nodiscard]] auto unbuilt_in(const core::function &made,
                              const core::program_facts &facts)
    -> std::optional<comptime_emit_failure> {
  const auto found = core::find_unbuilt(made, facts);
  if (found.empty()) {
    return std::nullopt;
  }
  const auto &first = found.front();
  return comptime_emit_failure{
      .not_ready = false,
      .message = std::format("{} is not supported yet",
                             core::describe(*first.feature).what),
      .log = std::format("{}\t{}\t{}", first.construct, first.detail,
                         first.span.start)};
}

/// How compile-time code is emitted.
const auto k_compile_time =
    core::emit_options{.contract_checks = true, .compile_time = true};

} // namespace

auto checker::lowering_type(type_id id) -> type_id {
  return session_.types_.erase_refinements(reveal(settle(id)));
}

auto checker::comptime_type(type_id id) -> type_id {
  const auto settled = lowering_type(id);
  if (comptime_.problem.has_value() || comptime_.signature_depth > 0) {
    return settled;
  }
  // Open types say the function is not finished: a leaf nothing has solved
  // yet, or a type parameter of a template. The emitter would read either as
  // a concrete type and get it wrong, so the function is refused instead.
  auto seen = std::unordered_set<type_id>{};
  auto pending = std::vector<type_id>{settled};
  while (!pending.empty()) {
    const auto current = pending.back();
    pending.pop_back();
    if (!seen.insert(current).second) {
      continue;
    }
    // Dropping a value of it would do without an impl still to be read.
    need_late_impls(current, standard_trait("drop"));
    const auto &entry = session_.types_.entry(current);
    switch (entry.kind) {
    case type_kind::type_var_kind:
      comptime_.problem = std::format("the type `{}` is not settled yet",
                                      session_.types_.display(settled));
      return settled;
    case type_kind::type_param_kind:
    case type_kind::param_app_kind:
    case type_kind::ctor_ref_kind:
    case type_kind::symbolic_value_kind:
      comptime_.problem = std::format("the type `{}` is generic",
                                      session_.types_.display(settled));
      return settled;
    default:
      break;
    }
    for (const auto arg : entry.args) {
      pending.push_back(arg);
    }
    pending.push_back(entry.result);
  }
  return settled;
}

auto checker::live_source(bool compile_time) -> core::emit_source {
  auto source = live_source(compile_time,
                            emit_tables{.shapes = comptime_.shapes,
                                        .open_shapes = comptime_.open_shapes,
                                        .classes = comptime_.classes,
                                        .fmt_types = comptime_.fmt_types});
  // Settling a type can intern it for the first time (`opt[int32]` from
  // `opt[?a]`), after `refresh_comptime_facts` classified the table and
  // the shapes were added, so both are answered as the emitter meets them.
  source.copy_type = [this](type_id id, std::span<const type_id> here)
      -> bool { return copies(id, here); };
  source.settle_template_type = [this](type_id id) -> type_id {
    return lowering_type(id);
  };
  source.add_shapes = [this]() -> void {
    add_aggregate_shapes(comptime_.shapes, /*settled_only=*/true);
  };
  return source;
}

auto checker::copies(type_id id, std::span<const type_id> here) -> bool {
  // The code emitted is not always the code being checked, whose facts are
  // in scope.
  auto known = scoped_type_facts{};
  for (const auto param : here) {
    known.emplace_back(param, type_facts{.copies = true});
  }
  auto outer = std::exchange(scoped_facts_, std::move(known));
  auto outer_domains = std::exchange(scoped_domains_, {});
  const auto copied = value_is_copy(id);
  scoped_facts_ = std::move(outer);
  scoped_domains_ = std::move(outer_domains);
  return copied;
}

auto checker::hides_copy(type_id id) -> bool {
  const auto settled = settle(id);
  return mentions_existential(settled) && copies(lowering_type(settled), {}) &&
         !copies(settled, {});
}

auto checker::live_source(bool compile_time, const emit_tables &tables)
    -> core::emit_source {
  auto settle_type = std::function<type_id(type_id)>{};
  auto need_signature = std::function<void(const ast::func_decl &)>{};
  auto signature_done = std::function<void()>{};
  if (compile_time) {
    settle_type = [this](type_id id) -> type_id { return comptime_type(id); };
    // A callee's signature records are written when its item is checked,
    // which file order may not have reached yet, and a generic instance a
    // call named is made at the end of the file.
    need_signature = [this](const ast::func_decl &decl) -> void {
      ++comptime_.signature_depth;
      const auto checked = decl.return_type != nullptr
                               ? session_.node_types_.contains(
                                     decl.return_type.get())
                               : inferred_returns_.contains(&decl);
      if (!checked) {
        check_item_for_comptime(decl);
      }
      if (instances_.queued_template(decl) != nullptr) {
        make_instance_now(decl);
      }
    };
    signature_done = [this]() -> void { --comptime_.signature_depth; };
  } else {
    settle_type = [this](type_id id) -> type_id { return lowering_type(id); };
  }
  return core::emit_source{
      .types = session_.types_,
      .function_name = [this](const ast::func_decl &decl,
                              std::string_view owner_module,
                              std::string written) -> std::string {
        return function_name(decl, owner_module, std::move(written));
      },
      .shapes = tables.shapes,
      .open_shapes = tables.open_shapes,
      .node_types = session_.node_types_,
      .call_argument_mappings = session_.call_argument_mappings_,
      .resolved_callees = session_.resolved_callees_,
      .for_iterator_dispatches = session_.for_iterator_dispatches_,
      .comprehension_iterator_dispatches =
          session_.comprehension_iterator_dispatches_,
      .inferred_return_types = inferred_returns_,
      .spliced_fragments = session_.spliced_fragments_,
      .static_global_refs = session_.static_global_refs_,
      .static_part_paths = session_.static_part_paths_,
      .static_refs = session_.static_refs_,
      .immutable_pattern_bindings = session_.immutable_pattern_bindings_,
      .pattern_names = session_.pattern_names_,
      .value_path_types = session_.value_path_types_,
      .places = session_.places_,
      .trait_method_signatures = trait_method_signatures_,
      .struct_pattern_field_types = session_.struct_pattern_field_types_,
      .struct_literal_field_types = session_.struct_literal_field_types_,
      .struct_literal_field_expected = session_.struct_literal_field_expected_,
      .resolved_fn_values = session_.resolved_fn_values_,
      .operator_dispatches = session_.operator_dispatches_,
      .compound_dispatches = session_.compound_dispatches_,
      .ord_dispatch_result_types = session_.ord_dispatch_result_types_,
      .array_literal_conversions = session_.array_literal_conversions_,
      .interp_dispatches = session_.interp_dispatches_,
      .task_types = session_.task_types_,
      .type_param_reflections = session_.type_param_reflections_,
      .reflection_folds = session_.reflection_folds_,
      .type_queries = session_.type_queries_,
      .comprehension_dispatches = session_.comprehension_dispatches_,
      .runtime_fill_dispatches = session_.runtime_fill_dispatches_,
      .crew_error_dispatches = session_.crew_error_dispatches_,
      .crew_error_task_types = session_.crew_error_task_types_,
      .static_for_elements = cache_.static_for_elements_,
      .static_for_dispatches = cache_.static_for_dispatches_,
      .static_for_iterations = cache_.static_for_iterations_,
      .try_conversions = session_.try_conversions_,
      .try_conversion_types = session_.try_conversion_types_,
      .fmt_types = tables.fmt_types,
      .synthesized_trait_defaults = session_.synthesized_trait_defaults_,
      .const_generic_instances = session_.const_generic_instances_,
      .symbolic_instances = symbolic_instances_,
      .is_open_param_template = [this](const ast::func_decl &decl) -> bool {
        const auto found = open_param_decls_.find(&decl);
        return found != open_param_decls_.end() && found->second;
      },
      .has_unsaid_call = [this](const ast::func_decl &decl) -> bool {
        return has_unsaid_call(decl);
      },
      .comptime_only_functions = session_.comptime_only_functions_,
      .functor_instances = functor_.functor_instance_decls_,
      .synthesized_item_splices = session_.synthesized_item_splices_,
      .static_values = session_.static_values_,
      .folded_comptime_calls = session_.folded_comptime_calls_,
      .layout_queries = session_.layout_queries_,
      .ptr_casts = session_.ptr_casts_,
      .slice_from_raw_parts_calls = session_.slice_from_raw_parts_calls_,
      .unused_receiver_calls = session_.unused_receiver_calls_,
      .stack_buffers = session_.stack_buffers_,
      .static_global_defs = session_.static_global_defs_,
      .static_if_taken_branch = session_.static_if_taken_branch_,
      .static_if_arms = static_if_arms_,
      .unreadable_static_refs = session_.unreadable_static_refs_,
      .static_fragment_refs = session_.static_fragment_refs_,
      .static_global_owners = session_.static_global_owners_,
      .proven_in_bounds = session_.proven_in_bounds_,
      .elided_contracts = session_.elided_contracts_,
      .conversions = session_.conversions_,
      .shorthand_conversions = session_.shorthand_conversions_,
      .lendings = session_.lendings_,
      .generic_lambda_instances = generic_lambda_instances_,
      .generic_lambda_refs = generic_lambda_refs_,
      .generic_lambda_uses = generic_lambda_uses_,
      .function_lambdas = function_lambdas_,
      .implicit_signatures = implicit_signatures_,
      .instance_templates = instance_templates_,
      .instance_generic_args = instance_generic_args_,
      .classes = tables.classes,
      .declared_bounds = declared_bounds_,
      .declared_domains = [this]() -> std::vector<core::generic_domain> {
        auto out = std::vector<core::generic_domain>{};
        for (const auto &[param, facts] : declared_facts_) {
          if (facts.domain.has_value()) {
            out.push_back(core::generic_domain{.param = param,
                                               .members = *facts.domain});
          }
        }
        return out;
      },
      .settle_type = std::move(settle_type),
      .need_signature = std::move(need_signature),
      .signature_done = std::move(signature_done),
      .copy_type = {},
      .hides_copy = [this](type_id id) -> bool { return hides_copy(id); },
      .add_shapes = {}};
}

auto checker::prepare_for_comptime(const ast::func_decl &decl)
    -> std::expected<void, std::string> {
  if (decl.has_error) {
    return std::unexpected(std::string("its declaration has an error"));
  }
  if (bodies_in_progress_.contains(&decl)) {
    return std::unexpected(
        std::string("its own body needs the value being worked out here"));
  }
  if (decl.modifiers.is_intrinsic) {
    // The backends implement an intrinsic by name; its signature is read
    // where a call names it.
    return {};
  }
  const auto is_instance = std::ranges::any_of(
      session_.const_generic_instances_,
      [&decl](const auto &instance) -> bool { return instance.decl == &decl; });
  if (!decl.type_params.empty() && !is_instance) {
    return std::unexpected(std::string("it is a generic template"));
  }
  if (open_param_decls_.contains(&decl) && open_param_decls_.at(&decl)) {
    return std::unexpected(
        std::string("it is generic over its unannotated parameters"));
  }
  // A body the checker has not reached has no records at all. Its return
  // type is recorded on entry to `check_function`, so that is the sign.
  const auto checked = [&] -> bool {
    return decl.return_type != nullptr
               ? session_.node_types_.contains(decl.return_type.get())
               : inferred_returns_.contains(&decl);
  };
  if (!checked()) {
    check_item_for_comptime(decl);
  }
  if (!checked()) {
    return std::unexpected(std::string("its body has not been checked yet"));
  }
  settle_for_comptime(decl);
  if (report_early_read(decl)) {
    return std::unexpected(
        std::string("it reads a value that is still being worked out"));
  }
  return {};
}

namespace {

/// Saves the emission state an emission running inside another (checking an
/// item early can run compile-time code) must not share with it.
class emission_frame {
public:
  emission_frame(std::optional<std::string> &problem, int &depth)
      : problem_(problem), depth_(depth),
        saved_problem_(std::exchange(problem, std::nullopt)),
        saved_depth_(std::exchange(depth, 0)) {}
  emission_frame(const emission_frame &) = delete;
  auto operator=(const emission_frame &) -> emission_frame & = delete;
  emission_frame(emission_frame &&) = delete;
  auto operator=(emission_frame &&) -> emission_frame & = delete;
  ~emission_frame() {
    problem_ = std::move(saved_problem_);
    depth_ = saved_depth_;
  }

  /// Why the emission cannot go ahead, if a type it read is open.
  [[nodiscard]] auto problem() const -> const std::optional<std::string> & {
    return problem_;
  }

private:
  std::optional<std::string> &problem_;
  int &depth_;
  std::optional<std::string> saved_problem_;
  int saved_depth_;
};

} // namespace

auto checker::emit_for_comptime(const comptime_function &fn)
    -> std::expected<core::function *, comptime_emit_failure> {
  if (fn.decl == nullptr) {
    return not_ready("the called function has no declaration");
  }
  if (const auto found = comptime_.functions.find(fn.decl);
      found != comptime_.functions.end()) {
    return found->second;
  }
  if (auto ready = prepare_for_comptime(*fn.decl); !ready.has_value()) {
    return not_ready(std::move(ready.error()));
  }
  // Preparing can emit this function, through compile-time code it ran.
  if (const auto found = comptime_.functions.find(fn.decl);
      found != comptime_.functions.end()) {
    return found->second;
  }
  refresh_comptime_facts();
  add_aggregate_shapes(comptime_.shapes, /*settled_only=*/true);
  const auto frame = emission_frame(comptime_.problem, comptime_.signature_depth);
  const auto source = live_source(/*compile_time=*/true);
  const auto no_templates = core::template_table{};
  auto built = core::build_function(source, no_templates, *fn.decl,
                                    fn.hir_name, fn.owner_module, {}, {},
                                    k_compile_time);
  if (frame.problem().has_value()) {
    return not_ready(*frame.problem());
  }
  if (!built.has_value()) {
    return refused(built.error());
  }
  // The VM lowers it next, with the drop plans and classes of the types
  // emitting it interned.
  refresh_comptime_facts();
  if (auto missing = unbuilt_in(**built, comptime_facts())) {
    return std::unexpected(std::move(*missing));
  }
  auto &module = comptime_.modules[fn.owner_module];
  module.name = fn.owner_module;
  auto *made = built->get();
  module.functions.push_back(std::move(*built));
  comptime_.functions.emplace(fn.decl, made);
  return made;
}

auto checker::emit_expression_for_comptime(const comptime_expression &expr,
                                           std::string name)
    -> std::expected<core::ptr<core::function>, comptime_emit_failure> {
  if (expr.expr == nullptr) {
    return not_ready("there is no expression");
  }
  settle_for_comptime(*expr.expr);
  if (report_early_read(*expr.expr)) {
    return not_ready("it reads a value that is still being worked out");
  }
  refresh_comptime_facts();
  add_aggregate_shapes(comptime_.shapes, /*settled_only=*/true);
  const auto frame = emission_frame(comptime_.problem, comptime_.signature_depth);
  const auto source = live_source(/*compile_time=*/true);
  auto captures = std::vector<core::expression_capture>{};
  captures.reserve(expr.captures.size());
  for (const auto &[capture, type] : expr.captures) {
    captures.push_back(core::expression_capture{.name = capture, .type = type});
  }
  auto built = core::build_expression_function(source, *expr.expr,
                                               captures, std::move(name),
                                               expr.owner_module);
  if (frame.problem().has_value()) {
    return not_ready(*frame.problem());
  }
  if (!built.has_value()) {
    return refused(built.error());
  }
  refresh_comptime_facts();
  if (auto missing = unbuilt_in(**built, comptime_facts())) {
    return std::unexpected(std::move(*missing));
  }
  return std::move(*built);
}

auto checker::hold_expression(const comptime_expression &expr) -> void {
  auto built = emit_expression_for_comptime(expr, "<compile-time>");
  if (!built.has_value()) {
    return;
  }
  auto held = std::make_unique<core::module>();
  held->name = expr.owner_module;
  held->file_id = expr.file;
  held->functions.push_back(*std::move(built));
  comptime_.held_expressions.push_back(std::move(held));
}

auto checker::emit_static_for_comptime(std::string_view name)
    -> std::expected<const core::static_global *, comptime_emit_failure> {
  for (const auto &[module_name, module] : comptime_.modules) {
    for (const auto &global : module.statics) {
      if (global.name == name) {
        return &global;
      }
    }
  }
  const ast::static_decl *decl = nullptr;
  for (const auto &[candidate, def] : session_.static_global_defs_) {
    if (def.name == name) {
      decl = candidate;
      break;
    }
  }
  if (decl == nullptr) {
    return not_ready(std::format("the static `{}` has no value", name));
  }
  refresh_comptime_facts();
  const auto frame = emission_frame(comptime_.problem, comptime_.signature_depth);
  const auto source = live_source(/*compile_time=*/true);
  auto def = session_.static_global_defs_.at(decl);
  source.settle_in_place(def);
  comptime_.static_globals.insert_or_assign(decl, def);
  const auto owner = session_.static_global_owners_.find(def.name);
  auto module_name = owner != session_.static_global_owners_.end()
                         ? owner->second
                         : std::string{};
  auto init = core::build_static_value(
      source, def, module_name, {},
      core::emit_options{.contract_checks = true, .compile_time = true});
  if (!init.has_value()) {
    return refused(init.error());
  }
  refresh_comptime_facts();
  auto &module = comptime_.modules[module_name];
  module.name = module_name;
  const auto type = (*init)->return_type;
  module.statics.push_back(core::static_global{.name = def.name,
                                               .module = module_name,
                                               .type = type,
                                               .init = std::move(*init)});
  return &module.statics.back();
}

auto checker::emit_intrinsic_for_comptime(std::string_view module,
                                          std::string_view name) -> void {
  if (comptime_.intrinsics.contains(std::string(name))) {
    return;
  }
  const auto found = find_lowered_function(module, name);
  if (!found.has_value() || found->decl == nullptr ||
      !found->decl->modifiers.is_intrinsic) {
    return;
  }
  comptime_.intrinsics.insert(std::string(name));
  // Its own parameters only: an `intrinsic def` in a generic block is
  // declared with the block's too, which the declaration alone does not
  // name.
  auto params = std::vector<type_id>{};
  for (const auto &param : found->decl->type_params) {
    if (!param.name.empty()) {
      params.push_back(session_.types_.type_param(
          param.name, param.higher_kinded_arity, &param));
    }
  }
  const auto generic = !params.empty();
  const auto source = live_source(/*compile_time=*/false);
  auto signature =
      core::build_intrinsic_signature(source, *found->decl, std::move(params));
  if (!signature.has_value()) {
    return;
  }
  auto &into = comptime_.modules[std::string(module)];
  into.name = std::string(module);
  into.intrinsics.push_back(core::intrinsic_decl{
      .name = std::string(name), .signature = *signature, .generic = generic});
}

auto checker::refresh_comptime_facts() -> void {
  comptime_.classes.copy_type_params = everywhere_copied();
  // The bound table, when an impl was added since it was built (a splice
  // or a `deriving` clause adds one while compile-time code runs).
  auto impl_count = std::size_t{0};
  for (const auto &[module_name, members] : index_.modules) {
    impl_count += members.impls.size();
  }
  if (impl_count != comptime_.bound_table_impls) {
    const auto surveying = std::exchange(cache_.surveying_types_, true);
    const auto missing_before = cache_.missing_constants_;
    comptime_.bounds = build_bound_table();
    // Built again if it holds a value that is still being worked out
    // (`type item = array[int32, n()]`, asked for while `n()` runs).
    comptime_.bound_table_impls = cache_.missing_constants_ == missing_before
                                      ? impl_count
                                      : static_cast<std::size_t>(-1);
    cache_.surveying_types_ = surveying;
  }
  if (comptime_.derived_type_count == session_.types_.count()) {
    return;
  }
  const auto surveying = std::exchange(cache_.surveying_types_, true);
  const auto missing_before = cache_.missing_constants_;
  // Computing these interns types, so loop until the table stops growing.
  while (comptime_.derived_type_count != session_.types_.count()) {
    const auto first = comptime_.derived_type_count;
    resolve_members_from(first);
    // Drop plans for the types interned since last time, so compile-time
    // code drops what it owns exactly as the same code does at run time.
    resolve_drop_plans_from(first);
    for (std::size_t raw = 0; raw < session_.types_.count(); ++raw) {
      const auto id = static_cast<type_id>(raw);
      if (comptime_.drop_plans.contains(id)) {
        continue;
      }
      if (const auto plan = session_.drop_plans_.find(id);
          plan != session_.drop_plans_.end()) {
        comptime_.drop_plans.emplace(id, plan->second);
        continue;
      }
      auto scratch = std::unordered_set<type_id>{};
      if (session_.types_.entry(id).kind == type_kind::fn_kind &&
          !mentions_type_var(id, scratch)) {
        comptime_.drop_plans.emplace(
            id, drop_plan{.closure_glue = session_.closure_glue_type_});
      }
    }
    comptime_.fmt_types = resolve_fmt_runtime_types();
    comptime_.derived_type_count = session_.types_.count();
    const auto count = session_.types_.count();
    comptime_.classes.borrow_bearing_types =
        compute_borrow_bearing_types(count);
    comptime_.classes.own_borrow_bearing_types =
        compute_borrow_bearing_types(count, /*params_bear=*/false);
    comptime_.classes.mut_bearing_types = compute_borrow_bearing_types(
        count, /*params_bear=*/true, /*mutable_only=*/true);
    // `pointee_types`, `owned_components` and `cell_types` are left empty: only the
    // ownership check reads them, and it reads them conservatively when a
    // type is missing. Computing them on every refresh costs more than the
    // rest of the refresh.
    comptime_.classes.classified_types = count;
    comptime_.classes.copy_when = copies_by_parts();
  }
  // A type with a value still being worked out is looked at again.
  if (cache_.missing_constants_ != missing_before) {
    comptime_.derived_type_count = 0;
  }
  cache_.surveying_types_ = surveying;
}

auto checker::comptime_facts() -> core::program_facts {
  return core::program_facts(core::program_facts::tables{
      .types = &session_.types_,
      .shapes = &comptime_.shapes,
      .open_shapes = &comptime_.open_shapes,
      .drop_plans = &comptime_.drop_plans,
      .trait_method_signatures = &trait_method_signatures_,
      .impl_trait_methods = &impl_trait_methods_,
      .classes = &comptime_.classes,
      .static_globals = &comptime_.static_globals,
      .static_global_owners = &session_.static_global_owners_,
      .fmt_types = &comptime_.fmt_types,
      .bounds = &comptime_.bounds});
}

auto checker::home_of(const ast::func_decl &decl) const -> item_home {
  if (const auto found = trait_defaults_.find(&decl);
      found != trait_defaults_.end()) {
    return item_home{.item = &decl,
                     .owner = found->second.trait_module,
                     .file = found->second.trait_file_id};
  }
  auto home = item_home{};
  const auto holds = [&decl](const std::vector<ast::ptr<ast::node>> &items) {
    return std::ranges::any_of(items, [&decl](const auto &member) -> bool {
      return member.get() == &decl;
    });
  };
  for (const auto &[module_name, members] : index_.modules) {
    for (const auto &[name, ref] : members.traits) {
      if (ref.decl != nullptr && holds(ref.decl->items)) {
        return item_home{
            .item = ref.decl, .owner = &members, .file = ref.file_id};
      }
    }
    if (const auto *found = members.function_of(decl)) {
      return item_home{
          .item = &decl, .owner = &members, .file = found->file_id};
    }
    for (const auto &ref : members.impls) {
      if (ref.decl != nullptr && holds(ref.decl->items)) {
        home = item_home{.item = ref.decl,
                         .owner = index_.find_module(ref.module_name),
                         .file = ref.file_id};
      }
    }
    for (const auto &ref : members.extends) {
      if (ref.decl != nullptr && holds(ref.decl->items)) {
        home = item_home{.item = ref.decl,
                         .owner = index_.find_module(ref.module_name),
                         .file = ref.file_id};
      }
    }
    if (home.item != nullptr) {
      break;
    }
  }
  return home;
}

auto checker::check_item_for_comptime(const ast::func_decl &decl) -> void {
  const auto home = home_of(decl);
  if (items_checked_early_.contains(home.item)) {
    return;
  }
  // Marked first, so a compile-time call back into this item while it is
  // being checked does not start a second check of it.
  if (!can_check_out_of_turn(home)) {
    return;
  }
  if (!late_blocks_.empty() && home.item != &decl) {
    // The block's other methods may use one whose header is still to be read.
    if (methods_checked_early_.insert(&decl).second) {
      const auto *const outer_only = std::exchange(only_method_, &decl);
      const auto *const outer_method = std::exchange(early_method_, &decl);
      check_out_of_turn(home);
      early_method_ = outer_method;
      only_method_ = outer_only;
    }
    return;
  }
  items_checked_early_.insert(home.item);
  check_out_of_turn(home);
}

auto checker::can_check_out_of_turn(const item_home &home) const -> bool {
  return home.item != nullptr && home.owner != nullptr &&
         input_files_.contains(home.file) &&
         (static_cast<size_t>(home.file) >= file_has_errors_.size() ||
          !file_has_errors_[home.file]);
}

auto checker::check_out_of_turn(const item_home &home) -> void {
  const auto *item = home.item;
  if (const auto *method = ast::as<const ast::func_decl>(item);
      method != nullptr && trait_defaults_.contains(method)) {
    check_trait_default(*method);
    return;
  }
  const auto saved_item = std::exchange(checking_item_early_, item);
  at_module_level(*home.owner, home.file, [&] -> void {
    check_item(*item, /*at_module_scope=*/true);
  });
  checking_item_early_ = saved_item;
}

/// Settles what the end of a file would settle in `root`: a call in it to a
/// function with an unannotated parameter names its instance, and gets its
/// result from that instance.
auto checker::settle_for_comptime(const ast::node &root) -> void {
  classify_param_decls();
  resolve_open_param_calls();
  default_leaves_of(root);
  finish_open_results_of(root);
  default_leaves_of(root);
}

auto checker::default_leaves_of(const ast::node &root) -> void {
  auto nodes = std::unordered_set<const ast::node *>{};
  ast::walk(root, [&](const ast::node &node) -> bool {
    nodes.insert(&node);
    return node.kind != ast::node_kind::quote_expr;
  });
  // The leaves `root`'s records still hold, by representative.
  const auto open_leaves = [&] -> std::unordered_set<type_id> {
    auto leaves = std::unordered_set<type_id>{};
    auto seen = std::unordered_set<type_id>{};
    const auto collect = [&](this const auto &self, type_id id) -> void {
      if (!seen.insert(id).second) {
        return;
      }
      if (leaf_ctxt_.is_meta(id)) {
        leaves.insert(leaf_ctxt_.shallow_resolve(id));
        return;
      }
      const auto &entry = session_.types_.entry(id);
      for (const auto arg : entry.args) {
        self(arg);
      }
      self(entry.result);
    };
    for (const auto *node : nodes) {
      if (const auto found = session_.node_types_.find(node);
          found != session_.node_types_.end()) {
        collect(settle(found->second));
      }
    }
    return leaves;
  };
  const auto saved_file = file_.file_id_;
  const auto *saved_module = file_.module_;
  const auto *saved_template = function_.current_template_;
  // Defaulting a leaf can let a deferred literal be wired, and wiring one
  // can solve a receiver a deferred method call waits on — so the two
  // repeat until neither has anything left to do in `root`.
  for (auto round = 0; round < 8; ++round) {
    const auto leaves = open_leaves();
    // Runs the queue's other obligations to a fixpoint as well, which is
    // what finishes a method call whose receiver is now known. A literal
    // that does not fit its default is reported at file end, like every
    // other literal, by `flush_leaf_values`.
    (void)leaf_queue_.flush([&](type_id leaf) -> bool {
      return leaves.contains(leaf_ctxt_.shallow_resolve(leaf));
    });
    auto wired = false;
    // By index: wiring one literal can defer another.
    for (std::size_t i = 0; i < pending_leaf_literals_.size(); ++i) {
      if (pending_leaf_literals_[i].skip ||
          !nodes.contains(pending_leaf_literals_[i].literal)) {
        continue;
      }
      pending_leaf_literals_[i].skip = true;
      const auto leaf = pending_leaf_literals_[i];
      settle_leaf_literal(leaf);
      wired = true;
    }
    if (!wired) {
      break;
    }
  }
  // An interpolated value whose type is a leaf waits for it to settle
  // (`finish_pending_interp_segments`). The leaves of `root` are settled
  // now, so its segments are dispatched now, before compile-time code runs.
  auto waiting = std::vector<pending_interp_segment>{};
  for (const auto &item : std::exchange(pending_interp_segments_, {})) {
    if (item.seg->value == nullptr || !nodes.contains(item.seg->value.get())) {
      waiting.push_back(item);
      continue;
    }
    const auto value_type = strip_refs(settle(item.leaf));
    if (mentions_type_var(value_type)) {
      waiting.push_back(item);
      continue;
    }
    if (!session_.types_.is_unknown(value_type)) {
      finish_interp_segment(*item.seg, value_type);
    }
  }
  pending_interp_segments_.insert(pending_interp_segments_.begin(),
                                  waiting.begin(), waiting.end());
  file_.file_id_ = saved_file;
  file_.module_ = saved_module;
  function_.current_template_ = saved_template;
}

auto checker::refresh_function_index() -> void {
  auto &state = comptime_;
  const auto sizes = std::array<std::size_t, 5>{
      index_.modules.size(), session_.const_generic_instances_.size(),
      session_.synthesized_trait_defaults_.size(),
      functor_.functor_instance_decls_.size(),
      session_.synthesized_item_splices_.size()};
  if (sizes == state.indexed_sizes) {
    return;
  }
  state.indexed_sizes = sizes;
  auto &index = state.functions_by_name;
  index.clear();
  state.names_by_decl.clear();
  // Mirrors how `hir::lower_module` names what it lowers, so a name a
  // lowered call uses finds the declaration lowering would have compiled.
  const auto target_name =
      [](const ast::type_expr *type) -> std::optional<std::string> {
    const auto *named =
        ast::as_kind<const ast::named_type>(type, ast::node_kind::named_type);
    if (named == nullptr || named->path.empty() || !named->type_args.empty()) {
      return std::nullopt;
    }
    return named->path.back();
  };
  const auto add_methods =
      [&](const std::string &module,
          const std::vector<ast::ptr<ast::node>> &items,
          const std::string &target) -> void {
    auto &into = index[module];
    for (const auto &item : items) {
      if (const auto *method = ast::as<const ast::func_decl>(item.get())) {
        into.emplace(function_name(*method, module,
                                   std::format("{}::{}", target, method->name)),
                     method);
      }
    }
  };
  for (const auto &[module_name, members] : index_.modules) {
    auto &into = index[module_name];
    for (const auto &ref : members.all_functions()) {
      into.emplace(function_name(*ref.decl, module_name, ref.decl->name),
                   ref.decl);
    }
    for (const auto &ref : members.impls) {
      if (ref.decl == nullptr || !ref.decl->type_params.empty()) {
        continue;
      }
      if (const auto target = target_name(ref.decl->for_type.get())) {
        add_methods(ref.module_name, ref.decl->items, *target);
      }
    }
    for (const auto &ref : members.extends) {
      if (ref.decl == nullptr) {
        continue;
      }
      if (const auto target = target_name(ref.decl->for_type.get())) {
        add_methods(ref.module_name, ref.decl->items, *target);
      }
    }
  }
  for (const auto &synthesized : session_.synthesized_trait_defaults_) {
    if (synthesized.decl != nullptr && !synthesized.unusable) {
      index[synthesized.owner_module].emplace(
          function_name(*synthesized.decl, synthesized.owner_module,
                        std::format("{}::{}", synthesized.target_type_name,
                                    synthesized.decl->name)),
          synthesized.decl);
    }
  }
  for (const auto &instance : session_.const_generic_instances_) {
    if (instance.decl != nullptr) {
      index[instance.owner_module].emplace(instance.decl->name, instance.decl);
    }
  }
  for (const auto &instance : functor_.functor_instance_decls_) {
    if (instance.decl == nullptr) {
      continue;
    }
    index[instance.owner_module].emplace(
        function_name(*instance.decl, instance.owner_module,
                      instance.impl_target.empty()
                          ? instance.decl->name
                          : std::format("{}::{}", instance.impl_target,
                                        instance.decl->name)),
        instance.decl);
  }
  for (const auto &splice : session_.synthesized_item_splices_) {
    if (splice.impl == nullptr) {
      continue;
    }
    if (const auto target = target_name(splice.impl->for_type.get())) {
      add_methods(splice.owner_module, splice.impl->items, *target);
    }
  }
  index_names(index, state.names_by_decl);
}

auto checker::find_lowered_function(std::string_view module,
                                    std::string_view name)
    -> std::optional<comptime_function> {
  refresh_function_index();
  const auto in_module =
      comptime_.functions_by_name.find(std::string(module));
  const auto found =
      in_module == comptime_.functions_by_name.end()
          ? std::unordered_map<std::string, const ast::func_decl *>::iterator{}
          : in_module->second.find(std::string(name));
  if (in_module == comptime_.functions_by_name.end() ||
      found == in_module->second.end()) {
    // A generic instance a call has named but the end-of-file flush has not
    // made yet: make it now.
    const ast::func_decl *named = nullptr;
    for (const auto &[key, instance] : session_.hk_instance_cache_) {
      if (instance == nullptr || instance->name != name) {
        continue;
      }
      const auto owner = function_owner(*instance);
      if (owner.has_value() && owner->first->module_name == module) {
        named = instance;
        break;
      }
    }
    if (named == nullptr) {
      return std::nullopt;
    }
    // After the loop: making the instance can request others, which grows
    // the cache being iterated.
    make_instance_now(*named);
    return comptime_function{.decl = named,
                             .owner_module = std::string(module),
                             .hir_name = std::string(name)};
  }
  return comptime_function{.decl = found->second,
                           .owner_module = std::string(module),
                           .hir_name = std::string(name)};
}

} // namespace detail
} // namespace cinder::semantic
