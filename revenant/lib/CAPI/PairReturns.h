//===- PairReturns.h - rax:rdx return evidence from call sites -*- C++ -*-===//
//
// rustc returns scalar pairs (slices, `Option<usize>`, `(T, U)` of two
// words) in rax:rdx. Win64 makes rdx volatile, so a caller that reads rdx
// after a call, before writing it, reads the callee's second result word.
// The scanner reports the direct call targets whose callers do that; the
// driver lifts those callees with a `{i64, i64}` return.
//
//===----------------------------------------------------------------------===//
#ifndef REVENANT_LIB_CAPI_PAIRRETURNS_H
#define REVENANT_LIB_CAPI_PAIRRETURNS_H

#include "revenant/Core/Program.h"

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"

#include <map>
#include <memory>
#include <optional>
#include <utility>

namespace llvm {
class MCInstrInfo;
class MCRegisterInfo;
} // namespace llvm

namespace revenant {

class PairReturnScanner {
public:
  PairReturnScanner();
  ~PairReturnScanner();
  /// Adds to `Targets` every direct call target in `F` whose result rdx
  /// the code after the call reads. When `F` itself returns a pair, rdx
  /// reaching its `ret` unwritten is such a read: the callee's second word
  /// is `F`'s. `Flows` receives (callee, next callee) where rdx reaches the
  /// next direct call unchanged: a read when that callee takes rdx.
  /// `IndirectSites` receives the indirect calls whose rdx is read, and
  /// `IndirectFlows` (site, next callee) where an indirect call's rdx
  /// reaches the next direct call unchanged.
  void scan(const Function &F, llvm::DenseSet<uint64_t> &Targets,
            bool ReturnsPair = false,
            llvm::SmallVectorImpl<std::pair<uint64_t, uint64_t>> *Flows =
                nullptr,
            llvm::DenseSet<uint64_t> *IndirectSites = nullptr,
            llvm::SmallVectorImpl<std::pair<uint64_t, uint64_t>> *IndirectFlows =
                nullptr) const;
  /// True when every `ret` of `F` follows a write of rdx made after the
  /// block's last call: the function hands its caller a second word (a
  /// vtable method returning `&dyn Trait` in rax:rdx).
  bool setsRdxAtReturns(const Function &F) const;
  /// True when every `ret` of `F` follows a direct call with neither rax
  /// nor rdx written in between: `F` returns what those callees return
  /// (`clone_waker` ends in `call raw_waker; ret`). `Callees` receives the
  /// calls, one per `ret`.
  bool forwardsAtReturns(const Function &F,
                         llvm::SmallVectorImpl<uint64_t> &Callees) const;
  /// The IAT slots: an indirect call through a register loaded from one
  /// is the import's (`mov rsi, [__imp_GetLastError]; ...; call rsi`),
  /// whose rdx is the Win64 scratch register, not a second word.
  void setImports(const std::map<Va, Extern> *Slots) { Imports = Slots; }

private:
  /// True when some path from the return of the call at `CallIndex` reads
  /// rdx before writing it; `Into` receives the first call rdx reaches.
  bool readsRdxAfter(const Function &F, size_t CallIndex, bool ReturnsPair,
                     std::optional<uint64_t> &Into) const;
  /// True when the register `call reg` at `CallIndex` jumps through is
  /// loaded from an import slot somewhere in `F`.
  bool callsLoadedImport(const Function &F, size_t CallIndex) const;

  std::unique_ptr<llvm::MCInstrInfo> MII;
  std::unique_ptr<llvm::MCRegisterInfo> MRI;
  const std::map<Va, Extern> *Imports = nullptr;
};

} // namespace revenant

#endif
