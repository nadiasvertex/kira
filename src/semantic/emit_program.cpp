#include "src/semantic/emit.h"

#include <algorithm>
#include <expected>
#include <format>
#include <map>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "src/semantic/emit_builder.h"
#include "src/parser/ast_traversal.h"
#include "src/semantic/analysis.h"
#include "src/semantic/check.h"
#include "src/semantic/checker_results.h"
#include "src/semantic/comptime_backend.h"

namespace cinder::core {

checked_program::checked_program()
    : output_(std::make_unique<semantic::checker_output>()) {}

checked_program::checked_program(
    std::unique_ptr<semantic::checker_output> output)
    : output_(std::move(output)) {}

checked_program::checked_program(checked_program &&) noexcept = default;

auto checked_program::operator=(checked_program &&) noexcept
    -> checked_program & = default;

checked_program::~checked_program() = default;

auto facts_of(semantic::checker_output &out) -> program_facts {
  return program_facts(program_facts::tables{
      .types = &out.types,
      .shapes = &out.shapes,
      .open_shapes = &out.open_shapes,
      .drop_plans = &out.drop_plans,
      .trait_method_signatures = &out.trait_method_signatures,
      .impl_trait_methods = &out.impl_trait_methods,
      .classes = &out.classes,
      .static_globals = &out.static_global_defs,
      .static_global_owners = &out.static_global_owners,
      .fmt_types = &out.fmt_types,
      .bounds = &out.bounds,
      .overrides = &out.overrides,
      .instance_sites = &out.instance_sites});
}

auto checked_program::facts() const -> program_facts {
  return facts_of(*output_);
}

auto checked_program::core() const -> emitted_program & { return output_->core; }

namespace {

/// The `deriving` clause each derived method came from, by its declaration:
/// its spans are in the standard library's `deriving.cn`, not the module's
/// file.
auto derived_origins(const emit_source &source)
    -> std::unordered_map<const ast::func_decl *, source_span> {
  auto out = std::unordered_map<const ast::func_decl *, source_span>{};
  for (const auto &splice : source.synthesized_item_splices) {
    if (splice.impl == nullptr || !splice.derived_from.has_value()) {
      continue;
    }
    for (const auto &item : splice.impl->items) {
      if (const auto *decl = ast::as<const ast::func_decl>(item.get())) {
        out.insert_or_assign(decl, *splice.derived_from);
      }
    }
  }
  return out;
}

/// The bare target-type name an `impl`/`extend` block's methods are named
/// under (`Target::method`), the name HIR knows them by. Any other target
/// shape has no methods to lower, so it is not enumerated here.
///
/// A generic block (`extend[T] list[T]`) has no instance of its own to
/// lower, so lowering skips it whatever its target; its methods are
/// templates, named `list::push` after the target's bare name. Those of an
/// array are named `array::push`.
[[nodiscard]] auto simple_target_name(const ast::type_expr *for_type,
                                      bool generic_block)
    -> std::optional<std::string> {
  if (for_type == nullptr) {
    return std::nullopt;
  }
  if (generic_block && for_type->kind == ast::node_kind::array_type) {
    return "array";
  }
  if (for_type->kind != ast::node_kind::named_type) {
    return std::nullopt;
  }
  const auto &named = ast::cast<const ast::named_type>(*for_type);
  if (named.path.empty() || (!named.type_args.empty() && !generic_block)) {
    return std::nullopt;
  }
  return named.path.back();
}

[[nodiscard]] auto is_generic_template(const ast::func_decl &decl) -> bool {
  return !decl.type_params.empty() &&
         std::ranges::all_of(decl.type_params, [](const auto &param) -> bool {
           return !param.name.empty();
         });
}

/// What kind of generic template a planned function is.
enum class template_kind : std::uint8_t {
  none,
  /// Declared type or value parameters, its own or its block's.
  declared,
  /// An unannotated parameter the body leaves open (`open_param_templates`).
  implicit,
  /// A copy of an implicit one at the parameters of another template
  /// (`semantic::symbolic_instance`).
  symbolic,
};

/// Which functions of a program a `module_planner` enumerates.
enum class plan_scope : std::uint8_t {
  run_time,
  /// The module-level `static def`s and their instances, which run on the
  /// compile-time VM.
  compile_time,
  /// The default bodies of traits, as templates over `self`.
  trait_defaults,
};

/// One function the module will hold, before its body is built.
struct planned_function {
  const ast::func_decl *decl = nullptr;
  std::string name;
  bool generated = false;
  template_kind generic = template_kind::none;
  /// The enclosing generic `impl`/`extend` block's parameters.
  const std::vector<ast::type_param> *block_params = nullptr;
  /// A trait's default body, whose first type parameter is `self`.
  bool over_self = false;
};

/// An `intrinsic def` a module declares, before its signature is built.
struct planned_intrinsic {
  const ast::func_decl *decl = nullptr;
  std::string name;
  const std::vector<ast::type_param> *block_params = nullptr;
};

/// Everything one module will hold.
struct module_plan {
  std::string name;
  std::optional<file_id_type> file_id;
  std::vector<planned_function> functions;
  std::vector<const ast::static_decl *> statics;
  std::vector<planned_intrinsic> intrinsics;
};

/// Enumerates the functions of each module, its synthesized items, its inline
/// submodules and the functor instances, under the names and owner modules
/// HIR knows them by.
///
/// With `compile_time`, it enumerates only the module-level `static def`s
/// and their instances instead: the functions that run on the compile-time
/// VM, which the ownership check reads but run-time lowering never sees.
class module_planner {
public:
  module_planner(const emit_source &source, plan_scope scope)
      : src_(source), scope_(scope) {}

