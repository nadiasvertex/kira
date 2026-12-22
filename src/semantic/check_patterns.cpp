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

  // Splitting an element is a point of demand: whether it *is* a tuple has
  // to be known to say so.
  const auto element = demand_shape(raw_element);
  const auto element_entry = session_.types_.entry(element);
  const auto is_tuple = element_entry.kind == type_kind::tuple_kind;
  // Point at the loop variables. The enclosing statement's span runs to
  // the end of the body, so using it would underline the loop's last line
  // rather than the names actually at fault.
  auto vars_span = source_span{};
  for (const auto *pattern : patterns) {
    if (pattern == nullptr) {
      continue;
    }
    vars_span = vars_span.empty() ? pattern->span
                                  : source_span{.start = vars_span.start,
                                                .end = pattern->span.end};
  }

  if (is_tuple && element_entry.args.size() != patterns.size()) {
    error_with_help(
        vars_span,
        std::format("this loop binds {} names, but each element of `{}` has {}",
                    patterns.size(), session_.types_.display(element),
                    element_entry.args.size()),
        "the number of loop variables must match the element's arity",
        "write one name per component, or bind the whole element with a "
        "single name and index it");
  } else if (!is_tuple && !session_.types_.is_unknown(element)) {
    error_with_help(
        vars_span,
        std::format("this loop binds {} names, but `{}` is not a tuple",
                    patterns.size(), session_.types_.display(element)),
        "only a tuple element can be split across several loop variables",
        "use a single loop variable here");
  }

  for (size_t i = 0; i < patterns.size(); ++i) {
    if (patterns[i] == nullptr) {
      continue;
    }
    const auto component = is_tuple && i < element_entry.args.size()
                               ? element_entry.args[i]
                               : k_unknown_type;
    check_irrefutable_pattern(*patterns[i], component, component,
                              binding_origin::pattern_binding, position);
  }
}

