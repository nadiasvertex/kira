#include "src/hir/reference_check.h"

#include <format>
#include <map>
#include <ranges>
#include <string>
#include <utility>

#include "src/hir/traversal.h"

namespace cinder::hir {
namespace {

using semantic::type_id;
using semantic::type_kind;

class checker {
public:
  checker(const ptr_vec<hir_module> &modules, const semantic::type_table &types)
      : types_(types) {
    for (const auto &module : modules) {
      for (const auto &function : module->functions) {
        functions_.emplace(std::pair{module->module_name, function->name},
                           function.get());
      }
    }
  }

  auto run(const ptr_vec<hir_module> &modules)
      -> std::vector<reference_violation> {
    for (const auto &module : modules) {
      module_ = module->module_name;
      file_id_ = module->file_id;
      for (const auto &function : module->functions) {
        function_ = function.get();
        symbol_types_.clear();
        return_type_ = function->is_coroutine() ? semantic::k_unknown_type
                                                : function->return_type;
        if (function->body != nullptr) {
          collect_symbol_types(*function->body);
          walk(*function->body);
        }
      }
    }
    return std::move(out_);
  }

private:
  const semantic::type_table &types_;
  std::map<std::pair<std::string, std::string>, const hir_function *>
      functions_;
  std::string module_;
  std::optional<file_id_type> file_id_;
  const hir_function *function_ = nullptr;
  /// What a `return` here must produce: the enclosing function's, or the
  /// innermost lambda's. Unknown for a generator, whose `return` carries no
  /// value of the declared type.
  type_id return_type_ = semantic::k_unknown_type;
  std::vector<reference_violation> out_;
  /// Each local's type, as its references spell it.
  std::map<symbol_id, type_id> symbol_types_;

  auto collect_symbol_types(const hir_node &node) -> void {
    if (node.kind == hir_node_kind::hir_local_ref) {
      const auto &ref = dynamic_cast<const hir_local_ref &>(node);
      if (!types_.is_unknown(ref.type)) {
        symbol_types_.emplace(ref.symbol, ref.type);
      }
    }
    for_each_child(const_cast<hir_node &>(node), [this](auto &child) -> void {
      collect_symbol_types(*child);
    });
  }

  [[nodiscard]] auto is_ref(type_id type) const -> bool {
    return !types_.is_unknown(type) &&
           types_.entry(type).kind == type_kind::ref_kind;
  }


  auto report(source_span span, std::string what) -> void {
    out_.push_back(reference_violation{
        .module = module_,
        .function = function_ != nullptr ? function_->name : std::string{},
        .file_id = file_id_,
        .span = span,
        .what = std::move(what)});
  }

  auto projection(const hir_expr &object, std::string_view what) -> void {
    if (is_ref(object.type)) {
      report(object.span, std::format("{} through `{}` with no explicit deref",
                                      what, types_.spelling(object.type)));
    }
  }

  /// A value flowing into a destination of type `want`.
  auto flows(const hir_expr &value, type_id want, std::string_view where)
      -> void {
    if (types_.is_unknown(want) || types_.is_unknown(value.type)) {
      return;
    }
    if (is_ref(want) != is_ref(value.type)) {
      report(value.span,
             std::format("{}: `{}` flows where `{}` is expected", where,
                         types_.spelling(value.type), types_.spelling(want)));
    }
  }

  [[nodiscard]] auto callee_of(const hir_call &call) const
      -> const hir_function * {
    if (call.callee == nullptr ||
        call.callee->kind != hir_node_kind::hir_local_ref) {
      return nullptr;
    }
    const auto &ref = dynamic_cast<const hir_local_ref &>(*call.callee);
    const auto found = functions_.find(
        std::pair{ref.owner_module.value_or(module_), ref.name});
    return found != functions_.end() ? found->second : nullptr;
  }

