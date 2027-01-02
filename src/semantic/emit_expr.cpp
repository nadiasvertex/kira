#include <algorithm>
#include <array>
#include <iterator>
#include <format>
#include <optional>
#include <ranges>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "src/comptime/fragments.h"
#include "src/semantic/emit_builder.h"
#include "src/parser/ast_traversal.h"
#include "src/parser/operators.h"
#include "src/parser/text_escape.h"
#include "src/semantic/instance_substitution.h"
#include "src/semantic/linear_poly.h"

/// Expressions, places and calls. Each construct reads the record the checker
/// left for it and nothing else.
namespace cinder::core {

namespace {

/// Marks the reading of a callee's signature records (`emit_source::
/// need_signature` and `signature_done`).
class signature_read {
public:
  signature_read(const emit_source &source, const ast::func_decl &decl)
      : source_(source) {
    if (source_.need_signature) {
      source_.need_signature(decl);
    }
  }
  signature_read(const signature_read &) = delete;
  auto operator=(const signature_read &) -> signature_read & = delete;
  signature_read(signature_read &&) = delete;
  auto operator=(signature_read &&) -> signature_read & = delete;
  ~signature_read() {
    if (source_.signature_done) {
      source_.signature_done();
    }
  }

private:
  const emit_source &source_;
};

} // namespace

using semantic::k_error_type;
using semantic::type_kind;

namespace {

/// The same predicate `check.cpp` and `hir::lower` use: a variant
/// constructor's span still covers its leading `@`.
[[nodiscard]] auto is_variant_ident(const ast::ident_expr &ident) -> bool {
  return ident.span.len() > ident.name.size();
}

[[nodiscard]] auto is_self_param(const ast::param &param) -> bool {
  const auto *binding = ast::as<const ast::binding_pattern>(param.pattern.get());
  return binding != nullptr && binding->name == "self";
}

/// The substitution of `args` for a template's `params`, one each. A value
/// parameter's argument (a constant, `n + 1`, or another value parameter) is
/// also substituted into the polynomials that mention it, as an instance's
/// answers are.
[[nodiscard]] auto arguments_for(const semantic::type_table &types,
                                 const std::vector<type_id> &params,
                                 const std::vector<type_id> &args)
    -> semantic::detail::instance_subst {
  auto subst = semantic::detail::instance_subst{};
  for (size_t i = 0; i < params.size() && i < args.size(); ++i) {
    subst.params.emplace(params[i], args[i]);
    const auto var =
        semantic::poly_param_var(types.entry(params[i]).name, params[i]);
    const auto &arg = types.entry(args[i]);
    if (arg.kind == type_kind::const_value_kind ||
        arg.kind == type_kind::symbolic_value_kind) {
      subst.values.emplace(var, arg.value);
    } else if (arg.kind == type_kind::type_param_kind) {
      subst.values.emplace(var, semantic::poly_variable(semantic::poly_param_var(
                                    arg.name, args[i])));
    }
  }
  return subst;
}

/// A template's `signature` restated at `args`, one per parameter in
/// `params`.
[[nodiscard]] auto template_signature(semantic::type_table &types,
                                      type_id signature,
                                      const std::vector<type_id> &params,
                                      const std::vector<type_id> &args)
    -> type_id {
  auto subst = arguments_for(types, params, args);
  return semantic::detail::substitute_type(
      types, [](type_id id) -> type_id { return id; }, subst, signature);
}

} // namespace

auto kind_name(ast::node_kind kind) -> std::string {
  using k = ast::node_kind;
  switch (kind) {
  case k::let_stmt: return "let_stmt";
  case k::var_stmt: return "var_stmt";
  case k::assign_stmt: return "assign_stmt";
  case k::expr_stmt: return "expr_stmt";
  case k::return_stmt: return "return_stmt";
  case k::break_stmt: return "break_stmt";
  case k::continue_stmt: return "continue_stmt";
  case k::if_stmt: return "if_stmt";
  case k::while_stmt: return "while_stmt";
  case k::scope_stmt: return "scope_stmt";
  case k::for_stmt: return "for_stmt";
  case k::match_stmt: return "match_stmt";
  case k::crew_stmt: return "crew_stmt";
  case k::asm_stmt: return "asm_stmt";
  case k::splice_stmt: return "splice_stmt";
  case k::static_decl: return "static_decl";
  case k::func_decl: return "func_decl";
  case k::ident_expr: return "ident_expr";
  case k::literal_expr: return "literal_expr";
  case k::binary_expr: return "binary_expr";
  case k::unary_expr: return "unary_expr";
  case k::call_expr: return "call_expr";
  case k::index_expr: return "index_expr";
  case k::type_form_expr:
    return "type_form_expr";
  case k::field_expr: return "field_expr";
  case k::cast_expr: return "cast_expr";
  case k::try_expr: return "try_expr";
  case k::or_else_expr: return "or_else_expr";
  case k::tuple_expr: return "tuple_expr";
  case k::array_expr: return "array_expr";
  case k::struct_expr: return "struct_expr";
  case k::lambda_expr: return "lambda_expr";
  case k::match_expr: return "match_expr";
  case k::if_expr: return "if_expr";
  case k::for_expr: return "for_expr";
  case k::await_expr: return "await_expr";
  case k::async_expr: return "async_expr";
  case k::yield_expr: return "yield_expr";
  case k::par_expr: return "par_expr";
  case k::race_expr: return "race_expr";
  case k::crew_expr: return "crew_expr";
  case k::on_expr: return "on_expr";
  case k::block_expr: return "block_expr";
  case k::quote_expr: return "quote_expr";
  case k::splice_expr: return "splice_expr";
  case k::static_expr: return "static_expr";
  case k::module_path_expr: return "module_path_expr";
  case k::group_expr: return "group_expr";
  case k::where_expr: return "where_expr";
  case k::interpolated_string_expr: return "interpolated_string_expr";
  case k::wildcard_pattern: return "wildcard_pattern";
  case k::literal_pattern: return "literal_pattern";
  case k::binding_pattern: return "binding_pattern";
  case k::constructor_pattern: return "constructor_pattern";
  case k::tuple_pattern: return "tuple_pattern";
  case k::struct_pattern: return "struct_pattern";
  case k::array_pattern: return "array_pattern";
  case k::range_pattern: return "range_pattern";
  case k::ref_pattern: return "ref_pattern";
  case k::or_pattern: return "or_pattern";
  case k::group_pattern: return "group_pattern";
  default:
    return std::format("node_kind {}", static_cast<int>(kind));
  }
}

// ==========================================================================
//  Types
// ==========================================================================

namespace {

/// The refusal of a type the checker left unsettled. Every expression the
/// emitter builds asks for its type here, so this is the one place that holds
/// checking to its rule: an expression ends with a settled type or with an
/// error already reported. `holding` says which part is open, when only part
/// is.
[[nodiscard]] auto unsettled(std::string_view holding, source_span span)
    -> std::unexpected<failure> {
  return std::unexpected(failure{
      .construct = "unsettled type",
      .detail = std::format("nothing here says what this type is{}",
                            holding.empty() ? std::string{}
                                            : std::format(" ({})", holding)),
      .span = span,
      .unsettled = unsettled_part::type});
}

} // namespace

auto body_builder::settle(type_id type, source_span span) -> result<type_id> {
  if (type == k_unknown_type || type == k_error_type) {
    return unsettled({}, span);
  }
  auto settled = src_.settle(type);
  if (!implicit_leaves_.params.empty()) {
    settled = semantic::detail::substitute_type(src_.types, src_.settle_type,
                                        implicit_leaves_, settled);
  }
  settled = src_.types.erase_refinements(settled);
  // Every type the core may not hold, at any depth (verifier T1, T2), and
  // any parameter the function being built does not hold open (T3).
  auto pending = std::vector<type_id>{settled};
  auto seen = 0;
  while (!pending.empty()) {
    const auto id = pending.back();
    pending.pop_back();
    if (++seen > 4096) {
      return fail("unsettled type", "the type nests without end", span);
    }
    const auto &entry = src_.types.entry(id);
    if (entry.kind == type_kind::type_var_kind && !open_params_.empty()) {
      // A template leaves a leaf open where only an instance's types solve
      // it (a call of another template, a literal given a parameter's type).
      return fail("open inference variable (deferred to instances)",
                  std::format("`{}` holds `{}`", src_.types.display(settled),
                              src_.types.display(id)),
                  span);
    }
    switch (entry.kind) {
    case type_kind::unknown_kind:
    case type_kind::error_kind:
    case type_kind::type_var_kind:
    case type_kind::type_param_kind:
      if (is_open_param(id)) {
        pending.insert(pending.end(), entry.args.begin(), entry.args.end());
        continue;
      }
      return unsettled(std::format("`{}` holds `{}`",
                                   src_.types.display(settled),
                                   src_.types.display(id)),
                       span);
    case type_kind::param_app_kind:
      if (open_params_.contains(entry.result)) {
        for (const auto arg : entry.args) {
          pending.push_back(arg);
        }
        continue;
      }
      return fail("unsettled type",
                  std::format("`{}` holds `{}`", src_.types.display(settled),
                              src_.types.display(id)),
                  span);
    case type_kind::symbolic_value_kind:
      if (std::ranges::all_of(entry.value.terms, [&](const auto &term) {
            const auto param = semantic::poly_var_identity(term.var);
            return param.has_value() && open_params_.contains(*param);
          })) {
        continue;
      }
      return fail("unsettled type",
                  std::format("`{}` holds `{}`", src_.types.display(settled),
                              src_.types.display(id)),
                  span);
    case type_kind::existential_kind:
    case type_kind::ctor_ref_kind:
    case type_kind::refinement_kind:
      return fail("unsettled type",
                  std::format("`{}` holds `{}`", src_.types.display(settled),
                              src_.types.display(id)),
                  span);
    default:
      break;
    }
    for (const auto arg : entry.args) {
      pending.push_back(arg);
    }
    if (entry.result != k_unknown_type) {
      pending.push_back(entry.result);
    }
  }
  return settled;
}

auto body_builder::is_open_param(type_id id) const -> bool {
  // `T.item` is open where `T` is, and so is `(&T).item`.
  while (src_.types.entry(id).trait != nullptr) {
    id = strip_refs(src_.types.entry(id).result);
  }
  return open_params_.contains(id);
}

auto body_builder::is_open(type_id type) const -> bool {
  if (open_params_.empty()) {
    return false;
  }
  auto pending = std::vector<type_id>{type};
  auto seen = 0;
  while (!pending.empty() && ++seen < 4096) {
    const auto &entry = src_.types.entry(pending.back());
    pending.pop_back();
    if (entry.kind == type_kind::type_param_kind ||
        entry.kind == type_kind::param_app_kind ||
        entry.kind == type_kind::symbolic_value_kind) {
      return true;
    }
    for (const auto arg : entry.args) {
      pending.push_back(arg);
    }
    if (entry.result != k_unknown_type) {
      pending.push_back(entry.result);
    }
  }
  return false;
}

auto body_builder::is_open_operand(const ast::expr &operand) const -> bool {
  const auto found = src_.settled(src_.node_types, &operand);
  return found.has_value() && is_open_scalar((*found));
}

auto body_builder::is_open_scalar(type_id type) const -> bool {
  // A raw pointer compares and offsets the same way whatever it points at.
  return is_open(type) &&
         src_.types.entry(strip_refs(type)).kind != type_kind::ptr_kind &&
         !scalar_domain(type);
}

auto body_builder::is_copy(type_id type) const -> bool {
  return src_.is_copy(type, copy_params_);
}

auto body_builder::same_here(type_id a, type_id b) const -> bool {
  if (a == b) {
    return true;
  }
  auto known = std::vector<std::pair<type_id, type_id>>{};
  // The innermost arm that narrows a parameter has its narrowest domain.
  for (const auto &[param, members] : arm_domains_ | std::views::reverse) {
    if (members.size() == 1) {
      known.emplace_back(param, members.front());
    }
  }
  return !known.empty() && semantic::same_type_when(src_.types, known, a, b);
}

auto body_builder::scalar_domain(type_id type) const -> bool {
  const auto param = strip_refs(type);
  if (!is_open_param(param)) {
    return false;
  }
  const std::vector<type_id> *members = nullptr;
  for (const auto &[narrowed, domain] : arm_domains_ | std::views::reverse) {
    if (narrowed == param) {
      members = &domain;
      break;
    }
  }
  if (members == nullptr) {
    const auto found =
        std::ranges::find(domains_, param, &generic_domain::param);
    if (found == domains_.end()) {
      return false;
    }
    members = &found->members;
  }
  return std::ranges::all_of(*members, [&](type_id member) -> bool {
           const auto &entry = src_.types.entry(member);
           return entry.kind == type_kind::builtin_kind &&
                  (src_.types.is_numeric(member) ||
                   member == src_.types.bool_type() || entry.name == "char");
         });
}

auto body_builder::open_generic_params(std::vector<type_id> params,
                                       const template_table *templates)
    -> void {
  open_params_ = {params.begin(), params.end()};
  generic_params_ = std::move(params);
  templates_ = templates;
}

auto body_builder::state_bounds(const declared_bounds &stated) -> void {
  if (open_params_.empty()) {
    return;
  }
  copy_params_ = stated.copy_params;
  domains_ = src_.declared_domains();
  std::erase_if(domains_, [&](const generic_domain &domain) -> bool {
    return !is_open_param(domain.param);
  });
  for (const auto &added : stated.domains) {
    const auto known =
        std::ranges::find(domains_, added.param, &generic_domain::param);
    if (known == domains_.end()) {
      domains_.push_back(added);
      continue;
    }
    std::erase_if(known->members, [&](type_id member) -> bool {
      return !std::ranges::contains(added.members, member);
    });
  }
  std::ranges::sort(domains_, {}, &generic_domain::param);
}

auto body_builder::type_of(const ast::node &node) -> result<type_id> {
  const auto found = src_.settled(src_.node_types, &node);
  if (!found.has_value()) {
    return fail("missing record: node_types",
                std::format("no type for a {}", kind_name(node.kind)),
                node.span);
  }
  return settle((*found), node.span);
}

auto body_builder::strip_refs(type_id type) const -> type_id {
  while (src_.types.entry(type).kind == type_kind::ref_kind) {
    type = src_.types.entry(type).result;
  }
  return type;
}

auto body_builder::await_of(const ast::await_expr &awaited)
    -> result<ptr<expr>> {
  if (awaited.is_yield || awaited.operand == nullptr) {
    // A task body: an `async def`, the entry `async def main`, or an
    // `async:`/`on(...)` block. The checker accepts `await yield` anywhere,
    // but an `await` outside an `async` function is an error (chapter 26).
    const auto in_async = lambdas_.empty()
                              ? decl_ != nullptr && decl_->modifiers.is_async
                              : lambdas_.back().task_key != nullptr;
    if (!in_async) {
      return fail("await_expr", "`await yield` outside a task", awaited.span);
    }
    return intrinsic_call("task_yield", unit_type(), {}, {}, awaited.span);
  }
  if (auto form = await_task_form(awaited)) {
    return std::move(*form);
  }
  CORE_TRY(type, type_of(awaited));
  CORE_TRY(task_type, type_of(*awaited.operand));
  CORE_TRY(task, operand_value(*awaited.operand, strip_refs(task_type)));
  auto made = make_node<await_expr>(awaited.span, type);
  made->task = std::move(task);
  return ptr<expr>(std::move(made));
}

auto body_builder::is_ref(type_id type) const -> bool {
  return src_.types.entry(type).kind == type_kind::ref_kind;
}

auto body_builder::unit_type() -> type_id {
  return src_.types.builtin("unit");
}

auto body_builder::signature_of(const ast::func_decl &decl)
    -> result<signature> {
  if (const auto found = signatures_.find(&decl); found != signatures_.end()) {
    return found->second;
  }
  const auto reading = signature_read(src_, decl);
  auto sig = signature{};
  for (std::size_t i = 0; i < decl.params.size(); ++i) {
    const auto &param = decl.params[i];
    if (param.pattern == nullptr) {
      return fail("param", "a parameter has no pattern", param.span);
    }
    CORE_TRY(type, type_of(*param.pattern));
    if (i == 0 && is_self_param(param)) {
      sig.receiver = semantic::declared_receiver(decl);
      if (sig.receiver != receiver_mode::consuming && !is_ref(type)) {
        sig.receiver = receiver_mode::by_value; // A scalar that is only read.
      }
    }
    sig.params.push_back(type);
  }
  if (decl.return_type != nullptr) {
    CORE_TRY(type, type_of(*decl.return_type));
    sig.result = type;
  } else {
    auto found = src_.settled(src_.inferred_return_types, &decl);
    // An implicit generic's result is in its implicit parameters.
    if (const auto implicit = src_.implicit_signatures.find(&decl);
        implicit != src_.implicit_signatures.end() &&
        implicit->second.result != k_unknown_type &&
        (!found.has_value() || *found == k_unknown_type)) {
      found = implicit->second.result;
    }
    if (!found.has_value()) {
      return fail("missing record: inferred_return_types",
                  std::format("`{}` has no return type", decl.name), decl.span);
    }
    if (*found == k_unknown_type || *found == k_error_type) {
      return std::unexpected(
          failure{.construct = "unsettled type",
                  .detail = std::format("nothing in `{}` says what it returns",
                                        decl.name),
                  .span = decl.span,
                  .unsettled = unsettled_part::result});
    }
    CORE_TRY(type, settle(*found, decl.span));
    sig.result = type;
  }
  sig.body = sig.result;
  if (decl.modifiers.is_async && decl.modifiers.is_generator) {
    return fail("async def", "a generator", decl.span);
  }
  if (decl.modifiers.is_async && !semantic::is_entry_main(decl)) {
    CORE_TRY(task, task_of(decl));
    sig.coroutine = coroutine_kind::task;
    if (decl.return_type == nullptr) {
      // The inferred result a caller reads is the task (`check_function`).
      CORE_TRY(body, settle(task.body, decl.span));
      sig.body = body;
    }
    sig.result = task.task;
  } else if (decl.modifiers.is_generator) {
    const auto &entry = src_.types.entry(sig.result);
    if (entry.kind != type_kind::builtin_generic_kind ||
        entry.name != "generator" || entry.args.size() != 1) {
      return fail("generator def",
                  std::format("a generator typed `{}`",
                              src_.types.display(sig.result)),
                  decl.span);
    }
    sig.coroutine = coroutine_kind::generator;
    sig.yield_type = entry.args[0];
    sig.body = unit_type();
  }
  sig.fn_type = src_.types.fn_of(sig.params, sig.result);
  signatures_.emplace(&decl, sig);
  return sig;
}

// ==========================================================================
//  Scopes
// ==========================================================================

auto body_builder::declare(const std::string &name, type_id type,
                           bool writable, bool pinned) -> symbol_id {
  const auto symbol = mint();
  scopes_.back().insert_or_assign(name, local_info{.symbol = symbol,
                                                   .type = type,
                                                   .writable = writable,
                                                   .pinned = pinned});
  return symbol;
}

auto body_builder::access_of(const place &p) const -> access_state {
  auto state = access_state{};
  switch (p.root.kind) {
  case place_root::origin::local:
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
      const auto found = std::ranges::find_if(*it, [&](const auto &entry) {
        return entry.second.symbol == p.root.symbol;
      });
      if (found != it->end()) {
        state.writable = found->second.writable;
        state.movable = !found->second.pinned;
        break;
      }
    }
    break;
  case place_root::origin::global:
    state.movable = false;
    break;
  case place_root::origin::temporary:
    break;
  }
  auto before = p.root.type;
  for (const auto &step : p.path) {
    walk_access(state, before, step);
    before = step.type;
  }
  return state;
}

