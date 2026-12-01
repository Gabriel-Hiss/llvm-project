//==- lib/Analysis/Signatures.cpp - Win64 signature recovery --------------==//
//
// Port of crates/sigs: interprocedural signature recovery over the asm
// CFG, 1:1 with the Rust reference (PDB override path dropped; the fork
// never reads the PDB inside the pipeline).
//
// The Rust code queries iced-x86's `InstructionInfoFactory` for per-
// operand register access. The fork decodes to `MCInst`, so the first
// section rebuilds iced's exact reporting on top of `MCInstrDesc`:
//   * explicit defs -> Write, widened: a 32-bit GPR write reports the
//     full 64-bit register, a vector write reports the zmm (iced
//     `add_register` widening; liveness groups registers anyway).
//   * explicit uses -> Read at operand width; a tied use is the read
//     half of a read-write (the def side already emitted the write).
//   * memory operand slots (base/scale/index/disp/segment) -> address
//     regs are reads; value access comes from mayLoad/mayStore.
//   * implicit uses/defs -> Read / widened Write; use+def overlap is
//     ReadWrite -> narrow Read + widened Write, except the cbw/cwd/cdq/
//     cqo family where iced reports the accumulator as read-only.
//   * `grp()` = iced `full_register()`: gpr8/16/32 -> r64, xmm/ymm ->
//     zmm. Watching xmm0-3 while grouping to zmm makes the xmm param/
//     return path dead in the reference; reproduced faithfully here.
//
// `frameModel` is a private subset of crates/analysis stackptr.rs
// (per-instruction rsp deltas + rbp frame-pointer delta). MuseStackPtr
// owns the canonical `analyzeStack`; swap when it lands — the seam is
// `frameModel()` only.
//
//===----------------------------------------------------------------------===//

#include "revenant/Analysis/Signatures.h"

#include "revenant/Core/Image.h"
#include "revenant/Core/Instr.h"
#include "revenant/Core/Program.h"
#include "revenant/Disasm/Disasm.h"
#include "llvm/ADT/DenseSet.h"
#include <array>

#include <map>
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cctype>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/MC/MCInst.h"
#include "llvm/MC/MCInstrDesc.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/TargetParser/Triple.h"
#include "llvm/TargetParser/X86TargetParser.h"

#include "X86BaseInfo.h"

using namespace llvm;

namespace revenant {
namespace {

//==--------------------------------------------------------------------==//
// Shared MC tables (stateless; a second copy next to Disasm's own is
// fine — the generated tables are identical).
//==--------------------------------------------------------------------==//

struct McTables {
  enum OpFlags : uint16_t {
    OP_XOR_SUB     = 1u << 0,
    OP_OR          = 1u << 1,
    OP_AND         = 1u << 2,
    OP_LEA         = 1u << 3,
    OP_SIGNEXT     = 1u << 4,
    OP_ENTER       = 1u << 5,
    OP_UPPER_MERGE = 1u << 6,
    OP_ZERO_IDIOM  = 1u << 7,
    OP_MOV         = 1u << 8,
    OP_MOV64rr     = 1u << 9,
    OP_MOV32ri     = 1u << 10,
    OP_PUSH        = 1u << 11,
    OP_POP         = 1u << 12,
    OP_SUB         = 1u << 13,
    OP_ADD         = 1u << 14,
    OP_LEAVE64     = 1u << 15,
  };
  enum OpFlags2 : uint8_t {
    OP2_VZEROUPPER = 1u << 0,
    OP2_SS_NOT_SD  = 1u << 1,
  };
  struct OpMeta {
    uint16_t MemBits = 0;
    uint16_t Flags = 0;
    uint8_t Flags2 = 0;
    int8_t MemStart = -1;
  };
  std::unique_ptr<Triple> TT;
  std::unique_ptr<MCRegisterInfo> MRI;
  std::unique_ptr<MCInstrInfo> MII;
  /// reg -> iced `full_register()` (r64 for GPRs, zmm for vectors).
  std::vector<uint16_t> FullReg;
  /// reg -> width in bits (pre-resolved with group-leader and 64-bit fallback).
  std::vector<uint16_t> RegBits;
  /// reg -> iced `add_register` widened write register.
  std::vector<uint16_t> WidenReg;
  /// opcode -> precomputed memory-width and name-prefix flags.
  std::vector<OpMeta> Ops;

  static const McTables &get() {
    static const McTables T = make();
    return T;
  }

  unsigned full(unsigned R) const {
    return R < FullReg.size() ? FullReg[R] : R;
  }
  unsigned bits(unsigned R) const {
    return R < RegBits.size() ? RegBits[R] : 64u;
  }
  unsigned widen(unsigned R) const {
    return R < WidenReg.size() ? WidenReg[R] : R;
  }

private:
  static uint16_t parseNameMemBits(StringRef N) {
    for (size_t P = 0; (P = N.find('m', P)) != StringRef::npos; ++P) {
      size_t Q = P + 1, E = Q;
      while (E < N.size() && N[E] >= '0' && N[E] <= '9')
        ++E;
      if (E > Q && E - Q <= 4) {
        unsigned V = 0;
        for (size_t K = Q; K < E; ++K)
          V = V * 10 + static_cast<unsigned>(N[K] - '0');
        if (V == 8 || V == 16 || V == 32 || V == 64 || V == 80 ||
            V == 128 || V == 256 || V == 512)
          return static_cast<uint16_t>(V);
      }
    }
    size_t E = 0;
    while (E < N.size() && !(N[E] >= '0' && N[E] <= '9'))
      ++E;
    size_t B = E;
    while (E < N.size() && N[E] >= '0' && N[E] <= '9')
      ++E;
    if (E > B && E - B <= 4) {
      unsigned V = 0;
      for (size_t K = B; K < E; ++K)
        V = V * 10 + static_cast<unsigned>(N[K] - '0');
      if (V >= 8 && V <= 512)
        return static_cast<uint16_t>(V);
    }
    return 0;
  }

  static McTables make() {
    LLVMInitializeX86TargetInfo();
    LLVMInitializeX86TargetMC();
    LLVMInitializeX86Disassembler();

    McTables T;
    T.TT = std::make_unique<Triple>("x86_64-pc-windows-msvc");
    std::string Err;
    const Target *Tgt = TargetRegistry::lookupTarget(*T.TT, Err);
    assert(Tgt && "x86 target missing");
    T.MRI.reset(Tgt->createMCRegInfo(*T.TT));
    T.MII.reset(Tgt->createMCInstrInfo());
    assert(T.MRI && T.MII);
    const MCRegisterInfo &MRI = *T.MRI;
    const unsigned NumRegs = MRI.getNumRegs();
    T.FullReg.resize(NumRegs);
    for (unsigned R = 0; R < NumRegs; ++R)
      T.FullReg[R] = static_cast<uint16_t>(R);
    auto MapFamily = [&](const MCRegisterClass &RC) {
      for (MCPhysReg Root : RC) {
        if (Root < NumRegs)
          T.FullReg[Root] = Root;
        for (MCSubRegIterator S(Root, &MRI); S.isValid(); ++S)
          if (*S < NumRegs)
            T.FullReg[*S] = Root;
      }
    };
    {
      const unsigned Xmm[16] = {X86::XMM0,  X86::XMM1,  X86::XMM2,
                                X86::XMM3,  X86::XMM4,  X86::XMM5,
                                X86::XMM6,  X86::XMM7,  X86::XMM8,
                                X86::XMM9,  X86::XMM10, X86::XMM11,
                                X86::XMM12, X86::XMM13, X86::XMM14,
                                X86::XMM15};
      const MCRegisterClass &ZmmRC = MRI.getRegClass(X86::VR512RegClassID);
      for (unsigned X : Xmm) {
        unsigned Z = MRI.getMatchingSuperReg(X, X86::sub_xmm, &ZmmRC);
        if (!Z)
          continue;
        if (X < NumRegs)
          T.FullReg[X] = static_cast<uint16_t>(Z);
        for (MCSubRegIterator S(X, &MRI); S.isValid(); ++S)
          if (*S < NumRegs)
            T.FullReg[*S] = static_cast<uint16_t>(Z);
      }
    }
    MapFamily(MRI.getRegClass(X86::GR64RegClassID));
    MapFamily(MRI.getRegClass(X86::VR512RegClassID));

    // Widths: the widest known reg class the reg belongs to.
    struct ClassBits {
      unsigned Id, Width;
    };
    static const ClassBits Classes[] = {
        {X86::GR8RegClassID, 8},        {X86::GR8_ABCD_HRegClassID, 8},
        {X86::GR8_NOREXRegClassID, 8},  {X86::GR16RegClassID, 16},
        {X86::GR16_NOREXRegClassID, 16},{X86::GR32RegClassID, 32},
        {X86::GR32_NOREXRegClassID, 32},{X86::GR64RegClassID, 64},
        {X86::GR64_NOREXRegClassID, 64},
        {X86::SEGMENT_REGRegClassID, 16},
        {X86::FR32XRegClassID, 32},     {X86::FR32RegClassID, 32},
        {X86::FR64XRegClassID, 64},     {X86::FR64RegClassID, 64},
        {X86::VR128XRegClassID, 128},   {X86::VR128RegClassID, 128},
        {X86::VR256XRegClassID, 256},   {X86::VR256RegClassID, 256},
        {X86::VR512RegClassID, 512},    {X86::VK1RegClassID, 1},
        {X86::VK2RegClassID, 4},        {X86::VK4RegClassID, 4},
        {X86::VK8RegClassID, 8},        {X86::VK16RegClassID, 16},
        {X86::VK32RegClassID, 32},      {X86::VK64RegClassID, 64},
    };
    std::vector<uint16_t> DirectBits(NumRegs, 0);
    for (const ClassBits &C : Classes) {
      const MCRegisterClass &RC = MRI.getRegClass(C.Id);
      for (MCPhysReg R : RC)
        if (R < NumRegs && C.Width > DirectBits[R])
          DirectBits[R] = static_cast<uint16_t>(C.Width);
    }
    T.RegBits.resize(NumRegs, 64);
    for (unsigned R = 0; R < NumRegs; ++R) {
      if (DirectBits[R]) {
        T.RegBits[R] = DirectBits[R];
      } else {
        unsigned G = T.FullReg[R];
        T.RegBits[R] = (G < NumRegs && DirectBits[G]) ? DirectBits[G] : 64;
      }
    }
    T.WidenReg.resize(NumRegs);
    for (unsigned R = 0; R < NumRegs; ++R)
      T.WidenReg[R] = static_cast<uint16_t>(R);
    static const unsigned WidenClasses[] = {
        X86::GR32RegClassID,    X86::GR32_NOREXRegClassID,
        X86::FR32XRegClassID,   X86::FR64XRegClassID,
        X86::VR128XRegClassID,  X86::VR128RegClassID,
        X86::VR256XRegClassID,  X86::VR256RegClassID,
        X86::VR512RegClassID,
    };
    for (unsigned Cid : WidenClasses) {
      const MCRegisterClass &RC = MRI.getRegClass(Cid);
      for (MCPhysReg R : RC)
        if (R < NumRegs)
          T.WidenReg[R] = T.FullReg[R];
    }

    const unsigned NumOps = T.MII->getNumOpcodes();
    T.Ops.resize(NumOps);
    static constexpr StringLiteral Merging[] = {
        "CVTSI2SS",  "CVTSI2SD", "CVTSI642SS", "CVTSI642SD", "CVTSS2SD",
        "CVTSD2SS",  "MOVSSrr",  "MOVSDrr",    "ROUNDSS",    "ROUNDSD",
        "SQRTSS",    "SQRTSD",   "RCPSS",      "RSQRTSS"};
    for (unsigned Op = 0; Op < NumOps; ++Op) {
      StringRef Name = T.MII->getName(Op);
      const MCInstrDesc &D = T.MII->get(Op);
      OpMeta M;
      M.MemBits = parseNameMemBits(Name);
      int MemNo = X86II::getMemoryOperandNo(D.TSFlags);
      M.MemStart = MemNo >= 0
                       ? static_cast<int8_t>(MemNo + (int)X86II::getOperandBias(D))
                       : -1;
      if (Name.starts_with("XOR") || Name.starts_with("PXOR") ||
          Name.starts_with("XORP") || Name.starts_with("VPXOR") ||
          Name.starts_with("SUB") || Name.starts_with("SBB"))
        M.Flags |= OP_XOR_SUB;
      else if (Name.starts_with("OR"))
        M.Flags |= OP_OR;
      else if (Name.starts_with("AND"))
        M.Flags |= OP_AND;
      else if (Name.starts_with("LEA"))
        M.Flags |= OP_LEA;
      if (Name == "CBW" || Name == "CWDE" || Name == "CDQE" ||
          Name == "CWD" || Name == "CDQ" || Name == "CQO")
        M.Flags |= OP_SIGNEXT;
      else if (Name == "ENTER")
        M.Flags |= OP_ENTER;
      StringRef NoV = Name.starts_with("V") ? Name.drop_front() : Name;
      if (llvm::any_of(Merging, [&](StringRef P) { return NoV.starts_with(P); }))
        M.Flags |= OP_UPPER_MERGE;
      if (NoV.starts_with("XOR") || NoV.starts_with("PXOR") ||
          NoV.starts_with("SUB") || NoV.starts_with("PSUB"))
        M.Flags |= OP_ZERO_IDIOM;
      if (Name.starts_with("MOV"))
        M.Flags |= OP_MOV;
      if (Name == "MOV64rr")
        M.Flags |= OP_MOV64rr;
      else if (Name == "MOV32ri")
        M.Flags |= OP_MOV32ri;
      else if (Name == "LEAVE64")
        M.Flags |= OP_LEAVE64;
      if (Name.starts_with("PUSH") || Name == "PUSHF64")
        M.Flags |= OP_PUSH;
      else if ((Name.starts_with("POP") && !Name.starts_with("POPCNT")) ||
               Name == "POPF64")
        M.Flags |= OP_POP;
      if (Name.starts_with("SUB"))
        M.Flags |= OP_SUB;
      else if (Name.starts_with("ADD"))
        M.Flags |= OP_ADD;
      if (Name == "VZEROUPPER")
        M.Flags2 |= OP2_VZEROUPPER;
      if (Name.contains("SS") && !Name.contains("SD"))
        M.Flags2 |= OP2_SS_NOT_SD;
      T.Ops[Op] = M;
    }
    return T;
  }
};

/// iced `full_register()`: the register's widest group leader.
static inline unsigned grp(unsigned R) {
  return McTables::get().full(R);
}

/// Reported width (bits) of a register operand.
static inline unsigned regBits(unsigned R) {
  return McTables::get().bits(R);
}

/// iced `add_register` write widening: 32-bit GPR writes report the
/// 64-bit register; vector writes report the zmm; narrow GPR and
/// non-GPR writes report as-is.
static inline unsigned widenWrite(unsigned R) {
  return McTables::get().widen(R);
}

/// iced reports the zeroing idiom (`xor r,r`, vector `pxor`/`xorp*` with
/// identical registers) as write-only: the destination does not depend
/// on its old value. The same holds for `sub r,r`, `sbb r,r` (whose
/// result is `-carry`, independent of the old value) and immediates
/// that force a constant result (`or r,-1`, `and r,0`). The
/// disassembler spells register RMW as [def, tied-use, src], so no
/// operand of such an instruction counts as a register read.
static bool isDeadReadIdiom(uint16_t OpFlags, const MCInstrDesc &D,
                            const MCInst &I) {
  if (!(OpFlags & (McTables::OP_XOR_SUB | McTables::OP_OR | McTables::OP_AND)))
    return false;
  if (I.getNumOperands() != 3)
    return false;
  const MCOperand &A = I.getOperand(0);
  if (!A.isReg() || A.getReg() == 0)
    return false;
  const MCOperand &B = I.getOperand(1);
  if (!B.isReg() || B.getReg() != A.getReg())
    return false;
  const MCOperand &C = I.getOperand(2);
  if (OpFlags & McTables::OP_XOR_SUB)
    return C.isReg() && C.getReg() == A.getReg();
  if (!C.isImm())
    return false;
  unsigned Sz = X86II::getSizeOfImm(D.TSFlags);
  int64_t Imm = C.getImm();
  if (Sz == 1)
    Imm = (int64_t)(int8_t)Imm;
  else if (Sz == 2)
    Imm = (int64_t)(int16_t)Imm;
  else if (Sz == 4)
    Imm = (int64_t)(int32_t)Imm;
  if (OpFlags & McTables::OP_OR)
    return Imm == -1;
  return Imm == 0;
}

//==--------------------------------------------------------------------==//
// Per-instruction usage (iced `used_registers` / `used_memory`)
//==--------------------------------------------------------------------==//

struct RegUse {
  unsigned Reg;
  bool Read, Write;
  // Width of the operand register before write-widening (EAX stays 32
  // even though the write is recorded on RAX for grouping).
  unsigned Bits = 0;
};

struct MemOp {
  unsigned Base = 0, Index = 0, Seg = 0;
  int64_t Disp = 0;
  bool HasGroup = false;
};

struct InsnInfo {
  SmallVector<RegUse, 8> Regs;
  SmallVector<MemOp, 2> Mems;
  /// Value access of the explicit memory operand(s): None/Read/Write/RW.
  uint8_t MemRead : 1, MemWrite : 1;
  /// Bits of the explicit memory operand's value (iced `memory_size()`).
  unsigned MemBits = 0;
};

/// Data width (bits) of the instruction's memory operand.
/// iced's `memory_size()`: prefer the `m<N>` name suffix (movzx64rm8 ->
/// 8), then a leading operand-size digit (CMP64rm -> 64), then the
/// paired register operand's width (MOVSDmr's FR64 src -> 64), else 64.
static unsigned memSizeBits(const MCInst &I, int MemStart,
                            const McTables::OpMeta &Meta,
                            const McTables &T) {
  if (MemStart >= 0) {
    if (Meta.MemBits)
      return Meta.MemBits;
    // Paired register operand (the data side of mr/rm).
    for (unsigned i = 0; i < I.getNumOperands(); ++i) {
      if ((int)i >= MemStart &&
          (int)i < MemStart + (int)X86::AddrNumOperands)
        continue;
      const MCOperand &Op = I.getOperand(i);
      if (Op.isReg() && Op.getReg() != 0) {
        unsigned W = T.bits(Op.getReg());
        if (W >= 8 && W <= 512)
          return W;
      }
    }
  }
  return 64;
}

static InsnInfo insnInfo(const MCInst &I, const McTables &T) {
  InsnInfo Info;
  Info.MemRead = Info.MemWrite = 0;
  const unsigned Opcode = I.getOpcode();
  const MCInstrDesc &D = T.MII->get(Opcode);
  const McTables::OpMeta Meta =
      Opcode < T.Ops.size() ? T.Ops[Opcode] : McTables::OpMeta{};
  unsigned NumDefs = D.getNumDefs();
  int MemStart = Meta.MemStart;

  SmallVector<RegUse, 8> &R = Info.Regs;
  auto Emit = [&](unsigned Reg, bool Read, bool Write, unsigned Bits) {
    R.push_back({Reg, Read, Write, Bits});
  };

  const bool DeadRead = isDeadReadIdiom(Meta.Flags, D, I);
  for (unsigned i = 0; i < I.getNumOperands(); ++i) {
    const MCOperand &Op = I.getOperand(i);
    bool InMem = MemStart >= 0 && (int)i >= MemStart &&
                 (int)i < MemStart + (int)X86::AddrNumOperands;
    if (InMem && Op.isReg() && Op.getReg() != 0) {
      // Address computation registers are reads; the memory value's
      // access is tracked separately.
      Emit(Op.getReg(), true, false, T.bits(Op.getReg()));
      continue;
    }
    if (Op.isReg() && Op.getReg() != 0) {
      unsigned Reg = Op.getReg();
      if (DeadRead) {
        // Constant-result idiom: only the destination write counts.
        if (i == 0)
          Emit(T.widen(Reg), false, true, T.bits(Reg));
      } else if (i < NumDefs) {
        // Def side: the write (widened, iced `add_register`).
        Emit(T.widen(Reg), false, true, T.bits(Reg));
      } else {
        // Use side: read at operand width. A tied use is the read half
        // of a read-write; the write was already emitted by the def.
        Emit(Reg, true, false, T.bits(Reg));
      }
    }
  }

  // iced `command_lea`: when the lea destination is narrow, address
  // registers are reported at the destination's width family.
  if ((Meta.Flags & McTables::OP_LEA) && !R.empty() && I.getNumOperands() > 0 &&
      I.getOperand(0).isReg()) {
    unsigned Dst = I.getOperand(0).getReg();
    const MCRegisterInfo &MRI = *T.MRI;
    bool D32 = MRI.getRegClass(X86::GR32RegClassID).contains(Dst);
    bool D16 = MRI.getRegClass(X86::GR16RegClassID).contains(Dst);
    if (D32 || D16) {
      unsigned Wanted = D32 ? X86::GR32RegClassID : X86::GR16RegClassID;
      for (size_t K = 1; K < R.size(); ++K) {
        unsigned S = MRI.getMatchingSuperReg(
            R[K].Reg, D32 ? X86::sub_32bit : X86::sub_16bit,
            &MRI.getRegClass(Wanted));
        if (S)
          R[K].Reg = S;
      }
    }
  }

  // Memory operand group(s): base/scale/index/disp/segment.
  if (MemStart >= 0 && MemStart + X86::AddrNumOperands <=
                           (int)I.getNumOperands()) {
    MemOp M;
    M.HasGroup = true;
    M.Base = I.getOperand(MemStart + X86::AddrBaseReg).isReg()
                 ? I.getOperand(MemStart + X86::AddrBaseReg).getReg().id()
                 : 0;
    M.Index = I.getOperand(MemStart + X86::AddrIndexReg).isReg()
                  ? I.getOperand(MemStart + X86::AddrIndexReg).getReg().id()
                  : 0;
    M.Seg = I.getOperand(MemStart + X86::AddrSegmentReg).isReg()
                ? I.getOperand(MemStart + X86::AddrSegmentReg).getReg().id()
                : 0;
    M.Disp = I.getOperand(MemStart + X86::AddrDisp).isImm()
                 ? I.getOperand(MemStart + X86::AddrDisp).getImm()
                 : 0;
    Info.Mems.push_back(M);
    Info.MemBits = memSizeBits(I, MemStart, Meta, T);
  }
  Info.MemRead = D.mayLoad() ? 1 : 0;
  Info.MemWrite = D.mayStore() ? 1 : 0;
  // iced reports the branch-target slot of `call [mem]` / `jmp [mem]`
  // as a memory read.
  if (MemStart >= 0 && (D.isCall() || D.isIndirectBranch()))
    Info.MemRead = 1;

  // Implicit register lists.
  const bool SignExt = (Meta.Flags & McTables::OP_SIGNEXT) != 0;
  SmallSet<unsigned, 8> ImpUses;
  for (MCPhysReg U : D.implicit_uses()) {
    if (SignExt)
      ImpUses.insert(U);
    Emit(U, true, false, T.bits(U));
  }
  for (MCPhysReg Def : D.implicit_defs()) {
    // cbw/cwd/cdq/cqo: iced keeps the accumulator as a pure read.
    if (SignExt && ImpUses.count(Def))
      continue;
    Emit(T.widen(Def), false, true, T.bits(Def));
  }
  // LLVM models `enter` without implicit regs; iced reports the frame
  // setup (rsp/rbp read-write). Rare in compiler output; keep parity.
  if (Meta.Flags & McTables::OP_ENTER) {
    Emit(X86::RSP, true, false, T.bits(X86::RSP));
    Emit(X86::RBP, true, false, T.bits(X86::RBP));
    Emit(X86::RSP, false, true, T.bits(X86::RSP));
    Emit(X86::RBP, false, true, T.bits(X86::RBP));
  }
  return Info;
}

static bool anyWrite(const InsnInfo &II, unsigned Reg) {
  // Compare group leaders: vector writes canonicalize to zmm while the
  // query may name xmm (and vice versa for reads of ymm lanes).
  unsigned Want = grp(Reg);
  for (const RegUse &U : II.Regs)
    if (grp(U.Reg) == Want && U.Write)
      return true;
  return false;
}

//==--------------------------------------------------------------------==//
// FuncRecord -> fat Function (mirrors analysis::Program::materialize)
//==--------------------------------------------------------------------==//

static EdgeKind edgeKind(EdgeTag T) {
  switch (T) {
  case EdgeTag::Fallthrough:   return EdgeKind::Fallthrough;
  case EdgeTag::Jump:          return EdgeKind::Jump;
  case EdgeTag::CondTaken:     return EdgeKind::CondTaken;
  case EdgeTag::CondNotTaken:  return EdgeKind::CondNotTaken;
  case EdgeTag::Switch:        return EdgeKind::Switch;
  case EdgeTag::SwitchDefault: return EdgeKind::SwitchDefault;
  case EdgeTag::TailCall:      return EdgeKind::TailCall;
  }
  return EdgeKind::Fallthrough;
}

static Function materialize(const Program &P, const FuncRecord &R,
                            const Disasm &Dis) {
  const Image &Img = *P.Img;
  Function F;
  F.Start = R.Start;
  F.End = R.End;
  F.Name = R.Name;
  F.HasPdata = R.HasPdata;
  F.Instrs.reserve(R.InstrRvas.size());
  for (Rva R : R.InstrRvas) {
    // Rust substitutes a default (zero) Instruction on decode failure.
    if (auto I = Dis.decodeOne(Img.vaOfRva(R)))
      F.Instrs.push_back(*I);
    else {
      Instr Z;
      Z.Addr = Va(0);
      F.Instrs.push_back(Z);
    }
  }
  F.Blocks.reserve(R.Blocks.size());
  for (const BlockRec &B : R.Blocks) {
    BasicBlock BB;
    BB.Start = B.startVa(Img);
    BB.End = B.endVa(Img);
    BB.InstrsBegin = B.InstrsBegin;
    BB.InstrsEnd = B.InstrsEnd;
    for (size_t E = B.EdgesBegin; E < B.EdgesEnd; ++E) {
      Edge Ed;
      Ed.To = R.edgeTo(Img, E);
      Ed.Kind = edgeKind(R.Edges[E].Kind);
      BB.Edges.push_back(std::move(Ed));
    }
    BB.EndKind = B.EndKind;
    BB.SwitchIndex = R.blockSwitchIndex(B);
    F.Blocks.push_back(std::move(BB));
  }
  F.Chunks = R.Chunks;
  F.UnresolvedIndirects = R.UnresolvedIndirects;
  F.IsNoreturn = R.IsNoreturn;
  F.NoreturnCalls = R.NoreturnCalls;
  F.CallTargets = R.CallTargets;
  F.ExtraRoots = R.ExtraRoots;
  F.Orphan = R.Orphan;
  return F;
}

static unsigned sigThreadCount(size_t WorkItems) {
  if (WorkItems < 64)
    return 1;
  unsigned HW = std::thread::hardware_concurrency();
  if (const char *V = std::getenv("REVENANT_THREADS"))
    HW = std::max(1u, static_cast<unsigned>(std::atoi(V)));
  return std::clamp(HW, 1u, 20u);
}

template <typename Fn>
static void parallelFor(size_t Count, unsigned Threads, Fn &&Body) {
  if (Count == 0)
    return;
  if (Threads <= 1 || Count < 64) {
    for (size_t I = 0; I < Count; ++I)
      Body(I);
    return;
  }
  unsigned Workers = std::min<unsigned>(Threads, static_cast<unsigned>(Count));
  std::atomic<size_t> Next{0};
  std::vector<std::thread> Pool;
  Pool.reserve(Workers - 1);
  auto Worker = [&] {
    for (;;) {
      size_t I = Next.fetch_add(1, std::memory_order_relaxed);
      if (I >= Count)
        break;
      Body(I);
    }
  };
  for (unsigned W = 1; W < Workers; ++W)
    Pool.emplace_back(Worker);
  Worker();
  for (std::thread &T : Pool)
    T.join();
}

/// Materialized-function cache (`Program::function` re-materializes on
/// demand in Rust; same observable result, shared across call sites).
/// When `prebuild` runs up front, `get` is a lock-free read-only lookup.
struct FnCache {
  const Program &P;
  const Disasm &Dis;
  std::map<Va, std::optional<Function>> Memo;
  std::vector<Function> Storage;
  DenseMap<uint64_t, const Function *> Fast;
  bool Prebuilt = false;