  auto walk(const hir_node &node) -> void {
    switch (node.kind) {
    case hir_node_kind::hir_field:
      projection(*dynamic_cast<const hir_field &>(node).object, "field access");
      break;
    case hir_node_kind::hir_tuple_index:
      projection(*dynamic_cast<const hir_tuple_index &>(node).object,
                 "tuple projection");
      break;
    case hir_node_kind::hir_variant_payload:
      projection(*dynamic_cast<const hir_variant_payload &>(node).object,
                 "payload projection");
      break;
    case hir_node_kind::hir_index:
      projection(*dynamic_cast<const hir_index &>(node).object, "indexing");
      break;
    case hir_node_kind::hir_container_data:
      projection(*dynamic_cast<const hir_container_data &>(node).object,
                 "a container's data pointer");
      break;
    case hir_node_kind::hir_container_len:
      projection(*dynamic_cast<const hir_container_len &>(node).object,
                 "a container's length");
      break;
    case hir_node_kind::hir_generator_next:
      projection(*dynamic_cast<const hir_generator_next &>(node).object,
                 "a generator step");
      break;
    case hir_node_kind::hir_coroutine_cancel:
      projection(*dynamic_cast<const hir_coroutine_cancel &>(node).object,
                 "a generator drop");
      break;
    case hir_node_kind::hir_closure_drop:
      projection(*dynamic_cast<const hir_closure_drop &>(node).object,
                 "a closure drop");
      break;
    case hir_node_kind::hir_str_decode_scalar:
      projection(*dynamic_cast<const hir_str_decode_scalar &>(node).object,
                 "a string decode");
      break;
    case hir_node_kind::hir_str_scalar_width:
      projection(*dynamic_cast<const hir_str_scalar_width &>(node).object,
                 "a string decode");
      break;
    case hir_node_kind::hir_match:
      projection(*dynamic_cast<const hir_match &>(node).subject,
                 "a match subject");
      break;
    case hir_node_kind::hir_while_let:
      projection(*dynamic_cast<const hir_while_let &>(node).subject,
                 "a `while let` subject");
      break;
    case hir_node_kind::hir_let_else:
      projection(*dynamic_cast<const hir_let_else &>(node).initializer,
                 "a `let ... else` subject");
      break;
    case hir_node_kind::hir_call: {
      const auto &call = dynamic_cast<const hir_call &>(node);
      if (call.callee != nullptr && call.target == nullptr) {
        projection(*call.callee, "a call");
      }
      if (const auto *callee = callee_of(call);
          callee != nullptr && callee->params.size() == call.args.size()) {
        for (std::size_t i = 0; i < call.args.size(); ++i) {
          if (call.args[i] != nullptr) {
            flows(*call.args[i], callee->params[i].type,
                  std::format("argument {} of `{}`", i, callee->name));
          }
        }
      }
      break;
    }
    case hir_node_kind::hir_return: {
      const auto &ret = dynamic_cast<const hir_return &>(node);
      if (ret.value != nullptr && function_ != nullptr) {
        flows(*ret.value, return_type_, "returned value");
      }
      break;
    }
    case hir_node_kind::hir_lambda: {
      // A `return` in a lambda body leaves the lambda, so it answers to the
      // lambda's result type, not the enclosing function's.
      const auto saved = std::exchange(
          return_type_, dynamic_cast<const hir_lambda &>(node).return_type);
      for_each_child(const_cast<hir_node &>(node),
                     [this](auto &child) -> void { walk(*child); });
      return_type_ = saved;
      return;
    }
    case hir_node_kind::hir_let: {
      const auto &let = dynamic_cast<const hir_let &>(node);
      if (const auto found = symbol_types_.find(let.symbol);
          found != symbol_types_.end() && let.initializer != nullptr) {
        flows(*let.initializer, found->second,
              std::format("initializer of `{}`", let.name));
      }
      break;
    }
    case hir_node_kind::hir_assign: {
      const auto &assign = dynamic_cast<const hir_assign &>(node);
      if (assign.target != nullptr && assign.value != nullptr) {
        flows(*assign.value, assign.target->type, "assigned value");
      }
      break;
    }
    default:
      break;
    }
    // The traversal helper hands out mutable slots; nothing here writes.
    for_each_child(const_cast<hir_node &>(node),
                   [this](auto &child) -> void { walk(*child); });
  }
};

/// Whether `type` is a type parameter itself, so whether it is a reference
/// is not known until an instance says what it is.
auto is_bare_param(const semantic::type_table &types, type_id type) -> bool {
  const auto kind = types.entry(type).kind;
  return kind == type_kind::type_param_kind ||
         kind == type_kind::param_app_kind;
}

/// Whether `expr` is `xs[a..b]` or `xs[r]` with a range `r`: a new view of `xs`, not a place inside it.
[[nodiscard]] auto is_range_index(const hir_expr &expr) -> bool {
  if (expr.kind != hir_node_kind::hir_index) {
    return false;
  }
  const auto &index = dynamic_cast<const hir_index &>(expr);
  if (index.by_range_value) {
    return true;
  }
  if (index.index == nullptr ||
      index.index->kind != hir_node_kind::hir_binary) {
    return false;
  }
  const auto op = dynamic_cast<const hir_binary &>(*index.index).op;
  return op == ast::binary_op::range || op == ast::binary_op::range_inclusive;
}

[[nodiscard]] auto is_place(const hir_expr &expr) -> bool {
  switch (expr.kind) {
  case hir_node_kind::hir_index:
    return !is_range_index(expr);
  case hir_node_kind::hir_local_ref:
  // A reified static: reading it must not move its value into a temporary
  // that is then dropped.
  case hir_node_kind::hir_global_ref:
  case hir_node_kind::hir_field:
  case hir_node_kind::hir_tuple_index:
  case hir_node_kind::hir_variant_payload:
    return true;
  case hir_node_kind::hir_unary:
    return dynamic_cast<const hir_unary &>(expr).op == ast::unary_op::deref;
  default:
    return false;
  }
}

class rewriter {
public:
  rewriter(const core::program_facts &facts,
           const std::function<symbol_id()> &mint)
      : types_(facts.types()), mint_(mint) {}

