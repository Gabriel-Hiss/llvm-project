#include "revenant/Analysis/Signatures.h"
#include "revenant/Analysis/LibMatch.h"

#include "revenant/Core/Program.h"
#include "revenant/Disasm/Disasm.h"

#include <algorithm>
#include <iterator>
#include "gtest/gtest.h"

using namespace revenant;

namespace {
FuncRecord record(Va Start, uint32_t StartRva, uint32_t Length,
                  std::vector<Rva> InstrRvas) {
  FuncRecord F;
  F.Start = Start;
  F.End = Start.wrappingAdd(Length);
  F.InstrRvas = std::move(InstrRvas);
  F.Chunks.push_back({Start, F.End});
  BlockRec B;
  B.Start = StartRva;
  B.End = StartRva + Length;
  B.InstrsEnd = F.InstrRvas.size();
  B.EndKind = BlockEnd::Return;
  F.Blocks.push_back(B);
  return F;
}

} // namespace

TEST(SignaturesTest, EmptyProgramHasNoRecoveredEntries) {
  Program P;
  P.Img = std::make_shared<Image>();
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));

  Signatures S = analyzeSignatures(P, *D);
  EXPECT_TRUE(S.Funcs.empty());
  EXPECT_TRUE(S.Externs.empty());
  EXPECT_TRUE(S.IndirectArgs.empty());
  EXPECT_TRUE(S.CallsiteArgs.empty());
}

TEST(SignaturesTest, InfersRegisterParameterAndObservedReturn) {
  constexpr uint64_t Base = 0x140001000;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 0x20;
  Text.Flags = SectionFlags::rx();
  Text.Data.resize(Text.Vsize, 0xCC);
  // callee: mov eax, ecx; ret
  Text.Data[0] = 0x8B;
  Text.Data[1] = 0xC1;
  Text.Data[2] = 0xC3;
  // caller: call callee; test eax,eax; ret
  Text.Data[0x10] = 0xE8;
  Text.Data[0x11] = 0xEB;
  Text.Data[0x12] = 0xFF;
  Text.Data[0x13] = 0xFF;
  Text.Data[0x14] = 0xFF;
  Text.Data[0x15] = 0x85;
  Text.Data[0x16] = 0xC0;
  Text.Data[0x17] = 0xC3;
  P.Img->Sections.push_back(std::move(Text));

  Va Callee(Base), Caller(Base + 0x10);
  P.Functions.emplace(Callee, record(Callee, 0, 3, {0, 2}));
  P.Functions.emplace(Caller, record(Caller, 0x10, 8, {0x10, 0x15, 0x17}));
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));

  Signatures S = analyzeSignatures(P, *D);
  const Signature *Sig = S.of(Callee);
  ASSERT_NE(Sig, nullptr);
  ASSERT_EQ(Sig->Params.size(), 1u);
  EXPECT_EQ(Sig->Params[0].Loc.Tag, ParamLoc::Kind::Reg);
  EXPECT_EQ(Sig->Params[0].Bits, 32u);
  EXPECT_TRUE(Sig->HasRet);
  EXPECT_EQ(Sig->Ret.Bits, 32u);
}

TEST(SignaturesTest, WrapperReturningCallResultKeepsReturn) {
  // Wrapper: call target; ret. The only caller ignores the result, but
  // the wrapper returns exactly what the call left in eax and the target
  // computes a full 32-bit value on every path to ret (cpp-clang-o2
  // `sum_vec`: caller ignores eax, target must-defines it). Both must
  // keep the return; dropping it is wrong code for differential calls.
  constexpr uint64_t Base = 0x140020000;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 0x30;
  Text.Flags = SectionFlags::rx();
  Text.Data.resize(Text.Vsize, 0xCC);
  // target @+0x00: mov eax,ecx; ret
  Text.Data[0x00] = 0x8B;
  Text.Data[0x01] = 0xC1;
  Text.Data[0x02] = 0xC3;
  // wrapper @+0x10: call target; ret
  Text.Data[0x10] = 0xE8;
  Text.Data[0x11] = 0xEB;
  Text.Data[0x12] = 0xFF;
  Text.Data[0x13] = 0xFF;
  Text.Data[0x14] = 0xFF;
  Text.Data[0x15] = 0xC3;
  // caller @+0x20: call wrapper; xor edx,edx; ret (ignores eax)
  Text.Data[0x20] = 0xE8;
  Text.Data[0x21] = 0xEB;
  Text.Data[0x22] = 0xFF;
  Text.Data[0x23] = 0xFF;
  Text.Data[0x24] = 0xFF;
  Text.Data[0x25] = 0x31;
  Text.Data[0x26] = 0xD2;
  Text.Data[0x27] = 0xC3;
  P.Img->Sections.push_back(std::move(Text));

  Va TargetVa(Base), WrapVa(Base + 0x10), CallerVa(Base + 0x20);
  P.Functions.emplace(TargetVa, record(TargetVa, 0, 3, {0, 2}));
  P.Functions.emplace(WrapVa, record(WrapVa, 0x10, 6, {0x10, 0x15}));
  P.Functions.emplace(CallerVa,
                      record(CallerVa, 0x20, 8, {0x20, 0x25, 0x27}));
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));

  Signatures S = analyzeSignatures(P, *D);
  const Signature *WrapSig = S.of(WrapVa);
  ASSERT_NE(WrapSig, nullptr);
  EXPECT_TRUE(WrapSig->HasRet) << "wrapper lost its return";
  EXPECT_EQ(WrapSig->Ret.Bits, 32u);
  const Signature *TargetSig = S.of(TargetVa);
  ASSERT_NE(TargetSig, nullptr);
  EXPECT_TRUE(TargetSig->HasRet) << "call target lost its return";
}