/// Checks `pattern` against `raw_subject`. Inside a `let`'s destructuring,
/// a pattern matched against a reference binds parts of what the reference
/// points at, which the `let` does not own, so everything below it is
/// bound as an ordinary pattern binding.
auto checker::check_pattern(const ast::pattern &pattern, type_id raw_subject)
    -> void {
  const auto &entry = session_.types_.entry(raw_subject);
  const auto owned = !session_.types_.is_unknown(raw_subject) &&
                     entry.kind != type_kind::ref_kind &&
                     entry.kind != type_kind::ptr_kind &&
                     pattern.kind != ast::node_kind::ref_pattern;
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
  const auto &entry = session_.types_.entry(raw_subject);
  const auto saved = function_.owning_pattern_origin_;
  const auto saved_shared = function_.pattern_through_shared_;
  function_.owning_pattern_origin_ =
      !session_.types_.is_unknown(raw_subject) &&
              entry.kind != type_kind::ref_kind &&
              entry.kind != type_kind::ptr_kind
          ? std::optional<binding_origin>{origin}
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
  if (entry.kind != type_kind::ref_kind) {
    if (!session_.types_.is_unknown(matched)) {
      const auto shown = session_.types_.display(matched);
      error_with_help(
          pattern.span,
          std::format("a `&` pattern matches a reference, but this value is "
                      "a `{}`",
                      shown),
          std::format("`{}` is not a reference", shown),
          "Remove the `&`: the pattern after it matches the value itself.");
    }
    check_pattern(*pattern.inner, matched);
    return;
  }
  const auto referent = entry.result;
  const auto saved_below = std::exchange(function_.below_ref_pattern_, true);
  if (!head.has_value()) {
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
  // and leaves the type open for a later use to say.
  const auto subject = pattern.kind == ast::node_kind::binding_pattern ||
                               pattern.kind == ast::node_kind::wildcard_pattern
                           ? raw_subject
                           : demand_shape(raw_subject);
  const auto stripped = strip_refs(subject);
  const auto &entry = session_.types_.entry(stripped);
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
    auto &lit = pattern_literals_.emplace_back();
    lit.lit_kind = literal.lit_kind;
    lit.value = literal.value;
    lit.span = literal.span;
    const auto found = infer_literal(lit, stripped);
    type_mismatch(literal.span, stripped, found, "from the match subject");
    return;
  }
  case ast::node_kind::tuple_pattern: {
    const auto &tuple = ast::cast<const ast::tuple_pattern>(pattern);
    if (entry.kind == type_kind::tuple_kind &&
        entry.args.size() != tuple.elements.size()) {
      error(tuple.span,
            std::format("tuple pattern has {} element{}, but `{}` has {}",
                        tuple.elements.size(),
                        tuple.elements.size() == 1 ? "" : "s",
                        session_.types_.display(stripped), entry.args.size()),
            "pattern shape does not match the value");
    } else if (entry.kind == type_kind::array_kind &&
               entry.array_size.has_value() &&
               *entry.array_size != tuple.elements.size()) {
      error(tuple.span,
            std::format("tuple pattern has {} element{}, but `{}` has {}",
                        tuple.elements.size(),
                        tuple.elements.size() == 1 ? "" : "s",
                        session_.types_.display(stripped), *entry.array_size),
            "pattern shape does not match the value");
    }
    for (size_t i = 0; i < tuple.elements.size(); ++i) {
      if (tuple.elements[i] != nullptr) {
        const auto element =
            entry.kind == type_kind::tuple_kind && i < entry.args.size()
                ? entry.args[i]
            : entry.kind == type_kind::array_kind ? entry.result
                                                  : k_unknown_type;
        check_pattern(*tuple.elements[i], element);
      }
    }
    return;
  }
  case ast::node_kind::constructor_pattern: {
    const auto &ctor = ast::cast<const ast::constructor_pattern>(pattern);
    check_constructor_pattern(ctor, stripped);
    return;
  }
  case ast::node_kind::struct_pattern: {
    const auto &struct_pattern = ast::cast<const ast::struct_pattern>(pattern);
    for (const auto &field : struct_pattern.fields) {
      if (field.is_rest) {
        continue;
      }
      auto field_type = k_unknown_type;
      if (entry.kind == type_kind::struct_kind) {
        if (const auto found = struct_field_type(entry, field.name)) {
          field_type = check_field_visible(entry, field.name, field.span)
                           ? *found
                           : k_error_type;
        } else {
          error(field.span,
                std::format("no field `{}` on struct `{}`", field.name,
                            entry.name),
                "unknown field in pattern");
        }
      }
      // A shorthand field (`{x}`, field.pattern == nullptr) has no
      // sub-pattern node to key `session_.node_types_` against, so it's
      // recorded here instead — see `session_.struct_pattern_field_types_`'s
      // doc comment.
      session_.struct_pattern_field_types_[&field] = field_type;
      if (field.pattern != nullptr) {
        check_pattern(*field.pattern, field_type);
      } else if (!field.name.empty()) {
        bind_value(field.name, field_type,
                   pattern_binding_origin(false, &field, field_type), field.span);
      }
    }
    return;
  }
  case ast::node_kind::array_pattern: {
    const auto &array = ast::cast<const ast::array_pattern>(pattern);
    const auto element = element_type_of(stripped, array.span);
    for (const auto &item : array.elements) {
      if (item != nullptr) {
        check_pattern(*item, element);
      }
    }
    return;
  }
  case ast::node_kind::range_pattern: {
    const auto &range = ast::cast<const ast::range_pattern>(pattern);
    if (range.start != nullptr) {
      const auto found = infer_expr(*range.start, stripped);
      type_mismatch(range.start->span, stripped, found,
                    "from the match subject");
    }
    if (range.end != nullptr) {
      const auto found = infer_expr(*range.end, stripped);
      type_mismatch(range.end->span, stripped, found, "from the match subject");
    }
    return;
  }
  // A `|` or a group takes nothing apart: its parts match the value it was
  // handed, a reference included, and an `as` name binds that value.
  case ast::node_kind::or_pattern: {
    record_expr_type(pattern, subject);
    const auto &alternatives = ast::cast<const ast::or_pattern>(pattern);
    for (const auto &alternative : alternatives.alternatives) {
      if (alternative != nullptr) {
        check_whole(*alternative, subject);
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

/// Checks a `@variant(...)` pattern against the sum type it should match:
/// resolves prelude option/result variants specially, otherwise looks up
/// the variant on `subject`'s sum type and checks the destructured
/// sub-patterns against its declared payload types, reporting an unknown
/// variant or wrong destructuring arity.
auto checker::check_constructor_pattern(const ast::constructor_pattern &ctor,
                                        type_id subject) -> void {
  const auto &entry = session_.types_.entry(subject);

  // `option` and `result` variants. A sum type's own variants are looked up
  // on it below, so a user sum type may name its variants `@ok` or `@none`
  // (todo 35).
  if (entry.kind != type_kind::sum_kind &&
      (ctor.name == "some" || ctor.name == "none" || ctor.name == "ok" ||
       ctor.name == "err")) {
    auto inner = k_unknown_type;
    if (entry.kind == type_kind::builtin_generic_kind) {
      if (entry.name == "option" && !entry.args.empty()) {
        inner = entry.args[0];
      } else if (entry.name == "result") {
        const auto slot = ctor.name == "err" ? 1u : 0u;
        if (slot < entry.args.size()) {
          inner = entry.args[slot];
        }
      }
    }
    for (const auto &arg : ctor.args) {
      if (arg != nullptr) {
        check_pattern(*arg, inner);
      }
    }
    return;
  }

  if (entry.kind == type_kind::sum_kind) {
    const auto *variant = find_variant(entry, ctor.name);
    if (variant == nullptr) {
      auto diag =
          diagnostic(diagnostic_level::error,
                     std::format("unknown variant `@{}` for sum type `{}`",
                                 ctor.name, entry.name),
                     file_.file_id_);
      diag.with_label(ctor.span, "no such variant");
      if (const auto *variants = sum_variants_of(entry)) {
        auto names = std::string{};
        for (const auto &candidate : *variants) {
          if (!names.empty()) {
            names += ", ";
          }
          names += std::format("`@{}`", candidate.name);
        }
        diag.with_note(
            std::format("`{}` declares the variants {}", entry.name, names));
      }
      emit_diag(diag);
      mark_error();
      for (const auto &arg : ctor.args) {
        if (arg != nullptr) {
          check_pattern(*arg, k_unknown_type);
        }
      }
      return;
    }

    const auto payload = variant_payload_types(entry, *variant);
    if (ctor.args.size() != payload.size()) {
      error(ctor.span,
            std::format("variant `@{}` carries {} value{}, but the pattern "
                        "destructures {}",
                        ctor.name, payload.size(),
                        payload.size() == 1 ? "" : "s", ctor.args.size()),
            "pattern shape does not match the variant");
    }
    for (size_t i = 0; i < ctor.args.size(); ++i) {
      if (ctor.args[i] != nullptr) {
        check_pattern(*ctor.args[i],
                      i < payload.size() ? payload[i] : k_unknown_type);
      }
    }
    return;
  }

  // Unknown subject — still resolve nested bindings.
  for (const auto &arg : ctor.args) {
    if (arg != nullptr) {
      check_pattern(*arg, k_unknown_type);
    }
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
/// range of an open type, which names none; `never` matches no value (an
/// array pattern of the wrong length).
struct coverage_head_kind {
  enum class form : std::uint8_t { any, constructor, test, never };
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
      if (elements.size() != *split.long_array) {
        return {.kind = k::never};
      }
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
  case coverage_form::product: {
    const auto arity = split.parts.empty() ? 0 : split.parts.front().size();
    switch (head->kind) {
    case ast::node_kind::tuple_pattern:
    case ast::node_kind::struct_pattern:
      return {.kind = k::constructor};
    case ast::node_kind::array_pattern:
      return ast::cast<const ast::array_pattern>(*head).elements.size() ==
                     arity
                 ? coverage_head_kind{.kind = k::constructor}
                 : coverage_head_kind{.kind = k::never};
    default:
      return {};
    }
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
    listed.push_back(literal.value);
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
    rows.push_back(coverage_row{
        arm.pattern == nullptr || arm.has_error
            ? nullptr
            : &ast::cast<const ast::pattern>(*arm.pattern)});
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
  const auto errors_before = errors_emitted_;
  check_owning_pattern(pattern, raw_subject, subject, origin);
  // A pattern of the wrong shape or type has had its error.
  if (errors_emitted_ != errors_before) {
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
  if (const auto *head = coverage_head(&pattern);
      head != nullptr && head->kind == ast::node_kind::array_pattern) {
    const auto listed =
        ast::cast<const ast::array_pattern>(*head).elements.size();
    const auto &entry = session_.types_.entry(split.type);
    if (entry.kind != type_kind::array_kind) {
      diag.with_note(std::format("the pattern matches only a length of {}, and "
                                 "a `{}` can have any length",
                                 listed, shown));
    } else if (entry.array_size.has_value() && *entry.array_size != listed) {
      diag.with_note(std::format("the pattern lists {} element{}, and the "
                                 "array has {}",
                                 listed, listed == 1 ? "" : "s",
                                 *entry.array_size));
    }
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

  auto result = expected;
  auto from_branch = false;
  for (const auto &arm : arms) {
    push_scope();
    if (arm.pattern != nullptr) {
      check_owning_pattern(ast::cast<const ast::pattern>(*arm.pattern),
                           raw_subject_type, subject_type,
                           binding_origin::pattern_binding);
    }
    if (arm.guard != nullptr) {
      require_bool(*arm.guard, "a match guard");
    }
    type_id arm_type;
    source_span body_span;
    if (arm.body_expr != nullptr) {
      arm_type = infer_expr(*arm.body_expr, expected);
      body_span = arm.body_expr->span;
    } else {
      arm_type = check_body_nodes(arm.body_stmts, expected);
      body_span = arm.span;
    }
    result = join_branch_type(result, arm_type, body_span, "`match`",
                              from_branch);
    from_branch = from_branch || branch_produces_value(arm_type);
    pop_scope();
  }

  if (!arms.empty()) {
    check_match_exhaustiveness(subject_type,
                               subject != nullptr ? subject->span : span, arms);
  }
  for (const auto &arm : arms) {
    record_arm_conversion(arm, result);
  }
  return result;
}

} // namespace cinder::semantic::detail