  auto run(hir_function &function) -> void {
    returns_.push_back(function.is_coroutine() ? semantic::k_unknown_type
                                               : function.return_type);
    if (function.body != nullptr) {
      visit(*function.body);
    }
    returns_.pop_back();
  }

private:
  const semantic::type_table &types_;
  const std::function<symbol_id()> &mint_;
  std::vector<type_id> returns_;

  [[nodiscard]] auto is_ref(type_id type) const -> bool {
    return !types_.is_unknown(type) &&
           types_.entry(type).kind == type_kind::ref_kind;
  }

  /// `expr` read through every reference it is: `*expr`, `**expr`, ...
  auto deref(ptr<hir_expr> expr) -> ptr<hir_expr> {
    while (expr != nullptr && is_ref(expr->type)) {
      const auto referent = types_.entry(expr->type).result;
      const auto span = expr->span;
      expr = ptr<hir_expr>(hir::make<hir_unary>(
          span, referent, ast::unary_op::deref, std::move(expr)));
    }
    return expr;
  }

  /// `&expr`, a reference as mutable as `want`; a value that is not a place
  /// is stored first. Such a value needs no drop: lowering has named the ones
  /// that do (`core_lowerer::temporary_place`), and the storage verifier
  /// rejects one left without an owner. The reference is to `expr`'s own type:
  /// a callee shared by every instance of a generic impl (a trait default)
  /// writes `want` in the impl's parameters, which name no type here.
  auto borrow(ptr<hir_expr> expr, type_id want) -> ptr<hir_expr> {
    const auto span = expr->span;
    const auto is_mut = types_.entry(want).is_mut;
    const auto op =
        is_mut ? ast::unary_op::addr_of_mut : ast::unary_op::addr_of;
    if (!types_.is_unknown(expr->type)) {
      want =
          const_cast<semantic::type_table &>(types_).ref_to(expr->type, is_mut);
    }
    if (is_place(*expr)) {
      return ptr<hir_expr>(
          hir::make<hir_unary>(span, want, op, std::move(expr)));
    }
    const auto symbol = mint_();
    const auto value_type = expr->type;
    auto stmts = ptr_vec<hir_node>{};
    stmts.push_back(ptr<hir_node>(hir::make<hir_let>(
        span, symbol, std::string("<borrowed>"), std::move(expr))));
    auto place = ptr<hir_expr>(hir::make<hir_local_ref>(
        span, value_type, symbol, std::string("<borrowed>")));
    stmts.push_back(ptr<hir_node>(hir::make<hir_expr_stmt>(
        span, ptr<hir_expr>(
                  hir::make<hir_unary>(span, want, op, std::move(place))))));
    return ptr<hir_expr>(
        hir::make<hir_block>(span, want, std::move(stmts)));
  }

  /// `slot` made to agree with a destination of type `want` on being a
  /// reference.
  auto coerce(ptr<hir_expr> &slot, type_id want) -> void {
    // Whether a value is a reference is its type's head; only a bare type
    // parameter leaves that open.
    if (slot == nullptr || types_.is_unknown(want) ||
        types_.is_unknown(slot->type) || is_bare_param(types_, want) ||
        is_bare_param(types_, slot->type)) {
      return;
    }
    const auto want_ref = is_ref(want);
    const auto have_ref = is_ref(slot->type);
    if (want_ref && !have_ref) {
      slot = borrow(std::move(slot), want);
    } else if (!want_ref && have_ref) {
      slot = deref(std::move(slot));
    }
  }

  /// Dereferences a pattern subject that is a reference, and retypes the
  /// subject symbol's uses (and the patterns' subject types) inside `node`.
  auto match_through(hir_node &node, ptr<hir_expr> &subject, symbol_id symbol)
      -> void {
    if (subject == nullptr || !is_ref(subject->type)) {
      return;
    }
    const auto old_type = subject->type;
    subject = deref(std::move(subject));
    retype(node, symbol, old_type, subject->type, subject.get());
  }

