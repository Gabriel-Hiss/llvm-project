//===- LiftState.h - per-function x86-64 lift state -------------*- C++ -*-===//
//
// Internal to lib/Lift/Function. Mirrors the `Lift` struct of crates/lift:
// register-file allocas, flag allocas, the frame model, block map, flag
// producer tracking and per-instruction operand access.
//
// The iced `Instruction` operand model maps onto MCInst + MCInstrDesc:
// logical operands are the TableGen `outs` then the untied `ins`, where a
// five-operand x86 memory group counts as one logical operand.
//
// `StackInfo` is a private port of crates/analysis/stackptr.rs; it moves to
// lib/Analysis once MuseStackPtr's lands.
//
//===----------------------------------------------------------------------===//

#ifndef REVENANT_LIFT_LIFTSTATE_H
#define REVENANT_LIFT_LIFTSTATE_H

#include "revenant/Core/Program.h"
#include "revenant/Lift/LiftFunction.h"

#include <array>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Module.h"
#include "llvm/MC/MCInstrDesc.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCInst.h"
#include "llvm/MC/MCRegister.h"
#include "llvm/MC/MCRegisterInfo.h"

namespace llvm {
class MCInstrInfo;
class MCRegisterInfo;
class Target;
} // namespace llvm

namespace revenant {

class Disasm;

namespace lift {

//===--------------------------------------------------------------------===//
// Stack analysis (private port of crates/analysis/stackptr.rs).
//===--------------------------------------------------------------------===//

/// Per-instruction rsp deltas plus frame-pointer info for one function.
struct StackInfo {
  /// instr VA -> bytes of stack between entry rsp and rsp at that point.
  llvm::DenseMap<uint64_t, int64_t> Deltas;
  /// If `mov rbp,rsp` / `lea rbp,[rsp+X]` established a frame pointer:
  /// rbp == entry_rsp - rbp_delta at that point.
  std::optional<int64_t> RbpDelta;
  /// Deepest offset touched via rsp or rbp (frame size).
  int64_t FrameSize = 0;
  /// Highest positive offset touched (incoming stack args region).
  int64_t ArgsSize = 0;
  /// VA of the instruction that modifies rsp non-constantly
  /// (`sub rsp, rax`, `and rsp,-N`, non-const `__chkstk`), if any.
  std::optional<Va> DynVA;
  /// Blocks reached at more than one rsp depth.
  unsigned JoinMismatches = 0;