  auto plan_items(const std::vector<ast::ptr<ast::node>> &items,
                  module_plan &plan) const -> void {
    auto &out = plan.functions;
    auto &statics = plan.statics;
    if (scope_ == plan_scope::compile_time) {
      plan_compile_time_items(items, plan);
      return;
    }
    if (scope_ == plan_scope::trait_defaults) {
      plan_trait_defaults(items, plan);
      return;
    }
    for (const auto &item : items) {
      if (item == nullptr) {
        continue;
      }
      switch (item->kind) {
      case ast::node_kind::static_decl: {
        const auto &decl = ast::cast<const ast::static_decl>(*item);
        if (src_.static_global_defs.contains(&decl)) {
          statics.push_back(&decl);
        }
        break;
      }
      case ast::node_kind::impl_decl:
        plan_impl(ast::cast<const ast::impl_decl>(*item), false, plan);
        break;
      case ast::node_kind::extend_decl:
        plan_extend(ast::cast<const ast::extend_decl>(*item), plan);
        break;
      case ast::node_kind::func_decl: {
        const auto &decl = ast::cast<const ast::func_decl>(*item);
        if (decl.modifiers.is_intrinsic) {
          plan.intrinsics.push_back({.decl = &decl, .name = decl.name});
          break;
        }
        if (decl.modifiers.is_static) {
          // Compile-time only, generic or not: no runtime body to hold.
          break;
        }
        out.push_back(planned(decl, decl.name));
        break;
      }
      default:
        break;
      }
    }
  }

  /// `decl` as the function `name`: a template when it, or the `impl` or
  /// `extend` block `block_params` belongs to, has type parameters.
  [[nodiscard]] auto
  planned(const ast::func_decl &decl, std::string name,
          const std::vector<ast::type_param> *block_params = nullptr,
          bool generated = false) const -> planned_function {
    auto generic = template_kind::none;
    if (src_.is_open_param_template(decl)) {
      generic = template_kind::implicit;
    } else if (block_params != nullptr || is_generic_template(decl)) {
      generic = template_kind::declared;
    }
    return {.decl = &decl,
            .name = std::move(name),
            .generated = generated,
            .generic = generic,
            .block_params = block_params};
  }

