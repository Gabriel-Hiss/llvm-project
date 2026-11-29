//===- unittests/Lift/LiftTest.cpp - function lifter checks -------------===//
//
// Lift a hand-built leaf function over real c-o0.exe bytes: decode the
// first pdata function's entry bytes linearly into one block, lift with the
// function lifter, and check LLVM verification plus the IR contract
// (revenant.va on the function, bb_<VA> blocks, !revenant.va on every
// instruction, cleanup pipeline still verifying).
//
//===----------------------------------------------------------------------===//

#include "LiftTestUtil.h"
#include "revenant/Analysis/Analysis.h"
#include "revenant/Analysis/Signatures.h"
#include "revenant/Disasm/Disasm.h"
#include "revenant/IR/Contract.h"
#include "revenant/Lift/LiftFunction.h"
#include "revenant/Object/PeFile.h"
#include "revenant/Target/TargetHooks.h"
#include "X86MCTargetDesc.h"

 #include "gtest/gtest.h"

#include <cstdlib>
#include <map>
#include <set>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/Error.h"
#include "llvm/IR/Constants.h"
#include "llvm/Support/MemoryBuffer.h"

// revenant::Function/BasicBlock collide with llvm::Function/BasicBlock;
// qualify every LLVM type below.

namespace {
using namespace revenant;
using lifttest::emptyProgram;
using lifttest::singleBlockFunc;


struct Fixture {
  std::unique_ptr<llvm::MemoryBuffer> Buf;
  std::optional<PeFile> Pe;
  std::optional<Disasm> Dis;
};

static std::optional<Fixture> open(llvm::StringRef Path) {
  Fixture F;
  auto Buf = llvm::MemoryBuffer::getFile(Path);
  if (!Buf)
    return std::nullopt;
  F.Buf = std::move(*Buf);
  llvm::StringRef Data = F.Buf->getBuffer();
  auto Pe = PeFile::parse(llvm::ArrayRef<uint8_t>(
      reinterpret_cast<const uint8_t *>(Data.data()), Data.size()));
  if (!Pe) {
    consumeError(Pe.takeError());
    return std::nullopt;
  }
  F.Pe = std::move(*Pe);
  auto D = Disasm::create(*F.Pe->Img);
  if (!D) {
    consumeError(D.takeError());
    return std::nullopt;
  }
  F.Dis = std::move(*D);
  return F;
}

// Linearly decode up to Max instructions from Start; stop at ret/jmp.
static std::vector<Instr> linearBlock(const Disasm &D, Va Start,
                                      size_t Max = 24) {
  std::vector<Instr> Out;
  Va Ip = Start;
  for (size_t K = 0; K < Max; ++K) {
    auto I = D.decodeOne(Ip);
    if (!I)
      break;
    FlowKind Fl = I->Flow;
    Out.push_back(std::move(*I));
    Ip = Out.back().nextVa();
    if (Fl == FlowKind::Return || Fl == FlowKind::Branch ||
        Fl == FlowKind::IndirectBranch || Fl == FlowKind::Trap)
      break;
  }
  return Out;
}

TEST(LiftFunction, LeafBlockOverRealBytes) {
  auto Fx = open(REVENANT_TEST_C_O0);
  ASSERT_TRUE(Fx.has_value());
  ASSERT_FALSE(Fx->Pe->Pdata.empty());
  Va Start = Fx->Pe->Pdata.front().Begin;

  std::vector<Instr> Block = linearBlock(*Fx->Dis, Start);
  ASSERT_GE(Block.size(), 2u);

  Program P = emptyProgram(Fx->Pe->Img);
  FuncRecord R = singleBlockFunc(P, Block);

  llvm::LLVMContext C;
  llvm::Module M("lift_test", C);
  auto Lifted = lift::liftFunction(M, P, R, *Fx->Dis, nullptr, nullptr,
                                   /*RunPasses=*/false);
  if (!Lifted)
    FAIL() << toString(Lifted.takeError());
  EXPECT_FALSE(verifyModule(M, &llvm::errs()));

  // Contract: function VA attr, bb_<VA> entry block, provenance on
  // every instruction.
  EXPECT_TRUE(Lifted->Fn->hasFnAttribute("revenant.va"));
  ASSERT_FALSE(Lifted->Fn->empty());
  EXPECT_TRUE(Lifted->Fn->front().getName().starts_with("bb_"));
  for (const llvm::BasicBlock &BB : *Lifted->Fn) {
    EXPECT_TRUE(BB.hasName());
    for (const llvm::Instruction &I : BB)
      EXPECT_TRUE(ir::getInstructionVA(I).has_value())
          << "missing !revenant.va in " << BB.getName().str();
  }

  // Opaque callees (if any) are declares with the marker on call sites.
  for (const llvm::Function &Fn : M.functions()) {
    if (!ir::isOpaqueAsmCallee(Fn))
      continue;
    EXPECT_TRUE(Fn.isDeclaration());
    EXPECT_FALSE(Fn.hasFnAttribute("revenant.va"));
  }
  unsigned Diags = ir::verifyModuleContract(
      M, [&](ir::ContractSeverity, llvm::StringRef) {});
  // liftFunction sets triple/datalayout/lang, so expect zero violations.
  EXPECT_EQ(Diags, 0u);
}

TEST(LiftFunction, TailThunkWithDifferentlyTypedReturnVerifies) {
  auto Fx = open(REVENANT_TEST_PARITY "/fmt-cl-o2gl/fmt-cl-o2gl.exe");
  ASSERT_TRUE(Fx.has_value());
  Program P = analyze(*Fx->Pe, *createX86TargetHooks());
  const Va Thunk(0x14007AA00);
  const Va Callee(0x1400FD430);
  ASSERT_TRUE(P.Functions.count(Thunk));
  ASSERT_TRUE(P.Functions.count(Callee));

  lift::Signatures Sigs;
  Sigs.Funcs[Thunk].Ret = lift::RetLoc{false, 64};
  Sigs.Funcs[Callee].Ret = lift::RetLoc{true, 64};
  llvm::LLVMContext C;
  llvm::Module M("tail_return", C);
  auto Lifted = lift::liftFunction(M, P, P.Functions.at(Thunk), *Fx->Dis,
                                   &Sigs, nullptr, /*RunPasses=*/false);
  if (!Lifted)
    FAIL() << toString(Lifted.takeError());
  EXPECT_TRUE(Lifted->Fn->getReturnType()->isIntegerTy(64));
  const auto *Ret =
      llvm::dyn_cast<llvm::ReturnInst>(Lifted->Fn->back().getTerminator());
  ASSERT_NE(Ret, nullptr);
  EXPECT_TRUE(llvm::isa<llvm::BitCastInst>(Ret->getReturnValue()));
  EXPECT_FALSE(verifyModule(M, &llvm::errs()));
}

TEST(LiftFunction, FloatTailThunkFromIntegerCalleeVerifies) {
  auto Fx = open(REVENANT_TEST_PARITY "/spdlog-gcc-o0/spdlog-gcc-o0.exe");
  ASSERT_TRUE(Fx.has_value());
  Program P = analyze(*Fx->Pe, *createX86TargetHooks());
  const Va Thunk(0x1400C0170);
  const Va Callee(0x1400BEE00);
  ASSERT_TRUE(P.Functions.count(Thunk));
  ASSERT_TRUE(P.Functions.count(Callee));

  lift::Signatures Sigs;
  Sigs.Funcs[Thunk].Ret = lift::RetLoc{true, 32};
  Sigs.Funcs[Callee].Ret = lift::RetLoc{false, 64};
  llvm::LLVMContext C;
  llvm::Module M("float_tail_return", C);
  auto Lifted = lift::liftFunction(M, P, P.Functions.at(Thunk), *Fx->Dis,
                                   &Sigs, nullptr, /*RunPasses=*/false);
  if (!Lifted)
    FAIL() << toString(Lifted.takeError());
  EXPECT_TRUE(Lifted->Fn->getReturnType()->isFloatTy());
  const auto *Ret =
      llvm::dyn_cast<llvm::ReturnInst>(Lifted->Fn->back().getTerminator());
  ASSERT_NE(Ret, nullptr);
  EXPECT_TRUE(llvm::isa<llvm::BitCastInst>(Ret->getReturnValue()));
  EXPECT_FALSE(verifyModule(M, &llvm::errs()));
}


TEST(LiftFunction, CleanupPipelineVerifies) {
  auto Fx = open(REVENANT_TEST_C_O0);
  ASSERT_TRUE(Fx.has_value());
  ASSERT_FALSE(Fx->Pe->Pdata.empty());
  Va Start = Fx->Pe->Pdata.front().Begin;
  std::vector<Instr> Block = linearBlock(*Fx->Dis, Start);
  ASSERT_GE(Block.size(), 2u);

  Program P = emptyProgram(Fx->Pe->Img);
  FuncRecord R = singleBlockFunc(P, Block);

  llvm::LLVMContext C;
  llvm::Module M("lift_cleanup", C);
  auto Lifted = lift::liftFunction(M, P, R, *Fx->Dis, nullptr, nullptr,
                                   /*RunPasses=*/true);
  if (!Lifted)
    FAIL() << toString(Lifted.takeError());
  EXPECT_FALSE(verifyModule(M, &llvm::errs()));
}

TEST(LiftFunction, FullCfgCorpusSamplesVerify) {
  // The five-binary matrix plus the binaries behind earlier lifter crashes
  // (entry block that is a branch target; invalid casts in Rust code).
  const struct {
    const char *Name;
    const char *Path;
  } Inputs[] = {
      {"c-o0", REVENANT_TEST_C_O0},
      {"c-o2", REVENANT_TEST_C_O2},
      {"cpp-o2", REVENANT_TEST_CPP_O2},
      {"c-clang-o2", REVENANT_TEST_C_CLANG_O2},
      {"c-gcc-o2", REVENANT_TEST_C_GCC_O2},
      {"json-cl-o2", REVENANT_TEST_PARITY "/json-cl-o2/json-cl-o2.exe"},
      {"rust-o0", REVENANT_TEST_PARITY "/rust-o0/corpus_rust.exe"},
      {"rust-o3", REVENANT_TEST_PARITY "/rust-o3/corpus_rust.exe"}};
  const char *Only = std::getenv("REVENANT_LIFT_ONLY");
  const char *DumpVa = std::getenv("REVENANT_LIFT_DUMP_VA");
  const bool Verbose = std::getenv("REVENANT_LIFT_VERBOSE") != nullptr;
  // REVENANT_LIFT_EXE=<pe> lifts one more binary (named "extra").
  std::vector<std::pair<std::string, std::string>> All;
  for (const auto &In : Inputs)
    All.push_back({In.Name, In.Path});
  if (const char *Extra = std::getenv("REVENANT_LIFT_EXE"))
    All.push_back({"extra", Extra});
  for (const auto &Input : All) {
    if (Only && llvm::StringRef(Only) != Input.first)
      continue;
    auto Fx = open(Input.second);
    ASSERT_TRUE(Fx.has_value()) << Input.second;
    auto Hooks = createX86TargetHooks();
    Program P = analyze(*Fx->Pe, *Hooks);
    ASSERT_FALSE(P.Functions.empty()) << Input.first;

    llvm::LLVMContext C;
    llvm::Module M(Input.first, C);
    std::map<std::string, unsigned> LiftErrors;
    std::map<std::string, unsigned> VerifierErrors;
    std::map<std::string, unsigned> Fallbacks;
    unsigned Verified = 0;
    unsigned LiftFailed = 0;
    for (const auto &[Start, Record] : P.Functions) {
      if (Verbose)
        llvm::errs() << "lift " << llvm::utohexstr(Start.Value) << "\n";
      auto Lifted = lift::liftFunction(M, P, Record, *Fx->Dis, nullptr,
                                       nullptr, /*RunPasses=*/false);
      if (!Lifted) {
        std::string Message = toString(Lifted.takeError());
        llvm::StringRef Ref(Message);
        std::string Category =
            Ref.contains("inconsistent rsp delta") ? "stack-delta"
            : Ref.contains("decode")              ? "decode"
                                                   : "other";
        if (Ref.contains("LLVM verification failed") ||
            (Verbose && Ref.contains("inconsistent rsp"))) {
          for (const BlockRec &BR : Record.Blocks) {
            llvm::errs() << "    block " << BR.startVa(*P.Img) << "\n";
            for (size_t N = BR.InstrsBegin; N < BR.InstrsEnd; ++N) {
              auto I = Fx->Dis->decodeOne(
                  P.Img->Base.wrappingAdd(Record.InstrRvas[N]));
              if (I)
                llvm::errs() << "      " << Fx->Dis->format(*I) << "\n";
            }
          }
        }
        ++LiftErrors[Category];
        llvm::errs() << "  lift-failure at " << Start.Value << ": "
                     << Message << "\n";
        ++LiftFailed;
        continue;
      }
      for (const auto &[VA, Text] : Lifted->AsmFallbacks) {
        llvm::StringRef S(Text);
        ++Fallbacks[S.take_front(S.find(" (")).trim().lower()];
      }
      if (llvm::verifyFunction(*Lifted->Fn, &llvm::errs())) {
        ++VerifierErrors["function-verifier"];
        llvm::errs() << "  verify-failure at " << Start.Value << "\n";
        continue;
      }
      ++Verified;
    }
    if (DumpVa) {
      uint64_t Want = 0;
      llvm::StringRef(DumpVa).getAsInteger(16, Want);
      uint64_t Best = 0;
      for (const auto &[Start, Record] : P.Functions)
        if (Start.Value <= Want)
          Best = Start.Value;
      for (llvm::Function &Fn : M)
        if (!Fn.isDeclaration() &&
            revenant::ir::getFunctionVA(Fn).value_or(0) == Best)
          Fn.print(llvm::errs());
    }
    bool ModuleVerified = !verifyModule(M, &llvm::errs());
    unsigned Total = P.Functions.size();
    llvm::errs() << Input.first << ": " << Verified << "/" << Total
                 << " functions verified; lift failures=" << LiftFailed
                 << "; module verifier=" << (ModuleVerified ? "pass" : "fail")
                 << "\n";
    for (const auto &[Category, Count] : LiftErrors)
      llvm::errs() << "  lift-error " << Category << ": " << Count << "\n";
    for (const auto &[Category, Count] : VerifierErrors)
      llvm::errs() << "  verify-error " << Category << ": " << Count << "\n";
    for (const auto &[Mnemonic, Count] : Fallbacks)
      llvm::errs() << "  opaque " << Mnemonic << ": " << Count << "\n";
    EXPECT_TRUE(ModuleVerified) << Input.first;
    EXPECT_GE(Verified * 100, Total * 99) << Input.first;
  }
}

TEST(LiftFunction, SoftwareInterruptsLift) {
  // `int imm8` lifts to a call of llvm.x86.int(vector): int3 is vector 3,
  // int 0x29 (__fastfail) additionally marks the call site noreturn.
  const uint8_t Code[] = {0xCD, 0x29, 0xCC, 0xC3}; // int 0x29; int3; ret
  auto Img = std::make_shared<Image>();
  Img->Base = Va(0x140000000);
  Section Sec;
  Sec.Name = ".text";
  Sec.SecVa = Va(0x140001000);
  Sec.Vsize = sizeof(Code);
  Sec.Data.assign(Code, Code + sizeof(Code));
  Sec.Flags = SectionFlags::rx();
  Img->Sections.push_back(Sec);
  auto D = Disasm::create(*Img);
  ASSERT_FALSE(!D) << toString(D.takeError());
  std::vector<Instr> Block =
      D->decodeSlice(Sec.SecVa, llvm::ArrayRef(Code, sizeof(Code)));
  ASSERT_EQ(Block.size(), 3u);

  Program P = emptyProgram(Img);
  FuncRecord R = singleBlockFunc(P, Block);
  llvm::LLVMContext C;
  llvm::Module M("int_trap", C);
  auto Lifted = lift::liftFunction(M, P, R, *D, nullptr, nullptr,
                                   /*RunPasses=*/false);
  ASSERT_FALSE(!Lifted) << toString(Lifted.takeError());

  const llvm::Function *IntDecl = M.getFunction("llvm.x86.int");
  ASSERT_NE(IntDecl, nullptr) << "no llvm.x86.int declaration";
  std::vector<const llvm::CallInst *> Calls;
  for (const llvm::User *U : IntDecl->users())
    if (const auto *CI = llvm::dyn_cast<llvm::CallInst>(U))
      Calls.push_back(CI);
  ASSERT_EQ(Calls.size(), 2u);
  auto VectorOf = [](const llvm::CallInst *CI) {
    const auto *Imm =
        llvm::dyn_cast<llvm::ConstantInt>(CI->getArgOperand(0));
    return Imm ? Imm->getZExtValue() : ~0ull;
  };
  const llvm::CallInst *FastFail = nullptr;
  const llvm::CallInst *DebugTrap = nullptr;
  for (const llvm::CallInst *CI : Calls) {
    if (VectorOf(CI) == 0x29)
      FastFail = CI;
    if (VectorOf(CI) == 3)
      DebugTrap = CI;
  }
  ASSERT_NE(FastFail, nullptr);
  ASSERT_NE(DebugTrap, nullptr);
  EXPECT_TRUE(FastFail->doesNotReturn());
  EXPECT_FALSE(DebugTrap->doesNotReturn());
}

TEST(LiftFunction, Ud2IsTrapUnlessItFollowsACall) {
  // Windows targets lower IR `unreachable` to ud2, so ud2 after a call is
  // the unreachable behind a noreturn callee; any other ud2 is llvm.trap.
  auto Lift = [](llvm::ArrayRef<uint8_t> Code, size_t Count, llvm::LLVMContext &C) {
    auto Img = std::make_shared<Image>();
    Img->Base = Va(0x140000000);
    Section Sec;
    Sec.Name = ".text";
    Sec.SecVa = Va(0x140001000);
    Sec.Vsize = Code.size();
    Sec.Data.assign(Code.begin(), Code.end());
    Sec.Flags = SectionFlags::rx();
    Img->Sections.push_back(Sec);
    auto D = Disasm::create(*Img);
    EXPECT_FALSE(!D);
    std::vector<Instr> Block = D->decodeSlice(Sec.SecVa, Code);
    EXPECT_EQ(Block.size(), Count);
    Program P = emptyProgram(Img);
    FuncRecord R = singleBlockFunc(P, Block);
    auto M = std::make_unique<llvm::Module>("ud2", C);
    auto Lifted = lift::liftFunction(*M, P, R, *D, nullptr, nullptr, /*RunPasses=*/false);
    EXPECT_FALSE(!Lifted);
    if (!Lifted)
      consumeError(Lifted.takeError());
    return M;
  };
  auto Traps = [](const llvm::Module &M) {
    const llvm::Function *T = M.getFunction("llvm.trap");
    return T ? T->getNumUses() : 0u;
  };
  llvm::LLVMContext C;
  const uint8_t Own[] = {0x31, 0xC0, 0x0F, 0x0B}; // xor eax, eax; ud2
  EXPECT_EQ(Traps(*Lift(Own, 2, C)), 1u);
  const uint8_t AfterCall[] = {0xFF, 0xD0, 0x0F, 0x0B}; // call rax; ud2
  EXPECT_EQ(Traps(*Lift(AfterCall, 2, C)), 0u);
}

/// A one-block function at 0x140001000 over `Code`, decoded to `Count`
/// instructions and lifted with `Sigs`.
static std::unique_ptr<llvm::Module>
liftCode(llvm::ArrayRef<uint8_t> Code, size_t Count, llvm::LLVMContext &C,
         const lift::Signatures *Sigs, bool RunPasses) {
  auto Img = std::make_shared<Image>();
  Img->Base = Va(0x140000000);
  Section Sec;
  Sec.Name = ".text";
  Sec.SecVa = Va(0x140001000);
  Sec.Vsize = Code.size();
  Sec.Data.assign(Code.begin(), Code.end());
  Sec.Flags = SectionFlags::rx();
  Img->Sections.push_back(Sec);
  auto D = Disasm::create(*Img);
  EXPECT_FALSE(!D);
  std::vector<Instr> Block = D->decodeSlice(Sec.SecVa, Code);
  EXPECT_EQ(Block.size(), Count);
  Program P = emptyProgram(Img);
  FuncRecord R = singleBlockFunc(P, Block);
  auto M = std::make_unique<llvm::Module>("code", C);
  auto Lifted = lift::liftFunction(*M, P, R, *D, Sigs, nullptr, RunPasses);
  EXPECT_FALSE(!Lifted);
  if (!Lifted)
    consumeError(Lifted.takeError());
  return M;
}

TEST(LiftFunction, LockPrefixMakesTheUpdateAtomic) {
  // The disassembler folds F0 into the instruction it locks, so the lock
  // arrives as a flag on `add qword ptr [rcx], 1`, not as its own prefix.
  llvm::LLVMContext C;
  const uint8_t Code[] = {0xF0, 0x48, 0x83, 0x01, 0x01, 0xC3};
  auto M = liftCode(Code, 2, C, nullptr, /*RunPasses=*/false);
  unsigned Atomic = 0;
  for (const llvm::Function &F : *M)
    for (const llvm::BasicBlock &BB : F)
      for (const llvm::Instruction &I : BB)
        if (auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(&I))
          Atomic += RMW->getOperation() == llvm::AtomicRMWInst::Add;
  EXPECT_EQ(Atomic, 1u);
}

TEST(LiftFunction, PairReturnHandsTheSecondWordToRdx) {
  // rustc returns scalar pairs in rax:rdx. `call f; mov rax, rdx; ret`
  // returns the second word of f's result.
  llvm::LLVMContext C;
  const uint8_t Code[] = {0xE8, 0x00, 0x00, 0x00, 0x00, // call 0x140001005
                          0x48, 0x89, 0xD0,             // mov rax, rdx
                          0xC3};                        // ret
  lift::Signatures Sigs;
  lift::Signature Callee;
  Callee.Ret = lift::RetLoc{false, 64, true};
  Sigs.Funcs.emplace(Va(0x140001005), Callee);
  lift::Signature Caller;
  Caller.Ret = lift::RetLoc{false, 64};
  Sigs.Funcs.emplace(Va(0x140001000), Caller);
  auto M = liftCode(Code, 3, C, &Sigs, /*RunPasses=*/true);
  ASSERT_FALSE(verifyModule(*M, &llvm::errs()));
  const llvm::ReturnInst *Ret = nullptr;
  for (const llvm::Function &F : *M)
    for (const llvm::BasicBlock &BB : F)
      if (auto *R = llvm::dyn_cast<llvm::ReturnInst>(BB.getTerminator()))
        Ret = R;
  ASSERT_NE(Ret, nullptr);
  auto *Second = llvm::dyn_cast<llvm::ExtractValueInst>(Ret->getReturnValue());
  ASSERT_NE(Second, nullptr);
  EXPECT_EQ(Second->getIndices()[0], 1u);
  EXPECT_TRUE(llvm::isa<llvm::CallInst>(Second->getAggregateOperand()));
}

TEST(LiftFunction, CalleeClobberPreservesLoopIv) {
  // c-gcc-o2 map_call_vec (0x140001ea0) keeps its loop induction variable in
  // r8/r9 across a call to the local leaf sub_140001cc0, which only writes
  // eax/ecx. A call that clobbered every volatile register would leave the
  // loop's `cmp r8, r9` branch condition undefined.
  auto Fx = open(REVENANT_TEST_C_GCC_O2);
  ASSERT_TRUE(Fx.has_value());
  auto Hooks = createX86TargetHooks();
  Program P = analyze(*Fx->Pe, *Hooks);
  Va Start(0x140001ea0);
  auto It = P.Functions.find(Start);
  ASSERT_NE(It, P.Functions.end()) << "map_call_vec not recovered";

  llvm::LLVMContext C;
  llvm::Module M("callee_clobber", C);
  auto Lifted = lift::liftFunction(M, P, It->second, *Fx->Dis, nullptr,
                                   nullptr, /*RunPasses=*/false);
  ASSERT_FALSE(!Lifted) << toString(Lifted.takeError());
  ASSERT_FALSE(verifyModule(M, &llvm::errs()));

  // The call to the leaf must not store undef into r8/r9 (the loop IV).
  const llvm::Function *Leaf = M.getFunction("sub_140001CC0");
  ASSERT_NE(Leaf, nullptr);
  for (const llvm::User *U : Leaf->users())
    if (const auto *CI = llvm::dyn_cast<llvm::CallInst>(U))
      for (const llvm::User *CU : CI->users())
        if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(CU))
          ASSERT_FALSE(llvm::isa<llvm::UndefValue>(SI->getValueOperand()))
              << "call clobbered a register the leaf does not write";