  int64_t deltaAt(Va Addr) const {
    auto It = Deltas.find(Addr.Value);
    return It == Deltas.end() ? 0 : It->second;
  }
  /// Frame offset of `[rsp + disp]` at `va` (locals are negative).
  int64_t rspOff(Va Addr, int64_t Disp) const {
    return Disp - deltaAt(Addr);
  }
  /// Frame offset of `[rbp + disp]` when an fp exists.
  std::optional<int64_t> rbpOff(int64_t Disp) const {
    return RbpDelta ? std::optional<int64_t>(Disp - *RbpDelta) : std::nullopt;
  }
  /// Does this instruction execute with a dynamic rsp?
  bool isDynamicAt(Va Addr) const {
    return DynVA && Addr.Value >= DynVA->Value;
  }
};

/// Walk the CFG computing rsp deltas; records frame bounds. Returns an
/// error string on a join whose predecessors disagree on the delta.
llvm::Expected<StackInfo>
analyzeStack(const Program &P, const FuncRecord &F, const Disasm &D,
             llvm::ArrayRef<Instr> Instrs);

//===--------------------------------------------------------------------===//
// MC operand decoding helpers
//===--------------------------------------------------------------------===//

/// Logical (iced-like) operand kinds.
enum class LogOpKind { Reg, Mem, Imm, Invalid };

/// One logical operand: which MCInst operand index starts it and its kind.
struct LogOp {
  LogOpKind Kind = LogOpKind::Invalid;
  /// Index into `MCInst` operands; for Mem, the first of the 5-operand
  /// group. For Reg/Imm, the operand itself.
  unsigned MI = 0;
};

/// Build the logical operand view for `MI` from its MCInstrDesc: outs then
/// untied ins; tied use-operands merge into their def; a memory group is one
/// logical operand. Extra MI operands beyond the desc become trailing
/// logical operands (variable_ops).
std::vector<LogOp> logicalOps(const llvm::MCInst &MI,
                              const llvm::MCInstrDesc &Desc);

/// The shared x86 MC context objects (built once via TargetRegistry).
struct X86MCTools {
  const llvm::Target *T = nullptr;
  std::unique_ptr<llvm::MCRegisterInfo> MRI;
  std::unique_ptr<llvm::MCInstrInfo> MII;
  static const X86MCTools &get();
};

//===--------------------------------------------------------------------===//
// Lift state
//===--------------------------------------------------------------------===//

/// Which flag producer the last arithmetic/compare instruction was; used to
/// fuse a following same-block jcc into a direct icmp (Rust FlagProd).
struct FlagProd {
  enum Kind { Cmp, Test, Arith } K;
  /// Cmp/Test/Arith: the compared/produced operands.
  llvm::Value *A = nullptr;
  llvm::Value *B = nullptr;
  /// Arith: the produced result.
  llvm::Value *Res = nullptr;
  /// Arith mnemonic class for flag formulas: 'a'dd, 's'ub, 'l'ogic,
  /// 'i'nc, 'd'ec, 'n'eg.
  char Mn = 0;
};

class GenContext;

/// IR type of a recovered return: float/double for xmm0, `{i64, i64}` for a
/// rax:rdx pair, else an integer of the recovered width.
llvm::Type *returnType(llvm::LLVMContext &C, const RetLoc &R);

/// The per-function lifter state (Rust `struct Lift`).
class LiftState {
public:
  llvm::Module &Mod;
  llvm::Function &Fn;
  llvm::IRBuilder<> B;
  const Program &P;
  const FuncRecord &F;
  const Disasm &D;
  const Signatures *Sigs;
  const Signature *SelfSig = nullptr;
  /// The signature of `A` as this lift sees it: the function's own
  /// (`SelfSig`, a funclet's fixed shape) for its start, else the recovered
  /// one.
  const Signature *sigOf(Va A) const {
    if (SelfSig && A == F.Start)
      return SelfSig;
    return Sigs ? Sigs->of(A) : nullptr;
  }
  StackInfo Stack;
  llvm::ArrayRef<Instr> Instrs;
  const X86MCTools &MC;

  /// frame alloca + entry-rsp pointer inside it.
  llvm::Value *Frame = nullptr;
  llvm::Value *Sp0 = nullptr;
  /// root GPR -> i64 alloca.
  std::map<llvm::MCRegister, llvm::AllocaInst *> Gpr;
  /// xmm0-15 -> i128 alloca.
  std::map<unsigned, llvm::AllocaInst *> Xmm;
  /// flag name -> i1 alloca.
  std::map<llvm::StringRef, llvm::AllocaInst *> Flags;
  std::map<Va, llvm::BasicBlock *> Blocks;
  std::map<Va, llvm::Value *> Globals;
  /// Current-block flag producer for fusion.
  std::optional<FlagProd> Prod;
  std::vector<std::pair<Va, std::string>> Fallbacks;
  /// VA of the instruction being lowered (for rsp reads).
  Va CurVa;
  /// When false, skip attaching per-instruction `!revenant.va` metadata.
  bool EmitInsnVA = true;
  /// When true, still attach `!revenant.va` to call instructions (needed by
  /// `liftEH` for cleanup-only EH functions without tagging all instructions).
  bool EmitCallVA = true;
  /// When true, track the 36 register/flag slots directly in SSA form instead
  /// of emitting entry-block allocas and loads/stores.
  bool DirectSSA = false;
  static constexpr unsigned NumSSASlots = 36;
  llvm::DenseMap<llvm::BasicBlock *, unsigned> BBToIdx;
  llvm::SmallVector<llvm::BasicBlock *, 16> IdxToBB;
  llvm::SmallVector<std::array<llvm::Value *, NumSSASlots>, 16> CurDef;
  struct PendingPhi {
    unsigned BBIdx;
    unsigned Slot;
    llvm::PHINode *Phi;
  };
  llvm::SmallVector<PendingPhi, 32> IncompletePhis;
  llvm::BasicBlock *LastSSABB = nullptr;
  unsigned LastSSABBIdx = 0;
  /// Dynamic-alloca pointer slot + delta recorded at the dynamic point.
  llvm::AllocaInst *DynSp = nullptr;
  int64_t DynDelta = 0;
  /// The generated lift table's context over this state (LiftX86.h).
  std::unique_ptr<GenContext> Gen;