auto body_builder::walk_access(access_state &state, type_id before,
                               const projection &step) const -> void {
  const auto &entry = src_.types.entry(before);
  switch (step.kind) {
  case projection::step::deref:
    state.writable = entry.is_mut;
    if (entry.kind == type_kind::ref_kind) {
      state.movable = false;
      state.through_ref = true;
    }
    return;
  case projection::step::element:
    state.movable = false;
    if (entry.kind == type_kind::ptr_kind) {
      state.writable = entry.is_mut;
    } else if (entry.kind == type_kind::builtin_generic_kind) {
      state.writable = entry.name == "slice_mut" || entry.name == "uninit";
    } else if (entry.kind != type_kind::array_kind) {
      state.writable = false;
    }
    return;
  default:
    return;
  }
}

auto body_builder::lookup(const std::string &name)
    -> std::optional<local_info> {
  for (auto depth = scopes_.size(); depth-- > 0;) {
    const auto found = scopes_[depth].find(name);
    if (found == scopes_[depth].end()) {
      continue;
    }
    auto info = found->second;
    // Each lambda between the use and the declaration captures the name,
    // outermost first, so an inner lambda captures the outer's capture.
    for (auto &frame : lambdas_) {
      if (frame.scope_base > depth) {
        info = capture_into(frame, name, info);
      }
    }
    return info;
  }
  return std::nullopt;
}

// ==========================================================================
//  Places
// ==========================================================================

auto body_builder::use_of(place from, source_span span) -> ptr<expr> {
  const auto type = from.type();
  if (from.root.kind == place_root::origin::global && !is_copy(type)) {
    if (auto fresh = static_part_value(from, span); fresh != nullptr) {
      return fresh;
    }
  }
  auto read = make_node<use>(span, type);
  read->how = is_copy(type) ? use::mode::copy : use::mode::move;
  read->from = std::move(from);
  return read;
}

auto body_builder::temporary(ptr<expr> value) -> place {
  auto p = place{};
  p.root.kind = place_root::origin::temporary;
  p.root.type = value->type;
  p.root.value = std::move(value);
  return p;
}

auto body_builder::accessed(ptr<expr> called) -> place {
  accessor_reads_.erase(called.get());
  auto p = temporary(std::move(called));
  p.root.accessor = true;
  return p;
}

auto body_builder::place_from_value(ptr<expr> value) -> place {
  if (value->kind == node_kind::use) {
    return std::move(static_cast<use &>(*value).from);
  }
  return temporary(std::move(value));
}

namespace {

[[nodiscard]] auto make_step(projection::step kind, type_id type)
    -> projection {
  auto step = projection{};
  step.kind = kind;
  step.type = type;
  return step;
}

} // namespace

auto body_builder::add_deref(place &p) -> void {
  const auto &entry = src_.types.entry(p.type());
  p.path.push_back(make_step(projection::step::deref, entry.result));
}

namespace {

/// A struct field or tuple element of `p`, from the type's shape.
[[nodiscard]] auto project_member(const emit_source &source, place &p,
                                  const std::string &name, source_span span)
    -> result<void> {
  const auto type = p.type();
  const auto &entry = source.types.entry(type);
  if (entry.kind == type_kind::tuple_kind) {
    const auto index = semantic::tuple_index_of(name);
    if (!index.has_value() || *index >= entry.args.size()) {
      return fail("field_expr",
                  std::format("`{}` is not an element of `{}`", name,
                              source.types.display(type)),
                  span);
    }
    auto step = make_step(projection::step::tuple_element, entry.args[*index]);
    step.index = *index;
    p.path.push_back(std::move(step));
    return {};
  }
  const auto *shape = find_shape(source, type);
  if (shape == nullptr) {
    return fail("missing record: shapes",
                std::format("no shape for `{}`", source.types.display(type)),
                span);
  }
  for (std::size_t i = 0; i < shape->fields.size(); ++i) {
    if (shape->fields[i].name == name) {
      auto step =
          make_step(projection::step::field, shape->fields[i].type);
      step.name = name;
      step.index = i;
      p.path.push_back(std::move(step));
      return {};
    }
  }
  return fail("missing record: shapes",
              std::format("`{}` has no field `{}`",
                          source.types.display(type), name),
              span);
}

} // namespace

auto body_builder::apply_deref_steps(place p,
                                     const std::vector<semantic::deref_step>
                                         &steps,
                                     const std::vector<semantic::deref_step>
                                         &reads,
                                     source_span span) -> result<place> {
  for (std::size_t i = 0; i < steps.size(); ++i) {
    const auto &step = steps[i];
    CORE_TRY(target, callee_of(step.callee, span));
    const auto &sig = src_.types.entry(target.signature);
    if (sig.args.size() != 1) {
      return fail("missing record: places",
                  "a `deref` step's method does not take one parameter", span);
    }
    auto args = ptr_vec<expr>{};
    CORE_TRY(receiver,
             lend(std::move(p), step.receiver_derefs, sig.args[0], span));
    args.push_back(std::move(receiver));
    auto called = direct_call(std::move(target), std::move(args), span);
    const auto *const made = called.get();
    p = accessed(std::move(called));
    if (i < reads.size()) {
      accessor_reads_.insert_or_assign(made, reads[i].callee);
    }
    if (!is_ref(p.type())) {
      return fail("missing record: places",
                  "a `deref` method does not return a reference", span);
    }
    add_deref(p);
  }
  return p;
}

auto body_builder::place_record_of(const ast::node &node) const
    -> std::optional<semantic::place_record> {
  return src_.settled(src_.places, &node);
}

auto body_builder::index_callee(const ast::index_expr &index,
                                semantic::index_slot slot) const
    -> std::optional<semantic::resolved_callee> {
  const auto record = place_record_of(index);
  if (!record.has_value()) {
    return std::nullopt;
  }
  return (*record).*slot;
}

auto body_builder::handle_steps(place p, const semantic::place_reach &reach,
                                place_access access, source_span span)
    -> result<place> {
  // A part written through a handle reaches it through `deref_mut`.
  if (mutates(access) && !reach.deref_mut.empty()) {
    return apply_deref_steps(std::move(p), reach.deref_mut, reach.deref, span);
  }
  if (!reach.deref.empty()) {
    return apply_deref_steps(std::move(p), reach.deref, {}, span);
  }
  return p;
}

auto body_builder::through_of(const ast::node &node) const
    -> std::optional<semantic::lending> {
  const auto record = place_record_of(node);
  if (!record.has_value()) {
    return std::nullopt;
  }
  return record->base.through;
}

auto body_builder::read_through(place p,
                                const std::optional<semantic::lending> &through,
                                source_span span) -> result<place> {
  if (!through.has_value()) {
    return fail("missing record: places",
                std::format("a place of type `{}` read with no recorded "
                            "reference layers",
                            src_.types.display(p.type())),
                span);
  }
  if (through->pending) {
    return fail("unsettled type",
                std::format("a place of type `{}`, whose references are not "
                            "known",
                            src_.types.display(through->have)),
                span);
  }
  for (std::uint8_t i = 0; i < through->derefs; ++i) {
    if (!is_ref(p.type())) {
      return fail("places",
                  std::format("a place of type `{}` read through {} reference "
                              "layers, as recorded for `{}`",
                              src_.types.display(p.type()), through->derefs,
                              src_.types.display(through->have)),
                  span);
    }
    add_deref(p);
  }
  if (is_ref(p.type())) {
    return fail("places",
                std::format("a place of type `{}` read through {} reference "
                            "layers, as recorded for `{}`",
                            src_.types.display(p.type()), through->derefs,
                            src_.types.display(through->have)),
                span);
  }
  return p;
}

auto body_builder::member_place(const ast::expr &source, place_access access)
    -> result<place> {
  CORE_TRY(p, receiver_place(source, access));
  return read_through(std::move(p), through_of(source), source.span);
}

auto body_builder::receiver_place(const ast::expr &source,
                                  place_access access) -> result<place> {
  CORE_TRY(p, place_of(source, access));
  const auto record = place_record_of(source);
  if (!record.has_value()) {
    return p;
  }
  return handle_steps(std::move(p), record->base, access, source.span);
}

auto body_builder::takes_element(const ast::index_expr &index,
                                 type_id type) const -> bool {
  const auto recorded = src_.node_types.find(&index);
  return !is_copy(type) || (recorded != src_.node_types.end() &&
                            src_.hides_copy(recorded->second));
}

auto body_builder::element_read(const ast::index_expr &index, type_id type,
                                const element_call &call)
    -> result<std::optional<place>> {
  if (const auto by_ref = index_callee(index, &semantic::place_record::at_ref);
      by_ref.has_value() && takes_element(index, type)) {
    // The element is read in place, through `*at_ref(v, i)`.
    CORE_TRY(called, call(*by_ref));
    if (!is_ref(called->type)) {
      return fail("index_expr",
                  std::format("`at_ref` returns `{}`, not a reference",
                              src_.types.display(called->type)),
                  index.span);
    }
    auto p = accessed(std::move(called));
    add_deref(p);
    return std::optional(std::move(p));
  }
  if (const auto found = index_callee(index, &semantic::place_record::index_at);
      found.has_value()) {
    CORE_TRY(called, call(*found));
    auto p = accessed(std::move(called));
    // An `index_at` that returns a reference to the element is read through
    // it; one whose element is itself a reference (`list[&T]`) returns
    // the element, the expression's own type.
    if (is_ref(p.type()) && !same_here(p.type(), type)) {
      add_deref(p);
    }
    return std::optional(std::move(p));
  }
  return std::optional<place>{};
}

auto body_builder::element_to_change(const ast::index_expr &index, type_id type,
                                     place_access access)
    -> result<std::optional<place>> {
  const auto by_mut = index_callee(index, &semantic::place_record::at_mut);
  if (!by_mut.has_value()) {
    return std::optional<place>{};
  }
  CORE_TRY(target, callee_of(*by_mut, index.span));
  const auto given = src_.types.entry(target.signature).result;
  const auto is_element = is_ref(given) && src_.types.entry(given).is_mut;
  // `view_mut` gives a view and not a `&mut`. Its elements are what the
  // checker took them for when the read gives the same view, or a `slice`.
  const auto is_way_in =
      access == place_access::mutate_elements &&
      (same_here(given, type) ||
       (src_.types.is_mut_view(given) && src_.types.is_view(type)));
  if (!is_element && !is_way_in) {
    return std::optional<place>{};
  }
  // The receiver is itself a mutated place.
  CORE_TRY(called,
           dispatch_call(*by_mut, *index.object, {index.key()}, index.span));
  const auto *const made = called.get();
  auto p = accessed(std::move(called));
  if (const auto by_ref =
          index_callee(index, is_element ? &semantic::place_record::at_ref
                                         : &semantic::place_record::index_at);
      by_ref.has_value()) {
    accessor_reads_.insert_or_assign(made, *by_ref);
  }
  if (is_element) {
    add_deref(p);
  }
  return std::optional(std::move(p));
}