  // No conditional branch may test an undefined condition.
  for (const llvm::BasicBlock &BB : *Lifted->Fn)
    if (const auto *BI = llvm::dyn_cast<llvm::BranchInst>(BB.getTerminator()))
      if (BI->isConditional())
        ASSERT_FALSE(llvm::isa<llvm::UndefValue>(BI->getCondition()))
            << "branch on undef in " << BB.getName().str();
}

TEST(LiftFunction, WhileLoopKeepsDistinctSuccessors) {
  // c-o2 fn 0x1400015a0: the bb_1400015e0 while-loop block once ended in a
  // `br i1` with identical successors (the loop's `cmp ecx, 5 / jg` exit
  // condition was dropped). The loop must keep a real exit comparison to
  // two different blocks.
  auto Fx = open(REVENANT_TEST_C_O2);
  ASSERT_TRUE(Fx.has_value());
  auto Hooks = createX86TargetHooks();
  Program P = analyze(*Fx->Pe, *Hooks);
  Va Start(0x1400015a0);
  auto It = P.Functions.find(Start);
  ASSERT_NE(It, P.Functions.end()) << "fn 0x1400015a0 not recovered";

  llvm::LLVMContext C;
  llvm::Module M("while_loop_exit", C);
  auto Lifted = lift::liftFunction(M, P, It->second, *Fx->Dis, nullptr,
                                   nullptr, /*RunPasses=*/false);
  ASSERT_FALSE(!Lifted) << toString(Lifted.takeError());
  ASSERT_FALSE(verifyModule(M, &llvm::errs()));

  const llvm::BasicBlock *Loop = nullptr;
  for (const llvm::BasicBlock &BB : *Lifted->Fn)
    if (BB.getName() == "bb_1400015e0")
      Loop = &BB;
  ASSERT_NE(Loop, nullptr) << "loop block bb_1400015e0 missing";
  const auto *BI = llvm::dyn_cast<llvm::BranchInst>(Loop->getTerminator());
  ASSERT_NE(BI, nullptr);
  ASSERT_TRUE(BI->isConditional())
      << "loop block lost its exit condition";
  EXPECT_NE(BI->getSuccessor(0), BI->getSuccessor(1))
      << "loop block branches to the same block twice";
  ASSERT_FALSE(llvm::isa<llvm::UndefValue>(BI->getCondition()))
      << "loop exit condition is undef";
}