  // Cached primitive LLVM types and small constants for hot lifting paths.
  llvm::IntegerType *TyI1 = nullptr;
  llvm::IntegerType *TyI8 = nullptr;
  llvm::IntegerType *TyI16 = nullptr;
  llvm::IntegerType *TyI32 = nullptr;
  llvm::IntegerType *TyI64 = nullptr;
  llvm::IntegerType *TyI128 = nullptr;
  llvm::Type *TyPtr = nullptr;
  llvm::ConstantInt *CZero1 = nullptr;
  llvm::ConstantInt *COne1 = nullptr;
  llvm::ConstantInt *CZero32 = nullptr;
  llvm::ConstantInt *COne32 = nullptr;
  llvm::ConstantInt *CZero64 = nullptr;
  llvm::ConstantInt *COne64 = nullptr;

  LiftState(llvm::Module &M, llvm::Function &Fn, const Program &P,
            const FuncRecord &F, const Disasm &D, const Signatures *Sigs,
            StackInfo S, llvm::ArrayRef<Instr> Instrs);
  ~LiftState();

  // ---- types / constants ---------------------------------------------------
  llvm::IntegerType *iN(unsigned Bits) const {
    switch (Bits) {
    case 64: return TyI64;
    case 32: return TyI32;
    case 8: return TyI8;
    case 1: return TyI1;
    case 16: return TyI16;
    case 128: return TyI128;
    default: return llvm::IntegerType::get(Mod.getContext(), Bits);
    }
  }
  llvm::IntegerType *i64() const { return TyI64; }
  llvm::Type *ptrTy() const { return TyPtr; }
  llvm::ConstantInt *ci(uint64_t V, unsigned Bits = 64) const {
    if (Bits == 64) {
      if (V == 0) return CZero64;
      if (V == 1) return COne64;
      return llvm::ConstantInt::get(TyI64, V);
    }
    if (Bits == 32) {
      if (V == 0) return CZero32;
      if (V == 1) return COne32;
      return llvm::ConstantInt::get(TyI32, V);
    }
    if (Bits == 1)
      return V ? COne1 : CZero1;
    return llvm::ConstantInt::get(iN(Bits), V);
  }
  llvm::Value *extTo(llvm::Value *V, unsigned Bits);
  llvm::Value *sextTo(llvm::Value *V, unsigned Bits);
  /// Entry-block alloca inserted at the top of entry.
  llvm::AllocaInst *entryAlloca(llvm::Type *Ty, llvm::StringRef Name);
  /// Tag the current VA on every new IRBuilder instruction.
  void setVA(Va Addr);
  /// Attach `!revenant.va !{i64 VA}` to anything still untagged (sweep).
  void tagProvenance();

  // ---- instruction operand view ---------------------------------------------
  std::vector<LogOp> opsOf(const Instr &I) const;
  LogOpKind opKind(const Instr &I, unsigned L) const;
  /// Register of logical operand `L` (MC register).
  llvm::MCRegister opReg(const Instr &I, unsigned L) const;
  /// Sign-extended immediate of logical operand `L`.
  int64_t opImm(const Instr &I, unsigned L) const;
  /// Memory operand decomposition at logical operand `L`.
  struct MemOp {
    llvm::MCRegister Base;
    llvm::MCRegister Index;
    int64_t Scale = 1;
    int64_t Disp = 0;
    llvm::MCRegister Seg;
  };
  MemOp opMem(const Instr &I, unsigned L) const;
  /// Natural operand width in bits (register size, memory access size or
  /// the immediate's declared width).
  unsigned opBits(const Instr &I, unsigned L) const;

  // ---- registers -------------------------------------------------------------
  /// Read register `R` at its natural width (i64 roots, i32/16/8 views,
  /// i128 for vectors). rsp yields the live frame pointer.
  llvm::Value *regRead(llvm::MCRegister R);
  /// Write `V` (natural width) to `R`; 32-bit writes zero-extend, narrower
  /// writes merge, rsp writes are dropped (the frame owns rsp).
  void regWrite(llvm::MCRegister R, llvm::Value *V);
  /// The xmm slot tracked for a vector register (ymm/zmm share xmm's low
  /// lane; xmm16+ untracked).
  static std::optional<unsigned> xmmSlot(llvm::MCRegister R);
  llvm::Value *flagRead(llvm::StringRef N);
  void flagWrite(llvm::StringRef N, llvm::Value *I1);

