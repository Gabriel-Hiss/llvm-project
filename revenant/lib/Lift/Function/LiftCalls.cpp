//===- LiftCalls.cpp - call lowering for the function lifter ---------===//
//
// Direct, import and indirect calls with Win64 argument passing, tail calls
// through the caller's return shape, and callee declarations typed from the
// recovered Signature (LunaSigs; until then the Rust default of four i64
// registers + i64 return). Mirrors crates/lift calls.rs.
//
//===----------------------------------------------------------------------===//

#include "LiftState.h"
#include "revenant/Disasm/Disasm.h"
#include "revenant/IR/Contract.h"

#include "X86MCTargetDesc.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/raw_ostream.h"

namespace revenant::lift {

llvm::Type *returnType(llvm::LLVMContext &C, const RetLoc &R) {
  if (R.Float)
    return R.Bits == 32 ? llvm::Type::getFloatTy(C) : llvm::Type::getDoubleTy(C);
  if (R.Pair) {
    llvm::Type *I64 = llvm::Type::getInt64Ty(C);
    return llvm::StructType::get(C, {I64, I64});
  }
  return llvm::Type::getIntNTy(C, std::max(1u, R.Bits));
}

llvm::FunctionType *LiftState::fnType(const Signature *S) {
  llvm::SmallVector<llvm::Type *, 8> Params;
  if (S)
    for (const Param &P : S->Params)
      Params.push_back(P.Float
                           ? (P.Bits == 32
                                  ? llvm::Type::getFloatTy(Mod.getContext())
                                  : llvm::Type::getDoubleTy(Mod.getContext()))
                           : llvm::Type::getIntNTy(Mod.getContext(),
                                                   std::max(1u, P.Bits)));
  llvm::Type *Ret = llvm::Type::getVoidTy(Mod.getContext());
  if (S && S->Ret)
    Ret = returnType(Mod.getContext(), *S->Ret);
  return llvm::FunctionType::get(Ret, Params, false);
}

llvm::Value *LiftState::pairFromRegs() {
  llvm::Type *I64 = i64();
  llvm::Value *P = llvm::PoisonValue::get(
      llvm::StructType::get(Mod.getContext(), {I64, I64}));
  P = B.CreateInsertValue(P, extTo(regRead(llvm::X86::RAX), 64), 0);
  return B.CreateInsertValue(P, extTo(regRead(llvm::X86::RDX), 64), 1);
}

void LiftState::writeCallResult(llvm::Value *Result) {
  llvm::Type *Ty = Result->getType();
  if (Ty->isIntegerTy()) {
    regWrite(llvm::X86::RAX, extTo(Result, 64));
  } else if (Ty->isFloatingPointTy()) {
    llvm::Value *BC =
        B.CreateBitCast(Result, iN(Ty->getPrimitiveSizeInBits()), "cr");
    regWrite(llvm::X86::XMM0, extTo(BC, 128));
  } else if (Ty->isStructTy()) {
    regWrite(llvm::X86::RAX, B.CreateExtractValue(Result, 0));
    regWrite(llvm::X86::RDX, B.CreateExtractValue(Result, 1));
  }
}

static const llvm::MCRegister Win64Regs[4] = {llvm::X86::RCX, llvm::X86::RDX,
                                              llvm::X86::R8, llvm::X86::R9};
/// VA stored in a Control Flow Guard load-config slot, when the image
/// carries one. The lifter folds a `call [slot]`'s slot read to this
/// handler constant, so both forms must be recognized here.
static std::optional<Va> cfgHandler(const LiftState &LS,
                                    std::optional<Va> Slot) {
  if (!Slot || !LS.P.Img)
    return std::nullopt;
  if (auto H = LS.P.Img->readU64(*Slot))
    return Va(*H);
  return std::nullopt;
}

/// `call`/`jmp` target forms that hit the CFG check or dispatch wrappers:
/// the slot VA itself (`call [slot]`, `jmp [slot]`) or the stored handler
/// (`call _guard_dispatch_icall_nop`).
static bool isGuardCheck(const LiftState &LS, const Instr &I,
                         std::optional<Va> Target) {
  if (!LS.P.GuardCFCheckPtr)
    return false;
  if (I.HasMemTarget && I.MemTarget == *LS.P.GuardCFCheckPtr)
    return true;
  std::optional<Va> H = cfgHandler(LS, LS.P.GuardCFCheckPtr);
  return Target && H && *Target == *H;
}

static bool isGuardDispatch(const LiftState &LS, const Instr &I,
                            std::optional<Va> Target) {
  if (!LS.P.GuardCFDispatchPtr)
    return false;
  if (I.HasMemTarget && I.MemTarget == *LS.P.GuardCFDispatchPtr)
    return true;
  std::optional<Va> H = cfgHandler(LS, LS.P.GuardCFDispatchPtr);
  return Target && H && *Target == *H;
}

/// `ret` shaped to the caller's recovered signature. `_guard_check_icall`
/// is a nop here: `call [check]` is dropped outright and `jmp [check]`
/// becomes this return.
static void emitGuardReturn(LiftState &LS, Va At) {
  const Signature *Sig = LS.sigOf(LS.F.Start);
  if (!Sig || !Sig->Ret) {
    llvm::ReturnInst *RI = LS.B.CreateRetVoid();
    if (LS.EmitInsnVA)
      ir::setInstructionVA(*RI, At.Value);
    return;
  }
  llvm::Value *Ret;
  unsigned Bits = std::max(1u, Sig->Ret->Bits);
  if (Sig->Ret->Float) {
    Ret = LS.regRead(llvm::X86::XMM0);
    llvm::Type *Ty = Bits == 32
                         ? llvm::Type::getFloatTy(LS.Mod.getContext())
                         : llvm::Type::getDoubleTy(LS.Mod.getContext());
    Ret = LS.B.CreateBitCast(LS.extTo(Ret, Bits), Ty);
  } else if (Sig->Ret->Pair) {
    Ret = LS.pairFromRegs();
  } else {
    Ret = LS.extTo(LS.regRead(llvm::X86::RAX), Bits);
  }
  llvm::ReturnInst *RI = LS.B.CreateRet(Ret);
  if (LS.EmitInsnVA)
    ir::setInstructionVA(*RI, At.Value);
}

/// `ret` of a tail call's result in the caller's own shape. The function's
/// own return type decides: its signature can say void where the callee
/// shape (no signature: four registers in, rax out) returns a value, and
/// the reverse.
static void retTailResult(LiftState &LS, llvm::CallInst *Call) {
  llvm::Type *Own = LS.B.GetInsertBlock()->getParent()->getReturnType();
  llvm::Value *Result = Call;
  // A rax:rdx pair on one side only: the first word is rax.
  if (Result->getType()->isStructTy() && !Own->isStructTy())
    Result = LS.B.CreateExtractValue(Result, 0);
  if (Result->getType()->isPointerTy() && !Own->isPointerTy())
    Result = LS.B.CreatePtrToInt(Result, LS.i64());
  if (Own->isVoidTy()) {
    LS.B.CreateRetVoid();
  } else if (Result->getType() == Own) {
    LS.B.CreateRet(Result);
  } else if (Result->getType()->isVoidTy()) {
    LS.B.CreateRet(llvm::UndefValue::get(Own));
  } else if (auto *Pair = llvm::dyn_cast<llvm::StructType>(Own)) {
    // The callee returned one word; rdx is whatever it left, unknown here.
    llvm::Value *First = Result;
    llvm::Type *FirstTy = Pair->getElementType(0);
    if (First->getType()->isIntegerTy() && FirstTy->isIntegerTy())
      First = LS.B.CreateZExtOrTrunc(First, FirstTy);
    else
      First = llvm::UndefValue::get(FirstTy);
    LS.B.CreateRet(LS.B.CreateInsertValue(llvm::UndefValue::get(Own), First, 0));
  } else if (Own->isIntegerTy() && Result->getType()->isIntegerTy()) {
    LS.B.CreateRet(LS.B.CreateZExtOrTrunc(Result, Own));
  } else if (Own->isPointerTy() && Result->getType()->isIntegerTy()) {
    LS.B.CreateRet(
        LS.B.CreateIntToPtr(LS.B.CreateZExtOrTrunc(Result, LS.i64()), Own));
  } else if (llvm::CastInst::isBitOrNoopPointerCastable(Result->getType(), Own,
                                                        LS.Mod.getDataLayout())) {
    LS.B.CreateRet(LS.B.CreateBitOrPointerCast(Result, Own));
  } else {
    LS.B.CreateRet(llvm::UndefValue::get(Own));
  }
}

/// Shared tail of `emitIndirectTailCall`: `jmp Target` as a tail call,
/// returning the call's result in the caller's own shape.
static void emitIndirectTail(LiftState &LS, llvm::Value *TV, Va At) {
  // The callee receives the registers as they are at the jump. The own
  // signature only says which slots carry arguments: its narrow integer
  // widths (an `i8` flag parameter) and source types would truncate or
  // retype the callee's argument, so every integer slot passes 64 bits.
  const Signature *Own = LS.sigOf(LS.F.Start);
  Signature Shape;
  if (Own) {
    Shape = *Own;
    for (Param &P : Shape.Params)
      if (!P.Float) {
        P.Bits = 64;
        P.Type.clear();
      }
  } else {
    for (unsigned K = 0; K < 4; ++K)
      Shape.Params.push_back(
          {ParamLoc::reg(Win64Regs[K]), 64, false, std::nullopt});
    Shape.Ret = RetLoc{false, 64};
  }
  // Registers the jump's block sets as arguments (`mov rdx, rax; xor r8d,
  // r8d; mov r9, rdi; jmp r10` from a one-parameter function).
  if (LS.Sigs)
    if (auto It = LS.Sigs->IndirectArgs.find(At);
        It != LS.Sigs->IndirectArgs.end()) {
      size_t Regs = 0;
      for (const Param &P : Shape.Params)
        if (!P.Loc.IsStack)
          ++Regs;
      for (size_t K = Regs; K < It->second && K < 4; ++K)
        Shape.Params.insert(Shape.Params.begin() + K,
                            {ParamLoc::reg(Win64Regs[K]), 64, false,
                             std::nullopt});
    }
  const Signature *Sig = &Shape;
  llvm::FunctionType *FT = LS.fnType(Sig);
  std::vector<llvm::Value *> Args = LS.callArgs(Sig, std::nullopt, /*Tail=*/true);
  Args.resize(std::min<size_t>(Args.size(), FT->getNumParams()));
  while (Args.size() < FT->getNumParams())
    Args.push_back(llvm::UndefValue::get(LS.i64()));
  llvm::Value *FP =
      LS.B.CreateIntToPtr(TV, llvm::PointerType::getUnqual(FT), "fp");
  llvm::CallInst *Call = LS.B.CreateCall(
      FT, FP, Args, FT->getReturnType()->isVoidTy() ? "" : "itc");
  if (LS.EmitCallVA)
    ir::setInstructionVA(*Call, At.Value);
  retTailResult(LS, Call);
}

llvm::Function *LiftState::calleeFn(Va Target, const Signature *S) {
  std::string Name =
      "sub_" + llvm::formatv("{0:x}", Target.Value).str();
  // An empty recorded name must not reach sanitizeName: it returns "f", and
  // every nameless callee would then share one declaration.
  if (P.Names)
    if (auto It = P.Names->find(Target);
        It != P.Names->end() && !It->second.empty())
      Name = sanitizeName(It->second);
  if (llvm::Function *Old = Mod.getFunction(Name))
    return Old;
  const Signature *Sig = S;
  if (!Sig)
    Sig = sigOf(Target);
  auto *Callee = llvm::cast<llvm::Function>(
      Mod.getOrInsertFunction(Name, fnType(Sig)).getCallee());
  markCalleeFacts(*Callee, Target, Sig, P, Sigs);
  if (Sig && Sig->NoReturn)
    Callee->addFnAttr(llvm::Attribute::NoReturn);
  return Callee;
}

void markCalleeFacts(llvm::Function &Fn, Va Start, const Signature *Sig,
                     const Program &P, const Signatures *Sigs) {
  if (!Sigs)
    return;
  if (auto Copies = Sigs->ArgCopies.find(Start);
      Sig && Copies != Sigs->ArgCopies.end()) {
    // `<IR argument index>:<bytes>`, comma-separated.
    std::string Text;
    for (auto [Slot, Bytes] : Copies->second)
      for (size_t I = 0; I < Sig->Params.size(); ++I) {
        const ParamLoc &L = Sig->Params[I].Loc;
        if (L.IsStack || Sig->Params[I].Float || L.Reg != Win64Regs[Slot])
          continue;
        if (!Text.empty())
          Text += ',';
        Text += llvm::formatv("{0}:{1}", I, Bytes).str();
      }
    if (!Text.empty())
      Fn.addFnAttr("revenant.arg-copies", Text);
  }
  if (!P.Externs)
    return;
  auto Slot = Sigs->ImportThunks.find(Start);
  if (Slot == Sigs->ImportThunks.end())
    return;
  auto It = P.Externs->find(Slot->second);
  if (It == P.Externs->end())
    return;
  // `dll!symbol#ordinal`: the bare symbol, none for an import by ordinal.
  llvm::StringRef Sym = It->second.Name;
  if (auto [Dll, Bare] = Sym.split('!'); !Bare.empty())
    Sym = Bare;
  Sym = Sym.split('#').first;
  if (!Sym.empty())
    Fn.addFnAttr("revenant.import-thunk", Sym);
}

llvm::Function *LiftState::calleeByName(llvm::StringRef Name,
                                        const Signature *S) {
  std::string N = sanitizeName(Name);
  if (llvm::Function *Old = Mod.getFunction(N))
    return Old;
  return llvm::cast<llvm::Function>(
      Mod.getOrInsertFunction(N, fnType(S)).getCallee());
}

llvm::Function *LiftState::importCallee(const Instr &I, const Signature *&Sig,
                                        Signature &Default) {
  if (!I.HasMemTarget || !P.Externs)
    return nullptr;
  auto It = P.Externs->find(I.MemTarget);
  if (It == P.Externs->end())
    return nullptr;
  const Extern &E = It->second;
  std::string Sym = E.Name;
  std::string Dll;
  if (auto Bang = Sym.find('!'); Bang != std::string::npos) {
    Dll = Sym.substr(0, Bang);
    Sym = Sym.substr(Bang + 1);
  }
  std::string Ordinal;
  if (auto Hash = Sym.find('#'); Hash != std::string::npos) {
    Ordinal = Sym.substr(Hash + 1);
    Sym = Sym.substr(0, Hash);
  }
  // An import by ordinal has no name; sanitizeName("") would answer "f"
  // for all of them and merge unrelated imports into one declaration.
  if (Sym.empty()) {
    llvm::StringRef Stem = Dll;
    Stem.consume_back_insensitive(".dll");
    Sym = (Stem.empty() ? std::string("import") : Stem.str()) + "_ord" +
          (Ordinal.empty() ? llvm::formatv("{0:x}", I.MemTarget.Value).str()
                           : Ordinal);
  }
  Sig = nullptr;
  if (Sigs)
    if (auto S2 = Sigs->Externs.find(I.MemTarget); S2 != Sigs->Externs.end())
      Sig = &S2->second;
  if (!Sig) {
    Default = defaultCalleeSignature();
    if (E.Noreturn)
      Default.Ret.reset();
    Sig = &Default;
  }
  llvm::Function *Callee = calleeByName(Sym, Sig);
  // Imports carry the IAT slot VA per the contract.
  Callee->addFnAttr(ir::FnAttrVA,
                    llvm::formatv("0x{0:x}", I.MemTarget.Value).str());
  return Callee;
}

std::vector<llvm::Value *> LiftState::callArgs(const Signature *S,
                                              std::optional<size_t> Prefix,
                                              bool Tail) {
  std::vector<llvm::Value *> Args;
  if (S) {
    for (const Param &P : S->Params) {
      llvm::Value *V = nullptr;
      if (P.Loc.IsStack) {
        // The caller stored the argument at [rsp + StackOff - 8]; after a
        // dynamic realignment (`and rsp, -0x80`) that is the realigned
        // frame, which the static offset would miss. A tail jump hands
        // over the caller's own entry frame, which is static.
        llvm::Value *Slot =
            Tail ? framePtrOff(Stack.rspOff(CurVa, P.Loc.StackOff))
                 : rspSlot(CurVa, P.Loc.StackOff - 8);
        auto *Load = B.CreateAlignedLoad(i64(), Slot, llvm::Align(1), "sa");
        // `revenant-o0-slots` forwards the store that wrote the argument.
        Load->setMetadata("revenant.stackarg", llvm::MDNode::get(Mod.getContext(), {}));
        V = Load;
        V = extTo(V, std::min(P.Bits, 64u));
      } else if (P.Float) {
        V = regRead(P.Loc.Reg);
        llvm::Type *Ty = P.Bits == 32
                             ? llvm::Type::getFloatTy(Mod.getContext())
                             : llvm::Type::getDoubleTy(Mod.getContext());
        V = B.CreateBitCast(extTo(V, P.Bits), Ty, "f");
      } else {
        V = extTo(regRead(P.Loc.Reg), std::min(P.Bits, 64u));
      }
      Args.push_back(V);
    }
    return Args;
  }
  size_t N = Prefix.value_or(4);
  for (size_t K = 0; K < N && K < 4; ++K)
    Args.push_back(regRead(Win64Regs[K]));
  return Args;
}

void LiftState::coerceArgs(llvm::Function *F,
                           std::vector<llvm::Value *> &Args) {
  unsigned Want = F->arg_size();
  Args.resize(std::min<size_t>(Args.size(), Want));
  while (Args.size() < Want)
    Args.push_back(llvm::UndefValue::get(i64()));
  unsigned K = 0;
  for (llvm::Argument &A : F->args()) {
    llvm::Value *V = Args[K];
    llvm::Type *Want2 = A.getType();
    if (V->getType() == Want2) {
      ++K;
      continue;
    }
    if (V->getType()->isIntegerTy() && Want2->isIntegerTy())
      V = B.CreateZExtOrTrunc(V, Want2, "pa");
    else if (V->getType()->isIntegerTy() && Want2->isFloatingPointTy())
      V = B.CreateBitCast(extTo(V, Want2->getPrimitiveSizeInBits()), Want2,
                          "pa");
    else if (V->getType()->isFloatingPointTy() && Want2->isIntegerTy())
      V = B.CreateBitCast(
          V,
          llvm::IntegerType::get(Mod.getContext(),
                                 V->getType()->getPrimitiveSizeInBits()),
          "pa0"),
      V = B.CreateZExtOrTrunc(V, Want2, "pa");
    else
      V = llvm::Constant::getNullValue(Want2);
    Args[K++] = V;
  }
}

llvm::Value *LiftState::readCallerArg(int64_t Off) {
  // Incoming stack args live above entry rsp: frame offset Off counts from
  // entry rsp, and Sp0 sits at entry rsp inside the frame.
  return B.CreateAlignedLoad(i64(), framePtrOff(Off), llvm::Align(1), "sa");
}

void LiftState::emitCall(const Instr &I) {
  setVA(I.Addr);
  Va IP = I.Addr;
  // Control Flow Guard wrappers, identified by the load-config slots rather
  // than symbol names. `call [check]` is validation-only: the check handler
  // is a nop and the real `call rcx` follows, so the call itself is
  // dropped. `call [dispatch]` is an indirect call through the target in
  // rax (`_guard_dispatch_icall` ends in `jmp rax`).
  if (isGuardCheck(*this, I, std::nullopt))
    return;
  if (isGuardDispatch(*this, I, std::nullopt) ||
      (I.HasTarget && isGuardDispatch(*this, I, I.Target))) {
    llvm::Value *Ptr = regRead(llvm::X86::RAX);
    size_t Prefix = 0;
    if (Sigs)
      if (auto It = Sigs->IndirectArgs.find(IP);
          It != Sigs->IndirectArgs.end())
        Prefix = It->second;
    Signature S;
    for (size_t K = 0; K < Prefix && K < 4; ++K)
      S.Params.push_back(
          {ParamLoc::reg(Win64Regs[K]), 64, false, std::nullopt});
    S.Ret = RetLoc{false, 64};
    llvm::FunctionType *FT = fnType(&S);
    llvm::Value *FP =
        B.CreateIntToPtr(Ptr, llvm::PointerType::getUnqual(FT), "fp");
    std::vector<llvm::Value *> Args = callArgs(&S, Prefix);
    llvm::CallInst *Call = B.CreateCall(FT, FP, Args, "ic");
    if (EmitCallVA)
      ir::setInstructionVA(*Call, I.Addr.Value);
    clobberVolatile();
    regWrite(llvm::X86::RAX, extTo(Call, 64));
    Prod.reset();
    return;
  }
  if (I.HasTarget && isGuardCheck(*this, I, I.Target)) {
    // `call _guard_check_icall_nop` (a ret): same as `call [check]`, drop.
    return;
  }
  // Import through `call qword [rip+slot]`: MemTarget is the IAT slot.
  Signature ImportDefault;
  const Signature *ImportSig = nullptr;
  if (llvm::Function *Callee = importCallee(I, ImportSig, ImportDefault)) {
    std::vector<llvm::Value *> Args = callArgs(ImportSig, std::nullopt);
    coerceArgs(Callee, Args);
    llvm::CallInst *Call =
        B.CreateCall(Callee, Args,
                     Callee->getReturnType()->isVoidTy() ? "" : "c");
    if (EmitCallVA)
      ir::setInstructionVA(*Call, I.Addr.Value);
    if (llvm::StringRef(Callee->getName()) == "__security_check_cookie")
      clobberFlags();
    else
      clobberVolatile();
    writeCallResult(Call);
    Prod.reset();
    (void)IP;
    return;
  }
  if (I.HasTarget) {
    Va T = I.Target;
    const Signature *Sig = nullptr;
    Signature Default;
    Sig = sigOf(T);
    if (!Sig && P.Functions.count(T)) {
      Default = defaultCalleeSignature();
      Sig = &Default;
    }
    // Zero-param degenerate decls recover arity from the call site.
    Signature Fixed;
    if (Sig && Sig->Params.empty() && Sigs) {
      if (auto It = Sigs->CallsiteArgs.find(IP);
          It != Sigs->CallsiteArgs.end() && It->second > 0) {
        Fixed = *Sig;
        for (size_t K = 0; K < It->second && K < 4; ++K)
          Fixed.Params.push_back(
              {ParamLoc::reg(Win64Regs[K]), 64, false, std::nullopt});
        Sig = &Fixed;
      }
    }
    // A variadic callee's stack parameters cover its widest caller; this
    // site stored only its own. The rest read whatever the frame holds, so
    // they stay undefined.
    Signature Trimmed;
    if (Sig && Sig->VarArgs && Sigs)
      if (auto It = Sigs->CallsiteStackArgs.find(IP);
          It != Sigs->CallsiteStackArgs.end()) {
        Trimmed = *Sig;
        llvm::erase_if(Trimmed.Params, [&](const Param &P) {
          return P.Loc.IsStack && P.Loc.StackOff >= 0x28 + 8 * It->second;
        });
        Sig = &Trimmed;
      }
    Signature NoSig;
    if (!Sig) {
      NoSig.Ret = RetLoc{false, 64};
      Sig = &NoSig;
    }
    llvm::Function *Callee = calleeFn(T, sigOf(T));
    std::vector<llvm::Value *> Args = callArgs(Sig, std::nullopt);
    coerceArgs(Callee, Args);
    llvm::CallInst *Call =
        B.CreateCall(Callee, Args,
                     Callee->getReturnType()->isVoidTy() ? "" : "c");
    if (EmitCallVA)
      ir::setInstructionVA(*Call, I.Addr.Value);
    clobberCallee(Callee, I.Target, I.nextVa());
    writeCallResult(Call);
    Prod.reset();
    return;
  }
  // Indirect call: target from operand 0.
  auto Ops = opsOf(I);
  llvm::Value *Ptr = Ops.empty() ? ci(0) : opReadInt(I, 0, 64);
  size_t Prefix = 0;
  if (Sigs)
    if (auto It = Sigs->IndirectArgs.find(IP); It != Sigs->IndirectArgs.end())
      Prefix = It->second;
  Signature S;
  // Win64 passes argument k in rcx/rdx/r8/r9 or xmm0-3 by position. The
  // signature analysis sees the integer registers only; a virtual call
  // whose block loads a double into xmm k (nlohmann's sax `number_float`:
  // `movq xmm1, [rbx + 0xe8]; lea r8, [...]; call [rax + 0x20]`) would lose
  // it. The last write before the call (since the previous call) decides
  // each position's register.
  enum : uint8_t { Unset, Gpr, Xmm };
  uint8_t Slot[4] = {Unset, Unset, Unset, Unset};
  bool GprSeen[4] = {}, Scratch[4] = {};
  static const llvm::MCRegister Win64Xmm[4] = {llvm::X86::XMM0, llvm::X86::XMM1,
                                               llvm::X86::XMM2, llvm::X86::XMM3};
  const BlockRec *BR = nullptr;
  for (const BlockRec &Cand : F.Blocks)
    if (Cand.InstrsBegin < Cand.InstrsEnd && Cand.InstrsEnd <= Instrs.size() &&
        Instrs[Cand.InstrsBegin].Addr <= IP &&
        IP <= Instrs[Cand.InstrsEnd - 1].Addr) {
      BR = &Cand;
      break;
    }
  if (BR) {
    size_t At = BR->InstrsEnd;
    for (size_t N = BR->InstrsBegin; N < BR->InstrsEnd && N < Instrs.size(); ++N)
      if (Instrs[N].Addr == IP)
        At = N;
    // Back through the call's block, then through blocks that fall into it
    // (the double is loaded before the `jge` that guards it), up to a
    // previous call or a jump/return that ends the straight-line path.
    // Blocks are laid out in discovery order: the block falling in is the
    // one whose last instruction ends where this one starts.
    const BlockRec *Cur = BR;
    size_t N = At;
    for (unsigned Steps = 0; Cur && Steps < 64; ++Steps) {
      if (N == Cur->InstrsBegin) {
        Va Start = Instrs[Cur->InstrsBegin].Addr;
        const BlockRec *Prev = nullptr;
        for (const BlockRec &Cand : F.Blocks)
          if (Cand.InstrsBegin < Cand.InstrsEnd &&
              Cand.InstrsEnd <= Instrs.size() &&
              Instrs[Cand.InstrsEnd - 1].nextVa() == Start) {
            Prev = &Cand;
            break;
          }
        Cur = Prev;
        if (!Cur)
          break;
        N = Cur->InstrsEnd;
        continue;
      }
      const Instr &W = Instrs[--N];
      if (W.Flow == FlowKind::Call || W.Flow == FlowKind::Branch ||
          W.Flow == FlowKind::IndirectBranch || W.Flow == FlowKind::Return ||
          W.Flow == FlowKind::Trap)
        break;
      const llvm::MCInstrDesc &D = MC.MII->get(W.Inst.getOpcode());
      for (int K = 0; K < 4; ++K) {
        if (D.hasDefOfPhysReg(W.Inst, Win64Regs[K], *MC.MRI))
          GprSeen[K] = true;
        if (Slot[K] != Unset)
          continue;
        if (D.hasDefOfPhysReg(W.Inst, Win64Xmm[K], *MC.MRI)) {
          Slot[K] = Xmm;
        } else if (D.hasDefOfPhysReg(W.Inst, Win64Regs[K], *MC.MRI)) {
          Slot[K] = Gpr;
        } else if (D.mayStore()) {
          // `movaps [rsp + 0x40], xmm0` after `xorps xmm0, xmm0`: the
          // register is a copy buffer, not an argument.
          for (unsigned Op = D.getNumDefs(); Op < W.Inst.getNumOperands(); ++Op)
            if (W.Inst.getOperand(Op).isReg() && W.Inst.getOperand(Op).getReg() &&
                MC.MRI->isSubRegisterEq(Win64Xmm[K], W.Inst.getOperand(Op).getReg()))
              Scratch[K] = true;
        }
      }
    }
  }
  // A position counts as a double only with clean evidence: no integer
  // register write for it on the path, and no store reading its xmm.
  for (int K = 0; K < 4; ++K)
    if (Slot[K] == Xmm && (GprSeen[K] || Scratch[K]))
      Slot[K] = GprSeen[K] ? Gpr : Unset;
  if (llvm::is_contained(Slot, Xmm)) {
    size_t Written = 0;
    while (Written < 4 && Slot[Written] != Unset)
      ++Written;
    Prefix = std::max(Prefix, Written);
  }
  for (size_t K = 0; K < Prefix && K < 4; ++K) {
    if (Slot[K] == Xmm)
      S.Params.push_back({ParamLoc::reg(Win64Xmm[K]), 64, true, std::nullopt});
    else
      S.Params.push_back(
          {ParamLoc::reg(Win64Regs[K]), 64, false, std::nullopt});
  }
  // The outgoing stack slots the site stores (a virtual call's fifth
  // argument and on), read as the callee will: `[rsp + 0x28 + 8k]` once
  // the call pushes its return address.
  if (Sigs && Prefix == 4)
    if (auto It = Sigs->CallsiteStackArgs.find(IP);
        It != Sigs->CallsiteStackArgs.end())
      for (size_t K = 0; K < It->second; ++K)
        S.Params.push_back(
            {ParamLoc::stack(0x28 + 8 * int64_t(K)), 64, false, std::nullopt});
  S.Ret = RetLoc{false, 64};
  if (Sigs && Sigs->IndirectPairCalls.count(IP))
    S.Ret->Pair = true;
  llvm::FunctionType *FT = fnType(&S);
  llvm::Value *FP =
      B.CreateIntToPtr(Ptr, llvm::PointerType::getUnqual(FT), "fp");
  std::vector<llvm::Value *> Args = callArgs(&S, Prefix);
  llvm::CallInst *Call = B.CreateCall(FT, FP, Args, "ic");
  if (EmitCallVA)
    ir::setInstructionVA(*Call, I.Addr.Value);
  clobberVolatile();
  if (S.Ret->Pair)
    writeCallResult(Call);
  else
    regWrite(llvm::X86::RAX, extTo(Call, 64));
  Prod.reset();
}

void LiftState::emitTailCall(Va Target) {
  // The CFG dispatch handler tail-jumps to rax (`jmp rax`), so `jmp
  // [dispatch]` and `jmp _guard_dispatch_icall_nop` are tail calls through
  // rax. `jmp [check]` reaches a plain `ret`, which is the caller's own
  // return.
  if (P.GuardCFDispatchPtr &&
      (Target == *P.GuardCFDispatchPtr ||
       cfgHandler(*this, P.GuardCFDispatchPtr) == Target)) {
    emitIndirectTail(*this, regRead(llvm::X86::RAX), CurVa);
    return;
  }
  if (P.GuardCFCheckPtr &&
      (Target == *P.GuardCFCheckPtr ||
       cfgHandler(*this, P.GuardCFCheckPtr) == Target)) {
    emitGuardReturn(*this, CurVa);
    return;
  }
  const Signature *Sig = sigOf(Target);
  llvm::Function *Callee = calleeFn(Target, Sig);
  Signature Empty;
  Empty.Ret.reset();
  std::vector<llvm::Value *> Args =
      callArgs(Sig ? Sig : &Empty, std::nullopt, /*Tail=*/true);
  coerceArgs(Callee, Args);
  llvm::CallInst *Call =
      B.CreateCall(Callee, Args,
                   Callee->getReturnType()->isVoidTy() ? "" : "tc");
  if (EmitCallVA)
    ir::setInstructionVA(*Call, CurVa.Value);
  const Signature *Caller = sigOf(F.Start);
  if (Caller && Caller->Ret) {
    llvm::Type *ReturnTy = Fn.getReturnType();
    llvm::Value *RV = Call;
    if (Call->getType()->isVoidTy()) {
      RV = llvm::Constant::getNullValue(ReturnTy);
    } else if (Call->getType() != ReturnTy && (ReturnTy->isStructTy() ||
                                               Call->getType()->isStructTy())) {
      // A pair on either side: go through the registers both shapes name.
      writeCallResult(Call);
      if (ReturnTy->isStructTy())
        RV = pairFromRegs();
      else if (ReturnTy->isIntegerTy())
        RV = B.CreateZExtOrTrunc(regRead(llvm::X86::RAX), ReturnTy, "tr");
      else
        RV = llvm::Constant::getNullValue(ReturnTy);
    } else if (Call->getType() != ReturnTy) {
      if (Call->getType()->isFloatingPointTy() &&
          ReturnTy->isFloatingPointTy()) {
        RV = B.CreateFPCast(Call, ReturnTy, "tr");
      } else {
        // Tail thunks can have a different recovered return type from the
        // callee. Preserve floating-point result bits before adapting the
        // width, just as regular calls write them to XMM0.
        if (Call->getType()->isFloatingPointTy())
          RV = B.CreateBitCast(
              RV, iN(Call->getType()->getPrimitiveSizeInBits()), "tr");
        llvm::Type *IntTy =
            ReturnTy->isFloatingPointTy()
                ? iN(ReturnTy->getPrimitiveSizeInBits())
                : ReturnTy;
        RV = B.CreateZExtOrTrunc(RV, IntTy, "tr");
        if (ReturnTy->isFloatingPointTy())
          RV = B.CreateBitCast(RV, ReturnTy, "trf");
      }
    }
    B.CreateRet(RV);
  } else {
    B.CreateRetVoid();
  }
}

void LiftState::emitIndirectTailCall(const Instr &I) {
  setVA(I.Addr);
  // `jmp [dispatch]` tail-calls the target in rax; `jmp [check]` runs the
  // nop check handler's `ret`.
  if (isGuardDispatch(*this, I, std::nullopt)) {
    emitIndirectTail(*this, regRead(llvm::X86::RAX), I.Addr);
    return;
  }
  if (isGuardCheck(*this, I, std::nullopt)) {
    emitGuardReturn(*this, I.Addr);
    return;
  }
  // `jmp qword [IAT slot]`: a tail call of the import itself.
  Signature ImportDefault;
  const Signature *ImportSig = nullptr;
  if (llvm::Function *Callee = importCallee(I, ImportSig, ImportDefault)) {
    std::vector<llvm::Value *> Args =
        callArgs(ImportSig, std::nullopt, /*Tail=*/true);
    coerceArgs(Callee, Args);
    llvm::CallInst *Call = B.CreateCall(
        Callee, Args, Callee->getReturnType()->isVoidTy() ? "" : "itc");
    if (EmitCallVA)
      ir::setInstructionVA(*Call, I.Addr.Value);
    retTailResult(*this, Call);
    return;
  }
  auto Ops = opsOf(I);
  llvm::Value *TV = Ops.empty() ? ci(0) : opReadInt(I, 0, 64);
  emitIndirectTail(*this, TV, I.Addr);
}

} // namespace revenant::lift
