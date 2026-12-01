//==- revenant/lib/Disasm/Disasm.cpp - MC decoder -------------------------==//
//
// x86-64 decode + Intel-syntax print on LLVM's MC layer. Mirrors
// crates/disasm: one instruction at a VA, flow info via MCInstrAnalysis.
//
//===----------------------------------------------------------------------===//

#include "revenant/Disasm/Disasm.h"
#include "X86BaseInfo.h"

#include "llvm/MC/MCAsmInfo.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCDisassembler/MCDisassembler.h"
#include "llvm/MC/MCInstPrinter.h"
#include "llvm/MC/MCInstrAnalysis.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"

using namespace llvm;

namespace revenant {

Disasm::~Disasm() = default;
Disasm::Disasm(Disasm &&) = default;
Disasm &Disasm::operator=(Disasm &&) = default;

Expected<Disasm> Disasm::create(const Image &Img) {
  LLVMInitializeX86TargetInfo();
  LLVMInitializeX86TargetMC();
  LLVMInitializeX86Disassembler();
  LLVMInitializeX86AsmPrinter();

  Disasm D;
  D.Img = &Img;
  D.TT = std::make_unique<Triple>("x86_64-pc-windows-msvc");

  std::string Err;
  const Target *T = TargetRegistry::lookupTarget(*D.TT, Err);
  if (!T)
    return createStringError(std::make_error_code(std::errc::invalid_argument),
                             Twine("unknown target: ") + Err);
  D.MRI.reset(T->createMCRegInfo(*D.TT));
  if (!D.MRI)
    return createStringError(std::errc::invalid_argument, "no MCRegInfo");
  D.MAI.reset(T->createMCAsmInfo(*D.MRI, *D.TT, MCTargetOptions()));
  if (!D.MAI)
    return createStringError(std::errc::invalid_argument, "no MCAsmInfo");
  D.MII.reset(T->createMCInstrInfo());
  D.STI.reset(T->createMCSubtargetInfo(*D.TT, "", ""));
  if (!D.MII || !D.STI)
    return createStringError(std::errc::invalid_argument,
                             "no MCInstrInfo/MCSubtargetInfo");
  D.Ctx = std::make_unique<MCContext>(*D.TT, D.MAI.get(), D.MRI.get(),
                                      D.STI.get());
  D.Dis.reset(T->createMCDisassembler(*D.STI, *D.Ctx));
  if (!D.Dis)
    return createStringError(std::errc::invalid_argument,
                             "no MCDisassembler");
  D.MIA.reset(T->createMCInstrAnalysis(D.MII.get()));
  if (!D.MIA)
    return createStringError(std::errc::invalid_argument,
                             "no MCInstrAnalysis");
  // Syntax variant 1 is Intel on x86 (0 = AT&T, the asm default).
  D.IP.reset(T->createMCInstPrinter(*D.TT, 1, *D.MAI, *D.MII, *D.MRI));
  if (!D.IP)
    return createStringError(std::errc::invalid_argument,
                             "no Intel MCInstPrinter");
  // Immediates in hex, matching the Rust pipeline's IntelFormatter
  // options (uppercase hex, no zero displacements).
  D.IP->setPrintImmHex(true);
  D.IP->setPrintBranchImmAsAddress(true);
  return Expected<Disasm>(std::move(D));
}

// Decode `Bytes` at `Addr` into a full `Instr` (Bytes may extend past the
// instruction; the decoder reports Size).
static std::optional<Instr> decodeAt(const MCDisassembler &Dis,
                                     const MCInstrAnalysis &MIA,
                                     const MCInstrInfo &MII,
                                     const MCSubtargetInfo &STI, Va Addr,
                                     ArrayRef<uint8_t> Bytes) {
  // LLVM's X86 decoder can surface an F0 LOCK prefix as its own one-byte
  // pseudo-instruction even when the following instruction is lockable.
  // Fold it into the following atomic memory operation to preserve hardware
  // instruction boundaries and MCInstPrinter's lock-prefix rendering.
  if (!Bytes.empty() && Bytes.front() == 0xF0 && Bytes.size() > 1) {
    if (auto Locked = decodeAt(Dis, MIA, MII, STI, Addr.wrappingAdd(1),
                               Bytes.drop_front())) {
      const MCInstrDesc &Desc = MII.get(Locked->Inst.getOpcode());
      int MemOp = X86II::getMemoryOperandNo(Desc.TSFlags);
      if (Locked->Size < 15 && MemOp >= 0 && Desc.mayLoad() &&
          Desc.mayStore()) {
        Locked->Addr = Addr;
        ++Locked->Size;
        Locked->Inst.setFlags(Locked->Inst.getFlags() | X86::IP_HAS_LOCK);
        return Locked;
      }
    }
  }
  if (Bytes.empty())
    return std::nullopt;
  MCInst Inst;
  uint64_t Size = 0;
  auto Status = Dis.getInstruction(Inst, Size, Bytes, Addr.Value, nulls());
  if (Status != MCDisassembler::Success || Size == 0)
    return std::nullopt;

  Instr Out;
  Out.Addr = Addr;
  Out.Size = (uint32_t)Size;

  const unsigned Opc = Inst.getOpcode();
  const MCInstrDesc &Desc = MII.get(Opc);
  if (Desc.isReturn())
    Out.Flow = FlowKind::Return;
  else if (Desc.isCall())
    Out.Flow = FlowKind::Call;
  else if (Desc.isUnconditionalBranch())
    Out.Flow = Desc.isIndirectBranch() ? FlowKind::IndirectBranch
                                       : FlowKind::Branch;
  else if (Desc.isConditionalBranch())
    Out.Flow = FlowKind::CondBranch;
  else if (Desc.isIndirectBranch())
    Out.Flow = FlowKind::IndirectBranch;
  else if (Desc.isBarrier())
    Out.Flow = FlowKind::Trap;

  uint64_t Target = 0;
  if ((Desc.isBranch() || Desc.isCall()) &&
      MIA.evaluateBranch(Inst, Addr.Value, Size, Target)) {
    Out.HasTarget = true;
    Out.Target = Va(Target);
  }
  if (X86II::getMemoryOperandNo(Desc.TSFlags) >= 0 || Opc == X86::LEA64r ||
      Opc == X86::LEA64_32r || Opc == X86::LEA32r || Opc == X86::LEA16r) {
    if (auto MemAddr =
            MIA.evaluateMemoryOperandAddress(Inst, &STI, Addr.Value, Size)) {
      Out.HasMemTarget = true;
      Out.MemTarget = Va(*MemAddr);
    }
  }
  // A `3E` prefix on an indirect call/jmp is CET `notrack`; the decoder
  // keeps it as a segment override that the printer then drops.
  if (Bytes[0] == 0x3E &&
      (Out.Flow == FlowKind::IndirectBranch ||
       (Out.Flow == FlowKind::Call && !Out.HasTarget)))
    Inst.setFlags(Inst.getFlags() | X86::IP_HAS_NOTRACK);
  Out.Inst = std::move(Inst);
  return Out;
}

/// LLVM's X86 decoder exposes a few legacy prefix bytes as standalone
/// MCInsts. Fold them into the following instruction so the reported
/// address/size and Intel printer output match the encoded instruction.
static std::optional<Instr>
decodeWithPrefixes(const MCDisassembler &Dis, const MCInstrAnalysis &MIA,
                   const MCInstrInfo &MII, const MCSubtargetInfo &STI,
                   Va Addr, ArrayRef<uint8_t> Bytes) {
  std::optional<Instr> Prefix = decodeAt(Dis, MIA, MII, STI, Addr, Bytes);
  if (!Prefix)
    return std::nullopt;

  unsigned Flag = 0;
  if (Prefix->Size == 1) {
    switch (Prefix->Inst.getOpcode()) {
    case X86::LOCK_PREFIX:   Flag = X86::IP_HAS_LOCK; break;
    case X86::REP_PREFIX:    Flag = X86::IP_HAS_REPEAT; break;
    case X86::REPNE_PREFIX:  Flag = X86::IP_HAS_REPEAT_NE; break;
    case X86::DATA16_PREFIX: Flag = X86::IP_HAS_OP_SIZE; break;
    case X86::REX64_PREFIX:  Flag = X86::IP_USE_REX; break;
    default: break;
    }
  }
  if (Flag == 0 || Prefix->Size >= Bytes.size())
    return Prefix;

  auto Body = decodeWithPrefixes(Dis, MIA, MII, STI,
                                 Addr.wrappingAdd(Prefix->Size),
                                 Bytes.drop_front(Prefix->Size));
  // A prefix whose body does not decode is an invalid instruction (iced
  // reports `Code::INVALID`), never a standalone prefix instruction.
  if (!Body)
    return std::nullopt;
  Body->Addr = Addr;
  Body->Size += Prefix->Size;
  Body->Inst.setFlags(Body->Inst.getFlags() | Flag);
  return Body;
}
std::optional<Instr> Disasm::decodeOne(Va Addr) const {
  ArrayRef<uint8_t> Bytes = Img->dataAt(Addr, 16);
  return decodeWithPrefixes(*Dis, *MIA, *MII, *STI, Addr, Bytes);
}

std::vector<Instr> Disasm::decodeRange(Va Start, Va End) const {
  std::vector<Instr> Out;
  if (End <= Start)
    return Out;
  size_t Len = (size_t)std::min<uint64_t>(End - Start, 1 << 20);
  ArrayRef<uint8_t> Bytes = Img->dataAt(Start, Len);
  Va Ip = Start;
  size_t Off = 0;
  while (Off < Bytes.size() && Ip < End) {
    auto One =
        decodeWithPrefixes(*Dis, *MIA, *MII, *STI, Ip, Bytes.drop_front(Off));
    if (!One)
      break;
    Off += One->Size;
    Ip = Ip.wrappingAdd(One->Size);
    Out.push_back(std::move(*One));
  }
  return Out;
}

std::vector<Instr> Disasm::decodeSlice(Va Addr,
                                       ArrayRef<uint8_t> Bytes) const {
  std::vector<Instr> Out;
  Va Ip = Addr;
  size_t Off = 0;
  while (Off < Bytes.size()) {
    auto One =
        decodeWithPrefixes(*Dis, *MIA, *MII, *STI, Ip, Bytes.drop_front(Off));
    if (!One)
      break;
    Off += One->Size;
    Ip = Ip.wrappingAdd(One->Size);
    Out.push_back(std::move(*One));
  }
  return Out;
}

std::string Disasm::format(const Instr &I, const SharedNames &Names) const {
  std::string Out;
  raw_string_ostream OS(Out);
  IP->printInst(&I.Inst, I.nextVa().Value, "", *STI, OS);
  OS.flush();
  if (Names)
    return Names->decorateLine(I, Out, refs(I));
  return Out;
}

bool Disasm::isStore(const Instr &I) const {
  return MII->get(I.Inst.getOpcode()).mayStore();
}

std::vector<std::string> Disasm::formatAll(ArrayRef<Instr> Instrs,
                                           const SharedNames &Names) const {
  std::vector<std::string> Out;
  Out.reserve(Instrs.size());
  for (const Instr &I : Instrs)
    Out.push_back(format(I, Names));
  return Out;
}

std::vector<std::pair<Va, RefKind>> Disasm::refs(const Instr &I) const {
  std::vector<std::pair<Va, RefKind>> Out;
  if ((I.Flow == FlowKind::Call || I.Flow == FlowKind::Branch ||
       I.Flow == FlowKind::CondBranch ||
       I.Flow == FlowKind::IndirectBranch) &&
      I.HasTarget)
    Out.push_back(
        {I.Target,
         I.Flow == FlowKind::Call ? RefKind::Call : RefKind::Jump});
  if (I.HasMemTarget) {
    // call/jmp through memory land in RefKind::Call/Jump; lea is AddrOf.
    RefKind K = RefKind::Data;
    StringRef Mn = MII->getName(I.Inst.getOpcode());
    if (I.Flow == FlowKind::Call)
      K = RefKind::Call;
    else if (Mn.starts_with("LEA"))
      K = RefKind::AddrOf;
    else if (I.Flow == FlowKind::IndirectBranch ||
             I.Flow == FlowKind::Branch)
      K = RefKind::Jump;
    Out.push_back({I.MemTarget, K});
  }
  return Out;
}

} // end namespace revenant