auto body_builder::place_of(const ast::expr &source, place_access access)
    -> result<place> {
  if (const auto rewritten = src_.settled(src_.spliced_fragments, &source);
      rewritten.has_value()) {
    if (const auto *fragment = ast::as<const ast::expr>((*rewritten))) {
      return place_of(*fragment, access);
    }
  }
  if (source.has_error) {
    return fail("error node", "the expression carries a parse error",
                source.span);
  }
  // A static written to is named as the global it is, whatever its value's
  // form: the ownership check rejects the write.
  if (mutates(access)) {
    if (const auto named = src_.settled(src_.static_refs, &source);
        named.has_value()) {
      CORE_TRY(type, type_of(source));
      auto p = place{};
      p.root.kind = place_root::origin::global;
      const auto global = src_.settled(src_.static_global_refs, &source);
      p.root.name = global.has_value()
                        ? (*global)
                        : (*named);
      p.root.type = type;
      return p;
    }
  }
  if (const auto *folded = static_fold(source)) {
    CORE_TRY(value, reified(*folded, source.span));
    return temporary(std::move(value));
  }
  // A borrow of a part of a reified static reads it in place: the global,
  // then the fields down to the part (`static_part_paths`).
  if (const auto steps = src_.settled(src_.static_part_paths, &source);
      steps.has_value() && !fresh_static_read(source)) {
    return static_part_place(source, *steps);
  }
  // A reified static is a place; the other folded statics are values.
  if (const auto global = src_.settled(src_.static_global_refs, &source);
      global.has_value() &&
      !src_.static_values.contains(&source)) {
    const auto owner =
        src_.settled(src_.static_global_owners, (*global));
    if (!owner.has_value()) {
      return fail("missing record: static_global_owners",
                  std::format("no owner for `{}`", (*global)), source.span);
    }
    CORE_TRY(type, type_of(source));
    // A read that takes a value of its own is the static's value built
    // again, held as a temporary; any other reads the global in place.
    if (fresh_static_read(source)) {
      CORE_TRY(value, static_global_value((*global), source.span));
      return temporary(std::move(value));
    }
    auto p = place{};
    p.root.kind = place_root::origin::global;
    p.root.name = *global;
    p.root.module = *owner;
    p.root.type = type;
    return p;
  }
  if (auto fragment = static_fragment_of(source)) {
    CORE_TRY(value, std::move(*fragment));
    return temporary(std::move(value));
  }
  switch (source.kind) {
  case ast::node_kind::group_expr: {
    const auto &group = ast::cast<const ast::group_expr>(source);
    if (group.inner == nullptr) {
      return fail("group_expr", "empty parentheses", source.span);
    }
    return place_of(*group.inner, access);
  }
  case ast::node_kind::ident_expr: {
    const auto &ident = ast::cast<const ast::ident_expr>(source);
    const auto is_value = is_variant_ident(ident) ||
                          src_.static_values.contains(&source) ||
                          src_.resolved_fn_values.contains(&source) ||
                          src_.function_lambdas.contains(&source) ||
                          default_value_param(ident).has_value();
    if (const auto copy = src_.settled(src_.generic_lambda_refs, &source);
        copy.has_value()) {
      // A use of a generic lambda names the local of the copy it was
      // checked against.
      const auto name = copy_name(ident.name, *(*copy));
      const auto local = lookup(name);
      if (!local.has_value()) {
        return fail("missing record: generic_lambda_instances",
                    std::format("no copy of `{}` is bound here", ident.name),
                    source.span);
      }
      auto p = place{};
      p.root.kind = place_root::origin::local;
      p.root.symbol = local->symbol;
      p.root.name = name;
      p.root.type = local->type;
      return p;
    }
    if (!is_value) {
      if (const auto local = lookup(ident.name)) {
        auto p = place{};
        p.root.kind = place_root::origin::local;
        p.root.symbol = local->symbol;
        p.root.name = ident.name;
        p.root.type = local->type;
        return p;
      }
    }
    break;
  }
  case ast::node_kind::field_expr: {
    const auto &field = ast::cast<const ast::field_expr>(source);
    if (!mutates(access) &&
        src_.static_values.contains(&source)) {
      break;
    }
    if (field.object == nullptr) {
      return fail("field_expr", "a field access has no object", source.span);
    }
    CORE_TRY(p, member_place(*field.object, access));
    CORE_CHECK(project_member(src_, p, field.field_name, source.span));
    return p;
  }
  case ast::node_kind::module_path_expr: {
    const auto &path = ast::cast<const ast::module_path_expr>(source);
    if (src_.static_values.contains(&source) ||
        src_.resolved_fn_values.contains(&source) ||
        src_.function_lambdas.contains(&source)) {
      break;
    }
    if (src_.unreadable_static_refs.contains(&source) ||
        src_.static_fragment_refs.contains(&source)) {
      return unreadable_static(source);
    }
    const auto value_path = src_.settled(src_.value_path_types, &path);
    if (!value_path.has_value()) {
      CORE_CHECK(type_of(source));
      return fail("missing record: value_path_types",
                  "a module path that names no value", source.span);
    }
    const auto root = lookup(path.segments[0]);
    if (!root.has_value()) {
      // A path rooted at a `static` is the value of the part it reads
      // (`static_values`), recorded by the checker for every such read.
      return fail("missing record: static_values",
                  std::format("`{}` is not rooted at a local or a `static`",
                              path.segments[0]),
                  source.span);
    }
    if ((*value_path).size() != path.segments.size()) {
      return fail("module_path_expr",
                  std::format("`{}` is not rooted at a local",
                              path.segments[0]),
                  source.span);
    }
    auto p = place{};
    p.root.kind = place_root::origin::local;
    p.root.symbol = root->symbol;
    p.root.name = path.segments[0];
    p.root.type = root->type;
    const auto record = place_record_of(path);
    for (std::size_t i = 1; i < path.segments.size(); ++i) {
      if (!record.has_value() || i >= record->segments.size()) {
        return fail("missing record: places",
                    std::format("segment `{}` of a dotted path",
                                path.segments[i]),
                    source.span);
      }
      CORE_TRY(stepped, handle_steps(std::move(p), record->segments[i], access,
                                     source.span));
      CORE_TRY(through, read_through(std::move(stepped),
                                     record->segments[i].through, source.span));
      p = std::move(through);
      CORE_CHECK(project_member(src_, p, path.segments[i], source.span));
    }
    return p;
  }
  case ast::node_kind::unary_expr: {
    const auto &un = ast::cast<const ast::unary_expr>(source);
    if (un.op != ast::unary_op::deref || un.operand == nullptr) {
      break;
    }
    CORE_TRY(p, place_of(*un.operand, access));
    // `*h` on a `deref` handle reads through `h.deref()` (written, through
    // `h.deref_mut()`), whose result is already followed by its step.
    if (const auto record = place_record_of(*un.operand);
        record.has_value() &&
        (!record->base.deref.empty() ||
         (mutates(access) && !record->base.deref_mut.empty()))) {
      return handle_steps(std::move(p), record->base, access, source.span);
    }
    const auto kind = src_.types.entry(p.type()).kind;
    if (kind != type_kind::ref_kind && kind != type_kind::ptr_kind) {
      return fail("unary_expr",
                  std::format("`*` of `{}`, which is not a reference",
                              src_.types.display(p.type())),
                  source.span);
    }
    add_deref(p);
    return p;
  }
  case ast::node_kind::index_expr: {
    const auto &index = ast::cast<const ast::index_expr>(source);
    if (index.object == nullptr || index.key() == nullptr) {
      return fail("index_expr", "an index has no object or key", source.span);
    }
    CORE_TRY(type, type_of(source));
    if (mutates(access)) {
      CORE_TRY(changed, element_to_change(index, type, access));
      if (changed.has_value()) {
        return *std::move(changed);
      }
    }
    CORE_TRY(element,
             element_read(index, type,
                          [&](const semantic::resolved_callee &resolved) {
                            return dispatch_call(resolved, *index.object,
                                                 {index.key()}, source.span);
                          }));
    if (element.has_value()) {
      return *std::move(element);
    }
    CORE_TRY(key_type, type_of(*index.key()));
    if (is_range(strip_refs(key_type))) {
      return range_index(index, type, access);
    }
    CORE_TRY(object, place_of(*index.object,
                              mutates(access) ? place_access::mutate_elements
                                              : place_access::read));
    CORE_TRY(p, read_through(std::move(object), through_of(*index.object),
                             index.object->span));
    CORE_TRY(subscript, operand_value(*index.key(), strip_refs(key_type)));
    auto step = make_step(projection::step::element, type);
    step.subscript = std::move(subscript);
    step.in_bounds = src_.proven_in_bounds.contains(&index);
    p.path.push_back(std::move(step));
    return p;
  }
  default:
    break;
  }
  CORE_TRY(value, value_of(source));
  return temporary(std::move(value));
}

// ==========================================================================
//  Values
// ==========================================================================

auto body_builder::conversion_at(const ast::node &site) const
    -> std::optional<semantic::conversion> {
  return src_.settled(src_.conversions, &site);
}

auto body_builder::fits_as_is(const expr &value, type_id need) const -> bool {
  return need == k_unknown_type || same_here(value.type, need) ||
         src_.types.is_never(value.type);
}

auto body_builder::convert(ptr<expr> value, type_id need,
                           const ast::node &site) -> result<ptr<expr>> {
  if (value == nullptr || fits_as_is(*value, need)) {
    return value;
  }
  const auto record = conversion_at(site);
  if (!record.has_value()) {
    return fail("missing record: conversions",
                std::format("`{}` used as `{}` with no recorded conversion",
                            src_.types.display(value->type),
                            src_.types.display(need)),
                value->span);
  }
  return apply_conversion(std::move(value), need, record->kind);
}

auto body_builder::apply_conversion(ptr<expr> value, type_id need,
                                    semantic::conversion_kind kind)
    -> result<ptr<expr>> {
  using semantic::conversion_kind;
  const auto have = value->type;
  if (src_.types.is_never(have)) {
    return value;
  }
  const auto span = value->span;
  const auto &need_entry = src_.types.entry(need);
  // A reference to `value`'s type, lent from its place.
  const auto lend = [&](ptr<expr> from) -> ptr<expr> {
    auto lent = make_node<borrow>(span, need);
    lent->of = place_from_value(std::move(from));
    lent->is_mut = need_entry.is_mut;
    lent->inserted = true;
    return lent;
  };
  auto out = ptr<expr>{};
  switch (kind) {
  case conversion_kind::none:
    // A trait lends `other: &self` where `str`'s own `eq` and `cmp` take the
    // `str` itself, so an instance for `str` of a call through a bound
    // reads through the reference.
    if (need_entry.kind == type_kind::builtin_kind && need_entry.name == "str" &&
        is_ref(have) && src_.types.entry(have).result == need) {
      auto p = place_from_value(std::move(value));
      add_deref(p);
      out = use_of(std::move(p), span);
      break;
    }
    out = std::move(value);
    break;
  case conversion_kind::never:
    break;
  case conversion_kind::lend_str: {
    CORE_TRY(lent, lent_str_place(place_from_value(std::move(value)),
                                  semantic::reference_depth(src_.types, have),
                                  span));
    out = use_of(std::move(lent), span);
    if (!same_here(out->type, need) && need_entry.kind == type_kind::ref_kind &&
        need_entry.result == out->type) {
      out = lend(std::move(out));
    }
    break;
  }
  case conversion_kind::borrow:
    if (need_entry.kind != type_kind::ref_kind) {
      break;
    }
    // A `&&T` is a borrow of the `&T` that the value is first made into.
    if (!same_here(have, need_entry.result)) {
      CORE_TRY(inner,
               apply_conversion(std::move(value), need_entry.result,
                                semantic::classify_conversion(
                                    src_.types, need_entry.result, have)));
      value = std::move(inner);
    }
    out = lend(std::move(value));
    break;
  case conversion_kind::weaken_ref: {
    const auto &have_entry = src_.types.entry(have);
    if (need_entry.kind == type_kind::ref_kind &&
        have_entry.kind == type_kind::ref_kind &&
        have_entry.result == need_entry.result) {
      auto lent = make_node<borrow>(span, need);
      lent->of = place_from_value(std::move(value));
      add_deref(lent->of);
      lent->inserted = true;
      out = std::move(lent);
    }
    break;
  }
  case conversion_kind::read_through: {
    // `&mut v[a..b]` where the view itself is wanted. The view was made for
    // the borrow and nothing else holds it, so it is passed on.
    if (value->kind == node_kind::borrow) {
      auto &lent = static_cast<borrow &>(*value).of;
      if (lent.root.kind == place_root::origin::temporary &&
          lent.path.empty() && same_here(lent.type(), need)) {
        out = std::move(lent.root.value);
        break;
      }
    }
    auto p = place_from_value(std::move(value));
    while (!same_here(p.type(), need) && is_ref(p.type())) {
      add_deref(p);
    }
    out = use_of(std::move(p), span);
    break;
  }
  case conversion_kind::weaken_ptr: {
    auto made = make_node<cast>(span, need);
    made->operand = std::move(value);
    out = std::move(made);
    break;
  }
  case conversion_kind::pending:
    return fail("missing record: conversions",
                std::format("the conversion of `{}` to `{}` was never decided",
                            src_.types.display(have), src_.types.display(need)),
                span);
  }
  if (out == nullptr || !same_here(out->type, need)) {
    return fail("implicit conversion",
                std::format("`{}` used as `{}` by {}", src_.types.display(have),
                            src_.types.display(need),
                            semantic::conversion_name(kind)),
                span);
  }
  return out;
}

auto body_builder::exactly(ptr<expr> value, type_id need)
    -> result<ptr<expr>> {
  if (value == nullptr || fits_as_is(*value, need)) {
    return value;
  }
  return fail("implicit conversion",
              std::format("`{}` used as `{}` where the checker decided no "
                          "conversion",
                          src_.types.display(value->type),
                          src_.types.display(need)),
              value->span);
}

auto body_builder::text_piece(ptr<expr> value, type_id need)
    -> result<ptr<expr>> {
  if (value == nullptr || same_here(value->type, need) ||
      !src_.types.is_str(need) || !src_.types.is_owned_string(value->type)) {
    return exactly(std::move(value), need);
  }
  return apply_conversion(std::move(value), need,
                          semantic::conversion_kind::lend_str);
}

auto body_builder::value_as(const ast::expr &source, type_id need)
    -> result<ptr<expr>> {
  CORE_TRY(value, value_of(source));
  return convert(std::move(value), need, source);
}

auto body_builder::operand_value(const ast::expr &source, type_id need)
    -> result<ptr<expr>> {
  CORE_TRY(value, value_of(source));
  if (same_here(value->type, need) || !same_here(strip_refs(value->type), need)) {
    return convert(std::move(value), need, source);
  }
  return apply_conversion(std::move(value), need,
                          semantic::conversion_kind::read_through);
}

auto body_builder::lent_operand(const ast::expr &source, type_id need)
    -> result<ptr<expr>> {
  CORE_TRY(value, operand_value(source, need));
  value->opaque = k_unknown_type;
  return value;
}

auto body_builder::bool_literal(bool value, source_span span) -> ptr<expr> {
  auto lit = make_node<literal>(span, src_.types.bool_type());
  lit->token = value ? token_kind::kw_true : token_kind::kw_false;
  lit->spelling = value ? "true" : "false";
  return lit;
}

auto body_builder::literal_of(const ast::literal_expr &lit)
    -> result<ptr<expr>> {
  CORE_TRY(type, type_of(lit));
  if (is_open(type) && !scalar_domain(type)) {
    return fail("open literal type (deferred to instances)",
                std::format("a literal typed `{}` is given a type per instance",
                            src_.types.display(type)),
                lit.span);
  }
  auto made = make_node<literal>(lit.span, type);
  made->token = lit.lit_kind;
  made->spelling = lit.value;
  made->key = key_of(&lit);
  return ptr<expr>(std::move(made));
}

auto body_builder::static_value(const ast::expr &ref)
    -> std::optional<result<ptr<expr>>> {
  if (const auto it = src_.settled(src_.static_values, &ref);
      it.has_value()) {
    return reified((*it), ref.span);
  }
  if (const auto global = src_.settled(src_.static_global_refs, &ref);
      global.has_value()) {
    // A read the reader owns is the static's value built again.
    if (fresh_static_read(ref)) {
      return static_global_value((*global), ref.span);
    }
    auto p = place_of(ref);
    if (!p.has_value()) {
      return std::unexpected(p.error());
    }
    if (is_copy(p->type())) {
      return use_of(std::move(*p), ref.span);
    }
    // A static owns its value; a read that takes one gets a fresh copy of
    // the recorded value, as lowering builds it.
    return static_global_value(*global, ref.span);
  }
  if (auto fragment = static_fragment_of(ref)) {
    return std::move(*fragment);
  }
  if (src_.unreadable_static_refs.contains(&ref)) {
    return unreadable_static(ref);
  }
  return std::nullopt;
}

auto body_builder::unreadable_static(const ast::expr &ref) const
    -> std::unexpected<failure> {
  return fail_unbuilt(unbuilt::static_reference_read, ref.span);
}

auto body_builder::fresh_static_read(const ast::expr &ref) -> bool {
  static_cast<void>(ref);
  return fresh_static_reads_;
}

auto body_builder::static_part_place(const ast::expr &ref,
                                     const std::vector<std::string> &steps)
    -> result<place> {
  const auto global = src_.settled(src_.static_global_refs, &ref);
  if (!global.has_value()) {
    return fail("missing record: static_global_refs",
                "a static part read with no global", ref.span);
  }
  const auto owner = src_.settled(src_.static_global_owners, (*global));
  if (!owner.has_value()) {
    return fail("missing record: static_global_owners",
                std::format("no owner for `{}`", (*global)), ref.span);
  }
  for (const auto &[decl, def] : src_.static_global_defs) {
    if (def.name != *global) {
      continue;
    }
    CORE_TRY(type, settle(def.type, ref.span));
    auto p = place{};
    p.root.kind = place_root::origin::global;
    p.root.name = *global;
    p.root.module = *owner;
    p.root.type = type;
    for (const auto &step : steps) {
      while (is_ref(p.type())) {
        add_deref(p);
      }
      CORE_CHECK(project_member(src_, p, step, ref.span));
    }
    return p;
  }
  return fail("missing record: static_global_defs",
              std::format("no value for `{}`", (*global)), ref.span);
}

auto body_builder::static_global_value(const std::string &name,
                                       source_span span) -> result<ptr<expr>> {
  // The record `static_global::value` is built from.
  for (const auto &[decl, def] : src_.static_global_defs) {
    if (def.name == name) {
      auto value = def.value;
      src_.settle_in_place(value);
      return reified(value, span);
    }
  }
  return fail("missing record: static_global_defs",
              std::format("no value for `{}`", name), span);
}