/// Analysis signatures in the lifter's form, as the driver feeds them.
static lift::Signatures toLiftSigs(const Signatures &Full) {
  auto Convert = [](const auto &S) {
    lift::Signature LS;
    for (const Param &Pm : S.Params)
      LS.Params.push_back({lift::ParamLoc::reg(Pm.Loc.Reg), Pm.Bits,
                           Pm.Float, std::nullopt});
    if (S.HasRet)
      LS.Ret = lift::RetLoc{S.Ret.Float, S.Ret.Bits};
    LS.Source = lift::SigSource::Inferred;
    return LS;
  };
  lift::Signatures Sigs;
  for (const auto &[At, S] : Full.Funcs)
    Sigs.Funcs.emplace(At, Convert(S));
  for (const auto &[At, S] : Full.Externs)
    Sigs.Externs.emplace(At, Convert(S));
  for (const auto &[At, N] : Full.CallsiteArgs)
    Sigs.CallsiteArgs.emplace(At, N);
  for (const auto &[At, N] : Full.IndirectArgs)
    Sigs.IndirectArgs.emplace(At, N);
  return Sigs;
}

TEST(LiftFunction, CondBranchToTailCallKeepsBothArms) {
  // c-o2gl 0x14003fc90 is `cmp [rcx+0x28],0; je sub_14003FCA0; ret`:
  // the taken edge is a TailCall edge to a foreign function start. The
  // CondBranch handler used to skip TailCall edges, so only the
  // fall-through arm survived and the lifted body always fell through
  // (WRONG CODE). Both arms must be kept: a condbr whose taken side
  // calls the tail-call target and returns.
  auto Fx = open(REVENANT_TEST_PARITY "/c-o2gl/c-o2gl.exe");
  ASSERT_TRUE(Fx.has_value()) << "c-o2gl binary missing";
  auto Hooks = createX86TargetHooks();
  Program P = analyze(*Fx->Pe, *Hooks);
  auto It = P.Functions.find(Va(0x14003FC90));
  ASSERT_NE(It, P.Functions.end()) << "0x14003fc90 not recovered";

  llvm::LLVMContext C;
  llvm::Module M("cond_tailcall", C);
  Signatures Full = analyzeSignatures(P, *Fx->Dis);
  lift::Signatures Sigs = toLiftSigs(Full);
  auto Lifted = lift::liftFunction(M, P, It->second, *Fx->Dis, &Sigs,
                                   nullptr, /*RunPasses=*/false);
  ASSERT_FALSE(!Lifted) << toString(Lifted.takeError());
  ASSERT_FALSE(verifyModule(M, &llvm::errs()));

  const llvm::BranchInst *Cond = nullptr;
  const llvm::CallInst *Tail = nullptr;
  for (const llvm::BasicBlock &BB : *Lifted->Fn) {
    if (const auto *BI =
            llvm::dyn_cast<llvm::BranchInst>(BB.getTerminator()))
      if (BI->isConditional())
        Cond = BI;
    for (const llvm::Instruction &Ins : BB)
      if (const auto *CI = llvm::dyn_cast<llvm::CallInst>(&Ins))
        if (CI->getCalledFunction() &&
            CI->getCalledFunction()->getName() == "sub_14003FCA0")
          Tail = CI;
  }
  ASSERT_NE(Cond, nullptr) << "jcc lowered to an unconditional branch";
  ASSERT_NE(Tail, nullptr)
      << "tail-call arm lost: je target never called";
  EXPECT_TRUE(Tail->getParent()->getTerminator() &&
              llvm::isa<llvm::ReturnInst>(
                  Tail->getParent()->getTerminator()))
      << "tail-call arm must return, not fall through";
}