TEST(SignaturesTest, KeepsVarArgsHomeRegistersAsParameters) {
  constexpr uint64_t Base = 0x140003000;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 0x20;
  Text.Flags = SectionFlags::rx();
  Text.Data.resize(Text.Vsize, 0xCC);
  const uint8_t Code[] = {
      0x48, 0x89, 0x4C, 0x24, 0x08, // mov [rsp+8], rcx
      0x48, 0x89, 0x54, 0x24, 0x10, // mov [rsp+16], rdx
      0x4C, 0x89, 0x44, 0x24, 0x18, // mov [rsp+24], r8
      0x4C, 0x89, 0x4C, 0x24, 0x20, // mov [rsp+32], r9
      0x8B, 0xC1,                   // mov eax, ecx
      0x48, 0x8D, 0x44, 0x24, 0x08, // lea rax, [rsp+8]
      0x8B, 0x08,                   // mov ecx, [rax]
      0xC3,                         // ret
  };
  std::copy(std::begin(Code), std::end(Code), Text.Data.begin());
  P.Img->Sections.push_back(std::move(Text));

  Va Start(Base);
  P.Functions.emplace(
      Start, record(Start, 0, 0x1E, {0, 5, 0xA, 0xF, 0x14, 0x16, 0x1B, 0x1D}));
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));

  Signatures S = analyzeSignatures(P, *D);
  const Signature *Sig = S.of(Start);
  ASSERT_NE(Sig, nullptr);
  EXPECT_TRUE(Sig->VarArgs);
  // The va_list reads the caller's rdx/r8/r9 back from their home slots:
  // callers must pass them, so they stay parameters at full width.
  ASSERT_EQ(Sig->Params.size(), 4u);
  EXPECT_EQ(Sig->Params[0].Bits, 32u);
  for (size_t K = 1; K < 4; ++K)
    EXPECT_EQ(Sig->Params[K].Bits, 64u);
}
TEST(SignaturesTest, OrdinaryHomeSpillsAreNotVarArgs) {
  constexpr uint64_t Base = 0x140003800;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 0x20;
  Text.Flags = SectionFlags::rx();
  Text.Data.resize(Text.Vsize, 0xCC);
  const uint8_t Code[] = {
      0x48, 0x89, 0x4C, 0x24, 0x08, // mov [rsp+8], rcx
      0x48, 0x89, 0x54, 0x24, 0x10, // mov [rsp+16], rdx
      0x4C, 0x89, 0x44, 0x24, 0x18, // mov [rsp+24], r8
      0x4C, 0x89, 0x4C, 0x24, 0x20, // mov [rsp+32], r9
      0x8B, 0xC1,                   // mov eax, ecx
      0xC3,                         // ret
  };
  std::copy(std::begin(Code), std::end(Code), Text.Data.begin());
  P.Img->Sections.push_back(std::move(Text));

  Va Start(Base);
  P.Functions.emplace(
      Start, record(Start, 0, 0x17, {0, 5, 0xA, 0xF, 0x14, 0x16}));
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));

  Signatures S = analyzeSignatures(P, *D);
  const Signature *Sig = S.of(Start);
  ASSERT_NE(Sig, nullptr);
  EXPECT_FALSE(Sig->VarArgs);
  EXPECT_EQ(Sig->Params.size(), 4u);
}


TEST(SignaturesTest, RmwDestinationReadCountsAsParameter) {
  constexpr uint64_t Base = 0x140004000;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 0x20;
  Text.Flags = SectionFlags::rx();
  Text.Data.resize(Text.Vsize, 0xCC);
  const uint8_t Code[] = {
      0x83, 0xE1, 0x3F, // and ecx, 0x3f
      0xC1, 0xE1, 0x18, // shl ecx, 24
      0x33, 0xD2,       // xor edx, edx (zeroing idiom, not a param)
      0x8B, 0xC1,       // mov eax, ecx
      0xC3,             // ret
  };
  std::copy(std::begin(Code), std::end(Code), Text.Data.begin());
  P.Img->Sections.push_back(std::move(Text));

  Va Start(Base);
  P.Functions.emplace(Start, record(Start, 0x0, 0xB, {0, 3, 6, 8, 0xA}));
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));

  Signatures S = analyzeSignatures(P, *D);
  const Signature *Sig = S.of(Start);
  ASSERT_NE(Sig, nullptr);
  // `and`/`shl` read their destination: rcx is a parameter.
  ASSERT_EQ(Sig->Params.size(), 1u);
  EXPECT_EQ(Sig->Params[0].Bits, 32u);
}