auto body_builder::static_part_value(const place &from, source_span span)
    -> ptr<expr> {
  for (const auto &[decl, def] : src_.static_global_defs) {
    if (def.name != from.root.name) {
      continue;
    }
    const auto *part = &def.value;
    for (const auto &step : from.path) {
      using shape = semantic::reified_value::shape;
      auto index = step.index;
      if (step.kind == projection::step::field &&
          part->kind == shape::structure) {
        index = static_cast<std::size_t>(
            std::ranges::find(part->names, step.name) - part->names.begin());
      } else if (step.kind != projection::step::tuple_element ||
                 part->kind != shape::tuple) {
        return nullptr;
      }
      if (index >= part->parts.size()) {
        return nullptr;
      }
      part = &part->parts[index];
    }
    auto value = *part;
    src_.settle_in_place(value);
    auto built = reified(value, span);
    return built.has_value() ? std::move(*built) : nullptr;
  }
  return nullptr;
}

auto body_builder::static_fragment_of(const ast::expr &ref)
    -> std::optional<result<ptr<expr>>> {
  const auto found = src_.settled(src_.static_fragment_refs, &ref);
  if (!found.has_value()) {
    return std::nullopt;
  }
  if (!compile_time_) {
    return unreadable_static(ref);
  }
  auto type = type_of(ref);
  if (!type.has_value()) {
    return std::unexpected(type.error());
  }
  return host_call_of("static", *found, {}, *type, ref.span);
}

auto body_builder::host_call_of(std::string operation, const void *subject,
                                ptr_vec<expr> args, type_id type,
                                source_span span) -> result<ptr<expr>> {
  if (!compile_time_) {
    return fail("quote_expr", "a quote in run-time code", span);
  }
  auto made = make_node<host_call>(span, type);
  made->operation = std::move(operation);
  made->subject = subject;
  made->args = std::move(args);
  return ptr<expr>(std::move(made));
}

auto body_builder::quote_of(const ast::quote_expr &quote) -> result<ptr<expr>> {
  if (!compile_time_) {
    return fail("quote_expr", "quoted syntax exists only while compiling",
                quote.span);
  }
  CORE_TRY(type, type_of(quote));
  // The splices the quote resolves as it is evaluated are computed first,
  // as ordinary code; the compiler then builds the syntax from them.
  auto splices = ptr_vec<expr>{};
  for (const auto *splice : comptime::fragment_builder::eager_splices(quote)) {
    const auto *operand =
        splice->kind == ast::node_kind::splice_expr
            ? ast::cast<const ast::splice_expr>(*splice).operand.get()
            : ast::cast<const ast::splice_type>(*splice).operand.get();
    if (operand == nullptr) {
      return fail("quote_expr", "a splice with nothing to splice",
                  splice->span);
    }
    CORE_TRY(value, value_of(*operand));
    splices.push_back(std::move(value));
  }
  return host_call_of("quote", &quote, std::move(splices), type, quote.span);
}

auto body_builder::fragment_builder_of(const ast::call_expr &call,
                                       std::string_view name, type_id type)
    -> result<ptr<expr>> {
  if (!compile_time_) {
    return fail("quote builder", "a quote in run-time code", call.span);
  }
  auto args = ptr_vec<expr>{};
  for (const auto &arg : call.args) {
    if (arg.value == nullptr) {
      return fail("quote builder", "an argument is missing", call.span);
    }
    CORE_TRY(value, value_of(*arg.value));
    args.push_back(std::move(value));
  }
  return host_call_of(std::format("expr.{}", name), nullptr, std::move(args),
                      type, call.span);
}

auto body_builder::function_ref_of(const semantic::resolved_callee &resolved,
                                   source_span span) -> result<ptr<expr>> {
  CORE_TRY(target, callee_of(resolved, span));
  if (target.kind != callee::form::function) {
    return fail("intrinsic function value",
                "an intrinsic named without being called", span);
  }
  auto ref = make_node<function_ref>(span, target.signature);
  ref->target = std::move(target);
  return ptr<expr>(std::move(ref));
}

auto body_builder::ident_value(const ast::ident_expr &ident)
    -> result<ptr<expr>> {
  if (src_.generic_lambda_refs.contains(&ident)) {
    CORE_TRY(p, place_of(ident));
    return use_of(std::move(p), ident.span);
  }
  if (is_variant_ident(ident)) {
    CORE_TRY(type, type_of(ident));
    return variant_of(ident.name, type, {}, ident.span);
  }
  if (auto folded = static_value(ident)) {
    return std::move(*folded);
  }
  if (const auto found = src_.settled(src_.resolved_fn_values, &ident);
      found.has_value()) {
    return function_ref_of((*found), ident.span);
  }
  if (auto given = default_value_param(ident)) {
    return std::move(*given);
  }
  if (lookup(ident.name).has_value()) {
    CORE_TRY(p, place_of(ident));
    return use_of(std::move(p), ident.span);
  }
  if (const auto param = std::ranges::find_if(
          generic_params_,
          [&](type_id candidate) {
            const auto &entry = src_.types.entry(candidate);
            return entry.is_value_param && entry.name == ident.name;
          });
      param != generic_params_.end()) {
    CORE_TRY(type, type_of(ident));
    auto made = make_node<value_param>(ident.span, type);
    made->param = *param;
    made->name = ident.name;
    return ptr<expr>(std::move(made));
  }
  CORE_CHECK(type_of(ident));
  if (compile_time_) {
    // An expression run on its own names a local of the function around it.
    return std::unexpected(failure{
        .construct = "run-time value",
        .detail =
            std::format("`{}` is known only when the program runs", ident.name),
        .span = ident.span,
        .unsettled = unsettled_part::run_time_value});
  }
  return fail("missing record: resolved_fn_values",
              std::format("`{}` names no local and no recorded function",
                          ident.name),
              ident.span);
}

auto body_builder::variant_index(type_id type, std::string_view name,
                                 source_span span) -> result<std::size_t> {
  const auto *shape = find_shape(src_, type);
  if (shape == nullptr) {
    return fail("missing record: shapes",
                std::format("no shape for `{}`", src_.types.display(type)),
                span);
  }
  for (std::size_t i = 0; i < shape->variants.size(); ++i) {
    if (shape->variants[i].name == name) {
      return i;
    }
  }
  return fail("missing record: shapes",
              std::format("`{}` has no variant `{}`",
                          src_.types.display(type), name),
              span);
}

auto body_builder::variant_of(const std::string &name, type_id type,
                              const std::vector<const ast::expr *> &args,
                              source_span span) -> result<ptr<expr>> {
  CORE_TRY(index, variant_index(type, name, span));
  const auto &payload = find_shape(src_, type)->variants[index].payload;
  if (payload.size() != args.size()) {
    return fail("call_expr",
                std::format("variant `{}` takes {} payloads, given {}", name,
                            payload.size(), args.size()),
                span);
  }
  auto made = make_node<variant_init>(span, type);
  made->variant = name;
  made->variant_index = index;
  for (std::size_t i = 0; i < args.size(); ++i) {
    CORE_TRY(value, value_as(*args[i], payload[i]));
    made->payload.push_back(std::move(value));
  }
  return ptr<expr>(std::move(made));
}

auto body_builder::ordering_to_bool(ptr<expr> ordering, ast::binary_op op,
                                    source_span span) -> result<ptr<expr>> {
  const auto ordering_type = ordering->type;
  const auto less = op == ast::binary_op::lt || op == ast::binary_op::lt_eq;
  const auto equal = op == ast::binary_op::lt_eq || op == ast::binary_op::gt_eq;
  const auto greater = op == ast::binary_op::gt || op == ast::binary_op::gt_eq;
  auto made = make_node<match_expr>(span, src_.types.bool_type());
  made->subject = temporary(std::move(ordering));
  for (const auto &[name, value] :
       {std::pair{"less", less}, std::pair{"equal", equal},
        std::pair{"greater", greater}}) {
    CORE_TRY(index, variant_index(ordering_type, name, span));
    auto arm = match_arm{};
    auto alternative = pattern_alternative{};
    alternative.test.kind = pattern_test::form::variant;
    alternative.test.span = span;
    alternative.test.subject_type = ordering_type;
    alternative.test.variant_index = index;
    arm.alternatives.push_back(std::move(alternative));
    arm.body = make_node<block>(span, src_.types.bool_type());
    arm.body->result = bool_literal(value, span);
    arm.span = span;
    made->arms.push_back(std::move(arm));
  }
  return ptr<expr>(std::move(made));
}

auto body_builder::binary_of(const ast::binary_expr &bin) -> result<ptr<expr>> {
  CORE_TRY(type, type_of(bin));
  if (ast::is_range(bin.op)) {
    return range_value(bin, type);
  }
  if (bin.lhs == nullptr || bin.rhs == nullptr) {
    return fail("binary_expr", "an operand is missing", bin.span);
  }
  if (const auto found = src_.settled(src_.operator_dispatches, &bin);
      found.has_value()) {
    CORE_TRY(called,
             dispatch_call((*found), *bin.lhs, {bin.rhs.get()}, bin.span));
    if (bin.op == ast::binary_op::bang_eq) {
      auto negated = make_node<primitive>(bin.span, type);
      negated->unary = ast::unary_op::logical_not;
      negated->operands.push_back(std::move(called));
      return ptr<expr>(std::move(negated));
    }
    if (src_.ord_dispatch_result_types.contains(&bin)) {
      return ordering_to_bool(std::move(called), bin.op, bin.span);
    }
    return called;
  }
  if (is_open_scalar(type) || is_open_operand(*bin.lhs) ||
      is_open_operand(*bin.rhs)) {
    return fail("missing record: operator_dispatches (deferred to instances)",
                std::format("`{}` on a type parameter is decided per instance",
                            ast::binary_op_name(bin.op)),
                bin.span);
  }
  auto made = make_node<primitive>(bin.span, type);
  made->binary = bin.op;
  for (const auto *operand : {bin.lhs.get(), bin.rhs.get()}) {
    CORE_TRY(operand_type, type_of(*operand));
    CORE_TRY(value, lent_operand(*operand, strip_refs(operand_type)));
    made->operands.push_back(std::move(value));
  }
  // A `*mut T` compared with a `*T` is read as one, so that both operands
  // have one type.
  const auto is_mut_pointer = [&](const expr &operand) -> bool {
    const auto &entry = src_.types.entry(operand.type);
    return entry.kind == type_kind::ptr_kind && entry.is_mut;
  };
  auto &lhs = made->operands[0];
  auto &rhs = made->operands[1];
  if (is_mut_pointer(*lhs) != is_mut_pointer(*rhs)) {
    auto &stronger = is_mut_pointer(*lhs) ? lhs : rhs;
    const auto &weaker = is_mut_pointer(*lhs) ? rhs : lhs;
    CORE_TRY(weakened, apply_conversion(std::move(stronger), weaker->type,
                                        semantic::conversion_kind::weaken_ptr));
    stronger = std::move(weakened);
  }
  return ptr<expr>(std::move(made));
}

auto body_builder::unary_of(const ast::unary_expr &un) -> result<ptr<expr>> {
  if (un.operand == nullptr) {
    return fail("unary_expr", "the operand is missing", un.span);
  }
  CORE_TRY(type, type_of(un));
  switch (un.op) {
  case ast::unary_op::addr_of:
  case ast::unary_op::addr_of_mut: {
    const auto is_mut = un.op == ast::unary_op::addr_of_mut;
    if (const auto operand = src_.settled(src_.node_types, un.operand.get());
        operand.has_value() && src_.types.is_never(*operand)) {
      return value_of(*un.operand); // Nothing to lend.
    }
    if (const auto *lent = ast::without_groups(un.operand.get());
        lent != nullptr && lent->kind == ast::node_kind::index_expr) {
      const auto &index = ast::cast<const ast::index_expr>(*lent);
      if (const auto found = index_callee(
              index, is_mut ? &semantic::place_record::at_mut
                            : &semantic::place_record::at_ref);
          found.has_value()) {
        if (index.object == nullptr || index.key() == nullptr) {
          return fail("index_expr", "an index has no object or key", un.span);
        }
        CORE_TRY(called,
                 dispatch_call(*found, *index.object, {index.key()}, un.span));
        if (called->kind == node_kind::call) {
          static_cast<core::call &>(*called).borrows_part = true;
        }
        if (is_mut && is_ref(type) &&
            src_.types.entry(type).result == called->type) {
          // A view (the `slice_mut[T]` of a range) is a value, and `&mut`
          // lends it.
          auto lent = make_node<borrow>(
              un.span, src_.types.ref_to(called->type, true));
          lent->of = temporary(std::move(called));
          lent->is_mut = true;
          return exactly(ptr<expr>(std::move(lent)), type);
        }
        return exactly(std::move(called), type);
      }
    }
    if (src_.types.entry(type).kind == type_kind::ptr_kind) {
      return element_address(un, type);
    }
    CORE_TRY(p, place_of(*un.operand, is_mut ? place_access::mutate
                                               : place_access::read));
    // `&r` of a reference `r: &T` is a `&T` (the checker collapses the
    // layers), so it lends what `r` refers to: a reborrow `&*r`.
    const auto &made_entry = src_.types.entry(type);
    if (made_entry.kind == type_kind::ref_kind) {
      while (!same_here(p.type(), made_entry.result) && is_ref(p.type())) {
        add_deref(p);
      }
    }
    auto lent = make_node<borrow>(un.span,
                                  src_.types.ref_to(p.type(), is_mut));
    lent->of = std::move(p);
    lent->is_mut = is_mut;
    return exactly(ptr<expr>(std::move(lent)), type);
  }
  case ast::unary_op::deref: {
    CORE_TRY(p, place_of(un));
    return use_of(std::move(p), un.span);
  }
  default: {
    // A unary `-` through an impl's or a bound's `neg`.
    if (const auto found = src_.settled(src_.operator_dispatches,
                                        static_cast<const ast::node *>(&un));
        found.has_value()) {
      return dispatch_call(*found, *un.operand, {}, un.span);
    }
    CORE_TRY(operand_type, type_of(*un.operand));
    if (is_open_scalar(type) || is_open_scalar(operand_type)) {
      return fail("missing record: operator_dispatches (deferred to instances)",
                  "a unary operator on a type parameter is decided per "
                  "instance",
                  un.span);
    }
    CORE_TRY(value, lent_operand(*un.operand, strip_refs(operand_type)));
    auto made = make_node<primitive>(un.span, type);
    made->unary = un.op;
    made->operands.push_back(std::move(value));
    return ptr<expr>(std::move(made));
  }
  }
}

auto body_builder::element_address(const ast::unary_expr &un, type_id type)
    -> result<ptr<expr>> {
  // `&p[i]` / `&mut p[i]` on a raw pointer is the offset address
  // `p + i * size_of[T]()` (the machine layer), a raw pointer rather than a
  // borrow: an intrinsic, as lowering leaves it to the backends.
  const auto *operand = ast::without_groups(un.operand.get());
  if (operand == nullptr || operand->kind != ast::node_kind::index_expr) {
    return fail("unary_expr",
                std::format("`&` of a place typed as the raw pointer `{}`",
                            src_.types.display(type)),
                un.span);
  }
  const auto &index = ast::cast<const ast::index_expr>(*operand);
  if (index.object == nullptr || index.key() == nullptr) {
    return fail("index_expr", "an index has no object or key", un.span);
  }
  CORE_TRY(object_type, type_of(*index.object));
  const auto pointer = strip_refs(object_type);
  if (src_.types.entry(pointer).kind != type_kind::ptr_kind) {
    return fail("unary_expr",
                std::format("`&` of an element of `{}` typed as `{}`",
                            src_.types.display(pointer),
                            src_.types.display(type)),
                un.span);
  }
  CORE_TRY(base, value_as(*index.object, pointer));
  CORE_TRY(key_type, type_of(*index.key()));
  CORE_TRY(subscript, operand_value(*index.key(), strip_refs(key_type)));
  auto args = ptr_vec<expr>{};
  args.push_back(std::move(base));
  args.push_back(std::move(subscript));
  return intrinsic_call("ptr_offset", type, std::move(args),
                        {src_.types.entry(type).result}, un.span);
}