  auto plan_synthesized(const std::string &module_name,
                        module_plan &plan) const -> void {
    auto &out = plan.functions;
    // In every scope: only the one that builds its template builds it.
    auto symbolic = std::vector<const ast::func_decl *>{};
    for (const auto &[decl, instance] : src_.symbolic_instances) {
      if (instance.owner_module == module_name && instance.usable() &&
          !instance.for_result) {
        symbolic.push_back(decl);
      }
    }
    std::ranges::sort(symbolic, {}, &ast::func_decl::name);
    for (const auto *decl : symbolic) {
      out.push_back({.decl = decl,
                     .name = decl->name,
                     .generic = template_kind::symbolic});
    }
    if (scope_ == plan_scope::trait_defaults) {
      return;
    }
    if (scope_ == plan_scope::compile_time) {
      // The instances of a generic `static def`, each run on its own.
      for (const auto &instance : src_.const_generic_instances) {
        if (instance.owner_module == module_name && instance.decl != nullptr &&
            src_.comptime_only_functions.contains(instance.decl)) {
          out.push_back({.decl = instance.decl, .name = instance.decl->name});
        }
      }
      return;
    }
    for (const auto &method : src_.synthesized_trait_defaults) {
      if (method.owner_module == module_name && method.decl != nullptr &&
          !method.unusable) {
        // A template or not by the rule for the impl's written methods.
        out.push_back(planned(*method.decl,
                              std::format("{}::{}", method.target_type_name,
                                          method.decl->name),
                              method.block_type_params));
      }
    }
    for (const auto &instance : src_.const_generic_instances) {
      if (instance.owner_module != module_name || instance.decl == nullptr ||
          src_.comptime_only_functions.contains(instance.decl)) {
        continue;
      }
      out.push_back({.decl = instance.decl, .name = instance.decl->name});
    }
    for (const auto &splice : src_.synthesized_item_splices) {
      if (splice.owner_module == module_name && splice.impl != nullptr) {
        plan_impl(*splice.impl, true, plan);
      }
    }
    plan_referents(module_name, plan);
  }

private:
  /// The globals that references in the statics of `module_name` point at,
  /// which no item declares. A global that is built when the program starts
  /// can hold the address only of one built before it, so they come first.
  auto plan_referents(const std::string &module_name, module_plan &plan) const
      -> void {
    auto found = std::vector<std::pair<std::size_t, const ast::static_decl *>>{};
    for (const auto &[decl, def] : src_.static_global_defs) {
      if (!def.referent.has_value()) {
        continue;
      }
      if (const auto owner = src_.static_global_owners.find(def.name);
          owner != src_.static_global_owners.end() &&
          owner->second == module_name) {
        found.emplace_back(*def.referent, decl);
      }
    }
    std::ranges::sort(found);
    const auto decls = found | std::views::values;
    plan.statics.insert(plan.statics.begin(), decls.begin(), decls.end());
  }

  /// The module-level `static def`s of `items`: a generic one as its
  /// template, which is checked once like any other.
  auto plan_compile_time_items(const std::vector<ast::ptr<ast::node>> &items,
                               module_plan &plan) const -> void {
    for (const auto &item : items) {
      if (item == nullptr || item->kind != ast::node_kind::func_decl) {
        continue;
      }
      const auto &decl = ast::cast<const ast::func_decl>(*item);
      if (!decl.modifiers.is_static || decl.modifiers.is_intrinsic ||
          decl.name.empty() ||
          !src_.comptime_only_functions.contains(&decl)) {
        continue;
      }
      plan.functions.push_back(
          {.decl = &decl,
           .name = decl.name,
           .generic = is_generic_template(decl) ? template_kind::declared
                                                : template_kind::none});
    }
  }

  /// The methods with a body of each trait of `items`.
  auto plan_trait_defaults(const std::vector<ast::ptr<ast::node>> &items,
                           module_plan &plan) const -> void {
    for (const auto &item : items) {
      const auto *trait = ast::as<const ast::trait_decl>(item.get());
      if (trait == nullptr || trait->has_error) {
        continue;
      }
      for (const auto &member : trait->items) {
        const auto *decl = ast::as<const ast::func_decl>(member.get());
        if (decl == nullptr || decl->has_error || decl->modifiers.is_static ||
            decl->modifiers.is_intrinsic ||
            (decl->body_expr == nullptr && decl->body_stmts.empty())) {
          continue;
        }
        auto made = planned(*decl, std::format("{}::{}", trait->name, decl->name),
                            &trait->type_params);
        made.over_self = true;
        plan.functions.push_back(std::move(made));
      }
    }
  }