TEST(LiftFunction, RecursiveLeafPreservesSiblingRegs) {
  // c-gcc-o2 main calls fib (0x140001af0, directly recursive) then call_ptr
  // (0x140001b40). gcc passes edx=9/r8d=4 through fib, which never writes
  // them. The clobber scan must tolerate the self-call instead of
  // undefining every volatile register, or call_ptr loses two arguments.
  auto Fx = open(REVENANT_TEST_C_GCC_O2);
  ASSERT_TRUE(Fx.has_value());
  auto Hooks = createX86TargetHooks();
  Program P = analyze(*Fx->Pe, *Hooks);
  Va Start(0x140003b00);
  auto It = P.Functions.find(Start);
  ASSERT_NE(It, P.Functions.end()) << "main 0x140003b00 not recovered";

  llvm::LLVMContext C;
  llvm::Module M("recursive_clobber", C);
  // call_ptr's production signature (3x i32, i64 return): with null Sigs
  // the decl comes back zero-param and coerceArgs truncates every argument
  // away, which would make the loop below vacuous.
  lift::Signatures Sigs;
  lift::Signature B40;
  B40.Params = {{lift::ParamLoc::reg(llvm::X86::RCX), 32, false, std::nullopt},
                {lift::ParamLoc::reg(llvm::X86::RDX), 32, false, std::nullopt},
                {lift::ParamLoc::reg(llvm::X86::R8), 32, false, std::nullopt}};
  B40.Ret = lift::RetLoc{false, 64};
  Sigs.Funcs.emplace(Va(0x140001b40), B40);
  // Cleanup (mem2reg) must run: without it clobbered registers read back
  // as loads of undef stores, and the undef below is invisible.
  auto Lifted = lift::liftFunction(M, P, It->second, *Fx->Dis, &Sigs,
                                   nullptr, /*RunPasses=*/true);
  ASSERT_FALSE(!Lifted) << toString(Lifted.takeError());
  ASSERT_FALSE(verifyModule(M, &llvm::errs()));

  const llvm::Function *CallPtr = M.getFunction("sub_140001B40");
  ASSERT_NE(CallPtr, nullptr) << "no call_ptr declaration";
  bool FoundCall = false;
  for (const llvm::User *U : CallPtr->users())
    if (const auto *CI = llvm::dyn_cast<llvm::CallInst>(U)) {
      FoundCall = true;
      for (const llvm::Value *A : CI->args())
        EXPECT_FALSE(llvm::isa<llvm::UndefValue>(A))
            << "call_ptr lost a live-through-fib register argument";
    }
  EXPECT_TRUE(FoundCall) << "no call_ptr call in main";
}