auto body_builder::range_bounds(const ast::binary_expr &range)
    -> result<std::pair<ptr<expr>, ptr<expr>>> {
  if (range.lhs == nullptr) {
    return fail("range value", "a range has no start", range.span);
  }
  CORE_TRY(start_type, type_of(*range.lhs));
  CORE_TRY(start, operand_value(*range.lhs, strip_refs(start_type)));
  if (range.rhs == nullptr) {
    return std::pair{std::move(start), ptr<expr>{}};
  }
  CORE_TRY(end_type, type_of(*range.rhs));
  const auto bound = strip_refs(end_type);
  CORE_TRY(end, operand_value(*range.rhs, bound));
  return std::pair{std::move(start), std::move(end)};
}

auto body_builder::range_value(const ast::binary_expr &range, type_id type)
    -> result<ptr<expr>> {
  const auto *shape = find_shape(src_, type);
  if (shape == nullptr) {
    return fail("missing record: shapes",
                std::format("no shape for `{}`", src_.types.display(type)),
                range.span);
  }
  CORE_TRY(bounds, range_bounds(range));
  auto made =
      make_node<aggregate_init>(node_kind::struct_init, range.span, type);
  const auto &fields = shape->fields;
  auto values = std::array{std::move(bounds.first), std::move(bounds.second)};
  const auto names = std::array<std::string_view, 2>{
      "start",
      range.op == ast::binary_op::range_inclusive ? "last" : "end"};
  for (size_t i = 0; i < names.size(); ++i) {
    if (values[i] == nullptr) {
      continue; // `a..` is a `range_from`, which has no `end`.
    }
    const auto field =
        std::ranges::find(fields, names[i], &semantic::field_shape::name);
    if (field == fields.end()) {
      return fail("missing record: shapes",
                  std::format("`{}` has no field `{}`",
                              src_.types.display(type), names[i]),
                  range.span);
    }
    CORE_TRY(value, exactly(std::move(values[i]), field->type));
    made->field_names.emplace_back(names[i]);
    made->field_indices.push_back(
        static_cast<size_t>(std::distance(fields.begin(), field)));
    made->elements.push_back(std::move(value));
  }
  if (made->elements.size() != fields.size()) {
    return fail("range value",
                std::format("`{}` has fields beyond `start` and `{}`",
                            src_.types.display(type), names[1]),
                range.span);
  }
  return ptr<expr>(std::move(made));
}

auto body_builder::is_range(type_id type) const -> bool {
  const auto &entry = src_.types.entry(src_.types.strip_refinement(type));
  // A session without the standard library has the builtin range types.
  const auto known = entry.kind == type_kind::builtin_generic_kind ||
                     (entry.kind == type_kind::struct_kind &&
                      entry.module_name == "std.traits");
  return known && entry.args.size() == 1 &&
         (entry.name == "range" || entry.name == "closed_range" ||
          entry.name == "range_from");
}

auto body_builder::range_index(const ast::index_expr &index, type_id type,
                               place_access access) -> result<place> {
  // Range-indexing a builtin sequence is addressing, not a call: lowering
  // hands the container and the range to the backends, which build the
  // view. A view the checker counts as `copy` is passed by value; any other
  // container is lent, mutably when the result is a `slice_mut`.
  const auto wants_mut = access == place_access::mutate_elements ||
                         src_.types.is_mut_view(type);
  CORE_TRY(object, place_of(*index.object, wants_mut
                                               ? place_access::mutate_elements
                                               : place_access::read));
  CORE_TRY(p, read_through(std::move(object), through_of(*index.object),
                           index.object->span));
  const auto container = p.type();
  const auto by_value = src_.types.is_view(container) && is_copy(container);
  // A range of a `slice` only reads, whatever is done with it.
  if (wants_mut && !by_value && src_.types.is_view(type)) {
    type = src_.types.builtin_generic(
        "slice_mut", {src_.types.entry(type).args.front()});
  }
  const auto is_mut = src_.types.is_mut_view(type);
  auto args = ptr_vec<expr>{};
  if (by_value) {
    args.push_back(use_of(std::move(p), index.span));
  } else {
    CORE_TRY(lent, lend(std::move(p), 0, src_.types.ref_to(container, is_mut),
                        index.span));
    args.push_back(std::move(lent));
  }
  auto name = std::string{};
  if (const auto *key = ast::without_groups(index.key());
      key != nullptr && key->kind == ast::node_kind::binary_expr &&
      ast::is_range(ast::cast<const ast::binary_expr>(*key).op)) {
    const auto &range = ast::cast<const ast::binary_expr>(*key);
    CORE_TRY(bounds, range_bounds(range));
    args.push_back(std::move(bounds.first));
    if (bounds.second != nullptr) {
      args.push_back(std::move(bounds.second));
    }
    // `a..=b` keeps `b` as written: the view includes it, and `b + 1` could
    // overflow.
    name = range.rhs == nullptr ? "range_view_from"
           : range.op == ast::binary_op::range_inclusive
               ? "range_view_inclusive"
               : "range_view";
  } else {
    CORE_TRY(key_type, type_of(*index.key()));
    CORE_TRY(held, operand_value(*index.key(), strip_refs(key_type)));
    args.push_back(std::move(held));
    name = "range_view_by";
  }
  auto view =
      intrinsic_call(std::move(name), type, std::move(args), {}, index.span);
  // A mutable view lends its container as `at_mut` lends a collection.
  return is_mut ? accessed(std::move(view)) : temporary(std::move(view));
}

auto body_builder::tuple_of(const ast::tuple_expr &tuple) -> result<ptr<expr>> {
  CORE_TRY(type, type_of(tuple));
  const auto elements = src_.types.entry(type).args;
  if (src_.types.entry(type).kind != type_kind::tuple_kind ||
      elements.size() != tuple.elements.size()) {
    return fail("tuple_expr", "the type is not a tuple of this length",
                tuple.span);
  }
  auto made = make_node<aggregate_init>(node_kind::tuple_init, tuple.span, type);
  for (std::size_t i = 0; i < elements.size(); ++i) {
    if (tuple.elements[i] == nullptr) {
      return fail("tuple_expr", "an element is missing", tuple.span);
    }
    CORE_TRY(value, value_as(*tuple.elements[i], elements[i]));
    made->elements.push_back(std::move(value));
  }
  return ptr<expr>(std::move(made));
}

auto body_builder::array_value(const ast::array_expr &array, type_id type)
    -> result<ptr<expr>> {
  const auto entry = src_.types.entry(type);
  if (entry.kind != type_kind::array_kind) {
    return fail("array_expr",
                std::format("an array literal of type `{}`",
                            src_.types.display(type)),
                array.span);
  }
  auto made = make_node<aggregate_init>(node_kind::array_init, array.span, type);
  if (array.fill_value != nullptr) {
    if (!entry.array_size.has_value()) {
      // A length that is a value parameter of the template (`[v; n]`).
      auto length = value_param_length(type);
      if (length == nullptr) {
        return fail("array_expr", "a fill with no constant length",
                    array.span);
      }
      length->span = array.span;
      CORE_TRY(value, value_as(*array.fill_value, entry.result));
      made->elements.push_back(std::move(value));
      made->count = std::move(length);
      return ptr<expr>(std::move(made));
    }
    CORE_TRY(value, value_as(*array.fill_value, entry.result));
    made->elements.push_back(std::move(value));
    made->repeat = *entry.array_size;
    return ptr<expr>(std::move(made));
  }
  for (const auto &element : array.elements) {
    if (element == nullptr) {
      return fail("array_expr", "an element is missing", array.span);
    }
    CORE_TRY(value, value_as(*element, entry.result));
    made->elements.push_back(std::move(value));
  }
  return ptr<expr>(std::move(made));
}

auto body_builder::value_param_length(type_id array_type) -> ptr<value_param> {
  const auto entry = src_.types.entry(array_type);
  if (entry.args.size() != 1) {
    return nullptr;
  }
  const auto &slot = src_.types.entry(entry.args.front());
  if (slot.kind != type_kind::symbolic_value_kind ||
      slot.value.constant != 0 || slot.value.terms.size() != 1 ||
      slot.value.terms.front().coeff != 1) {
    return nullptr;
  }
  const auto identity = semantic::poly_var_identity(slot.value.terms.front().var);
  if (!identity.has_value() ||
      src_.types.entry(type_id{*identity}).kind != type_kind::type_param_kind ||
      !src_.types.entry(type_id{*identity}).is_value_param) {
    return nullptr;
  }
  auto made = make_node<value_param>(source_span{}, src_.types.usize_type());
  made->param = type_id{*identity};
  made->name = semantic::poly_var_spelling(slot.value.terms.front().var);
  return made;
}

auto body_builder::array_of(const ast::array_expr &array) -> result<ptr<expr>> {
  CORE_TRY(type, type_of(array));
  if (const auto fill = src_.settled(src_.runtime_fill_dispatches, &array);
      fill.has_value()) {
    return runtime_fill_of(array, (*fill));
  }
  if (const auto found = src_.settled(src_.array_literal_conversions, &array);
      found.has_value()) {
    CORE_TRY(array_type, settle((*found).array_type, array.span));
    CORE_TRY(inner, array_value(array, array_type));
    CORE_TRY(target, callee_of((*found).callee, array.span));
    const auto params = src_.types.entry(target.signature).args;
    if (params.size() != 1) {
      return fail("missing record: array_literal_conversions",
                  "the conversion does not take one parameter", array.span);
    }
    auto args = ptr_vec<expr>{};
    CORE_TRY(converted, exactly(std::move(inner), params[0]));
    args.push_back(std::move(converted));
    return direct_call(std::move(target), std::move(args), array.span);
  }
  return array_value(array, type);
}

auto body_builder::struct_of(const ast::struct_expr &literal)
    -> result<ptr<expr>> {
  CORE_TRY(type, type_of(literal));
  const auto *shape = find_shape(src_, type);
  if (shape == nullptr) {
    return fail("missing record: shapes",
                std::format("no shape for `{}`", src_.types.display(type)),
                literal.span);
  }
  const auto fields = shape->fields;
  auto made =
      make_node<aggregate_init>(node_kind::struct_init, literal.span, type);
  // Source order: each initializer is evaluated where it is written; its
  // position in the declaration is recorded beside it.
  for (const auto &init : literal.fields) {
    const auto field = std::ranges::find(fields, init.name,
                                         &semantic::field_shape::name);
    if (field == fields.end()) {
      return fail("missing record: shapes",
                  std::format("`{}` has no field `{}`",
                              src_.types.display(type), init.name),
                  init.span);
    }
    if (init.value != nullptr) {
      CORE_TRY(value, value_as(*init.value, field->type));
      made->elements.push_back(std::move(value));
    } else {
      auto name = init.name;
      if (const auto copy = src_.settled(src_.generic_lambda_refs, &init);
          copy.has_value()) {
        name = copy_name(init.name, *(*copy));
      }
      const auto local = lookup(name);
      if (!local.has_value()) {
        return fail("struct_expr",
                    std::format("shorthand `{}` names no local", init.name),
                    init.span);
      }
      auto p = place{};
      p.root.kind = place_root::origin::local;
      p.root.symbol = local->symbol;
      p.root.name = init.name;
      p.root.type = local->type;
      auto element = use_of(std::move(p), init.span);
      if (!same_here(element->type, field->type)) {
        const auto record = src_.settled(src_.shorthand_conversions, &init);
        if (!record.has_value()) {
          return fail("missing record: shorthand_conversions",
                      std::format("`{}` used as `{}` with no recorded "
                                  "conversion",
                                  src_.types.display(element->type),
                                  src_.types.display(field->type)),
                      init.span);
        }
        CORE_TRY(converted, apply_conversion(std::move(element), field->type,
                                             record->kind));
        element = std::move(converted);
      }
      made->elements.push_back(std::move(element));
    }
    made->field_names.push_back(init.name);
    made->field_indices.push_back(
        static_cast<std::size_t>(field - fields.begin()));
  }
  if (made->elements.size() != fields.size()) {
    return fail("struct_expr", "a literal that does not name every field once",
                literal.span);
  }
  return checked_construction(ptr<expr>(std::move(made)));
}

auto body_builder::where_of(const ast::where_expr &where) -> result<ptr<expr>> {
  CORE_TRY(type, type_of(where));
  if (where.inner == nullptr) {
    return fail("where_expr", "no inner expression", where.span);
  }
  push_scope();
  auto made = make_node<block>(where.span, type);
  for (const auto &binding : where.bindings) {
    if (binding.value == nullptr) {
      pop_scope();
      return fail("where_expr", "a binding has no value", binding.span);
    }
    auto value = value_of(*binding.value);
    if (!value.has_value()) {
      pop_scope();
      return std::unexpected(value.error());
    }
    auto bound = make_node<let>(binding.span);
    bound->type = (*value)->type;
    bound->name = binding.name;
    bound->symbol = declare(binding.name, bound->type);
    scopes_.back().at(binding.name).hides_copy = (*value)->hides_copy();
    bound->value = std::move(*value);
    // The drop schedule names a `where` binding by the binding.
    bound->binding_key = key_of(&binding);
    made->statements.push_back(std::move(bound));
  }
  auto inner = value_as(*where.inner, type);
  pop_scope();
  if (!inner.has_value()) {
    return std::unexpected(inner.error());
  }
  made->result = std::move(*inner);
  return ptr<expr>(std::move(made));
}

auto body_builder::value_of(const ast::expr &source) -> result<ptr<expr>> {
  auto made = value_of_node(source);
  if (made.has_value()) {
    if ((*made)->key == node_key::none) {
      (*made)->key = key_of(&source);
    }
    if (const auto recorded = src_.node_types.find(&source);
        recorded != src_.node_types.end() &&
        src_.hides_copy(recorded->second)) {
      (*made)->opaque = recorded->second;
    }
  }
  return made;
}

