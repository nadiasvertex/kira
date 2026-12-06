#include "src/semantic/conversion.h"

namespace cinder::semantic {

namespace {

/// The number of `&`/`&mut` layers on `id`, and the type under them.
struct reference_layers {
  int depth = 0;
  type_id referent = k_unknown_type;
};

[[nodiscard]] auto layers_of(const type_table &types, type_id id)
    -> reference_layers {
  auto out = reference_layers{.depth = 0, .referent = id};
  while (true) {
    out.referent = types.strip_refinement(out.referent);
    const auto &item = types.entry(out.referent);
    if (item.kind != type_kind::ref_kind) {
      return out;
    }
    ++out.depth;
    out.referent = item.result;
  }
}

[[nodiscard]] auto is_leaf(const type_table &types, type_id id) -> bool {
  return types.entry(id).kind == type_kind::type_var_kind;
}

} // namespace

auto classify_conversion(const type_table &types, type_id need, type_id have)
    -> conversion_kind {
  need = types.strip_refinement(need);
  have = types.strip_refinement(have);
  if (need == have) {
    return conversion_kind::none;
  }
  const auto &have_entry = types.entry(have);
  const auto &need_entry = types.entry(need);
  if (have_entry.kind == type_kind::builtin_kind && have_entry.name == "never") {
    return conversion_kind::never;
  }
  const auto want = layers_of(types, need);
  const auto got = layers_of(types, have);
  if (is_leaf(types, want.referent) || is_leaf(types, got.referent)) {
    // Which side holds more references is not known until the leaf is.
    return conversion_kind::pending;
  }
  if (types.is_str(want.referent) && types.is_owned_string(got.referent)) {
    return conversion_kind::lend_str;
  }
  if (need_entry.kind == type_kind::ptr_kind &&
      have_entry.kind == type_kind::ptr_kind && have_entry.is_mut &&
      !need_entry.is_mut) {
    return conversion_kind::weaken_ptr;
  }
  if (want.depth > got.depth) {
    return conversion_kind::borrow;
  }
  if (want.depth < got.depth) {
    return conversion_kind::read_through;
  }
  if (want.depth > 0 && have_entry.is_mut && !need_entry.is_mut) {
    return conversion_kind::weaken_ref;
  }
  return conversion_kind::none;
}

auto reference_depth(const type_table &types, type_id id) -> std::uint8_t {
  return static_cast<std::uint8_t>(layers_of(types, id).depth);
}

auto classify_lending(const type_table &types, lending record) -> lending {
  const auto layers = layers_of(types, record.have);
  if (is_leaf(types, layers.referent)) {
    record.pending = true;
    return record;
  }
  record.derefs = static_cast<std::uint8_t>(layers.depth);
  record.pending = false;
  return record;
}

auto conversion_name(conversion_kind kind) -> const char * {
  switch (kind) {
  case conversion_kind::none:
    return "none";
  case conversion_kind::lend_str:
    return "a `string` lent as a `str`";
  case conversion_kind::borrow:
    return "a borrow";
  case conversion_kind::weaken_ref:
    return "a `&mut` used as a `&`";
  case conversion_kind::read_through:
    return "a read through a reference";
  case conversion_kind::weaken_ptr:
    return "a `*mut` used as a `*`";
  case conversion_kind::never:
    return "`never`";
  case conversion_kind::pending:
    return "an undecided conversion";
  }
  return "an unknown conversion";
}

} // namespace cinder::semantic