TEST(SignaturesTest, TailJumpThunkInheritsTargetParameters) {
  constexpr uint64_t Base = 0x140006000;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 0x20;
  Text.Flags = SectionFlags::rx();
  Text.Data.resize(Text.Vsize, 0xCC);
  const uint8_t Code[] = {
      0xE9, 0x0B, 0x00, 0x00, 0x00, // jmp target
      0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
      0x8B, 0xC1,                   // target: mov eax, ecx
      0xC3,                         // ret
  };
  std::copy(std::begin(Code), std::end(Code), Text.Data.begin());
  P.Img->Sections.push_back(std::move(Text));

  Va Thunk(Base), Target(Base + 0x10);
  P.Functions.emplace(Thunk, record(Thunk, 0, 5, {0}));
  P.Functions.emplace(Target, record(Target, 0x10, 3, {0x10, 0x12}));
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));

  Signatures S = analyzeSignatures(P, *D);
  const Signature *Sig = S.of(Thunk);
  ASSERT_NE(Sig, nullptr);
  ASSERT_EQ(Sig->Params.size(), 1u);
  EXPECT_EQ(Sig->Params[0].Loc.Tag, ParamLoc::Kind::Reg);
  EXPECT_EQ(Sig->Params[0].Bits, 32u);
}
TEST(SignaturesTest, ReturnObservedPastLaterCall) {
  // Caller: call callee; call other; cvttsd2si r10d, xmm0; ret.
  // The xmm0 read sits after another call in the same block (gcc -O2
  // `main` calling `sum_vec_d`, then `cmp_vec`, then converting the
  // double). The old scan stopped at the next call and dropped the
  // callee's double return.
  constexpr uint64_t Base = 0x140010000;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 0x40;
  Text.Flags = SectionFlags::rx();
  Text.Data.resize(Text.Vsize, 0xCC);
  // callee @+0x00: pxor xmm0,xmm0; addsd xmm0,[rcx]; ret
  const uint8_t Callee[] = {0x66, 0x0F, 0xEF, 0xC0, 0xF2, 0x0F,
                            0x58, 0x01, 0xC3};
  std::copy(std::begin(Callee), std::end(Callee), Text.Data.begin());
  // other @+0x10: xor eax,eax; ret
  Text.Data[0x10] = 0x31;
  Text.Data[0x11] = 0xC0;
  Text.Data[0x12] = 0xC3;
  // caller @+0x20: call callee; call other; cvttsd2si r10d,xmm0; ret
  const uint8_t Caller[] = {
      0xE8, 0xDB, 0xFF, 0xFF, 0xFF, // call callee (rel to +0x00)
      0xE8, 0xE6, 0xFF, 0xFF, 0xFF, // call other (rel to +0x10)
      0xF2, 0x44, 0x0F, 0x2C, 0xD0, // cvttsd2si r10d, xmm0
      0xC3,                         // ret
  };
  std::copy(std::begin(Caller), std::end(Caller),
            Text.Data.begin() + 0x20);
  P.Img->Sections.push_back(std::move(Text));

  Va CalleeVa(Base), OtherVa(Base + 0x10), CallerVa(Base + 0x20);
  P.Functions.emplace(CalleeVa, record(CalleeVa, 0, 9, {0, 4, 8}));
  P.Functions.emplace(OtherVa, record(OtherVa, 0x10, 3, {0x10, 0x12}));
  P.Functions.emplace(CallerVa,
                      record(CallerVa, 0x20, 0x10, {0x20, 0x25, 0x2A, 0x2F}));
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));

  Signatures S = analyzeSignatures(P, *D);
  const Signature *Sig = S.of(CalleeVa);
  ASSERT_NE(Sig, nullptr);
  EXPECT_TRUE(Sig->HasRet);
  EXPECT_TRUE(Sig->Ret.Float);
  // Double: the lifter maps any non-32-bit float width to double.
  EXPECT_NE(Sig->Ret.Bits, 32u);
}

TEST(SignaturesTest, TailJumpThunkForwardsReturn) {
  // Wrapper: mov r8d,r8d; jmp target. Target returns eax and is read
  // by a caller (zlib `crc32_z` wrapper `sub_1400016F0` tail-jumping
  // to the real body). The wrapper must forward the target's return.
  constexpr uint64_t Base = 0x140011000;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 0x30;
  Text.Flags = SectionFlags::rx();
  Text.Data.resize(Text.Vsize, 0xCC);
  // wrapper @+0x00: mov r8d,r8d (45 89 c0); jmp target @+0x10
  const uint8_t Wrap[] = {0x45, 0x89, 0xC0, 0xE9, 0x08,
                          0x00, 0x00, 0x00};
  std::copy(std::begin(Wrap), std::end(Wrap), Text.Data.begin());
  // target @+0x10: mov eax,ecx; ret
  Text.Data[0x10] = 0x8B;
  Text.Data[0x11] = 0xC1;
  Text.Data[0x12] = 0xC3;
  // caller @+0x20: call wrapper; test eax,eax; ret
  const uint8_t Caller[] = {
      0xE8, 0xDB, 0xFF, 0xFF, 0xFF, // call wrapper (rel to +0x00)
      0x85, 0xC0,                   // test eax,eax
      0xC3,                         // ret
  };
  std::copy(std::begin(Caller), std::end(Caller),
            Text.Data.begin() + 0x20);
  P.Img->Sections.push_back(std::move(Text));

  Va WrapVa(Base), TargetVa(Base + 0x10), CallerVa(Base + 0x20);
  P.Functions.emplace(WrapVa, record(WrapVa, 0, 8, {0, 3}));
  P.Functions.emplace(TargetVa, record(TargetVa, 0x10, 3, {0x10, 0x12}));
  P.Functions.emplace(CallerVa,
                      record(CallerVa, 0x20, 8, {0x20, 0x25, 0x27}));
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));

  Signatures S = analyzeSignatures(P, *D);
  const Signature *WrapSig = S.of(WrapVa);
  ASSERT_NE(WrapSig, nullptr);
  EXPECT_TRUE(WrapSig->HasRet);
  EXPECT_EQ(WrapSig->Ret.Bits, 32u);
}

TEST(SignaturesTest, ExportWithoutCallerStillReturns) {
  constexpr uint64_t Base = 0x140012000;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 0x20;
  Text.Flags = SectionFlags::rx();
  Text.Data.resize(Text.Vsize, 0xCC);
  Text.Data[0x00] = 0x8B;
  Text.Data[0x01] = 0xC1;
  Text.Data[0x02] = 0xE8;
  Text.Data[0x03] = 0x09;
  Text.Data[0x04] = 0x00;
  Text.Data[0x05] = 0x00;
  Text.Data[0x06] = 0x00;
  Text.Data[0x07] = 0xC3;
  Text.Data[0x10] = 0x8B;
  Text.Data[0x11] = 0xC1;
  Text.Data[0x12] = 0xC3;
  P.Img->Sections.push_back(std::move(Text));

  Va BodyVa(Base), AllocVa(Base + 0x10);
  P.Functions.emplace(BodyVa, record(BodyVa, 0, 8, {0, 2, 7}));
  P.Functions.emplace(AllocVa, record(AllocVa, 0x10, 3, {0x10, 0x12}));
  P.Exports.insert(BodyVa);
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));

  Signatures S = analyzeSignatures(P, *D);
  const Signature *Sig = S.of(BodyVa);
  ASSERT_NE(Sig, nullptr);
  EXPECT_TRUE(Sig->HasRet);
  EXPECT_EQ(Sig->Ret.Bits, 64u);
}