auto body_builder::value_of_node(const ast::expr &source)
    -> result<ptr<expr>> {
  if (const auto rewritten = src_.settled(src_.spliced_fragments, &source);
      rewritten.has_value()) {
    if (const auto *fragment = ast::as<const ast::expr>((*rewritten))) {
      return value_of(*fragment);
    }
  }
  if (source.has_error) {
    return fail("error node", "the expression carries a parse error",
                source.span);
  }
  if (const auto *folded = static_fold(source)) {
    return reified(*folded, source.span);
  }
  if (const auto function = src_.function_lambdas.find(&source);
      function != src_.function_lambdas.end()) {
    return lambda_of(*function->second);
  }
  switch (source.kind) {
  case ast::node_kind::group_expr: {
    const auto &group = ast::cast<const ast::group_expr>(source);
    if (group.inner == nullptr) {
      return fail("group_expr", "empty parentheses", source.span);
    }
    return value_of(*group.inner);
  }
  case ast::node_kind::literal_expr:
    return literal_of(ast::cast<const ast::literal_expr>(source));
  case ast::node_kind::ident_expr:
    return ident_value(ast::cast<const ast::ident_expr>(source));
  case ast::node_kind::binary_expr:
    return binary_of(ast::cast<const ast::binary_expr>(source));
  case ast::node_kind::unary_expr:
    return unary_of(ast::cast<const ast::unary_expr>(source));
  case ast::node_kind::lambda_expr:
    return lambda_of(ast::cast<const ast::lambda_expr>(source));
  case ast::node_kind::interpolated_string_expr:
    return interpolation_of(
        ast::cast<const ast::interpolated_string_expr>(source));
  case ast::node_kind::await_expr:
    return await_of(ast::cast<const ast::await_expr>(source));
  case ast::node_kind::async_expr:
    return task_block_of(source, ast::cast<const ast::async_expr>(source).body,
                         source.span);
  case ast::node_kind::on_expr: {
    CORE_TRY(type, type_of(source));
    return on_task_of(ast::cast<const ast::on_expr>(source), type);
  }
  case ast::node_kind::crew_expr: {
    const auto &crew = ast::cast<const ast::crew_expr>(source);
    CORE_TRY(type, type_of(source));
    return crew_of(&source, crew.name, crew.body, source.span, type);
  }
  case ast::node_kind::call_expr:
    return call_of(ast::cast<const ast::call_expr>(source));
  case ast::node_kind::field_expr: {
    if (auto folded = static_value(source)) {
      return std::move(*folded);
    }
    CORE_TRY(p, place_of(source));
    return use_of(std::move(p), source.span);
  }
  case ast::node_kind::module_path_expr: {
    if (auto folded = static_value(source)) {
      return std::move(*folded);
    }
    if (const auto found = src_.settled(src_.resolved_fn_values, &source);
        found.has_value()) {
      return function_ref_of((*found), source.span);
    }
    CORE_TRY(p, place_of(source));
    return use_of(std::move(p), source.span);
  }
  case ast::node_kind::index_expr: {
    const auto &index = ast::cast<const ast::index_expr>(source);
    if (const auto found =
            index_callee(index, &semantic::place_record::index_at);
        found.has_value() && index.object != nullptr &&
        index.key() != nullptr) {
      CORE_TRY(type, type_of(source));
      if (!(index_callee(index, &semantic::place_record::at_ref).has_value() &&
            takes_element(index, type))) {
        CORE_TRY(called, dispatch_call((*found), *index.object, {index.key()},
                                       source.span));
        return exactly(std::move(called), type);
      }
    }
    CORE_TRY(p, place_of(source));
    return use_of(std::move(p), source.span);
  }
  case ast::node_kind::block_expr: {
    const auto &block_ast = ast::cast<const ast::block_expr>(source);
    CORE_TRY(type, type_of(source));
    CORE_TRY(made, block_of(block_ast.stmts, source.span, type));
    return ptr<core::expr>(std::move(made));
  }
  case ast::node_kind::if_expr: {
    const auto &if_ast = ast::cast<const ast::if_expr>(source);
    if (if_ast.branches.empty()) {
      return fail("if_expr", "no branches", source.span);
    }
    CORE_TRY(type, type_of(source));
    return if_of(if_ast.branches, if_ast.else_body, 0, source.span, type);
  }
  case ast::node_kind::match_expr: {
    const auto &match_ast = ast::cast<const ast::match_expr>(source);
    if (match_ast.subject == nullptr) {
      return fail("match_expr", "no subject", source.span);
    }
    CORE_TRY(type, type_of(source));
    return match_of(*match_ast.subject, match_ast.arms, source.span, type);
  }
  case ast::node_kind::tuple_expr:
    return tuple_of(ast::cast<const ast::tuple_expr>(source));
  case ast::node_kind::array_expr:
    return array_of(ast::cast<const ast::array_expr>(source));
  case ast::node_kind::struct_expr:
    return struct_of(ast::cast<const ast::struct_expr>(source));
  case ast::node_kind::cast_expr: {
    const auto &cast_ast = ast::cast<const ast::cast_expr>(source);
    if (cast_ast.operand == nullptr) {
      return fail("cast_expr", "no operand", source.span);
    }
    CORE_TRY(type, type_of(source));
    CORE_TRY(operand_type, type_of(*cast_ast.operand));
    if (is_open_scalar(type) || is_open_scalar(operand_type)) {
      return fail("open cast (deferred to instances)",
                  std::format("a cast from `{}` to `{}` is decided per "
                              "instance",
                              src_.types.display(operand_type),
                              src_.types.display(type)),
                  source.span);
    }
    CORE_TRY(operand,
             operand_value(*cast_ast.operand, strip_refs(operand_type)));
    auto made = make_node<cast>(source.span, type);
    made->operand = std::move(operand);
    return ptr<core::expr>(std::move(made));
  }
  case ast::node_kind::where_expr:
    return where_of(ast::cast<const ast::where_expr>(source));
  case ast::node_kind::for_expr:
    return comprehension_of(ast::cast<const ast::for_expr>(source));
  case ast::node_kind::try_expr:
    return try_of(ast::cast<const ast::try_expr>(source));
  case ast::node_kind::or_else_expr:
    return or_else_of(ast::cast<const ast::or_else_expr>(source));
  case ast::node_kind::quote_expr:
    return quote_of(ast::cast<const ast::quote_expr>(source));
  case ast::node_kind::static_expr: {
    if (auto value = static_value(source)) {
      return std::move(*value);
    }
    // Compile-time code runs the operand where it stands.
    const auto &inner = ast::cast<const ast::static_expr>(source);
    if (compile_time_ && inner.operand != nullptr) {
      return value_of(*inner.operand);
    }
    if (!open_params_.empty()) {
      CORE_TRY(type, type_of(source));
      return intrinsic_call("static_value", type, {}, {}, source.span);
    }
    return fail("missing record: static_values",
                "a `static` expression with no value", source.span);
  }
  default:
    return fail(kind_name(source.kind), "an expression with no core form",
                source.span);
  }
}

// ==========================================================================
//  Calls
// ==========================================================================

auto body_builder::recorded_args(const semantic::resolved_callee &resolved)
    -> std::vector<type_id> {
  auto args = resolved.template_args;
  // An implicit generic's call is recorded at its leaves.
  if (!implicit_leaves_.params.empty()) {
    for (auto &arg : args) {
      arg = semantic::detail::substitute_type(src_.types, src_.settle_type,
                                              implicit_leaves_,
                                              src_.settle_type(arg));
    }
  }
  return args;
}

auto body_builder::callee_of(const semantic::resolved_callee &resolved,
                             source_span span) -> result<callee> {
  if (resolved.decl == nullptr) {
    return fail("missing record: resolved_callees", "a callee with no decl",
                span);
  }
  if (resolved.bound.has_value()) {
    return trait_method_callee(resolved, span);
  }
  // Inside a template, a callee that is itself a template (the template
  // itself included) is called at the arguments the checker recorded, in
  // this body's parameters (`template_args`), and its signature is restated
  // under them. A call it recorded none for is solved per instance only.
  // A symbolic instance is in this body's parameters already.
  const std::vector<type_id> *template_params = nullptr;
  const auto symbolic = src_.symbolic_instances.contains(resolved.decl);
  if (templates_ != nullptr && !generic_params_.empty()) {
    if (const auto found = templates_->find(resolved.decl);
        found != templates_->end()) {
      if (!symbolic && resolved.template_args.size() != found->second.size()) {
        return fail("missing record: resolved_callees (deferred to instances)",
                    std::format("a generic body calls the template `{}` with "
                                "no recorded arguments; only its instances "
                                "record them",
                                resolved.decl->name),
                    span);
      }
      template_params = &found->second;
    }
  }
  // A template callee's signature is read in its own parameters, which are
  // open there and not in this body.
  auto saved_open = std::optional<std::unordered_set<type_id>>{};
  if (template_params != nullptr) {
    saved_open = std::exchange(
        open_params_, std::unordered_set<type_id>(template_params->begin(),
                                                  template_params->end()));
  }
  // An implicit generic callee's signature is in its own leaves.
  auto saved_leaves = std::optional<semantic::detail::instance_subst>{};
  if (template_params != nullptr) {
    if (const auto implicit = src_.implicit_signatures.find(resolved.decl);
        implicit != src_.implicit_signatures.end()) {
      auto leaves = semantic::detail::instance_subst{};
      for (const auto &[leaf, param] : implicit->second.open_params) {
        const auto settled = src_.settle_type(leaf);
        // A callee checked against its bounds has its leaves bound to its
        // parameters.
        if (settled == param) {
          leaves.params.insert_or_assign(leaf, param);
          continue;
        }
        if (src_.types.entry(settled).kind != type_kind::type_var_kind) {
          return fail("implicit parameter defaulted (deferred to instances)",
                      std::format("the callee `{}`'s `{}` was settled to "
                                  "`{}` by a default after its body was "
                                  "probed",
                                  resolved.decl->name,
                                  src_.types.display(param),
                                  src_.types.display(settled)),
                      span);
        }
        leaves.params.insert_or_assign(settled, param);
      }
      saved_leaves = std::exchange(implicit_leaves_, std::move(leaves));
    }
  }
  auto sig_result = signature_of(*resolved.decl);
  if (saved_leaves.has_value()) {
    implicit_leaves_ = std::move(*saved_leaves);
  }
  if (saved_open.has_value()) {
    open_params_ = std::move(*saved_open);
  }
  if (!sig_result.has_value()) {
    auto why = std::move(sig_result.error());
    // The callee's parameters are open because this call names no instance.
    if (why.unsettled == unsettled_part::type) {
      why.span = span;
    }
    return std::unexpected(std::move(why));
  }
  const auto &sig = *sig_result;
  auto target = callee{};
  target.signature = sig.fn_type;
  if (template_params != nullptr) {
    target.generic_args = symbolic ? generic_params_ : recorded_args(resolved);
    target.signature = template_signature(src_.types, sig.fn_type,
                                          *template_params,
                                          target.generic_args);
  }
  target.receiver = sig.receiver;
  target.owner_module = resolved.owner_module;
  target.impl_target = resolved.impl_target_type;
  target.trait = resolved.trait;
  target.name = resolved.impl_target_type.empty()
                    ? resolved.decl->name
                    : std::format("{}::{}", resolved.impl_target_type,
                                  resolved.decl->name);
  if (resolved.decl->modifiers.is_intrinsic) {
    target.kind = callee::form::intrinsic;
    return target;
  }
  target.name = src_.function_name(*resolved.decl, resolved.owner_module,
                                   std::move(target.name));
  target.kind = callee::form::function;
  target.decl = resolved.decl;
  if (const auto tmpl = src_.settled(src_.instance_templates, resolved.decl);
      tmpl.has_value()) {
    target.instance_of = (*tmpl);
    if (const auto args =
            src_.settled(src_.instance_generic_args, resolved.decl)) {
      target.generic_args = *args;
    }
  }
  target.declared = declared_signature_of(
      target.instance_of != nullptr ? *target.instance_of : *resolved.decl);
  return target;
}

auto body_builder::default_argument(
    const callee &target, std::size_t index, const ast::expr &recorded,
    type_id param, std::optional<semantic::param_passing> passing)
    -> result<ptr<expr>> {
  if (std::ranges::contains(defaults_being_read_, &recorded)) {
    return std::unexpected(failure{
        .construct = "default value",
        .detail = std::format("a default value of `{}` needs itself",
                              target.decl != nullptr ? target.decl->name
                                                     : target.name),
        .span = recorded.span,
        .unsettled = unsettled_part::endless_default});
  }
  defaults_being_read_.push_back(&recorded);
  auto built = read_default(target, index, recorded, param, passing);
  defaults_being_read_.pop_back();
  return built;
}

auto body_builder::read_default(
    const callee &target, std::size_t index, const ast::expr &recorded,
    type_id param, std::optional<semantic::param_passing> passing)
    -> result<ptr<expr>> {
  // An instance has a copy of its template's defaults, checked at its
  // arguments.
  if (target.instance_of != nullptr && target.decl != nullptr &&
      index < target.decl->params.size() &&
      index < target.instance_of->params.size() &&
      target.instance_of->params[index].default_value.get() == &recorded) {
    const auto *own = target.decl->params[index].default_value.get();
    return argument(own != nullptr ? *own : recorded, param, passing);
  }
  if (target.decl == nullptr) {
    return argument(recorded, param, passing);
  }
  // Inside a template the callee can be a template too, or a trait's method
  // that a bound gives. Its default is written in the callee's parameters, so
  // it is read under the arguments of this call.
  auto params = std::vector<type_id>{};
  auto args = std::vector<type_id>{};
  if (target.kind == callee::form::trait_method) {
    if (const auto declared =
            src_.settled(src_.trait_method_signatures, target.decl)) {
      params = declared->generic_params;
    }
    args.push_back(target.self_type);
    args.insert(args.end(), target.trait_args.begin(), target.trait_args.end());
    args.insert(args.end(), target.generic_args.begin(),
                target.generic_args.end());
  } else if (templates_ != nullptr) {
    if (const auto found = templates_->find(target.decl);
        found != templates_->end()) {
      params = found->second;
    }
    args = target.generic_args;
  }
  if (params.empty() || params.size() != args.size()) {
    return argument(recorded, param, passing);
  }
  auto leaves = arguments_for(src_.types, params, args);
  auto saved_scope = std::exchange(
      default_scope_, default_value_scope{.params = std::move(params),
                                          .args = std::move(args),
                                          .depth = scopes_.size()});
  auto saved_leaves = std::exchange(implicit_leaves_, std::move(leaves));
  auto built = argument(recorded, param, passing);
  implicit_leaves_ = std::move(saved_leaves);
  default_scope_ = std::move(saved_scope);
  return built;
}

auto body_builder::default_value_param(const ast::ident_expr &ident)
    -> std::optional<result<ptr<expr>>> {
  if (!default_scope_.has_value()) {
    return std::nullopt;
  }
  for (auto depth = scopes_.size(); depth > default_scope_->depth; --depth) {
    if (scopes_[depth - 1].contains(ident.name)) {
      return std::nullopt;
    }
  }
  const auto &names = default_scope_->params;
  const auto at = std::ranges::find_if(names, [&](type_id candidate) -> bool {
    const auto &entry = src_.types.entry(candidate);
    return entry.is_value_param && entry.name == ident.name;
  });
  if (at == names.end()) {
    return std::nullopt;
  }
  const auto type = type_of(ident);
  if (!type.has_value()) {
    return std::unexpected(type.error());
  }
  const auto given =
      default_scope_->args[static_cast<std::size_t>(at - names.begin())];
  return value_argument(given, *type, ident.span);
}

auto body_builder::value_argument(type_id given, type_id type, source_span span)
    -> result<ptr<expr>> {
  const auto entry = src_.types.entry(given);
  const auto read = [&](type_id param) -> ptr<expr> {
    auto made = make_node<value_param>(span, type);
    made->param = param;
    made->name = src_.types.entry(param).name;
    return made;
  };
  if (entry.kind == type_kind::type_param_kind) {
    return read(given);
  }
  if (entry.kind != type_kind::const_value_kind &&
      entry.kind != type_kind::symbolic_value_kind) {
    return fail("value argument", "an argument that is not a value", span);
  }
  if (entry.value.is_constant() && type == src_.types.bool_type()) {
    return bool_literal(entry.value.constant != 0, span);
  }
  const auto number = [&](std::int64_t value) -> ptr<expr> {
    auto lit = make_node<literal>(span, type);
    lit->token = token_kind::int_lit;
    lit->spelling = std::to_string(value);
    return lit;
  };
  const auto joined = [&](ast::binary_op op, ptr<expr> lhs,
                          ptr<expr> rhs) -> ptr<expr> {
    auto made = make_node<primitive>(span, type);
    made->binary = op;
    made->operands.push_back(std::move(lhs));
    made->operands.push_back(std::move(rhs));
    return made;
  };
  auto sum = ptr<expr>{};
  for (const auto &term : entry.value.terms) {
    const auto identity = semantic::poly_var_identity(term.var);
    if (!identity.has_value()) {
      return fail("value argument", "a value that names no parameter", span);
    }
    auto part = read(type_id{*identity});
    if (term.coeff != 1) {
      part = joined(ast::binary_op::mul, number(term.coeff), std::move(part));
    }
    sum = sum == nullptr
              ? std::move(part)
              : joined(ast::binary_op::add, std::move(sum), std::move(part));
  }
  if (sum == nullptr) {
    return number(entry.value.constant);
  }
  if (entry.value.constant != 0) {
    const auto negative = entry.value.constant < 0;
    sum = joined(
        negative ? ast::binary_op::sub : ast::binary_op::add, std::move(sum),
        number(negative ? -entry.value.constant : entry.value.constant));
  }
  return sum;
}

auto body_builder::declared_signature_of(const ast::func_decl &decl) const
    -> std::optional<callee::declared_signature> {
  const auto reading = signature_read(src_, decl);
  const auto type_of_node = [&](const ast::node *node) -> type_id {
    const auto found = node == nullptr
                           ? std::nullopt
                           : src_.settled(src_.node_types, node);
    return found.value_or(k_unknown_type);
  };
  const auto implicit = src_.settled(src_.implicit_signatures, &decl);
  const auto has_implicit = implicit.has_value();
  auto out = callee::declared_signature{};
  for (std::size_t i = 0; i < decl.params.size(); ++i) {
    auto type = type_of_node(decl.params[i].pattern.get());
    if (has_implicit && i < implicit->params.size() &&
        implicit->params[i] != k_unknown_type) {
      type = implicit->params[i];
    }
    out.params.push_back(type);
  }
  if (decl.return_type != nullptr) {
    out.result = type_of_node(decl.return_type.get());
  } else if (has_implicit) {
    out.result = implicit->result;
  } else if (const auto inferred =
                 src_.settled(src_.inferred_return_types, &decl)) {
    out.result = *inferred;
  } else {
    return std::nullopt;
  }
  return out;
}

