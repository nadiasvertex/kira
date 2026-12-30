#include "checker.h"
#include "src/parser/ast_traversal.h"

namespace cinder::semantic::detail {

// ==========================================================================
//  Patterns
// ==========================================================================

/// Checks a pattern against the type it is matching (`subject`), binding
/// any names it introduces and reporting shape mismatches (wrong tuple
/// arity, unknown struct field, wrong variant argument count) and literal
/// type mismatches. Recurses into every subpattern regardless of whether
/// `subject` is fully known, so bindings are always produced even when the
/// checker can't fully verify the pattern's shape.
/// Binds the loop variables of a `for` head — statement or comprehension
/// clause — against `element`, the type of one thing the iterable yields.
///
/// One pattern matches the element whole (`for (k, v) in pairs`); several
/// are its positional components (`for k, v in pairs`), which is the same
/// destructuring written without parentheses. The multi-name form used to
/// bind every name to `k_unknown_type` — "could be anything" — so a body
/// that used a loop variable at the wrong type was accepted in silence and
/// then lowered against a type nobody had checked. Splitting an element
/// that is not a tuple, or into the wrong number of pieces, is a mistake
/// worth naming rather than papering over.
auto checker::check_loop_head_patterns(
    const std::vector<const ast::pattern *> &patterns, type_id raw_element,
    irrefutable_position position) -> void {
  if (patterns.empty()) {
    return;
  }
  if (patterns.size() == 1) {
    if (patterns.front() != nullptr) {
      check_irrefutable_pattern(*patterns.front(), raw_element, raw_element,
                                binding_origin::pattern_binding, position);
    }
    return;
  }

  report_repeated_names(patterns, "one pattern");
  // Splitting an element is a point of demand: whether it *is* a tuple has
  // to be known to say so.
  const auto element = demand_shape(raw_element);
  // Point at the loop variables. The enclosing statement's span runs to
  // the end of the body, so using it would underline the loop's last line
  // rather than the names actually at fault.
  auto vars_span = source_span{};
  auto spans = std::vector<source_span>{};
  for (const auto *pattern : patterns) {
    spans.push_back(pattern == nullptr ? vars_span : pattern->span);
    if (pattern == nullptr) {
      continue;
    }
    vars_span = vars_span.empty() ? pattern->span
                                  : source_span{.start = vars_span.start,
                                                .end = pattern->span.end};
  }
  const auto split = [this, vars_span, count = patterns.size()](type_id whole) {
    return loop_element_parts(vars_span, count, whole);
  };
  const auto components =
      is_open_value(element)
          ? defer_parts("this loop's names", element, spans, split)
          : split(element);

  for (size_t i = 0; i < patterns.size(); ++i) {
    if (patterns[i] != nullptr) {
      check_irrefutable_pattern(*patterns[i], components[i], components[i],
                                binding_origin::pattern_binding, position);
    }
  }
}

/// The types of the `count` names of a `for` head that splits each
/// `element`, reporting an element that does not split that way.
auto checker::loop_element_parts(source_span vars_span, std::size_t count,
                                 type_id element) -> std::vector<type_id> {
  if (session_.types_.is_unknown(element)) {
    return std::vector<type_id>(count, k_unknown_type);
  }
  const auto entry = session_.types_.entry(element);
  if (entry.kind != type_kind::tuple_kind) {
    error_with_help(
        vars_span,
        std::format("this loop binds {} names, but `{}` is not a tuple", count,
                    session_.types_.display(element)),
        "only a tuple element can be split across several loop variables",
        "use a single loop variable here");
  } else if (entry.args.size() != count) {
    error_with_help(
        vars_span,
        std::format("this loop binds {} names, but each element of `{}` has {}",
                    count, session_.types_.display(element), entry.args.size()),
        "the number of loop variables must match the element's arity",
        "write one name per component, or bind the whole element with a "
        "single name and index it");
  } else {
    return entry.args;
  }
  // Nothing says what each name holds, so none is checked further.
  return std::vector<type_id>(count, k_error_type);
}

/// Checks `pattern` against `raw_subject`. Inside a `let`'s destructuring,
/// a pattern matched against a reference binds parts of what the reference
/// points at, which the `let` does not own, so everything below it is
/// bound as an ordinary pattern binding.
auto checker::check_pattern(const ast::pattern &pattern, type_id raw_subject)
    -> void {
  const auto &entry = session_.types_.entry(raw_subject);
  // A name takes its value as it is, also one that is a reference. A `|` and a
  // group hand the value on, and the patterns in them are asked in turn.
  const auto looks_inside = pattern.kind != ast::node_kind::binding_pattern &&
                            pattern.kind != ast::node_kind::or_pattern &&
                            pattern.kind != ast::node_kind::group_pattern;
  const auto owned = !looks_inside ||
                     (!session_.types_.is_unknown(raw_subject) &&
                      entry.kind != type_kind::ref_kind &&
                      entry.kind != type_kind::ptr_kind &&
                      pattern.kind != ast::node_kind::ref_pattern);
  const auto saved = function_.owning_pattern_origin_;
  const auto saved_shared = function_.pattern_through_shared_;
  if (!owned) {
    function_.owning_pattern_origin_.reset();
    function_.pattern_through_shared_ =
        saved_shared || reaches_through_shared(pattern, raw_subject);
  }
  check_pattern_node(pattern, raw_subject);
  function_.owning_pattern_origin_ = saved;
  function_.pattern_through_shared_ = saved_shared;
}

/// Whether matching `pattern` against `raw_subject` reads through a shared
/// reference or a read-only pointer, or an unknown type (assumed shared).
auto checker::reaches_through_shared(const ast::pattern &pattern,
                                     type_id raw_subject) const -> bool {
  if (pattern.kind == ast::node_kind::ref_pattern ||
      session_.types_.is_unknown(raw_subject)) {
    return true;
  }
  const auto &entry = session_.types_.entry(raw_subject);
  return (entry.kind == type_kind::ref_kind ||
          entry.kind == type_kind::ptr_kind) &&
         !entry.is_mut;
}

auto checker::check_owning_pattern(const ast::pattern &pattern,
                                   type_id raw_subject, type_id subject,
                                   binding_origin origin) -> void {
  const auto saved = function_.owning_pattern_origin_;
  const auto saved_shared = function_.pattern_through_shared_;
  // The references of the subject were read through on the way to `subject`.
  // Any other is a value the pattern is given, as a loop's element.
  function_.owning_pattern_origin_ =
      raw_subject == subject ? std::optional<binding_origin>{origin}
                             : std::nullopt;
  function_.pattern_through_shared_ =
      !function_.owning_pattern_origin_.has_value() &&
      reaches_through_shared(pattern, raw_subject);
  const auto saved_head = function_.pattern_head_;
  if (raw_subject != subject) {
    function_.pattern_head_ = {.raw = raw_subject, .below_ref = false};
  } else {
    function_.pattern_head_.reset();
  }
  check_pattern(pattern, subject);
  function_.pattern_head_ = saved_head;
  function_.owning_pattern_origin_ = saved;
  function_.pattern_through_shared_ = saved_shared;
}

auto checker::pattern_binding_origin(bool is_mut, const void *key, type_id type)
    -> binding_origin {
  session_.pattern_names_.insert_or_assign(
      key, pattern_name{.type = type,
                        .copy_params = copied_params(scoped_facts_)});
  if (is_mut) {
    return binding_origin::mut_binding;
  }
  if (function_.below_ref_pattern_) {
    return value_is_copy(type) ? binding_origin::pattern_binding
                               : binding_origin::ref_pattern;
  }
  if (!function_.owning_pattern_origin_.has_value()) {
    return function_.pattern_through_shared_ ? binding_origin::pattern_alias
                                             : binding_origin::pattern_alias_mut;
  }
  const auto origin = *function_.owning_pattern_origin_;
  if (origin == binding_origin::let_binding ||
      origin == binding_origin::pattern_binding) {
    session_.immutable_pattern_bindings_.insert_or_assign(
        key, origin == binding_origin::let_binding);
  }
  return origin;
}

/// Checks a `&p` pattern: the value must be a reference, and `p` is matched
/// against what it points at. A `match`, `if let`, `while let` or `let`
/// reads through every reference of its subject before the pattern's head is
/// tested, so a `&` at the head names one of the references already read.
auto checker::check_ref_pattern(const ast::ref_pattern &pattern,
                                type_id raw_subject) -> void {
  const auto head = std::exchange(function_.pattern_head_, std::nullopt);
  const auto matched =
      demand_shape(head.has_value() ? head->raw : raw_subject);
  const auto entry = session_.types_.entry(matched);
  record_expr_type(pattern, matched);
  if (pattern.inner == nullptr) {
    return;
  }
  // Whether a value of `type` is a reference, reporting one that is not.
  const auto require_ref = [this, &pattern](type_id type) -> bool {
    const auto &found = session_.types_.entry(type);
    if (found.kind == type_kind::ref_kind) {
      return true;
    }
    if (!session_.types_.is_unknown(type) ||
        found.kind == type_kind::param_app_kind) {
      const auto shown = session_.types_.display(type);
      error_with_help(
          pattern.span,
          std::format("a `&` pattern matches a reference, but this value is "
                      "a `{}`",
                      shown),
          std::format("`{}` is not a reference", shown),
          "Remove the `&`: the pattern after it matches the value itself.");
    }
    return false;
  };
  const auto open = is_open_value(matched);
  if (!open && !require_ref(matched)) {
    check_pattern(*pattern.inner,
                  session_.types_.is_unknown(matched) ? matched : k_error_type);
    return;
  }
  const auto referent =
      !open ? entry.result
            : defer_parts("a `&` pattern", matched, {pattern.inner->span},
                          [this, &pattern, require_ref](type_id type) {
                            const auto is_ref = require_ref(type);
                            if (!is_ref) {
                              wrong_patterns_.insert(&pattern);
                            }
                            return std::vector{
                                is_ref ? session_.types_.entry(type).result
                                       : k_error_type};
                          })
                  .front();
  const auto saved_below = std::exchange(function_.below_ref_pattern_, true);
  if (!head.has_value() || open) {
    check_pattern(*pattern.inner, referent);
    function_.below_ref_pattern_ = saved_below;
    return;
  }
  function_.pattern_head_ = {.raw = referent, .below_ref = true};
  check_pattern(*pattern.inner, strip_refs(referent));
  function_.pattern_head_.reset();
  function_.below_ref_pattern_ = saved_below;
}

/// How `pattern` is written with a type, for the help of an untyped
/// parameter.
static auto typed_parameter_example(const ast::pattern &pattern)
    -> std::string_view {
  switch (pattern.kind) {
  case ast::node_kind::ref_pattern:
    return "`&v: &int32`";
  case ast::node_kind::struct_pattern:
    return "`{x, y}: point`";
  case ast::node_kind::array_pattern:
    return "`[a, b]: array[int32, 2]`";
  case ast::node_kind::constructor_pattern:
    return "`@some(x): option[int32]`";
  case ast::node_kind::wildcard_pattern:
    return "`_: int32`";
  case ast::node_kind::group_pattern: {
    const auto &group = ast::cast<const ast::group_pattern>(pattern);
    if (group.inner != nullptr && !group.alias.has_value()) {
      return "`(v): int32`";
    }
    return "`((a, b) as whole): (int32, int32)`";
  }
  default:
    return "`(a, b): (int32, int32)`";
  }
}

auto checker::report_untyped_pattern_parameter(const ast::pattern &pattern,
                                               bool of_lambda) -> void {
  if (pattern.has_error) {
    return;
  }
  const auto is_ref = pattern.kind == ast::node_kind::ref_pattern;
  const auto written = is_ref ? "a `&` pattern"
                       : pattern.kind == ast::node_kind::wildcard_pattern
                           ? "`_`"
                           : "a pattern";
  error_with_help(
      pattern.span,
      std::format("a parameter written as {} needs a type", written),
      is_ref ? "nothing says what this reference points at"
             : "nothing says what type of value this matches",
      std::format("Write the {}type after the pattern, as in {}{}",
                  is_ref ? "reference " : "", typed_parameter_example(pattern),
                  of_lambda ? ", or pass the lambda where a function type is "
                              "expected."
                            : ". Only a parameter that is a plain name can "
                              "leave its type out."));
}

auto checker::check_pattern_node(const ast::pattern &pattern,
                                 type_id raw_subject) -> void {
  if (pattern.has_error) {
    return;
  }
  // The mark covers the parts too, so asking about a whole pattern is enough
  // unless a part was reported once its type settled.
  wrong_patterns_.erase(&pattern);
  const auto errors_before = errors_reported_;
  if (pattern_nesting_ == 0) {
    report_repeated_names(std::array{&pattern}, "one pattern");
  }
  ++pattern_nesting_;
  check_pattern_form(pattern, raw_subject);
  --pattern_nesting_;
  if (errors_reported_ != errors_before) {
    wrong_patterns_.insert(&pattern);
  }
}

auto checker::is_wrong_pattern(const ast::pattern &pattern) const -> bool {
  auto wrong = false;
  ast::walk(static_cast<const ast::node &>(pattern),
            [&](const ast::node &node) -> bool {
              wrong = wrong || wrong_patterns_.contains(&node);
              return !wrong;
            });
  return wrong;
}

namespace {

/// Whether `pattern` can match a value of any number type: an integer, or a
/// range between integers. A group and a `|` ask nothing themselves; their
/// parts are checked on their own.
auto fits_every_number(const ast::pattern &pattern) -> bool {
  const auto is_integer = [](const ast::ptr<ast::expr> &end) -> bool {
    if (end == nullptr) {
      return true;
    }
    const auto *sign = ast::as<const ast::unary_expr>(end.get());
    const auto *literal = ast::as<const ast::literal_expr>(
        sign != nullptr ? sign->operand.get() : end.get());
    return literal != nullptr && literal->lit_kind == token_kind::int_lit;
  };
  switch (pattern.kind) {
  case ast::node_kind::group_pattern:
  case ast::node_kind::or_pattern:
    return true;
  case ast::node_kind::literal_pattern:
    return ast::cast<const ast::literal_pattern>(pattern).lit_kind ==
           token_kind::int_lit;
  case ast::node_kind::range_pattern: {
    const auto &range = ast::cast<const ast::range_pattern>(pattern);
    return is_integer(range.start) && is_integer(range.end);
  }
  default:
    return false;
  }
}

} // namespace

auto checker::check_pattern_form(const ast::pattern &pattern,
                                 type_id raw_subject) -> void {
  if (pattern.kind == ast::node_kind::ref_pattern) {
    check_ref_pattern(ast::cast<const ast::ref_pattern>(pattern), raw_subject);
    return;
  }
  // Only a group's or `|`'s own parts are still the pattern's head.
  const auto head = std::exchange(function_.pattern_head_, std::nullopt);
  const auto check_whole = [&](const ast::pattern &part, type_id type) {
    function_.pattern_head_ = head;
    check_pattern(part, type);
    function_.pattern_head_.reset();
  };
  // `&q` against a `& &T` subject: the subject has been read through both
  // references, so there is no `&T` left for a name to bind.
  const auto refuse_read_reference = [&](source_span span) -> bool {
    if (!head.has_value() || !head->below_ref) {
      return false;
    }
    const auto left = demand_shape(head->raw);
    if (session_.types_.entry(left).kind != type_kind::ref_kind) {
      return false;
    }
    error_with_help(
        span,
        std::format("this name cannot bind the `{}` behind the `&`",
                    session_.types_.display(left)),
        "the subject is read through all of its references before it is "
        "matched",
        "Read one reference first, as in `let q = *r`, and use `q`.");
    return true;
  };
  // A structural pattern has to know the shape it destructures, so it is a
  // point of demand; a binding or wildcard names the value whatever it is
  // and leaves the type open for a later use to say. So does an integer on a
  // subject that is known to be a number, as `n == 3` does.
  const auto leaves_open =
      pattern.kind == ast::node_kind::binding_pattern ||
      pattern.kind == ast::node_kind::wildcard_pattern ||
      (fits_every_number(pattern) && is_number_literal_leaf(raw_subject));
  const auto subject = leaves_open ? raw_subject : demand_shape(raw_subject);
  const auto stripped = strip_refs(subject);
  // Every pattern kind below matches against `stripped` — recording it
  // uniformly here (rather than in each branch) is what lets a later
  // lowering pass ask "what type does this pattern node match?" for any
  // pattern, including ones nested inside tuple/constructor/struct
  // destructuring, without re-deriving it from the AST a second time.
  record_expr_type(pattern, stripped);

  switch (pattern.kind) {
  case ast::node_kind::wildcard_pattern:
    return;
  case ast::node_kind::binding_pattern: {
    const auto &binding = ast::cast<const ast::binding_pattern>(pattern);
    // A binding takes the subject *unstripped*, unlike every structural
    // pattern below. Stripping exists so that destructuring can see
    // through a reference — matching a `&point` against `point { x, y }`
    // has to reach the fields — but a binding does not destructure
    // anything, it names the value it was handed. When that value really
    // is a reference, stripping invented a different type for it:
    // `@some(p)` on an `option[&mut int32]` bound `p` as `int32`, so `*p`
    // had nothing to dereference and reached lowering with no concrete
    // type at all. That is the shape every `iter_mut` yields.
    record_expr_type(pattern, subject);
    if (refuse_read_reference(pattern.span)) {
      bind_value(binding.name, k_error_type, binding_origin::pattern_alias,
                 binding.span);
      return;
    }
    if (binding.is_mut && function_.below_ref_pattern_ &&
        !session_.types_.is_unknown(subject) && !value_is_copy(subject)) {
      error_with_help(
          pattern.span,
          std::format("`mut {}` cannot name a `{}` behind a reference",
                      binding.name, session_.types_.display(subject)),
          "only a `copy` value is copied out of a reference, and this type "
          "is not `copy`",
          "Remove the `mut` to read the value. To change it, bind the "
          "reference itself, without the `&`.");
    }
    bind_value(binding.name, subject,
               pattern_binding_origin(binding.is_mut, &pattern, subject),
               binding.span);
    // The name a pattern binds carries its type's facts, exactly as a `let`
    // does. This is what makes `try_from` work: after
    // `@some(i) => ...`, `i` has type `index[8]`, and it is *this* line that
    // turns that type into the usable fact `i < 8`. Mutable bindings are
    // skipped for the same reason a `var` is — see `assume_binding`.
    if (!binding.is_mut) {
      assume_binding(binding.name, subject);
    }
    return;
  }
  case ast::node_kind::literal_pattern: {
    const auto &literal = ast::cast<const ast::literal_pattern>(pattern);
    const auto spelled = literal.negated ? "-" + literal.value : literal.value;
    if (!check_literal_kind(literal.lit_kind, spelled, literal.span,
                            stripped)) {
      return;
    }
    auto &lit = pattern_literals_.emplace_back();
    lit.lit_kind = literal.lit_kind;
    lit.value = literal.value;
    lit.span = literal.span;
    const auto found = infer_literal(lit, stripped, literal.negated);
    type_mismatch(literal.span, stripped, found, "from the match subject");
    return;
  }
  case ast::node_kind::tuple_pattern:
  case ast::node_kind::constructor_pattern:
  case ast::node_kind::array_pattern:
  case ast::node_kind::struct_pattern: {
    const auto parts = parts_of_subject(pattern, stripped);
    if (const auto *items = positional_parts(pattern)) {
      for (size_t i = 0; i < items->size(); ++i) {
        if ((*items)[i] != nullptr) {
          check_pattern(*(*items)[i], parts[i]);
        }
      }
      return;
    }
    const auto &fields = ast::cast<const ast::struct_pattern>(pattern).fields;
    for (size_t i = 0; i < fields.size(); ++i) {
      const auto &field = fields[i];
      if (field.is_rest) {
        continue;
      }
      // A shorthand field (`{x}`, field.pattern == nullptr) has no
      // sub-pattern node to key `session_.node_types_` against, so it's
      // recorded here instead — see `session_.struct_pattern_field_types_`'s
      // doc comment.
      session_.struct_pattern_field_types_[&field] = parts[i];
      if (field.pattern != nullptr) {
        check_pattern(*field.pattern, parts[i]);
      } else if (!field.name.empty()) {
        bind_value(field.name, parts[i],
                   pattern_binding_origin(false, &field, parts[i]), field.span);
      }
    }
    return;
  }
  case ast::node_kind::range_pattern:
    check_range_pattern(ast::cast<const ast::range_pattern>(pattern), stripped);
    return;
  // A `|` or a group takes nothing apart: its parts match the value it was
  // handed, a reference included, and an `as` name binds that value.
  case ast::node_kind::or_pattern: {
    record_expr_type(pattern, subject);
    const auto &alternatives = ast::cast<const ast::or_pattern>(pattern);
    auto first = std::optional<alternative_names>{};
    for (const auto &alternative : alternatives.alternatives) {
      if (alternative == nullptr) {
        continue;
      }
      check_whole(*alternative, subject);
      if (alternative->has_error) {
        continue;
      }
      auto names = names_of_alternative(*alternative);
      if (!first.has_value()) {
        first = std::move(names);
      } else if (!check_alternative_names(*first, names)) {
        return;
      }
    }
    return;
  }
  case ast::node_kind::group_pattern: {
    record_expr_type(pattern, subject);
    const auto &group = ast::cast<const ast::group_pattern>(pattern);
    if (group.inner != nullptr) {
      check_whole(*group.inner, subject);
    }
    if (group.alias.has_value()) {
      bind_value(*group.alias,
                 refuse_read_reference(group.span) ? k_error_type : subject,
                 pattern_binding_origin(false, &group, subject),
                 group.span);
    }
    return;
  }
  default:
    return;
  }
}

auto checker::names_of_alternative(const ast::pattern &alternative)
    -> alternative_names {
  auto out = alternative_names{.span = alternative.span, .names = {}};
  for (const auto &binding : collect_pattern_bindings(alternative)) {
    const auto *value = find_value_in_scopes(binding.name).binding;
    const auto *named = ast::as<const ast::binding_pattern>(binding.node);
    out.names.insert_or_assign(
        binding.name,
        alternative_names::name{.type = value != nullptr ? value->type
                                                         : k_unknown_type,
                                .is_mut = named != nullptr && named->is_mut,
                                .span = binding.span});
  }
  return out;
}

/// Whether the alternative `other` of a `|` pattern binds the names the
/// alternative `first` does, at the same types, reporting the difference.
/// The code after the pattern runs whichever alternative matched, so every
/// name in it needs a value from each.
auto checker::check_alternative_names(const alternative_names &first,
                                      const alternative_names &other) -> bool {
  const auto report_missing = [this](const alternative_names &has,
                                     const alternative_names &lacks) -> bool {
    for (const auto &[name, binding] : has.names) {
      if (lacks.names.contains(name)) {
        continue;
      }
      auto diag = diagnostic(
          diagnostic_level::error,
          std::format("`{}` is not bound by every alternative of this pattern",
                      name),
          file_.file_id_);
      diag.with_label(lacks.span,
                      std::format("this alternative does not bind `{}`", name));
      diag.with_secondary_label(binding.span,
                                std::format("`{}` is bound here", name));
      diag.with_help(std::format(
          "The code that follows runs whichever alternative matched, so each "
          "has to bind the same names. Bind `{}` in every alternative, or "
          "write `_` in place of `{}`.",
          name, name));
      emit_diag(diag);
      mark_error();
      return true;
    }
    return false;
  };
  if (report_missing(first, other) || report_missing(other, first)) {
    return false;
  }
  for (const auto &[name, one] : first.names) {
    const auto &two = other.names.at(name);
    solve_leaves(one.type, two.type);
    const auto want = settle(one.type);
    const auto have = settle(two.type);
    if (want != have && !session_.types_.is_unknown(want) &&
        !session_.types_.is_unknown(have)) {
      auto diag = diagnostic(
          diagnostic_level::error,
          std::format("`{}` has a different type in two alternatives of this "
                      "pattern",
                      name),
          file_.file_id_);
      diag.with_label(two.span, std::format("`{}` is a `{}` here", name,
                                            session_.types_.display(have)));
      diag.with_secondary_label(one.span,
                                std::format("`{}` is a `{}` here", name,
                                            session_.types_.display(want)));
      diag.with_help("Give each alternative its own arm.");
      emit_diag(diag);
      mark_error();
      return false;
    }
    if (one.is_mut != two.is_mut) {
      auto diag = diagnostic(
          diagnostic_level::error,
          std::format("`{}` is `mut` in only one alternative of this pattern",
                      name),
          file_.file_id_);
      const auto &with = one.is_mut ? one : two;
      const auto &without = one.is_mut ? two : one;
      diag.with_label(without.span, "not `mut` here");
      diag.with_secondary_label(with.span, "`mut` here");
      diag.with_help(std::format(
          "Write `mut {}` in every alternative, or in none.", name));
      emit_diag(diag);
      mark_error();
      return false;
    }
  }
  return true;
}

auto checker::report_repeated_names(
    std::span<const ast::pattern *const> patterns, std::string_view where)
    -> void {
  for (const auto &[first, again] : repeated_bindings(patterns)) {
    auto diag =
        diagnostic(diagnostic_level::error,
                   std::format("`{}` is bound twice in {}", first.name, where),
                   file_.file_id_);
    diag.with_label(again.span, "bound again here");
    diag.with_secondary_label(first.span, "first bound here");
    diag.with_help("Give one of them another name, or write `_` for a part "
                   "you do not need.");
    emit_diag(diag);
    mark_error();
  }
}

// ==========================================================================
//  Pattern shapes
// ==========================================================================

namespace {

/// `a, b, c`: `count` names for an example of a pattern.
auto example_names(std::size_t count) -> std::string {
  auto out = std::string{};
  for (std::size_t i = 0; i < count; ++i) {
    out += std::format("{}{}", i == 0 ? "" : ", ",
                       static_cast<char>('a' + static_cast<int>(i % 26)));
  }
  return out;
}

auto example_variant(std::string_view name, std::size_t payload)
    -> std::string {
  return payload == 0 ? std::format("@{}", name)
                      : std::format("@{}({})", name, example_names(payload));
}

/// `` `a`, `b` ``, each with `prefix` before its name.
auto quoted_names(const std::vector<std::string> &names,
                  std::string_view prefix) -> std::string {
  auto out = std::string{};
  for (const auto &name : names) {
    out += std::format("{}`{}{}`", out.empty() ? "" : ", ", prefix, name);
  }
  return out;
}

auto count_of(std::size_t count, std::string_view noun) -> std::string {
  return std::format("{} {}{}", count, noun, count == 1 ? "" : "s");
}

} // namespace

auto checker::positional_parts(const ast::pattern &pattern)
    -> const std::vector<ast::ptr<ast::pattern>> * {
  switch (pattern.kind) {
  case ast::node_kind::tuple_pattern:
    return &ast::cast<const ast::tuple_pattern>(pattern).elements;
  case ast::node_kind::constructor_pattern:
    return &ast::cast<const ast::constructor_pattern>(pattern).args;
  case ast::node_kind::array_pattern:
    return &ast::cast<const ast::array_pattern>(pattern).elements;
  default:
    return nullptr;
  }
}

auto checker::parts_of_subject(const ast::pattern &pattern, type_id subject)
    -> std::vector<type_id> {
  if (!is_open_value(subject)) {
    return pattern_parts(pattern, subject);
  }
  auto spans = std::vector<source_span>{};
  if (const auto *items = positional_parts(pattern)) {
    for (const auto &item : *items) {
      spans.push_back(item == nullptr ? pattern.span : item->span);
    }
  } else {
    for (const auto &field :
         ast::cast<const ast::struct_pattern>(pattern).fields) {
      spans.push_back(field.span);
    }
  }
  return defer_parts(
      "this pattern", subject, std::move(spans),
      [this, &pattern,
       must_match = function_.pattern_must_match_](type_id settled) {
        const auto shape = strip_refs(settled);
        record_expr_type(pattern, shape);
        const auto errors_before = errors_reported_;
        const auto saved =
            std::exchange(function_.pattern_must_match_, must_match);
        auto parts = pattern_parts(pattern, shape);
        function_.pattern_must_match_ = saved;
        if (errors_reported_ != errors_before) {
          wrong_patterns_.insert(&pattern);
        }
        return parts;
      });
}

auto checker::defer_parts(std::string_view what, type_id subject,
                          std::vector<source_span> spans,
                          std::function<std::vector<type_id>(type_id)> split)
    -> std::vector<type_id> {
  auto leaves = std::vector<type_id>{};
  leaves.reserve(spans.size());
  for (const auto span : spans) {
    leaves.push_back(leaf_ctxt_.fresh_type(
        "a part of the value this pattern matches",
        source_location{.file_id = file_.file_id_, .span = span}));
  }
  defer_method_call(what, subject, leaves,
                    [this, leaves, spans = std::move(spans),
                     split = std::move(split)](type_id settled) -> void {
                      const auto parts = split(settled);
                      for (std::size_t i = 0; i < leaves.size(); ++i) {
                        settle_part(spans[i], leaves[i], parts[i]);
                      }
                    });
  pending_method_calls_.back().needs_head_only = true;
  return leaves;
}

auto checker::settle_part(source_span span, type_id leaf, type_id part)
    -> void {
  const auto held_type = settle(part);
  const auto is_open = [this](type_id type) -> bool {
    return session_.types_.entry(type).kind == type_kind::type_var_kind;
  };
  if (!is_open(held_type) && session_.types_.is_unknown(held_type)) {
    return;
  }
  if (leaf_engine_.unify(part, leaf, infer::k_no_cause).has_value()) {
    return;
  }
  const auto needed = session_.types_.display(demand(leaf));
  const auto held = session_.types_.display(demand(part));
  error_with_help(
      span,
      std::format("type mismatch: this part of the pattern is used as a `{}`, "
                  "but the value has a `{}` there",
                  needed, held),
      std::format("the value has a `{}` here", held),
      std::format("Use this part as a `{}`, or change the value the pattern "
                  "matches.",
                  held));
}

auto checker::mentions_open_value(type_id type) -> bool {
  if (leaf_ctxt_.meta_count() == 0) {
    return false;
  }
  auto vars = std::vector<type_id>{};
  auto seen = std::unordered_set<type_id>{};
  collect_type_vars(leaf_ctxt_.zonk(type), vars, seen);
  return std::ranges::any_of(
      vars, [&](type_id var) -> bool { return is_open_value(var); });
}

auto checker::defer_coverage(std::string_view what, type_id subject,
                             std::function<void(type_id)> check) -> void {
  defer_method_call(what, settle(subject), std::vector<type_id>{},
                    std::move(check));
  // A check on the pattern, not a use of what the value is.
  pending_method_calls_.back().accounted = true;
}

auto checker::pattern_advice(type_id type) -> std::string {
  const auto shape = session_.types_.strip_refinement(strip_refs(type));
  const auto split = coverage_split_of(shape);
  // Copied: `coverage_split_of` and `display` may add entries to the table.
  const auto entry = session_.types_.entry(shape);
  auto example = std::string{};
  auto may_fail = true;
  if (entry.kind == type_kind::tuple_kind) {
    may_fail = false;
    example = entry.args.size() == 1
                  ? "(a,)"
                  : std::format("({})", example_names(entry.args.size()));
  } else if (entry.kind == type_kind::struct_kind && !split.names.empty() &&
             struct_field_decl(entry, split.names.front()) != nullptr &&
             (struct_field_decl(entry, split.names.front())->visibility ==
                  ast::visibility::pub ||
              sees_privates_of(entry.module_name))) {
    may_fail = false;
    example = split.names.size() == 1
                  ? std::format("{{{}}}", split.names.front())
                  : std::format("{{{}, ..}}", split.names.front());
  } else if (entry.kind == type_kind::array_kind &&
             entry.array_size.has_value() && *entry.array_size <= 8) {
    may_fail = false;
    example = std::format(
        "[{}]", example_names(static_cast<std::size_t>(*entry.array_size)));
  } else if (split.kind == coverage_split::form::sum && !split.names.empty()) {
    may_fail = split.names.size() > 1;
    example = example_variant(split.names.front(), split.parts.front().size());
  } else if (session_.types_.is_unit(shape)) {
    may_fail = false;
    example = "unit";
  } else if (session_.types_.is_boolean(shape)) {
    example = "true";
  } else if (session_.types_.is_integer(shape)) {
    example = "0";
  } else if (session_.types_.is_float(shape)) {
    example = "0.0";
  } else if (session_.types_.is_str(shape)) {
    example = "\"a\"";
  } else if (entry.kind == type_kind::builtin_kind && entry.name == "char") {
    example = "'a'";
  } else if (entry.kind == type_kind::builtin_kind && entry.name == "never") {
    return "This value is never produced, so no pattern is needed for it.";
  }
  if (example.empty() || (may_fail && function_.pattern_must_match_)) {
    return "Bind the value with a plain name instead.";
  }
  return std::format("A pattern for a `{}` looks like `{}`. A plain name "
                     "matches any value.",
                     session_.types_.display(shape), example);
}

auto checker::report_wrong_shape(source_span span, std::string_view pattern,
                                 std::string_view matches, type_id subject,
                                 std::string_view lacks) -> void {
  const auto shown = session_.types_.display(subject);
  const auto kind = session_.types_.entry(subject).kind;
  auto label = std::format("`{}` {}", shown, lacks);
  if (kind == type_kind::type_param_kind || kind == type_kind::param_app_kind) {
    label = std::format("`{}` could be any type here", shown);
  } else if (kind == type_kind::existential_kind) {
    label = std::format("the type behind `{}` is not known here", shown);
  }
  error_with_help(span,
                  std::format("{} matches {}, but this value is a `{}`",
                              pattern, matches, shown),
                  label, pattern_advice(subject));
}

auto checker::pattern_parts(const ast::pattern &pattern, type_id subject)
    -> std::vector<type_id> {
  const auto *items = positional_parts(pattern);
  const auto count =
      items != nullptr
          ? items->size()
          : ast::cast<const ast::struct_pattern>(pattern).fields.size();
  // An open application of a type parameter counts as unknown, but no
  // pattern can take one apart: `F` could be any constructor.
  const auto shape = session_.types_.strip_refinement(subject);
  const auto entry = session_.types_.entry(shape);
  // A `for` head's names are reported as names, not as a pattern.
  if (const auto *tuple = ast::as<const ast::tuple_pattern>(&pattern);
      tuple != nullptr && tuple->from_loop_names) {
    return loop_element_parts(pattern.span, count, shape);
  }
  if (session_.types_.is_unknown(shape) &&
      entry.kind != type_kind::param_app_kind) {
    return std::vector<type_id>(count, k_unknown_type);
  }
  // What the parts of a wrong pattern hold is unknown, and saying so again
  // for each of them would report one mistake several times.
  const auto wrong = std::vector<type_id>(count, k_error_type);

  switch (pattern.kind) {
  case ast::node_kind::tuple_pattern: {
    const auto fixed_array = entry.kind == type_kind::array_kind;
    if (entry.kind != type_kind::tuple_kind && !fixed_array) {
      report_wrong_shape(pattern.span, "a tuple pattern", "a tuple", subject,
                         "is not a tuple");
      return wrong;
    }
    if (fixed_array && !entry.array_size.has_value()) {
      return std::vector<type_id>(count, entry.result);
    }
    const auto expected = fixed_array
                              ? static_cast<std::size_t>(*entry.array_size)
                              : entry.args.size();
    if (expected != count) {
      error_with_help(pattern.span,
                      std::format("tuple pattern has {}, but `{}` has {}",
                                  count_of(count, "element"),
                                  session_.types_.display(subject), expected),
                      "pattern shape does not match the value",
                      pattern_advice(subject));
      return wrong;
    }
    return fixed_array ? std::vector<type_id>(count, entry.result) : entry.args;
  }
  case ast::node_kind::array_pattern: {
    const auto is_slice = entry.kind == type_kind::builtin_generic_kind &&
                          (entry.name == "slice" || entry.name == "slice_mut");
    if (is_slice || list_element_type(shape) != k_unknown_type) {
      return std::vector<type_id>(
          count, entry.args.empty() ? k_unknown_type : entry.args.front());
    }
    if (entry.kind != type_kind::array_kind) {
      report_wrong_shape(pattern.span, "an array pattern",
                         "an array, a list or a slice", subject,
                         "is none of these");
      return wrong;
    }
    if (entry.array_size.has_value() && *entry.array_size != count) {
      error_with_help(
          pattern.span,
          std::format("array pattern has {}, but `{}` has {}",
                      count_of(count, "element"),
                      session_.types_.display(subject), *entry.array_size),
          "pattern shape does not match the value", pattern_advice(subject));
      return wrong;
    }
    return std::vector<type_id>(count, entry.result);
  }
  case ast::node_kind::constructor_pattern:
    return variant_pattern_parts(
        ast::cast<const ast::constructor_pattern>(pattern), subject);
  default:
    return struct_pattern_parts(ast::cast<const ast::struct_pattern>(pattern),
                                subject);
  }
}

auto checker::variant_pattern_parts(const ast::constructor_pattern &pattern,
                                    type_id subject) -> std::vector<type_id> {
  const auto wrong = std::vector<type_id>(pattern.args.size(), k_error_type);
  const auto shape = session_.types_.strip_refinement(subject);
  const auto split = coverage_split_of(shape);
  if (split.kind != coverage_split::form::sum || split.names.empty()) {
    report_wrong_shape(pattern.span,
                       std::format("the pattern `@{}`", pattern.name),
                       "a variant of a sum type", subject, "has no variants");
    return wrong;
  }
  const auto found = std::ranges::find(split.names, pattern.name);
  if (found == split.names.end()) {
    const auto &entry = session_.types_.entry(shape);
    const auto shown =
        entry.kind == type_kind::sum_kind
            ? std::format("sum type `{}`", entry.name)
            : std::format("`{}`", session_.types_.display(shape));
    auto diag = diagnostic(
        diagnostic_level::error,
        std::format("unknown variant `@{}` for {}", pattern.name, shown),
        file_.file_id_);
    diag.with_label(pattern.span, "no such variant");
    diag.with_note(std::format("`{}` declares the variants {}", entry.name,
                               quoted_names(split.names, "@")));
    if (const auto suggestion = best_suggestion(pattern.name, split.names)) {
      diag.with_help(std::format("did you mean `@{}`?", *suggestion));
    } else {
      diag.with_help(pattern_advice(subject));
    }
    emit_diag(diag);
    mark_error();
    return wrong;
  }
  const auto &payload =
      split.parts[static_cast<std::size_t>(found - split.names.begin())];
  if (payload.size() != pattern.args.size()) {
    error_with_help(
        pattern.span,
        std::format("variant `@{}` carries {}, but the pattern destructures {}",
                    pattern.name, count_of(payload.size(), "value"),
                    pattern.args.size()),
        "pattern shape does not match the variant",
        std::format("Write `{}`.{}",
                    example_variant(pattern.name, payload.size()),
                    payload.empty() ? ""
                                    : " Use `_` for a value you do not "
                                      "need."));
    return wrong;
  }
  return payload;
}

auto checker::struct_pattern_parts(const ast::struct_pattern &pattern,
                                   type_id subject) -> std::vector<type_id> {
  const auto shape = session_.types_.strip_refinement(subject);
  // Copied: resolving a field type below may add entries to the table.
  const auto entry = session_.types_.entry(shape);
  if (entry.kind != type_kind::struct_kind) {
    report_wrong_shape(pattern.span, "a struct pattern", "a struct", subject,
                       "is not a struct");
    return std::vector<type_id>(pattern.fields.size(), k_error_type);
  }
  auto parts = std::vector<type_id>{};
  for (const auto &field : pattern.fields) {
    if (field.is_rest) {
      parts.push_back(k_unknown_type);
      continue;
    }
    if (const auto found = struct_field_type(entry, field.name)) {
      parts.push_back(check_field_visible(entry, field.name, field.span)
                          ? *found
                          : k_error_type);
      continue;
    }
    auto diag = diagnostic(
        diagnostic_level::error,
        std::format("no field `{}` on struct `{}`", field.name, entry.name),
        file_.file_id_);
    diag.with_label(field.span, "unknown field in pattern");
    auto names = std::vector<std::string>{};
    if (const auto *fields = struct_fields_of(entry);
        fields != nullptr && sees_privates_of(entry.module_name)) {
      for (const auto &declared : *fields) {
        names.push_back(declared.name);
      }
    }
    if (const auto suggestion = best_suggestion(field.name, names)) {
      diag.with_help(std::format("did you mean `{}`?", *suggestion));
    } else if (!names.empty()) {
      diag.with_help(std::format("The fields of `{}` are {}.", entry.name,
                                 quoted_names(names, "")));
    }
    emit_diag(diag);
    mark_error();
    parts.push_back(k_error_type);
  }
  return parts;
}

auto checker::check_literal_kind(token_kind kind, std::string_view spelling,
                                 source_span span, type_id subject) -> bool {
  const auto shape = session_.types_.strip_refinement(strip_refs(subject));
  const auto &types = session_.types_;
  const auto &entry = types.entry(shape);
  // A type parameter's bounds decide which literals it has (`infer_literal`),
  // as a category does for a `some A + c`, and an open type takes the
  // literal's.
  if (entry.kind == type_kind::type_param_kind ||
      promised_facts(shape).domain.has_value() ||
      (types.is_unknown(shape) && entry.kind != type_kind::param_app_kind)) {
    return true;
  }
  const auto is_named = [&](std::string_view name) -> bool {
    return entry.kind == type_kind::builtin_kind && entry.name == name;
  };
  auto fits = true;
  auto matches = std::string_view{};
  auto lacks = std::string_view{};
  switch (kind) {
  case token_kind::int_lit:
    fits = types.is_numeric(shape);
    matches = "a number";
    lacks = "is not a number";
    break;
  case token_kind::float_lit:
    fits = types.is_float(shape);
    matches = "a floating-point number";
    lacks = "is not a floating-point number";
    break;
  case token_kind::string_lit:
    fits = types.is_str(shape);
    matches = "a `str`";
    lacks = "is not a `str`";
    break;
  case token_kind::char_lit:
    fits = is_named("char");
    matches = "a `char`";
    lacks = "is not a `char`";
    break;
  case token_kind::kw_true:
  case token_kind::kw_false:
    fits = types.is_boolean(shape);
    matches = "a `bool`";
    lacks = "is not a `bool`";
    break;
  case token_kind::kw_unit:
    fits = types.is_unit(shape);
    matches = "the one value of the type `unit`";
    lacks = "is not `unit`";
    break;
  default:
    return true;
  }
  if (fits) {
    return true;
  }
  const auto pattern = std::format("the literal `{}`", spelling);
  if (kind == token_kind::string_lit && types.is_owned_string(shape)) {
    error_with_help(
        span,
        std::format("{} matches a `str`, but this value is a `string`",
                    pattern),
        "`string` is not a `str`",
        "Match the text the `string` holds, which `.as_str()` lends.");
    return false;
  }
  report_wrong_shape(span, pattern, matches, subject, lacks);
  return false;
}

auto checker::check_range_pattern(const ast::range_pattern &range,
                                  type_id subject) -> void {
  const auto shape = session_.types_.strip_refinement(subject);
  const auto &entry = session_.types_.entry(shape);
  const auto ordered =
      entry.kind == type_kind::type_param_kind ||
      promised_facts(shape).domain.has_value() ||
      (session_.types_.is_unknown(shape) &&
       entry.kind != type_kind::param_app_kind) ||
      session_.types_.is_numeric(shape) ||
      (entry.kind == type_kind::builtin_kind && entry.name == "char");
  if (!ordered) {
    report_wrong_shape(range.span, "a range pattern", "a number or a `char`",
                       subject, "is neither");
  }
  // Both ends of `'a'..='z'` are wrong for an `int32` in the same way, so
  // the first one's error is enough.
  const auto errors_before = errors_reported_;
  for (const auto *end : {range.start.get(), range.end.get()}) {
    if (end == nullptr) {
      continue;
    }
    const auto expected =
        ordered && errors_reported_ == errors_before ? subject : k_unknown_type;
    const auto *sign = ast::as<const ast::unary_expr>(end);
    const auto *literal = ast::as<const ast::literal_expr>(
        sign != nullptr ? sign->operand.get() : end);
    if (literal != nullptr &&
        !check_literal_kind(literal->lit_kind,
                            sign != nullptr ? "-" + literal->value
                                            : literal->value,
                            end->span, expected)) {
      continue;
    }
    const auto found = infer_expr(*end, expected);
    type_mismatch(end->span, expected, found, "from the match subject");
  }
}

// ==========================================================================
//  Match checking and exhaustiveness
// ==========================================================================

namespace {

using coverage_form = coverage_split::form;

/// What a pattern tests at the head of a column, with groups and reference
/// patterns looked through. Null for a pattern that matches anything there:
/// a wildcard, a binding, or a pattern already reported as an error.
auto coverage_head(const ast::pattern *pattern) -> const ast::pattern * {
  while (pattern != nullptr && !pattern->has_error) {
    switch (pattern->kind) {
    case ast::node_kind::wildcard_pattern:
    case ast::node_kind::binding_pattern:
      return nullptr;
    case ast::node_kind::group_pattern:
      pattern = ast::cast<const ast::group_pattern>(*pattern).inner.get();
      continue;
    case ast::node_kind::ref_pattern:
      pattern = ast::cast<const ast::ref_pattern>(*pattern).inner.get();
      continue;
    default:
      return pattern;
    }
  }
  return nullptr;
}

/// The rows with an or-pattern at the head of the first column replaced by
/// one row per alternative, and each head replaced by `coverage_head`.
auto expand_alternatives(const std::vector<coverage_row> &rows)
    -> std::vector<coverage_row> {
  auto out = std::vector<coverage_row>{};
  auto pending = std::vector<coverage_row>(rows.rbegin(), rows.rend());
  while (!pending.empty()) {
    auto row = std::move(pending.back());
    pending.pop_back();
    const auto *head = coverage_head(row.front());
    if (head != nullptr && head->kind == ast::node_kind::or_pattern) {
      const auto &alternatives =
          ast::cast<const ast::or_pattern>(*head).alternatives;
      for (const auto &alternative : std::views::reverse(alternatives)) {
        auto next = row;
        next.front() = alternative.get();
        pending.push_back(std::move(next));
      }
      continue;
    }
    row.front() = head;
    out.push_back(std::move(row));
  }
  return out;
}

/// How a column's head pattern relates to the column's constructors. `any`
/// matches every value; `constructor` names one; `test` is a literal or
/// range of an open type, or an array pattern on a list, which names none.
struct coverage_head_kind {
  enum class form : std::uint8_t { any, constructor, test };
  form kind = form::any;
  std::size_t constructor = 0;
};

/// Classifies `head` (already through `coverage_head`) against `split`. A
/// pattern of the wrong form for its column was reported where it was
/// checked, so it counts as `any` rather than as a second error here.
auto classify_head(const coverage_split &split,
                   const ast::pattern *head) -> coverage_head_kind {
  using k = coverage_head_kind::form;
  if (head == nullptr) {
    return {};
  }
  const auto named = [&](std::string_view name) -> coverage_head_kind {
    const auto found = std::ranges::find(split.names, name);
    return found == split.names.end()
               ? coverage_head_kind{}
               : coverage_head_kind{
                     .kind = k::constructor,
                     .constructor = static_cast<std::size_t>(
                         found - split.names.begin())};
  };
  switch (split.kind) {
  case coverage_form::trusted:
    return {};
  case coverage_form::open:
    if (split.long_array.has_value() &&
        head->kind == ast::node_kind::array_pattern) {
      const auto &elements = ast::cast<const ast::array_pattern>(*head).elements;
      if (std::ranges::all_of(elements, [](const auto &element) -> bool {
            return coverage_head(element.get()) == nullptr;
          })) {
        return {};
      }
    }
    return {.kind = k::test};
  case coverage_form::sum:
    return head->kind == ast::node_kind::constructor_pattern
               ? named(ast::cast<const ast::constructor_pattern>(*head).name)
               : coverage_head_kind{};
  case coverage_form::boolean:
    if (head->kind == ast::node_kind::literal_pattern) {
      const auto lit = ast::cast<const ast::literal_pattern>(*head).lit_kind;
      if (lit == token_kind::kw_true) {
        return named("true");
      }
      if (lit == token_kind::kw_false) {
        return named("false");
      }
    }
    return {};
  case coverage_form::product:
    switch (head->kind) {
    case ast::node_kind::tuple_pattern:
    case ast::node_kind::struct_pattern:
      return {.kind = k::constructor};
    case ast::node_kind::array_pattern:
      // A `list` is a struct of its own fields, and an array pattern tests
      // its length. Only a struct's parts have names.
      return {.kind = split.names.empty() ? k::constructor : k::test};
    default:
      return {};
    }
  }
  return {};
}

/// The patterns `head` gives the `arity` parts of the constructor it names.
/// A part the pattern leaves out (a struct field it does not name, or every
/// part of a pattern whose shape was reported as wrong) is null.
auto head_parts(const coverage_split &split, const ast::pattern &head,
                std::size_t arity) -> coverage_row {
  auto parts = coverage_row(arity, nullptr);
  const auto take = [&](const std::vector<ast::ptr<ast::pattern>> &items) {
    if (items.size() == arity) {
      for (std::size_t i = 0; i < arity; ++i) {
        parts[i] = items[i].get();
      }
    }
  };
  switch (head.kind) {
  case ast::node_kind::constructor_pattern:
    take(ast::cast<const ast::constructor_pattern>(head).args);
    break;
  case ast::node_kind::tuple_pattern:
    take(ast::cast<const ast::tuple_pattern>(head).elements);
    break;
  case ast::node_kind::array_pattern:
    take(ast::cast<const ast::array_pattern>(head).elements);
    break;
  case ast::node_kind::struct_pattern:
    for (const auto &field : ast::cast<const ast::struct_pattern>(head).fields) {
      const auto found = std::ranges::find(split.names, field.name);
      if (!field.is_rest && found != split.names.end()) {
        const auto index =
            static_cast<std::size_t>(found - split.names.begin());
        if (index < arity) {
          parts[index] = field.pattern.get();
        }
      }
    }
    break;
  default:
    break;
  }
  return parts;
}

/// The rows that match constructor `c` of the first column, each with that
/// column replaced by the patterns of `c`'s `arity` parts.
auto specialize_rows(const std::vector<coverage_row> &rows,
                     const coverage_split &split, std::size_t c,
                     std::size_t arity) -> std::vector<coverage_row> {
  using k = coverage_head_kind::form;
  auto out = std::vector<coverage_row>{};
  for (const auto &row : rows) {
    const auto head = classify_head(split, row.front());
    auto next = coverage_row{};
    if (head.kind == k::any) {
      next.assign(arity, nullptr);
    } else if (head.kind == k::constructor && head.constructor == c) {
      next = head_parts(split, *row.front(), arity);
    } else {
      continue;
    }
    next.insert(next.end(), row.begin() + 1, row.end());
    out.push_back(std::move(next));
  }
  return out;
}

/// The rows whose first column matches anything, without that column.
auto default_rows(const std::vector<coverage_row> &rows,
                  const coverage_split &split)
    -> std::vector<coverage_row> {
  auto out = std::vector<coverage_row>{};
  for (const auto &row : rows) {
    if (classify_head(split, row.front()).kind ==
        coverage_head_kind::form::any) {
      out.emplace_back(row.begin() + 1, row.end());
    }
  }
  return out;
}

/// The smallest integer that no row's first column lists, or none when a row
/// tests something other than an integer literal there.
auto unlisted_integer(const std::vector<coverage_row> &rows)
    -> std::optional<std::string> {
  auto listed = std::vector<std::string>{};
  for (const auto &row : rows) {
    const auto *head = row.front();
    if (head == nullptr) {
      continue;
    }
    if (head->kind != ast::node_kind::literal_pattern) {
      return std::nullopt;
    }
    const auto &literal = ast::cast<const ast::literal_pattern>(*head);
    if (literal.lit_kind != token_kind::int_lit ||
        !std::ranges::all_of(literal.value, [](char c) -> bool {
          return c >= '0' && c <= '9';
        })) {
      return std::nullopt;
    }
    // `-0` is 0; no other negative number is one of the candidates below.
    if (!literal.negated ||
        literal.value.find_first_not_of('0') == std::string::npos) {
      listed.push_back(literal.negated ? "0" : literal.value);
    }
  }
  // Every integer type holds these.
  for (int value = 0; value <= 127; ++value) {
    auto spelled = std::to_string(value);
    if (!std::ranges::contains(listed, spelled)) {
      return spelled;
    }
  }
  return std::nullopt;
}

auto join_spellings(std::span<const std::string> parts) -> std::string {
  auto out = std::string{};
  for (const auto &part : parts) {
    out += out.empty() ? part : ", " + part;
  }
  return out;
}

/// Whether `witness` has a `_` of its own, not one inside a name.
auto has_open_part(std::string_view witness) -> bool {
  const auto is_name_char = [](char c) -> bool {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
  };
  for (std::size_t i = 0; i < witness.size(); ++i) {
    if (witness[i] == '_' && (i == 0 || !is_name_char(witness[i - 1])) &&
        (i + 1 == witness.size() || !is_name_char(witness[i + 1]))) {
      return true;
    }
  }
  return false;
}

} // namespace

auto checker::coverage_split_of(type_id id) -> coverage_split {
  const auto settled =
      leaf_ctxt_.meta_count() == 0 ? id : leaf_ctxt_.zonk(id);
  const auto shape = base_shape(settled);
  auto split = coverage_split{};
  split.type = shape;
  if (session_.types_.is_unknown(shape)) {
    return split;
  }
  // Copied: resolving a field type below may add entries to the table.
  const auto entry = session_.types_.entry(shape);
  if (session_.types_.is_boolean(shape)) {
    split.kind = coverage_form::boolean;
    split.parts = {{}, {}};
    split.names = {"true", "false"};
    return split;
  }
  if (session_.types_.is_unit(shape)) {
    split.kind = coverage_form::product;
    split.parts = {{}};
    return split;
  }
  switch (entry.kind) {
  case type_kind::builtin_kind:
    split.kind = entry.name == "never" ? coverage_form::sum : coverage_form::open;
    return split;
  case type_kind::builtin_generic_kind:
    if (entry.name == "option" && !entry.args.empty()) {
      split.kind = coverage_form::sum;
      split.parts = {{entry.args[0]}, {}};
      split.names = {"some", "none"};
    } else if (entry.name == "result" && entry.args.size() >= 2) {
      split.kind = coverage_form::sum;
      split.parts = {{entry.args[0]}, {entry.args[1]}};
      split.names = {"ok", "err"};
    } else {
      split.kind = coverage_form::open;
    }
    return split;
  case type_kind::sum_kind:
    if (const auto *variants = sum_variants_of(entry)) {
      split.kind = coverage_form::sum;
      for (const auto &variant : *variants) {
        split.parts.push_back(variant_payload_types(entry, variant));
        split.names.push_back(variant.name);
      }
    }
    return split;
  case type_kind::tuple_kind:
    split.kind = coverage_form::product;
    split.parts = {entry.args};
    return split;
  case type_kind::struct_kind:
    if (const auto *fields = struct_fields_of(entry)) {
      auto members = std::vector<type_id>{};
      for (const auto &field : *fields) {
        members.push_back(
            struct_field_type(entry, field.name).value_or(k_unknown_type));
        split.names.push_back(field.name);
      }
      split.kind = coverage_form::product;
      split.parts = {std::move(members)};
    }
    return split;
  case type_kind::array_kind:
    // A longer array is open: its patterns list every element, and a
    // product of that many parts is more than the check should walk.
    if (entry.array_size.has_value() && *entry.array_size <= 64) {
      split.kind = coverage_form::product;
      split.parts = {std::vector<type_id>(
          static_cast<std::size_t>(*entry.array_size), entry.result)};
    } else {
      split.kind = coverage_form::open;
      split.long_array = entry.array_size;
    }
    return split;
  case type_kind::fn_kind:
  case type_kind::ptr_kind:
    split.kind = coverage_form::open;
    return split;
  default:
    return split;
  }
}

/// Maranget's usefulness of the all-wildcard row: a constructor column that
/// the rows name completely is split into its constructors' parts, and any
/// other column keeps only the rows that match anything there.
auto checker::uncovered_values(const std::vector<coverage_row> &rows,
                               const std::vector<type_id> &columns,
                               coverage_search &search)
    -> std::optional<std::vector<std::string>> {
  using k = coverage_head_kind::form;
  if (search.budget == 0) {
    return std::nullopt;
  }
  --search.budget;
  if (columns.empty()) {
    return rows.empty() ? std::optional(std::vector<std::string>{})
                        : std::nullopt;
  }
  const auto expanded = expand_alternatives(rows);
  const auto rest = std::vector<type_id>(columns.begin() + 1, columns.end());
  const auto split = coverage_split_of(columns.front());
  auto used = std::vector<bool>(split.parts.size(), false);
  for (const auto &row : expanded) {
    const auto head = classify_head(split, row.front());
    if (head.kind == k::constructor && head.constructor < used.size()) {
      used[head.constructor] = true;
    }
  }
  // A product has one constructor, so a row that tests it at all is enough
  // to split it; with none, its parts need not be walked.
  const auto complete =
      split.kind == coverage_form::product
          ? std::ranges::any_of(used, [](bool u) -> bool { return u; })
          : (split.kind == coverage_form::sum ||
             split.kind == coverage_form::boolean) &&
                std::ranges::all_of(used, [](bool u) -> bool { return u; });
  if (complete) {
    for (std::size_t c = 0; c < split.parts.size(); ++c) {
      const auto &parts = split.parts[c];
      auto sub_columns = parts;
      sub_columns.insert(sub_columns.end(), rest.begin(), rest.end());
      auto found = uncovered_values(
          specialize_rows(expanded, split, c, parts.size()), sub_columns,
          search);
      if (found) {
        const auto arity = static_cast<std::ptrdiff_t>(parts.size());
        auto head = std::string{};
        if (split.kind == coverage_form::product) {
          const auto spelled =
              std::span<const std::string>(*found).first(parts.size());
          const auto &shape = session_.types_.entry(split.type);
          if (shape.kind == type_kind::struct_kind) {
            auto named = std::vector<std::string>{};
            for (std::size_t i = 0; i < spelled.size(); ++i) {
              if (spelled[i] != "_" && i < split.names.size()) {
                named.push_back(std::format("{}: {}", split.names[i],
                                            spelled[i]));
              }
            }
            if (named.size() < spelled.size()) {
              named.emplace_back("..");
            }
            head = std::format("{{ {} }}", join_spellings(named));
          } else if (shape.kind == type_kind::array_kind) {
            head = std::format("[{}]", join_spellings(spelled));
          } else if (spelled.size() == 1) {
            head = std::format("({},)", spelled.front());
          } else {
            head = std::format("({})", join_spellings(spelled));
          }
        } else if (split.kind == coverage_form::boolean) {
          head = split.names[c];
        } else {
          head = parts.empty()
                     ? std::format("@{}", split.names[c])
                     : std::format("@{}({})", split.names[c],
                                   join_spellings(std::span<const std::string>(
                                                      *found)
                                                      .first(parts.size())));
        }
        auto out = std::vector<std::string>{std::move(head)};
        out.insert(out.end(), found->begin() + arity, found->end());
        return out;
      }
    }
    return std::nullopt;
  }
  auto found = uncovered_values(default_rows(expanded, split), rest, search);
  if (!found) {
    return std::nullopt;
  }
  auto head = std::string{"_"};
  if (const auto missing = std::ranges::find(used, false);
      (split.kind == coverage_form::sum ||
       split.kind == coverage_form::boolean) &&
      missing != used.end()) {
    const auto c = static_cast<std::size_t>(missing - used.begin());
    const auto arity = split.parts[c].size();
    head = split.kind == coverage_form::boolean ? split.names[c]
           : arity == 0
               ? std::format("@{}", split.names[c])
               : std::format("@{}({})", split.names[c],
                             join_spellings(
                                 std::vector<std::string>(arity, "_")));
  } else if (split.kind == coverage_form::open && search.names_integers &&
             std::ranges::any_of(expanded, [](const coverage_row &row) -> bool {
               return row.front() != nullptr;
             })) {
    const auto named = unlisted_integer(expanded);
    search.vague = search.vague || !named.has_value();
    head = named.value_or(head);
  }
  found->insert(found->begin(), std::move(head));
  return found;
}

/// Reports a match whose unguarded arms leave some value of the subject's
/// type uncovered. Patterns are checked inside tuples, structs, fixed
/// arrays and variant payloads, so `(true, true)` and `(false, _)` leave
/// `(true, false)`. A sum or `bool` subject whose arms never name some of
/// its variants is reported with all of them; otherwise one uncovered
/// value is named, with `_` for a part any value of which is uncovered. A
/// type the check cannot list (an integer, a `str`, a list) is covered only
/// by a wildcard; an unknown type or a type parameter is not checked.
auto checker::check_match_exhaustiveness(
    type_id subject, source_span span, const std::vector<ast::match_arm> &arms)
    -> void {
  using k = coverage_head_kind::form;
  auto rows = std::vector<coverage_row>{};
  for (const auto &arm : arms) {
    if (arm.guard != nullptr) {
      continue; // guarded arms never guarantee coverage
    }
    // An arm reported as an error counts as covering, so its mistake is not
    // reported a second time as a missing arm.
    const auto *pattern = arm.pattern == nullptr || arm.has_error
                              ? nullptr
                              : &ast::cast<const ast::pattern>(*arm.pattern);
    if (pattern != nullptr && is_wrong_pattern(*pattern)) {
      pattern = nullptr;
    }
    if (coverage_head(pattern) == nullptr) {
      return; // covers every value on its own
    }
    rows.push_back(coverage_row{pattern});
  }
  if (mentions_type_var(settle(subject))) {
    defer_coverage("this `match`", subject,
                   [this, span, &arms](type_id settled) -> void {
                     check_match_exhaustiveness(settled, span, arms);
                   });
    return;
  }

  const auto split = coverage_split_of(subject);
  const auto shown = session_.types_.display(split.type);
  const auto expanded = expand_alternatives(rows);
  const auto names_constructors = split.kind == coverage_form::sum ||
                                  split.kind == coverage_form::boolean;
  if (names_constructors &&
      std::ranges::none_of(expanded, [&](const coverage_row &row) -> bool {
        return classify_head(split, row.front()).kind == k::any;
      })) {
    auto used = std::vector<bool>(split.parts.size(), false);
    for (const auto &row : expanded) {
      const auto head = classify_head(split, row.front());
      if (head.kind == k::constructor && head.constructor < used.size()) {
        used[head.constructor] = true;
      }
    }
    auto missing = std::string{};
    for (std::size_t c = 0; c < used.size(); ++c) {
      if (!used[c]) {
        missing += std::format(
            "{}`{}{}`", missing.empty() ? "" : ", ",
            split.kind == coverage_form::boolean ? "" : "@", split.names[c]);
      }
    }
    if (!missing.empty()) {
      auto diag = diagnostic(
          diagnostic_level::error,
          std::format("non-exhaustive match on `{}`: {} not covered", shown,
                      missing),
          file_.file_id_);
      diag.with_label(span, "missing match arms");
      diag.with_help(std::format(
          "Handle {} explicitly, or add a final `_ => ...` arm.", missing));
      emit_diag(diag);
      mark_error();
      return;
    }
  }

  auto search = coverage_search{};
  const auto found = uncovered_values(rows, {subject}, search);
  if (!found || found->empty()) {
    return;
  }
  const auto &witness = found->front();
  if (witness == "_") {
    error_with_help(span, std::format("non-exhaustive match on `{}`", shown),
                    "these arms may not cover every value",
                    "Add a final `_ => ...` arm to handle the remaining "
                    "values.");
    return;
  }
  auto diag = diagnostic(
      diagnostic_level::error,
      std::format("non-exhaustive match on `{}`: `{}` not covered", shown,
                  witness),
      file_.file_id_);
  diag.with_label(span, "missing match arms");
  if (has_open_part(witness)) {
    diag.with_note(std::format(
        "in `{}`, each `_` stands for a value of that part that no arm "
        "covers",
        witness));
  }
  diag.with_help(std::format(
      "Add an arm for `{}`, or a final `_ => ...` arm.", witness));
  emit_diag(diag);
  mark_error();
}

auto checker::check_irrefutable_pattern(const ast::pattern &pattern,
                                        type_id raw_subject, type_id subject,
                                        binding_origin origin,
                                        irrefutable_position position)
    -> void {
  const auto saved = std::exchange(function_.pattern_must_match_, true);
  check_owning_pattern(pattern, raw_subject, subject, origin);
  function_.pattern_must_match_ = saved;
  require_irrefutable(pattern, subject, position);
}

auto checker::require_irrefutable(const ast::pattern &pattern, type_id subject,
                                  irrefutable_position position) -> void {
  // A pattern of the wrong shape or type has had its error.
  if (coverage_head(&pattern) == nullptr || is_wrong_pattern(pattern)) {
    return;
  }
  if (mentions_type_var(settle(subject))) {
    defer_coverage("this pattern", subject,
                   [this, &pattern, position](type_id settled) -> void {
                     require_irrefutable(pattern, settled, position);
                   });
    return;
  }
  auto search = coverage_search{.names_integers = true};
  const auto found =
      uncovered_values({coverage_row{&pattern}}, {subject}, search);
  if (!found || found->empty()) {
    return;
  }
  const auto &witness = found->front();
  const auto split = coverage_split_of(subject);
  const auto shown = session_.types_.display(split.type);
  auto label = std::string_view{};
  auto help = std::string_view{};
  switch (position) {
  case irrefutable_position::parameter:
    label = "a parameter's pattern must match every argument";
    help = "Give the parameter a plain name, and take its value apart in the "
           "body with `match` or `if let`.";
    break;
  case irrefutable_position::let_binding:
    label = "a `let` without `else` must match every value";
    help = "Add an `else:` block that leaves, as in `let ... = ... else:`, or "
           "use `if let` or `match`.";
    break;
  case irrefutable_position::loop_head:
    label = "a `for` head must match every element";
    help = "Give the element a plain name, and take it apart in the loop's "
           "body with `if let` or `match`.";
    break;
  case irrefutable_position::comprehension_head:
    label = "a `for` head must match every element";
    help = "Give the element a plain name, and take it apart after the `=>` "
           "with `match`.";
    break;
  }
  auto diag = diagnostic(
      diagnostic_level::error,
      search.vague || witness == "_"
          ? std::format("this pattern does not match every value of `{}`",
                        shown)
          : std::format("this pattern does not match every value of `{}`: "
                        "`{}` is not matched",
                        shown, witness),
      file_.file_id_);
  diag.with_label(pattern.span, std::string(label));
  // An array pattern of another length than a fixed one was reported as the
  // wrong shape.
  if (const auto *head = coverage_head(&pattern);
      head != nullptr && head->kind == ast::node_kind::array_pattern &&
      session_.types_.entry(split.type).kind != type_kind::array_kind) {
    diag.with_note(std::format(
        "the pattern matches only a length of {}, and a `{}` can have any "
        "length",
        ast::cast<const ast::array_pattern>(*head).elements.size(), shown));
  }
  diag.with_help(std::string(help));
  emit_diag(diag);
  mark_error();
}

/// Types a `match` expression or statement: infers the subject (if any),
/// checks each arm's pattern against it, requires a `bool` guard, joins
/// arm result types via `join_branch_type`, and finally checks
/// exhaustiveness. Shared by `match_expr` and `match_stmt` handling.
auto checker::check_match(const ast::expr *subject,
                          const std::vector<ast::match_arm> &arms,
                          type_id expected, source_span span) -> type_id {
  auto subject_type = k_unknown_type;
  auto raw_subject_type = k_unknown_type;
  if (subject != nullptr) {
    raw_subject_type = infer_expr(*subject, k_unknown_type);
    subject_type = strip_refs(raw_subject_type);
    // Patterns match what the subject refers to.
    record_through(*subject, raw_subject_type);
  }

  auto values = std::vector<const ast::node *>{};
  for (const auto &arm : arms) {
    values.push_back(arm.body_expr != nullptr  ? arm.body_expr.get()
                     : !arm.body_stmts.empty() ? arm.body_stmts.back().get()
                                               : nullptr);
  }
  const auto found = check_alike(
      values, expected, part_hint::literals,
      [&](size_t part, type_id wanted) -> type_id {
        const auto &arm = arms[part];
        push_scope();
        if (arm.pattern != nullptr) {
          check_owning_pattern(ast::cast<const ast::pattern>(*arm.pattern),
                               raw_subject_type, subject_type,
                               binding_origin::pattern_binding);
        }
        if (arm.guard != nullptr) {
          require_bool(*arm.guard, "a match guard");
        }
        const auto type = arm.body_expr != nullptr
                              ? infer_expr(*arm.body_expr, wanted)
                              : check_body_nodes(arm.body_stmts, wanted);
        pop_scope();
        return type;
      });
  auto result = expected;
  auto from_branch = false;
  for (size_t part = 0; part < arms.size(); ++part) {
    const auto &arm = arms[part];
    result = join_branch_type(
        result, found[part],
        arm.body_expr != nullptr ? arm.body_expr->span : arm.span, "`match`",
        from_branch);
    from_branch = from_branch || branch_produces_value(found[part]);
  }

  check_match_exhaustiveness(subject_type,
                             subject != nullptr ? subject->span : span, arms);
  for (const auto &arm : arms) {
    record_arm_conversion(arm, result);
  }
  return result;
}

} // namespace cinder::semantic::detail