  FnCache(const Program &P, const Disasm &Dis) : P(P), Dis(Dis) {}

  void prebuild(const std::vector<const FuncRecord *> &Recs, unsigned Threads) {
    Storage.resize(Recs.size());
    if (Threads <= 1 || Recs.size() < 64 || !P.Img) {
      for (size_t I = 0; I < Recs.size(); ++I)
        Storage[I] = materialize(P, *Recs[I], Dis);
    } else {
      unsigned Workers =
          std::min<unsigned>(Threads, static_cast<unsigned>(Recs.size()));
      std::vector<Disasm> LocalDis;
      LocalDis.reserve(Workers - 1);
      for (unsigned W = 1; W < Workers; ++W) {
        auto D = Disasm::create(*P.Img);
        if (!D) {
          consumeError(D.takeError());
          break;
        }
        LocalDis.push_back(std::move(*D));
      }
      std::atomic<size_t> Next{0};
      std::vector<std::thread> Pool;
      Pool.reserve(LocalDis.size());
      for (unsigned W = 0; W < LocalDis.size(); ++W) {
        Pool.emplace_back([&, D = std::move(LocalDis[W])]() mutable {
          for (;;) {
            size_t I = Next.fetch_add(1, std::memory_order_relaxed);
            if (I >= Recs.size())
              break;
            Storage[I] = materialize(P, *Recs[I], D);
          }
        });
      }
      for (;;) {
        size_t I = Next.fetch_add(1, std::memory_order_relaxed);
        if (I >= Recs.size())
          break;
        Storage[I] = materialize(P, *Recs[I], Dis);
      }
      for (std::thread &T : Pool)
        T.join();
    }
    Fast.reserve(Recs.size());
    for (size_t I = 0; I < Recs.size(); ++I) {
      uint64_t K = Recs[I]->Start.Value;
      if (K != ~0ULL && K != ~1ULL)
        Fast[K] = &Storage[I];
      else
        Memo.emplace(Recs[I]->Start, Storage[I]);
    }
    Prebuilt = true;
  }

  const Function *get(Va Start) {
    if (Prebuilt) {
      if (Start.Value != ~0ULL && Start.Value != ~1ULL)
        return Fast.lookup(Start.Value);
      auto It = Memo.find(Start);
      return (It != Memo.end() && It->second) ? &*It->second : nullptr;
    }
    auto It = Memo.find(Start);
    if (It == Memo.end()) {
      auto R = P.Functions.find(Start);
      It = Memo.emplace(
               Start, R == P.Functions.end()
                          ? std::optional<Function>()
                          : std::optional<Function>(materialize(P, R->second, Dis)))
           .first;
    }
    return It->second ? &*It->second : nullptr;
  }
};

//==--------------------------------------------------------------------==//
// Frame model — the subset of analysis::analyze_stack that stack_args
// consumes: rsp delta at every instruction VA + the rbp frame-pointer
// delta. Returns nullopt on the Inconsistent join error (the Rust code
// drops stack info the same way via `.ok()`).
//==--------------------------------------------------------------------==//

struct FrameModel {
  DenseMap<uint64_t, int64_t> Deltas;
  std::optional<int64_t> RbpDelta;
  std::optional<Va> DynVa;

