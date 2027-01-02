#include "src/core/print.h"

#include <algorithm>
#include <format>
#include <map>
#include <regex>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace cinder::core {

namespace {

auto flag(bool b) -> std::string_view { return b ? "yes" : "no"; }

auto present(const void *p) -> std::string_view {
  return p != nullptr ? "set" : "null";
}

/// `name` with every address in it (`big#0x7f...`) spelled `#addr`: a sort
/// key that does not depend on where a synthesized name's node was allocated.
auto without_addresses(const std::string &name) -> std::string {
  static const auto address = std::regex("#0x[0-9a-f]+");
  return std::regex_replace(name, address, "#addr");
}

auto kind_name(node_kind k) -> std::string_view {
  switch (k) {
  case node_kind::literal: return "literal";
  case node_kind::use: return "use";
  case node_kind::borrow: return "borrow";
  case node_kind::call: return "call";
  case node_kind::function_ref: return "function_ref";
  case node_kind::primitive: return "primitive";
  case node_kind::cast: return "cast";
  case node_kind::tuple_init: return "tuple_init";
  case node_kind::array_init: return "array_init";
  case node_kind::struct_init: return "struct_init";
  case node_kind::variant_init: return "variant_init";
  case node_kind::lambda: return "lambda";
  case node_kind::block: return "block";
  case node_kind::if_expr: return "if";
  case node_kind::match_expr: return "match";
  case node_kind::await_expr: return "await";
  case node_kind::host_call: return "host_call";
  case node_kind::value_param: return "value_param";
  case node_kind::let: return "let";
  case node_kind::assign: return "assign";
  case node_kind::expr_stmt: return "expr_stmt";
  case node_kind::while_loop: return "while";
  case node_kind::break_stmt: return "break";
  case node_kind::continue_stmt: return "continue";
  case node_kind::return_stmt: return "return";
  case node_kind::yield_stmt: return "yield";
  case node_kind::contract_check: return "contract_check";
  case node_kind::borrow_end_check: return "borrow_end_check";
  }
  return "?";
}

auto step_name(projection::step s) -> std::string_view {
  switch (s) {
  case projection::step::field: return "field";
  case projection::step::tuple_element: return "tuple_element";
  case projection::step::variant_payload: return "variant_payload";
  case projection::step::deref: return "deref";
  case projection::step::element: return "element";
  }
  return "?";
}

auto root_name(place_root::origin o) -> std::string_view {
  switch (o) {
  case place_root::origin::local: return "local";
  case place_root::origin::global: return "global";
  case place_root::origin::temporary: return "temporary";
  }
  return "?";
}

auto callee_form_name(callee::form f) -> std::string_view {
  switch (f) {
  case callee::form::function: return "function";
  case callee::form::value: return "value";
  case callee::form::intrinsic: return "intrinsic";
  case callee::form::trait_method: return "trait_method";
  }
  return "?";
}

auto receiver_name(receiver_mode m) -> std::string_view {
  switch (m) {
  case receiver_mode::none: return "none";
  case receiver_mode::shared: return "shared";
  case receiver_mode::exclusive: return "exclusive";
  case receiver_mode::by_value: return "by_value";
  case receiver_mode::consuming: return "consuming";
  }
  return "?";
}

auto use_mode_name(use::mode m) -> std::string_view {
  return m == use::mode::copy ? "copy" : "move";
}

auto binding_mode_name(pattern_binding::mode m) -> std::string_view {
  switch (m) {
  case pattern_binding::mode::copy: return "copy";
  case pattern_binding::mode::move: return "move";
  case pattern_binding::mode::alias: return "alias";
  }
  return "?";
}

auto capture_mode_name(capture::mode m) -> std::string_view {
  switch (m) {
  case capture::mode::copy: return "copy";
  case capture::mode::move: return "move";
  case capture::mode::borrow: return "borrow";
  case capture::mode::borrow_mut: return "borrow_mut";
  }
  return "?";
}

auto unbound_name(pattern_test::unbound u) -> std::string_view {
  switch (u) {
  case pattern_test::unbound::none: return "none";
  case pattern_test::unbound::whole: return "whole";
  case pattern_test::unbound::unnamed_fields: return "unnamed_fields";
  }
  return "?";
}

auto test_form_name(pattern_test::form f) -> std::string_view {
  switch (f) {
  case pattern_test::form::any: return "any";
  case pattern_test::form::literal: return "literal";
  case pattern_test::form::range: return "range";
  case pattern_test::form::variant: return "variant";
  case pattern_test::form::tuple: return "tuple";
  case pattern_test::form::record: return "record";
  case pattern_test::form::array: return "array";
  case pattern_test::form::deref: return "deref";
  case pattern_test::form::any_of:
    return "any_of";
  }
  return "?";
}

auto match_form_name(match_form f) -> std::string_view {
  switch (f) {
  case match_form::match: return "match";
  case match_form::if_let: return "if_let";
  case match_form::while_let: return "while_let";
  case match_form::let_pattern: return "let_pattern";
  case match_form::or_else: return "or_else";
  case match_form::try_operator: return "try_operator";
  case match_form::for_element: return "for_element";
  case match_form::for_next: return "for_next";
  case match_form::for_option: return "for_option";
  }
  return "?";
}

auto coroutine_name(coroutine_kind k) -> std::string_view {
  switch (k) {
  case coroutine_kind::none: return "none";
  case coroutine_kind::generator: return "generator";
  case coroutine_kind::task: return "task";
  }
  return "?";
}

auto clause_name(contract_check::clause c) -> std::string_view {
  switch (c) {
  case contract_check::clause::pre: return "pre";
  case contract_check::clause::post: return "post";
  case contract_check::clause::invariant: return "invariant";
  }
  return "?";
}

/// Prints one function's nodes. Holds the per-function symbol numbering.
class printer {
public:
  explicit printer(const semantic::type_table &types) : types_(types) {}