TEST(SignaturesTest, TailJumpOfReturningFunctionReturns) {
  // tracing's `event_enabled` chain: a thunk nothing in the image calls (a
  // `dyn Subscriber` slot) jumps to a body that returns `xor eax, eax` on
  // one path and tail-jumps on the other; the target's `setne al` is the
  // body's result there. No call site reads it, and the byte write is too
  // narrow for the thunk pass's no-evidence rule.
  constexpr uint64_t Base = 0x140013000;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 0x50;
  Text.Flags = SectionFlags::rx();
  Text.Data.resize(Text.Vsize, 0xCC);
  // body @+0x00: test edx,edx; je +0x0B; mov eax,edx; jmp target;
  //              +0x0B: xor eax,eax; ret
  const uint8_t Body[] = {0x85, 0xD2, 0x74, 0x07, 0x89, 0xD0, 0xE9,
                          0x15, 0x00, 0x00, 0x00, 0x31, 0xC0, 0xC3};
  std::copy(std::begin(Body), std::end(Body), Text.Data.begin());
  // target @+0x20: test ecx,ecx; setne al; ret
  const uint8_t Target[] = {0x85, 0xC9, 0x0F, 0x95, 0xC0, 0xC3};
  std::copy(std::begin(Target), std::end(Target), Text.Data.begin() + 0x20);
  // thunk @+0x40: add rcx,0x30; jmp body
  const uint8_t Thunk[] = {0x48, 0x83, 0xC1, 0x30, 0xE9, 0xB7, 0xFF, 0xFF, 0xFF};
  std::copy(std::begin(Thunk), std::end(Thunk), Text.Data.begin() + 0x40);
  P.Img->Sections.push_back(std::move(Text));

  Va BodyVa(Base), TargetVa(Base + 0x20), ThunkVa(Base + 0x40);
  FuncRecord B;
  B.Start = BodyVa;
  B.End = BodyVa.wrappingAdd(0x0E);
  B.Chunks.push_back({B.Start, B.End});
  B.InstrRvas = {0x00, 0x02, 0x04, 0x06, 0x0B, 0x0D};
  B.Edges = {{0x0B, EdgeTag::CondTaken},
             {0x04, EdgeTag::CondNotTaken},
             {0x20, EdgeTag::TailCall}};
  BlockRec Test{0x00, 0x04, 0, 2, 0, 2, UINT32_MAX, BlockEnd::Branch};
  BlockRec Tail{0x04, 0x0B, 2, 4, 2, 3, UINT32_MAX, BlockEnd::TailCall};
  BlockRec Zero{0x0B, 0x0E, 4, 6, 3, 3, UINT32_MAX, BlockEnd::Return};
  B.Blocks = {Test, Tail, Zero};
  P.Functions.emplace(BodyVa, std::move(B));
  P.Functions.emplace(TargetVa, record(TargetVa, 0x20, 6, {0x20, 0x22, 0x25}));
  P.Functions.emplace(ThunkVa, record(ThunkVa, 0x40, 9, {0x40, 0x44}));
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));

  Signatures S = analyzeSignatures(P, *D);
  const Signature *BodySig = S.of(BodyVa);
  ASSERT_NE(BodySig, nullptr);
  ASSERT_TRUE(BodySig->HasRet);
  const Signature *Sig = S.of(TargetVa);
  ASSERT_NE(Sig, nullptr);
  EXPECT_TRUE(Sig->HasRet);
  EXPECT_FALSE(Sig->Ret.Float);
  EXPECT_EQ(Sig->Ret.Bits, 8u);
}

TEST(SignaturesTest, BodyFallingIntoFunctionForwardsStackArguments) {
  // ring's perlasm win64 prologue: `mov [rsp+8], rdi; mov rax, rsp`, then
  // `.pdata` opens the real body at `$L$SEH_begin`, which reads its fifth
  // argument (ChaCha20_ctr32's counter) at `[rsp + 0x28]`. Callers call the
  // prologue, so it must take what the body reads, stack slot included.
  constexpr uint64_t Base = 0x140014000;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 0x20;
  Text.Flags = SectionFlags::rx();
  Text.Data.resize(Text.Vsize, 0xCC);
  // prologue @+0x00: mov [rsp+8], rdi; mov rax, rsp
  // body     @+0x08: mov rax, [rsp+0x28]; add rax, rcx; ret
  const uint8_t Code[] = {0x48, 0x89, 0x7C, 0x24, 0x08, 0x48, 0x89,
                          0xE0, 0x48, 0x8B, 0x44, 0x24, 0x28, 0x48,
                          0x01, 0xC8, 0xC3};
  std::copy(std::begin(Code), std::end(Code), Text.Data.begin());
  P.Img->Sections.push_back(std::move(Text));

  Va PrologueVa(Base), BodyVa(Base + 0x08);
  FuncRecord Pro;
  Pro.Start = PrologueVa;
  Pro.End = BodyVa;
  Pro.Chunks.push_back({Pro.Start, Pro.End});
  Pro.InstrRvas = {0x00, 0x05};
  Pro.Edges = {{0x08, EdgeTag::TailCall}};
  Pro.Blocks = {{0x00, 0x08, 0, 2, 0, 1, UINT32_MAX, BlockEnd::TailCall}};
  P.Functions.emplace(PrologueVa, std::move(Pro));
  P.Functions.emplace(BodyVa, record(BodyVa, 0x08, 9, {0x08, 0x0D, 0x10}));
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));

  Signatures S = analyzeSignatures(P, *D);
  const Signature *Body = S.of(BodyVa);
  ASSERT_NE(Body, nullptr);
  ASSERT_TRUE(llvm::any_of(Body->Params, [](const Param &Q) {
    return Q.Loc == ParamLoc::stack(0x28);
  }));
  const Signature *Sig = S.of(PrologueVa);
  ASSERT_NE(Sig, nullptr);
  // rcx, forwarded untouched, and the caller's fifth argument.
  EXPECT_EQ(Sig->Params.size(), Body->Params.size());
  EXPECT_TRUE(llvm::any_of(Sig->Params, [](const Param &Q) {
    return Q.Loc == ParamLoc::stack(0x28);
  }));
}