  // ---- direct SSA register/flag tracking -------------------------------------
  static int gprSlotIndex(llvm::MCRegister Root);
  static int flagSlotIndex(llvm::StringRef N);
  void initEntrySSA(llvm::BasicBlock *Entry);
  unsigned ssaBBIdx(llvm::BasicBlock *BB);
  llvm::Value *ssaRead(unsigned Slot);
  void ssaWrite(unsigned Slot, llvm::Value *V);
  void finalizeSSA();

  // ---- operands ---------------------------------------------------------------
  /// Read logical operand `L` as an integer of `bits` width.
  llvm::Value *opReadInt(const Instr &I, unsigned L, unsigned Bits);
  /// Write `V` to logical operand `L`.
  void opWriteInt(const Instr &I, unsigned L, llvm::Value *V);

  // ---- frame / memory ----------------------------------------------------------
  llvm::Value *framePtrOff(int64_t Off);
  /// `[rsp + Disp]` at `At`, through the realigned rsp after a dynamic
  /// realignment.
  llvm::Value *rspSlot(Va At, int64_t Disp);
  /// Effective address of memory operand `L` as a pointer.
  llvm::Value *memPtr(const Instr &I, unsigned L);
  llvm::Value *memRead(const Instr &I, unsigned L, unsigned Bits,
                       bool Float = false);
  void memWrite(const Instr &I, unsigned L, llvm::Value *V);
  /// A 64-bit RIP-relative read of an IAT slot: the `ptrtoint` of the
  /// import it binds to; null for any other operand.
  llvm::Value *importSlotRead(const Instr &I, unsigned L);
  /// Global pointer for an absolute image VA (RIP targets, IAT slots).
  llvm::Value *globalPtr(Va Addr);
  /// Grow every analyzer-string global to the furthest byte a load or store
  /// at a constant offset reads through it; runs once the body is lifted.
  void coverStringReads();
  /// rsp -= size; [rsp] = V (frame store at delta).
  void pushVal(llvm::Value *V, const Instr &I);
  /// load [rsp]; rsp += size.
  llvm::Value *popVal(const Instr &I);
  /// Non-constant rsp adjustment -> LLVM dynamic alloca.
  void emitDynAlloca(const Instr &I);

  // ---- flags ---------------------------------------------------------------------
  void produce(FlagProd P);
  /// Materialize all arithmetic flags for res = op(a,b) of width bits.
  void materializeFlags(llvm::Value *Res, llvm::Value *A, llvm::Value *B,
                        char Mn);
  /// i1 predicate for X86::CondCode, fused against Prod when possible.
  llvm::Value *condFor(unsigned CC, Va JccVa);
  llvm::Value *condFromFlags(unsigned CC);
  std::optional<llvm::Value *> fuseCond(unsigned CC, const FlagProd &P);
  void materializeProd(const FlagProd &P);
  /// Evaluate a switch-index CmpOperand at block `at`.
  llvm::Value *evalCmpOperand(const CmpOperand &Loc, Va At);
  /// Flags are dead after any call.
  void clobberFlags();
  /// After a call, volatile regs hold arbitrary values.
  void clobberVolatile();
  /// Clobber only the volatile registers the callee actually writes. A local
  /// callee is scanned for explicit/implicit register defs; anything else
  /// (imports, indirect, unknown) falls back to clobberVolatile. GCC's
  /// interprocedural RA keeps a loop IV in r8/r9 across a call to a leaf
  /// that only touches eax/ecx, so an unconditional clobber would poison it.
  /// Through nested direct calls (`Signatures::CallClobbers`), a register
  /// the whole call tree keeps survives only where an instruction from
  /// `After` on reads it before writing it.
  void clobberCallee(llvm::Function *Callee, std::optional<Va> Target,
                     Va After);