  auto function_text(const function &f) -> std::string {
    out_.clear();
    symbols_.clear();
    keys_.clear();
    handles_.clear();
    next_key_ = 1;
    line(0, "function {}.{}", f.module, f.name);
    line(1, "declared_name={} decl={} instance_of={}", f.declared_name,
         present(f.decl),
         f.instance_of != nullptr
             ? std::format("{}.{}", f.instance_of->module, f.instance_of->name)
             : std::string("null"));
    line(1, "generic_params=[{}]", types_list(f.generic_params));
    if (f.checked_per_instance) {
      line(1, "checked_per_instance");
    } else if (f.ownership_per_instance) {
      line(1, "ownership_per_instance");
    }
    for (const auto &domain : f.domains) {
      line(1, "domain {}=[{}]", types_.spelling(domain.param), types_list(domain.members));
    }
    line(1, "return_type={} body_type={} yield_type={}", type(f.return_type),
         type(f.body_type), type(f.yield_type));
    line(1, "receiver={} coroutine={}",
         receiver_name(f.receiver),
         coroutine_name(f.coroutine));
    line(1, "generated={} compile_time={} expression_body={} start={}",
         flag(f.generated), flag(f.compile_time), flag(f.expression_body),
         key(f.start));
    line(1, "machine={}", flag(f.machine));
    for (const auto &p : f.params) {
      line(1, "param {}", param_text(p));
    }
    if (f.body) {
      line(1, "body");
      node_text(*f.body, 2);
    } else {
      line(1, "body none");
    }
    // The parameters' scope (`function::key`), printed after the body so the
    // body's keys keep the numbers they had before it was printed.
    line(1, "parameters_scope={}", key(f.key));
    return stable(std::move(out_));
  }

  auto static_text(const static_global &s) -> std::string {
    out_.clear();
    symbols_.clear();
    keys_.clear();
    handles_.clear();
    next_key_ = 1;
    line(0, "static {}.{} type={}", s.module, s.name, type(s.type));
    if (const auto *value = s.value(); value != nullptr) {
      node_text(*value, 1);
    }
    return stable(std::move(out_));
  }

private:
  /// A synthesized name carries an address (`big#0x7f...`). Renumber those by
  /// first appearance in the function, so the text does not depend on one.
  static auto stable(std::string text) -> std::string {
    static const auto address = std::regex("#0x[0-9a-f]+");
    auto numbers = std::map<std::string, std::size_t>{};
    auto result = std::string{};
    auto last = std::size_t{0};
    for (auto it = std::sregex_iterator(text.begin(), text.end(), address);
         it != std::sregex_iterator(); ++it) {
      const auto pos = static_cast<std::size_t>(it->position());
      const auto [slot, added] = numbers.try_emplace(it->str(), numbers.size());
      result.append(text, last, pos - last);
      result += std::format("#addr{}", slot->second);
      last = pos + static_cast<std::size_t>(it->length());
    }
    result.append(text, last, std::string::npos);
    return result;
  }