  /// The methods of an `impl`/`extend` block named `target`. A block with
  /// type parameters makes every method a template.
  auto plan_block(const std::vector<ast::ptr<ast::node>> &items,
                  const std::vector<ast::type_param> &block_params,
                  const std::string &target, bool generated,
                  module_plan &plan) const -> void {
    const auto generic_block = !block_params.empty();
    for (const auto &item : items) {
      if (item == nullptr || item->kind != ast::node_kind::func_decl) {
        continue;
      }
      const auto &decl = ast::cast<const ast::func_decl>(*item);
      const auto name = std::format("{}::{}", target, decl.name);
      if (decl.modifiers.is_intrinsic) {
        plan.intrinsics.push_back(
            {.decl = &decl,
             .name = name,
             .block_params = generic_block ? &block_params : nullptr});
        continue;
      }
      plan.functions.push_back(planned(decl, name,
                                       generic_block ? &block_params : nullptr,
                                       generated));
    }
  }

  auto plan_impl(const ast::impl_decl &impl, bool generated,
                 module_plan &plan) const -> void {
    const auto target =
        simple_target_name(impl.for_type.get(), !impl.type_params.empty());
    if (!target.has_value()) {
      return;
    }
    plan_block(impl.items, impl.type_params, *target, generated, plan);
  }

  auto plan_extend(const ast::extend_decl &extend, module_plan &plan) const
      -> void {
    const auto target = simple_target_name(extend.for_type.get(),
                                           !extend.type_params.empty());
    if (!target.has_value()) {
      return;
    }
    plan_block(extend.items, extend.type_params, *target, false, plan);
  }

  const emit_source &src_;
  plan_scope scope_ = plan_scope::run_time;
};

class program_emitter {
public:
  program_emitter(const emit_source &source, bool contract_checks,
                  plan_scope scope = plan_scope::run_time,
                  std::map<std::string, module> *cache = nullptr)
      : src_(source), planner_(source, scope), cache_(cache),
        contract_checks_(contract_checks),
        compile_time_(scope == plan_scope::compile_time) {}
  program_emitter(const program_emitter &) = delete;
  auto operator=(const program_emitter &) -> program_emitter & = delete;
  program_emitter(program_emitter &&) = delete;
  auto operator=(program_emitter &&) -> program_emitter & = delete;
  ~program_emitter() = default;

  /// The type ids of a template's parameters: its block's, then its own.
  [[nodiscard]] auto declared_params(
      const ast::func_decl &decl,
      const std::vector<ast::type_param> *block_params) -> std::vector<type_id> {
    auto params = std::vector<type_id>{};
    const auto add = [&](const std::vector<ast::type_param> &list) {
      for (const auto &param : list) {
        if (!param.name.empty()) {
          params.push_back(src_.types.type_param(
              param.name, param.higher_kinded_arity, &param));
        }
      }
    };
    if (block_params != nullptr) {
      add(*block_params);
    }
    add(decl.type_params);
    return params;
  }

  /// What the bounds of a template say: its block's, then its own (inline
  /// and `where`), as the checker recorded them.
  [[nodiscard]] auto
  stated_bounds(const ast::func_decl &decl,
                  const std::vector<ast::type_param> *block_params) const
      -> declared_bounds {
    auto out = declared_bounds{};
    const auto add = [&](const std::vector<ast::type_param> *list) {
      if (list == nullptr) {
        return;
      }
      const auto found = src_.declared_bounds.find(list);
      if (found == src_.declared_bounds.end()) {
        return;
      }
      auto stated = found->second;
      for (auto &b : stated.bounds) {
        src_.settle_in_place(b.subject);
        src_.settle_in_place(b.args);
      }
      out.bounds.append_range(std::move(stated.bounds));
      out.copy_params.append_range(std::move(stated.copy_params));
      out.domains.append_range(std::move(stated.domains));
    };
    add(block_params);
    add(&decl.type_params);
    return out;
  }

  /// The signature the checker inferred for an implicit generic, if any.
  [[nodiscard]] auto implicit_signature_of(const ast::func_decl &decl) const
      -> const semantic::implicit_signature * {
    const auto found = src_.implicit_signatures.find(&decl);
    return found != src_.implicit_signatures.end() ? &found->second : nullptr;
  }