TEST(LiftFunction, CallKeepsRegistersNoNestedCalleeWrites) {
  // MSVC built SQLite's `sqlite3RowSetTest` to store through r11 after
  // calling the static `rowSetListToTree`, which calls a helper and never
  // writes r11. Undefining r11 at the call made the store UB and deleted the
  // rest of the caller.
  //   A: mov r11, rcx; call B; mov [r11], rax; ret
  //   B: call C; ret
  //   C: mov eax, 1; ret
  std::vector<uint8_t> Code(0x26, 0xcc);
  const std::vector<uint8_t> A = {0x49, 0x89, 0xcb, 0xe8, 0x08, 0x00, 0x00,
                                  0x00, 0x49, 0x89, 0x03, 0xc3};
  const std::vector<uint8_t> B = {0xe8, 0x0b, 0x00, 0x00, 0x00, 0xc3};
  const std::vector<uint8_t> Cc = {0xb8, 0x01, 0x00, 0x00, 0x00, 0xc3};
  std::copy(A.begin(), A.end(), Code.begin());
  std::copy(B.begin(), B.end(), Code.begin() + 0x10);
  std::copy(Cc.begin(), Cc.end(), Code.begin() + 0x20);
  auto Img = std::make_shared<Image>();
  Img->Base = Va(0x140000000);
  Section Sec;
  Sec.Name = ".text";
  Sec.SecVa = Va(0x140001000);
  Sec.Vsize = Code.size();
  Sec.Data = Code;
  Sec.Flags = SectionFlags::rx();
  Img->Sections.push_back(Sec);
  auto D = Disasm::create(*Img);
  ASSERT_TRUE(!!D) << toString(D.takeError());
  Program P = emptyProgram(Img);
  auto add = [&](uint64_t Off, const std::vector<uint8_t> &Bytes) {
    FuncRecord R = singleBlockFunc(
        P, D->decodeSlice(Va(Sec.SecVa.Value + Off), Bytes));
    return P.Functions.emplace(R.Start, R).first->second;
  };
  const FuncRecord RA = add(0, A);
  add(0x10, B);
  add(0x20, Cc);
  lift::Signatures Sigs;
  lift::Signature SA;
  SA.Params = {{lift::ParamLoc::reg(llvm::X86::RCX), 64, false, std::nullopt}};
  Sigs.Funcs.emplace(RA.Start, SA);
  lift::Signature SB;
  SB.Ret = lift::RetLoc{false, 64};
  Sigs.Funcs.emplace(Va(0x140001010), SB);
  llvm::LLVMContext C;
  llvm::Module M("nested_clobber", C);
  auto Lifted = lift::liftFunction(M, P, RA, *D, &Sigs, nullptr,
                                   /*RunPasses=*/true);
  ASSERT_FALSE(!Lifted) << toString(Lifted.takeError());
  ASSERT_FALSE(verifyModule(M, &llvm::errs()));
  const llvm::StoreInst *Store = nullptr;
  for (llvm::BasicBlock &BB : *Lifted->Fn)
    for (llvm::Instruction &I : BB)
      if (auto *S = llvm::dyn_cast<llvm::StoreInst>(&I))
        Store = S;
  std::string Text;
  llvm::raw_string_ostream(Text) << *Lifted->Fn;
  ASSERT_NE(Store, nullptr) << "the store after the call was deleted:\n"
                            << Text;
  const llvm::Value *Ptr = Store->getPointerOperand()->stripPointerCasts();
  if (auto *ITP = llvm::dyn_cast<llvm::IntToPtrInst>(Ptr))
    Ptr = ITP->getOperand(0);
  EXPECT_EQ(Ptr, Lifted->Fn->getArg(0)) << "r11 still holds the argument";
}