TEST(SignaturesTest, WrapperOfIntegerCalleeIsNoFloatReturn) {
  // slint's `Pin<&ItemTreeTO>::deref` at -O0 wraps `deref` and returns its
  // rax. `layout_info` derefs, then returns the double its later call
  // leaves in xmm0, which its own caller reads. That read is no evidence
  // for the wrapper; typed `double`, it lost the pointer and the
  // dereference after it became undefined.
  constexpr uint64_t Base = 0x140015000;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 0xA0;
  Text.Flags = SectionFlags::rx();
  Text.Data.resize(Text.Vsize, 0xCC);
  // wrapper @+0x00: sub rsp,0x38; mov [rsp+0x28],rcx; call inner;
  //                 mov [rsp+0x30],rax; add rsp,0x38; ret
  // (the -O0 spill makes rcx its own parameter)
  const uint8_t Wrapper[] = {0x48, 0x83, 0xEC, 0x38, 0x48, 0x89, 0x4C, 0x24,
                             0x28, 0xE8, 0x32, 0x00, 0x00, 0x00, 0x48, 0x89,
                             0x44, 0x24, 0x30, 0x48, 0x83, 0xC4, 0x38, 0xC3};
  std::copy(std::begin(Wrapper), std::end(Wrapper), Text.Data.begin());
  // inner @+0x40: mov rax,[rcx]; ret
  const uint8_t Inner[] = {0x48, 0x8B, 0x01, 0xC3};
  std::copy(std::begin(Inner), std::end(Inner), Text.Data.begin() + 0x40);
  // zero @+0x50: xorps xmm0,xmm0; ret
  const uint8_t Zero[] = {0x0F, 0x57, 0xC0, 0xC3};
  std::copy(std::begin(Zero), std::end(Zero), Text.Data.begin() + 0x50);
  // layout @+0x60: sub rsp,0x28; lea rcx,[rsp+0x20]; call wrapper;
  //                mov rax,[rax]; call zero; add rsp,0x28; ret
  // (passing rcx gives the wrapper its parameter from the call site)
  const uint8_t Layout[] = {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8D, 0x4C,
                            0x24, 0x20, 0xE8, 0x92, 0xFF, 0xFF, 0xFF,
                            0x48, 0x8B, 0x00, 0xE8, 0xDA, 0xFF, 0xFF,
                            0xFF, 0x48, 0x83, 0xC4, 0x28, 0xC3};
  std::copy(std::begin(Layout), std::end(Layout), Text.Data.begin() + 0x60);
  // user @+0x80: sub rsp,0x28; call layout; addsd xmm0,xmm0;
  //              add rsp,0x28; ret
  const uint8_t User[] = {0x48, 0x83, 0xEC, 0x28, 0xE8, 0xD7, 0xFF, 0xFF,
                          0xFF, 0xF2, 0x0F, 0x58, 0xC0, 0x48, 0x83, 0xC4,
                          0x28, 0xC3};
  std::copy(std::begin(User), std::end(User), Text.Data.begin() + 0x80);
  P.Img->Sections.push_back(std::move(Text));

  Va WrapperVa(Base), InnerVa(Base + 0x40), ZeroVa(Base + 0x50),
      LayoutVa(Base + 0x60), UserVa(Base + 0x80);
  P.Functions.emplace(WrapperVa, record(WrapperVa, 0x00, 0x18,
                                        {0x00, 0x04, 0x09, 0x0E, 0x13, 0x17}));
  P.Functions.emplace(InnerVa, record(InnerVa, 0x40, 4, {0x40, 0x43}));
  P.Functions.emplace(ZeroVa, record(ZeroVa, 0x50, 4, {0x50, 0x53}));
  P.Functions.emplace(LayoutVa, record(LayoutVa, 0x60, 0x1B,
                                       {0x60, 0x64, 0x69, 0x6E, 0x71, 0x76, 0x7A}));
  P.Functions.emplace(UserVa, record(UserVa, 0x80, 0x12,
                                     {0x80, 0x84, 0x89, 0x8D, 0x91}));
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));

  Signatures S = analyzeSignatures(P, *D);
  const Signature *Layout_ = S.of(LayoutVa);
  ASSERT_NE(Layout_, nullptr);
  ASSERT_TRUE(Layout_->HasRet && Layout_->Ret.Float);
  const Signature *Sig = S.of(WrapperVa);
  ASSERT_NE(Sig, nullptr);
  ASSERT_TRUE(Sig->HasRet);
  EXPECT_FALSE(Sig->Ret.Float);
  EXPECT_EQ(Sig->Ret.Bits, 64u);
}