  /// An implicit generic's parameters: its declared ones, then one for each
  /// leaf of its signature (`implicit_signature::open_params`).
  [[nodiscard]] auto implicit_params(
      const ast::func_decl &decl,
      const std::vector<ast::type_param> *block_params) -> std::vector<type_id> {
    auto params = declared_params(decl, block_params);
    if (const auto found = src_.implicit_signatures.find(&decl);
        found != src_.implicit_signatures.end()) {
      for (const auto &[leaf, param] : found->second.open_params) {
        params.push_back(param);
      }
    }
    return params;
  }

  /// Records each planned template's parameters, so every body built later
  /// knows a call to a template when it meets one.
  auto register_templates(const module_plan &plan) -> void {
    for (const auto &planned : plan.functions) {
      switch (planned.generic) {
      case template_kind::none:
        break;
      case template_kind::declared:
        templates_.insert_or_assign(
            planned.decl, declared_params(*planned.decl, planned.block_params));
        break;
      case template_kind::implicit:
        templates_.insert_or_assign(planned.decl,
                                    implicit_params(*planned.decl,
                                                    planned.block_params));
        break;
      case template_kind::symbolic:
        // Those of its template, once every plan is read (`open_symbolic`).
        break;
      }
      if (planned.over_self) {
        auto &params = templates_.at(planned.decl);
        params.insert(params.begin(), src_.types.type_param("self"));
      }
      if (planned.generic != template_kind::none) {
        planned_templates_.insert_or_assign(planned.decl, planned);
      }
    }
  }

  /// Gives each symbolic instance the parameters of its template.
  auto open_symbolic() -> void {
    for (const auto &[decl, instance] : src_.symbolic_instances) {
      if (planned_templates_.contains(instance.root) &&
          planned_templates_.contains(decl)) {
        auto params = templates_.at(instance.root);
        templates_.insert_or_assign(decl, std::move(params));
      }
    }
  }

  /// Takes the templates `other` plans as ones that a body built here can
  /// call. They are built there.
  auto know_templates_of(const program_emitter &other) -> void {
    templates_.insert(other.templates_.begin(), other.templates_.end());
  }

  /// What a symbolic instance may assume: what its template states, and what
  /// the `static if`s around the calls add.
  [[nodiscard]] auto stated_for(const planned_function &planned)
      -> declared_bounds {
    if (planned.generic != template_kind::symbolic) {
      return stated_bounds(*planned.decl, planned.block_params);
    }
    const auto &instance = src_.symbolic_instances.at(planned.decl);
    const auto &root = planned_templates_.at(instance.root);
    auto stated = stated_bounds(*root.decl, root.block_params);
    stated.domains.append_range(instance.domains);
    stated.copy_params.append_range(instance.copy_params);
    return stated;
  }

  /// Takes out each template that calls a symbolic instance that was not
  /// built. It is checked per instance, as that one's function is.
  auto drop_callers_of_unbuilt() -> void {
    auto built = std::unordered_set<const ast::func_decl *>{};
    for (const auto &m : result_.modules) {
      for (const auto &f : m->functions) {
        built.insert(f->decl);
      }
    }
    const auto unbuilt_call =
        [&](const function &made) -> const ast::call_expr * {
      const ast::call_expr *found = nullptr;
      if (made.generic_params.empty() || made.decl == nullptr) {
        return found;
      }
      ast::walk(*made.decl, [&](const ast::node &node) -> bool {
        const auto *call = ast::as<const ast::call_expr>(&node);
        const auto record = call != nullptr
                                ? src_.resolved_callees.find(call)
                                : src_.resolved_callees.end();
        if (record != src_.resolved_callees.end() &&
            src_.symbolic_instances.contains(record->second.decl) &&
            !built.contains(record->second.decl)) {
          found = call;
        }
        return found == nullptr;
      });
      return found;
    };
    for (auto changed = true; changed;) {
      changed = false;
      for (auto at = std::size_t{0}; at < result_.modules.size(); ++at) {
        std::erase_if(
            result_.modules[at]->functions, [&](const auto &made) -> bool {
              const auto *call = unbuilt_call(*made);
              if (call == nullptr) {
                return false;
              }
              report(plans_[at], made->name,
                     failure{.construct = "uses a function checked per "
                                          "instance: its copy for this "
                                          "template was not built",
                             .detail = "",
                             .span = call->span,
                             .per_instance = true},
                     /*in_template=*/true);
              built.erase(made->decl);
              changed = true;
              return true;
            });
      }
    }
  }