TEST(LiftFunction, WritableDataGlobalIsNotConstant) {
  // Writable image data (a stored-to slot such as the security cookie) keeps
  // the file's bytes as its initializer but must not be `constant`, or the
  // cleanup folds its loads to the file's bytes.
  auto Fx = open(REVENANT_TEST_C_O0);
  ASSERT_TRUE(Fx.has_value());
  ASSERT_FALSE(Fx->Pe->Pdata.empty());

  // Absolute VAs each function's linear prefix touches.
  std::map<uint64_t, std::set<Va>> Refs;
  for (const auto &Pe : Fx->Pe->Pdata) {
    std::vector<Instr> Block = linearBlock(*Fx->Dis, Pe.Begin, 64);
    for (const Instr &I : Block)
      if (I.HasMemTarget)
        Refs[I.MemTarget.Value].insert(Pe.Begin);
  }
  Program P = emptyProgram(Fx->Pe->Img);
  Va Writable;
  for (const auto &[Va_, Fns] : Refs)
    if (!Fns.empty() && P.Img->isWritable(Va(Va_))) {
      Writable = Va(Va_);
      break;
    }
  ASSERT_NE(Writable.Value, 0u)
      << "fixture has no writable data VA referenced by a function";

  llvm::LLVMContext C;
  llvm::Module M("lift_writable_global", C);
  bool Lifted = false;
  for (Va Start : Refs[Writable.Value]) {
    std::vector<Instr> Block = linearBlock(*Fx->Dis, Start, 64);
    FuncRecord R = singleBlockFunc(P, Block);
    auto L = lift::liftFunction(M, P, R, *Fx->Dis, nullptr, nullptr,
                                /*RunPasses=*/false);
    if (!L) {
      consumeError(L.takeError());
      continue;
    }
    Lifted = true;
    break;
  }
  ASSERT_TRUE(Lifted);
  bool Found = false;
  for (llvm::GlobalVariable &G : M.globals())
    if (auto VA = ir::getGlobalVA(G); VA && *VA == Writable.Value) {
      Found = true;
      EXPECT_TRUE(G.hasInitializer()) << "image bytes must stay the initializer";
      EXPECT_FALSE(G.isConstant())
          << "writable data global must not be constant";
    }
  EXPECT_TRUE(Found) << "writable VA never materialized as a global";
}

TEST(LiftFunction, RecoveredSignatureIsPublishedForUnabi) {
  // The Unabi pass rewrites the flat ABI back toward the source shape, but
  // it only fires on a function that carries the "revenant.sig" attribute.
  // The lifter is the only place that holds the recovered signature, so it
  // publishes it there.
  auto Fx = open(REVENANT_TEST_C_O0);
  ASSERT_TRUE(Fx.has_value());
  ASSERT_FALSE(Fx->Pe->Pdata.empty());
  Va Start = Fx->Pe->Pdata.front().Begin;
  std::vector<Instr> Block = linearBlock(*Fx->Dis, Start);
  ASSERT_GE(Block.size(), 2u);
  Program P = emptyProgram(Fx->Pe->Img);
  FuncRecord R = singleBlockFunc(P, Block);

  // A signature that names a pointer parameter: the attribute must carry
  // it, because the flat ABI lifted the parameter as an integer.
  lift::Signatures Sigs;
  lift::Signature PtrSig;
  lift::Param PtrParam;
  PtrParam.Loc = lift::ParamLoc::reg(llvm::X86::RCX);
  PtrParam.Bits = 64;
  PtrParam.Type = "void *";
  PtrSig.Params.push_back(PtrParam);
  PtrSig.Ret = lift::RetLoc{false, 64};
  Sigs.Funcs[Start] = PtrSig;

  llvm::LLVMContext C;
  llvm::Module M("lift_sig", C);
  auto Lifted = lift::liftFunction(M, P, R, *Fx->Dis, &Sigs, nullptr,
                                   /*RunPasses=*/false);
  ASSERT_FALSE(!Lifted) << toString(Lifted.takeError());
  EXPECT_EQ(Lifted->Fn->getFnAttribute("revenant.sig").getValueAsString(),
            "p => r64");

  // A signature that says nothing the flat ABI does not already say
  // carries no attribute: the Unabi pass would have nothing to rewrite.
  lift::Signatures Plain;
  lift::Signature IntSig;
  lift::Param IntParam;
  IntParam.Loc = lift::ParamLoc::reg(llvm::X86::RCX);
  IntParam.Bits = 64;
  IntParam.Type = "int";
  IntSig.Params.push_back(IntParam);
  IntSig.Ret = lift::RetLoc{false, 64};
  Plain.Funcs[Start] = IntSig;

  llvm::LLVMContext C2;
  llvm::Module M2("lift_sig_plain", C2);
  auto Lifted2 = lift::liftFunction(M2, P, R, *Fx->Dis, &Plain, nullptr,
                                    /*RunPasses=*/false);
  ASSERT_FALSE(!Lifted2) << toString(Lifted2.takeError());
  EXPECT_FALSE(Lifted2->Fn->hasFnAttribute("revenant.sig"));
}

TEST(LiftFunction, OutgoingStackArgumentIsReadAtTheCallSite) {
  // c-clang-o0 vsprintf (0x1400022f0) calls _vsnprintf_l (0x1400024f0) with
  // five arguments: the fifth is stored to [rsp+0x20] right before the call.
  // The callee finds it at [its entry rsp+0x28], so the caller has to read
  // [call-site rsp+0x20], not its own incoming area at [entry rsp+0x28],
  // which nothing wrote (the argument came out undef).
  auto Fx = open(REVENANT_TEST_PARITY "/c-clang-o0/c-clang-o0.exe");
  ASSERT_TRUE(Fx.has_value());
  Program P = analyze(*Fx->Pe, *createX86TargetHooks());
  auto It = P.Functions.find(Va(0x1400022f0));
  ASSERT_NE(It, P.Functions.end());
  const Va Callee(0x1400024f0);
  lift::Signatures Sigs;
  lift::Signature S;
  for (llvm::MCRegister R : {llvm::X86::RCX, llvm::X86::RDX, llvm::X86::R8, llvm::X86::R9})
    S.Params.push_back({lift::ParamLoc::reg(R), 64, false, std::nullopt});
  S.Params.push_back({lift::ParamLoc::stack(0x28), 64, false, std::nullopt});
  S.Ret = lift::RetLoc{false, 32};
  Sigs.Funcs.emplace(Callee, S);
  // vsprintf's own three register parameters, so the value it stores for the
  // fifth argument (its third parameter) is defined.
  lift::Signature Caller;
  for (llvm::MCRegister R : {llvm::X86::RCX, llvm::X86::RDX, llvm::X86::R8})
    Caller.Params.push_back({lift::ParamLoc::reg(R), 64, false, std::nullopt});
  Caller.Ret = lift::RetLoc{false, 32};
  Sigs.Funcs.emplace(Va(0x1400022f0), Caller);
  llvm::LLVMContext C;
  llvm::Module M("stack_arg", C);
  auto Lifted = lift::liftFunction(M, P, It->second, *Fx->Dis, &Sigs, nullptr,
                                   /*RunPasses=*/true);
  ASSERT_FALSE(!Lifted) << toString(Lifted.takeError());
  ASSERT_FALSE(verifyModule(M, &llvm::errs()));
  const llvm::CallBase *Call = nullptr;
  for (llvm::BasicBlock &BB : *Lifted->Fn)
    for (llvm::Instruction &I : BB)
      if (auto *CB = llvm::dyn_cast<llvm::CallBase>(&I))
        if (CB->arg_size() == 5)
          Call = CB;
  ASSERT_NE(Call, nullptr);
  EXPECT_FALSE(llvm::isa<llvm::UndefValue>(Call->getArgOperand(4)));
}