  const semantic::type_table &types_;
  std::string out_;
  std::map<semantic::symbol_id, std::size_t> symbols_;
  /// Node keys (`node::key` and its relatives) and host call subjects,
  /// numbered per function by first appearance. One numbering covers every
  /// kind of key, so the text shows which keys are the same, not only which
  /// are set; the numbers do not depend on the values the emitter gave.
  std::map<node_key, std::size_t> keys_;
  std::map<const void *, std::size_t> handles_;
  std::size_t next_key_ = 1;

  template <typename... Args>
  auto line(int depth, std::format_string<Args...> fmt, Args &&...args)
      -> void {
    out_.append(static_cast<std::size_t>(depth) * 2, ' ');
    out_ += std::format(fmt, std::forward<Args>(args)...);
    out_ += '\n';
  }

  auto type(type_id t) const -> std::string {
    if (t == k_unknown_type) {
      return "<unknown>";
    }
    return types_.spelling(t);
  }

  auto types_list(const std::vector<type_id> &ts) const -> std::string {
    auto s = std::string{};
    for (const auto t : ts) {
      if (!s.empty()) {
        s += ", ";
      }
      s += type(t);
    }
    return s;
  }

  auto sym(semantic::symbol_id id) -> std::string {
    if (id == semantic::k_invalid_symbol_id) {
      return "-";
    }
    const auto [it, inserted] = symbols_.try_emplace(id, symbols_.size());
    return std::format("%{}", it->second);
  }

  /// `k1`, `k2`, ... by first appearance in the function; `-` for null.
  /// Callers that print several keys in one line compute them first, in
  /// order, since argument evaluation order is unspecified.
  auto key(node_key k) -> std::string {
    if (k == node_key::none) {
      return "-";
    }
    const auto [it, inserted] = keys_.try_emplace(k, next_key_);
    next_key_ += inserted ? 1 : 0;
    return std::format("k{}", it->second);
  }

  /// A host call's subject, numbered with the keys.
  auto handle(const void *h) -> std::string {
    if (h == nullptr) {
      return "-";
    }
    const auto [it, inserted] = handles_.try_emplace(h, next_key_);
    next_key_ += inserted ? 1 : 0;
    return std::format("k{}", it->second);
  }

  auto param_text(const param &p) -> std::string {
    const auto symbol = sym(p.symbol);
    const auto origin = key(p.key);
    return std::format("{} {}: {} origin={}", symbol, p.name, type(p.type),
                       origin);
  }

  /// A one-line description of a projection; its subscript prints after it.
  auto step_text(const projection &s, int depth) -> void {
    line(depth, "step {} name={} index={} type={} in_bounds={}",
         step_name(s.kind), s.name, s.index, type(s.type), flag(s.in_bounds));
    if (s.subscript) {
      line(depth + 1, "subscript");
      node_text(*s.subscript, depth + 2);
    }
  }

  auto place_text(const place &p, int depth) -> void {
    line(depth, "place root={} symbol={} name={} module={} type={}",
         root_name(p.root.kind), sym(p.root.symbol), p.root.name,
         p.root.module, type(p.root.type));
    if (p.root.value) {
      line(depth + 1, "root_value");
      node_text(*p.root.value, depth + 2);
    }
    for (const auto &s : p.path) {
      step_text(s, depth + 1);
    }
  }

  auto steps_text(const std::vector<projection> &path, int depth) -> void {
    for (const auto &s : path) {
      step_text(s, depth);
    }
  }