  auto add_plan(module_plan plan) -> void {
    for (auto &planned : plan.functions) {
      planned.name = src_.function_name(*planned.decl, plan.name,
                                        std::move(planned.name));
    }
    register_templates(plan);
    plans_.push_back(std::move(plan));
  }

  auto report(const module_plan &plan, const std::string &function,
              const failure &why, bool in_template,
              emission_gap::item_kind item =
                  emission_gap::item_kind::function) -> void {
    auto construct = why.construct;
    // A template records only the decisions that hold for every instance;
    // the rest it leaves to them (`defer_to_instances`), so a record a
    // template body lacks is one of those.
    if (in_template && construct.starts_with("missing record: ") &&
        !construct.ends_with("(deferred to instances)")) {
      construct += " (deferred to instances)";
    }
    result_.gaps.push_back(emission_gap{.module = plan.name,
                                        .function = function,
                                        .file_id = plan.file_id,
                                        .span = why.span,
                                        .construct = std::move(construct),
                                        .detail = why.detail,
                                        .feature = why.feature,
                                        .unsettled = why.unsettled,
                                        .in_template = in_template,
                                        .per_instance =
                                            in_template && why.per_instance,
                                        .item = item});
  }

  auto build_module(const module_plan &plan) -> void {
    auto built = make_node<module>();
    built->name = plan.name;
    built->file_id = plan.file_id;
    for (const auto *decl : plan.statics) {
      auto def = src_.static_global_defs.at(decl);
      src_.settle_in_place(def);
      auto init = build_static_value(
          src_, def, built->name, decl->span,
          emit_options{.contract_checks = contract_checks_,
                       .compile_time = compile_time_});
      if (!init.has_value()) {
        report(plan, def.name, init.error(), false,
               emission_gap::item_kind::static_global);
        continue;
      }
      built->statics.push_back(static_global{.name = def.name,
                                             .module = built->name,
                                             .type = (*init)->return_type,
                                             .init = std::move(*init)});
    }
    for (const auto &planned : plan.intrinsics) {
      auto params = declared_params(*planned.decl, planned.block_params);
      const auto generic = !params.empty();
      auto signature =
          build_intrinsic_signature(src_, *planned.decl, std::move(params));
      if (!signature.has_value()) {
        report(plan, planned.name, signature.error(), false,
               emission_gap::item_kind::intrinsic);
        continue;
      }
      built->intrinsics.push_back(intrinsic_decl{
          .name = planned.name, .signature = *signature, .generic = generic});
    }
    for (const auto &planned : plan.functions) {
      const auto in_template = planned.generic != template_kind::none;
      const auto symbolic = planned.generic == template_kind::symbolic;
      if (symbolic && !planned_templates_.contains(
                          src_.symbolic_instances.at(planned.decl).root)) {
        // Another scope builds its template.
        continue;
      }
      // Chapter 4 checks an implicit generic against the bounds its body
      // implies, unless the body has a use no bound describes: that one is
      // checked per instance, and its template is built only for its
      // callers. Either way ownership is checked per instance.
      const auto implicit = planned.generic == template_kind::implicit;
      const auto *signature = implicit ? implicit_signature_of(*planned.decl)
                                       : nullptr;
      const auto per_instance =
          symbolic ||
          (implicit && (signature == nullptr || signature->per_instance));
      if (auto cached = take_cached(*planned.decl); cached != nullptr) {
        cached->checked_per_instance = per_instance;
        cached->ownership_per_instance = implicit;
        built->functions.push_back(std::move(cached));
        continue;
      }
      auto params = in_template ? templates_.at(planned.decl)
                                : std::vector<type_id>{};
      auto stated = in_template
                        ? stated_for(planned)
                        : declared_bounds{};
      auto function = build_function(
          src_, templates_, *planned.decl, planned.name,
          built->name, std::move(params), stated,
          emit_options{.contract_checks = contract_checks_,
                       .compile_time = compile_time_});
      if (!function.has_value()) {
        auto why = std::move(function.error());
        if (symbolic) {
          why.construct = std::format("symbolic instance: {}", why.construct);
          why.per_instance = true;
        }
        report(plan, planned.name, why, in_template);
        continue;
      }
      (*function)->generated = planned.generated;
      (*function)->checked_per_instance = per_instance;
      (*function)->ownership_per_instance = implicit || symbolic;
      (*function)->bounds = std::move(stated.bounds);
      if (implicit && !per_instance) {
        (*function)->bounds.insert((*function)->bounds.end(),
                                   signature->bounds.begin(),
                                   signature->bounds.end());
      }
      built->functions.push_back(std::move(*function));
    }
    result_.modules.push_back(std::move(built));
  }