auto body_builder::trait_method_callee(const semantic::resolved_callee &resolved,
                                       source_span span) -> result<callee> {
  const auto &bound = *resolved.bound;
  const auto entry = src_.settled(src_.trait_method_signatures, resolved.decl);
  if (!entry.has_value()) {
    return fail("missing record: trait_method_signatures",
                std::format("the trait method `{}` has no declared signature",
                            resolved.decl->name),
                span);
  }
  const auto &declared = (*entry);
  // The trait's signature, with `Self`, the trait's parameters and the
  // method's own replaced by the bound's subject, its arguments and the
  // call's. A count that does not match is left for the verifier to
  // report (C9).
  auto trait_args = bound.trait_args;
  auto self_type = bound.self_type;
  if (default_scope_.has_value()) {
    // A bound written in the callee's parameters, read in this body's.
    const auto here = [&](type_id type) -> type_id {
      return semantic::detail::substitute_type(src_.types, src_.settle_type,
                                               implicit_leaves_, type);
    };
    self_type = here(self_type);
    std::ranges::transform(trait_args, trait_args.begin(), here);
  }
  auto args = std::vector<type_id>{self_type};
  args.insert(args.end(), trait_args.begin(), trait_args.end());
  const auto own = recorded_args(resolved);
  args.insert(args.end(), own.begin(), own.end());
  auto target = callee{};
  target.kind = callee::form::trait_method;
  target.decl = resolved.decl;
  target.name = resolved.decl->name;
  target.owner_module = declared.owner_module;
  target.trait = declared.trait;
  target.generic_args = own;
  target.self_type = self_type;
  target.trait_args = std::move(trait_args);
  target.signature = template_signature(src_.types, declared.signature,
                                        declared.generic_params, args);
  target.receiver = declared.receiver;
  return target;
}

auto body_builder::direct_call(callee target, ptr_vec<expr> args,
                               source_span span) -> ptr<expr> {
  const auto result_type = src_.types.entry(target.signature).result;
  auto made = make_node<call>(span, result_type);
  made->target = std::move(target);
  made->args = std::move(args);
  return made;
}

auto body_builder::intrinsic_call(std::string name, type_id type,
                                  ptr_vec<expr> args,
                                  std::vector<type_id> generic_args,
                                  source_span span) -> ptr<expr> {
  auto params = std::vector<type_id>{};
  for (const auto &arg : args) {
    params.push_back(arg->type);
  }
  auto target = callee{};
  target.kind = callee::form::intrinsic;
  target.name = std::move(name);
  target.generic_args = std::move(generic_args);
  target.signature = src_.types.fn_of(std::move(params), type);
  return direct_call(std::move(target), std::move(args), span);
}

auto body_builder::lend(place p, std::size_t derefs, type_id param,
                        source_span span) -> result<ptr<expr>> {
  for (std::size_t i = 0; i < derefs; ++i) {
    if (!is_ref(p.type())) {
      return fail("missing record: lendings",
                  std::format("a lending reads through more references than "
                              "`{}` has",
                              src_.types.display(p.type())),
                  span);
    }
    add_deref(p);
  }
  const auto &param_entry = src_.types.entry(param);
  auto made = ptr<expr>{};
  if (param_entry.kind == type_kind::ref_kind) {
    auto lent = make_node<borrow>(span, param);
    lent->of = std::move(p);
    lent->is_mut = param_entry.is_mut;
    lent->inserted = true;
    lent->two_phase = param_entry.is_mut && derefs == 0;
    if (!same_here(lent->of.type(), param_entry.result)) {
      return fail("implicit conversion",
                  std::format("`{}` lent as `{}`",
                              src_.types.display(lent->of.type()),
                              src_.types.display(param)),
                  span);
    }
    made = std::move(lent);
  } else {
    made = use_of(std::move(p), span);
  }
  if (!same_here(made->type, param)) {
    return fail("implicit conversion",
                std::format("`{}` passed as `{}`",
                            src_.types.display(made->type),
                            src_.types.display(param)),
                span);
  }
  return made;
}

auto body_builder::lent_str_place(place p, std::size_t derefs,
                                  source_span span) -> result<place> {
  auto owner = std::move(p);
  for (std::size_t i = 0; i < derefs; ++i) {
    if (!is_ref(owner.type())) {
      break;
    }
    add_deref(owner);
  }
  if (!src_.types.is_owned_string(owner.type())) {
    return fail("missing record: lendings",
                std::format("`{}` lent as a `str`, which only a `string` is",
                            src_.types.display(owner.type())),
                span);
  }
  const auto *as_str = src_.fmt_types.string_as_str;
  if (as_str == nullptr) {
    return fail("missing record: fmt_types",
                "a `string` lent as a `str` with no `string.as_str`", span);
  }
  CORE_TRY(target,
           callee_of(semantic::resolved_callee{.decl = as_str,
                                               .owner_module = "std.string",
                                               .impl_target_type = "string",
                                               .receiver = nullptr,
                                               .trait = nullptr},
                     span));
  const auto params = src_.types.entry(target.signature).args;
  if (params.size() != 1) {
    return fail("missing record: fmt_types",
                "`string.as_str` does not take one parameter", span);
  }
  auto args = ptr_vec<expr>{};
  CORE_TRY(receiver, lend(std::move(owner), 0, params[0], span));
  args.push_back(std::move(receiver));
  return temporary(direct_call(std::move(target), std::move(args), span));
}

auto body_builder::argument(const ast::expr &arg, type_id param,
                            std::optional<semantic::param_passing> passing)
    -> result<ptr<expr>> {
  // An inserted borrow of the argument's place is the one node made from
  // it; anything else came from `value_of`, which named it already.
  auto made = argument_of(arg, param, passing);
  if (made.has_value() && (*made)->key == node_key::none &&
      (*made)->kind == node_kind::borrow &&
      static_cast<const borrow &>(**made).inserted) {
    (*made)->key = key_of(&arg);
  }
  return made;
}

auto body_builder::argument_of(const ast::expr &arg, type_id param,
                               std::optional<semantic::param_passing> passing)
    -> result<ptr<expr>> {
  const auto value_argument = [&]() -> result<ptr<expr>> {
    CORE_TRY(value, value_of(arg));
    if (fits_as_is(*value, param)) {
      return value;
    }
    const auto record = conversion_at(arg);
    if (!record.has_value()) {
      return fail("missing record: conversions",
                  std::format("`{}` passed as `{}` with no recorded conversion",
                              src_.types.display(value->type),
                              src_.types.display(param)),
                  arg.span);
    }
    return apply_conversion(std::move(value), param, record->kind);
  };
  const auto &param_entry = src_.types.entry(param);
  const auto mode =
      passing.value_or(param_entry.kind != type_kind::ref_kind
                           ? semantic::param_passing::by_value
                       : param_entry.is_mut ? semantic::param_passing::mut_ref
                                            : semantic::param_passing::shared_ref);
  if (mode == semantic::param_passing::by_value) {
    return value_argument();
  }
  // A written `&e` / `&mut e`, or an argument already a reference, is passed
  // as it is (a shared reference is copied; `&mut` to `&` reborrows).
  const auto *bare = ast::without_groups(&arg);
  if (bare != nullptr && bare->kind == ast::node_kind::unary_expr) {
    const auto op = ast::cast<const ast::unary_expr>(*bare).op;
    if (op == ast::unary_op::addr_of || op == ast::unary_op::addr_of_mut) {
      return value_argument();
    }
  }
  // One that does not return has no place to lend.
  if (const auto type = src_.settled(src_.node_types, &arg);
      type.has_value() && src_.types.is_never(*type)) {
    return value_of(arg);
  }
  CORE_TRY(p, place_of(arg, mode == semantic::param_passing::mut_ref
                                ? place_access::mutate
                                : place_access::read));
  if (same_here(p.type(), param)) {
    if (mode == semantic::param_passing::shared_ref) {
      return use_of(std::move(p), arg.span);
    }
    return lend(std::move(p), 1, param, arg.span);
  }
  // The checker recorded how the argument becomes the parameter: a place
  // lent to it (a borrow, or a reborrow of what a reference refers to), a
  // `string` lent as its `str` first, or a shared reference passed on.
  const auto record = conversion_at(arg);
  if (!record.has_value()) {
    return fail("missing record: conversions",
                std::format("`{}` passed as `{}` with no recorded conversion",
                            src_.types.display(p.type()),
                            src_.types.display(param)),
                arg.span);
  }
  const auto kind = record->kind;
  using semantic::conversion_kind;
  if (kind == conversion_kind::lend_str) {
    CORE_TRY(lent,
             lent_str_place(std::move(p),
                            semantic::reference_depth(src_.types, record->have),
                            arg.span));
    return lend(std::move(lent), 0, param, arg.span);
  }
  if (is_ref(p.type()) && mode == semantic::param_passing::shared_ref) {
    return apply_conversion(use_of(std::move(p), arg.span), param, kind);
  }
  // A borrow of the place, or a reborrow of what the references it holds
  // refer to: the record's `have` is read through to the parameter's
  // referent.
  const auto have_depth = semantic::reference_depth(src_.types, record->have);
  const auto need_depth = semantic::reference_depth(src_.types, param);
  if (have_depth + 1 < need_depth) {
    // The place is lent once, and each further layer borrows the one below.
    auto first = param;
    for (auto depth = need_depth; depth > have_depth + 1; --depth) {
      first = src_.types.entry(src_.types.strip_refinement(first)).result;
    }
    CORE_TRY(lent, lend(std::move(p), 0, first, arg.span));
    return apply_conversion(std::move(lent), param, conversion_kind::borrow);
  }
  return lend(std::move(p),
              static_cast<std::size_t>(have_depth + 1 - need_depth), param,
              arg.span);
}

auto body_builder::lending_at(const ast::expr &operand)
    -> result<semantic::lending> {
  const auto record = src_.settled(src_.lendings, &operand);
  if (!record.has_value()) {
    return fail("missing record: lendings",
                "a receiver or dispatch operand with no recorded lending",
                operand.span);
  }
  if (record->pending) {
    return fail("unsettled type",
                std::format("a receiver of type `{}`, whose references are "
                            "not known",
                            src_.types.display(record->have)),
                operand.span);
  }
  return *record;
}

auto body_builder::operand_argument(const ast::expr &operand, type_id param)
    -> result<ptr<expr>> {
  // An inserted borrow of the operand's place is the one node made from
  // it; anything else came from `value_of`, which named it already.
  auto made = operand_argument_of(operand, param);
  if (made.has_value() && (*made)->key == node_key::none &&
      (*made)->kind == node_kind::borrow &&
      static_cast<const borrow &>(**made).inserted) {
    (*made)->key = key_of(&operand);
  }
  return made;
}

auto body_builder::operand_argument_of(const ast::expr &operand,
                                       type_id param) -> result<ptr<expr>> {
  if (const auto type = src_.settled(src_.node_types, &operand);
      type.has_value() && src_.types.is_never(*type)) {
    return value_of(operand);
  }
  CORE_TRY(record, lending_at(operand));
  const auto derefs = static_cast<std::size_t>(record.derefs);
  const auto &param_entry = src_.types.entry(param);
  const auto by_ref = param_entry.kind == type_kind::ref_kind;
  // A written `&e`, or an operand passed by value, is its value: read
  // through its references, a `string` lent as its `str`, a `&mut` passed
  // as a `&`.
  const auto *bare = ast::without_groups(&operand);
  const auto written_borrow =
      bare != nullptr && bare->kind == ast::node_kind::unary_expr &&
      (ast::cast<const ast::unary_expr>(*bare).op == ast::unary_op::addr_of ||
       ast::cast<const ast::unary_expr>(*bare).op == ast::unary_op::addr_of_mut);
  if (!by_ref || written_borrow) {
    CORE_TRY(value, value_of(operand));
    if (same_here(value->type, param)) {
      return value;
    }
    using semantic::conversion_kind;
    const auto layers = by_ref ? std::size_t{1} : std::size_t{0};
    const auto kind = record.lends_str  ? conversion_kind::lend_str
                      : derefs < layers ? conversion_kind::borrow
                      : derefs > layers ? conversion_kind::read_through
                                        : conversion_kind::weaken_ref;
    return apply_conversion(std::move(value), param, kind);
  }
  CORE_TRY(p, place_of(operand, param_entry.is_mut ? place_access::mutate
                                                   : place_access::read));
  return lend_place(std::move(p), record, param, operand.span);
}

auto body_builder::lend_place(place p, const semantic::lending &record,
                              type_id param, source_span span)
    -> result<ptr<expr>> {
  const auto derefs = static_cast<std::size_t>(record.derefs);
  if (record.lends_str) {
    CORE_TRY(lent, lent_str_place(std::move(p), derefs, span));
    return lend(std::move(lent), 0, param, span);
  }
  const auto &param_entry = src_.types.entry(param);
  if (param_entry.kind == type_kind::ref_kind && !param_entry.is_mut &&
      derefs > 0) {
    // A shared reference is passed on: read through all but the last.
    for (std::size_t i = 1; i < derefs; ++i) {
      add_deref(p);
    }
    if (same_here(p.type(), param)) {
      return use_of(std::move(p), span);
    }
    return lend(std::move(p), 1, param, span);
  }
  return lend(std::move(p), derefs, param, span);
}

auto body_builder::dispatch_call(const semantic::resolved_callee &resolved,
                                 const ast::expr &receiver,
                                 std::vector<const ast::expr *> rest,
                                 source_span span) -> result<ptr<expr>> {
  CORE_TRY(target, callee_of(resolved, span));
  const auto params = src_.types.entry(target.signature).args;
  if (params.size() != 1 + rest.size()) {
    return fail("missing record: operator_dispatches",
                std::format("`{}` takes {} parameters, the dispatch passes {}",
                            target.name, params.size(), 1 + rest.size()),
                span);
  }
  auto args = ptr_vec<expr>{};
  CORE_TRY(first, operand_argument(receiver, params[0]));
  args.push_back(std::move(first));
  for (std::size_t i = 0; i < rest.size(); ++i) {
    // An operator's other operand is lent as its receiver is; an index key
    // or a stored value is an argument the checker checked.
    auto next = src_.lendings.contains(rest[i])
                    ? operand_argument(*rest[i], params[i + 1])
                    : argument(*rest[i], params[i + 1], std::nullopt);
    if (!next.has_value()) {
      return std::unexpected(next.error());
    }
    args.push_back(std::move(*next));
  }
  return direct_call(std::move(target), std::move(args), span);
}

auto body_builder::builtin_method(const ast::call_expr &call,
                                  const ast::field_expr &field)
    -> std::optional<result<ptr<expr>>> {
  if (field.object == nullptr) {
    return std::nullopt;
  }
  const auto &name = field.field_name;
  if (name != "len" && name != "as_ptr" && name != "as_mut_ptr" &&
      name != "as_bytes" && name != "spawn" && name != "errors" &&
      name != "get" && name != "next" && name != "set") {
    return std::nullopt;
  }
  auto type = type_of(call);
  if (!type.has_value()) {
    return std::unexpected(type.error());
  }
  const auto object_type = src_.settled(src_.node_types, field.object.get());
  if (!object_type.has_value()) {
    return fail("missing record: node_types", "a builtin method's receiver",
                field.span);
  }
  const auto container = strip_refs((*object_type));
  const auto &entry = src_.types.entry(container);
  const auto generic_named = [&](std::string_view generic) {
    return entry.kind == type_kind::builtin_generic_kind &&
           entry.name == generic;
  };
  // The receiver, as a place with its reference layers followed.
  const auto receiver = [&](place_access access =
                                place_access::read) -> result<place> {
    return member_place(*field.object, access);
  };
  const auto by_borrow = [&](bool is_mut) -> result<ptr<expr>> {
    CORE_TRY(p, receiver(is_mut ? place_access::mutate : place_access::read));
    const auto param = src_.types.ref_to(p.type(), is_mut);
    return lend(std::move(p), 0, param, field.span);
  };
  const auto by_value = [&]() -> result<ptr<expr>> {
    CORE_TRY(p, receiver());
    return use_of(std::move(p), field.span);
  };
  const auto one = [&](result<ptr<expr>> arg, std::string op)
      -> result<ptr<expr>> {
    if (!arg.has_value()) {
      return std::unexpected(arg.error());
    }
    auto args = ptr_vec<expr>{};
    args.push_back(std::move(*arg));
    return intrinsic_call(std::move(op), *type, std::move(args), {}, call.span);
  };
  if (auto task = task_method(call, field, *type)) {
    return std::move(*task);
  }
  // The length is known from the type; a receiver that is more than the name
  // of a place is evaluated for what else it does.
  const auto from_type = [&](ptr<expr> length) -> result<ptr<expr>> {
    CORE_TRY(p, receiver());
    if (p.root.kind != place_root::origin::temporary &&
        std::ranges::none_of(p.path, [](const projection &step) -> bool {
          return step.subscript != nullptr;
        })) {
      return length;
    }
    const auto param = src_.types.ref_to(p.type(), false);
    CORE_TRY(lent, lend(std::move(p), 0, param, field.object->span));
    return in_order(std::move(lent), std::move(length), call.span);
  };
  if (name == "len") {
    if (entry.kind == type_kind::array_kind && entry.array_size.has_value()) {
      auto lit = make_node<literal>(call.span, *type);
      lit->token = token_kind::int_lit;
      lit->spelling = std::to_string(*entry.array_size);
      return from_type(std::move(lit));
    }
    if (generic_named("uninit")) {
      // The number of elements is a layout fact (how many slots the buffer
      // holds), which lowering folds to a constant; the core has no layout.
      return from_type(
          intrinsic_call("uninit_len", *type, {}, {container}, call.span));
    }
    return one(src_.types.is_view(container) && is_copy(container) ? by_value() : by_borrow(false),
               "len");
  }
  if (name == "as_ptr" || name == "as_mut_ptr") {
    return one(src_.types.is_view(container) &&
                       is_copy(container)
                   ? by_value()
                   : by_borrow(name == "as_mut_ptr"),
               "container_data");
  }
  if (name == "as_bytes") {
    return one(by_value(), "as_bytes");
  }
  if (name == "next" && generic_named("generator")) {
    return one(by_borrow(true), "generator_next");
  }
  return std::nullopt;
}

