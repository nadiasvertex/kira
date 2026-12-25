#include "src/llvm_codegen/jit_support.h"

#include <bit>
#include <cstdint>
#include <format>
#include <stdexcept>
#include <utility>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wsign-conversion"
#pragma clang diagnostic ignored "-Wimplicit-int-conversion"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wshorten-64-to-32"
#pragma clang diagnostic ignored "-Wshadow"
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/IR/PassManager.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Instrumentation/AddressSanitizer.h>
#include <llvm/Transforms/Instrumentation/ThreadSanitizer.h>
#pragma clang diagnostic pop

#include "src/llvm_codegen/storage_codegen.h"

namespace cinder::llvm_codegen {

namespace {

using bytecode::numeric_kind;
using bytecode::panic_error;
using bytecode::slot_value;

auto ensure_native_target_initialized() -> void {
  static const auto initialized = [] -> bool {
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();
    return true;
  }();
  (void)initialized;
}

// Packs one native return value into the same `slot_value` bit pattern
// `bytecode::vm` would produce for the equivalent `numeric_kind` (mirrors
// vm.cpp's file-local `store_signed`/`store_unsigned`/`store_f32`/
// `store_f64`, which aren't exported for one JIT-execution caller to reuse).
[[nodiscard]] auto pack(int8_t v) -> slot_value {
  return slot_value{static_cast<int64_t>(v)};
}
[[nodiscard]] auto pack(int16_t v) -> slot_value {
  return slot_value{static_cast<int64_t>(v)};
}
[[nodiscard]] auto pack(int32_t v) -> slot_value {
  return slot_value{static_cast<int64_t>(v)};
}
[[nodiscard]] auto pack(int64_t v) -> slot_value { return slot_value{v}; }
[[nodiscard]] auto pack(uint8_t v) -> slot_value {
  return slot_value{static_cast<uint64_t>(v)};
}
[[nodiscard]] auto pack(uint16_t v) -> slot_value {
  return slot_value{static_cast<uint64_t>(v)};
}
[[nodiscard]] auto pack(uint32_t v) -> slot_value {
  return slot_value{static_cast<uint64_t>(v)};
}
[[nodiscard]] auto pack(uint64_t v) -> slot_value { return slot_value{v}; }
[[nodiscard]] auto pack(__int128 v) -> slot_value { return slot_value{v}; }
[[nodiscard]] auto pack(unsigned __int128 v) -> slot_value {
  return slot_value{v};
}
[[nodiscard]] auto pack(float v) -> slot_value {
  return slot_value{static_cast<uint64_t>(std::bit_cast<uint32_t>(v))};
}
[[nodiscard]] auto pack(double v) -> slot_value { return slot_value{v}; }
[[nodiscard]] auto pack(bool v) -> slot_value {
  return slot_value{static_cast<uint64_t>(v ? 1 : 0)};
}

template <typename T>
[[nodiscard]] auto call_and_pack(void *addr) -> slot_value {
  return pack(reinterpret_cast<T (*)()>(addr)());
}

} // namespace

auto current_host_sanitizer() -> host_sanitizer {
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
  return host_sanitizer::address;
#elif __has_feature(thread_sanitizer)
  return host_sanitizer::thread;
#endif
#endif
  return host_sanitizer::none;
}

auto instrument_for_host_sanitizer(llvm::Module &module) -> void {
  const auto sanitizer = current_host_sanitizer();
  if (sanitizer == host_sanitizer::none) {
    return;
  }
  // The passes choose their object-file conventions (COMDATs, constructor
  // sections) from the triple, which the JIT would otherwise fill in later.
  if (module.getTargetTriple().empty()) {
    module.setTargetTriple(llvm::Triple(llvm::sys::getProcessTriple()));
  }
  for (auto &fn : module) {
    if (fn.isDeclaration()) {
      continue;
    }
    fn.addFnAttr(sanitizer == host_sanitizer::address
                     ? llvm::Attribute::SanitizeAddress
                     : llvm::Attribute::SanitizeThread);
  }
  if (sanitizer == host_sanitizer::address) {
    for (auto &global : module.globals()) {
      auto meta = llvm::GlobalValue::SanitizerMetadata{};
      meta.NoAddress = true;
      global.setSanitizerMetadata(meta);
    }
  }

  auto loops = llvm::LoopAnalysisManager{};
  auto functions = llvm::FunctionAnalysisManager{};
  auto cgsccs = llvm::CGSCCAnalysisManager{};
  auto modules = llvm::ModuleAnalysisManager{};
  auto builder = llvm::PassBuilder{};
  builder.registerModuleAnalyses(modules);
  builder.registerCGSCCAnalyses(cgsccs);
  builder.registerFunctionAnalyses(functions);
  builder.registerLoopAnalyses(loops);
  builder.crossRegisterProxies(loops, functions, cgsccs, modules);

  auto passes = llvm::ModulePassManager{};
  if (sanitizer == host_sanitizer::address) {
    passes.addPass(llvm::AddressSanitizerPass(llvm::AddressSanitizerOptions{}));
  } else {
    passes.addPass(llvm::ModuleThreadSanitizerPass());
    passes.addPass(
        llvm::createModuleToFunctionPassAdaptor(llvm::ThreadSanitizerPass()));
  }
  passes.run(module, modules);
}

auto jit_target(optimization_level level)
    -> std::expected<llvm::orc::JITTargetMachineBuilder, std::string> {
  ensure_native_target_initialized();
  auto target = llvm::orc::JITTargetMachineBuilder::detectHost();
  if (!target) {
    return std::unexpected(llvm::toString(target.takeError()));
  }
  switch (level) {
  case optimization_level::o0:
    target->setCodeGenOptLevel(llvm::CodeGenOptLevel::None);
    break;
  case optimization_level::o1:
    target->setCodeGenOptLevel(llvm::CodeGenOptLevel::Less);
    break;
  case optimization_level::o2:
    target->setCodeGenOptLevel(llvm::CodeGenOptLevel::Default);
    break;
  case optimization_level::o3:
    target->setCodeGenOptLevel(llvm::CodeGenOptLevel::Aggressive);
    break;
  }
  return std::move(*target);
}

auto jit_module::create(compiled_module module, optimization_level level)
    -> std::expected<jit_module, std::string> {
  auto target = jit_target(level);
  if (!target.has_value()) {
    return std::unexpected(target.error());
  }
  optimize_module(*module.module, level);
  // After optimization, where `-fsanitize=` places it for C++.
  instrument_for_host_sanitizer(*module.module);

  auto builder = llvm::orc::LLJITBuilder();
  builder.setJITTargetMachineBuilder(std::move(*target));
  auto jit = builder.create();
  if (!jit) {
    return std::unexpected(llvm::toString(jit.takeError()));
  }

  auto generator =
      llvm::orc::DynamicLibrarySearchGenerator::GetForCurrentProcess(
          (*jit)->getDataLayout().getGlobalPrefix());
  if (!generator) {
    return std::unexpected(llvm::toString(generator.takeError()));
  }
  (*jit)->getMainJITDylib().addGenerator(std::move(*generator));

  auto add_error = (*jit)->addIRModule(llvm::orc::ThreadSafeModule(
      std::move(module.module), std::move(module.context)));
  if (add_error) {
    return std::unexpected(llvm::toString(std::move(add_error)));
  }

  // Runs `llvm.global_ctors` (codegen.cpp's `__cinder_static_init`, if any
  // reified `static let` exists) — a real AOT-linked executable gets this
  // for free from its C runtime's normal startup sequence (`.init_array`),
  // but the JIT has no such implicit hook, so it has to be asked for
  // explicitly before any looked-up symbol can safely read a static global.
  auto init_error = (*jit)->initialize((*jit)->getMainJITDylib());
  if (init_error) {
    return std::unexpected(llvm::toString(std::move(init_error)));
  }

  return jit_module(std::move(*jit));
}

auto jit_module::run(std::string_view name,
                     std::optional<numeric_kind> return_kind) const
    -> std::expected<jit_result, bytecode::panic_reason> {
  auto symbol = jit_->lookup(name);
  if (!symbol) {
    throw std::runtime_error(
        std::format("jit_module::run: symbol `{}` not found: {}", name,
                    llvm::toString(symbol.takeError())));
  }
  auto *addr = symbol->toPtr<void *>();

  try {
    if (!return_kind.has_value()) {
      reinterpret_cast<void (*)()>(addr)();
      return jit_result{.has_value = false};
    }
    switch (*return_kind) {
    case numeric_kind::i8:
      return jit_result{.has_value = true,
                        .value = call_and_pack<int8_t>(addr)};
    case numeric_kind::i16:
      return jit_result{.has_value = true,
                        .value = call_and_pack<int16_t>(addr)};
    case numeric_kind::i32:
      return jit_result{.has_value = true,
                        .value = call_and_pack<int32_t>(addr)};
    case numeric_kind::i64:
      return jit_result{.has_value = true,
                        .value = call_and_pack<int64_t>(addr)};
    case numeric_kind::u8:
      return jit_result{.has_value = true,
                        .value = call_and_pack<uint8_t>(addr)};
    case numeric_kind::u16:
      return jit_result{.has_value = true,
                        .value = call_and_pack<uint16_t>(addr)};
    case numeric_kind::u32:
    case numeric_kind::character:
      return jit_result{.has_value = true,
                        .value = call_and_pack<uint32_t>(addr)};
    case numeric_kind::u64:
      return jit_result{.has_value = true,
                        .value = call_and_pack<uint64_t>(addr)};
    case numeric_kind::i128:
      return jit_result{.has_value = true,
                        .value = call_and_pack<__int128>(addr)};
    case numeric_kind::u128:
      return jit_result{.has_value = true,
                        .value = call_and_pack<unsigned __int128>(addr)};
    case numeric_kind::f32:
      return jit_result{.has_value = true, .value = call_and_pack<float>(addr)};
    case numeric_kind::f64:
      return jit_result{.has_value = true,
                        .value = call_and_pack<double>(addr)};
    case numeric_kind::boolean:
      return jit_result{.has_value = true, .value = call_and_pack<bool>(addr)};
    }
    throw std::runtime_error("jit_module::run: unhandled numeric_kind");
  } catch (const panic_error &ex) {
    return std::unexpected(ex.reason());
  }
}

auto jit_module::run_storage(std::string_view name,
                             std::span<const uint64_t> args, void *result) const
    -> std::expected<void, bytecode::panic_reason> {
  const auto thunk = std::string(k_storage_entry_prefix) + std::string(name);
  auto symbol = jit_->lookup(thunk);
  if (!symbol) {
    throw std::runtime_error(
        std::format("jit_module::run_storage: symbol `{}` not found: {}", thunk,
                    llvm::toString(symbol.takeError())));
  }
  auto *addr = symbol->toPtr<void *>();
  try {
    reinterpret_cast<void (*)(const uint64_t *, void *)>(addr)(args.data(),
                                                               result);
    return {};
  } catch (const panic_error &ex) {
    return std::unexpected(ex.reason());
  }
}

} // namespace cinder::llvm_codegen