TEST(SignaturesTest, MathImportsTakeAndReturnFloatingValues) {
  // caller: call [rip -> round slot]; call [rip -> ldexpf slot]; ret.
  // Call-site inference sees no integer argument set up, and would type
  // both `i64 f()`: the C prototypes put the floating values in xmm.
  constexpr uint64_t Base = 0x140030000;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 0x10;
  Text.Flags = SectionFlags::rx();
  Text.Data = {0xFF, 0x15, 0x1A, 0x00, 0x00, 0x00, 0xFF, 0x15,
               0x1C, 0x00, 0x00, 0x00, 0xC3, 0xCC, 0xCC, 0xCC};
  P.Img->Sections.push_back(std::move(Text));
  const Va Round(Base + 0x20), Ldexpf(Base + 0x28);
  P.Externs = std::make_shared<std::map<Va, Extern>>();
  P.Externs->emplace(Round, Extern{Round, "api-ms-win-crt-math-l1-1-0.dll!round"});
  P.Externs->emplace(Ldexpf,
                     Extern{Ldexpf, "api-ms-win-crt-math-l1-1-0.dll!ldexpf"});
  Va Caller(Base);
  P.Functions.emplace(Caller, record(Caller, 0, 0x0D, {0x00, 0x06, 0x0C}));
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));

  Signatures S = analyzeSignatures(P, *D);
  ASSERT_EQ(S.Externs.count(Round), 1u);
  const Signature &R = S.Externs.at(Round);
  ASSERT_EQ(R.Params.size(), 1u);
  EXPECT_TRUE(R.Params[0].Float);
  EXPECT_EQ(R.Params[0].Bits, 64u);
  ASSERT_TRUE(R.HasRet);
  EXPECT_TRUE(R.Ret.Float);
  EXPECT_EQ(R.Ret.Bits, 64u);

  ASSERT_EQ(S.Externs.count(Ldexpf), 1u);
  const Signature &L = S.Externs.at(Ldexpf);
  ASSERT_EQ(L.Params.size(), 2u);
  EXPECT_TRUE(L.Params[0].Float);
  EXPECT_EQ(L.Params[0].Bits, 32u);
  EXPECT_FALSE(L.Params[1].Float);
  EXPECT_EQ(L.Params[1].Bits, 32u);
  EXPECT_TRUE(L.Ret.Float);
  EXPECT_EQ(L.Ret.Bits, 32u);
}

TEST(SignaturesTest, EntryCopyThroughParameterRecordsItsSize) {
  // rustc -O0 `Arc::new(inner)`: the by-value argument arrives as a
  // pointer, spilled and reloaded, and is copied whole into a local:
  //   push rbp; sub rsp, 0x20; lea rbp, [rsp + 0x20]
  //   mov [rbp - 8], rcx; lea rcx, [rbp - 0x20]; mov rdx, [rbp - 8]
  //   mov r8d, 0x100; call [memcpy]; add rsp, 0x20; pop rbp; ret
  // A caller's object behind rcx spans those 0x100 bytes; the local
  // destination is no parameter.
  constexpr uint64_t Base = 0x140030000;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 0x28;
  Text.Flags = SectionFlags::rx();
  Text.Data = {0x55, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8D, 0x6C, 0x24, 0x20,
               0x48, 0x89, 0x4D, 0xF8, 0x48, 0x8D, 0x4D, 0xE0, 0x48, 0x8B,
               0x55, 0xF8, 0x41, 0xB8, 0x00, 0x01, 0x00, 0x00, 0xFF, 0x15,
               0x0E, 0x00, 0x00, 0x00, 0x48, 0x83, 0xC4, 0x20, 0x5D, 0xC3};
  P.Img->Sections.push_back(std::move(Text));
  const Va Memcpy(Base + 0x30);
  P.Externs = std::make_shared<std::map<Va, Extern>>();
  P.Externs->emplace(Memcpy, Extern{Memcpy, "VCRUNTIME140.dll!memcpy"});
  Va Start(Base);
  P.Functions.emplace(Start, record(Start, 0, 0x28,
                                    {0x00, 0x01, 0x05, 0x0A, 0x0E, 0x12, 0x16,
                                     0x1C, 0x22, 0x26, 0x27}));
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));

  Signatures S = analyzeSignatures(P, *D);
  ASSERT_EQ(S.ArgCopies.count(Start), 1u);
  const std::vector<std::pair<unsigned, uint64_t>> Want{{0u, 0x100u}};
  EXPECT_EQ(S.ArgCopies.at(Start), Want);
}

TEST(SignaturesTest, CopyAfterBranchAndCallReloadsTheSpilledParameter) {
  // rustc -O0 `scheduler::Handle::spawn(self, future)`: the future pointer
  // is spilled on entry and reloaded for the copy past an enum branch and
  // an unrelated call that clobbers rdx:
  //   sub rsp, 0x28; mov [rsp + 0x20], rdx; test rcx, rcx; je next
  //   next: call [tick]; lea rcx, [rsp]; mov rdx, [rsp + 0x20]
  //   mov r8d, 0x4a8; call [memcpy]; add rsp, 0x28; ret
  constexpr uint64_t Base = 0x140030000;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 0x2E;
  Text.Flags = SectionFlags::rx();
  Text.Data = {0x48, 0x83, 0xEC, 0x28, 0x48, 0x89, 0x54, 0x24, 0x20, 0x48, 0x85, 0xC9,
               0x74, 0x00, 0xFF, 0x15, 0x2C, 0x00, 0x00, 0x00, 0x48, 0x8D, 0x0C, 0x24,
               0x48, 0x8B, 0x54, 0x24, 0x20, 0x41, 0xB8, 0xA8, 0x04, 0x00, 0x00, 0xFF,
               0x15, 0x1F, 0x00, 0x00, 0x00, 0x48, 0x83, 0xC4, 0x28, 0xC3};
  P.Img->Sections.push_back(std::move(Text));
  const Va Tick(Base + 0x40), Memcpy(Base + 0x48);
  P.Externs = std::make_shared<std::map<Va, Extern>>();
  P.Externs->emplace(Tick, Extern{Tick, "KERNEL32.dll!GetTickCount"});
  P.Externs->emplace(Memcpy, Extern{Memcpy, "VCRUNTIME140.dll!memcpy"});
  Va Start(Base);
  FuncRecord F = record(Start, 0, 0x2E,
                        {0x00, 0x04, 0x09, 0x0C, 0x0E, 0x14, 0x18, 0x1D, 0x23, 0x29, 0x2D});
  F.Blocks[0].End = 0x0E;
  F.Blocks[0].InstrsEnd = 4;
  F.Blocks[0].EndKind = BlockEnd::Branch;
  BlockRec Next;
  Next.Start = 0x0E;
  Next.End = 0x2E;
  Next.InstrsBegin = 4;
  Next.InstrsEnd = 11;
  Next.EndKind = BlockEnd::Return;
  F.Blocks.push_back(Next);
  P.Functions.emplace(Start, std::move(F));
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));

  Signatures S = analyzeSignatures(P, *D);
  ASSERT_EQ(S.ArgCopies.count(Start), 1u);
  const std::vector<std::pair<unsigned, uint64_t>> Want{{1u, 0x4A8u}};
  EXPECT_EQ(S.ArgCopies.at(Start), Want);
}