  auto callee_text(const callee &c, int depth) -> void {
    line(depth,
         "callee form={} name={} owner_module={} impl_target={} "
         "trait_name={} decl={} instance_of={}",
         callee_form_name(c.kind), c.name, c.owner_module, c.impl_target,
         c.trait != nullptr ? c.trait->name : std::string{},
         c.decl != nullptr ? c.decl->name : std::string("null"),
         c.instance_of != nullptr ? c.instance_of->name : std::string("null"));
    line(depth + 1, "generic_args=[{}]", types_list(c.generic_args));
    line(depth + 1, "signature={} receiver={}", type(c.signature),
         receiver_name(c.receiver));
    if (c.kind == callee::form::trait_method ||
        c.self_type != k_unknown_type || !c.trait_args.empty()) {
      line(depth + 1, "self_type={} trait_args=[{}]", type(c.self_type),
           types_list(c.trait_args));
    }
    if (c.value) {
      line(depth + 1, "value");
      node_text(*c.value, depth + 2);
    }
  }

  auto test_text(const pattern_test &t, int depth) -> void {
    line(depth, "test {} subject_type={} high_inclusive={} variant_index={} "
                "field_indices=[{}] origin={}",
         test_form_name(t.kind), type(t.subject_type), flag(t.high_inclusive),
         t.variant_index, join_indices(t.field_indices), key(t.key));
    line(depth + 1, "disjoint={} leaves={} named_fields=[{}]", flag(t.disjoint),
         unbound_name(t.leaves), join_names(t.named_fields));
    if (t.low) {
      line(depth + 1, "low");
      node_text(*t.low, depth + 2);
    }
    if (t.high) {
      line(depth + 1, "high");
      node_text(*t.high, depth + 2);
    }
    for (const auto &part : t.parts) {
      test_text(part, depth + 1);
    }
  }

  static auto join_indices(const std::vector<std::size_t> &v) -> std::string {
    auto s = std::string{};
    for (const auto i : v) {
      if (!s.empty()) {
        s += ", ";
      }
      s += std::to_string(i);
    }
    return s;
  }

  static auto join_names(const std::vector<std::string> &v) -> std::string {
    auto s = std::string{};
    for (const auto &name : v) {
      if (!s.empty()) {
        s += ", ";
      }
      s += name;
    }
    return s;
  }

  auto block_text(const block &b, int depth) -> void { node_text(b, depth); }

  auto exprs(const ptr_vec<expr> &v, std::string_view label, int depth)
      -> void {
    for (const auto &e : v) {
      line(depth, "{}", label);
      node_text(*e, depth + 1);
    }
  }