TEST(LiftFunction, RegisterLoadedImportIsCalledDirectly) {
  // minecalc-o3 0x140004280 loads `mov rdi, [CloseHandle]` (0x1400042a0)
  // and calls rdi. The IAT slot's file bytes are the hint/name RVA: lifted
  // as image data, the call target folded to that number and the
  // recompiled program jumped to it.
  auto Fx = open(REVENANT_TEST_PARITY "/minecalc-o3/minecalc.exe");
  ASSERT_TRUE(Fx.has_value());
  Program P = analyze(*Fx->Pe, *createX86TargetHooks());
  auto It = P.Functions.find(Va(0x140004280));
  ASSERT_NE(It, P.Functions.end());
  llvm::LLVMContext C;
  llvm::Module M("iat_register_load", C);
  auto Lifted = lift::liftFunction(M, P, It->second, *Fx->Dis, nullptr, nullptr,
                                   /*RunPasses=*/true);
  ASSERT_FALSE(!Lifted) << toString(Lifted.takeError());
  ASSERT_FALSE(verifyModule(M, &llvm::errs()));
  bool CallsImport = false;
  for (llvm::BasicBlock &BB : *Lifted->Fn)
    for (llvm::Instruction &I : BB)
      if (auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        auto *Callee = CB->getCalledOperand()->stripPointerCasts();
        EXPECT_FALSE(llvm::isa<llvm::ConstantExpr>(Callee) &&
                     llvm::isa<llvm::ConstantInt>(
                         llvm::cast<llvm::ConstantExpr>(Callee)->getOperand(0)))
            << "call through a constant address";
        if (auto *F = llvm::dyn_cast<llvm::Function>(Callee))
          CallsImport |= F->getName() == "CloseHandle";
      }
  EXPECT_TRUE(CallsImport);
}

TEST(LiftFunction, FuncletOwnsItsBodyAmongParentBytes) {
  // minecalc-o0's cleanup funclet 0x1400021f0 jumps to its drop loop at
  // 0x1400021d9, inside the parent's .pdata range but never reached by the
  // parent's flow. As a tail call to no function, the lifted funclet
  // trapped whenever a panic unwound through the parent.
  auto Fx = open(REVENANT_TEST_PARITY "/minecalc-o0/minecalc.exe");
  ASSERT_TRUE(Fx.has_value());
  Program P = analyze(*Fx->Pe, *createX86TargetHooks());
  auto It = P.Functions.find(Va(0x1400021f0));
  ASSERT_NE(It, P.Functions.end());
  const FuncRecord &F = It->second;
  const Va Loop(0x1400021d9);
  bool Owns = false;
  for (const BlockRec &B : F.Blocks)
    Owns |= P.Img->Base.wrappingAdd(B.Start) == Loop;
  EXPECT_TRUE(Owns) << "funclet does not own its loop block";
}

TEST(LiftFunction, StackArgumentOfRealignedFrameReadsTheStoredSlot) {
  // backupD's sub_14020E330 realigns rsp (`and rsp, -0x80`), stores a
  // call's fifth argument at [rsp+0x20] and calls. The stores address the
  // realigned frame; the call read the argument from the static frame
  // instead, which nothing wrote, and the callee dropped a null Arc.
  //   push rbp; mov rbp, rsp; and rsp, -0x80; sub rsp, 0x40
  //   mov [rsp+0x20], rcx; call callee; mov rsp, rbp; pop rbp; ret
  //   callee: ret
  const std::vector<uint8_t> Code = {
      0x55, 0x48, 0x89, 0xe5, 0x48, 0x83, 0xe4, 0x80, 0x48, 0x83, 0xec,
      0x40, 0x48, 0x89, 0x4c, 0x24, 0x20, 0xe8, 0x05, 0x00, 0x00, 0x00,
      0x48, 0x89, 0xec, 0x5d, 0xc3, 0xc3};
  auto Img = std::make_shared<Image>();
  Img->Base = Va(0x140000000);
  Section Sec;
  Sec.Name = ".text";
  Sec.SecVa = Va(0x140001000);
  Sec.Vsize = Code.size();
  Sec.Data = Code;
  Sec.Flags = SectionFlags::rx();
  Img->Sections.push_back(Sec);
  auto D = Disasm::create(*Img);
  ASSERT_TRUE(!!D) << toString(D.takeError());
  std::vector<Instr> Block = D->decodeSlice(
      Sec.SecVa, llvm::ArrayRef<uint8_t>(Code).drop_back());
  Program P = emptyProgram(Img);
  FuncRecord R = singleBlockFunc(P, Block);
  const Va Callee(0x14000101b);
  P.Functions[Callee] = singleBlockFunc(P, D->decodeSlice(Callee, {0xc3}));
  lift::Signatures Sigs;
  lift::Signature Caller;
  Caller.Params.push_back(
      {lift::ParamLoc::reg(llvm::X86::RCX), 64, false, std::nullopt});
  Sigs.Funcs[R.Start] = Caller;
  lift::Signature S;
  S.Params.push_back({lift::ParamLoc::stack(0x28), 64, false, std::nullopt});
  Sigs.Funcs[Callee] = S;
  llvm::LLVMContext C;
  llvm::Module M("realigned_stack_arg", C);
  auto Lifted = lift::liftFunction(M, P, R, *D, &Sigs, nullptr,
                                   /*RunPasses=*/true);
  ASSERT_FALSE(!Lifted) << toString(Lifted.takeError());
  ASSERT_FALSE(verifyModule(M, &llvm::errs()));
  const llvm::CallBase *Call = nullptr;
  for (llvm::BasicBlock &BB : *Lifted->Fn)
    for (llvm::Instruction &I : BB)
      if (auto *CB = llvm::dyn_cast<llvm::CallBase>(&I))
        if (CB->arg_size() == 1)
          Call = CB;
  ASSERT_NE(Call, nullptr);
  EXPECT_EQ(Call->getArgOperand(0)->stripPointerCasts(), Lifted->Fn->getArg(0))
      << "the fifth argument is the value the caller stored";
}

