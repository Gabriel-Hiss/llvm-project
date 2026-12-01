//==- revenant/Analysis/Signatures.h - Win64 signature recovery --*- C++ -*-==//
//
// Port of crates/sigs: interprocedural signature recovery over the asm
// CFG. Which of rcx/rdx/r8/r9, xmm0-3 and the stack slots are live-in
// parameters, and whether the function returns a value in rax/xmm0.
// Bottom-up over the call graph: callee returns are inferred first, then
// call sites decide whether the caller reads them.
//
// The Rust original also overrides with PDB signatures when present; the
// fork pipeline never reads the PDB (the oracle comparison lives in
// tools/revenant-sig-oracle), so that override is dropped and
// `Param::name`/`pdb_type` are gone with it. `SigSource::Pdb` is kept for
// source compatibility with the lifter port.
//
// Register operands are LLVM MC register ids (X86::RCX, X86::XMM0, ...).
// Frame offsets follow the Rust convention: entry-rsp relative, so the
// first incoming stack argument is at 0x28 (return address + 4*8 shadow).
//
//===----------------------------------------------------------------------===//

#ifndef REVENANT_ANALYSIS_SIGNATURES_H
#define REVENANT_ANALYSIS_SIGNATURES_H

#include "revenant/Core/Va.h"
#include "llvm/ADT/DenseMap.h"

#include <cstdint>
#include <functional>
#include <string>
#include <map>
#include <utility>
#include <vector>

namespace revenant {

class Disasm;
struct Function;
struct Program;

/// Where a parameter arrives (Rust `sigs::ParamLoc`).
struct ParamLoc {
  enum class Kind : uint8_t {
    /// One of rcx/rdx/r8/r9/xmm0-3.
    Reg,
    /// `[entry_rsp + off]`, off >= 0x28.
    Stack,
  } Tag = Kind::Reg;
  /// `Kind::Reg`: MC register id. `Kind::Stack`: frame offset.
  uint32_t Reg = 0;
  int64_t Off = 0;

  static ParamLoc reg(unsigned McReg) {
    ParamLoc L;
    L.Tag = Kind::Reg;
    L.Reg = McReg;
    return L;
  }
  static ParamLoc stack(int64_t Off) {
    ParamLoc L;
    L.Tag = Kind::Stack;
    L.Off = Off;
    return L;
  }
  bool isStack() const { return Tag == Kind::Stack; }

  bool operator==(const ParamLoc &O) const {
    return Tag == O.Tag && Reg == O.Reg && Off == O.Off;
  }
};

struct Param {
  ParamLoc Loc;
  /// Widest observed read: 8/16/32/64/128.
  uint32_t Bits = 0;
  /// Lives in an xmm register.
  bool Float = false;
  /// Original parameter spelling when recovered from a library prototype.
  std::string Name;
  std::string Type;
};

struct RetLoc {
  bool Float = false;
  uint32_t Bits = 0;
};

struct Signature {
  std::vector<Param> Params;
  /// Set when a return value in rax/xmm0 is proven.
  bool HasRet = false;
  RetLoc Ret;
  bool Noreturn = false;
  /// Set when the function spills all four Win64 register arguments to
  /// their home slots before consuming a variadic argument list.
  bool VarArgs = false;
  enum class Source : uint8_t {
    /// Signature came from debug info.
    Pdb,
    Inferred,
    /// Signature came from the static-library function database.
    Library,
    /// Nothing proven; conservative default (4 int regs, i64 ret).
    Default,
  } SigSource = Source::Inferred;
};

/// Function-start or IAT-slot keyed signatures (Rust `sigs::Signatures`).
struct Signatures {
  /// Function start VA -> signature.
  std::map<Va, Signature> Funcs;
  /// IAT slot VA -> signature for the imported symbol.
  std::map<Va, Signature> Externs;
  /// Call site VA -> argument prefix length (indirect calls only).
  std::map<Va, uint32_t> IndirectArgs;
  /// Call-site VA -> observed register-arg count: backstop for callees
  /// whose own signature came back empty.
  std::map<Va, uint32_t> CallsiteArgs;
  /// Call-site VA -> stack arguments stored before a call of a variadic
  /// function: the callee's stack parameters cover its widest caller.
  std::map<Va, uint32_t> CallsiteStackArgs;
  /// Import thunk start VA (`jmp [IAT slot]`) -> the IAT slot it jumps
  /// through.
  std::map<Va, Va> ImportThunks;
  /// Function start VA -> (Win64 argument slot, byte count) for each
  /// pointer parameter its entry code hands to a fixed-size `memcpy`,
  /// `memmove` or `memset` before anything else runs: rustc -O0's
  /// `Arc::new` moves its by-pointer argument with `mov rdx, rcx; mov r8d,
  /// 0x100; call memcpy`. The caller's object behind that pointer spans at
  /// least that many bytes.
  std::map<Va, std::vector<std::pair<unsigned, uint64_t>>> ArgCopies;

  const Signature *of(Va Addr) const {
    auto It = Funcs.find(Addr);
    return It == Funcs.end() ? nullptr : &It->second;
  }
};

using MaterializedFnCallback = std::function<void(
    const std::vector<Function> &Storage,
    const llvm::DenseMap<uint64_t, const Function *> &ByVa)>;

/// Compute signatures for all functions + externs (Rust
/// `sigs::analyze`). `Dis` decodes the compact `FuncRecord` instruction
/// lists back into `Instr`s; it must reference `*Prog.Img`. When
/// `OnMaterialized` is supplied and the prebuilt cache is active, it is
/// invoked before the materialized functions are released so callers can
/// reuse them without re-decoding.
Signatures analyzeSignatures(const Program &Prog, const Disasm &Dis,
                             const MaterializedFnCallback &OnMaterialized = nullptr);

} // end namespace revenant

#endif // REVENANT_ANALYSIS_SIGNATURES_H