  // ---- calls ---------------------------------------------------------------------
  llvm::FunctionType *fnType(const Signature *S);
  /// `{rax, rdx}` as the `{i64, i64}` pair a rax:rdx return carries.
  llvm::Value *pairFromRegs();
  /// Writes a call's result back to the registers it returns in: rax (and
  /// rdx for a pair) or xmm0.
  void writeCallResult(llvm::Value *Result);
  llvm::Function *calleeFn(Va Target, const Signature *S);
  llvm::Function *calleeByName(llvm::StringRef Name, const Signature *S);
  /// Arguments of a call at the current instruction. A stack parameter sits
  /// at `[rsp + StackOff - 8]` before a `call` pushes the return address; a
  /// tail jump hands the callee the caller's own entry frame, where it sits
  /// at `[entry rsp + StackOff]`.
  std::vector<llvm::Value *> callArgs(const Signature *S,
                                    std::optional<size_t> Prefix,
                                    bool Tail = false);
  void coerceArgs(llvm::Function *F, std::vector<llvm::Value *> &Args);
  llvm::Value *readCallerArg(int64_t Off);
  /// The import a `call`/`jmp qword [IAT slot]` reaches, declared under its
  /// name, with its signature in `Sig` (`Default` backs a synthesized one);
  /// null when the operand is no IAT slot.
  llvm::Function *importCallee(const Instr &I, const Signature *&Sig,
                               Signature &Default);
  void emitCall(const Instr &I);
  void emitTailCall(Va Target);
  void emitIndirectTailCall(const Instr &I);

  // ---- per-instruction lowering ---------------------------------------------------
  /// Lift one non-terminator-position instruction.
  llvm::Error liftInstr(const Instr &I);
  /// Generated table first, then the hand-lifted core, then opaque.
  void liftInstrBody(const Instr &I);
  /// Condition code operand of SETcc/CMOVcc/Jcc.
  std::optional<unsigned> condCodeOf(const Instr &I) const;
  /// Hand-lifted core ops; returns false when the opcode is not covered.
  bool liftCore(const Instr &I);
  bool liftMov(const Instr &I);
  bool liftLea(const Instr &I);
  bool liftXchg(const Instr &I);
  bool liftAddSub(const Instr &I);
  bool liftUnary(const Instr &I);
  bool liftLogic(const Instr &I);
  bool liftCmp(const Instr &I);
  bool liftPush(const Instr &I);
  bool liftPop(const Instr &I);
  /// Opaque revenant.asm.<mnemonic> call preserving register/memory state.
  void liftOpaque(const Instr &I);

  // ---- helpers ----------------------------------------------------------------------
  llvm::Function *llvmIntrinsic(llvm::StringRef Name,
                                llvm::ArrayRef<llvm::Type *> Tys);
};

/// Lowercase mnemonic text for `I` ("mov", "punpckldq", ...) for
/// revenant.asm.<mnemonic> naming: the first token of the Intel listing,
/// or the TableGen name lowercased.
std::string mnemonicOf(const Instr &I, const Disasm &D);

/// Sanitize a symbol name for use as an LLVM global name (Rust `sanitize`).
std::string sanitizeName(llvm::StringRef Name);

/// Records what signature analysis knows about the function at `Start` on
/// `Fn`, its definition or a declaration, so a caller lifted apart from its
/// body (a parallel clean shard) still knows it: `revenant.import-thunk`
/// names the import an import thunk (`jmp [IAT slot]`) forwards to;
/// `revenant.arg-copies` lists `<argument>:<bytes>` for each pointer
/// argument the function copies or fills that many bytes through on entry.
void markCalleeFacts(llvm::Function &Fn, Va Start, const Signature *Sig,
                     const Program &P, const Signatures *Sigs);

/// True for the 15 tracked GPR roots (rax..r15, no rsp).
bool isTrackedGpr(llvm::MCRegister R);

/// The 64-bit root register for `R` (rax for eax/ax/al/ah, xmmN for ymmN,
/// or R itself); NoRegister when `R` has no tracked root.
llvm::MCRegister rootRegOf(llvm::MCRegister R, const llvm::MCRegisterInfo &MRI);

/// (bit offset within root, width in bits) of `R` inside `rootRegOf(R)`.
std::pair<unsigned, unsigned> regOffsetBits(llvm::MCRegister R,
                                            const llvm::MCRegisterInfo &MRI);

/// True for ah/ch/dh/bh (merge at bit 8).
bool isHigh8(llvm::MCRegister R);

} // namespace lift
} // namespace revenant

#endif // REVENANT_LIFT_LIFTSTATE_H