TEST(SignaturesTest, LibraryMatchIgnoresTrailingArchiveAlignmentPadding) {
  constexpr uint64_t Base = 0x140009000;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 6;
  Text.Flags = SectionFlags::rx();
  Text.Data = {0x8B, 0xC1, 0xC3, 0x90, 0x90, 0x90};
  P.Img->Sections.push_back(std::move(Text));
  Va Start(Base);
  P.Functions.emplace(Start, record(Start, 0, 3, {0, 2}));

  LibraryDatabase DB;
  LibraryFunction F;
  F.Name = "aligned_function";
  F.Size = 6;
  F.Bytes = {0x8B, 0xC1, 0xC3, 0x90, 0x90, 0x90};
  DB.Functions.push_back(F);
  EXPECT_EQ(matchLibraryFunctions(P, DB).size(), 1u);

  DB.Functions[0].Bytes[5] = 0x01;
  EXPECT_TRUE(matchLibraryFunctions(P, DB).empty());
}
TEST(SignaturesTest, LibraryPrototypeOverridesInferredSignature) {
  constexpr uint64_t Base = 0x140007000;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 0x10;
  Text.Flags = SectionFlags::rx();
  Text.Data = {0x8B, 0xC1, 0xC3};
  P.Img->Sections.push_back(std::move(Text));
  Va Start(Base);
  P.Functions.emplace(Start, record(Start, 0, 3, {0, 2}));
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));
  Signatures S = analyzeSignatures(P, *D);

  LibraryDatabase DB;
  LibraryFunction F;
  F.Name = "memcpy";
  F.MangledName = "memcpy";
  F.Size = 3;
  F.Bytes = {0x8B, 0xC1, 0xC3};
  LibraryPrototype Prototype;
  Prototype.ReturnType = "void *";
  Prototype.ReturnBits = 64;
  Prototype.Params = {{"destination", "void *", 64, false},
                      {"source", "const void *", 64, false},
                      {"count", "size_t", 64, false}};
  F.Prototype = Prototype;
  DB.Functions.push_back(F);
  LibraryMatch Match{Start, 0};
  applyLibraryMatches(P, S, llvm::ArrayRef<LibraryMatch>(&Match, 1), DB);

  ASSERT_NE(S.of(Start), nullptr);
  EXPECT_EQ(P.Names->at(Start), "memcpy");
  EXPECT_EQ(S.of(Start)->SigSource, Signature::Source::Library);
  ASSERT_EQ(S.of(Start)->Params.size(), 3u);
  EXPECT_EQ(S.of(Start)->Params[0].Name, "destination");
  EXPECT_EQ(S.of(Start)->Params[2].Loc.Tag, ParamLoc::Kind::Reg);
}

TEST(SignaturesTest, LibraryMatchesDisambiguateFunctionNames) {
  Program P;
  P.Names = std::make_shared<std::map<Va, std::string>>();
  Va First(0x140008000), Second(0x140008100);
  FuncRecord FirstFunction, SecondFunction;
  FirstFunction.Start = First;
  SecondFunction.Start = Second;
  FirstFunction.Name = SecondFunction.Name = "Widget::run";
  P.Functions.emplace(First, std::move(FirstFunction));
  P.Functions.emplace(Second, std::move(SecondFunction));
  (*P.Names)[First] = (*P.Names)[Second] = "Widget::run";

  Signatures S;
  LibraryDatabase DB;
  applyLibraryMatches(P, S, {}, DB);

  EXPECT_NE(P.Names->at(First), P.Names->at(Second));
  EXPECT_EQ(P.Functions.at(First).Name, P.Names->at(First));
  EXPECT_EQ(P.Functions.at(Second).Name, P.Names->at(Second));
}
TEST(SignaturesTest, LookupUsesFunctionStart) {
  Signatures S;
  Signature Sig;
  S.Funcs.emplace(Va(0x140001000), Sig);

  ASSERT_NE(S.of(Va(0x140001000)), nullptr);
  EXPECT_EQ(S.of(Va(0x140001001)), nullptr);
}