  auto plan_submodules(const std::vector<ast::ptr<ast::node>> &items,
                       const std::string &parent,
                       std::optional<file_id_type> file_id) -> void {
    for (const auto &item : items) {
      if (item == nullptr || item->kind != ast::node_kind::sub_module_decl) {
        continue;
      }
      const auto &decl = ast::cast<const ast::sub_module_decl>(*item);
      if (decl.is_functor() || decl.items.empty()) {
        continue;
      }
      auto plan = module_plan{};
      plan.name =
          parent.empty() ? decl.name : std::format("{}.{}", parent, decl.name);
      plan.file_id = file_id;
      planner_.plan_items(decl.items, plan);
      planner_.plan_synthesized(plan.name, plan);
      const auto name = plan.name;
      add_plan(std::move(plan));
      plan_submodules(decl.items, name, file_id);
    }
  }

  auto plan_file(const semantic::parsed_module &input) -> void {
    const auto &file = *input.ast_file;
    auto plan = module_plan{};
    if (file.module_decl != nullptr) {
      for (const auto &segment : file.module_decl->path) {
        plan.name += plan.name.empty() ? segment : "." + segment;
      }
    }
    plan.file_id = input.file_id;
    planner_.plan_items(file.items, plan);
    planner_.plan_synthesized(plan.name, plan);
    const auto name = plan.name;
    add_plan(std::move(plan));
    plan_submodules(file.items, name, input.file_id);
  }

  auto plan_functors() -> void {
    auto order = std::vector<std::string>{};
    auto grouped = std::unordered_map<std::string, module_plan>{};
    for (const auto &instance : src_.functor_instances) {
      if (instance.decl == nullptr) {
        continue;
      }
      auto [it, inserted] = grouped.try_emplace(instance.owner_module);
      if (inserted) {
        order.push_back(instance.owner_module);
        it->second.name = instance.owner_module;
      }
      it->second.functions.push_back(planner_.planned(
          *instance.decl,
          instance.impl_target.empty()
              ? instance.decl->name
              : std::format("{}::{}", instance.impl_target,
                            instance.decl->name),
          instance.block_type_params));
    }
    for (const auto &name : order) {
      auto &plan = grouped.at(name);
      planner_.plan_synthesized(name, plan);
      add_plan(std::move(plan));
    }
  }

  auto build_all() -> void {
    open_symbolic();
    for (const auto &plan : plans_) {
      build_module(plan);
    }
    drop_callers_of_unbuilt();
    // Each instance points at its template, when the template was built.
    auto built_templates = std::unordered_map<const ast::func_decl *,
                                              const function *>{};
    for (const auto &m : result_.modules) {
      for (const auto &f : m->functions) {
        if (templates_.contains(f->decl)) {
          built_templates.emplace(f->decl, f.get());
        }
      }
    }
    const auto origins = derived_origins(src_);
    for (auto &m : result_.modules) {
      for (auto &f : m->functions) {
        if (const auto origin = origins.find(f->decl);
            origin != origins.end()) {
          f->derived_from = origin->second;
        }
        const auto tmpl = src_.settled(src_.instance_templates, f->decl);
        if (!tmpl.has_value()) {
          continue;
        }
        f->template_decl = (*tmpl);
        if (const auto found = built_templates.find((*tmpl));
            found != built_templates.end()) {
          f->instance_of = found->second;
        }
      }
    }
  }