  int64_t deltaAt(Va Addr) const {
    if (Addr.Value == ~0ULL || Addr.Value == ~1ULL)
      return 0;
    auto It = Deltas.find(Addr.Value);
    return It == Deltas.end() ? 0 : It->second;
  }
  /// Frame offset of `[rsp + disp]` at `va` (entry-rsp relative).
  int64_t rspOff(Va Addr, int64_t Disp) const {
    return Disp - deltaAt(Addr);
  }
  /// Frame offset of `[rbp + disp]` when an fp exists.
  std::optional<int64_t> rbpOff(int64_t Disp) const {
    if (!RbpDelta)
      return std::nullopt;
    return Disp - *RbpDelta;
  }
};

static bool isChkstk(const Program &P, Va Addr) {
  if (P.Externs) {
    auto It = P.Externs->find(Addr);
    if (It != P.Externs->end() &&
        It->second.Name.find("chkstk") != std::string::npos)
      return true;
  }
  if (P.Names) {
    auto It = P.Names->find(Addr);
    if (It != P.Names->end() &&
        It->second.find("chkstk") != std::string::npos)
      return true;
  }
  return false;
}

/// Last immediate operand, sign-extended to 64 bits at its encoded size
/// (iced `immediate8to32`/`immediate32to64` semantics).
static std::optional<int64_t> lastImm(const MCInst &I,
                                      const McTables &T) {
  const MCInstrDesc &D = T.MII->get(I.getOpcode());
  for (int i = (int)I.getNumOperands() - 1; i >= 0; --i) {
    const MCOperand &Op = I.getOperand(i);
    if (!Op.isImm())
      continue;
    int64_t V = Op.getImm();
    // Sign-extend by the encoded immediate width.
    unsigned Sz = X86II::getSizeOfImm(D.TSFlags);
    if (Sz == 1)
      return (int64_t)(int8_t)V;
    if (Sz == 2)
      return (int64_t)(int16_t)V;
    if (Sz == 4)
      return (int64_t)(int32_t)V;
    return V;
  }
  return std::nullopt;
}

static std::optional<FrameModel>
frameModel(const Program &P, const Function &F, const McTables &T,
           const DenseMap<uint64_t, size_t> &BlockByStart,
           ArrayRef<InsnInfo> Infos) {
  FrameModel M;
  M.Deltas.reserve(F.Instrs.size());
  DenseMap<uint64_t, int64_t> BlockIn;
  BlockIn.reserve(F.Blocks.size());
  SmallVector<std::pair<Va, int64_t>, 16> Work;
  Work.push_back({F.Start, 0});
  std::optional<Va> Dyn;

  while (!Work.empty()) {
    auto Item = Work.pop_back_val();
    Va Start = Item.first;
    int64_t InDelta = Item.second;
    if (Start.Value == ~0ULL || Start.Value == ~1ULL)
      continue;
    auto Bit = BlockByStart.find(Start.Value);
    if (Bit == BlockByStart.end())
      continue;
    auto Known = BlockIn.find(Start.Value);
    if (Known != BlockIn.end()) {
      if (Known->second != InDelta)
        return std::nullopt; // StackError::Inconsistent
      continue;
    }
    BlockIn[Start.Value] = InDelta;
    const BasicBlock &B = F.Blocks[Bit->second];
    int64_t Delta = InDelta;
    std::optional<int64_t> ChkstkSize;
    for (size_t i = B.InstrsBegin; i < B.InstrsEnd && i < F.Instrs.size();
         ++i) {
      const Instr &Ins = F.Instrs[i];
      if (Ins.Addr.Value != ~0ULL && Ins.Addr.Value != ~1ULL)
        M.Deltas[Ins.Addr.Value] = Delta;
      const MCInst &MI = Ins.Inst;
      const unsigned Op = MI.getOpcode();
      const uint16_t Fl = Op < T.Ops.size() ? T.Ops[Op].Flags : 0;

      // Frame pointer acquisition (first wins).
      if (!M.RbpDelta && MI.getNumOperands() >= 1 &&
          MI.getOperand(0).isReg()) {
        unsigned D0 = MI.getOperand(0).getReg();
        if ((Fl & McTables::OP_MOV64rr) && D0 == X86::RBP &&
            MI.getNumOperands() > 1 && MI.getOperand(1).isReg() &&
            MI.getOperand(1).getReg() == X86::RSP)
          M.RbpDelta = Delta;
        else if ((Fl & McTables::OP_LEA) && D0 == X86::RBP) {
          const InsnInfo &II = Infos[i];
          if (!II.Mems.empty() && II.Mems[0].Base == X86::RSP &&
              II.Mems[0].Index == 0)
            M.RbpDelta = Delta - II.Mems[0].Disp;
        }
      }

      // `mov eax, imm` feeding a possible `call __chkstk`.
      if ((Fl & McTables::OP_MOV32ri) && MI.getNumOperands() >= 2 &&
          MI.getOperand(0).isReg() && MI.getOperand(0).getReg() == X86::EAX &&
          MI.getOperand(1).isImm())
        if (auto V = lastImm(MI, T))
          ChkstkSize = V;

      if (Ins.Flow == FlowKind::Call && Ins.HasTarget &&
          isChkstk(P, Ins.Target)) {
        if (ChkstkSize)
          Delta += *ChkstkSize;
        else if (!Dyn)
          Dyn = Ins.Addr;
        continue;
      }

      // `leave` / `mov rsp, rbp` restore the frame pointer's delta.
      if ((Fl & McTables::OP_LEAVE64) ||
          ((Fl & McTables::OP_MOV64rr) && MI.getNumOperands() >= 2 &&
           MI.getOperand(0).isReg() && MI.getOperand(0).getReg() == X86::RSP &&
           MI.getOperand(1).isReg() && MI.getOperand(1).getReg() == X86::RBP)) {
        if (M.RbpDelta) {
          Delta = *M.RbpDelta;
          continue;
        }
      }

      // Persistent rsp delta (Rust `apply`).
      bool WritesRsp = false;
      if (MI.getNumOperands() >= 1 && MI.getOperand(0).isReg() &&
          grp(MI.getOperand(0).getReg()) == X86::RSP) {
        const MCInstrDesc &Desc = T.MII->get(Op);
        bool Def = 0 < Desc.getNumDefs();
        if (!Def)
          Def = Desc.getOperandConstraint(0, MCOI::TIED_TO) >= 0;
        WritesRsp = Def;
      }
      bool Handled = true;
      if (Fl & McTables::OP_PUSH) {
        Delta += 8;
      } else if (Fl & McTables::OP_POP) {
        Delta -= 8;
      } else if ((Fl & McTables::OP_SUB) && WritesRsp) {
        if (auto V = lastImm(MI, T))
          Delta += *V;
        // `mov eax, N; call probe; sub rsp, rax`: an unnamed stack probe
        // (a static `__chkstk`) returns with rax unchanged.
        else if (ChkstkSize && i >= B.InstrsBegin + 2 &&
                 F.Instrs[i - 1].Flow == FlowKind::Call &&
                 F.Instrs[i - 1].HasTarget &&
                 (F.Instrs[i - 2].Inst.getOpcode() < T.Ops.size() &&
                  (T.Ops[F.Instrs[i - 2].Inst.getOpcode()].Flags &
                   McTables::OP_MOV32ri)))
          Delta += *ChkstkSize;
        else
          Handled = false;
      } else if ((Fl & McTables::OP_ADD) && WritesRsp) {
        if (auto V = lastImm(MI, T))
          Delta -= *V;
        else
          Handled = false;
      } else if ((Fl & McTables::OP_LEA) && WritesRsp) {
        const InsnInfo &II = Infos[i];
        if (!II.Mems.empty() && II.Mems[0].Base == X86::RSP &&
            II.Mems[0].Index == 0)
          Delta -= II.Mems[0].Disp;
        else
          Handled = false;
      } else if (WritesRsp) {
        Handled = false; // non-constant rsp write
      }
      if (!Handled && !Dyn)
        Dyn = Ins.Addr;
    }
    M.DynVa = M.DynVa ? M.DynVa : Dyn;

    // Successors (Return / TailCall / Noreturn blocks emit none; the
    // TailCall edge kind is filtered out like Rust's edge match).
    switch (B.EndKind) {
    case BlockEnd::Return:
    case BlockEnd::TailCall:
    case BlockEnd::Noreturn:
      break;
    default:
      for (const Edge &E : B.Edges) {
        switch (E.Kind) {
        case EdgeKind::Fallthrough:
        case EdgeKind::Jump:
        case EdgeKind::CondTaken:
        case EdgeKind::CondNotTaken:
        case EdgeKind::SwitchDefault:
        case EdgeKind::Switch:
          Work.push_back({E.To, Delta});
          break;
        case EdgeKind::TailCall:
          break;
        }
      }
    }
  }
  return M;
}

//==--------------------------------------------------------------------==//
// Liveness / width queries (direct ports)
//==--------------------------------------------------------------------==//

static const unsigned GRP[4] = {X86::RCX, X86::RDX, X86::R8, X86::R9};
static const unsigned XRP[4] = {X86::XMM0, X86::XMM1, X86::XMM2,
                                X86::XMM3};

/// Argument position of a register parameter: K for GRP[K] or XRP[K] (a
/// double first argument is slot 0 like an integer one), 4 for the stack.
static unsigned argSlot(const Param &P_) {
  if (P_.Loc.Tag == ParamLoc::Kind::Reg)
    for (unsigned K = 0; K < 4; ++K)
      if (P_.Loc.Reg == GRP[K] || P_.Loc.Reg == XRP[K])
        return K;
  return 4;
}

using RegSet = SmallSet<unsigned, 8>;

/// A scalar convert, move or round writes the low element of its xmm
/// destination and keeps the rest from its first source (`cvtsi2sd xmm3,
/// eax`, `movsd xmm0, xmm1`, `vcvtss2sd xmm0, xmm0, xmm1`): that source is
/// read for its upper lanes only, so it carries no argument. Returns its
/// register group, or 0.
static unsigned upperLaneMergeSource(const MCInst &I, const McTables &T) {
  const unsigned Op = I.getOpcode();
  if (Op >= T.Ops.size() || !(T.Ops[Op].Flags & McTables::OP_UPPER_MERGE))
    return 0;
  if (I.getNumOperands() < 3 || !I.getOperand(0).isReg() ||
      !I.getOperand(1).isReg())
    return 0;
  unsigned G = grp(I.getOperand(1).getReg());
  if (!G)
    return 0;
  // `cvtss2sd xmm0, xmm0` (one register as both sources) reads the low
  // element too.
  for (unsigned K = 2; K < I.getNumOperands(); ++K)
    if (I.getOperand(K).isReg() && grp(I.getOperand(K).getReg()) == G)
      return 0;
  return G;
}

/// `mov eax, N; call X`: the stack probe (`__chkstk`, named or a static
/// copy), which takes the frame size in eax and preserves the argument
/// registers.
static bool probeCall(const Function &F, size_t I, const McTables &T) {
  if (I == 0)
    return false;
  const MCInst &Prev = F.Instrs[I - 1].Inst;
  const unsigned Op = Prev.getOpcode();
  return Op < T.Ops.size() && (T.Ops[Op].Flags & McTables::OP_MOV32ri) &&
         Prev.getNumOperands() >= 1 && Prev.getOperand(0).isReg() &&
         Prev.getOperand(0).getReg() == X86::EAX;
}

/// `xor eax, eax`, `vxorps xmm0, xmm0, xmm0`, `pcmpeqd`-free zeroing: an
/// xor or subtract whose register sources are all the destination. The CPU
/// breaks the dependency; the value read is irrelevant, so it is no use of
/// an incoming argument (tinyxml2's `vxorps xmm0, xmm0, xmm0` before a
/// store made xmm0 look like a double first parameter).
static bool zeroIdiom(const MCInst &MI, const McTables &T) {
  const unsigned Op = MI.getOpcode();
  if (Op >= T.Ops.size() || !(T.Ops[Op].Flags & McTables::OP_ZERO_IDIOM) ||
      MI.getNumOperands() < 2)
    return false;
  unsigned Dst = 0;
  for (unsigned K = 0; K < MI.getNumOperands(); ++K) {
    const MCOperand &Op = MI.getOperand(K);
    if (!Op.isReg())
      return false; // a memory or immediate source is a real read
    if (!Dst)
      Dst = grp(Op.getReg());
    else if (grp(Op.getReg()) != Dst)
      return false;
  }
  return Dst != 0;
}

/// Argument count of a C runtime routine whose arity is fixed by the C
/// standard, for an import named `dll!sym`; 0 when unknown.
static unsigned fixedImportArity(llvm::StringRef Name) {
  Name = Name.substr(Name.find('!') + 1);
  return llvm::StringSwitch<unsigned>(Name)
      .Cases("memcpy", "memmove", "memset", "memcmp", 3)
      .Cases("strncmp", "strncpy", "wcsncmp", "memchr", 3)
      .Cases("strlen", "wcslen", 1)
      .Cases("strcmp", "strcpy", "wcscmp", "strchr", 2)
      .Default(0);
}

/// Prototype of a C `<math.h>` routine for an import named `dll!sym`, its
/// result first: `d` double, `f` float, `i` int, `l` long long, `p`
/// pointer. Empty when the import is not one. Its floating arguments and
/// result travel in xmm registers, which call-site register inference never
/// counts (MineCalc's `round` came out `i64 round()`).
static std::string mathImportProto(llvm::StringRef Name) {
  Name = Name.substr(Name.find('!') + 1);
  auto Double = [](llvm::StringRef N) -> llvm::StringRef {
    return llvm::StringSwitch<llvm::StringRef>(N)
        .Cases("acos", "asin", "atan", "cbrt", "ceil", "cos", "dd")
        .Cases("cosh", "erf", "erfc", "exp", "exp2", "expm1", "dd")
        .Cases("fabs", "floor", "lgamma", "log", "log10", "log1p", "dd")
        .Cases("log2", "logb", "nearbyint", "rint", "round", "sin", "dd")
        .Cases("sinh", "sqrt", "tan", "tanh", "tgamma", "trunc", "dd")
        .Cases("atan2", "copysign", "fdim", "fmax", "fmin", "fmod", "ddd")
        .Cases("hypot", "nextafter", "pow", "remainder", "ddd")
        .Case("fma", "dddd")
        .Cases("ldexp", "scalbn", "ddi")
        .Cases("frexp", "modf", "ddp")
        .Cases("lround", "lrint", "ilogb", "id")
        .Cases("llround", "llrint", "ld")
        .Default("");
  };
  if (llvm::StringRef D = Double(Name); !D.empty())
    return D.str();
  // The float variants (`roundf`) take and return float where the double
  // routine has double.
  if (!Name.ends_with("f"))
    return "";
  std::string F = Double(Name.drop_back()).str();
  std::replace(F.begin(), F.end(), 'd', 'f');
  return F;
}

/// The signature a `mathImportProto` prototype spells: argument K sits in
/// xmmK when floating, else in the K-th integer register (Win64 slots).
static Signature mathImportSignature(llvm::StringRef Proto) {
  auto Type = [](char C, bool &Float, uint32_t &Bits) {
    Float = C == 'd' || C == 'f';
    Bits = C == 'f' || C == 'i' ? 32 : 64;
  };
  Signature S;
  S.HasRet = true;
  Type(Proto[0], S.Ret.Float, S.Ret.Bits);
  for (size_t K = 1; K < Proto.size(); ++K) {
    Param P_;
    Type(Proto[K], P_.Float, P_.Bits);
    P_.Loc = ParamLoc::reg(P_.Float ? XRP[K - 1] : GRP[K - 1]);
    S.Params.push_back(P_);
  }
  return S;
}

/// Per-block gen (read-before-write) / kill (written) for `watched`.
static void blockGenKill(const Function &F, const McTables &T,
                         ArrayRef<unsigned> Watched,
                         std::vector<RegSet> &Gen,
                         std::vector<RegSet> &Kill,
                         ArrayRef<InsnInfo> Infos) {
  Gen.clear();
  Kill.clear();
  Gen.reserve(F.Blocks.size());
  Kill.reserve(F.Blocks.size());
  // `grp` folds xmm0 to its widest alias (zmm0): match each use to the
  // watched register of its group, which the callers query by.
  DenseMap<unsigned, unsigned> Watch;
  for (unsigned W : Watched)
    Watch[grp(W)] = W;
  for (const BasicBlock &B : F.Blocks) {
    RegSet G, K;
    for (size_t i = B.InstrsBegin;
         i < B.InstrsEnd && i < F.Instrs.size(); ++i) {
      const InsnInfo &II = Infos[i];
      // Reads before writes within one instruction: the disassembler
      // reports an RMW destination as two entries (widened write first,
      // then the tied read), while iced reports a single ReadWrite whose
      // read half counts toward gen. A same-instruction write must not
      // mask the read.
      unsigned Merge = upperLaneMergeSource(F.Instrs[i].Inst, T);
      const bool Zeroing = zeroIdiom(F.Instrs[i].Inst, T);
      for (const RegUse &U : II.Regs) {
        auto It = Watch.find(grp(U.Reg));
        if (It == Watch.end())
          continue;
        if (U.Read && !Zeroing && !K.count(It->second) && grp(U.Reg) != Merge)
          G.insert(It->second);
      }
      for (const RegUse &U : II.Regs) {
        auto It = Watch.find(grp(U.Reg));
        if (It == Watch.end())
          continue;
        if (U.Write)
          K.insert(It->second);
      }
      // A direct call clobbers every argument register (all volatile in
      // Win64): a read after it sees the callee's value, never the entry
      // one (do_get's `call _Stodx; movsd [rcx], xmm0`). A stack probe
      // (`mov eax, N; call __chkstk`) preserves them; an indirect call may
      // be the CFG check, which does too.
      const Instr &Ins = F.Instrs[i];
      if (Ins.Flow == FlowKind::Call && Ins.HasTarget && !probeCall(F, i, T))
        for (unsigned W : Watched)
          K.insert(W);
    }
    Gen.push_back(std::move(G));
    Kill.push_back(std::move(K));
  }
}

/// Live-in registers at block entries: in = gen u (out - kill).
static std::vector<RegSet> liveIn(const Function &F,
                                  const std::vector<RegSet> &Gen,
                                  const std::vector<RegSet> &Kill,
                                  const DenseMap<uint64_t, size_t> &BlockByStart) {
  size_t N = F.Blocks.size();
  std::vector<RegSet> In(N);
  bool Changed = true;
  while (Changed) {
    Changed = false;
    for (size_t Bi = 0; Bi < N; ++Bi) {
      RegSet S = Gen[Bi];
      for (const Edge &E : F.Blocks[Bi].Edges) {
        // Only intra-function edges carry liveness.
        if (E.Kind == EdgeKind::TailCall)
          continue;
        auto It = BlockByStart.find(E.To.Value);
        if (It == BlockByStart.end())
          continue;
        size_t Si = It->second;
        for (unsigned R : In[Si])
          if (!Kill[Bi].count(R))
            S.insert(R);
      }
      if (In[Bi] != S) {
        In[Bi] = S;
        Changed = true;
      }
    }
  }
  return In;
}

/// Width of a float argument in `Xr`: 32 when the instruction that first
/// reads it (before any write) uses a single-precision form (`movss`,
/// `cvtss2sd`, `ucomiss`), else 64.
static unsigned floatParamBits(const Function &F, const McTables &T,
                               unsigned Xr, ArrayRef<InsnInfo> Infos) {
  const unsigned G = grp(Xr);
  for (size_t i = 0; i < F.Instrs.size(); ++i) {
    const Instr &Ins = F.Instrs[i];
    const InsnInfo &II = Infos[i];
    bool Reads = false, Writes = false;
    for (const RegUse &U : II.Regs)
      if (grp(U.Reg) == G) {
        Reads |= U.Read && upperLaneMergeSource(Ins.Inst, T) != G;
        Writes |= U.Write;
      }
    if (Reads) {
      const unsigned Op = Ins.Inst.getOpcode();
      return (Op < T.Ops.size() && (T.Ops[Op].Flags2 & McTables::OP2_SS_NOT_SD))
                 ? 32
                 : 64;
    }
    if (Writes)
      break;
  }
  return 64;
}

static size_t entryBlock(const Function &F) {
  for (size_t i = 0; i < F.Blocks.size(); ++i)
    if (F.Blocks[i].Start == F.Start)
      return i;
  return 0;
}

using HomeSpillReads = std::map<Va, std::array<bool, 4>>;

static bool isHomeSpillRead(const HomeSpillReads *Spills, Va Addr,
                            unsigned Reg);
/// Widest read width of `reg` among reads that can still see the
/// parameter value.
static unsigned widestRead(const Function &F, const McTables &T, unsigned Reg,
                           const DenseMap<uint64_t, size_t> &BlockByStart,
                           ArrayRef<InsnInfo> Infos,
                           const HomeSpillReads *Spills = nullptr,
                           bool *Observed = nullptr) {
  if (Observed)
    *Observed = false;
  size_t N = F.Blocks.size();
  std::vector<bool> Valid(N, false), Kills(N, false);
  Valid[entryBlock(F)] = true;
  for (size_t Bi = 0; Bi < N; ++Bi) {
    const BasicBlock &B = F.Blocks[Bi];
    for (size_t i = B.InstrsBegin;
         i < B.InstrsEnd && i < F.Instrs.size() && !Kills[Bi]; ++i)
      Kills[Bi] = anyWrite(Infos[i], Reg);
  }
  bool Changed = true;
  while (Changed) {
    Changed = false;
    for (size_t Bi = 0; Bi < N; ++Bi) {
      if (!Valid[Bi] || Kills[Bi])
        continue;
      for (const Edge &E : F.Blocks[Bi].Edges) {
        auto It = BlockByStart.find(E.To.Value);
        if (It == BlockByStart.end())
          continue;
        size_t Si = It->second;
        if (!Valid[Si]) {
          Valid[Si] = true;
          Changed = true;
        }
      }
    }
  }
  unsigned Bits = 0;
  for (size_t Bi = 0; Bi < N; ++Bi) {
    if (!Valid[Bi])
      continue;
    const BasicBlock &B = F.Blocks[Bi];
    for (size_t i = B.InstrsBegin;
         i < B.InstrsEnd && i < F.Instrs.size(); ++i) {
      const Instr &Ins = F.Instrs[i];
      const InsnInfo &II = Infos[i];
      bool Stop = false;
      for (const RegUse &U : II.Regs) {
        if (grp(U.Reg) != Reg)
          continue;
        if (U.Read && !isHomeSpillRead(Spills, Ins.Addr, U.Reg)) {
          Bits = std::max(Bits, regBits(U.Reg));
          if (Observed)
            *Observed = true;
        }
        if (U.Write)
          Stop = true;
      }
      if (Stop)
        break;
    }
  }
  return std::max(Bits, 8u);
}

/// Widest write width of `reg` among blocks that end in `ret`; falls
/// back to all writes. In rax, a call's result reaching the `ret` and a
/// tail jump (the callee returns through this frame; `jmp [IAT slot]`
/// included) both fill the whole register.
static unsigned widestWrite(const Function &F, const McTables &T,
                            unsigned Reg, ArrayRef<InsnInfo> Infos = {}) {
  const bool Rax = grp(Reg) == grp(X86::RAX);
  const unsigned WantGrp = grp(Reg);
  unsigned Bits = 0;
  for (const BasicBlock &B : F.Blocks) {
    if (Rax && (B.EndKind == BlockEnd::TailCall ||
                B.EndKind == BlockEnd::UnresolvedIndirect)) {
      Bits = 64;
      continue;
    }
    if (B.EndKind != BlockEnd::Return)
      continue;
    for (size_t i = B.InstrsEnd; i-- > B.InstrsBegin && i < F.Instrs.size();) {
      const Instr &Ins = F.Instrs[i];
      if (Ins.Flow == FlowKind::Call) {
        if (Rax)
          Bits = 64;
        break;
      }
      InsnInfo LocalII;
      const InsnInfo &II = i < Infos.size() ? Infos[i] : (LocalII = insnInfo(Ins.Inst, T));
      bool Wrote = false;
      for (const RegUse &U : II.Regs) {
        if (grp(U.Reg) == WantGrp && U.Write) {
          Bits = std::max(Bits, U.Bits ? U.Bits : regBits(U.Reg));
          Wrote = true;
        }
      }
      if (Wrote)
        break;
    }
  }
  if (Bits == 0) {
    bool Calls = false;
    for (size_t i = 0; i < F.Instrs.size(); ++i) {
      const Instr &Ins = F.Instrs[i];
      if (Ins.Flow == FlowKind::Call) {
        Calls = true;
        continue;
      }
      InsnInfo LocalII;
      const InsnInfo &II = i < Infos.size() ? Infos[i] : (LocalII = insnInfo(Ins.Inst, T));
      for (const RegUse &U : II.Regs)
        if (grp(U.Reg) == WantGrp && U.Write)
          Bits = std::max(Bits, U.Bits ? U.Bits : regBits(U.Reg));
    }
    // No ret block writes the register itself: what it holds at ret is a
    // call's result, which fills the whole register. Callers that read
    // less narrow it (callerReadWidth).
    if (Calls && Reg == X86::RAX)
      Bits = 64;
  }
  return std::max(Bits, 8u);
}

/// Stack-arg slots read (frame offsets >= 0x28) and their widest sizes. A
/// slot whose address the body takes (`lea rax, [rsp + 0xc8]` handed to a
/// callee that reads through it, spdlog's `create<file_sink>` forwarding
/// its buffer-size argument by reference) is a parameter too: callers
/// must still store it.
static std::map<int64_t, uint32_t> stackArgs(const Function &F,
                                             const McTables &T,
                                             const FrameModel *Stack,
                                             ArrayRef<InsnInfo> Infos) {
  std::map<int64_t, uint32_t> Args;
  if (!Stack)
    return Args;
  for (size_t i = 0; i < F.Instrs.size(); ++i) {
    const Instr &Ins = F.Instrs[i];
    const InsnInfo &II = Infos[i];
    if (II.Mems.empty())
      continue;
    const unsigned Op = Ins.Inst.getOpcode();
    const bool Lea = Op < T.Ops.size() && (T.Ops[Op].Flags & McTables::OP_LEA);
    for (const MemOp &M : II.Mems) {
      std::optional<int64_t> Off;
      if (Lea && M.Index != 0)
        continue;
      if (M.Base == X86::RSP || M.Base == X86::ESP)
        Off = Stack->rspOff(Ins.Addr, M.Disp);
      else if (M.Base == X86::RBP || M.Base == X86::EBP)
        Off = Stack->rbpOff(M.Disp);
      if (!Off || *Off < 0x28)
        continue;
      if (Lea) {
        Args[*Off] = std::max(Args[*Off], 64u);
        continue;
      }
      // Only reads count as parameters.
      if (!II.MemRead)
        continue;
      Args[*Off] = std::max(Args[*Off], (uint32_t)II.MemBits);
    }
  }
  return Args;
}


struct VarArgsInfo {
  bool Detected = false;
  HomeSpillReads Spills;
};

/// True when a pointer into the entry frame's argument area at entry
/// offsets [Lo, Hi] (the home slots by default) is used as a va_list,
/// rather than merely taking the address of an unrelated stack object.
static bool consumesHomeArea(const Function &F, const McTables &T,
                             const FrameModel &Frame, ArrayRef<InsnInfo> Infos,
                             int64_t Lo = 8, int64_t Hi = 32) {
  SmallSet<unsigned, 8> VaRegs;
  SmallSet<int64_t, 8> VaSlots;
  // A copy of rsp addresses the frame too (clang -O0 stores outgoing
  // arguments through `mov rax, rsp; mov [rax + 0x20], r8`).
  unsigned RspCopy = 0;
  auto IsRsp = [&](unsigned R) {
    return R == X86::RSP || R == X86::ESP || (RspCopy && R == RspCopy);
  };
  for (size_t i = 0; i < F.Instrs.size(); ++i) {
    const Instr &Ins = F.Instrs[i];
    SmallSet<unsigned, 8> NewVaRegs;
    const MCInst &MI = Ins.Inst;
    const unsigned Op = MI.getOpcode();
    const uint16_t Fl = Op < T.Ops.size() ? T.Ops[Op].Flags : 0;
    const InsnInfo &II = Infos[i];

    if ((Fl & McTables::OP_LEA) && MI.getNumOperands() > 0 &&
        MI.getOperand(0).isReg()) {
      for (const MemOp &M : II.Mems) {
        std::optional<int64_t> Off;
        if (M.Index != 0)
          continue;
        if (M.Base == X86::RSP || M.Base == X86::ESP)
          Off = Frame.rspOff(Ins.Addr, M.Disp);
        else if (M.Base == X86::RBP || M.Base == X86::EBP)
          Off = Frame.rbpOff(M.Disp);
        if (Off && *Off >= Lo && *Off <= Hi)
          NewVaRegs.insert(grp(MI.getOperand(0).getReg()));
      }
    }

    for (const MemOp &M : II.Mems) {
      std::optional<int64_t> Off;
      if (M.Index == 0 && IsRsp(M.Base))
        Off = Frame.rspOff(Ins.Addr, M.Disp);
      else if (M.Index == 0 && (M.Base == X86::RBP || M.Base == X86::EBP))
        Off = Frame.rbpOff(M.Disp);

      if (II.MemRead &&
          (VaRegs.count(grp(M.Base)) || VaRegs.count(grp(M.Index))))
        return true;
      if (!Off || II.Mems.size() != 1)
        continue;
      if (II.MemWrite) {
        for (const RegUse &U : II.Regs)
          if (U.Read && VaRegs.count(grp(U.Reg))) {
            VaSlots.insert(*Off);
          }
      }
      if (II.MemRead && VaSlots.count(*Off) && MI.getNumOperands() > 0 &&
          MI.getOperand(0).isReg())
        NewVaRegs.insert(grp(MI.getOperand(0).getReg()));
    }

    if ((Fl & McTables::OP_MOV) && MI.getNumOperands() >= 2 &&
        MI.getOperand(0).isReg() && MI.getOperand(1).isReg() &&
        VaRegs.count(grp(MI.getOperand(1).getReg())))
      NewVaRegs.insert(grp(MI.getOperand(0).getReg()));
    if (Ins.Flow == FlowKind::Call) {
      for (unsigned R : GRP)
        if (VaRegs.count(R))
          return true;
      int64_t StackArg = 0x20 - Frame.deltaAt(Ins.Addr);
      for (unsigned I = 0; I < 32; ++I, StackArg += 8)
        if (VaSlots.count(StackArg))
          return true;
    }
    for (const RegUse &U : II.Regs)
      if (U.Write)
        VaRegs.erase(grp(U.Reg));
    for (unsigned R : NewVaRegs)
      VaRegs.insert(R);
    if ((Fl & McTables::OP_MOV64rr) && MI.getOperand(1).getReg() == X86::RSP)
      RspCopy = MI.getOperand(0).getReg();
    else if (RspCopy && anyWrite(II, RspCopy))
      RspCopy = 0;
  }
  return false;
}

/// Detect Win64 varargs home spills only when the home area is consumed
/// through a va_list pointer.
static VarArgsInfo detectVarArgs(const Function &F, const McTables &T,
                                 const FrameModel *Frame,
                                 ArrayRef<InsnInfo> Infos) {
  VarArgsInfo Info;
  if (!Frame)
    return Info;
  bool Seen[4] = {false, false, false, false};
  // A register holding a home slot's address spills through it (clang -O1:
  // `lea r14, [rsp + 0x88]; mov [r14], r9`, the same pointer va_start uses).
  DenseMap<unsigned, int64_t> SlotRegs;
  for (size_t i = 0; i < F.Instrs.size(); ++i) {
    const Instr &Ins = F.Instrs[i];
    const MCInst &MI = Ins.Inst;
    const InsnInfo &II = Infos[i];
    if (II.MemWrite)
      for (const MemOp &M : II.Mems) {
        if (M.Index != 0)
          continue;
        std::optional<int64_t> Off;
        if (M.Base == X86::RSP || M.Base == X86::ESP)
          Off = Frame->rspOff(Ins.Addr, M.Disp);
        else if (M.Base == X86::RBP || M.Base == X86::EBP)
          Off = Frame->rbpOff(M.Disp);
        else if (auto It = SlotRegs.find(grp(M.Base)); It != SlotRegs.end())
          Off = It->second + M.Disp;
        if (!Off || *Off < 8 || *Off > 32 || (*Off - 8) % 8 != 0)
          continue;
        unsigned K = static_cast<unsigned>((*Off - 8) / 8);
        for (const RegUse &U : II.Regs) {
          if (!U.Read || grp(U.Reg) != GRP[K])
            continue;
          Info.Spills[Ins.Addr][K] = true;
          Seen[K] = true;
        }
      }
    std::optional<int64_t> LeaOff;
    const unsigned Op = MI.getOpcode();
    if (Op < T.Ops.size() && (T.Ops[Op].Flags & McTables::OP_LEA) &&
        MI.getNumOperands() > 0 && MI.getOperand(0).isReg())
      for (const MemOp &M : II.Mems)
        if (M.Index == 0 && (M.Base == X86::RSP || M.Base == X86::ESP))
          LeaOff = Frame->rspOff(Ins.Addr, M.Disp);
    if (!SlotRegs.empty())
      for (const RegUse &U : II.Regs)
        if (U.Write)
          SlotRegs.erase(grp(U.Reg));
    if (LeaOff && *LeaOff >= 8 && *LeaOff <= 32)
      SlotRegs[grp(MI.getOperand(0).getReg())] = *LeaOff;
  }
  // MSVC spills all four registers; clang spills only the variadic ones,
  // a run ending at r9 (`f(a, b, fmt, ...)` spills r9 alone).
  unsigned First = 4;
  while (First > 0 && Seen[First - 1])
    --First;
  bool Suffix = First < 4 && std::none_of(std::begin(Seen),
                                          std::begin(Seen) + First,
                                          [](bool V) { return V; });
  // With four named parameters nothing is spilled: va_start points past
  // the home slots, at the first stack argument (`SetError(e, line, fmt,
  // ...)` in clang -O0 copies fmt to a local).
  bool NoSpill = std::none_of(std::begin(Seen), std::end(Seen),
                              [](bool V) { return V; });
  Info.Detected = Suffix ? consumesHomeArea(F, T, *Frame, Infos)
                         : NoSpill && consumesHomeArea(F, T, *Frame, Infos, 40, 40);
  if (!Info.Detected)
    Info.Spills.clear();
  return Info;
}
static bool isHomeSpillRead(const HomeSpillReads *Spills, Va Addr,
                            unsigned Reg) {
  if (!Spills)
    return false;
  auto It = Spills->find(Addr);
  if (It == Spills->end())
    return false;
  for (unsigned K = 0; K < 4; ++K)
    if (It->second[K] && grp(Reg) == GRP[K])
      return true;
  return false;
}
/// Which of rax / xmm0 the paths to `ret` write last: walk back from each
/// returning block (and up to a few predecessor levels when a block holds
/// no write of either), vote per path. 0 when nothing votes or the votes
/// tie.
static unsigned lastReturnWrite(const Function &F, const McTables &T,
                                const DenseMap<uint64_t, size_t> &IndexOfStart,
                                ArrayRef<InsnInfo> Infos) {
  size_t N = F.Blocks.size();
  std::vector<SmallVector<size_t, 2>> Preds(N);
  for (size_t Bi = 0; Bi < N; ++Bi)
    for (const Edge &E : F.Blocks[Bi].Edges)
      if (auto It = IndexOfStart.find(E.To.Value); It != IndexOfStart.end())
        Preds[It->second].push_back(Bi);
  int Rax = 0, Xmm = 0;
  std::function<void(size_t, unsigned)> Vote = [&](size_t Bi, unsigned Depth) {
    const BasicBlock &B = F.Blocks[Bi];
    for (size_t i = std::min(B.InstrsEnd, F.Instrs.size()); i-- > B.InstrsBegin;) {
      // `vzeroupper` clears the upper ymm halves: the value in xmm0 (or the
      // integer result moved out of it) is what the path computed before.
      const unsigned Op = F.Instrs[i].Inst.getOpcode();
      if (Op < T.Ops.size() && (T.Ops[Op].Flags2 & McTables::OP2_VZEROUPPER))
        continue;
      const InsnInfo &II = Infos[i];
      if (anyWrite(II, X86::RAX)) {
        ++Rax;
        return;
      }
      if (anyWrite(II, X86::XMM0)) {
        ++Xmm;
        return;
      }
    }
    if (Depth == 0)
      return;
    for (size_t P : Preds[Bi])
      Vote(P, Depth - 1);
  };
  for (size_t Bi = 0; Bi < N; ++Bi)
    if (F.Blocks[Bi].EndKind == BlockEnd::Return)
      Vote(Bi, 3);
  if (Rax > Xmm)
    return X86::RAX;
  if (Xmm > Rax)
    return X86::XMM0;
  return 0;
}

/// Is `reg` written on some path to `ret`? (fixpoint over "no write yet on
/// every path"). With `EveryPath`, the stronger question: is it written on
/// every path to `ret`, counting a call (its result) and a tail call (the
/// callee's result) as a write.
static bool mustDefine(const Function &F, const McTables &T,
                       unsigned Reg, bool EveryPath = false,
                       function_ref<bool(const Instr &)> CallWrites = nullptr,
                       const DenseMap<uint64_t, size_t> *PrebuiltIndex = nullptr,
                       ArrayRef<InsnInfo> Infos = {}) {
  size_t N = F.Blocks.size();
  std::vector<bool> Defs(N, false), MustIn(N, false);
  DenseMap<uint64_t, size_t> LocalIndex;
  const DenseMap<uint64_t, size_t> *IndexPtr = PrebuiltIndex;
  if (!IndexPtr) {
    LocalIndex.reserve(N);
    for (size_t Bi = 0; Bi < N; ++Bi)
      LocalIndex.try_emplace(F.Blocks[Bi].Start.Value, Bi);
    IndexPtr = &LocalIndex;
  }
  const DenseMap<uint64_t, size_t> &IndexOfStart = *IndexPtr;
  // A call with no known target leaves its unknown callee's result in rax:
  // a function ending in one (`call [rdx + 0x18]; ret`, a vtable dispatch)
  // returns it when callers read rax.
  const bool IsRax = grp(Reg) == grp(X86::RAX);
  // A function that leaves only through tail jumps returns what its
  // targets leave in rax, as widestWrite counts it (pugixml -Oz `assert(s);
  // return strlen(s)` ends in `jmp strlen`). One with a plain `ret` too
  // keeps the question to its own writes (a destructor that skips
  // `jmp free` for an empty string returns nothing), and a lone `jmp`
  // thunk is the thunk pass's (`operator delete` stays `void`).
  bool TailOnly = false;
  if (IsRax && !EveryPath) {
    for (const Instr &I : F.Instrs)
      TailOnly |= I.Flow != FlowKind::Branch && I.Flow != FlowKind::Trap;
    for (const BasicBlock &B : F.Blocks)
      TailOnly &= B.EndKind != BlockEnd::Return;
  }
  for (size_t Bi = 0; Bi < N; ++Bi) {
    const BasicBlock &B = F.Blocks[Bi];
    if (TailOnly && B.EndKind == BlockEnd::TailCall) {
      Defs[Bi] = true;
      continue;
    }
    for (size_t i = B.InstrsBegin;
         i < B.InstrsEnd && i < F.Instrs.size(); ++i) {
      const Instr &I = F.Instrs[i];
      InsnInfo LocalII;
      const InsnInfo &II = i < Infos.size() ? Infos[i] : (LocalII = insnInfo(I.Inst, T));
      if (anyWrite(II, Reg) ||
          (I.Flow == FlowKind::Call &&
           (EveryPath || (IsRax && !I.HasTarget) ||
            (CallWrites && CallWrites(I))))) {
        Defs[Bi] = true;
        break;
      }
    }
  }
  bool Changed = true;
  while (Changed) {
    Changed = false;
    for (size_t Bi = 0; Bi < N; ++Bi) {
      const BasicBlock &B = F.Blocks[Bi];
      bool Need;
      switch (B.EndKind) {
      case BlockEnd::Return:
        Need = true;
        break;
      case BlockEnd::TailCall:
        Need = !EveryPath;
        break;
      case BlockEnd::Noreturn:
      case BlockEnd::UnresolvedIndirect:
      case BlockEnd::EndOfFunction:
        Need = false;
        break;
      default:
        if (EveryPath) {
          // Undefined on some path: any successor still undefined.
          Need = false;
          for (const Edge &E : B.Edges) {
            auto Succ = IndexOfStart.find(E.To.Value);
            if (Succ != IndexOfStart.end() && MustIn[Succ->second]) {
              Need = true;
              break;
            }
          }
          break;
        }
        Need = !B.Edges.empty();
        for (const Edge &E : B.Edges) {
          auto Succ = IndexOfStart.find(E.To.Value);
          size_t Si = Succ == IndexOfStart.end() ? N : Succ->second;
          if (Si == N || !MustIn[Si]) {
            Need = false;
            break;
          }
        }
      }
      Need = Need && !Defs[Bi];
      if (MustIn[Bi] != Need) {
        MustIn[Bi] = Need;
        Changed = true;
      }
    }
  }
  return !MustIn[entryBlock(F)];
}

/// Direct call sites by callee VA: (caller start, index of the call in its
/// instrs). Unconditional direct jumps to another function start (tail
/// calls) vote too: their register setup is the callee's arguments.
using CallSites =
    DenseMap<uint64_t, SmallVector<std::pair<Va, uint32_t>, 2>>;

static CallSites callSites(const Program &P, FnCache &Fns,
                           ArrayRef<const FuncRecord *> Recs,
                           unsigned Threads) {
  DenseSet<uint64_t> FuncStarts;
  FuncStarts.reserve(Recs.size());
  for (const FuncRecord *Rec : Recs)
    if (Rec->Start.Value != ~0ULL && Rec->Start.Value != ~1ULL)
      FuncStarts.insert(Rec->Start.Value);

  struct SiteRec {
    uint64_t Target;
    Va Caller;
    uint32_t Index;
  };
  constexpr size_t Block = 256;
  const size_t NumChunks =
      Threads <= 1 ? 1 : (Recs.size() + Block - 1) / Block;
  std::vector<std::vector<SiteRec>> Chunks(NumChunks);
  auto scanRange = [&](size_t Lo, size_t Hi, std::vector<SiteRec> &Local) {
    for (size_t Fi = Lo; Fi < Hi; ++Fi) {
      Va Start = Recs[Fi]->Start;
      const Function *G = Fns.get(Start);
      for (size_t I = 0; G && I < G->Instrs.size(); ++I) {
        const Instr &Ins = G->Instrs[I];
        bool IsCall = Ins.Flow == FlowKind::Call;
        bool IsTailJump = Ins.Flow == FlowKind::Branch && Ins.HasTarget &&
                          Ins.Target != Start &&
                          Ins.Target.Value != ~0ULL &&
                          Ins.Target.Value != ~1ULL &&
                          FuncStarts.contains(Ins.Target.Value);
        if (!IsCall && !IsTailJump)
          continue;
        if (Ins.HasTarget && Ins.Target.Value != ~0ULL &&
            Ins.Target.Value != ~1ULL)
          Local.push_back({Ins.Target.Value, Start, static_cast<uint32_t>(I)});
      }
    }
  };
  if (Threads <= 1 || NumChunks <= 1) {
    scanRange(0, Recs.size(), Chunks[0]);
  } else {
    std::atomic<size_t> Next{0};
    auto Worker = [&] {
      for (;;) {
        size_t C = Next.fetch_add(1, std::memory_order_relaxed);
        if (C >= NumChunks)
          break;
        size_t Lo = C * Block;
        size_t Hi = std::min(Recs.size(), Lo + Block);
        scanRange(Lo, Hi, Chunks[C]);
      }
    };
    std::vector<std::thread> Workers;
    Workers.reserve(Threads - 1);
    for (unsigned W = 1; W < Threads; ++W)
      Workers.emplace_back(Worker);
    Worker();
    for (std::thread &W : Workers)
      W.join();
  }
  CallSites Out;
  Out.reserve(Recs.size());
  for (const auto &Chunk : Chunks)
    for (const SiteRec &R : Chunk)
      Out[R.Target].push_back({R.Caller, R.Index});
  return Out;
}

/// Does any caller read `reg` right after a call to `callee`? A caller that
/// returns right after the call (`call f; nop; add rsp, k; ret`) hands the
/// result on: its own callers decide (`char peek() { return at(0); }` at
/// -O0, the char is read two calls up).
static bool callerReads(const CallSites &Sites, FnCache &Fns,
                        const McTables &T, Va Callee, unsigned Reg,
                        unsigned Depth = 0) {
  auto It = Sites.find(Callee.Value);
  if (It == Sites.end())
    return false;
  for (auto [Start, Ii] : It->second) {
    const Function *G = Fns.get(Start);
    if (!G || Ii >= G->Instrs.size())
      continue;
    const BasicBlock *B = G->blockContaining(G->Instrs[Ii].Addr);
    if (!B)
      continue;
    size_t End = std::min(B->InstrsEnd, G->Instrs.size());
    // A tail jump (`strtod`: `xor r8d, r8d; jmp common_strtod_l`) returns
    // the callee's value as its own: its callers decide.
    bool Killed = false, Clobbered = false, LaterCall = false,
         Returned = G->Instrs[Ii].Flow == FlowKind::Branch;
    bool Read = false;
    auto scan = [&](size_t From, size_t To) {
      for (size_t J = From; J < To && !Killed; ++J) {
        const Instr &Nx = G->Instrs[J];
        InsnInfo II = insnInfo(Nx.Inst, T);
        for (const RegUse &U : II.Regs) {
          if (grp(U.Reg) == grp(Reg) && U.Read) {
            Read = true;
            return;
          }
          // An overwriting write kills the call result: a later read
          // observes the new value, not the return (mirrors
          // callerReadWidth). Without this, vector setup code after a
          // scalar call misattributes float returns (c-clang-o2avx main
          // clobbers xmm0 five bytes after calling break_continue).
          if (grp(U.Reg) == grp(Reg) && U.Write)
            Killed = true;
        }
        // A later call clobbers the integer return (rax) but not the
        // vector return (xmm0): gcc -O2 `main` calls `sum_vec_d` then
        // `cmp_vec` before `cvttsd2si r10d, xmm0` consumes the double.
        if (Nx.Flow == FlowKind::Call && grp(Reg) != grp(X86::XMM0)) {
          Clobbered = true;
          return;
        }
        if (Nx.Flow == FlowKind::Call) {
          LaterCall = true;
          continue;
        }
        if (Nx.Flow == FlowKind::Return)
          Returned = true;
      }
    };
    scan(std::min<size_t>(Ii + 1, End), End);
    // A `jmp` to a shared epilogue (`call check; jmp L; ... L: add rsp,
    // 0x38; ret`, fmt's `is_printable`) still returns the result.
    const BasicBlock *Cur = B;
    for (unsigned Hop = 0; Hop < 4 && !Read && !Returned && !Killed &&
                           !Clobbered &&
                           G->Instrs[Ii].Flow == FlowKind::Call;
         ++Hop) {
      const Instr &Last =
          G->Instrs[std::min(Cur->InstrsEnd, G->Instrs.size()) - 1];
      if (Last.Flow != FlowKind::Branch || !Last.HasTarget)
        break;
      const BasicBlock *S = G->blockContaining(Last.Target);
      if (!S || S->Start != Last.Target || S == B || S == Cur)
        break;
      scan(S->InstrsBegin, std::min(S->InstrsEnd, G->Instrs.size()));
      Cur = S;
    }
    if (Read)
      return true;
    // Past a later call, the xmm0 the caller returns is that call's result
    // (slint's `layout_info` derefs its item tree, then returns what `call
    // rax` leaves): its own callers' reads say nothing about this callee.
    if (Returned && !Killed && !Clobbered && !LaterCall && Depth < 4 &&
        Start != Callee && callerReads(Sites, Fns, T, Start, Reg, Depth + 1))
      return true;
    // A float result can be read past a branch (`cmp rdi, 0x88; jne`, then
    // `ucomisd xmm0, xmm6`): follow the call's block into the successors
    // until something writes the register. Past another call, xmm0 may be
    // that call's result (rust-o0 reads a float two calls later), so the
    // walk only runs when this call is the last one and stops at calls.
    if (grp(Reg) == grp(X86::XMM0) && !Killed && !Returned && !LaterCall &&
        G->Instrs[Ii].Flow == FlowKind::Call) {
      SmallVector<const BasicBlock *, 8> Work;
      SmallPtrSet<const BasicBlock *, 16> Seen{B};
      auto push = [&](const BasicBlock &From) {
        for (const Edge &E : From.Edges) {
          if (E.Kind == EdgeKind::TailCall)
            continue;
          const BasicBlock *S = G->blockContaining(E.To);
          if (S && S->Start == E.To && Seen.insert(S).second)
            Work.push_back(S);
        }
      };
      push(*B);
      while (!Work.empty() && Seen.size() <= 16) {
        const BasicBlock *S = Work.pop_back_val();
        bool Stop = false;
        size_t SEnd = std::min(S->InstrsEnd, G->Instrs.size());
        for (size_t J = S->InstrsBegin; J < SEnd && !Stop; ++J) {
          InsnInfo II = insnInfo(G->Instrs[J].Inst, T);
          for (const RegUse &U : II.Regs) {
            if (grp(U.Reg) != grp(Reg))
              continue;
            if (U.Read)
              return true;
            if (U.Write)
              Stop = true;
          }
          if (G->Instrs[J].Flow == FlowKind::Return ||
              G->Instrs[J].Flow == FlowKind::Call)
            Stop = true;
        }
        if (!Stop)
          push(*S);
      }
    }
  }
  return false;
}

/// Widest width at which any caller reads `reg` right after calling
/// `callee` (bits). 0 = no observed read.
static unsigned callerReadWidth(const CallSites &Sites, FnCache &Fns,
                                const McTables &T, Va Callee,
                                unsigned Reg) {
  unsigned Bits = 0;
  auto It = Sites.find(Callee.Value);
  if (It == Sites.end())
    return 0;
  for (auto [Start, Ii] : It->second) {
    const Function *G = Fns.get(Start);
    if (!G || Ii >= G->Instrs.size())
      continue;
    const BasicBlock *B = G->blockContaining(G->Instrs[Ii].Addr);
    if (!B)
      continue;
    size_t End = std::min(B->InstrsEnd, G->Instrs.size());
    bool Stop = false;
    for (size_t J = std::min<size_t>(Ii + 1, End); J < End && !Stop; ++J) {
      const Instr &Nx = G->Instrs[J];
      InsnInfo II = insnInfo(Nx.Inst, T);
      for (const RegUse &U : II.Regs) {
        if (grp(U.Reg) == grp(Reg) && U.Read) {
          Bits = std::max(Bits, regBits(U.Reg));
          Stop = true;
        }
        if (grp(U.Reg) == grp(Reg) && U.Write)
          Stop = true;
      }
      // Same as callerReads: calls clobber rax, not xmm0.
      if (Nx.Flow == FlowKind::Call && grp(Reg) != grp(X86::XMM0))
        break;
      if (Nx.Flow == FlowKind::Call)
        continue;
    }
  }
  return Bits;
}

/// Parameters seen written (rcx..r9 prefix) before a call site.
static unsigned callsiteArgs(const Function &G, const McTables &T,
                             Va CallIp) {
  const BasicBlock *B = G.blockContaining(CallIp);
  if (!B)
    return 0;
  bool Written[4] = {false, false, false, false};
  size_t End = std::min(B->InstrsEnd, G.Instrs.size());
  for (size_t i = B->InstrsBegin; i < End; ++i) {
    const Instr &Ins = G.Instrs[i];
    if (Ins.Addr == CallIp)
      break;
    if (Ins.Flow == FlowKind::Call) {
      Written[0] = Written[1] = Written[2] = Written[3] = false;
      continue;
    }
    InsnInfo II = insnInfo(Ins.Inst, T);
    for (const RegUse &U : II.Regs) {
      unsigned R = grp(U.Reg);
      for (int K = 0; K < 4; ++K)
        if (GRP[K] == R && U.Write)
          Written[K] = true;
    }
  }
  unsigned N = 0;
  while (N < 4 && Written[N])
    ++N;
  return N;
}

/// Argument registers (rcx..r9 prefix) that hold a set value on every path
/// into an indirect call: written since the last call on that path, or, with
/// no call since entry, still the function's own argument. A register reload
/// in a predecessor block (`mov rdx, [rdi + 0x28]` after each `call r8`)
/// counts on its path only, so the block of the call alone undercounts.
static unsigned definedCallArgs(const Function &G, const McTables &T,
                                Va CallIp) {
  const BasicBlock *B = G.blockContaining(CallIp);
  if (!B)
    return 0;
  const size_t N = G.Blocks.size();
  DenseMap<uint64_t, size_t> IndexOf;
  for (size_t Bi = 0; Bi < N; ++Bi)
    IndexOf.try_emplace(G.Blocks[Bi].Start.Value, Bi);
  // Per block: the state at its end of each register (0 = killed by a call,
  // 1 = written, 2 = untouched since the block's start).
  auto Out = [&](size_t Bi, size_t Stop, uint8_t R[4]) {
    for (int K = 0; K < 4; ++K)
      R[K] = 2;
    const BasicBlock &BB = G.Blocks[Bi];
    size_t End = std::min({BB.InstrsEnd, G.Instrs.size(), Stop});
    for (size_t i = BB.InstrsBegin; i < End; ++i) {
      const Instr &Ins = G.Instrs[i];
      if (Ins.Flow == FlowKind::Call) {
        for (int K = 0; K < 4; ++K)
          R[K] = 0;
        continue;
      }
      for (const RegUse &U : insnInfo(Ins.Inst, T).Regs)
        for (int K = 0; K < 4; ++K)
          if (U.Write && grp(U.Reg) == GRP[K])
            R[K] = 1;
    }
  };
  // Predecessors, from the successor edges.
  std::vector<SmallVector<size_t, 2>> Preds(N);
  for (size_t Bi = 0; Bi < N; ++Bi)
    for (const Edge &E : G.Blocks[Bi].Edges)
      if (auto It = IndexOf.find(E.To.Value); It != IndexOf.end())
        Preds[It->second].push_back(Bi);
  size_t CallBlock = IndexOf.lookup(B->Start.Value);
  size_t CallIndex = 0;
  for (size_t i = B->InstrsBegin; i < std::min(B->InstrsEnd, G.Instrs.size()); ++i)
    if (G.Instrs[i].Addr == CallIp)
      CallIndex = i;
  // Defined[b][k]: register k is set on every path from entry to b's end.
  std::vector<std::array<uint8_t, 4>> Local(N);
  for (size_t Bi = 0; Bi < N; ++Bi) {
    uint8_t R[4];
    Out(Bi, SIZE_MAX, R);
    std::copy(R, R + 4, Local[Bi].begin());
  }
  const size_t Entry = IndexOf.lookup(G.Start.Value);
  std::vector<std::array<bool, 4>> Def(N, {true, true, true, true});
  for (bool Changed = true; Changed;) {
    Changed = false;
    for (size_t Bi = 0; Bi < N; ++Bi) {
      std::array<bool, 4> In{true, true, true, true};
      if (Bi == Entry || Preds[Bi].empty())
        In = {true, true, true, true};
      else
        for (size_t P : Preds[Bi])
          for (int K = 0; K < 4; ++K)
            In[K] = In[K] && Def[P][K];
      std::array<bool, 4> O;
      for (int K = 0; K < 4; ++K)
        O[K] = Local[Bi][K] == 1 || (Local[Bi][K] == 2 && In[K]);
      if (O != Def[Bi]) {
        Def[Bi] = O;
        Changed = true;
      }
    }
  }
  std::array<bool, 4> In{true, true, true, true};
  if (CallBlock != Entry && !Preds[CallBlock].empty())
    for (size_t P : Preds[CallBlock])
      for (int K = 0; K < 4; ++K)
        In[K] = In[K] && Def[P][K];
  uint8_t R[4];
  Out(CallBlock, CallIndex, R);
  unsigned Count = 0;
  while (Count < 4 && (R[Count] == 1 || (R[Count] == 2 && In[Count])))
    ++Count;
  return Count;
}

/// Stack arguments seen stored before a call site: the outgoing slots
/// `[rsp + 0x20 + 8k]` written in the call's block since the previous
/// call, directly or through a copy of rsp (clang -O0: `mov rax, rsp;
/// mov [rax + 0x20], edx`). A slot the caller reads back before the call is
/// one of its locals (clang -O0 places them right above the home area when
/// no callee takes stack arguments), and arguments fill the slots from the
/// first one up. Returns the number of leading slots written.
static unsigned callsiteStackArgs(const Function &G, const McTables &T,
                                  Va CallIp) {
  const BasicBlock *B = G.blockContaining(CallIp);
  if (!B)
    return 0;
  uint32_t Written = 0;
  unsigned RspCopy = 0;
  auto SlotOf = [&](const MemOp &M) -> int {
    if ((M.Base == X86::RSP || (RspCopy && M.Base == RspCopy)) &&
        M.Index == 0 && M.Disp >= 0x20 && M.Disp < 0x20 + 8 * 16 &&
        M.Disp % 8 == 0)
      return int((M.Disp - 0x20) / 8);
    return -1;
  };
  size_t End = std::min(B->InstrsEnd, G.Instrs.size());
  for (size_t i = B->InstrsBegin; i < End; ++i) {
    const Instr &Ins = G.Instrs[i];
    if (Ins.Addr == CallIp)
      break;
    if (Ins.Flow == FlowKind::Call) {
      Written = 0;
      RspCopy = 0;
      continue;
    }
    InsnInfo II = insnInfo(Ins.Inst, T);
    for (const MemOp &M : II.Mems)
      if (int K = SlotOf(M); K >= 0) {
        if (II.MemWrite)
          Written |= 1u << K;
        else
          Written &= ~(1u << K);
      }
    const MCInst &MI = Ins.Inst;
    if (T.MII->getName(MI.getOpcode()) == "MOV64rr" &&
        MI.getOperand(1).getReg() == X86::RSP)
      RspCopy = MI.getOperand(0).getReg();
    else if (RspCopy && anyWrite(II, RspCopy))
      RspCopy = 0;
  }
  unsigned Count = 0;
  while (Count < 16 && (Written >> Count & 1))
    ++Count;
  return Count;
}

/// The bare symbol imported through IAT slot `Slot` ("memcpy" for
/// "VCRUNTIME140.dll!memcpy"); empty when unknown or imported by ordinal.
static StringRef importSymbol(const Program &P, Va Slot) {
  if (!P.Externs)
    return {};
  auto It = P.Externs->find(Slot);
  if (It == P.Externs->end())
    return {};
  StringRef Sym = It->second.Name;
  if (auto [Dll, Bare] = Sym.split('!'); !Bare.empty())
    Sym = Bare;
  return Sym.split('#').first;
}

/// `Signatures::ArgCopies` of one function: a call anywhere in it that
/// reaches `memcpy`, `memmove` or `memset` (through the IAT or an import
/// thunk) with a constant length in r8 and a register parameter's incoming
/// value as its destination or source. The entry block follows each
/// parameter through register copies and frame spills, past a stack probe.
/// A spill slot keeps its parameter in every later block when no other
/// instruction writes it or takes its address and its base register is not
/// rewritten: rustc -O0 reloads the argument there after a call or an enum
/// branch (`Handle::spawn`'s `test [rcx], 1; je`, then a 0x4a8-byte
/// future copy on each arm).
static std::vector<std::pair<unsigned, uint64_t>>
argCopies(const Program &P, const Function &F, const Signature &Sig,
          const std::map<Va, Va> &Thunks, const McTables &T) {
  std::vector<std::pair<unsigned, uint64_t>> Out;
  // Register group -> the argument slot it holds, or a constant.
  DenseMap<unsigned, unsigned> Arg, Params;
  DenseMap<unsigned, int64_t> Const;
  // `[base + disp]` -> the argument slot spilled there.
  std::map<std::pair<unsigned, int64_t>, unsigned> Spill;
  for (const Param &P_ : Sig.Params)
    if (!P_.Float && P_.Loc.Tag == ParamLoc::Kind::Reg)
      if (unsigned K = argSlot(P_); K < 4)
        Params[GRP[K]] = K;
  auto EntryB = llvm::find_if(F.Blocks, [&](const BasicBlock &B) {
    return B.InstrsBegin < F.Instrs.size() && F.Instrs[B.InstrsBegin].Addr == F.Start;
  });
  if (Params.empty() || EntryB == F.Blocks.end())
    return Out;
  auto dropSpills = [&](auto Pred) {
    for (auto It = Spill.begin(); It != Spill.end();)
      It = Pred(It->first) ? Spill.erase(It) : std::next(It);
  };
  auto overlaps = [](const std::pair<unsigned, int64_t> &S, const MemOp &M, int64_t Bytes) {
    return S.first == grp(M.Base) &&
           (M.Index || (S.second < M.Disp + Bytes && M.Disp < S.second + 8));
  };
  auto end = [&](const BasicBlock &B) { return std::min(B.InstrsEnd, F.Instrs.size()); };
  // One instruction of a block; `Entry` records parameter spills.
  auto step = [&](size_t I, bool Entry) {
    const Instr &Ins = F.Instrs[I];
    const MCInst &MI = Ins.Inst;
    if (Ins.Flow == FlowKind::Call) {
      StringRef R;
      if (Ins.HasTarget) {
        if (auto Thunk = Thunks.find(Ins.Target); Thunk != Thunks.end())
          R = importSymbol(P, Thunk->second);
      } else if (Ins.HasMemTarget) {
        R = importSymbol(P, Ins.MemTarget);
      }
      auto Len = Const.find(X86::R8);
      if ((R == "memcpy" || R == "memmove" || R == "memset") && Len != Const.end() &&
          Len->second > 0 && Len->second <= (int64_t(1) << 20)) {
        auto add = [&](unsigned Reg) {
          auto A = Arg.find(Reg);
          if (A != Arg.end() && !llvm::is_contained(Out, std::pair{A->second, uint64_t(Len->second)}))
            Out.push_back({A->second, uint64_t(Len->second)});
        };
        add(X86::RCX);
        if (R != "memset")
          add(X86::RDX);
      }
      // Win64 volatile registers; the stack probe changes only rax.
      const bool Probe = Ins.HasTarget && probeCall(F, I, T);
      for (unsigned G : {X86::RAX, X86::RCX, X86::RDX, X86::R8, X86::R9, X86::R10, X86::R11})
        if (!Probe || G == X86::RAX) {
          Arg.erase(G);
          Const.erase(G);
        }
      return;
    }
    const InsnInfo II = insnInfo(MI, T);
    // A memory write ends what the frame slots it overlaps held.
    if (Entry && II.MemWrite)
      for (const MemOp &M : II.Mems)
        dropSpills([&](const auto &S) { return overlaps(S, M, std::max(1u, II.MemBits / 8)); });
    StringRef Name = T.MII->getName(MI.getOpcode());
    unsigned Dst = 0;
    std::optional<unsigned> NewArg;
    std::optional<int64_t> NewConst;
    // The spill slot a parameter is stored to, and that parameter's slot.
    std::optional<std::pair<std::pair<unsigned, int64_t>, unsigned>> NewSpill;
    if (Name == "MOV64rr" || Name == "MOV64rr_REV") {
      Dst = grp(MI.getOperand(0).getReg());
      const unsigned Src = grp(MI.getOperand(1).getReg());
      if (auto A = Arg.find(Src); A != Arg.end())
        NewArg = A->second;
      if (auto C = Const.find(Src); C != Const.end())
        NewConst = C->second;
    } else if (Name == "MOV32ri" || Name == "MOV64ri32" || Name == "MOV64ri") {
      Dst = grp(MI.getOperand(0).getReg());
      if (std::optional<int64_t> Imm = lastImm(MI, T))
        NewConst = Name == "MOV32ri" ? int64_t(uint32_t(*Imm)) : *Imm;
    } else if (Name == "MOV64rm" && II.Mems.size() == 1 && !II.Mems[0].Index) {
      Dst = grp(MI.getOperand(0).getReg());
      if (auto S = Spill.find({grp(II.Mems[0].Base), II.Mems[0].Disp}); S != Spill.end())
        NewArg = S->second;
    } else if (Entry && Name == "MOV64mr" && II.Mems.size() == 1 && !II.Mems[0].Index) {
      if (auto A = Arg.find(grp(MI.getOperand(X86::AddrNumOperands).getReg()));
          A != Arg.end())
        NewSpill = {{grp(II.Mems[0].Base), II.Mems[0].Disp}, A->second};
    }
    // A written register loses its value and the spills addressed through it.
    for (const RegUse &U : II.Regs)
      if (U.Write) {
        const unsigned G = grp(U.Reg);
        Arg.erase(G);
        Const.erase(G);
        if (Entry)
          dropSpills([&](const auto &S) { return S.first == G; });
      }
    if (NewArg)
      Arg[Dst] = *NewArg;
    if (NewConst)
      Const[Dst] = *NewConst;
    if (NewSpill)
      Spill[NewSpill->first] = NewSpill->second;
  };
  Arg = Params;
  for (size_t I = EntryB->InstrsBegin; I < end(*EntryB); ++I)
    step(I, true);
  // Later blocks keep a spill no instruction outside the entry block
  // writes or rebases and none addresses (`lea rcx, [rbp + 0x10]`). An
  // epilogue (`add rsp, 0x9c8; pop rbp; ret`) rebases nothing that runs.
  for (const BasicBlock &B : F.Blocks) {
    const bool IsEntry = &B == &*EntryB;
    const bool Exit = end(B) > B.InstrsBegin && F.Instrs[end(B) - 1].Flow == FlowKind::Return;
    for (size_t I = B.InstrsBegin; I < end(B) && !Spill.empty(); ++I) {
      const Instr &Ins = F.Instrs[I];
      const MCInst &MI = Ins.Inst;
      if (T.MII->getName(MI.getOpcode()).starts_with("LEA") && MI.getNumOperands() > 4 &&
          MI.getOperand(1).isReg() && MI.getOperand(4).isImm()) {
        const unsigned Base = grp(MI.getOperand(1).getReg());
        const int64_t Disp = MI.getOperand(4).getImm();
        dropSpills([&](const auto &S) { return S.first == Base && S.second == Disp; });
      }
      if (IsEntry)
        continue;
      const InsnInfo II = insnInfo(MI, T);
      if (II.MemWrite)
        for (const MemOp &M : II.Mems)
          dropSpills([&](const auto &S) { return overlaps(S, M, std::max(1u, II.MemBits / 8)); });
      // A call moves rsp and restores it.
      if (!Exit)
        for (const RegUse &U : II.Regs)
          if (U.Write && !(Ins.Flow == FlowKind::Call && grp(U.Reg) == X86::RSP)) {
            const unsigned G = grp(U.Reg);
            dropSpills([&](const auto &S) { return S.first == G; });
          }
    }
  }
  for (const BasicBlock &B : F.Blocks) {
    if (&B == &*EntryB)
      continue;
    Arg.clear();
    Const.clear();
    for (size_t I = B.InstrsBegin; I < end(B); ++I)
      step(I, false);
  }
  return Out;
}

} // end anonymous namespace

//==--------------------------------------------------------------------==//
// analyze — all functions + externs
//==--------------------------------------------------------------------==//

Signatures analyzeSignatures(const Program &P, const Disasm &Dis,
                             const MaterializedFnCallback &OnMaterialized) {
  const McTables &T = McTables::get();
  std::vector<const FuncRecord *> Recs;
  Recs.reserve(P.Functions.size());
  for (const auto &[Start, Rec] : P.Functions)
    Recs.push_back(&Rec);
  const unsigned Threads = sigThreadCount(Recs.size());

  FnCache Fns{P, Dis};
  Fns.prebuild(Recs, Threads);
  CallSites Sites = callSites(P, Fns, Recs, Threads);

  Signatures Out;
  static const unsigned Watched[8] = {X86::RCX,  X86::RDX,  X86::R8,
                                      X86::R9,   X86::XMM0, X86::XMM1,
                                      X86::XMM2, X86::XMM3};
  // Argument registers each body reads before writing: a parameter the
  // function itself consumes, as opposed to one inferred from its callers.
  std::map<Va, RegSet> BodyReads;

  struct PerFnOut {
    bool Valid = false;
    Va Start;
    RegSet EntryLive;
    Signature Sig;
  };
  std::vector<PerFnOut> Initial(Recs.size());
  parallelFor(Recs.size(), Threads, [&](size_t Idx) {
    Va Start = Recs[Idx]->Start;
    const Function *Fp = Fns.get(Start);
    if (!Fp)
      return;
    const Function &F = *Fp;
    DenseMap<uint64_t, size_t> BlockByStart;
    BlockByStart.reserve(F.Blocks.size());
    for (size_t Bi = 0; Bi < F.Blocks.size(); ++Bi) {
      uint64_t K = F.Blocks[Bi].Start.Value;
      if (K != ~0ULL && K != ~1ULL)
        BlockByStart.try_emplace(K, Bi);
    }
    SmallVector<InsnInfo, 64> Infos;
    Infos.reserve(F.Instrs.size());
    for (const Instr &Ins : F.Instrs)
      Infos.push_back(insnInfo(Ins.Inst, T));

    std::optional<FrameModel> Frame = frameModel(P, F, T, BlockByStart, Infos);

    std::vector<RegSet> Gen, Kill;
    blockGenKill(F, T, Watched, Gen, Kill, Infos);
    std::vector<RegSet> Live = liveIn(F, Gen, Kill, BlockByStart);
    RegSet EntryLive;
    if (!Live.empty())
      EntryLive = Live[entryBlock(F)];

    VarArgsInfo VarArgs =
        detectVarArgs(F, T, Frame ? &*Frame : nullptr, Infos);
    Signature Sig;
    Sig.VarArgs = VarArgs.Detected;
    // Win64 passes arguments by position: the K-th one in GRP[K]/XRP[K],
    // the fifth on at [rsp+0x28]. A parameter the body never reads still
    // holds its position, so the signature keeps every slot below the last
    // one read; dropping it would shift the later arguments down a slot.
    std::optional<Param> ByPosition[4];
    for (int K = 0; K < 4; ++K) {
      unsigned R = GRP[K], Xr = XRP[K];
      bool IntLive = EntryLive.count(R);
      bool XmmLive = EntryLive.count(Xr);
      unsigned ReadBits = 0;
      bool HasSemanticRead = false;
      if (IntLive)
        ReadBits = widestRead(F, T, R, BlockByStart, Infos,
                              VarArgs.Detected ? &VarArgs.Spills : nullptr,
                              &HasSemanticRead);
      // A variadic function spills rdx/r8/r9 to their home slots and reads
      // its arguments back through a va_list over them: those spills carry
      // the caller's arguments, so the registers stay full-width parameters.
      if (VarArgs.Detected && IntLive && !HasSemanticRead)
        ReadBits = 64;
      if (XmmLive && !IntLive) {
        Param P_;
        P_.Loc = ParamLoc::reg(Xr);
        P_.Bits = floatParamBits(F, T, Xr, Infos);
        P_.Float = true;
        ByPosition[K] = P_;
      } else if (IntLive) {
        Param P_;
        P_.Loc = ParamLoc::reg(R);
        P_.Bits = ReadBits;
        ByPosition[K] = P_;
      }
    }
    auto StackParams = stackArgs(F, T, Frame ? &*Frame : nullptr, Infos);
    int Last = StackParams.empty() ? -1 : 3;
    for (int K = 0; K < 4; ++K)
      if (ByPosition[K])
        Last = std::max(Last, K);
    for (int K = 0; K <= Last; ++K) {
      if (!ByPosition[K]) {
        Param P_;
        P_.Loc = ParamLoc::reg(GRP[K]);
        P_.Bits = 64;
        ByPosition[K] = P_;
      }
      Sig.Params.push_back(*ByPosition[K]);
    }
    // A 16-byte read (`movaps xmm6, [rsp + 0xa0]` forwarding a locale and a
    // va_list together) covers two argument slots: Win64 passes each
    // argument in its own 8-byte slot.
    std::map<int64_t, unsigned> Slots;
    for (auto &[Off, Bits] : StackParams) {
      if (Bits <= 64) {
        unsigned &B = Slots[Off];
        B = std::max(B, Bits);
        continue;
      }
      for (unsigned K = 0; K < Bits / 64; ++K)
        Slots[Off + 8 * K] = 64;
    }
    for (auto &[Off, Bits] : Slots) {
      Param P_;
      P_.Loc = ParamLoc::stack(Off);
      P_.Bits = Bits;
      Sig.Params.push_back(P_);
    }

    // DLL exports have external callers: must-define alone suffices.
    // The same holds for any function with no in-module callers at all
    // (library API reached from outside the image, e.g. qoi_encode /
    // qoi_decode): an extra return is harmless (nothing reads it),
    // while a missing one is wrong code. A void function leaves rax
    // unwritten on some path to ret, so must-define still gates.
    bool Exported = P.Exports.count(F.Start) != 0;
    auto NoCallers = Sites.find(F.Start.Value) == Sites.end();
    bool MustDefRax =
        mustDefine(F, T, X86::RAX, false, nullptr, &BlockByStart, Infos);
    bool RaxRet = MustDefRax &&
                  (Exported || NoCallers ||
                   callerReads(Sites, Fns, T, F.Start, X86::RAX));
    // A float return needs xmm0 written on every path: vector code leaves
    // xmm0 dirty on the paths that compute an integer result in eax
    // (c-clang-o2 sum: SSE reduction, `movd eax, xmm0`, early `xor eax,
    // eax; ret` with xmm0 untouched). An xmm0 parameter is already a value
    // on entry, so a path that returns it unchanged still counts.
    bool XmmDefined =
        EntryLive.count(XRP[0])
            ? mustDefine(F, T, X86::XMM0, false, nullptr, &BlockByStart, Infos)
            : mustDefine(F, T, X86::XMM0, /*EveryPath=*/true, nullptr,
                         &BlockByStart, Infos);
    // With no call site to ask (reached by a tail jump or from outside),
    // the register the return paths write last decides (`common_strtod`
    // ends in `movsd xmm0, [rsp + 0x60]; ret`).
    unsigned CachedLastRet = ~0u;
    auto getLastRet = [&]() -> unsigned {
      if (CachedLastRet == ~0u)
        CachedLastRet = lastReturnWrite(F, T, BlockByStart, Infos);
      return CachedLastRet;
    };
    bool XmmRet = XmmDefined &&
                  (callerReads(Sites, Fns, T, F.Start, X86::XMM0) ||
                   ((Exported || NoCallers) && getLastRet() == X86::XMM0));
    bool WritesXmm0 = false;
    if (XmmRet) {
      const unsigned Xmm0Grp = grp(X86::XMM0);
      for (size_t i = 0; i < F.Instrs.size() && !WritesXmm0; ++i)
        if (F.Instrs[i].Flow != FlowKind::Call)
          for (const RegUse &U : Infos[i].Regs)
            if (U.Write && grp(U.Reg) == Xmm0Grp) {
              WritesXmm0 = true;
              break;
            }
      // With callers reading both, such a body says nothing for xmm0: rax
      // decides (pugixml -Oz `assert(s); return strlen(s)` ends in `jmp
      // strlen`, and a caller passes rax on as an argument).
      if (RaxRet && (!WritesXmm0 || getLastRet() == X86::RAX))
        XmmRet = false;
    }
    if (XmmRet) {
      Sig.HasRet = true;
      Sig.Ret.Float = true;
      // Passing a callee's value through (pugixml's `get_value_double` is
      // `return strtod(s, 0)`): the width is what its callers read
      // (`movsd` = 64), a double when none says.
      unsigned W = widestWrite(F, T, X86::XMM0, Infos);
      if (!WritesXmm0) {
        unsigned C = callerReadWidth(Sites, Fns, T, F.Start, X86::XMM0);
        W = C ? C : 64;
      }
      Sig.Ret.Bits = std::clamp(W, 32u, 128u);
    } else if (RaxRet) {
      unsigned W = widestWrite(F, T, X86::RAX, Infos);
      unsigned C = callerReadWidth(Sites, Fns, T, F.Start, X86::RAX);
      unsigned RaxRetBits = (C > 0 && C < W) ? C : W;
      // widestWrite sees only the ret blocks' own writes: a bare `ret`
      // after a 64-bit load elsewhere leaves just the `xor eax, eax` path
      // (pugixml -Oz `first_element`, read with `test rax, rax`). A 32-bit
      // write zero-extends, so a 64-bit read by the callers is exact.
      if (W == 32 && C == 64)
        RaxRetBits = 64;
      // With no observed caller width (export or callerless API), keep
      // the full 64-bit register: the safe direction for pointers and
      // longs, and harmless for i32 values (low bits identical).
      if ((Exported || NoCallers) && C == 0)
        RaxRetBits = 64;
      Sig.HasRet = true;
      Sig.Ret.Bits = std::clamp(RaxRetBits, 8u, 64u);
    } else if (!F.IsNoreturn && MustDefRax) {
      unsigned W = widestWrite(F, T, X86::RAX, Infos);
      if (W >= 32) {
        // No caller reads the result (the only callers ignore it), but the
        // function computes a full 32/64-bit value into the return register
        // on every path to ret (cpp-clang-o2 `sum_vec`: vector reduction
        // plus scalar tail into eax). Returning it is semantics-preserving
        // (nothing reads it today) while `ret void` drops a real result
        // for differential calls, so keep the return.
        Sig.HasRet = true;
        Sig.Ret.Bits = std::clamp(W, 32u, 64u);
      }
    }
    // A function that never returns has no ret.
    if (F.IsNoreturn)
      Sig.HasRet = false;
    Sig.Noreturn = F.IsNoreturn;
    Sig.SigSource = Signature::Source::Inferred;
    Initial[Idx] = {true, Start, std::move(EntryLive), std::move(Sig)};
  });
  for (PerFnOut &Item : Initial) {
    if (!Item.Valid)
      continue;
    BodyReads[Item.Start] = std::move(Item.EntryLive);
    Out.Funcs[Item.Start] = std::move(Item.Sig);
  }

// A direct tail jump forwards ABI argument registers the function leaves
// untouched. Propagate target signatures through chains of simple thunks.
// Pre-classify straight-line thunk/wrapper candidates once so the fixpoint
// does not rescan all non-thunk functions on every round.
{
  struct ThunkCand {
    Va Start;
    Signature *Sig = nullptr;
    const Function *F = nullptr;
    Va TargetVa;
    bool IsWrapCall = false;
    bool IsFallInto = false;
    bool ChunkChain = false;
  };
  std::vector<ThunkCand> Thunks;
  Thunks.reserve(Out.Funcs.size() / 8);
  for (auto &[Start, Sig] : Out.Funcs) {
    const Function *F = Fns.get(Start);
    if (!F || F->Instrs.empty())
      continue;
    const Instr *TailJump = nullptr;
    const Instr *WrapCall = nullptr;
    std::optional<Va> FallInto;
    bool ChunkChain = false;
    const Instr &Last = F->Instrs.back();
    bool Straight = true;
    for (size_t I = 0; I + 1 < F->Instrs.size(); ++I) {
      const Instr &Ins = F->Instrs[I];
      if (Ins.Flow == FlowKind::Branch && Ins.HasTarget &&
          Ins.Target == F->Instrs[I + 1].Addr) {
        ChunkChain = true;
        continue;
      }
      if (Ins.Flow != FlowKind::None && Ins.Flow != FlowKind::Call) {
        Straight = false;
        break;
      }
    }
    if (!Straight)
      continue;
    if (Last.Flow == FlowKind::Branch && Last.HasTarget &&
        Last.Target != Start) {
      TailJump = &Last;
    } else if (Last.Flow == FlowKind::None &&
               llvm::any_of(F->Blocks, [&](const BasicBlock &B) {
                 return llvm::any_of(B.Edges, [&](const Edge &E) {
                   return E.Kind == EdgeKind::TailCall &&
                          E.To == Last.nextVa();
                 });
               })) {
      FallInto = Last.nextVa();
    } else {
      const Instr *LastCall = nullptr;
      for (const Instr &Ins : F->Instrs)
        if (Ins.Flow == FlowKind::Call && Ins.HasTarget &&
            Ins.Target != Start)
          LastCall = &Ins;
      if (LastCall &&
          Out.Funcs.find(LastCall->Target) != Out.Funcs.end()) {
        bool Clobbered = false;
        bool PastCall = false;
        for (const Instr &Ins : F->Instrs) {
          if (Ins.Addr == LastCall->Addr) {
            PastCall = true;
            continue;
          }
          if (!PastCall)
            continue;
          InsnInfo II = insnInfo(Ins.Inst, T);
          for (const RegUse &U : II.Regs)
            if (U.Write &&
                (grp(U.Reg) == grp(X86::RAX) ||
                 grp(U.Reg) == grp(X86::XMM0)))
              Clobbered = true;
        }
        if (!Clobbered)
          WrapCall = LastCall;
      }
    }
    if (!TailJump && !WrapCall && !FallInto)
      continue;
    Va TargetVa = TailJump  ? TailJump->Target
                  : FallInto ? *FallInto
                             : WrapCall->Target;
    if (Out.Funcs.find(TargetVa) == Out.Funcs.end())
      continue;
    Thunks.push_back({Start, &Sig, F, TargetVa, WrapCall != nullptr,
                      FallInto.has_value(), ChunkChain});
  }
  bool ThunkChanged;
  do {
    ThunkChanged = false;
    for (const ThunkCand &TC : Thunks) {
      const Va Start = TC.Start;
      Signature &Sig = *TC.Sig;
      const Function *F = TC.F;
      const Va TargetVa = TC.TargetVa;
      const bool WrapCall = TC.IsWrapCall;
      const bool FallInto = TC.IsFallInto;
      const bool ChunkChain = TC.ChunkChain;
      auto Target = Out.Funcs.find(TargetVa);
      if (Target == Out.Funcs.end())
        continue;
    // The return below forwards even when the target takes no ABI
    // registers; only the parameter loop needs a non-empty list.
    const Function *Body = Fns.get(TargetVa);
    // The instructions before the transfer: all of them when the body
    // falls into the target, all but the `jmp` or last call otherwise.
    const size_t BodyEnd = FallInto ? F->Instrs.size() : F->Instrs.size() - 1;
    bool Added = false;
    for (const Param &P_ : Target->second.Params) {
      if (P_.Loc.Tag != ParamLoc::Kind::Reg)
        break;
      unsigned Arg = 4;
      for (unsigned K = 0; K < 4; ++K)
        if (P_.Loc.Reg == GRP[K])
          Arg = K;
      if (Arg == 4)
        break;

      unsigned Input = P_.Loc.Reg;
      bool Mapped = true;
      for (size_t I = BodyEnd; I > 0; --I) {
        const MCInst &MI = F->Instrs[I - 1].Inst;
        InsnInfo II = insnInfo(MI, T);
        bool WritesInput = false;
        for (const RegUse &U : II.Regs)
          WritesInput |= U.Write && grp(U.Reg) == grp(Input);
        if (!WritesInput)
          continue;
        if (!T.MII->getName(MI.getOpcode()).starts_with("MOV") ||
            MI.getNumOperands() != 2 || !MI.getOperand(0).isReg() ||
            !MI.getOperand(1).isReg() ||
            grp(MI.getOperand(0).getReg()) != grp(Input)) {
          Mapped = false;
          break;
        }
        Input = grp(MI.getOperand(1).getReg());
      }
      if (!Mapped)
        continue;
      unsigned SourceSlot = 4;
      for (unsigned K = 0; K < 4; ++K)
        if (grp(Input) == GRP[K])
          SourceSlot = K;
      if (SourceSlot == 4)
        continue;
      Param Forwarded = P_;
      Forwarded.Loc = ParamLoc::reg(GRP[SourceSlot]);
      bool Have = false;
      for (const Param &Q : Sig.Params)
        if (Q.Loc == Forwarded.Loc)
          Have = true;
      if (!Have) {
        Sig.Params.push_back(Forwarded);
        Added = true;
      }
    }
    // A tail jump that leaves rsp where it was on entry hands the target
    // the caller's stack arguments too (ring's `ChaCha20_ctr32` reads its
    // block counter at `[rsp + 0x28]`).
    if (!WrapCall) {
      bool MovesRsp = false;
      for (size_t I = 0; I < BodyEnd && !MovesRsp; ++I) {
        MovesRsp |= F->Instrs[I].Flow == FlowKind::Call;
        for (const RegUse &U : insnInfo(F->Instrs[I].Inst, T).Regs)
          MovesRsp |= U.Write && grp(U.Reg) == grp(X86::RSP);
      }
      for (const Param &P_ : Target->second.Params)
        if (!MovesRsp && P_.Loc.isStack() &&
            llvm::none_of(Sig.Params,
                          [&](const Param &Q) { return Q.Loc == P_.Loc; })) {
          Sig.Params.push_back(P_);
          Added = true;
        }
    }
    // A tail jump forwards the target's return even when no parameter
    // needed forwarding (zlib `crc32_z` wrapper only narrows r8d). The
    // jump transfers control with the return register intact, so the
    // wrapper returns exactly what the target returns: copy it
    // unconditionally. When the target has no proven return yet, the
    // wrapper's own callers are evidence: if they read rax/xmm0 and the
    // target must-defines it, both functions return (cpp-clang-o2
    // `sum_vec`, whose only caller ignores eax but whose target
    // must-defines it on every path to ret).
    // A thunk that only became one through a chunk chain forwards its
    // arguments; its return stays what the analysis found (the `operator
    // delete` thunk keeps `void`, as the compiler's IR has it).
    if (!Sig.HasRet && !ChunkChain) {
      bool BodyRax = mustDefine(*F, T, X86::RAX) &&
                     callerReads(Sites, Fns, T, Start, X86::RAX);
      bool TargetRax = Body && mustDefine(*Body, T, X86::RAX) &&
                       callerReads(Sites, Fns, T, Start, X86::RAX);
      bool TargetXmm = Body && mustDefine(*Body, T, X86::XMM0) &&
                       callerReads(Sites, Fns, T, Start, X86::XMM0);
      if (Target->second.HasRet) {
        Sig.HasRet = true;
        Sig.Ret = Target->second.Ret;
        Sig.Noreturn = Target->second.Noreturn;
        ThunkChanged = true;
      } else if (TargetRax || TargetXmm || BodyRax) {
        Sig.HasRet = true;
        Target->second.HasRet = true;
        if (TargetXmm && !TargetRax) {
          Sig.Ret.Float = true;
          Sig.Ret.Bits =
              std::clamp(widestWrite(*Body, T, X86::XMM0), 32u, 128u);
          Target->second.Ret = Sig.Ret;
        } else {
          unsigned W = Body ? widestWrite(*Body, T, X86::RAX) : 64;
          unsigned C = callerReadWidth(Sites, Fns, T, Start, X86::RAX);
          Sig.Ret.Bits = std::clamp((C > 0 && C < W) ? C : W, 8u, 64u);
          Target->second.Ret = Sig.Ret;
        }
        Target->second.Noreturn = Sig.Noreturn = false;
        ThunkChanged = true;
      } else if (Body && mustDefine(*Body, T, X86::RAX) &&
                 widestWrite(*Body, T, X86::RAX) >= 32) {
        // No caller evidence at all, but the target computes a full
        // 32/64-bit value into the return register on every path to
        // ret: returning it is semantics-preserving (nothing reads it
        // today) and dropping it is wrong code for differential calls.
        Sig.HasRet = true;
        Target->second.HasRet = true;
        unsigned W = widestWrite(*Body, T, X86::RAX);
        Sig.Ret.Bits = std::clamp(W, 32u, 64u);
        Target->second.Ret = Sig.Ret;
        Target->second.Noreturn = Sig.Noreturn = false;
        ThunkChanged = true;
      }
    }
    if (!Added)
      continue;
    if (!ChunkChain) {
      Sig.HasRet = Target->second.HasRet;
      Sig.Ret = Target->second.Ret;
      if (!Sig.Ret.Float && Sig.HasRet) {
        unsigned TC = callerReadWidth(Sites, Fns, T, Start, X86::RAX);
        if (TC > 0 && TC < Sig.Ret.Bits)
          Sig.Ret.Bits = std::clamp(TC, 8u, 64u);
      }
      Sig.Noreturn = Target->second.Noreturn;
    }
    Sig.VarArgs = Target->second.VarArgs;
    std::stable_sort(Sig.Params.begin(), Sig.Params.end(),
                     [](const Param &A, const Param &B) {
                       return argSlot(A) < argSlot(B);
                     });
    ThunkChanged = true;
  }
} while (ThunkChanged);
}

// A function whose every return path last leaves rax to a call of a
// function that returns (`strlength(s) { assert(s); return strlen(s); }`
// at -O0: `call strlen; nop; ret`) returns that value when its callers read
// rax. Branches (the assert) keep the wrapper rule above from applying.
{
  // Pre-filter void functions whose callers read rax once; callerReads depends
  // only on Sites/Fns, not on evolving Sig.HasRet.
  std::vector<std::pair<Va, Signature *>> RetCandidates;
  RetCandidates.reserve(Out.Funcs.size() / 4);
  for (auto &[Start, Sig] : Out.Funcs) {
    if (Sig.HasRet || Sig.Noreturn ||
        Sig.SigSource != Signature::Source::Inferred)
      continue;
    const Function *F = Fns.get(Start);
    if (!F || F->IsNoreturn)
      continue;
    if (callerReads(Sites, Fns, T, Start, X86::RAX))
      RetCandidates.emplace_back(Start, &Sig);
  }
  for (bool Changed = true; Changed;) {
    Changed = false;
    for (auto &[Start, SigPtr] : RetCandidates) {
      Signature &Sig = *SigPtr;
      if (Sig.HasRet)
        continue;
      const Function *F = Fns.get(Start);
      auto Returns = [&](const Instr &I) {
        if (!I.HasTarget)
          return false;
        auto It = Out.Funcs.find(I.Target);
        return It != Out.Funcs.end() && It->second.HasRet &&
               !It->second.Ret.Float;
      };
      if (!mustDefine(*F, T, X86::RAX, false, Returns))
        continue;
      Sig.HasRet = true;
      Sig.Ret.Bits = std::clamp(widestWrite(*F, T, X86::RAX), 8u, 64u);
      Changed = true;
    }
  }
}

// A function that returns a value and also leaves through a direct tail
// jump returns the target's rax on that path, so the target returns when it
// defines rax on every path to its `ret`. tracing's `event_enabled` (`xor
// eax, eax; ret` when the filter lock is poisoned, else `jmp
// registry::event_enabled`) sits behind a `dyn Subscriber` slot, so no call
// site asks for the registry's `setne al`; without it every event was
// filtered out. A void jumper (a `drop_glue` ending in `jmp dealloc`) says
// nothing about its target.
for (bool Changed = true; Changed;) {
  Changed = false;
  for (auto &[Start, Sig] : Out.Funcs) {
    if (!Sig.HasRet || Sig.Ret.Float || Sig.Noreturn)
      continue;
    const Function *F = Fns.get(Start);
    if (!F)
      continue;
    for (const Instr &I : F->Instrs) {
      if ((I.Flow != FlowKind::Branch && I.Flow != FlowKind::CondBranch) ||
          !I.HasTarget || I.Target == Start || F->blockContaining(I.Target))
        continue;
      auto Target = Out.Funcs.find(I.Target);
      if (Target == Out.Funcs.end() || Target->second.HasRet ||
          Target->second.Noreturn ||
          Target->second.SigSource != Signature::Source::Inferred)
        continue;
      const Function *Body = Fns.get(I.Target);
      if (!Body || Body->IsNoreturn || !mustDefine(*Body, T, X86::RAX))
        continue;
      Target->second.HasRet = true;
      Target->second.Ret.Bits =
          std::clamp(widestWrite(*Body, T, X86::RAX), 8u, 64u);
      Changed = true;
    }
  }
}

// Forwarding: a direct call reads its register arguments; one that no path
// from the entry has written (or passed through an earlier call) is the
// function's own parameter, handed on untouched (a `&mut self, s: &str`
// method calls its worker with `s` still in rdx:r8, and its only callers
// are indirect, so no call site backfills it; yaml's `if (empty) return;
// return worker(first, rdx)` forwards rdx past a branch).
// Precompute each function's intra-procedural dirty-register dataflow and
// forwarding sites once in parallel; neither depends on callee signatures.
{
  struct FwdSite {
    enum class Kind : uint8_t { Direct, StaticMask };
    Kind K = Kind::Direct;
    Va Target;
    uint8_t Written = 0; // bit k set => GRP[k] written on some path from entry
    uint8_t StaticAdd = 0; // bit k set => GRP[k] unconditionally forwarded
    bool PastEntry = false;
  };
  std::vector<std::pair<Va, Signature *>> FwdFuncs;
  FwdFuncs.reserve(Out.Funcs.size());
  for (auto &[Start, Sig] : Out.Funcs)
    if (!Sig.VarArgs)
      FwdFuncs.emplace_back(Start, &Sig);

  const unsigned GrpLeader[4] = {grp(GRP[0]), grp(GRP[1]), grp(GRP[2]),
                                 grp(GRP[3])};
  auto writeMask = [&](const Instr &Ins) -> uint8_t {
    if (Ins.Flow == FlowKind::Call)
      return 0xFu;
    uint8_t M = 0;
    InsnInfo II = insnInfo(Ins.Inst, T);
    for (const RegUse &U : II.Regs)
      if (U.Write) {
        unsigned G = grp(U.Reg);
        for (unsigned K = 0; K < 4; ++K)
          if (G == GrpLeader[K])
            M |= static_cast<uint8_t>(1u << K);
      }
    return M;
  };

  std::vector<SmallVector<FwdSite, 4>> FwdSites(FwdFuncs.size());
  parallelFor(FwdFuncs.size(), Threads, [&](size_t Idx) {
    Va Start = FwdFuncs[Idx].first;
    const Function *F = Fns.get(Start);
    if (!F)
      return;
    const size_t NB = F->Blocks.size();
    size_t EntryIdx = NB;
    DenseMap<uint64_t, size_t> BlockAt;
    BlockAt.reserve(NB);
    for (size_t Bi = 0; Bi < NB; ++Bi) {
      BlockAt[F->Blocks[Bi].Start.Value] = Bi;
      if (F->Blocks[Bi].Start == Start)
        EntryIdx = Bi;
    }
    if (EntryIdx == NB)
      return;
    // Compute each block's kill mask and successor list once.
    std::vector<uint8_t> BlockKill(NB, 0);
    std::vector<SmallVector<size_t, 2>> Succs(NB);
    for (size_t Bi = 0; Bi < NB; ++Bi) {
      const BasicBlock &B = F->Blocks[Bi];
      uint8_t Kill = 0;
      for (size_t I = B.InstrsBegin;
           I < B.InstrsEnd && I < F->Instrs.size() && Kill != 0xFu; ++I)
        Kill |= writeMask(F->Instrs[I]);
      BlockKill[Bi] = Kill;
      for (const Edge &E : B.Edges) {
        if (E.Kind == EdgeKind::TailCall)
          continue;
        auto It = BlockAt.find(E.To.Value);
        if (It != BlockAt.end())
          Succs[Bi].push_back(It->second);
      }
    }
    std::vector<uint8_t> In(NB, 0);
    std::vector<uint8_t> Reached(NB, 0);
    Reached[EntryIdx] = 1;
    for (bool Grew = true; Grew;) {
      Grew = false;
      for (size_t Bi = 0; Bi < NB; ++Bi) {
        if (!Reached[Bi])
          continue;
        uint8_t OutMask = In[Bi] | BlockKill[Bi];
        for (size_t Si : Succs[Bi]) {
          bool Changed_ = !Reached[Si];
          Reached[Si] = 1;
          uint8_t NextIn = In[Si] | OutMask;
          if (NextIn != In[Si]) {
            In[Si] = NextIn;
            Changed_ = true;
          }
          Grew |= Changed_;
        }
      }
    }
    auto &SitesOut = FwdSites[Idx];
    for (size_t Bi = 0; Bi < NB; ++Bi) {
      if (!Reached[Bi])
        continue;
      const BasicBlock &B = F->Blocks[Bi];
      uint8_t Written = In[Bi];
      for (size_t I = B.InstrsBegin;
           I < B.InstrsEnd && I < F->Instrs.size() && Written != 0xFu; ++I) {
        const Instr &Ins = F->Instrs[I];
        const bool TailJump = (Ins.Flow == FlowKind::Branch ||
                               Ins.Flow == FlowKind::CondBranch) &&
                              Ins.HasTarget && Ins.Target != Start &&
                              !BlockAt.count(Ins.Target.Value) &&
                              P.Functions.count(Ins.Target);
        if ((Ins.Flow == FlowKind::Call || TailJump) && Ins.HasTarget &&
            Ins.Target != Start) {
          FwdSite S;
          S.K = FwdSite::Kind::Direct;
          S.Target = Ins.Target;
          S.Written = Written;
          S.PastEntry = (Bi != EntryIdx);
          SitesOut.push_back(S);
        }
        uint8_t StaticMask = 0;
        if (Ins.Flow == FlowKind::Call && P.Externs) {
          std::optional<Va> Slot;
          if (Ins.HasMemTarget)
            Slot = Ins.MemTarget;
          else if (Ins.HasTarget)
            if (const Function *T2 = Fns.get(Ins.Target))
              if (T2->Instrs.size() == 1 && T2->Instrs[0].HasMemTarget &&
                  T.MII->getName(T2->Instrs[0].Inst.getOpcode()) == "JMP64m")
                Slot = T2->Instrs[0].MemTarget;
          auto Ext = Slot ? P.Externs->find(*Slot) : P.Externs->end();
          unsigned Arity =
              Ext != P.Externs->end() ? fixedImportArity(Ext->second.Name) : 0;
          for (unsigned K = 0; K < Arity && K < 4; ++K)
            if (!(Written & (1u << K)))
              StaticMask |= static_cast<uint8_t>(1u << K);
        }
        const bool IndirectTail = Ins.Flow == FlowKind::IndirectBranch &&
                                  !Ins.HasMemTarget && I + 1 == B.InstrsEnd &&
                                  (B.EndKind == BlockEnd::UnresolvedIndirect ||
                                   B.EndKind == BlockEnd::TailCall);
        if ((Ins.Flow == FlowKind::Call && !Ins.HasTarget) || IndirectTail) {
          int Top = IndirectTail ? 4 : -1;
          for (int K = 3; K >= 0 && Top < 0; --K)
            if (Written & (1u << K))
              Top = K;
          for (int K = 0; K < Top; ++K)
            if (!(Written & (1u << K)))
              StaticMask |= static_cast<uint8_t>(1u << K);
        }
        if (StaticMask) {
          FwdSite S;
          S.K = FwdSite::Kind::StaticMask;
          S.StaticAdd = StaticMask;
          SitesOut.push_back(S);
        }
        Written |= writeMask(Ins);
      }
    }
  });

  bool EntryChanged;
  do {
    EntryChanged = false;
    for (size_t Idx = 0; Idx < FwdFuncs.size(); ++Idx) {
      const auto &SitesIn = FwdSites[Idx];
      if (SitesIn.empty())
        continue;
      Signature &Sig = *FwdFuncs[Idx].second;
      bool Added = false;
      for (const FwdSite &S : SitesIn) {
        if (S.K == FwdSite::Kind::Direct) {
          auto Target = Out.Funcs.find(S.Target);
          if (Target != Out.Funcs.end() && !Target->second.VarArgs)
            for (const Param &P_ : Target->second.Params) {
              if (P_.Loc.Tag != ParamLoc::Kind::Reg)
                continue;
              for (unsigned K = 0; K < 4; ++K) {
                if (P_.Loc.Reg != GRP[K] || (S.Written & (1u << K)))
                  continue;
                if (S.PastEntry) {
                  auto Reads = BodyReads.find(S.Target);
                  if (Reads == BodyReads.end() || !Reads->second.count(GRP[K]))
                    continue;
                }
                bool Have = false;
                for (const Param &Q : Sig.Params)
                  Have |= Q.Loc == P_.Loc;
                if (!Have) {
                  Sig.Params.push_back(P_);
                  Added = true;
                }
              }
            }
        } else {
          for (unsigned K = 0; K < 4; ++K) {
            if (!(S.StaticAdd & (1u << K)))
              continue;
            bool Have = false;
            for (const Param &Q : Sig.Params)
              Have |= argSlot(Q) == K;
            if (!Have) {
              Param NP;
              NP.Loc = ParamLoc::reg(GRP[K]);
              NP.Bits = 64;
              Sig.Params.push_back(NP);
              Added = true;
            }
          }
        }
      }
      if (!Added)
        continue;
      std::stable_sort(Sig.Params.begin(), Sig.Params.end(),
                       [](const Param &A, const Param &B) {
                         return argSlot(A) < argSlot(B);
                       });
      EntryChanged = true;
    }
  } while (EntryChanged);
}

// Caller-prefix backfill: when every voting direct caller sets up the
// same register-argument prefix and the callee inferred fewer integer
// registers, the missing slots are parameters the body never reads
// (homed without reload, folded, or passed straight through to a callee:
// c-clang-o2 `fill_bytes` hands its value byte to memset in dl). A site's
// setup is what the caller writes after the previous call: the argument
// registers are volatile, so no setup survives an earlier call. Varargs
// callees are excluded: callers legitimately pass more than the fixed
// parameters. Tail-jump voters only ever extend a unanimous direct prefix,
// never veto it: the jump ends its block so its setup unambiguously
// targets this callee, but a short tail prefix may leave registers the
// callee ignores unset.
{
  std::vector<std::pair<const Va, Signature> *> FuncEntries;
  FuncEntries.reserve(Out.Funcs.size());
  for (auto &E : Out.Funcs)
    if (!E.second.VarArgs)
      FuncEntries.push_back(&E);
  auto runBackfill = [&](size_t Lo, size_t Hi) {
    for (size_t Fi = Lo; Fi < Hi; ++Fi) {
      Va Start = FuncEntries[Fi]->first;
      Signature &Sig = FuncEntries[Fi]->second;
      auto Sit = Sites.find(Start.Value);
      if (Sit == Sites.end() || Sit->second.empty())
        continue;
      unsigned MinDir = 4, MaxDir = 0, MinTail = 4, MaxTail = 0;
      bool AnyDir = false, AnyTail = false;
      for (auto [CallerStart, Ii] : Sit->second) {
        const Function *G = Fns.get(CallerStart);
        if (!G || Ii >= G->Instrs.size())
          continue;
        Va Site = G->Instrs[Ii].Addr;
        unsigned N = callsiteArgs(*G, T, Site);
        if (G->Instrs[Ii].Flow == FlowKind::Branch) {
          AnyTail = true;
          MinTail = std::min(MinTail, N);
          MaxTail = std::max(MaxTail, N);
        } else {
          AnyDir = true;
          MinDir = std::min(MinDir, N);
          MaxDir = std::max(MaxDir, N);
        }
      }
      if (AnyDir && MinDir != MaxDir)
        continue;
      unsigned Target = 0;
      bool HaveTarget = false;
      if (AnyDir) {
        Target = MaxDir;
        if (AnyTail && MinTail == MaxTail)
          Target = std::max(Target, MaxTail);
        HaveTarget = true;
      } else if (AnyTail && MinTail == MaxTail) {
        Target = MaxTail;
        HaveTarget = true;
      }
      if (!HaveTarget)
        continue;
      for (unsigned K = 0; K < Target; ++K) {
        bool Have = false;
        for (const Param &Q : Sig.Params)
          Have |= argSlot(Q) == K;
        if (Have)
          continue;
        Param NP;
        NP.Loc = ParamLoc::reg(GRP[K]);
        NP.Bits = 64;
        Sig.Params.push_back(NP);
      }
      std::stable_sort(Sig.Params.begin(), Sig.Params.end(),
                       [](const Param &A, const Param &B) {
                         return argSlot(A) < argSlot(B);
                       });
    }
  };
  const unsigned BfThreads =
      FuncEntries.size() >= 1024 ? sigThreadCount(FuncEntries.size()) : 1u;
  if (BfThreads <= 1) {
    runBackfill(0, FuncEntries.size());
  } else {
    constexpr size_t Block = 64;
    std::atomic<size_t> Next{0};
    auto Worker = [&] {
      for (;;) {
        size_t Lo = Next.fetch_add(Block, std::memory_order_relaxed);
        if (Lo >= FuncEntries.size())
          break;
        runBackfill(Lo, std::min(FuncEntries.size(), Lo + Block));
      }
    };
    std::vector<std::thread> Workers;
    Workers.reserve(BfThreads - 1);
    for (unsigned W = 1; W < BfThreads; ++W)
      Workers.emplace_back(Worker);
    Worker();
    for (std::thread &W : Workers)
      W.join();
  }
}

  // Externs + indirect call-site arg prefixes: observe every call site in
  // parallel chunks, then fold in exact function order.
  struct ExternSiteObs {
    Va ExtSlot;
    const Extern *Ext;
    unsigned N;
    unsigned Stack;
  };
  struct CallsiteChunk {
    std::vector<ExternSiteObs> Externs;
    std::vector<std::pair<Va, unsigned>> CallsiteArgs;
    std::vector<std::pair<Va, unsigned>> CallsiteStackArgs;
    std::vector<std::pair<Va, unsigned>> IndirectArgs;
    std::vector<std::pair<uint64_t, unsigned>> VarArgsStack;
  };
  std::vector<Va> AllStarts;
  AllStarts.reserve(P.Functions.size());
  for (const auto &[Start, Rec] : P.Functions)
    AllStarts.push_back(Start);
  const unsigned CsThreads =
      AllStarts.size() >= 1024 ? sigThreadCount(AllStarts.size()) : 1u;
  auto scanCallsites = [&](size_t Lo, size_t Hi, CallsiteChunk &Chunk) {
    for (size_t Fi = Lo; Fi < Hi; ++Fi) {
      Va Start = AllStarts[Fi];
      const Function *G = Fns.get(Start);
      if (!G)
        continue;
      unsigned CallerRegPrefix = 0;
      if (auto It = Out.Funcs.find(Start); It != Out.Funcs.end())
        for (const Param &Arg : It->second.Params)
          if (Arg.Loc.Tag == ParamLoc::Kind::Reg)
            for (unsigned K = 0; K < 4; ++K)
              if (Arg.Loc.Reg == GRP[K])
                CallerRegPrefix = std::max(CallerRegPrefix, K + 1);
      for (const Instr &Ins : G->Instrs) {
        if (Ins.Flow == FlowKind::IndirectBranch && !Ins.HasMemTarget) {
          unsigned N = std::max(callsiteArgs(*G, T, Ins.Addr), CallerRegPrefix);
          Chunk.IndirectArgs.emplace_back(Ins.Addr, N);
          continue;
        }
        if (Ins.Flow != FlowKind::Call)
          continue;
        InsnInfo II = insnInfo(Ins.Inst, T);
        std::optional<Va> Slot;
        for (const MemOp &M : II.Mems) {
          if (M.Index != 0)
            continue;
          if (M.Base == X86::RIP) {
            if (Ins.HasMemTarget)
              Slot = Ins.MemTarget;
          } else {
            Slot = Va((uint64_t)M.Disp);
          }
          break;
        }
        const Extern *Ext = nullptr;
        Va ExtSlot;
        if (Slot && P.Externs) {
          auto It = P.Externs->find(*Slot);
          if (It != P.Externs->end()) {
            Ext = &It->second;
            ExtSlot = It->first;
          }
        }
        if (!Ext && Ins.HasTarget) {
          if (const Function *T2 = Fns.get(Ins.Target))
            if (T2->Instrs.size() == 1 && T2->Instrs[0].HasMemTarget &&
                T.MII->getName(T2->Instrs[0].Inst.getOpcode()) == "JMP64m" &&
                P.Externs) {
              auto It = P.Externs->find(T2->Instrs[0].MemTarget);
              if (It != P.Externs->end()) {
                Ext = &It->second;
                ExtSlot = It->first;
              }
            }
        }
        unsigned N = callsiteArgs(*G, T, Ins.Addr);
        if (Ext || !Ins.HasTarget)
          N = std::max(N, CallerRegPrefix);
        if (Ext) {
          unsigned Stack = callsiteStackArgs(*G, T, Ins.Addr);
          Chunk.Externs.push_back({ExtSlot, Ext, N, Stack});
        } else {
          Chunk.CallsiteArgs.emplace_back(Ins.Addr, N);
          bool Indirect = !Ins.HasTarget;
          if (Indirect) {
            if (unsigned Stack = callsiteStackArgs(*G, T, Ins.Addr)) {
              N = 4;
              Chunk.CallsiteStackArgs.emplace_back(Ins.Addr, Stack);
            }
            N = std::max(N, definedCallArgs(*G, T, Ins.Addr));
            Chunk.IndirectArgs.emplace_back(Ins.Addr, N);
          } else if (auto Callee = Out.Funcs.find(Ins.Target);
                     Callee != Out.Funcs.end() && Callee->second.VarArgs) {
            const unsigned Here = callsiteStackArgs(*G, T, Ins.Addr);
            Chunk.CallsiteStackArgs.emplace_back(Ins.Addr, Here);
            Chunk.VarArgsStack.emplace_back(Ins.Target.Value, Here);
          }
        }
      }
    }
  };
  constexpr size_t CsBlock = 64;
  const size_t NumCsChunks =
      CsThreads <= 1 ? 1 : (AllStarts.size() + CsBlock - 1) / CsBlock;
  std::vector<CallsiteChunk> CsChunks(NumCsChunks);
  if (CsThreads <= 1) {
    scanCallsites(0, AllStarts.size(), CsChunks[0]);
  } else {
    std::atomic<size_t> Next{0};
    auto Worker = [&] {
      for (;;) {
        size_t C = Next.fetch_add(1, std::memory_order_relaxed);
        if (C >= NumCsChunks)
          break;
        size_t Lo = C * CsBlock;
        size_t Hi = std::min(AllStarts.size(), Lo + CsBlock);
        scanCallsites(Lo, Hi, CsChunks[C]);
      }
    };
    std::vector<std::thread> Workers;
    Workers.reserve(CsThreads - 1);
    for (unsigned W = 1; W < CsThreads; ++W)
      Workers.emplace_back(Worker);
    Worker();
    for (std::thread &W : Workers)
      W.join();
  }
  std::map<uint64_t, unsigned> VarArgsStack;
  for (const CallsiteChunk &Chunk : CsChunks) {
    for (const auto &[Ip, N] : Chunk.CallsiteArgs)
      Out.CallsiteArgs[Ip] = N;
    for (const auto &[Ip, S] : Chunk.CallsiteStackArgs)
      Out.CallsiteStackArgs[Ip] = S;
    for (const auto &[Ip, N] : Chunk.IndirectArgs)
      Out.IndirectArgs[Ip] = N;
    for (const auto &[Target, Here] : Chunk.VarArgsStack) {
      unsigned &Most = VarArgsStack[Target];
      Most = std::max(Most, Here);
    }
    for (const ExternSiteObs &Obs : Chunk.Externs) {
      Signature &Entry = Out.Externs[Obs.ExtSlot];
      if (std::string Proto = mathImportProto(Obs.Ext->Name); !Proto.empty()) {
        Entry = mathImportSignature(Proto);
        continue;
      }
      if (Entry.SigSource != Signature::Source::Inferred ||
          (Entry.Params.empty() && Entry.Ret.Bits == 0 && !Entry.HasRet &&
           !Entry.Noreturn)) {
        if (Entry.Params.empty() && !Entry.HasRet && Entry.Ret.Bits == 0 &&
            !Entry.Noreturn) {
          Entry.Noreturn = Obs.Ext->Noreturn;
          if (!Obs.Ext->Noreturn) {
            Entry.HasRet = true;
            Entry.Ret.Float = false;
            Entry.Ret.Bits = 64;
          }
          Entry.SigSource = Signature::Source::Inferred;
        }
      }
      unsigned N = Obs.N;
      unsigned Stack = Obs.Stack;
      if (Stack)
        N = 4;
      size_t Want = N + Stack;
      if (unsigned Fixed = fixedImportArity(Obs.Ext->Name)) {
        N = Fixed;
        Stack = 0;
        Want = Fixed;
      }
      if (Entry.Params.size() < Want) {
        Entry.Params.clear();
        for (unsigned K = 0; K < N; ++K) {
          Param P_;
          P_.Loc = ParamLoc::reg(GRP[K]);
          P_.Bits = 64;
          Entry.Params.push_back(P_);
        }
        for (unsigned K = 0; K < Stack; ++K) {
          Param P_;
          P_.Loc = ParamLoc::stack(0x28 + 8 * K);
          P_.Bits = 64;
          Entry.Params.push_back(P_);
        }
      }
    }
  }
  for (const auto &[Start, Stack] : VarArgsStack) {
    if (!Stack)
      continue;
    Signature &Sig = Out.Funcs[Va(Start)];
    unsigned Regs = 0, Stacked = 0;
    for (const Param &P_ : Sig.Params)
      (P_.Loc.Tag == ParamLoc::Kind::Reg ? Regs : Stacked) += 1;
    // Stack slots sit past all four register slots, in position order.
    for (unsigned K = Regs; K < 4; ++K) {
      Param P_;
      P_.Loc = ParamLoc::reg(GRP[K]);
      P_.Bits = 64;
      Sig.Params.insert(Sig.Params.begin() + K, P_);
    }
    for (unsigned K = Stacked; K < Stack; ++K) {
      Param P_;
      P_.Loc = ParamLoc::stack(0x28 + 8 * K);
      P_.Bits = 64;
      Sig.Params.push_back(P_);
    }
  }
  // A thunk `jmp [iat]` takes and returns exactly what its import does.
  if (P.Externs)
    for (auto &[Start, Sig] : Out.Funcs) {
      const Function *F = Fns.get(Start);
      if (!F || F->Instrs.size() != 1 || !F->Instrs[0].HasMemTarget ||
          T.MII->getName(F->Instrs[0].Inst.getOpcode()) != "JMP64m")
        continue;
      auto Import = Out.Externs.find(F->Instrs[0].MemTarget);
      if (Import == Out.Externs.end())
        continue;
      Out.ImportThunks[Start] = F->Instrs[0].MemTarget;
      Sig.Params = Import->second.Params;
      Sig.HasRet = Import->second.HasRet;
      Sig.Ret = Import->second.Ret;
      Sig.Noreturn = Import->second.Noreturn;
    }
  if (P.Externs) {
    std::vector<std::pair<Va, const Signature *>> CopyFns;
    CopyFns.reserve(Out.Funcs.size());
    for (const auto &[Start, Sig] : Out.Funcs)
      if (!Out.ImportThunks.count(Start))
        CopyFns.emplace_back(Start, &Sig);
    std::vector<std::vector<std::pair<unsigned, uint64_t>>> CopyOut(
        CopyFns.size());
    parallelFor(CopyFns.size(), Threads, [&](size_t Idx) {
      if (const Function *F = Fns.get(CopyFns[Idx].first))
        CopyOut[Idx] = argCopies(P, *F, *CopyFns[Idx].second,
                                 Out.ImportThunks, T);
    });
    for (size_t Idx = 0; Idx < CopyFns.size(); ++Idx)
      if (!CopyOut[Idx].empty())
        Out.ArgCopies[CopyFns[Idx].first] = std::move(CopyOut[Idx]);
  }
  if (OnMaterialized && Fns.Prebuilt)
    OnMaterialized(Fns.Storage, Fns.Fast);
  return Out;
}

} // end namespace revenant
