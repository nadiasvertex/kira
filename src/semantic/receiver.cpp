#include "src/semantic/receiver.h"

#include "src/parser/ast.h"
#include "src/parser/ast_traversal.h"

namespace cinder::semantic {

auto declared_receiver(const ast::func_decl &decl) -> receiver_mode {
  if (decl.params.empty() || decl.params.front().pattern == nullptr) {
    return receiver_mode::none;
  }
  const auto &param = decl.params.front();
  const auto *binding =
      ast::as<const ast::binding_pattern>(param.pattern.get());
  if (binding == nullptr || binding->name != "self") {
    return receiver_mode::none;
  }
  if (param.type_annotation == nullptr) {
    return binding->is_mut ? receiver_mode::exclusive : receiver_mode::shared;
  }
  const auto *ref = ast::as<const ast::ref_type>(param.type_annotation.get());
  if (ref == nullptr) {
    return receiver_mode::consuming;
  }
  return ref->is_mut ? receiver_mode::exclusive : receiver_mode::shared;
}

} // namespace cinder::semantic