  [[nodiscard]] auto take() -> emitted_program { return std::move(result_); }

private:
  /// The function the compile-time VM ran for `decl`, taken out of the
  /// compile-time cache, or null. It was emitted from the records as they
  /// were then. A record a function reads is final once the function is
  /// ready (`checker::live_source`), so emitting it again would give the
  /// same core.
  [[nodiscard]] auto take_cached(const ast::func_decl &decl) -> ptr<function> {
    if (cache_ == nullptr) {
      return nullptr;
    }
    for (auto &[name, cached] : *cache_) {
      for (auto &function : cached.functions) {
        if (function != nullptr && function->decl == &decl) {
          return std::move(function);
        }
      }
    }
    return nullptr;
  }

  const emit_source &src_;
  module_planner planner_;
  std::map<std::string, module> *cache_ = nullptr;
  bool contract_checks_ = true;
  /// Builds the compile-time functions (`module_planner`'s `compile_time`).
  bool compile_time_ = false;
  std::vector<module_plan> plans_;
  template_table templates_;
  /// Every planned template, by declaration.
  std::unordered_map<const ast::func_decl *, planned_function>
      planned_templates_;
  emitted_program result_;
};


} // namespace

auto emit_program(const emit_source &source,
                  std::span<const semantic::parsed_module> inputs,
                  const std::vector<bool> &file_has_errors,
                  const emit_options &options,
                  std::map<std::string, module> *compile_time_cache)
    -> emitted_program {
  const auto plan = [&](program_emitter &emitter) -> void {
    for (const auto &input : inputs) {
      if (input.ast_file == nullptr ||
          (static_cast<size_t>(input.file_id) < file_has_errors.size() &&
           file_has_errors[input.file_id])) {
        continue;
      }
      emitter.plan_file(input);
    }
  };
  auto emitter = program_emitter(source, options.contract_checks);
  plan(emitter);
  emitter.plan_functors();
  emitter.build_all();
  auto result = emitter.take();
  // The module-level `static def`s, which only the compile-time VM runs, so
  // the ownership check holds them to the same rules as run-time code. One
  // the VM ran is taken from the compile-time cache, which emitted it with
  // contracts checked; without them it is emitted again. One that cannot be
  // built cannot have run at compile time either, so its gap is not
  // reported.
  auto compile_time = program_emitter(
      source, options.contract_checks, plan_scope::compile_time,
      options.contract_checks ? compile_time_cache : nullptr);
  plan(compile_time);
  compile_time.know_templates_of(emitter);
  compile_time.build_all();
  auto built = compile_time.take();
  result.compile_time_modules = std::move(built.modules);
  result.compile_time_gaps = std::move(built.gaps);
  // A trait's default bodies as the trait's author wrote them.
  auto defaults = program_emitter(source, options.contract_checks,
                                  plan_scope::trait_defaults);
  plan(defaults);
  defaults.know_templates_of(emitter);
  defaults.build_all();
  auto checked = defaults.take();
  result.trait_default_modules = std::move(checked.modules);
  result.trait_default_gaps = std::move(checked.gaps);
  return result;
}

auto validate_program(const std::vector<semantic::parsed_module> &inputs,
                      diagnostic_bag &diag, std::vector<bool> &file_has_errors,
                      const semantic::semantic_options &options)
    -> checked_program {
  return checked_program(std::make_unique<semantic::checker_output>(
      semantic::validate_semantics(inputs, diag, file_has_errors, options)));
}

auto check_program(const std::vector<semantic::parsed_module> &inputs,
                   diagnostic_bag &diag, std::vector<bool> &file_has_errors,
                   semantic::comptime_backend *comptime, bool contract_checks)
    -> checked_program {
  return checked_program(std::make_unique<semantic::checker_output>(
      semantic::check_program(inputs, diag, file_has_errors,
                              semantic::semantic_options{
                                  .comptime = comptime,
                                  .contract_checks = contract_checks})));
}

} // namespace cinder::core