TEST(LiftFunction, LockedCompareExchangeStaysAtomic) {
  // tokio's mutexes claim a cell with `lock cmpxchg`. Lifted as a load,
  // select and store, a concurrent write between them was lost and a retry
  // loop spun on a hoisted load; backupD's recompiled runtime hung or
  // resumed a finished future.
  //   lock cmpxchg [rcx], rdx; lock cmpxchg8b [rcx]; ret
  const std::vector<uint8_t> Code = {0xf0, 0x48, 0x0f, 0xb1, 0x11, 0xf0,
                                     0x0f, 0xc7, 0x09, 0xc3};
  auto Img = std::make_shared<Image>();
  Img->Base = Va(0x140000000);
  Section Sec;
  Sec.Name = ".text";
  Sec.SecVa = Va(0x140001000);
  Sec.Vsize = Code.size();
  Sec.Data = Code;
  Sec.Flags = SectionFlags::rx();
  Img->Sections.push_back(Sec);
  auto D = Disasm::create(*Img);
  ASSERT_TRUE(!!D) << toString(D.takeError());
  std::vector<Instr> Block = D->decodeSlice(Sec.SecVa, Code);
  Program P = emptyProgram(Img);
  FuncRecord R = singleBlockFunc(P, Block);
  llvm::LLVMContext C;
  llvm::Module M("locked_cmpxchg", C);
  auto Lifted = lift::liftFunction(M, P, R, *D, nullptr, nullptr,
                                   /*RunPasses=*/true);
  ASSERT_FALSE(!Lifted) << toString(Lifted.takeError());
  ASSERT_FALSE(verifyModule(M, &llvm::errs()));
  std::vector<unsigned> Widths;
  unsigned Stores = 0;
  for (llvm::BasicBlock &BB : *Lifted->Fn)
    for (llvm::Instruction &I : BB) {
      if (auto *CX = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&I)) {
        EXPECT_EQ(CX->getSuccessOrdering(),
                  llvm::AtomicOrdering::SequentiallyConsistent);
        Widths.push_back(CX->getNewValOperand()->getType()->getIntegerBitWidth());
      }
      Stores += llvm::isa<llvm::StoreInst>(I);
    }
  EXPECT_EQ(Widths, (std::vector<unsigned>{64, 64}));
  EXPECT_EQ(Stores, 0u) << "the exchange writes memory only through cmpxchg";
}

TEST(LiftFunction, LockedBitTestAndSetIsAtomicOr) {
  // tokio's channel blocks publish ready slots with `lock bts [reg+0x80], 0`.
  // Lifted as a load, or and store, a concurrent sender's bit was lost.
  //   lock bts qword [rcx+0x80], 0; lock btr dword [rcx], edx; ret
  const std::vector<uint8_t> Code = {0xf0, 0x48, 0x0f, 0xba, 0xa9, 0x80,
                                     0x00, 0x00, 0x00, 0x00, 0xf0, 0x0f,
                                     0xb3, 0x11, 0xc3};
  auto Img = std::make_shared<Image>();
  Img->Base = Va(0x140000000);
  Section Sec;
  Sec.Name = ".text";
  Sec.SecVa = Va(0x140001000);
  Sec.Vsize = Code.size();
  Sec.Data = Code;
  Sec.Flags = SectionFlags::rx();
  Img->Sections.push_back(Sec);
  auto D = Disasm::create(*Img);
  ASSERT_TRUE(!!D) << toString(D.takeError());
  std::vector<Instr> Block = D->decodeSlice(Sec.SecVa, Code);
  Program P = emptyProgram(Img);
  FuncRecord R = singleBlockFunc(P, Block);
  llvm::LLVMContext C;
  llvm::Module M("locked_bts", C);
  auto Lifted = lift::liftFunction(M, P, R, *D, nullptr, nullptr,
                                   /*RunPasses=*/true);
  ASSERT_FALSE(!Lifted) << toString(Lifted.takeError());
  ASSERT_FALSE(verifyModule(M, &llvm::errs()));
  std::vector<std::pair<llvm::AtomicRMWInst::BinOp, unsigned>> Ops;
  unsigned Stores = 0;
  for (llvm::BasicBlock &BB : *Lifted->Fn)
    for (llvm::Instruction &I : BB) {
      if (auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(&I))
        Ops.push_back({RMW->getOperation(),
                       RMW->getType()->getIntegerBitWidth()});
      Stores += llvm::isa<llvm::StoreInst>(I);
    }
  EXPECT_EQ(Ops, (std::vector<std::pair<llvm::AtomicRMWInst::BinOp, unsigned>>{
                     {llvm::AtomicRMWInst::Or, 64},
                     {llvm::AtomicRMWInst::And, 32}}));
  EXPECT_EQ(Stores, 0u) << "the bit is written only through atomicrmw";
}

TEST(LiftFunction, StringGlobalCoversAWiderRead) {
  // sha2's SHA-NI rounds add their constants straight from memory, and the
  // string scan reads `Ts\ne` at the head of one 16-byte row (Rust text has
  // no NUL to end it). A 4-byte string global left the row's last 12 bytes
  // undefined; the optimizer folded them to zero and every digest changed.
  //   paddd xmm0, [rip + 0xff8] (-> 0x140002000); ret
  const std::vector<uint8_t> Code = {0x66, 0x0f, 0xfe, 0x05, 0xf8,
                                     0x0f, 0x00, 0x00, 0xc3};
  const std::vector<uint8_t> Row = {0x54, 0x73, 0x0a, 0x65, 0xbb, 0x0a,
                                    0x6a, 0x76, 0x2e, 0xc9, 0xc2, 0x81,
                                    0x85, 0x2c, 0x72, 0x92};
  auto Img = std::make_shared<Image>();
  Img->Base = Va(0x140000000);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(0x140001000);
  Text.Vsize = Code.size();
  Text.Data = Code;
  Text.Flags = SectionFlags::rx();
  Img->Sections.push_back(Text);
  Section Data;
  Data.Name = ".rdata";
  Data.SecVa = Va(0x140002000);
  Data.Vsize = Row.size();
  Data.Data = Row;
  Data.Flags = SectionFlags::r();
  Img->Sections.push_back(Data);
  auto D = Disasm::create(*Img);
  ASSERT_TRUE(!!D) << toString(D.takeError());
  std::vector<Instr> Block = D->decodeSlice(Text.SecVa, Code);
  Program P = emptyProgram(Img);
  (*P.Strings)[Data.SecVa] = "Ts\ne";
  FuncRecord R = singleBlockFunc(P, Block);
  llvm::LLVMContext C;
  llvm::Module M("string_wide_read", C);
  auto Lifted = lift::liftFunction(M, P, R, *D, nullptr, nullptr,
                                   /*RunPasses=*/false);
  ASSERT_FALSE(!Lifted) << toString(Lifted.takeError());
  ASSERT_FALSE(verifyModule(M, &llvm::errs()));
  const llvm::GlobalVariable *Row16 = nullptr;
  for (const llvm::GlobalVariable &G : M.globals())
    if (ir::getGlobalVA(G) == Data.SecVa.Value)
      Row16 = &G;
  ASSERT_NE(Row16, nullptr);
  auto *Init = llvm::dyn_cast<llvm::ConstantDataArray>(Row16->getInitializer());
  ASSERT_NE(Init, nullptr);
  llvm::StringRef Bytes = Init->getRawDataValues();
  EXPECT_EQ(Bytes, llvm::StringRef(reinterpret_cast<const char *>(Row.data()),
                                   Row.size()));
}

} // end anonymous namespace