  auto retype(hir_node &node, symbol_id symbol, type_id from, type_id to,
              const hir_expr *skip) -> void {
    if (&node == skip) {
      return;
    }
    if (node.kind == hir_node_kind::hir_local_ref) {
      auto &ref = dynamic_cast<hir_local_ref &>(node);
      if (ref.symbol == symbol && ref.type == from) {
        ref.type = to;
      }
    }
    if (auto *pattern = dynamic_cast<hir_pattern *>(&node);
        pattern != nullptr && pattern->subject_type == from) {
      pattern->subject_type = to;
    }
    for_each_child(node, [&](auto &child) -> void {
      retype(*child, symbol, from, to, skip);
    });
  }

  /// Stores the operand of `&value` in a local when it is not a place, so
  /// the borrow points at a local: `&*{let t = value; &t}`. Backends then
  /// treat it like any other borrowed local. In a coroutine that matters: a
  /// borrowed local lives in the state block, which a suspension does not
  /// reach, and its entry is reused each time the `let` runs.
  auto store_borrowed_value(hir_unary &unary) -> void {
    auto &slot = unary.operand;
    if (slot == nullptr || is_place(*slot) || types_.is_unknown(slot->type)) {
      return;
    }
    const auto type = slot->type;
    const auto span = slot->span;
    const auto ref = const_cast<semantic::type_table &>(types_).ref_to(
        type, unary.op == ast::unary_op::addr_of_mut);
    // One deref, not `deref`'s loop: the value may itself be a reference.
    slot = ptr<hir_expr>(hir::make<hir_unary>(span, type, ast::unary_op::deref,
                                              borrow(std::move(slot), ref)));
  }

  auto project(ptr<hir_expr> &object) -> void {
    if (object != nullptr && is_ref(object->type)) {
      object = deref(std::move(object));
    }
  }

  [[nodiscard]] auto param_types(const hir_call &call) const
      -> std::vector<type_id> {
    auto out = std::vector<type_id>{};
    if (call.target != nullptr) {
      if (types_.is_unknown(call.target_signature)) {
        return out;
      }
      const auto &signature = types_.entry(call.target_signature);
      out.assign(signature.args.begin(), signature.args.end());
      return out;
    }
    if (call.callee == nullptr || types_.is_unknown(call.callee->type)) {
      return out;
    }
    auto callee_type = call.callee->type;
    while (is_ref(callee_type)) {
      callee_type = types_.entry(callee_type).result;
    }
    const auto &entry = types_.entry(callee_type);
    if (entry.kind == type_kind::fn_kind) {
      out.assign(entry.args.begin(), entry.args.end());
    }
    return out;
  }

