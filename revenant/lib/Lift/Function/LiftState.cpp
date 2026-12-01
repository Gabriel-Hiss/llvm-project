//===- LiftState.cpp - per-function x86-64 lift state ---------------------===//
//
// Register file, flags, frame model, operand decoding, globals, opaque
// fallback — the state half of crates/lift (regs.rs, mem.rs, frame.rs,
// flags.rs, opaque.rs) against MCInst operands. Terminators and calls live
// in LiftFunction.cpp.
//
//===----------------------------------------------------------------------===//

#include "LiftState.h"
#include "LiftX86.h"
#include "revenant/Disasm/Disasm.h"
#include "revenant/IR/Contract.h"

#include "X86MCTargetDesc.h"
#include "X86BaseInfo.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/TargetParser/Triple.h"

#include <atomic>
#include <algorithm>
#include <thread>

using namespace llvm;

namespace revenant {
namespace lift {

//===--------------------------------------------------------------------===//
// X86MCTools
//===--------------------------------------------------------------------===//

const X86MCTools &X86MCTools::get() {
  static const X86MCTools Tools = [] {
    X86MCTools T2;
    LLVMInitializeX86TargetInfo();
    LLVMInitializeX86TargetMC();
    Triple TT("x86_64-pc-windows-msvc");
    std::string Err;
    T2.T = TargetRegistry::lookupTarget(TT, Err);
    if (T2.T) {
      T2.MRI.reset(T2.T->createMCRegInfo(TT));
      T2.MII.reset(T2.T->createMCInstrInfo());
    }
    return T2;
  }();
  return Tools;
}

//===--------------------------------------------------------------------===//
// Register tables
//===--------------------------------------------------------------------===//

namespace {

/// The 15 tracked GPR roots (all but RSP/RIP), in the Rust order.
const MCRegister GprRoots[] = {
    X86::RAX, X86::RCX, X86::RDX, X86::RBX, X86::RSI, X86::RDI, X86::RBP,
    X86::R8,  X86::R9,  X86::R10, X86::R11, X86::R12, X86::R13, X86::R14,
    X86::R15};

struct RootInfo {
  bool Tracked = false;
  unsigned Off = 0;
  unsigned Bits = 0;
};
/// Width of R (8/16/32/64) from register-class containment.
/// MC-level MCRegisterInfo has no getMinimalPhysRegClass (that lives on
/// CodeGen's TRI), so probe the X86 GR classes directly.
unsigned regWidthOf(MCRegister R) {
  const MCRegisterInfo &MRI = *X86MCTools::get().MRI;
  unsigned NumClasses = MRI.getNumRegClasses();
  auto widthOf = [&](int ClassID) -> unsigned {
    if (ClassID < 0 || (unsigned)ClassID >= NumClasses)
      return 0;
    const MCRegisterClass &RC = MRI.getRegClass((unsigned)ClassID);
    return RC.contains(R) ? RC.getSizeInBits() : 0;
  };
  // X86 enum values (X86::GR8RegClassID etc.) come from the generated
  // register-info header; probe by containment instead of hardcoding ids.
  for (unsigned C = 0; C < NumClasses; ++C) {
    const MCRegisterClass &RC = MRI.getRegClass(C);
    if (RC.contains(R) && (RC.getSizeInBits() == 8 ||
                            RC.getSizeInBits() == 16 ||
                            RC.getSizeInBits() == 32 ||
                            RC.getSizeInBits() == 64))
      return RC.getSizeInBits();
  }
  (void)widthOf;
  if (X86II::isXMMReg(R) || X86II::isYMMReg(R) || X86II::isZMMReg(R))
    return 128;
  return 64;
}

/// (root, offset, bits) for every subregister of the tracked GPRs, computed
/// from the MC sub/super iterators plus class widths. MC-level
/// MCRegisterInfo has no getSubRegIdxOffset/Size (those live on CodeGen's
/// TRI); offsets here come from the nesting structure: 32/16/8-low at 0,
/// AH/CH/DH/BH at 8.
const DenseMap<MCRegister, RootInfo> &gprInfo() {
  static const auto *T = [] {
    auto *M = new DenseMap<MCRegister, RootInfo>();
    const MCRegisterInfo &MRI = *X86MCTools::get().MRI;
    for (MCRegister Root : GprRoots) {
      (*M)[Root] = {true, 0, 64};
      for (MCSubRegIterator S(Root, &MRI); S.isValid(); ++S) {
        MCRegister Sub = *S;
        unsigned Bits = regWidthOf(Sub);
        unsigned Off = 0;
        // High-byte regs (AH/CH/DH/BH) sit at bit 8; everything else
        // reachable from a 64-bit root sits at 0.
        if (Bits == 8) {
          StringRef N = MRI.getName(Sub);
          if (N == "AH" || N == "CH" || N == "DH" || N == "BH")
            Off = 8;
        }
        (*M)[Sub] = {true, Off, Bits};
      }
    }
    return M;
  }();
  return *T;
}

/// The 64-bit GPR root a register belongs to, or NoRegister.
MCRegister gprRootOf(MCRegister R) {
  const auto &M = gprInfo();
  auto It = M.find(R);
  if (It == M.end() || !It->second.Tracked)
    return MCRegister();
  // Walk supers to the tracked root.
  const MCRegisterInfo &MRI = *X86MCTools::get().MRI;
  MCRegister Root = R;
  for (MCSuperRegIterator SI(R, &MRI); SI.isValid(); ++SI)
    Root = *SI;
  return Root;
}

bool isVectorReg(MCRegister R) {
  return X86II::isXMMReg(R) || X86II::isYMMReg(R) || X86II::isZMMReg(R);
}

/// xmm index 0-15 for a vector register; none for xmm16+/non-vector.
std::optional<unsigned> xmmSlotOf(MCRegister R) {
  unsigned N;
  if (X86II::isXMMReg(R))
    N = (unsigned)R - (unsigned)X86::XMM0;
  else if (X86II::isYMMReg(R))
    N = (unsigned)R - (unsigned)X86::YMM0;
  else if (X86II::isZMMReg(R))
    N = (unsigned)R - (unsigned)X86::ZMM0;
  else
    return std::nullopt;
  if (N < 16)
    return N;
  return std::nullopt;
}

} // namespace

std::optional<unsigned> LiftState::xmmSlot(MCRegister R) {
  return xmmSlotOf(R);
}

bool lift::isTrackedGpr(MCRegister R) {
  auto It = gprInfo().find(R);
  return It != gprInfo().end() && It->second.Tracked;
}

MCRegister lift::rootRegOf(MCRegister R, const MCRegisterInfo &) {
  return gprRootOf(R);
}

std::pair<unsigned, unsigned>
lift::regOffsetBits(MCRegister R, const MCRegisterInfo &) {
  auto It = gprInfo().find(R);
  if (It == gprInfo().end() || !It->second.Tracked)
    return {0, 64};
  return {It->second.Off, It->second.Bits};
}

bool lift::isHigh8(MCRegister R) {
  auto It = gprInfo().find(R);
  return It != gprInfo().end() && It->second.Off == 8 && It->second.Bits == 8;
}

std::string lift::sanitizeName(StringRef Name) {
  std::string S;
  S.reserve(Name.size());
  for (char C : Name) {
    if (isAlnum(C) || C == '_' || C == '.') {
      S.push_back(C);
    } else {
      // Encode special chars as _XX hex to avoid collisions
      // (e.g. operator== vs operator!= both become operator__).
      char Buf[4];
      snprintf(Buf, sizeof(Buf), "_%02x", (unsigned char)C);
      S += Buf;
    }
  }
  if (S.empty())
    S = "f";
  return S;
}

//===--------------------------------------------------------------------===//
// Logical operands
//===--------------------------------------------------------------------===//

std::vector<LogOp> lift::logicalOps(const MCInst &MI, const MCInstrDesc &Desc) {
  std::vector<LogOp> Out;
  unsigned NumDefs = Desc.getNumDefs();
  unsigned MIPos = 0;

  // lea64mem and friends carry no OPERAND_MEMORY type; the address group is
  // the second descriptor operand.
  unsigned Opc = MI.getOpcode();
  bool IsLea = Opc == X86::LEA16r || Opc == X86::LEA32r || Opc == X86::LEA64r ||
               Opc == X86::LEA64_32r;
  auto kindAt = [&](unsigned DescOp) -> LogOpKind {
    if (DescOp >= Desc.NumOperands)
      return LogOpKind::Invalid;
    if (IsLea && DescOp == 1)
      return LogOpKind::Mem;
    uint8_t OT = Desc.operands()[DescOp].OperandType;
    if (OT == MCOI::OPERAND_REGISTER)
      return LogOpKind::Reg;
    if (OT == MCOI::OPERAND_MEMORY)
      return LogOpKind::Mem;
    return LogOpKind::Imm;
  };
  auto logicalKindAt = [&](unsigned DescOp) {
    LogOpKind K = kindAt(DescOp);
    if (K == LogOpKind::Mem &&
        MIPos + X86::AddrNumOperands > MI.getNumOperands()) {
      const MCOperand &O = MI.getOperand(MIPos);
      return O.isReg()    ? LogOpKind::Reg
             : O.isExpr() ? LogOpKind::Invalid
                          : LogOpKind::Imm;
    }
    return K;
  };

  // outs: first NumDefs desc operands == first NumDefs MI operands (a def
  // memory operand still occupies the 5-operand group).
  for (unsigned D = 0; D < NumDefs && MIPos < MI.getNumOperands(); ++D) {
    LogOpKind K = logicalKindAt(D);
    Out.push_back({K, MIPos});
    MIPos += (K == LogOpKind::Mem) ? X86::AddrNumOperands : 1;
    if (K == LogOpKind::Mem)
      D += X86::AddrNumOperands - 1;
  }
  // Decoded MCInsts carry tied inputs ($src1 = $dst) as real operands; they
  // name the same register as their def, so they merge into it and the
  // logical view matches the iced one (`add rax, rcx` is two operands).
  for (unsigned D = NumDefs; D < Desc.NumOperands; ++D) {
    if (MIPos >= MI.getNumOperands())
      break;
    if (Desc.getOperandConstraint(D, MCOI::TIED_TO) != -1) {
      ++MIPos;
      continue;
    }
    LogOpKind K = logicalKindAt(D);
    Out.push_back({K, MIPos});
    MIPos += (K == LogOpKind::Mem) ? X86::AddrNumOperands : 1;
    if (K == LogOpKind::Mem)
      D += X86::AddrNumOperands - 1;
  }
  // Variable operands: whatever is left.
  while (MIPos < MI.getNumOperands()) {
    const MCOperand &O = MI.getOperand(MIPos);
    Out.push_back({O.isReg()    ? LogOpKind::Reg
                   : O.isExpr() ? LogOpKind::Invalid
                                : LogOpKind::Imm,
                   MIPos});
    ++MIPos;
  }
  return Out;
}

//===--------------------------------------------------------------------===//
// analyzeStack (private port of crates/analysis/stackptr.rs)
//===--------------------------------------------------------------------===//

namespace {

const char *opNameOf(const Instr &I, const X86MCTools &MC) {
  return MC.MII->getName(I.Inst.getOpcode()).data();
}
StringRef opName(const Instr &I, const X86MCTools &MC) {
  return MC.MII->getName(I.Inst.getOpcode());
}

bool opIsReg(const Instr &I, unsigned L, MCRegister R,
             const std::vector<LogOp> &Ops) {
  return L < Ops.size() && Ops[L].Kind == LogOpKind::Reg &&
         I.Inst.getOperand(Ops[L].MI).getReg() == R;
}
bool opIsRegAny(const Instr &I, unsigned L, const std::vector<LogOp> &Ops) {
  return L < Ops.size() && Ops[L].Kind == LogOpKind::Reg;
}
MCRegister regAt(const Instr &I, unsigned L, const std::vector<LogOp> &Ops) {
  return I.Inst.getOperand(Ops[L].MI).getReg();
}
bool opIsImm(const Instr &I, unsigned L, const std::vector<LogOp> &Ops) {
  return L < Ops.size() && Ops[L].Kind == LogOpKind::Imm;
}
int64_t immAt(const Instr &I, unsigned L, const std::vector<LogOp> &Ops) {
  return I.Inst.getOperand(Ops[L].MI).getImm();
}
bool opIsMem(const Instr &I, unsigned L, const std::vector<LogOp> &Ops) {
  return L < Ops.size() && Ops[L].Kind == LogOpKind::Mem;
}
/// Decompose the 5-operand memory group at logical operand L.
void memParts(const Instr &I, unsigned L, const std::vector<LogOp> &Ops,
              MCRegister &Base, int64_t &Scale, MCRegister &Index,
              int64_t &Disp, MCRegister &Seg) {
  unsigned P = Ops[L].MI;
  Base = I.Inst.getOperand(P + X86::AddrBaseReg).getReg();
  Scale = I.Inst.getOperand(P + X86::AddrScaleAmt).getImm();
  Index = I.Inst.getOperand(P + X86::AddrIndexReg).getReg();
  Disp = I.Inst.getOperand(P + X86::AddrDisp).getImm();
  Seg = I.Inst.getOperand(P + X86::AddrSegmentReg).getReg();
}
bool isRsp(MCRegister R) { return R == X86::RSP || R == X86::ESP; }
bool isRbp(MCRegister R) { return R == X86::RBP || R == X86::EBP; }

/// Is `va` an import thunk for `__chkstk`?
bool isChkstk(const Program &P, Va Addr) {
  if (P.Externs)
    if (auto It = P.Externs->find(Addr); It != P.Externs->end())
      if (It->second.Name.find("chkstk") != std::string::npos)
        return true;
  if (P.Names)
    if (auto It = P.Names->find(Addr); It != P.Names->end())
      return It->second.find("chkstk") != std::string::npos;
  return false;
}

} // namespace

llvm::Expected<StackInfo> lift::analyzeStack(const Program &P,
                                             const FuncRecord &F,
                                             const Disasm &D,
                                             ArrayRef<Instr> Instrs) {
  const X86MCTools &MC = X86MCTools::get();
  StackInfo Out;
  Out.Deltas.reserve(Instrs.size());
  DenseMap<uint64_t, int64_t> BlockIn;
  BlockIn.reserve(F.Blocks.size());
  DenseMap<uint64_t, const BlockRec *> BlockByStart;
  if (F.Blocks.size() > 8) {
    BlockByStart.reserve(F.Blocks.size());
    for (const BlockRec &BB : F.Blocks)
      BlockByStart.try_emplace(BB.startVa(*P.Img).Value, &BB);
  }
  SmallVector<std::pair<Va, int64_t>, 16> Work = {{F.Start, 0}};
  // The instruction that established the frame pointer, if any.
  Va RbpSetup{};

  auto err = [&](Va At, int64_t Have, int64_t Want) {
    return createStringError(
        std::make_error_code(std::errc::invalid_argument),
        "inconsistent rsp delta " + Twine(Have) + " vs " + Twine(Want) +
            " at block " + Twine::utohexstr(At.Value));
  };

  while (!Work.empty()) {
    auto [Start, InDelta] = Work.pop_back_val();
    const BlockRec *B = nullptr;
    if (!BlockByStart.empty()) {
      B = BlockByStart.lookup(Start.Value);
    } else {
      for (const BlockRec &BB : F.Blocks)
        if (BB.startVa(*P.Img) == Start) {
          B = &BB;
          break;
        }
    }
    if (!B)
      continue;
    if (auto It = BlockIn.find(Start.Value); It != BlockIn.end()) {
      // Paths that reach a block at different rsp depths (shrink-wrapped
      // epilogues, Go stack-growth stubs) keep the first depth seen; the
      // function still lifts, with frame offsets right for that path.
      if (It->second != InDelta)
        Out.JoinMismatches++;
      continue;
    }
    BlockIn[Start.Value] = InDelta;
    int64_t Delta = InDelta;
    std::optional<int64_t> ChkstkSize;

    auto bump = [&](int64_t D2, const Instr &I,
                    const std::vector<LogOp> &Ops) {
      for (unsigned L = 0; L < Ops.size(); ++L) {
        if (Ops[L].Kind != LogOpKind::Mem)
          continue;
        MCRegister Base, Index, Seg;
        int64_t Scale, Disp;
        memParts(I, L, Ops, Base, Scale, Index, Disp, Seg);
        std::optional<int64_t> Off;
        if (isRsp(Base))
          Off = Disp - D2;
        else if (isRbp(Base) && Out.RbpDelta)
          Off = Disp - *Out.RbpDelta;
        if (!Off)
          continue;
        if (*Off < -Out.FrameSize)
          Out.FrameSize = -*Off;
        if (*Off > Out.ArgsSize)
          Out.ArgsSize = *Off;
      }
    };

    for (size_t I = B->InstrsBegin; I < B->InstrsEnd; ++I) {
      const Instr &Ins = Instrs[I];
      auto Ops = logicalOps(Ins.Inst, MC.MII->get(Ins.Inst.getOpcode()));
      Va Ip = Ins.Addr;
      Out.Deltas[Ip.Value] = Delta;
      bump(Delta, Ins, Ops);
      StringRef N = opName(Ins, MC);

      // Frame-pointer detection: `mov rbp, rsp` / `lea rbp, [rsp+X]`.
      if (!Out.RbpDelta) {
        if (N.starts_with("MOV") && opIsReg(Ins, 0, X86::RBP, Ops) &&
            opIsReg(Ins, 1, X86::RSP, Ops)) {
          Out.RbpDelta = Delta;
          RbpSetup = Ip;
        } else if (N.starts_with("LEA") && opIsReg(Ins, 0, X86::RBP, Ops) &&
                   Ops.size() > 1 && Ops[1].Kind == LogOpKind::Mem) {
          MCRegister Base, Index, Seg;
          int64_t Scale, Disp;
          memParts(Ins, 1, Ops, Base, Scale, Index, Disp, Seg);
          if (isRsp(Base) && Index == X86::NoRegister) {
            Out.RbpDelta = Delta - Disp;
            RbpSetup = Ip;
          }
        }
      }
      // `mov eax, imm` feeding a possible `call __chkstk`.
      if (N.starts_with("MOV") && opIsReg(Ins, 0, X86::EAX, Ops) &&
          opIsImm(Ins, 1, Ops))
        ChkstkSize = immAt(Ins, 1, Ops);

      // `call __chkstk` adjusts rsp by its rax argument.
      if (Ins.Flow == FlowKind::Call && Ins.HasTarget &&
          isChkstk(P, Ins.Target)) {
        if (ChkstkSize)
          Delta += *ChkstkSize;
        else if (!Out.DynVA)
          Out.DynVA = Ip;
        continue;
      }
      // `leave` / `mov rsp, rbp` restore the fp's delta.
      if ((N.starts_with("LEAVE") ||
           (N.starts_with("MOV") &&
            (opIsReg(Ins, 0, X86::RSP, Ops) || opIsReg(Ins, 0, X86::ESP, Ops)) &&
            opIsReg(Ins, 1, X86::RBP, Ops))) &&
          Out.RbpDelta) {
        Delta = *Out.RbpDelta;
        continue;
      }

      bool WritesRsp = opIsReg(Ins, 0, X86::RSP, Ops) ||
                       opIsReg(Ins, 0, X86::ESP, Ops);
      if (N.starts_with("PUSH") || N.starts_with("PUSHF")) {
        Delta += 8;
      } else if ((N.starts_with("POP") && !N.starts_with("POPCNT")) ||
                 N.starts_with("POPF")) {
        Delta -= 8;
      } else if (N.starts_with("SUB") && WritesRsp && opIsImm(Ins, 1, Ops)) {
        Delta += immAt(Ins, 1, Ops);
      } else if (N.starts_with("ADD") && WritesRsp && opIsImm(Ins, 1, Ops)) {
        Delta -= immAt(Ins, 1, Ops);
      } else if (N.starts_with("LEA") && WritesRsp && Ops.size() > 1 &&
                 Ops[1].Kind == LogOpKind::Mem) {
        MCRegister Base, Index, Seg;
        int64_t Scale, Disp;
        memParts(Ins, 1, Ops, Base, Scale, Index, Disp, Seg);
        if (isRsp(Base) && Index == X86::NoRegister)
          Delta -= Disp;
        else if (!Out.DynVA)
          Out.DynVA = Ip;
      } else if (N.starts_with("SUB") && WritesRsp &&
                 opIsReg(Ins, 1, X86::RAX, Ops) && I >= B->InstrsBegin + 2 &&
                 Instrs[I - 1].Flow == FlowKind::Call &&
                 Instrs[I - 1].HasTarget && !isChkstk(P, Instrs[I - 1].Target) &&
                 opName(Instrs[I - 2], MC).starts_with("MOV") &&
                 opIsReg(Instrs[I - 2], 0, X86::EAX,
                         logicalOps(Instrs[I - 2].Inst,
                                    MC.MII->get(Instrs[I - 2].Inst.getOpcode()))) &&
                 ChkstkSize) {
        // `mov eax, N; call probe; sub rsp, rax`: an unnamed stack probe
        // (a static `__chkstk`) returns with rax unchanged.
        Delta += *ChkstkSize;
      } else if (WritesRsp) {
        // Non-constant rsp write: dynamic point.
        if (!Out.DynVA)
          Out.DynVA = Ip;
      }
    }

    if (B->EndKind != BlockEnd::Return && B->EndKind != BlockEnd::TailCall &&
        B->EndKind != BlockEnd::Noreturn) {
      for (const EdgeRec &E : F.edgesOf(*B)) {
        size_t EdgeIdx = &E - F.Edges.data();
        if (E.Kind != EdgeTag::TailCall)
          Work.push_back({F.edgeTo(*P.Img, EdgeIdx), Delta});
      }
    }
  }
  // rbp is a frame pointer only while nothing else writes it: optimized
  // code also uses rbp as a plain register that once held `rsp + X` (miniz's
  // radix sort swaps its two buffers through `lea rbp, [rsp + 0x4d0]`, then
  // `mov rbp, r14`). Addressing every `[rbp + d]` as a fixed frame slot
  // would pin it to the first buffer. A `pop rbp` restores the caller's
  // value and keeps the frame pointer.
  if (Out.RbpDelta) {
    bool Rewritten = false;
    for (const BlockRec &BB : F.Blocks) {
      for (size_t I = BB.InstrsBegin; I < BB.InstrsEnd && !Rewritten; ++I) {
        const Instr &Ins = Instrs[I];
        if (Ins.Addr == RbpSetup || !BlockIn.count(BB.startVa(*P.Img).Value))
          continue;
        const MCInstrDesc &Desc = MC.MII->get(Ins.Inst.getOpcode());
        StringRef N = opName(Ins, MC);
        if (N.starts_with("POP"))
          continue;
        for (unsigned K = 0; K < Desc.getNumDefs() && !Rewritten; ++K) {
          const MCOperand &Op = Ins.Inst.getOperand(K);
          if (Op.isReg() && Op.getReg() &&
              MC.MRI->isSubRegisterEq(X86::RBP, Op.getReg()))
            Rewritten = true;
        }
      }
      if (Rewritten)
        break;
    }
    if (Rewritten)
      Out.RbpDelta.reset();
  }
  return Out;
}

//===--------------------------------------------------------------------===//
// LiftState
//===--------------------------------------------------------------------===//

LiftState::LiftState(llvm::Module &M, llvm::Function &Fn, const Program &P,
                     const FuncRecord &F, const Disasm &D,
                     const Signatures *Sigs, StackInfo S,
                     llvm::ArrayRef<Instr> Is)
    : Mod(M), Fn(Fn), B(M.getContext()), P(P), F(F), D(D), Sigs(Sigs),
      Stack(std::move(S)), Instrs(Is), MC(X86MCTools::get()) {
  LLVMContext &C = M.getContext();
  TyI1 = IntegerType::getInt1Ty(C);
  TyI8 = IntegerType::getInt8Ty(C);
  TyI16 = IntegerType::getInt16Ty(C);
  TyI32 = IntegerType::getInt32Ty(C);
  TyI64 = IntegerType::getInt64Ty(C);
  TyI128 = IntegerType::get(C, 128);
  TyPtr = PointerType::getUnqual(C);
  CZero1 = ConstantInt::getFalse(C);
  COne1 = ConstantInt::getTrue(C);
  CZero32 = ConstantInt::get(TyI32, 0);
  COne32 = ConstantInt::get(TyI32, 1);
  CZero64 = ConstantInt::get(TyI64, 0);
  COne64 = ConstantInt::get(TyI64, 1);
}

llvm::AllocaInst *LiftState::entryAlloca(llvm::Type *Ty,
                                         llvm::StringRef Name) {
  llvm::IRBuilder<> EB(Fn.getEntryBlock().getContext());
  EB.SetInsertPoint(&Fn.getEntryBlock(), Fn.getEntryBlock().begin());
  return EB.CreateAlloca(Ty, nullptr, Name);
}

void LiftState::setVA(Va Addr) {
  CurVa = Addr;
  // IRBuilderBase::AddOrRemoveMetadataToCopy is private, so tagProvenance
  // plus explicit setInstructionVA at creation sites carry provenance.
  // setVA only records the current VA for rsp-relative addressing.
  (void)Addr;
}

void LiftState::tagProvenance() {
  for (llvm::BasicBlock &BB : Fn)
    for (llvm::Instruction &I : BB)
      if (!I.isDebugOrPseudoInst() && !ir::getInstructionVA(I))
        ir::setInstructionVA(I, CurVa.Value ? CurVa.Value : F.Start.Value);
}

llvm::Value *LiftState::extTo(llvm::Value *V, unsigned Bits) {
  llvm::Type *T = V->getType();
  unsigned W = T->isIntegerTy() ? T->getIntegerBitWidth()
                              : T->getPrimitiveSizeInBits();
  if (!T->isIntegerTy()) {
    if (T->isPointerTy())
      V = B.CreatePtrToInt(V, iN(W), "p2i");
    else
      V = B.CreateBitCast(V, iN(W), "b2i");
  }
  return B.CreateZExtOrTrunc(V, iN(Bits), "e");
}

Value *LiftState::sextTo(Value *V, unsigned Bits) {
  unsigned W = V->getType()->getIntegerBitWidth();
  if (W == Bits)
    return V;
  return B.CreateSExtOrTrunc(V, iN(Bits), "e");
}

//===--------------------------------------------------------------------===//
// Operand view
//===--------------------------------------------------------------------===//

std::vector<LogOp> LiftState::opsOf(const Instr &I) const {
  return logicalOps(I.Inst, MC.MII->get(I.Inst.getOpcode()));
}

LogOpKind LiftState::opKind(const Instr &I, unsigned L) const {
  auto Ops = opsOf(I);
  return L < Ops.size() ? Ops[L].Kind : LogOpKind::Invalid;
}

MCRegister LiftState::opReg(const Instr &I, unsigned L) const {
  auto Ops = opsOf(I);
  if (L >= Ops.size() || Ops[L].Kind != LogOpKind::Reg)
    return MCRegister();
  return I.Inst.getOperand(Ops[L].MI).getReg();
}

int64_t LiftState::opImm(const Instr &I, unsigned L) const {
  auto Ops = opsOf(I);
  if (L >= Ops.size() || Ops[L].Kind != LogOpKind::Imm)
    return 0;
  const MCOperand &O = I.Inst.getOperand(Ops[L].MI);
  return O.isImm() ? O.getImm() : 0;
}

LiftState::MemOp LiftState::opMem(const Instr &I, unsigned L) const {
  auto Ops = opsOf(I);
  MemOp M{};
  if (L >= Ops.size() || Ops[L].Kind != LogOpKind::Mem)
    return M;
  unsigned P2 = Ops[L].MI;
  M.Base = I.Inst.getOperand(P2 + X86::AddrBaseReg).getReg();
  M.Scale = I.Inst.getOperand(P2 + X86::AddrScaleAmt).getImm();
  M.Index = I.Inst.getOperand(P2 + X86::AddrIndexReg).getReg();
  M.Disp = I.Inst.getOperand(P2 + X86::AddrDisp).getImm();
  M.Seg = I.Inst.getOperand(P2 + X86::AddrSegmentReg).getReg();
  return M;
}

namespace {

/// Width in bits of the access through the memory operand. Sibling register
/// operands win; else the smallest digit group in the TableGen name
/// (MOVZX64rm8 -> 8, ADD64mi32 -> 64); else 64.
unsigned memAccessBits(const Instr &I, const MCInstrDesc &Desc,
                       const std::vector<LogOp> &Ops, unsigned MemL,
                       const MCRegisterInfo &MRI, const MCInstrInfo &MII) {
  // Smallest digit group in the opcode name.
  StringRef N = MII.getName(I.Inst.getOpcode());
  unsigned Best = 0;
  for (unsigned Ix = 0; Ix + 1 < N.size(); ++Ix) {
    if (!isDigit(N[Ix]))
      continue;
    unsigned V = N[Ix] - '0', J = Ix;
    while (J + 1 < N.size() && isDigit(N[J + 1]))
      V = V * 10 + (N[++J] - '0');
    Ix = J;
    if (V == 8 || V == 16 || V == 32 || V == 64 || V == 80 || V == 128 ||
        V == 256 || V == 512)
      if (!Best || V < Best)
        Best = V;
  }
  if (Best)
    return Best;
  // Sibling register operand width.
  for (unsigned L = 0; L < Ops.size(); ++L) {
    if (L == MemL || Ops[L].Kind != LogOpKind::Reg)
      continue;
    auto R = I.Inst.getOperand(Ops[L].MI).getReg();
    return regWidthOf(R);
  }
  return 64;
}

} // namespace

unsigned LiftState::opBits(const Instr &I, unsigned L) const {
  auto Ops = opsOf(I);
  if (L >= Ops.size())
    return 64;
  switch (Ops[L].Kind) {
  case LogOpKind::Reg:
    return regOffsetBits(I.Inst.getOperand(Ops[L].MI).getReg(), *MC.MRI).second;
  case LogOpKind::Mem:
    return memAccessBits(I, MC.MII->get(I.Inst.getOpcode()), Ops, L, *MC.MRI,
                         *MC.MII);
  case LogOpKind::Imm:
    return 64;
  default:
    return 64;
  }
}

//===--------------------------------------------------------------------===//
// Registers and flags
//===--------------------------------------------------------------------===//

int LiftState::gprSlotIndex(MCRegister Root) {
  switch (Root.id()) {
  case X86::RAX: return 0;
  case X86::RCX: return 1;
  case X86::RDX: return 2;
  case X86::RBX: return 3;
  case X86::RSI: return 4;
  case X86::RDI: return 5;
  case X86::RBP: return 6;
  case X86::R8:  return 7;
  case X86::R9:  return 8;
  case X86::R10: return 9;
  case X86::R11: return 10;
  case X86::R12: return 11;
  case X86::R13: return 12;
  case X86::R14: return 13;
  case X86::R15: return 14;
  default: return -1;
  }
}

int LiftState::flagSlotIndex(StringRef N) {
  if (N.empty())
    return -1;
  switch (N[0]) {
  case 'z': return 31;
  case 's': return 32;
  case 'c': return 33;
  case 'o': return 34;
  case 'p': return 35;
  default: return -1;
  }
}

static const char *ssaSlotName(unsigned Slot) {
  static const char *Names[LiftState::NumSSASlots] = {
      "rax",   "rcx",   "rdx",   "rbx",   "rsi",   "rdi",   "rbp",   "r8",
      "r9",    "r10",   "r11",   "r12",   "r13",   "r14",   "r15",   "xmm0",
      "xmm1",  "xmm2",  "xmm3",  "xmm4",  "xmm5",  "xmm6",  "xmm7",  "xmm8",
      "xmm9",  "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "zf",
      "sf",    "cf",    "of",    "pf"};
  return Slot < LiftState::NumSSASlots ? Names[Slot] : "reg";
}

static Type *ssaSlotType(LLVMContext &C, unsigned Slot) {
  if (Slot < 15)
    return Type::getInt64Ty(C);
  if (Slot < 31)
    return Type::getInt128Ty(C);
  return Type::getInt1Ty(C);
}

void LiftState::initEntrySSA(llvm::BasicBlock *Entry) {
  DirectSSA = true;
  BBToIdx.clear();
  IdxToBB.clear();
  CurDef.clear();
  IncompletePhis.clear();
  BBToIdx[Entry] = 0;
  IdxToBB.push_back(Entry);
  std::array<Value *, NumSSASlots> Init{};
  Value *U64 = UndefValue::get(i64());
  Value *U128 = UndefValue::get(iN(128));
  Value *U1 = UndefValue::get(iN(1));
  for (unsigned K = 0; K < 15; ++K)
    Init[K] = U64;
  for (unsigned K = 15; K < 31; ++K)
    Init[K] = U128;
  for (unsigned K = 31; K < 36; ++K)
    Init[K] = U1;
  CurDef.push_back(Init);
  LastSSABB = Entry;
  LastSSABBIdx = 0;
}

unsigned LiftState::ssaBBIdx(llvm::BasicBlock *BB) {
  if (BB == LastSSABB)
    return LastSSABBIdx;
  auto [It, New] = BBToIdx.try_emplace(BB, static_cast<unsigned>(IdxToBB.size()));
  if (New) {
    IdxToBB.push_back(BB);
    CurDef.emplace_back(std::array<Value *, NumSSASlots>{});
  }
  LastSSABB = BB;
  LastSSABBIdx = It->second;
  return It->second;
}

Value *LiftState::ssaRead(unsigned Slot) {
  llvm::BasicBlock *BB = B.GetInsertBlock();
  unsigned BI = ssaBBIdx(BB);
  if (Value *V = CurDef[BI][Slot])
    return V;
  if (BI == 0)
    return UndefValue::get(ssaSlotType(Mod.getContext(), Slot));
  PHINode *Phi =
      PHINode::Create(ssaSlotType(Mod.getContext(), Slot), 2, ssaSlotName(Slot));
  Phi->insertInto(BB, BB->begin());
  CurDef[BI][Slot] = Phi;
  IncompletePhis.push_back({BI, Slot, Phi});
  return Phi;
}

void LiftState::ssaWrite(unsigned Slot, Value *V) {
  CurDef[ssaBBIdx(B.GetInsertBlock())][Slot] = V;
}

void LiftState::finalizeSSA() {
  if (!DirectSSA)
    return;
  LLVMContext &Ctx = Mod.getContext();
  auto readRecursive = [&](unsigned BI, unsigned Slot) -> Value * {
    if (Value *V = CurDef[BI][Slot])
      return V;
    if (BI == 0)
      return UndefValue::get(ssaSlotType(Ctx, Slot));
    llvm::BasicBlock *BB = IdxToBB[BI];
    if (pred_empty(BB)) {
      Value *U = UndefValue::get(ssaSlotType(Ctx, Slot));
      CurDef[BI][Slot] = U;
      return U;
    }
    PHINode *Phi = PHINode::Create(ssaSlotType(Ctx, Slot), pred_size(BB),
                                   ssaSlotName(Slot));
    Phi->insertInto(BB, BB->begin());
    CurDef[BI][Slot] = Phi;
    IncompletePhis.push_back({BI, Slot, Phi});
    return Phi;
  };
  for (size_t K = 0; K < IncompletePhis.size(); ++K) {
    unsigned BI = IncompletePhis[K].BBIdx;
    unsigned Slot = IncompletePhis[K].Slot;
    PHINode *Phi = IncompletePhis[K].Phi;
    llvm::BasicBlock *BB = IdxToBB[BI];
    if (pred_empty(BB)) {
      Value *U = UndefValue::get(Phi->getType());
      if (CurDef[BI][Slot] == Phi)
        CurDef[BI][Slot] = U;
      Phi->replaceAllUsesWith(U);
      Phi->eraseFromParent();
      IncompletePhis[K].Phi = nullptr;
      continue;
    }
    for (llvm::BasicBlock *Pred : predecessors(BB)) {
      unsigned PredIdx = ssaBBIdx(Pred);
      Value *In = readRecursive(PredIdx, Slot);
      Phi->addIncoming(In, Pred);
    }
  }
  SmallVector<PHINode *, 64> Work;
  SmallPtrSet<PHINode *, 32> InWork;
  Work.reserve(IncompletePhis.size());
  for (const PendingPhi &PP : IncompletePhis) {
    if (PP.Phi && InWork.insert(PP.Phi).second)
      Work.push_back(PP.Phi);
  }
  while (!Work.empty()) {
    PHINode *Phi = Work.pop_back_val();
    InWork.erase(Phi);
    if (Phi->use_empty()) {
      Phi->eraseFromParent();
      continue;
    }
    Value *Same = nullptr;
    bool Trivial = true;
    for (Value *In : Phi->incoming_values()) {
      if (In == Phi || In == Same)
        continue;
      if (Same != nullptr) {
        Trivial = false;
        break;
      }
      Same = In;
    }
    if (!Trivial)
      continue;
    if (!Same)
      Same = UndefValue::get(Phi->getType());
    SmallVector<PHINode *, 8> Users;
    for (User *U : Phi->users())
      if (auto *UP = dyn_cast<PHINode>(U); UP && UP != Phi)
        Users.push_back(UP);
    Phi->replaceAllUsesWith(Same);
    Phi->eraseFromParent();
    for (PHINode *UP : Users)
      if (InWork.insert(UP).second)
        Work.push_back(UP);
  }
}

Value *LiftState::regRead(MCRegister R) {
  if (R == X86::RIP || R == X86::EIP)
    return ci(0); // RIP is never read directly; mem RIP uses MemTarget.
  if (isRsp(R)) {
    int64_t Off = -Stack.deltaAt(CurVa);
    Value *P;
    if (Stack.isDynamicAt(CurVa) && DynSp) {
      Value *D = B.CreateLoad(ptrTy(), DynSp, "ds");
      // rsp = dyn_sp - (delta - delta_at_dyn).
      int64_t Resid = DynDelta - Stack.deltaAt(CurVa);
      P = B.CreateInBoundsGEP(iN(8), D, {ci((uint64_t)Resid)}, "sp");
    } else {
      P = framePtrOff(Off);
    }
    return B.CreatePtrToInt(P, i64(), "rsp");
  }
  if (auto Slot = xmmSlotOf(R)) {
    if (DirectSSA)
      return ssaRead(15u + *Slot);
    auto It = Xmm.find(*Slot);
    if (It == Xmm.end())
      return UndefValue::get(iN(128));
    return B.CreateLoad(iN(128), It->second, "x");
  }
  MCRegister Root = gprRootOf(R);
  if (!Root.isValid()) {
    if (isVectorReg(R))
      return UndefValue::get(iN(128));
    return UndefValue::get(i64());
  }
  Value *V = nullptr;
  if (DirectSSA) {
    int Slot = gprSlotIndex(Root);
    V = Slot >= 0 ? ssaRead(static_cast<unsigned>(Slot))
                  : UndefValue::get(i64());
  } else {
    AllocaInst *Al = Gpr[Root];
    V = B.CreateLoad(i64(), Al, "r");
  }
  auto [Off, Bits] = regOffsetBits(R, *MC.MRI);
  if (Off)
    V = B.CreateLShr(V, ci(Off), "s");
  if (Bits < 64)
    V = B.CreateTrunc(V, iN(Bits), "t");
  return V;
}

void LiftState::regWrite(MCRegister R, Value *V) {
  if (isRsp(R) || R == X86::RIP || R == X86::EIP)
    return; // rsp is virtual: the frame delta tracks it.
  if (auto Slot = xmmSlotOf(R)) {
    if (DirectSSA) {
      ssaWrite(15u + *Slot, extTo(V, 128));
      return;
    }
    auto It = Xmm.find(*Slot);
    if (It != Xmm.end())
      B.CreateStore(extTo(V, 128), It->second);
    return;
  }
  MCRegister Root = gprRootOf(R);
  if (!Root.isValid())
    return;
  auto [Off, Bits] = regOffsetBits(R, *MC.MRI);
  V = extTo(V, Bits);
  if (DirectSSA) {
    int Slot = gprSlotIndex(Root);
    if (Slot < 0)
      return;
    unsigned USlot = static_cast<unsigned>(Slot);
    if (Bits == 64) {
      ssaWrite(USlot, V);
      return;
    }
    if (Bits == 32 && Off == 0) {
      ssaWrite(USlot, B.CreateZExt(V, i64(), "z"));
      return;
    }
    Value *Old = ssaRead(USlot);
    uint64_t Mask = ~(((uint64_t)-1 >> (64 - Bits)) << Off);
    Value *Cleared = B.CreateAnd(Old, ci(Mask), "clr");
    Value *Ins = B.CreateZExt(V, i64(), "z");
    if (Off)
      Ins = B.CreateShl(Ins, ci(Off), "sh");
    ssaWrite(USlot, B.CreateOr(Cleared, Ins, "m"));
    return;
  }
  AllocaInst *Al = Gpr[Root];
  if (Bits == 64) {
    B.CreateStore(V, Al);
    return;
  }
  if (Bits == 32 && Off == 0) {
    // 32-bit writes zero-extend into the root.
    B.CreateStore(B.CreateZExt(V, i64(), "z"), Al);
    return;
  }
  Value *Old = B.CreateLoad(i64(), Al, "old");
  uint64_t Mask = ~(((uint64_t)-1 >> (64 - Bits)) << Off);
  Value *Cleared = B.CreateAnd(Old, ci(Mask), "clr");
  Value *Ins = B.CreateZExt(V, i64(), "z");
  if (Off)
    Ins = B.CreateShl(Ins, ci(Off), "sh");
  B.CreateStore(B.CreateOr(Cleared, Ins, "m"), Al);
}

Value *LiftState::flagRead(StringRef N) {
  if (DirectSSA) {
    int Slot = flagSlotIndex(N);
    return Slot >= 0 ? ssaRead(static_cast<unsigned>(Slot))
                     : UndefValue::get(iN(1));
  }
  return B.CreateLoad(iN(1), Flags[N], N);
}

void LiftState::flagWrite(StringRef N, Value *I1) {
  Value *V = I1;
  if (V->getType()->getIntegerBitWidth() != 1)
    V = B.CreateICmpNE(V, ConstantInt::get(V->getType(), 0), "f");
  if (DirectSSA) {
    int Slot = flagSlotIndex(N);
    if (Slot >= 0)
      ssaWrite(static_cast<unsigned>(Slot), V);
    return;
  }
  B.CreateStore(V, Flags[N]);
}

//===--------------------------------------------------------------------===//
// Operand read/write
//===--------------------------------------------------------------------===//

Value *LiftState::opReadInt(const Instr &I, unsigned L, unsigned Bits) {
  auto Ops = opsOf(I);
  if (L >= Ops.size())
    return ci(0);
  switch (Ops[L].Kind) {
  case LogOpKind::Reg:
    return extTo(regRead(I.Inst.getOperand(Ops[L].MI).getReg()), Bits);
  case LogOpKind::Mem:
    return memRead(I, L, Bits);
  case LogOpKind::Imm:
    return ci((uint64_t)opImm(I, L), std::max(Bits, 8u));
  default:
    return ci(0);
  }
}

void LiftState::opWriteInt(const Instr &I, unsigned L, Value *V) {
  auto Ops = opsOf(I);
  if (L >= Ops.size())
    return;
  switch (Ops[L].Kind) {
  case LogOpKind::Reg: {
    MCRegister R = I.Inst.getOperand(Ops[L].MI).getReg();
    auto [Off, Bits] = regOffsetBits(R, *MC.MRI);
    if (xmmSlotOf(R))
      regWrite(R, extTo(V, 128));
    else
      regWrite(R, extTo(V, Bits));
    return;
  }
  case LogOpKind::Mem:
    memWrite(I, L, V);
    return;
  default:
    return;
  }
}

//===--------------------------------------------------------------------===//
// Frame and memory
//===--------------------------------------------------------------------===//

Value *LiftState::framePtrOff(int64_t Off) {
  return B.CreateInBoundsGEP(iN(8), Sp0, {ci((uint64_t)Off)}, "fp");
}

Value *LiftState::memPtr(const Instr &I, unsigned L) {
  MemOp M = opMem(I, L);
  // moffs absolute form decodes as an immediate operand instead.
  if (M.Base == X86::RIP) {
    Va Target = I.HasMemTarget ? I.MemTarget : I.nextVa().wrappingAdd(M.Disp);
    return globalPtr(Target);
  }
  Value *Idx = nullptr;
  if (M.Index != X86::NoRegister)
    Idx = extTo(regRead(M.Index), 64);
  // A frame slot base plus `index * scale` (`[rbp + rax*4 - 0x10]`, an
  // array local): the index stays part of the offset on every base form.
  auto frameAt = [&](Value *Base, int64_t Off, const Twine &Name) -> Value * {
    if (!Idx)
      return B.CreateInBoundsGEP(iN(8), Base, {ci((uint64_t)Off)}, Name);
    Value *Scaled = B.CreateMul(Idx, ci((uint64_t)M.Scale), "sc");
    Value *Sum = B.CreateAdd(sextTo(Scaled, 64), ci((uint64_t)Off), "a");
    return B.CreateInBoundsGEP(iN(8), Base, {Sum}, Name);
  };
  if (isRsp(M.Base)) {
    if (Stack.isDynamicAt(CurVa) && DynSp) {
      Value *D = B.CreateLoad(ptrTy(), DynSp, "ds");
      int64_t Resid = M.Disp + DynDelta - Stack.deltaAt(CurVa);
      return frameAt(D, Resid, "fp");
    }
    return frameAt(Sp0, Stack.rspOff(CurVa, M.Disp), "fp");
  }
  if (isRbp(M.Base) && Stack.rbpOff(M.Disp)) {
    int64_t Off = *Stack.rbpOff(M.Disp);
    if (Fn.hasFnAttribute("revenant.msvc.funclet")) {
      Value *Base = B.CreateIntToPtr(regRead(X86::RDX), ptrTy(), "eh.frame");
      return frameAt(Base, Off, "eh.fp");
    }
    return frameAt(Sp0, Off, "fp");
  }
  // General address: base + idx*scale + disp.
  Value *Addr = M.Base == X86::NoRegister ? ci(0) : extTo(regRead(M.Base), 64);
  if (Idx) {
    Value *Scaled = B.CreateMul(sextTo(Idx, 64), ci((uint64_t)M.Scale), "sc");
    Addr = B.CreateAdd(Addr, Scaled, "a");
  }
  if (M.Disp)
    Addr = B.CreateAdd(Addr, ci((uint64_t)M.Disp), "d");
  return B.CreateIntToPtr(Addr, ptrTy(), "p");
}

std::string lift::globalNameFor(const Program &P, Va Addr) {
  if (P.Strings) {
    if (auto It = P.Strings->find(Addr); It != P.Strings->end()) {
      const std::string &S = It->second;
      std::string San = sanitizeName(S);
      bool Ascii = !S.empty() && San != "f";
      for (char C : S)
        if ((unsigned char)C > 0x7e || (unsigned char)C < 0x20)
          Ascii = false;
      return Ascii ? "a" + San : "str_" + utohexstr(Addr.Value, true);
    }
  }
  if (P.Functions.count(Addr)) {
    if (P.Names)
      if (auto It = P.Names->find(Addr);
          It != P.Names->end() && !It->second.empty())
        return "f_" + sanitizeName(It->second);
    return "f_" + utohexstr(Addr.Value, true);
  }
  if (P.Names)
    if (auto It = P.Names->find(Addr);
        It != P.Names->end() && !It->second.empty())
      return sanitizeName(It->second);
  return "g_" + utohexstr(Addr.Value, true);
}

Value *LiftState::globalPtr(Va Addr) {
  if (auto It = Globals.find(Addr); It != Globals.end())
    return It->second;
  std::string Name = globalNameFor(P, Addr);
  std::optional<std::vector<uint8_t>> Init;
  if (P.Strings) {
    if (auto It = P.Strings->find(Addr); It != P.Strings->end()) {
      Init = std::vector<uint8_t>(It->second.begin(), It->second.end());
      // The analyzer's string is decoded text: bytes that are no valid
      // UTF-8 (a double constant the scan took for a string) come back as
      // replacement characters. Loads read the image, so a string that is
      // not the image's own bytes keeps the image's bytes.
      std::optional<std::vector<uint8_t>> Raw =
          P.Img->readAtMost(Addr, std::max<size_t>(Init->size(), 16));
      if (Raw && !std::equal(Init->begin(), Init->end(), Raw->begin(),
                             Raw->begin() + std::min(Raw->size(), Init->size())))
        Init = std::move(Raw);
      // Control bytes make a table, not text (pugixml's chartype table
      // starts `\3\3\3...`): indexed by any byte value, it needs the
      // image's full extent, not the 32 bytes the scan stopped at.
      bool Text = llvm::all_of(*Init, [](uint8_t C) {
        return C >= 0x20 || C == '\t' || C == '\n' || C == '\r';
      });
      if (!Text) {
        Init.reset();
      } else if (std::optional<std::vector<uint8_t>> Nul =
                     P.Img->readAtMost(Addr, Init->size() + 1);
                 Nul && Nul->size() == Init->size() + 1 && Nul->back() == 0) {
        // A string loop reads its terminator.
        Init->push_back(0);
      }
    }
  }
  // True when Init came straight from the image, i.e. the bytes are the
  // program's data, not an analyzer-recognized string.
  bool FromImage = false;
  bool HasInit = false;
  ArrayRef<uint8_t> InitBytes;
  if (Init) {
    HasInit = true;
    InitBytes = *Init;
  } else if (!P.Functions.count(Addr)) {
    if (P.Img->sectionOf(Addr)) {
      InitBytes = P.Img->dataAt(Addr, 4096);
      HasInit = true;
      FromImage = true;
    }
  }
  unsigned Sz = HasInit ? static_cast<unsigned>(InitBytes.size()) : 16;
  if (Sz == 0)
    Sz = 16;
  // Writable image data (the security cookie, mutable tables) carries the
  // file's bytes as its initializer but must not be `constant`: the program
  // stores to it, and a constant global lets the optimizer fold its loads to
  // the file's bytes. The IR contract keeps analyzer strings constant.
  bool Writable = FromImage && P.Img->isWritable(Addr);
  // Bytes the loader rebases (a pointer table the scan took for a string)
  // are no constant either: the file holds the unrelocated address, and a
  // folded load would bake it in. The source image model relocates them.
  // An image read spans a speculative 4 KiB, so there only a table that
  // starts with a pointer counts.
  const std::vector<Va> &Slots = P.Img->PointerSlots;
  auto Slot = std::lower_bound(Slots.begin(), Slots.end(), Addr);
  bool Rebased = Slot != Slots.end() &&
                 (FromImage ? *Slot == Addr : Slot->Value < Addr.Value + Sz);
  ArrayType *ArrTy = ArrayType::get(iN(8), Sz);
  auto *G = new GlobalVariable(
      Mod, ArrTy,
      /*isConstant=*/HasInit && !Writable && !Rebased,
      HasInit ? GlobalValue::InternalLinkage : GlobalValue::ExternalLinkage,
      nullptr, Name);
  if (HasInit) {
    if (InitBytes.empty())
      G->setInitializer(ConstantAggregateZero::get(ArrTy));
    else
      G->setInitializer(ConstantDataArray::get(Mod.getContext(), InitBytes));
  }
  ir::setGlobalVA(*G, Addr.Value);
  Globals[Addr] = G;
  return G;
}

/// Raise \p Max to the furthest byte past \p V's base that a load or store
/// through it touches, following constant offsets. Variable offsets and
/// escapes (call arguments) give no bound and are skipped.
static void accessExtent(Value *V, int64_t Off, uint64_t &Max,
                         const DataLayout &DL,
                         SmallPtrSetImpl<Value *> &Seen) {
  if (!Seen.insert(V).second)
    return;
  for (User *U : V->users()) {
    Type *Ty = nullptr;
    if (auto *Ld = dyn_cast<LoadInst>(U))
      Ty = Ld->getType();
    else if (auto *St = dyn_cast<StoreInst>(U);
             St && St->getPointerOperand() == V)
      Ty = St->getValueOperand()->getType();
    if (Ty) {
      if (Off >= 0)
        Max = std::max<uint64_t>(Max, Off + DL.getTypeStoreSize(Ty));
      continue;
    }
    if (auto *GEP = dyn_cast<GEPOperator>(U)) {
      APInt Delta(64, 0);
      if (GEP->getPointerOperand() == V &&
          GEP->accumulateConstantOffset(DL, Delta))
        accessExtent(GEP, Off + Delta.getSExtValue(), Max, DL, Seen);
      continue;
    }
    if (isa<PtrToIntInst, IntToPtrInst, BitCastInst>(U)) {
      accessExtent(U, Off, Max, DL, Seen);
      continue;
    }
    if (auto *Add = dyn_cast<BinaryOperator>(U);
        Add && Add->getOpcode() == Instruction::Add)
      if (auto *C = dyn_cast<ConstantInt>(Add->getOperand(
              Add->getOperand(0) == V ? 1 : 0)))
        accessExtent(Add, Off + C->getSExtValue(), Max, DL, Seen);
  }
}

void LiftState::coverStringReads() {
  // The string scan stops at the first non-text byte, and Rust text carries
  // no NUL, so a "string" can be the printable head of a larger constant:
  // sha2's round-constant table holds `Ts\ne` and `paddd` reads 16 bytes
  // there. A global shorter than the read leaves the tail undefined, and
  // the optimizer folds it to zero. A compiler never reads past an object,
  // so the read's extent is the object's.
  if (!P.Strings)
    return;
  const DataLayout &DL = Mod.getDataLayout();
  for (auto &[Addr, V] : Globals) {
    auto *G = dyn_cast<GlobalVariable>(V);
    if (!G || !G->hasInitializer() || !P.Strings->count(Addr))
      continue;
    uint64_t Sz = DL.getTypeAllocSize(G->getValueType());
    uint64_t Max = 0;
    SmallPtrSet<Value *, 16> Seen;
    accessExtent(G, 0, Max, DL, Seen);
    if (Max <= Sz)
      continue;
    ArrayRef<uint8_t> Raw = P.Img->dataAt(Addr, Max);
    if (Raw.size() <= Sz)
      continue;
    const std::vector<Va> &Slots = P.Img->PointerSlots;
    auto Slot = std::lower_bound(Slots.begin(), Slots.end(), Addr);
    bool Rebased = Slot != Slots.end() && Slot->Value < Addr.Value + Raw.size();
    auto *Ty = ArrayType::get(iN(8), Raw.size());
    auto *Wide = new GlobalVariable(Mod, Ty, G->isConstant() && !Rebased,
                                    G->getLinkage(),
                                    ConstantDataArray::get(Mod.getContext(), Raw));
    Wide->takeName(G);
    ir::setGlobalVA(*Wide, Addr.Value);
    G->replaceAllUsesWith(Wide);
    G->eraseFromParent();
    V = Wide;
  }
}

Value *LiftState::memRead(const Instr &I, unsigned L, unsigned Bits,
                          bool Float) {
  auto Ops = opsOf(I);
  if (L >= Ops.size() || Ops[L].Kind != LogOpKind::Mem)
    return UndefValue::get(iN(Bits));
  // Absolute (moffs) form: decoded as a single immediate.
  Type *Ty;
  if (Float)
    Ty = Bits == 32 ? Type::getFloatTy(Mod.getContext())
                    : Type::getDoubleTy(Mod.getContext());
  else
    Ty = iN(Bits);
  MemOp M = opMem(I, L);
  if (M.Seg != X86::NoRegister)
    return UndefValue::get(Ty);
  if (!Float && Bits == 64)
    if (Value *Import = importSlotRead(I, L))
      return Import;
  Value *P = memPtr(I, L);
  return B.CreateAlignedLoad(Ty, P, Align(1), "m");
}

Value *LiftState::importSlotRead(const Instr &I, unsigned L) {
  // `mov rbx, [IAT slot]` (an import called later through the register):
  // the slot holds the import's address once the loader binds it. Its file
  // bytes are the hint/name RVA, which a constant image global would fold
  // into the call target.
  if (opMem(I, L).Base != X86::RIP)
    return nullptr;
  const Signature *Sig = nullptr;
  Signature Default;
  llvm::Function *Import = importCallee(I, Sig, Default);
  return Import ? B.CreatePtrToInt(Import, iN(64), "imp") : nullptr;
}

void LiftState::memWrite(const Instr &I, unsigned L, Value *V) {
  MemOp M = opMem(I, L);
  if (M.Seg != X86::NoRegister)
    return;
  Value *P = memPtr(I, L);
  B.CreateAlignedStore(V, P, Align(1));
}

/// The slot `[rsp + Disp]` at instruction `At`: through the realigned rsp
/// after a dynamic realignment (`and rsp, -0x40`), as memPtr addresses it,
/// else the static frame.
Value *LiftState::rspSlot(Va At, int64_t Disp) {
  if (Stack.isDynamicAt(At) && DynSp) {
    Value *D = B.CreateLoad(ptrTy(), DynSp, "ds");
    int64_t Resid = Disp + DynDelta - Stack.deltaAt(At);
    return B.CreateInBoundsGEP(iN(8), D, {ci((uint64_t)Resid)}, "fp");
  }
  return framePtrOff(Stack.rspOff(At, Disp));
}

void LiftState::pushVal(Value *V, const Instr &I) {
  // New rsp = old - 8.
  B.CreateAlignedStore(extTo(V, 64), rspSlot(I.Addr, -8), Align(1));
}

Value *LiftState::popVal(const Instr &I) {
  return B.CreateAlignedLoad(i64(), rspSlot(I.Addr, 0), Align(1), "pv");
}

void LiftState::emitDynAlloca(const Instr &I) {
  DynDelta = Stack.deltaAt(I.Addr);
  StringRef N = MC.MII->getName(I.Inst.getOpcode());
  Value *Sz;
  unsigned Align = 16;
  if (I.Flow == FlowKind::Call) {
    // `call __chkstk`: size arrives in rax.
    Sz = regRead(X86::RAX);
  } else if (N.starts_with("AND") && opIsImm(I, 1, opsOf(I))) {
    unsigned A = std::max<int64_t>(-opImm(I, 1), 1);
    Align = A;
    Sz = ci((uint64_t)(DynDelta + (int64_t)A));
  } else {
    Sz = opReadInt(I, 1, 64);
  }
  AllocaInst *P = B.CreateAlloca(iN(8), extTo(Sz, 64), "dyn");
  P->setAlignment(llvm::Align(Align));
  B.CreateStore(P, DynSp);
}

//===--------------------------------------------------------------------===//
// Flags
//===--------------------------------------------------------------------===//

void LiftState::produce(FlagProd P2) {
  materializeProd(P2);
  Prod = P2;
}

void LiftState::materializeFlags(Value *Res, Value *A, Value *B2, char Mn) {
  unsigned Bits = Res->getType()->getIntegerBitWidth();
  Value *Z = ci(0, Bits);
  Value *SfMask = ci(1ull << (Bits - 1), Bits);
  flagWrite("zf", B.CreateICmpEQ(Res, Z, "zf"));
  Value *Sfv = B.CreateAnd(Res, SfMask, "sf");
  flagWrite("sf", B.CreateICmpNE(Sfv, Z, "sf"));
  {
    Value *Lo = B.CreateTrunc(Res, iN(8), "l");
    Value *Ct = B.CreateIntrinsic(Intrinsic::ctpop, {iN(8)}, {Lo});
    Value *Parity = B.CreateTrunc(Ct, iN(1), "pf");
    flagWrite("pf", B.CreateNot(Parity, "pf"));
  }
  bool IsSub = Mn == 's' || Mn == 'd' || Mn == 'n';
  bool IsAdd = Mn == 'a' || Mn == 'i';
  if (IsSub && A) {
    Value *Bv = B2 ? B2 : Z;
    flagWrite("cf", B.CreateICmpULT(A, Bv, "cf"));
    Value *Axb = B.CreateXor(A, Bv, "o");
    Value *Axr = B.CreateXor(A, Res, "o2");
    Value *Both = B.CreateAnd(B.CreateAnd(Axb, Axr, "o3"), SfMask, "o4");
    flagWrite("of", B.CreateICmpNE(Both, Z, "of"));
  } else if (IsAdd && A) {
    Value *Bv = B2 ? B2 : Z;
    flagWrite("cf", B.CreateICmpULT(Res, A, "cf"));
    Value *Axb = B.CreateNot(B.CreateXor(A, Bv, "o"), "n");
    Value *Axr = B.CreateXor(A, Res, "o2");
    Value *Both = B.CreateAnd(B.CreateAnd(Axb, Axr, "o3"), SfMask, "o4");
    flagWrite("of", B.CreateICmpNE(Both, Z, "of"));
  } else {
    flagWrite("cf", B.getFalse());
    flagWrite("of", B.getFalse());
  }
}

void LiftState::materializeProd(const FlagProd &P2) {
  switch (P2.K) {
  case FlagProd::Cmp: {
    Value *Res = B.CreateSub(P2.A, P2.B, "cs");
    materializeFlags(Res, P2.A, P2.B, 's');
    return;
  }
  case FlagProd::Test:
    materializeFlags(P2.Res, nullptr, nullptr, 'l');
    return;
  case FlagProd::Arith:
    materializeFlags(P2.Res, P2.A, P2.B, P2.Mn);
    return;
  }
}

Value *LiftState::condFromFlags(unsigned CC) {
  auto Ld = [&](StringRef N) { return flagRead(N); };
  auto Not = [&](Value *V) { return B.CreateNot(V, "n"); };
  auto Or = [&](Value *X, Value *Y) { return B.CreateOr(X, Y, "o"); };
  using CC2 = X86::CondCode;
  switch ((CC2)CC) {
  case CC2::COND_E: return Ld("zf");
  case CC2::COND_NE: return Not(Ld("zf"));
  case CC2::COND_B: return Ld("cf");
  case CC2::COND_AE: return Not(Ld("cf"));
  case CC2::COND_BE: return Or(Ld("cf"), Ld("zf"));
  case CC2::COND_A: return Not(Or(Ld("cf"), Ld("zf")));
  case CC2::COND_S: return Ld("sf");
  case CC2::COND_NS: return Not(Ld("sf"));
  case CC2::COND_P: return Ld("pf");
  case CC2::COND_NP: return Not(Ld("pf"));
  case CC2::COND_O: return Ld("of");
  case CC2::COND_NO: return Not(Ld("of"));
  case CC2::COND_L:
    return B.CreateXor(Ld("sf"), Ld("of"), "x");
  case CC2::COND_GE:
    return Not(B.CreateXor(Ld("sf"), Ld("of"), "x"));
  case CC2::COND_LE: {
    Value *X = B.CreateXor(Ld("sf"), Ld("of"), "x");
    return Or(X, Ld("zf"));
  }
  case CC2::COND_G: {
    Value *X = B.CreateXor(Ld("sf"), Ld("of"), "x");
    return Not(Or(X, Ld("zf")));
  }
  default:
    return B.getFalse();
  }
}

std::optional<Value *> LiftState::fuseCond(unsigned CC, const FlagProd &P2) {
  auto Cmp = [&](CmpInst::Predicate Pr, Value *X, Value *Y) -> Value * {
    return B.CreateICmp(Pr, X, Y, "c");
  };
  using CC2 = X86::CondCode;
  switch (P2.K) {
  case FlagProd::Cmp:
    switch ((CC2)CC) {
    case CC2::COND_A: return Cmp(CmpInst::ICMP_UGT, P2.A, P2.B);
    case CC2::COND_AE: return Cmp(CmpInst::ICMP_UGE, P2.A, P2.B);
    case CC2::COND_B: return Cmp(CmpInst::ICMP_ULT, P2.A, P2.B);
    case CC2::COND_BE: return Cmp(CmpInst::ICMP_ULE, P2.A, P2.B);
    case CC2::COND_E: return Cmp(CmpInst::ICMP_EQ, P2.A, P2.B);
    case CC2::COND_NE: return Cmp(CmpInst::ICMP_NE, P2.A, P2.B);
    case CC2::COND_G: return Cmp(CmpInst::ICMP_SGT, P2.A, P2.B);
    case CC2::COND_GE: return Cmp(CmpInst::ICMP_SGE, P2.A, P2.B);
    case CC2::COND_L: return Cmp(CmpInst::ICMP_SLT, P2.A, P2.B);
    case CC2::COND_LE: return Cmp(CmpInst::ICMP_SLE, P2.A, P2.B);
    default: return std::nullopt;
    }
  case FlagProd::Test: {
    Value *Z = ConstantInt::get(P2.Res->getType(), 0);
    switch ((CC2)CC) {
    case CC2::COND_E: return Cmp(CmpInst::ICMP_EQ, P2.Res, Z);
    case CC2::COND_NE: return Cmp(CmpInst::ICMP_NE, P2.Res, Z);
    case CC2::COND_S: return Cmp(CmpInst::ICMP_SLT, P2.Res, Z);
    case CC2::COND_NS: return Cmp(CmpInst::ICMP_SGE, P2.Res, Z);
    case CC2::COND_B:
    case CC2::COND_P:
    case CC2::COND_O:
      return B.getFalse();
    case CC2::COND_AE:
    case CC2::COND_NP:
    case CC2::COND_NO:
      return B.getTrue();
    case CC2::COND_A:
    case CC2::COND_BE:
      return Cmp(CmpInst::ICMP_NE, P2.Res, Z);
    default: return std::nullopt;
    }
  }
  case FlagProd::Arith: {
    Value *Z = ConstantInt::get(P2.Res->getType(), 0);
    auto SubOps = [&](CmpInst::Predicate Pr) -> Value * {
      if (P2.Mn == 's' && P2.A && P2.B)
        return Cmp(Pr, P2.A, P2.B);
      return nullptr;
    };
    switch ((CC2)CC) {
    case CC2::COND_E: return Cmp(CmpInst::ICMP_EQ, P2.Res, Z);
    case CC2::COND_NE: return Cmp(CmpInst::ICMP_NE, P2.Res, Z);
    case CC2::COND_S: return Cmp(CmpInst::ICMP_SLT, P2.Res, Z);
    case CC2::COND_NS: return Cmp(CmpInst::ICMP_SGE, P2.Res, Z);
    case CC2::COND_B: {
      if (Value *V = SubOps(CmpInst::ICMP_ULT)) return V;
      return std::nullopt;
    }
    case CC2::COND_AE: {
      if (Value *V = SubOps(CmpInst::ICMP_UGE)) return V;
      return std::nullopt;
    }
    case CC2::COND_A: {
      if (Value *V = SubOps(CmpInst::ICMP_UGT)) return V;
      return std::nullopt;
    }
    case CC2::COND_BE: {
      if (Value *V = SubOps(CmpInst::ICMP_ULE)) return V;
      return std::nullopt;
    }
    default: return std::nullopt;
    }
  }
  }
  return std::nullopt;
}

Value *LiftState::condFor(unsigned CC, Va JccVa) {
  if (Prod) {
    FlagProd P2 = *Prod;
    Prod.reset();
    if (auto C = fuseCond(CC, P2))
      return *C;
  }
  return condFromFlags(CC);
}

Value *LiftState::evalCmpOperand(const CmpOperand &Loc, Va At) {
  if (Loc.Tag == CmpOperand::Kind::Reg)
    return extTo(regRead(MCRegister(Loc.Reg)), 64);
  Value *P;
  MCRegister Base(Loc.Base), Index(Loc.Index);
  if (isRsp(Base) || isRbp(Base)) {
    // rsp after a dynamic realignment addresses the realigned frame.
    Value *Slot = isRsp(Base)
                      ? rspSlot(At, (int64_t)Loc.Disp)
                      : framePtrOff(Stack.rbpOff((int64_t)Loc.Disp).value_or(0));
    if (Index == X86::NoRegister) {
      P = Slot;
    } else {
      Value *Iv = extTo(regRead(Index), 64);
      Value *Sc = B.CreateMul(sextTo(Iv, 64), ci(Loc.Scale), "s");
      P = B.CreateInBoundsGEP(iN(8), Slot, {Sc}, "fp");
    }
  } else {
    Value *Addr = Base == X86::NoRegister ? ci(0)
                                          : extTo(regRead(Base), 64);
    if (Index != X86::NoRegister) {
      Value *Iv = extTo(regRead(Index), 64);
      Value *Sc = B.CreateMul(sextTo(Iv, 64), ci(Loc.Scale), "s");
      Addr = B.CreateAdd(Addr, Sc, "a");
    }
    Addr = B.CreateAdd(Addr, ci(Loc.Disp), "d");
    P = B.CreateIntToPtr(Addr, ptrTy(), "p");
  }
  Value *V = B.CreateAlignedLoad(iN(Loc.Size * 8), P, Align(1), "sv");
  return Loc.Signed ? sextTo(V, 64) : extTo(V, 64);
}

void LiftState::clobberFlags() {
  if (DirectSSA) {
    Value *U = UndefValue::get(iN(1));
    unsigned BI = ssaBBIdx(B.GetInsertBlock());
    for (unsigned Slot = 31; Slot < 36; ++Slot)
      CurDef[BI][Slot] = U;
    return;
  }
  for (auto &[N, Al] : Flags)
    B.CreateStore(UndefValue::get(iN(1)), Al);
}

void LiftState::clobberVolatile() {
  if (DirectSSA) {
    Value *U64 = UndefValue::get(i64());
    Value *U128 = UndefValue::get(iN(128));
    unsigned BI = ssaBBIdx(B.GetInsertBlock());
    static const unsigned VolSlots[7] = {0, 1, 2, 7, 8, 9, 10};
    for (unsigned Slot : VolSlots)
      CurDef[BI][Slot] = U64;
    for (unsigned K = 0; K < 6; ++K)
      CurDef[BI][15u + K] = U128;
    clobberFlags();
    return;
  }
  for (MCRegister R : {X86::RAX, X86::RCX, X86::RDX, X86::R8, X86::R9,
                       X86::R10, X86::R11})
    B.CreateStore(UndefValue::get(i64()), Gpr[R]);
  for (unsigned K = 0; K < 6; ++K)
    B.CreateStore(UndefValue::get(iN(128)), Xmm[K]);
  clobberFlags();
}

namespace {
/// Call clobber bits: rax rcx rdx r8 r9 r10 r11, then xmm0-5.
constexpr uint32_t AllCallClobbers = (1u << 13) - 1;
/// Extra metadata bits stored in `Signatures::CallClobbers` after fixpoint:
/// - `CallClobberLeafExact`: `!Own.Unknown && Own.Next.empty()` (exact leaf mask).
/// - `CallClobberSecCookie`: first instruction compares against `P.SecurityCookie`.
constexpr uint32_t CallClobberLeafExact = 1u << 13;
constexpr uint32_t CallClobberSecCookie = 1u << 14;

/// The volatile registers one function body writes (explicit outs and
/// implicit defs), and the functions it hands control to directly.
struct OwnWrites {
  uint32_t Mask = 0;
  /// Control can leave the known functions: an import, an indirect call or
  /// jump, a trap.
  bool Unknown = false;
  /// True when the entry instruction is `cmp ..., [SecurityCookie]`.
  bool SecurityCheckCookie = false;
  /// Direct callees and tail-call targets other than the function itself.
  SmallVector<Va, 4> Next;
};

OwnWrites ownWrites(const Program &P, const Disasm &D, const FuncRecord &F) {
  const X86MCTools &MC = X86MCTools::get();
  OwnWrites W;
  if (P.SecurityCookie) {
    if (auto First = D.decodeOne(F.Start);
        First && First->HasMemTarget && First->MemTarget == *P.SecurityCookie &&
        MC.MII->getName(First->Inst.getOpcode()).starts_with("CMP"))
      W.SecurityCheckCookie = true;
  }
  auto Mark = [&](MCRegister R) {
    switch (rootRegOf(R, *MC.MRI)) {
    case X86::RAX: W.Mask |= 1u << 0; break;
    case X86::RCX: W.Mask |= 1u << 1; break;
    case X86::RDX: W.Mask |= 1u << 2; break;
    case X86::R8: W.Mask |= 1u << 3; break;
    case X86::R9: W.Mask |= 1u << 4; break;
    case X86::R10: W.Mask |= 1u << 5; break;
    case X86::R11: W.Mask |= 1u << 6; break;
    default: break;
    }
    if (auto S = LiftState::xmmSlot(R); S && *S < 6)
      W.Mask |= 1u << (7 + *S);
  };
  for (Rva R : F.InstrRvas) {
    auto DI = D.decodeOne(P.Img->vaOfRva(R));
    if (!DI) {
      W.Unknown = true;
      return W;
    }
    const MCInstrDesc &Desc = MC.MII->get(DI->Inst.getOpcode());
    // A recursive call adds nothing beyond this body (c-gcc-o2 fib
    // preserves edx across its self-call).
    bool Leaves = DI->HasTarget && !F.instrIndex(*P.Img, DI->Target);
    if ((Desc.isCall() || Leaves) && DI->HasTarget &&
        DI->Flow != FlowKind::IndirectBranch) {
      if (DI->Target != F.Start) {
        if (!P.Functions.count(DI->Target)) {
          W.Unknown = true;
          return W;
        }
        W.Next.push_back(DI->Target);
      }
    } else if (Desc.isCall() || DI->Flow == FlowKind::IndirectBranch ||
               DI->Flow == FlowKind::Trap) {
      W.Unknown = true;
      return W;
    }
    auto Ops = logicalOps(DI->Inst, Desc);
    for (unsigned K = 0; K < Desc.getNumDefs() && K < Ops.size(); ++K)
      if (Ops[K].Kind == LogOpKind::Reg)
        Mark(DI->Inst.getOperand(Ops[K].MI).getReg());
    for (MCPhysReg Def : Desc.implicit_defs())
      Mark(Def);
  }
  return W;
}

OwnWrites ownWritesFromFn(const Program &P, const FuncRecord &F,
                          const Function &Fn,
                          const DenseSet<uint64_t> &KnownFns) {
  const X86MCTools &MC = X86MCTools::get();
  OwnWrites W;
  if (P.SecurityCookie && P.Img) {
    if (auto StartIdx = F.instrIndex(*P.Img, F.Start);
        StartIdx && *StartIdx < Fn.Instrs.size()) {
      const Instr &First = Fn.Instrs[*StartIdx];
      if (First.HasMemTarget && First.MemTarget == *P.SecurityCookie &&
          MC.MII->getName(First.Inst.getOpcode()).starts_with("CMP"))
        W.SecurityCheckCookie = true;
    }
  }
  auto Mark = [&](MCRegister R) {
    switch (rootRegOf(R, *MC.MRI)) {
    case X86::RAX: W.Mask |= 1u << 0; break;
    case X86::RCX: W.Mask |= 1u << 1; break;
    case X86::RDX: W.Mask |= 1u << 2; break;
    case X86::R8: W.Mask |= 1u << 3; break;
    case X86::R9: W.Mask |= 1u << 4; break;
    case X86::R10: W.Mask |= 1u << 5; break;
    case X86::R11: W.Mask |= 1u << 6; break;
    default: break;
    }
    if (auto S = LiftState::xmmSlot(R); S && *S < 6)
      W.Mask |= 1u << (7 + *S);
  };
  for (const Instr &DI : Fn.Instrs) {
    if (DI.Addr == Va(0)) {
      W.Unknown = true;
      return W;
    }
    const MCInstrDesc &Desc = MC.MII->get(DI.Inst.getOpcode());
    bool Leaves = DI.HasTarget && !F.instrIndex(*P.Img, DI.Target);
    if ((Desc.isCall() || Leaves) && DI.HasTarget &&
        DI.Flow != FlowKind::IndirectBranch) {
      if (DI.Target != F.Start) {
        if (!KnownFns.contains(DI.Target.Value)) {
          W.Unknown = true;
          return W;
        }
        W.Next.push_back(DI.Target);
      }
    } else if (Desc.isCall() || DI.Flow == FlowKind::IndirectBranch ||
               DI.Flow == FlowKind::Trap) {
      W.Unknown = true;
      return W;
    }
    auto Ops = logicalOps(DI.Inst, Desc);
    for (unsigned K = 0; K < Desc.getNumDefs() && K < Ops.size(); ++K)
      if (Ops[K].Kind == LogOpKind::Reg)
        Mark(DI.Inst.getOperand(Ops[K].MI).getReg());
    for (MCPhysReg Def : Desc.implicit_defs())
      Mark(Def);
  }
  return W;
}

/// The call clobbers of `F` from at most 64 reachable functions, for a
/// lift without a precomputed table.
uint32_t boundedCallClobbers(const Program &P, const Disasm &D,
                             const FuncRecord &F) {
  constexpr size_t MaxFunctions = 64;
  SmallVector<const FuncRecord *, 16> Work{&F};
  DenseSet<uint64_t> Queued{F.Start.Value};
  uint32_t Mask = 0;
  while (!Work.empty()) {
    OwnWrites W = ownWrites(P, D, *Work.pop_back_val());
    if (W.Unknown)
      return AllCallClobbers;
    Mask |= W.Mask;
    for (Va T : W.Next)
      if (Queued.insert(T.Value).second) {
        if (Queued.size() > MaxFunctions)
          return AllCallClobbers;
        Work.push_back(&P.Functions.find(T)->second);
      }
  }
  return Mask;
}
} // namespace

void computeCallClobbers(
    const Program &P, const Disasm &D, Signatures &S,
    const llvm::DenseMap<uint64_t, const Function *> *Prebuilt) {
  DenseMap<uint64_t, uint32_t> &Mask = S.CallClobbers;
  Mask.clear();
  DenseMap<uint64_t, SmallVector<uint64_t, 4>> Callers;
  std::vector<const FuncRecord *> Recs;
  Recs.reserve(P.Functions.size());
  DenseSet<uint64_t> KnownFns;
  if (Prebuilt)
    KnownFns.reserve(P.Functions.size());
  for (const auto &[Start, Rec] : P.Functions) {
    Recs.push_back(&Rec);
    if (Prebuilt)
      KnownFns.insert(Start.Value);
  }
  std::vector<OwnWrites> Results(Recs.size());
  const unsigned Threads =
      (P.Img && Recs.size() >= 256)
          ? std::min<unsigned>(
                std::max(1u, std::thread::hardware_concurrency()), 20u)
          : 1u;
  if (Prebuilt && Threads > 1) {
    std::atomic<size_t> Next{0};
    auto Worker = [&] {
      for (;;) {
        size_t Lo = Next.fetch_add(128, std::memory_order_relaxed);
        if (Lo >= Recs.size())
          break;
        size_t Hi = std::min(Recs.size(), Lo + 128);
        for (size_t I = Lo; I < Hi; ++I) {
          const Function *Fn = Prebuilt->lookup(Recs[I]->Start.Value);
          if (Fn)
            Results[I] = ownWritesFromFn(P, *Recs[I], *Fn, KnownFns);
          else
            Results[I].Unknown = true;
        }
      }
    };
    std::vector<std::thread> Workers;
    Workers.reserve(Threads - 1);
    for (unsigned W = 1; W < Threads; ++W)
      Workers.emplace_back(Worker);
    Worker();
    for (std::thread &W : Workers)
      W.join();
  } else if (Prebuilt) {
    for (size_t I = 0; I < Recs.size(); ++I) {
      const Function *Fn = Prebuilt->lookup(Recs[I]->Start.Value);
      if (Fn)
        Results[I] = ownWritesFromFn(P, *Recs[I], *Fn, KnownFns);
      else
        Results[I].Unknown = true;
    }
  } else if (Threads > 1) {
    std::vector<std::thread> Workers;
    Workers.reserve(Threads);
    const size_t Chunk = (Recs.size() + Threads - 1) / Threads;
    for (unsigned W = 0; W < Threads; ++W) {
      size_t Lo = W * Chunk;
      size_t Hi = std::min(Recs.size(), Lo + Chunk);
      if (Lo >= Hi)
        break;
      Workers.emplace_back([&, Lo, Hi] {
        auto LocalDis = Disasm::create(*P.Img);
        if (!LocalDis) {
          consumeError(LocalDis.takeError());
          for (size_t I = Lo; I < Hi; ++I)
            Results[I].Unknown = true;
          return;
        }
        for (size_t I = Lo; I < Hi; ++I)
          Results[I] = ownWrites(P, *LocalDis, *Recs[I]);
      });
    }
    for (std::thread &W : Workers)
      W.join();
  } else {
    for (size_t I = 0; I < Recs.size(); ++I)
      Results[I] = ownWrites(P, D, *Recs[I]);
  }
  Mask.reserve(Recs.size());
  for (size_t I = 0; I < Recs.size(); ++I) {
    uint64_t Start = Recs[I]->Start.Value;
    const OwnWrites &W = Results[I];
    Mask[Start] = W.Unknown ? AllCallClobbers : W.Mask;
    if (!W.Unknown)
      for (Va T : W.Next)
        Callers[T.Value].push_back(Start);
  }
  // A caller may change whatever its callees change.
  std::vector<uint64_t> Work;
  Work.reserve(Mask.size());
  for (const auto &[Start, Rec] : P.Functions)
    Work.push_back(Start.Value);
  while (!Work.empty()) {
    uint64_t Callee = Work.back();
    Work.pop_back();
    auto It = Callers.find(Callee);
    if (It == Callers.end())
      continue;
    const uint32_t Bits = Mask[Callee];
    for (uint64_t Caller : It->second) {
      uint32_t &Have = Mask[Caller];
      if ((Have | Bits) != Have) {
        Have |= Bits;
        Work.push_back(Caller);
      }
    }
  }
  // Attach per-callee leaf-exact and security-cookie metadata bits AFTER the
  // transitive clobber fixpoint so they never propagate into callers.
  for (size_t I = 0; I < Recs.size(); ++I) {
    const OwnWrites &W = Results[I];
    uint32_t Flags = 0;
    if (!W.Unknown && W.Next.empty())
      Flags |= CallClobberLeafExact;
    if (W.SecurityCheckCookie)
      Flags |= CallClobberSecCookie;
    if (Flags)
      Mask[Recs[I]->Start.Value] |= Flags;
  }
}

void LiftState::clobberCallee(llvm::Function *Callee, std::optional<Va> Target,
                              Va After) {
  static const MCRegister Vol[13] = {
      X86::RAX,  X86::RCX,  X86::RDX,  X86::R8,   X86::R9,
      X86::R10,  X86::R11,  X86::XMM0, X86::XMM1, X86::XMM2,
      X86::XMM3, X86::XMM4, X86::XMM5};
  // Compute which volatile registers are read before being written in the
  // up-to-32 straight-line instructions after the call in one single pass
  // over the already-decoded `Instrs` array (zero `D.decodeOne` calls).
  auto readAfterMask = [&](uint32_t CandMask) -> uint32_t {
    if (!CandMask || !P.Img)
      return 0;
    uint32_t ReadBits = 0;
    uint32_t Active = CandMask;
    Va At = After;
    for (unsigned N = 0; N < 32 && Active; ++N) {
      auto Idx = F.instrIndex(*P.Img, At);
      if (!Idx || *Idx >= Instrs.size())
        break;
      const Instr &DI = Instrs[*Idx];
      const MCInstrDesc &Desc = MC.MII->get(DI.Inst.getOpcode());
      auto markRead = [&](MCRegister Reg) {
        uint32_t Rem = Active;
        while (Rem) {
          unsigned K = llvm::countr_zero(Rem);
          Rem &= Rem - 1;
          if (MC.MRI->regsOverlap(Reg, Vol[K])) {
            ReadBits |= 1u << K;
            Active &= ~(1u << K);
          }
        }
      };
      for (unsigned K = Desc.getNumDefs(); K < DI.Inst.getNumOperands() && Active; ++K)
        if (const MCOperand &Op = DI.Inst.getOperand(K); Op.isReg() && Op.getReg())
          markRead(Op.getReg());
      for (MCPhysReg U : Desc.implicit_uses()) {
        if (!Active)
          break;
        markRead(U);
      }
      if (DI.Flow != FlowKind::None)
        break;
      uint32_t Rem = Active;
      while (Rem) {
        unsigned K = llvm::countr_zero(Rem);
        Rem &= Rem - 1;
        if (Desc.hasDefOfPhysReg(DI.Inst, Vol[K], *MC.MRI))
          Active &= ~(1u << K);
      }
      At = DI.nextVa();
    }
    return ReadBits;
  };

  uint32_t Mask = AllCallClobbers;
  if (Target && Sigs && !Sigs->CallClobbers.empty()) {
    auto It = Sigs->CallClobbers.find(Target->Value);
    if (It == Sigs->CallClobbers.end()) {
      clobberVolatile();
      return;
    }
    const uint32_t Entry = It->second;
    if (Entry & CallClobberSecCookie) {
      clobberFlags();
      return;
    }
    if (Entry & CallClobberLeafExact) {
      Mask = Entry & AllCallClobbers;
    } else {
      const uint32_t Kept = Entry & AllCallClobbers;
      const uint32_t Unclobbered = (~Kept) & AllCallClobbers;
      Mask &= ~readAfterMask(Unclobbered);
    }
  } else {
    // Fallback path when CallClobbers was not precomputed (unit tests).
    const FuncRecord *Rec = nullptr;
    if (Target)
      if (auto It = P.Functions.find(*Target); It != P.Functions.end())
        Rec = &It->second;
    if (!Rec) {
      clobberVolatile();
      return;
    }
    if (P.SecurityCookie)
      if (auto First = D.decodeOne(Rec->Start);
          First && First->HasMemTarget && First->MemTarget == *P.SecurityCookie &&
          MC.MII->getName(First->Inst.getOpcode()).starts_with("CMP")) {
        clobberFlags();
        return;
      }
    if (OwnWrites Own = ownWrites(P, D, *Rec); !Own.Unknown && Own.Next.empty()) {
      Mask = Own.Mask;
    } else {
      const uint32_t Kept = boundedCallClobbers(P, D, *Rec);
      const uint32_t Unclobbered = (~Kept) & AllCallClobbers;
      Mask &= ~readAfterMask(Unclobbered);
    }
  }
  (void)Callee;
  if (DirectSSA) {
    Value *U64 = UndefValue::get(i64());
    Value *U128 = UndefValue::get(iN(128));
    unsigned BI = ssaBBIdx(B.GetInsertBlock());
    static const unsigned VolSlots[7] = {0, 1, 2, 7, 8, 9, 10};
    for (unsigned K = 0; K < 7; ++K)
      if (Mask >> K & 1)
        CurDef[BI][VolSlots[K]] = U64;
    for (unsigned K = 0; K < 6; ++K)
      if (Mask >> (7 + K) & 1)
        CurDef[BI][15u + K] = U128;
  } else {
    for (unsigned K = 0; K < 7; ++K)
      if (Mask >> K & 1)
        B.CreateStore(UndefValue::get(i64()), Gpr[Vol[K]]);
    for (unsigned K = 0; K < 6; ++K)
      if (Mask >> (7 + K) & 1)
        B.CreateStore(UndefValue::get(iN(128)), Xmm[K]);
  }
  // Flags are always dead across a call in the modeled semantics.
  clobberFlags();
}

//===--------------------------------------------------------------------===//
// Small helpers
//===--------------------------------------------------------------------===//

llvm::Function *LiftState::llvmIntrinsic(llvm::StringRef Name,
                                         llvm::ArrayRef<llvm::Type *> Tys) {
  llvm::Intrinsic::ID Id = llvm::Intrinsic::lookupIntrinsicID(Name);
  if (Id == llvm::Intrinsic::not_intrinsic)
    return nullptr;
  return llvm::Intrinsic::getOrInsertDeclaration(&Mod, Id, Tys);
}

std::string lift::mnemonicOf(const Instr &I, const Disasm &D) {
  std::string Text = D.format(I, {});
  // First non-prefix token, lowercased.
  StringRef T(Text);
  std::string Mn;
  while (!T.empty()) {
    size_t Split = T.find_first_of(" \t");
    StringRef W = T.take_front(Split).trim();
    if (!W.empty() && W != "rep" && W != "repe" && W != "repz" &&
        W != "repne" && W != "repnz" && W != "lock" && W != "rex64" &&
        W != "data16") {
      Mn = W.lower();
      break;
    }
    if (Split == StringRef::npos)
      break;
    T = T.drop_front(Split + 1).trim();
  }
  if (Mn.empty())
    Mn = X86MCTools::get().MII->getName(I.Inst.getOpcode()).lower();
  return Mn;
}

} // namespace lift
} // namespace revenant