TEST(SignaturesTest, TailJumpSetupBackfillsUnreadPrefix) {
  // The CRT hands argc/argv/envp to main through a tail jump. The setup
  // prefix at the jump backfills parameters the body never reads.
  constexpr uint64_t Base = 0x14000A000;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 0x30;
  Text.Flags = SectionFlags::rx();
  Text.Data.resize(Text.Vsize, 0xCC);
  const uint8_t Code[] = {
      0x4C, 0x8B, 0xC7, // jumper: mov r8, rdi
      0x48, 0x8B, 0xD3, // mov rdx, rbx
      0x8B, 0x08,       // mov ecx, dword ptr [rax]
      0xE9, 0x13, 0x00, 0x00, 0x00, // jmp callee
      0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
      0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
      0xCC, 0xCC, 0xCC,
      0x8B, 0xC1, // callee: mov eax, ecx (reads ecx only)
      0xC3,       // ret
  };
  std::copy(std::begin(Code), std::end(Code), Text.Data.begin());
  P.Img->Sections.push_back(std::move(Text));

  Va Jumper(Base), Callee(Base + 0x20);
  P.Functions.emplace(Jumper, record(Jumper, 0, 0xD, {0, 3, 6, 8}));
  P.Functions.emplace(Callee, record(Callee, 0x20, 3, {0x20, 0x22}));
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));

  Signatures S = analyzeSignatures(P, *D);
  const Signature *Sig = S.of(Callee);
  ASSERT_NE(Sig, nullptr);
  // Body reads ecx (32 bits); the tail-jump prefix adds rdx and r8.
  ASSERT_EQ(Sig->Params.size(), 3u);
  EXPECT_EQ(Sig->Params[0].Bits, 32u);
  EXPECT_EQ(Sig->Params[1].Bits, 64u);
  EXPECT_EQ(Sig->Params[2].Bits, 64u);
}

TEST(SignaturesTest, ShortTailPrefixDoesNotVetoDirectPrefix) {
  // A tail path that leaves registers unset must not veto a unanimous
  // direct-call prefix: the tail path may simply ignore those registers.
  constexpr uint64_t Base = 0x14000B000;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 0x50;
  Text.Flags = SectionFlags::rx();
  Text.Data.resize(Text.Vsize, 0xCC);
  // callee @ 0: mov eax, ecx; ret (reads ecx only)
  Text.Data[0] = 0x8B;
  Text.Data[1] = 0xC1;
  Text.Data[2] = 0xC3;
  // direct caller @ 0x20: mov edx, 5; mov ecx, 7; call callee; ret
  Text.Data[0x20] = 0xBA;
  Text.Data[0x21] = 0x05;
  Text.Data[0x22] = 0x00;
  Text.Data[0x23] = 0x00;
  Text.Data[0x24] = 0x00;
  Text.Data[0x25] = 0xB9;
  Text.Data[0x26] = 0x07;
  Text.Data[0x27] = 0x00;
  Text.Data[0x28] = 0x00;
  Text.Data[0x29] = 0x00;
  Text.Data[0x2A] = 0xE8;
  Text.Data[0x2B] = 0xD1;
  Text.Data[0x2C] = 0xFF;
  Text.Data[0x2D] = 0xFF;
  Text.Data[0x2E] = 0xFF;
  Text.Data[0x2F] = 0xC3;
  // tail jumper @ 0x40: xor ecx, ecx; jmp callee
  Text.Data[0x40] = 0x31;
  Text.Data[0x41] = 0xC9;
  Text.Data[0x42] = 0xE9;
  Text.Data[0x43] = 0xB9;
  Text.Data[0x44] = 0xFF;
  Text.Data[0x45] = 0xFF;
  Text.Data[0x46] = 0xFF;
  P.Img->Sections.push_back(std::move(Text));

  Va Callee(Base), Caller(Base + 0x20), Jumper(Base + 0x40);
  P.Functions.emplace(Callee, record(Callee, 0, 3, {0, 2}));
  P.Functions.emplace(Caller,
                       record(Caller, 0x20, 0x10, {0x20, 0x25, 0x2A, 0x2F}));
  P.Functions.emplace(Jumper, record(Jumper, 0x40, 7, {0x40, 0x42}));
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));

  Signatures S = analyzeSignatures(P, *D);
  const Signature *Sig = S.of(Callee);
  ASSERT_NE(Sig, nullptr);
  // Direct callers unanimously set up two registers; the short tail
  // prefix abstains instead of vetoing.
  ASSERT_EQ(Sig->Params.size(), 2u);
}

TEST(SignaturesTest, OverwrittenXmm0ReadDoesNotInferFloatReturn) {
  // A caller that clobbers xmm0 after the call, then reads the new value,
  // must not attribute a float return: the read observes the overwrite.
  constexpr uint64_t Base = 0x14000C000;
  Program P;
  P.Img = std::make_shared<Image>();
  P.Img->Base = Va(Base);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Va(Base);
  Text.Vsize = 0x30;
  Text.Flags = SectionFlags::rx();
  Text.Data.resize(Text.Vsize, 0xCC);
  // callee @ 0: mov eax, ecx; ret (scalar int function, no xmm use)
  Text.Data[0] = 0x8B;
  Text.Data[1] = 0xC1;
  Text.Data[2] = 0xC3;
  // caller @ 0x20: call callee; xorps xmm0, xmm0; movaps xmm1, xmm0; ret
  Text.Data[0x20] = 0xE8;
  Text.Data[0x21] = 0xDB;
  Text.Data[0x22] = 0xFF;
  Text.Data[0x23] = 0xFF;
  Text.Data[0x24] = 0xFF;
  Text.Data[0x25] = 0x0F;
  Text.Data[0x26] = 0x57;
  Text.Data[0x27] = 0xC0;
  Text.Data[0x28] = 0x0F;
  Text.Data[0x29] = 0x28;
  Text.Data[0x2A] = 0xC8;
  Text.Data[0x2B] = 0xC3;
  P.Img->Sections.push_back(std::move(Text));

  Va Callee(Base), Caller(Base + 0x20);
  P.Functions.emplace(Callee, record(Callee, 0, 3, {0, 2}));
  P.Functions.emplace(Caller,
                       record(Caller, 0x20, 0xC, {0x20, 0x25, 0x28, 0x2B}));
  auto D = Disasm::create(*P.Img);
  ASSERT_TRUE(static_cast<bool>(D));

  Signatures S = analyzeSignatures(P, *D);
  const Signature *Sig = S.of(Callee);
  ASSERT_NE(Sig, nullptr);
  ASSERT_TRUE(Sig->HasRet);
  EXPECT_FALSE(Sig->Ret.Float);
}
