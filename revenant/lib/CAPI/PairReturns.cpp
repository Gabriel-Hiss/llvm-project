//===- PairReturns.cpp - rax:rdx return evidence from call sites ----------===//
//
// See PairReturns.h.
//
//===----------------------------------------------------------------------===//
#include "PairReturns.h"

#include "X86MCTargetDesc.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/TargetParser/Triple.h"

#include <string>

using namespace llvm;

namespace revenant {

namespace {
/// How far past a call the scan looks for the first rdx access.
constexpr unsigned Window = 16;

enum class RdxUse { None, Read, Written };

/// `xor edx, edx` and `sub edx, edx` name rdx only to clear it.
bool zeroIdiom(const MCInst &I, const MCRegisterInfo &MRI) {
  switch (I.getOpcode()) {
  case X86::XOR32rr:
  case X86::XOR64rr:
  case X86::SUB32rr:
  case X86::SUB64rr:
    return I.getNumOperands() >= 3 && I.getOperand(1).isReg() &&
           I.getOperand(2).isReg() &&
           I.getOperand(1).getReg() == I.getOperand(2).getReg() &&
           MRI.regsOverlap(I.getOperand(1).getReg(), X86::RDX);
  default:
    return false;
  }
}

RdxUse rdxUse(const MCInst &I, const MCInstrDesc &D, const MCRegisterInfo &MRI) {
  if (zeroIdiom(I, MRI))
    return RdxUse::Written;
  for (unsigned K = D.getNumDefs(); K < I.getNumOperands(); ++K) {
    const MCOperand &Op = I.getOperand(K);
    if (Op.isReg() && Op.getReg() && MRI.regsOverlap(Op.getReg(), X86::RDX))
      return RdxUse::Read;
  }
  for (MCPhysReg R : D.implicit_uses())
    if (MRI.regsOverlap(R, X86::RDX))
      return RdxUse::Read;
  if (D.hasDefOfPhysReg(I, X86::RDX, MRI))
    return RdxUse::Written;
  return RdxUse::None;
}
} // namespace

PairReturnScanner::PairReturnScanner() {
  std::string Err;
  Triple TT("x86_64-pc-windows-msvc");
  // Disasm::create initialized the X86 target before any function was
  // materialized.
  if (const Target *T = TargetRegistry::lookupTarget(TT, Err)) {
    MII.reset(T->createMCInstrInfo());
    MRI.reset(T->createMCRegInfo(TT));
  }
}

PairReturnScanner::~PairReturnScanner() = default;

void PairReturnScanner::scan(const Function &F, DenseSet<uint64_t> &Targets,
                             bool ReturnsPair,
                             SmallVectorImpl<std::pair<uint64_t, uint64_t>> *Flows,
                             DenseSet<uint64_t> *IndirectSites,
                             SmallVectorImpl<std::pair<uint64_t, uint64_t>> *IndirectFlows) const {
  if (!MII || !MRI)
    return;
  // `mov eax, N; call X; sub rsp, rax`: a stack probe (a static
  // `__chkstk`) preserves rdx, so a read after it is the caller's own
  // argument (std's console read keeps its buffer pointer in rdx across
  // `__chkstk`).
  auto probe = [&](size_t N) {
    if (N == 0 || N + 1 >= F.Instrs.size())
      return false;
    const MCInst &Mov = F.Instrs[N - 1].Inst, &Sub = F.Instrs[N + 1].Inst;
    return MII->getName(Mov.getOpcode()) == "MOV32ri" &&
           Mov.getOperand(0).isReg() && Mov.getOperand(0).getReg() == X86::EAX &&
           MII->getName(Sub.getOpcode()) == "SUB64rr" &&
           Sub.getOperand(0).isReg() && Sub.getOperand(0).getReg() == X86::RSP &&
           Sub.getOperand(2).isReg() && Sub.getOperand(2).getReg() == X86::RAX;
  };
  for (const BasicBlock &BB : F.Blocks)
    for (size_t N = BB.InstrsBegin; N < BB.InstrsEnd; ++N) {
      const Instr &Call = F.Instrs[N];
      if (Call.Flow != FlowKind::Call || probe(N))
        continue;
      std::optional<uint64_t> Into;
      // An indirect call through a register or a vtable slot (an import
      // slot's signature is the import's own).
      if (!Call.HasTarget) {
        if (IndirectSites && !Call.HasMemTarget && !callsLoadedImport(F, N)) {
          if (readsRdxAfter(F, N, ReturnsPair, Into))
            IndirectSites->insert(Call.Addr.Value);
          else if (Into && IndirectFlows)
            IndirectFlows->push_back({Call.Addr.Value, *Into});
        }
        continue;
      }
      if (readsRdxAfter(F, N, ReturnsPair, Into))
        Targets.insert(Call.Target.Value);
      else if (Into && Flows)
        Flows->push_back({Call.Target.Value, *Into});
    }
}

bool PairReturnScanner::callsLoadedImport(const Function &F,
                                          size_t CallIndex) const {
  const MCInst &Call = F.Instrs[CallIndex].Inst;
  if (!Imports || Call.getOpcode() != X86::CALL64r || !Call.getOperand(0).isReg())
    return false;
  MCRegister Reg = Call.getOperand(0).getReg();
  for (const Instr &I : F.Instrs)
    if (I.HasMemTarget && Imports->count(I.MemTarget) &&
        MII->get(I.Inst.getOpcode()).hasDefOfPhysReg(I.Inst, Reg, *MRI))
      return true;
  return false;
}

bool PairReturnScanner::setsRdxAtReturns(const Function &F) const {
  if (!MII || !MRI)
    return false;
  bool AnyReturn = false;
  for (const BasicBlock &BB : F.Blocks) {
    if (BB.InstrsEnd == BB.InstrsBegin ||
        F.Instrs[BB.InstrsEnd - 1].Flow != FlowKind::Return)
      continue;
    AnyReturn = true;
    bool Set = false;
    for (size_t N = BB.InstrsEnd - 1; N-- > BB.InstrsBegin;) {
      const Instr &I = F.Instrs[N];
      if (I.Flow != FlowKind::None)
        break;
      RdxUse U = rdxUse(I.Inst, MII->get(I.Inst.getOpcode()), *MRI);
      if (U == RdxUse::Written) {
        Set = true;
        break;
      }
    }
    if (!Set)
      return false;
  }
  return AnyReturn;
}

bool PairReturnScanner::forwardsAtReturns(const Function &F,
                                          SmallVectorImpl<uint64_t> &Callees) const {
  if (!MII || !MRI)
    return false;
  bool AnyReturn = false;
  for (const BasicBlock &BB : F.Blocks) {
    if (BB.InstrsEnd == BB.InstrsBegin ||
        F.Instrs[BB.InstrsEnd - 1].Flow != FlowKind::Return)
      continue;
    AnyReturn = true;
    bool Forwarded = false;
    for (size_t N = BB.InstrsEnd - 1; N-- > BB.InstrsBegin;) {
      const Instr &I = F.Instrs[N];
      if (I.Flow == FlowKind::Call && I.HasTarget) {
        Callees.push_back(I.Target.Value);
        Forwarded = true;
        break;
      }
      if (I.Flow != FlowKind::None)
        break;
      const MCInstrDesc &D = MII->get(I.Inst.getOpcode());
      if (D.hasDefOfPhysReg(I.Inst, X86::RAX, *MRI) ||
          rdxUse(I.Inst, D, *MRI) == RdxUse::Written)
        break;
    }
    if (!Forwarded)
      return false;
  }
  return AnyReturn;
}

bool PairReturnScanner::readsRdxAfter(const Function &F, size_t CallIndex,
                                      bool ReturnsPair,
                                      std::optional<uint64_t> &Into) const {
  // Paths from the call's return through jumps and conditional branches
  // (`cmp rax, 1; jne` tests an Option tag before the payload in rdx is
  // read), each until rdx is read or written or control leaves for a
  // call or a return. The budget bounds the instructions examined in all.
  struct Path {
    size_t Index, End;
  };
  SmallVector<Path, 8> Work;
  SmallPtrSet<const BasicBlock *, 8> Seen;
  auto enter = [&](Va At) {
    const BasicBlock *B = F.blockContaining(At);
    if (!B || B->Start != At || !Seen.insert(B).second)
      return;
    Work.push_back({B->InstrsBegin, B->InstrsEnd});
  };
  const BasicBlock *Own = F.blockContaining(F.Instrs[CallIndex].Addr);
  if (!Own)
    return false;
  if (CallIndex + 1 < Own->InstrsEnd)
    Work.push_back({CallIndex + 1, Own->InstrsEnd});
  else
    enter(F.Instrs[CallIndex].nextVa());
  unsigned Budget = 4 * Window;
  while (!Work.empty() && Budget) {
    Path P = Work.pop_back_val();
    for (size_t K = P.Index; K < P.End && K < F.Instrs.size() && Budget;
         ++K, --Budget) {
      const Instr &I = F.Instrs[K];
      if (I.Flow == FlowKind::None) {
        RdxUse U = rdxUse(I.Inst, MII->get(I.Inst.getOpcode()), *MRI);
        if (U == RdxUse::Read)
          return true;
        if (U == RdxUse::Written)
          break;
        if (K + 1 == P.End)
          enter(I.nextVa());
        continue;
      }
      // `call [rdx + 0xa0]` dispatches through the vtable the previous call
      // returned in rdx (a Rust-ABI method handing back `&dyn Trait`).
      if (rdxUse(I.Inst, MII->get(I.Inst.getOpcode()), *MRI) == RdxUse::Read)
        return true;
      if (I.Flow == FlowKind::CondBranch) {
        if (I.HasTarget)
          enter(I.Target);
        enter(I.nextVa());
      } else if (I.Flow == FlowKind::Branch && I.HasTarget) {
        enter(I.Target);
      } else if (I.Flow == FlowKind::Return && ReturnsPair) {
        // The caller reads this function's second word.
        return true;
      } else if (I.Flow == FlowKind::Call && I.HasTarget && !Into) {
        // rdx reaches the next call unchanged: its second argument, when
        // that callee takes one (only the signatures can tell).
        Into = I.Target.Value;
      }
      break;
    }
  }
  return false;
}

} // namespace revenant