  auto visit(hir_node &node) -> void {
    if (node.kind == hir_node_kind::hir_lambda) {
      auto &lambda = dynamic_cast<hir_lambda &>(node);
      returns_.push_back(lambda.return_type);
      if (lambda.body != nullptr) {
        visit(*lambda.body);
      }
      returns_.pop_back();
      if (lambda.drop_glue != nullptr) {
        visit(*lambda.drop_glue);
      }
      return;
    }
    // A `match`/`while let`/`let ... else` on a reference matches what it
    // refers to: the subject is dereferenced once, and every use of the
    // subject's own symbol (the patterns' projections) sees the value.
    switch (node.kind) {
    case hir_node_kind::hir_match: {
      auto &match = dynamic_cast<hir_match &>(node);
      match_through(node, match.subject, match.subject_symbol);
      break;
    }
    case hir_node_kind::hir_while_let: {
      auto &loop = dynamic_cast<hir_while_let &>(node);
      match_through(node, loop.subject, loop.subject_symbol);
      break;
    }
    case hir_node_kind::hir_let_else: {
      auto &let = dynamic_cast<hir_let_else &>(node);
      match_through(node, let.initializer, let.subject_symbol);
      break;
    }
    default:
      break;
    }
    for_each_child(node, [this](auto &child) -> void { visit(*child); });
    switch (node.kind) {
    case hir_node_kind::hir_field: {
      auto &field = dynamic_cast<hir_field &>(node);
      project(field.object);
      return;
    }
    case hir_node_kind::hir_unary: {
      auto &unary = dynamic_cast<hir_unary &>(node);
      if ((unary.op == ast::unary_op::addr_of ||
           unary.op == ast::unary_op::addr_of_mut) &&
          unary.operand != nullptr) {
        store_borrowed_value(unary);
      }
      return;
    }
    case hir_node_kind::hir_container_data:
      project(dynamic_cast<hir_container_data &>(node).object);
      return;
    case hir_node_kind::hir_container_len:
      project(dynamic_cast<hir_container_len &>(node).object);
      return;
    case hir_node_kind::hir_generator_next:
      project(dynamic_cast<hir_generator_next &>(node).object);
      return;
    case hir_node_kind::hir_coroutine_cancel:
      project(dynamic_cast<hir_coroutine_cancel &>(node).object);
      return;
    case hir_node_kind::hir_closure_drop:
      project(dynamic_cast<hir_closure_drop &>(node).object);
      return;
    case hir_node_kind::hir_str_decode_scalar:
      project(dynamic_cast<hir_str_decode_scalar &>(node).object);
      return;
    case hir_node_kind::hir_str_scalar_width:
      project(dynamic_cast<hir_str_scalar_width &>(node).object);
      return;
    case hir_node_kind::hir_tuple_index: {
      auto &element = dynamic_cast<hir_tuple_index &>(node);
      project(element.object);
      return;
    }
    case hir_node_kind::hir_variant_payload:
      project(dynamic_cast<hir_variant_payload &>(node).object);
      return;
    case hir_node_kind::hir_index: {
      auto &index = dynamic_cast<hir_index &>(node);
      project(index.object);
      return;
    }
    case hir_node_kind::hir_call: {
      auto &call = dynamic_cast<hir_call &>(node);
      // Calling through a `&fn(...)` calls the function value it refers to.
      if (call.target == nullptr) {
        project(call.callee);
      }
      const auto params = param_types(call);
      if (params.size() == call.args.size()) {
        for (std::size_t i = 0; i < params.size(); ++i) {
          coerce(call.args[i], params[i]);
        }
      }
      return;
    }
    case hir_node_kind::hir_struct_init:
      for (auto &field : dynamic_cast<hir_struct_init &>(node).fields) {
        coerce(field.value, field.declared);
      }
      return;
    case hir_node_kind::hir_tuple: {
      auto &tuple = dynamic_cast<hir_tuple &>(node);
      if (!types_.is_unknown(tuple.type) &&
          types_.entry(tuple.type).kind == type_kind::tuple_kind) {
        const auto elements = types_.entry(tuple.type).args;
        if (elements.size() == tuple.elements.size()) {
          for (std::size_t i = 0; i < elements.size(); ++i) {
            coerce(tuple.elements[i], elements[i]);
          }
        }
      }
      return;
    }
    case hir_node_kind::hir_array_init: {
      auto &array = dynamic_cast<hir_array_init &>(node);
      if (!types_.is_unknown(array.type)) {
        const auto &entry = types_.entry(array.type);
        const auto element = entry.kind == type_kind::array_kind
                                 ? entry.result
                                 : semantic::k_unknown_type;
        for (auto &value : array.elements) {
          coerce(value, element);
        }
        coerce(array.fill_value, element);
      }
      return;
    }
    case hir_node_kind::hir_variant_init: {
      // `option` and `result` spell their payload types in their own type
      // arguments; a user sum's payloads are not recorded here yet.
      auto &init = dynamic_cast<hir_variant_init &>(node);
      if (types_.is_unknown(init.type) || init.args.size() != 1) {
        return;
      }
      const auto &entry = types_.entry(init.type);
      if (entry.kind != type_kind::builtin_generic_kind) {
        return;
      }
      if (entry.name == "option" && init.variant_name == "some" &&
          !entry.args.empty()) {
        coerce(init.args[0], entry.args[0]);
      } else if (entry.name == "result" && entry.args.size() == 2) {
        coerce(init.args[0],
               init.variant_name == "ok" ? entry.args[0] : entry.args[1]);
      }
      return;
    }
    case hir_node_kind::hir_return: {
      auto &value = dynamic_cast<hir_return &>(node).value;
      if (value != nullptr && !returns_.empty()) {
        coerce(value, returns_.back());
      }
      return;
    }
    case hir_node_kind::hir_assign: {
      auto &assign = dynamic_cast<hir_assign &>(node);
      if (assign.target != nullptr) {
        coerce(assign.value, assign.target->type);
      }
      return;
    }
    default:
      return;
    }
  }
};

} // namespace

auto make_references_explicit(hir_function &function,
                              const core::program_facts &facts,
                              const std::function<symbol_id()> &mint) -> void {
  rewriter(facts, mint).run(function);
}

auto find_implicit_references(const ptr_vec<hir_module> &modules,
                              const semantic::type_table &types)
    -> std::vector<reference_violation> {
  return checker(modules, types).run(modules);
}

} // namespace cinder::hir
