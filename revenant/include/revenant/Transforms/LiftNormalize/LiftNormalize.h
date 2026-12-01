//===- LiftNormalize.h - machine state to compiler IR ------------*- C++ -*-===//
#ifndef REVENANT_TRANSFORMS_LIFTNORMALIZE_H
#define REVENANT_TRANSFORMS_LIFTNORMALIZE_H
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/IR/PassManager.h"
#include <vector>
namespace revenant {
class LiftNormalizePass : public llvm::PassInfoMixin<LiftNormalizePass> {
public:
  llvm::PreservedAnalyses run(llvm::Function &, llvm::FunctionAnalysisManager &);
};
/// `revenant-frame-slots`: splits a lifted frame byte array whose addresses
/// escape into one alloca per object (see `splitFrame` in LiftNormalize.cpp),
/// the per-variable layout of a compiler's pre-optimization IR. The object
/// bounds of an escaped address are inferred from the frame's direct
/// accesses, so the ir-final storage tail runs it, not the cleanup the
/// source is built from.
class FrameSlotsPass : public llvm::PassInfoMixin<FrameSlotsPass> {
public:
  llvm::PreservedAnalyses run(llvm::Function &, llvm::FunctionAnalysisManager &);
};
/// `revenant-o0-slots`: ends cleanup of an unoptimized function (attribute
/// `revenant.o0`). Its frame slots kept their memory traffic through
/// cleanup as volatile accesses; this restores them, then removes what the
/// compiler's IR never had: outgoing stack arguments (passed directly),
/// slots that only ever hold an undefined register (callee-saved pushes)
/// and register-allocator spills (a slot written once with a value that is
/// also used directly, as RegAllocFast spills an SSA value across a call).
class UnoptimizedSlotsPass : public llvm::PassInfoMixin<UnoptimizedSlotsPass> {
public:
  llvm::PreservedAnalyses run(llvm::Function &, llvm::FunctionAnalysisManager &);
};
/// `revenant-o0-module`: in a binary built without optimization, marks every
/// function no library signature identified `revenant.o0`. Cleanup detects
/// an unoptimized function by its argument spills, which a function without
/// register arguments does not have; when most user functions with
/// arguments are unoptimized, the binary is, and so is the rest of its own
/// code. Identified library code linked in (the CRT) keeps its own shape.
class UnoptimizedModulePass : public llvm::PassInfoMixin<UnoptimizedModulePass> {
public:
  llvm::PreservedAnalyses run(llvm::Module &, llvm::ModuleAnalysisManager &);
};
/// `revenant-lift-abi`: recovers pointer parameters and returns, void and
/// narrow returns, and absolute addresses as module symbols.
/// `revenant-lift-abi(<function passes>)` then runs those passes, pass by
/// pass, over the functions it changed only: a later ABI round rewrites a
/// few hundred functions of thousands, and the rest need no new cleanup.
class LiftABIPass : public llvm::PassInfoMixin<LiftABIPass> {
public:
  LiftABIPass() = default;
  explicit LiftABIPass(std::vector<llvm::FunctionPassManager> Refine)
      : Refine(std::move(Refine)) {}
  llvm::PreservedAnalyses run(llvm::Module &, llvm::ModuleAnalysisManager &);

private:
  std::vector<llvm::FunctionPassManager> Refine;
};

/// Distributed equivalent of `LiftABIPass::run` over a set of independent
/// per-shard modules (each in its own `LLVMContext`). Runs constant address
/// resolution, interprocedural pointer/dead/narrow signature recovery,
/// signature rewriting, load/store/indirect-call retyping, and optional
/// per-shard `RunRefine` over touched definitions in parallel across shards.
void runLiftABISharded(
    llvm::ArrayRef<llvm::Module *> Shards,
    llvm::function_ref<void(llvm::Module &, llvm::ArrayRef<llvm::Function *>)>
        RunRefine = nullptr,
    llvm::function_ref<void(llvm::function_ref<void(size_t)>)> RunShards =
        nullptr);
class LiftStructsPass : public llvm::PassInfoMixin<LiftStructsPass> {
public:
  llvm::PreservedAnalyses run(llvm::Module &, llvm::ModuleAnalysisManager &);
};
} // namespace revenant
#endif