  auto node_text(const node &n, int depth) -> void {
    const auto *e = n.kind >= node_kind::let ? nullptr
                                              : static_cast<const expr *>(&n);
    line(depth, "{}{} origin={} continues={}{}", kind_name(n.kind),
         e != nullptr ? std::format(" : {}", type(e->type)) : std::string{},
         key(n.key), flag(n.continues_statement),
         n.expansion ? " expansion=yes" : "");
    const auto d = depth + 1;
    switch (n.kind) {
    case node_kind::literal: {
      const auto &x = static_cast<const literal &>(n);
      line(d, "token={} spelling={}", token_kind_name(x.token), x.spelling);
      break;
    }
    case node_kind::use: {
      const auto &x = static_cast<const use &>(n);
      line(d, "mode={}", use_mode_name(x.how));
      place_text(x.from, d);
      break;
    }
    case node_kind::borrow: {
      const auto &x = static_cast<const borrow &>(n);
      line(d, "is_mut={} inserted={} two_phase={}", flag(x.is_mut),
           flag(x.inserted), flag(x.two_phase));
      place_text(x.of, d);
      break;
    }
    case node_kind::call: {
      const auto &x = static_cast<const call &>(n);
      line(d, "context_origin={}", key(x.context_key));
      callee_text(x.target, d);
      exprs(x.args, "arg", d);
      break;
    }
    case node_kind::function_ref: {
      callee_text(static_cast<const function_ref &>(n).target, d);
      break;
    }
    case node_kind::primitive: {
      const auto &x = static_cast<const primitive &>(n);
      line(d, "binary={} unary={}",
           x.binary ? std::string(ast::binary_op_name(*x.binary)) : "-",
           x.unary ? std::string(ast::unary_op_name(*x.unary)) : "-");
      exprs(x.operands, "operand", d);
      break;
    }
    case node_kind::cast: {
      node_text(*static_cast<const cast &>(n).operand, d);
      break;
    }
    case node_kind::tuple_init:
    case node_kind::array_init:
    case node_kind::struct_init: {
      const auto &x = static_cast<const aggregate_init &>(n);
      auto names = std::string{};
      for (const auto &f : x.field_names) {
        names += (names.empty() ? "" : ", ") + f;
      }
      line(d, "field_names=[{}] field_indices=[{}] repeat={}", names,
           join_indices(x.field_indices),
           x.repeat ? std::to_string(*x.repeat) : std::string("-"));
      exprs(x.elements, "element", d);
      if (x.count != nullptr) {
        line(d, "count:");
        node_text(*x.count, d + 1);
      }
      break;
    }
    case node_kind::variant_init: {
      const auto &x = static_cast<const variant_init &>(n);
      line(d, "variant={} index={}", x.variant, x.variant_index);
      exprs(x.payload, "payload", d);
      break;
    }
    case node_kind::lambda: {
      const auto &x = static_cast<const lambda &>(n);
      const auto closure_origin = key(x.closure_key);
      const auto task_start = key(x.task_start);
      line(d, "return_type={} capture_list={} closure_origin={} "
              "task_start={}",
           type(x.return_type), flag(x.capture_list), closure_origin,
           task_start);
      if (x.copy_of.has_value()) {
        const auto generic = key(x.copy_of->generic);
        line(d, "copy_of generic={} name={} previous_use={}", generic,
             x.copy_of->name, flag(x.copy_of->previous_use.has_value()));
      }
      for (const auto &p : x.params) {
        line(d, "param {}", param_text(p));
      }
      for (const auto &c : x.captures) {
        line(d, "capture {} mode={} type={} escapes={}", sym(c.symbol),
             capture_mode_name(c.how), type(c.type), flag(c.escapes));
        line(d + 1, "escape_rule={} key={}", flag(c.escape_rule), key(c.key));
        place_text(c.from, d + 1);
      }
      if (x.body) {
        line(d, "body");
        node_text(*x.body, d + 1);
      }
      break;
    }
    case node_kind::block: {
      const auto &x = static_cast<const block &>(n);
      for (const auto &s : x.statements) {
        node_text(*s, d);
      }
      if (x.result) {
        line(d, "result");
        node_text(*x.result, d + 1);
      }
      break;
    }
    case node_kind::if_expr: {
      const auto &x = static_cast<const if_expr &>(n);
      line(d, "tail_statement={}", flag(x.tail_statement));
      if (x.static_if.has_value()) {
        const auto facts = [&](std::string_view arm, const arm_facts &f) {
          for (const auto &domain : f.domains) {
            line(d, "static_if {} domain {}=[{}]", arm, type(domain.param),
                 types_list(domain.members));
          }
          if (!f.copy_params.empty()) {
            line(d, "static_if {} copy=[{}]", arm, types_list(f.copy_params));
          }
        };
        line(d, "static_if");
        facts("then", x.static_if->then_facts);
        facts("else", x.static_if->else_facts);
      }
      if (x.condition) {
        line(d, "condition");
        node_text(*x.condition, d + 1);
      }
      line(d, "then");
      node_text(*x.then_branch, d + 1);
      if (x.else_branch) {
        line(d, "else");
        node_text(*x.else_branch, d + 1);
      }
      break;
    }
    case node_kind::match_expr: {
      const auto &x = static_cast<const match_expr &>(n);
      line(d, "form={} subject_origin={} subject_derefs={} tail_statement={}",
           match_form_name(x.form), key(x.subject_key),
           x.subject_derefs, flag(x.tail_statement));
      line(d, "subject");
      place_text(x.subject, d + 1);
      for (const auto &arm : x.arms) {
        line(d, "arm origin={}", key(arm.key));
        line(d + 1, "disjoint={}", flag(arm.disjoint));
        for (const auto &alt : arm.alternatives) {
          line(d + 1, "alternative");
          test_text(alt.test, d + 2);
          for (const auto &b : alt.bindings) {
            const auto symbol = sym(b.symbol);
            const auto origin = key(b.key);
            line(d + 2, "binding {} {}: {} mode={} writable={} origin={}",
                 symbol, b.name, type(b.type), binding_mode_name(b.how),
                 flag(b.writable), origin);
            steps_text(b.path, d + 3);
          }
        }
        if (arm.guard) {
          line(d + 1, "guard");
          node_text(*arm.guard, d + 2);
        }
        line(d + 1, "body");
        node_text(*arm.body, d + 2);
      }
      break;
    }
    case node_kind::await_expr: {
      node_text(*static_cast<const await_expr &>(n).task, d);
      break;
    }
    case node_kind::value_param: {
      const auto &x = static_cast<const value_param &>(n);
      line(d, "param={} name={}", type(x.param), x.name);
      break;
    }
    case node_kind::host_call: {
      const auto &x = static_cast<const host_call &>(n);
      line(d, "operation={} subject={}", x.operation, handle(x.subject));
      exprs(x.args, "arg", d);
      break;
    }
    case node_kind::let: {
      const auto &x = static_cast<const let &>(n);
      const auto symbol = sym(x.symbol);
      const auto binding_origin = key(x.binding_key);
      line(d, "{} {}: {} is_mut={} binding_origin={}", symbol, x.name,
           type(x.type), flag(x.is_mut), binding_origin);
      if (x.value) {
        node_text(*x.value, d);
      }
      break;
    }
    case node_kind::assign: {
      const auto &x = static_cast<const assign &>(n);
      line(d, "compound={}", flag(x.compound));
      line(d, "target");
      place_text(x.target, d + 1);
      node_text(*x.value, d);
      break;
    }
    case node_kind::expr_stmt: {
      node_text(*static_cast<const expr_stmt &>(n).value, d);
      break;
    }
    case node_kind::while_loop: {
      const auto &x = static_cast<const while_loop &>(n);
      if (x.condition) {
        line(d, "condition");
        node_text(*x.condition, d + 1);
      } else {
        line(d, "condition none");
      }
      line(d, "body");
      node_text(*x.body, d + 1);
      if (x.step) {
        line(d, "step");
        node_text(*x.step, d + 1);
      }
      break;
    }
    case node_kind::break_stmt:
    case node_kind::continue_stmt:
    case node_kind::return_stmt:
    case node_kind::yield_stmt: {
      const auto &x = static_cast<const jump &>(n);
      line(d, "suspension={}", key(x.suspension));
      if (x.value) {
        node_text(*x.value, d);
      }
      break;
    }
    case node_kind::contract_check: {
      const auto &x = static_cast<const contract_check &>(n);
      line(d, "clause={} message={}", clause_name(x.kind), x.message);
      node_text(*x.condition, d);
      break;
    }
    case node_kind::borrow_end_check:
      node_text(*static_cast<const borrow_end_check &>(n).check, d);
      break;
    }
  }
};

struct entry {
  std::string module;
  std::string name;
  std::string text;
  auto operator<=>(const entry &) const = default;
};

auto module_text(const module &m, const semantic::type_table &types)
    -> std::string {
  auto out = std::format("module {} file={}\n", m.name,
                         m.file_id ? std::format("yes") : std::string("no"));
  auto p = printer(types);
  auto entries = std::vector<entry>{};
  for (const auto &f : m.functions) {
    entries.push_back(
        {f->module, without_addresses(f->name), p.function_text(*f)});
  }
  for (const auto &s : m.statics) {
    entries.push_back(
        {s.module, "static " + without_addresses(s.name), p.static_text(s)});
  }
  for (const auto &i : m.intrinsics) {
    entries.push_back(
        {m.name, "intrinsic " + i.name,
         std::format("intrinsic {} signature={} generic={}\n", i.name,
                     i.signature == k_unknown_type
                         ? std::string("<unknown>")
                         : types.spelling(i.signature),
                     flag(i.generic))});
  }
  std::ranges::sort(entries);
  for (const auto &e : entries) {
    out += e.text;
  }
  return out;
}

} // namespace

auto print_function(const function &f, const semantic::type_table &types)
    -> std::string {
  return printer(types).function_text(f);
}

auto print_modules(std::span<const ptr<module>> modules,
                   const semantic::type_table &types) -> std::string {
  auto texts = std::vector<std::pair<std::string, std::string>>{};
  for (const auto &m : modules) {
    texts.emplace_back(m->name, module_text(*m, types));
  }
  std::ranges::sort(texts);
  auto out = std::string{};
  for (const auto &[name, text] : texts) {
    out += text;
  }
  return out;
}

} // namespace cinder::core