auto body_builder::function_value(const ast::expr &source, type_id fn_type)
    -> result<ptr<expr>> {
  // Calling a function value does not consume it (C4). A temporary is
  // passed as it is; a place is lent: a copy of it when it is already a
  // `&fn`, else a borrow of the `fn` behind its reference layers.
  CORE_TRY(p, place_of(source));
  const auto shared = src_.types.ref_to(fn_type, false);
  if (p.root.kind == place_root::origin::temporary && p.path.empty() &&
      (p.type() == fn_type || p.type() == shared)) {
    return std::move(p.root.value);
  }
  if (p.type() == shared) {
    return use_of(std::move(p), source.span);
  }
  CORE_TRY(callee, read_through(std::move(p), through_of(source), source.span));
  p = std::move(callee);
  if (p.type() != fn_type) {
    return fail("implicit conversion",
                std::format("calling a `{}` as `{}`",
                            src_.types.display(p.type()),
                            src_.types.display(fn_type)),
                source.span);
  }
  auto lent = make_node<borrow>(source.span, shared);
  lent->of = std::move(p);
  lent->inserted = true;
  return ptr<expr>(std::move(lent));
}

auto body_builder::call_of(const ast::call_expr &call) -> result<ptr<expr>> {
  if (!src_.unused_receiver_calls.contains(&call)) {
    return call_alone(call);
  }
  // The method takes no `self`. The value it is called on is a statement of
  // its own before the call: a new one is dropped there, a place is only read.
  const auto *member = ast::called_member(call);
  if (member == nullptr || member->object == nullptr) {
    return fail("missing record: unused_receiver_calls",
                "a call of a method without `self` on no value", call.span);
  }
  const auto &receiver = *member->object;
  CORE_TRY(before, unused_value(receiver));
  CORE_TRY(value, call_alone(call));
  return in_order(std::move(before), std::move(value), call.span);
}

auto body_builder::in_order(ptr<expr> first, ptr<expr> value, source_span span)
    -> ptr<expr> {
  auto made = make_node<block>(span, value->type);
  const auto first_span = first->span;
  made->statements.push_back(expr_stmt_of(std::move(first), first_span));
  made->result = std::move(value);
  return made;
}

auto body_builder::unused_value(const ast::expr &source) -> result<ptr<expr>> {
  CORE_TRY(type, type_of(source));
  if (src_.types.is_never(type)) {
    return value_of(source);
  }
  CORE_TRY(p, receiver_place(source, place_access::read));
  const auto param = src_.types.ref_to(p.type(), false);
  return lend(std::move(p), 0, param, source.span);
}

auto body_builder::call_alone(const ast::call_expr &call)
    -> result<ptr<expr>> {
  if (call.callee == nullptr) {
    return fail("call_expr", "no callee", call.span);
  }
  CORE_TRY(type, type_of(call));
  const auto &lowering = src_;
  if (const auto reflected = src_.settled(lowering.type_param_reflections, &call);
      reflected.has_value()) {
    auto lit = make_node<literal>(call.span, type);
    lit->token = token_kind::string_lit;
    lit->spelling = encode_string_literal((*reflected).type_name);
    return ptr<expr>(std::move(lit));
  }
  if (const auto folded = src_.settled(lowering.reflection_folds, &call);
      folded.has_value()) {
    return reified((*folded), call.span);
  }
  if (const auto query = src_.settled(lowering.type_queries, &call);
      query.has_value() && !open_params_.empty()) {
    CORE_TRY(subject, settle((*query).subject, call.span));
    return intrinsic_call(std::format("type_{}", (*query).method), type, {},
                          {subject}, call.span);
  }
  if (const auto folded = src_.settled(lowering.folded_comptime_calls, &call);
      folded.has_value()) {
    return reified((*folded), call.span);
  }
  // A `static def` call in a block `static for`, folded in each iteration.
  if (const auto *folded = static_fold(call)) {
    return reified(*folded, call.span);
  }
  if (lowering.stack_buffers.contains(&call)) {
    return intrinsic_call("stack_buffer", type, {}, {type}, call.span);
  }
  if (const auto cast_to = src_.settled(lowering.ptr_casts, &call);
      cast_to.has_value()) {
    if (call.args.size() != 1 || call.args[0].value == nullptr) {
      return fail("call_expr", "`ptr_cast` has no operand", call.span);
    }
    CORE_TRY(target, settle((*cast_to), call.span));
    // The record holds the pointer type the cast makes; the operation's
    // type operand is what it points at.
    const auto &target_entry = src_.types.entry(target);
    if (target_entry.kind != type_kind::ptr_kind) {
      return fail("missing record: ptr_casts",
                  std::format("the cast makes a `{}`, not a raw pointer",
                              src_.types.display(target)),
                  call.span);
    }
    const auto pointee = target_entry.result;
    CORE_TRY(operand, value_of(*call.args[0].value));
    auto args = ptr_vec<expr>{};
    args.push_back(std::move(operand));
    return intrinsic_call("ptr_cast", type, std::move(args), {pointee},
                          call.span);
  }
  if (lowering.slice_from_raw_parts_calls.contains(&call)) {
    if (call.args.size() != 2 || call.args[0].value == nullptr ||
        call.args[1].value == nullptr) {
      return fail("call_expr", "`slice_from_raw_parts` needs two operands",
                  call.span);
    }
    auto args = ptr_vec<expr>{};
    for (const auto &arg : call.args) {
      CORE_TRY(value, value_of(*arg.value));
      args.push_back(std::move(value));
    }
    // The checker types a shared `slice[T]` from a `*mut T` too; the
    // pointer is then read as the `*T` that view needs.
    const auto &result_entry = src_.types.entry(type);
    const auto &pointer = src_.types.entry(args[0]->type);
    const auto shared_view =
        (result_entry.kind == type_kind::builtin_generic_kind &&
         result_entry.name == "slice") ||
        (result_entry.kind == type_kind::builtin_kind &&
         result_entry.name == "str");
    if (shared_view && pointer.kind == type_kind::ptr_kind && pointer.is_mut) {
      CORE_TRY(shared, convert(std::move(args[0]),
                               src_.types.ptr_to(pointer.result, false),
                               *call.args[0].value));
      args[0] = std::move(shared);
    }
    return intrinsic_call("slice_from_raw_parts", type, std::move(args), {},
                          call.span);
  }
  if (const auto query = src_.settled(lowering.layout_queries, &call);
      query.has_value()) {
    if ((*query).operand == k_unknown_type ||
        (*query).operand == k_error_type) {
      return std::unexpected(
          failure{.construct = "unsettled type",
                  .detail = "nothing here says which type this asks about",
                  .span = call.span,
                  .unsettled = unsettled_part::type});
    }
    CORE_TRY(operand, settle((*query).operand, call.span));
    const auto *name =
        (*query).kind == semantic::layout_query_kind::size_of ? "size_of"
        : (*query).kind == semantic::layout_query_kind::align_of
            ? "align_of"
            : "needs_drop";
    return intrinsic_call(name, type, {}, {operand}, call.span);
  }
  const auto resolved = src_.settled(src_.resolved_callees, &call);
  if (const auto *member = ast::called_member(call);
      member != nullptr && !resolved.has_value()) {
    const auto &field = *member;
    if (const auto *object = ast::as<const ast::ident_expr>(field.object.get());
        object != nullptr && object->name == "expr") {
      if (comptime::fragment_builder::is_builder(field.field_name)) {
        return fragment_builder_of(call, field.field_name, type);
      }
      return fail("quote builder", "a quote in run-time code", call.span);
    }
    // A field may share a builtin method's name; the checker gave the callee
    // a function type of its own only when it is the field that is called.
    const auto callee_type = src_.settled(src_.node_types, call.callee.get());
    const auto calls_value =
        callee_type.has_value() &&
        src_.types.entry(strip_refs(*callee_type)).kind == type_kind::fn_kind;
    if (!calls_value) {
      if (auto built = builtin_method(call, field)) {
        return std::move(*built);
      }
    }
    if (!calls_value && !generic_params_.empty()) {
      // A method reached through a bound, or on a type that mentions a
      // parameter: the template leaves which method it is to the instances.
      return fail("missing record: resolved_callees (deferred to instances)",
                  std::format("the method `{}` is resolved per instance",
                              field.field_name),
                  call.span);
    }
  }
  if (call.callee->kind == ast::node_kind::ident_expr) {
    const auto &ident = ast::cast<const ast::ident_expr>(*call.callee);
    if (is_variant_ident(ident)) {
      auto args = std::vector<const ast::expr *>{};
      for (const auto &arg : call.args) {
        if (arg.value == nullptr || arg.name.has_value()) {
          return fail("call_expr", "a named variant payload", arg.span);
        }
        args.push_back(arg.value.get());
      }
      return variant_of(ident.name, type, args, call.span);
    }
    if (semantic::is_builtin_scalar_name(ident.name) && call.args.size() == 1 &&
        call.args.front().value != nullptr &&
        !call.args.front().name.has_value() &&
        !src_.node_types.contains(call.callee.get())) {
      const auto &operand_ast = *call.args.front().value;
      CORE_TRY(operand_type, type_of(operand_ast));
      if (is_open_scalar(type) || is_open_scalar(operand_type)) {
        return fail("open cast (deferred to instances)",
                    std::format("a conversion from `{}` to `{}` is decided "
                                "per instance",
                                src_.types.display(operand_type),
                                src_.types.display(type)),
                    call.span);
      }
      CORE_TRY(operand, operand_value(operand_ast, strip_refs(operand_type)));
      auto made = make_node<cast>(call.span, type);
      made->operand = std::move(operand);
      return ptr<expr>(std::move(made));
    }
  }

  // The callee, and the receiver when it is a method call.
  auto target = callee{};
  const ast::expr *receiver_ast = nullptr;
  if (resolved.has_value()) {
    CORE_TRY(found, callee_of((*resolved), call.span));
    target = std::move(found);
    receiver_ast = (*resolved).receiver;
  } else if (const auto named =
                 src_.settled(src_.resolved_fn_values, call.callee.get());
             named.has_value() &&
             (call.callee->kind == ast::node_kind::ident_expr ||
              call.callee->kind == ast::node_kind::module_path_expr) &&
             !src_.generic_lambda_refs.contains(
                 call.callee.get())) {
    CORE_TRY(found, callee_of((*named), call.span));
    target = std::move(found);
  } else {
    const auto callee_type = src_.settled(src_.node_types, call.callee.get());
    if (!callee_type.has_value() ||
        src_.types.entry(strip_refs((*callee_type))).kind !=
            type_kind::fn_kind) {
      // A method is found once its receiver's type is told.
      if (const auto *field = ast::called_member(call);
          field != nullptr && field->object != nullptr) {
        CORE_CHECK(type_of(*field->object));
      }
      return fail("missing record: resolved_callees",
                  "a call with no resolved callee and no `fn` type", call.span);
    }
    if (const auto *ident = ast::as<const ast::ident_expr>(call.callee.get());
        ident != nullptr && !lookup(ident->name).has_value() &&
        !src_.generic_lambda_refs.contains(ident) &&
        !src_.static_values.contains(ident) &&
        !src_.static_global_refs.contains(ident)) {
      return fail("missing record: resolved_callees",
                  std::format("bare call of `{}`, which names no local and "
                              "has no callee record",
                              ident->name),
                  call.span);
    }
    CORE_TRY(fn_type, settle(strip_refs(*callee_type), call.span));
    CORE_TRY(fn_value, function_value(*call.callee, fn_type));
    target.kind = callee::form::value;
    target.signature = fn_type;
    target.value = std::move(fn_value);
  }

  const auto params = src_.types.entry(target.signature).args;
  auto args = ptr_vec<expr>{};
  auto offset = std::size_t{0};
  if (receiver_ast != nullptr) {
    if (params.empty()) {
      return fail("missing record: resolved_callees",
                  "a method call to a callee with no parameters", call.span);
    }
    const auto &first = src_.types.entry(params[0]);
    CORE_TRY(owner, receiver_place(*receiver_ast,
                                   first.kind == type_kind::ref_kind && first.is_mut
                                       ? place_access::mutate
                                       : place_access::read));
    // The checker recorded how the receiver reaches the parameter.
    CORE_TRY(record, lending_at(*receiver_ast));
    auto lent = record.lends_str
                    ? lent_str_place(std::move(owner), record.derefs,
                                     receiver_ast->span)
                    : result<place>(std::move(owner));
    if (!lent.has_value()) {
      return std::unexpected(lent.error());
    }
    CORE_TRY(receiver, lend(std::move(*lent),
                            record.lends_str ? 0 : record.derefs, params[0],
                            receiver_ast->span));
    args.push_back(std::move(receiver));
    args.back()->key = key_of(receiver_ast);
    offset = 1;
  }
  if (const auto mapping = src_.settled(src_.call_argument_mappings, &call);
      mapping.has_value()) {
    const auto &map = (*mapping);
    if (map.args_by_param.size() + offset != params.size()) {
      return fail("missing record: call_argument_mappings",
                  std::format("{} mapped arguments for {} parameters",
                              map.args_by_param.size() + offset, params.size()),
                  call.span);
    }
    for (std::size_t i = 0; i < map.args_by_param.size(); ++i) {
      const auto *arg = map.args_by_param[i];
      const auto passing =
          i < map.passing_by_param.size()
              ? std::optional{map.passing_by_param[i]}
              : std::nullopt;
      if (arg == nullptr) {
        const auto *recorded = i < map.defaults_by_param.size()
                                   ? map.defaults_by_param[i]
                                   : nullptr;
        if (recorded == nullptr) {
          return fail("missing record: call_argument_mappings",
                      "an omitted argument with no default", call.span);
        }
        auto given = default_argument(target, offset + i, *recorded,
                                      params[offset + i], passing);
        if (!given.has_value() && defaults_being_read_.empty() &&
            given.error().unsettled == unsettled_part::endless_default) {
          // Reported where this function starts it: the default can be in
          // another file.
          given.error().span = call.span;
        }
        CORE_TRY(value, std::move(given));
        args.push_back(std::move(value));
        continue;
      }
      CORE_TRY(value, argument(*arg, params[offset + i], passing));
      args.push_back(std::move(value));
    }
  } else {
    if (call.args.size() + offset != params.size()) {
      return fail("missing record: call_argument_mappings",
                  std::format("{} arguments for {} parameters",
                              call.args.size() + offset, params.size()),
                  call.span);
    }
    for (std::size_t i = 0; i < call.args.size(); ++i) {
      if (call.args[i].value == nullptr || call.args[i].name.has_value()) {
        return fail("call_expr", "a named argument of a function value",
                    call.args[i].span);
      }
      CORE_TRY(value,
               argument(*call.args[i].value, params[offset + i], std::nullopt));
      args.push_back(std::move(value));
    }
  }
  return direct_call(std::move(target), std::move(args), call.span);
}

} // namespace cinder::core
