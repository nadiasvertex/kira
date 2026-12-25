#include "src/semantic/emit_source.h"

namespace cinder::core {

auto emit_source::settle_in_place(std::vector<type_id> &ids) const -> void {
  for (auto &id : ids) {
    id = settle(id);
  }
}

auto emit_source::settle_in_place(semantic::reified_value &value) const
    -> void {
  value.type = settle(value.type);
  for (auto &part : value.parts) {
    settle_in_place(part);
  }
}

auto emit_source::settle_in_place(
    std::vector<semantic::reified_value> &values) const -> void {
  for (auto &value : values) {
    settle_in_place(value);
  }
}

auto emit_source::settle_in_place(std::vector<semantic::deref_step> &steps)
    const -> void {
  for (auto &step : steps) {
    step.callee_type = settle(step.callee_type);
    step.result = settle(step.result);
  }
}

auto emit_source::settle_in_place(semantic::place_reach &reach) const
    -> void {
  settle_in_place(reach.deref);
  settle_in_place(reach.deref_mut);
  if (reach.through.has_value()) {
    settle_in_place(*reach.through);
  }
}

auto emit_source::settle_in_place(semantic::place_record &record) const
    -> void {
  settle_in_place(record.base);
  for (auto &segment : record.segments) {
    settle_in_place(segment);
  }
}

auto emit_source::settle_in_place(
    semantic::iterator_loop_dispatch &dispatch) const -> void {
  dispatch.element_type = settle(dispatch.element_type);
  dispatch.adapter_result_type = settle(dispatch.adapter_result_type);
}

auto emit_source::settle_in_place(
    semantic::comprehension_dispatch &dispatch) const -> void {
  dispatch.list_type = settle(dispatch.list_type);
}

auto emit_source::settle_in_place(
    semantic::array_literal_conversion &conversion) const -> void {
  conversion.array_type = settle(conversion.array_type);
}

auto emit_source::settle_in_place(semantic::interp_dispatch &dispatch) const
    -> void {
  dispatch.value_type = settle(dispatch.value_type);
  for (auto &argument : dispatch.helper_args) {
    argument.type = settle(argument.type);
  }
}

auto emit_source::settle_in_place(semantic::task_record &record) const
    -> void {
  record.body = settle(record.body);
  record.task = settle(record.task);
}

auto emit_source::settle_in_place(semantic::layout_query &query) const
    -> void {
  query.operand = settle(query.operand);
}

auto emit_source::settle_in_place(semantic::stack_buffer_request &request)
    const -> void {
  request.element = settle(request.element);
}

auto emit_source::settle_in_place(
    std::vector<semantic::static_for_iteration> &iterations) const -> void {
  for (auto &iteration : iterations) {
    for (auto &[name, value] : iteration.bindings) {
      settle_in_place(value);
    }
    for (auto &[read, folded] : iteration.folded) {
      settle_in_place(folded);
    }
    for (auto &[nested, nested_iterations] : iteration.nested) {
      settle_in_place(nested_iterations);
    }
  }
}

auto emit_source::settle_in_place(semantic::static_global_def &def) const
    -> void {
  def.type = settle(def.type);
  settle_in_place(def.value);
}

auto emit_source::settle_in_place(semantic::implicit_signature &signature)
    const -> void {
  settle_in_place(signature.params);
  signature.result = settle(signature.result);
}

auto emit_source::settle_in_place(semantic::lending &record) const -> void {
  record.have = settle(record.have);
  if (record.pending) {
    record = semantic::classify_lending(types, record);
  }
}

auto emit_source::settle_in_place(semantic::resolved_callee &callee) const
    -> void {
  settle_in_place(callee.template_args);
  if (callee.bound.has_value()) {
    callee.bound->self_type = settle(callee.bound->self_type);
    settle_in_place(callee.bound->trait_args);
  }
}

auto emit_source::settle_in_place(semantic::conversion &record) const -> void {
  record.need = settle(record.need);
  record.have = settle(record.have);
  if (record.kind == semantic::conversion_kind::pending) {
    record.kind = semantic::classify_conversion(types, record.need, record.have);
  }
}

} // namespace cinder::core
