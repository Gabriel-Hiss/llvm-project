//===- PairReturnsTest.cpp - rax:rdx return evidence ----------------------===//
#include "PairReturns.h"

#include "revenant/Disasm/Disasm.h"
#include "revenant/Object/PeFile.h"

#include "gtest/gtest.h"
#include "llvm/Support/Error.h"

#include <cstdint>
#include <memory>
#include <vector>

using namespace revenant;

namespace {

/// A one-block function at 0x140001000 holding `Code`.
Function oneBlock(const std::vector<uint8_t> &Code) {
  Image Img;
  Img.Base = Va(0x140000000);
  Section Sec;
  Sec.Name = ".text";
  Sec.SecVa = Va(0x140001000);
  Sec.Vsize = Code.size();
  Sec.Data = Code;
  Sec.Flags = SectionFlags::rx();
  Img.Sections.push_back(Sec);
  auto D = Disasm::create(Img);
  EXPECT_TRUE(!!D) << llvm::toString(D.takeError());
  Function F;
  F.Start = Sec.SecVa;
  F.End = Va(Sec.SecVa.Value + Code.size());
  F.Instrs = D->decodeSlice(Sec.SecVa, Code);
  BasicBlock B;
  B.Start = F.Start;
  B.End = F.End;
  B.InstrsEnd = F.Instrs.size();
  F.Blocks.push_back(B);
  F.Chunks.push_back({F.Start, F.End});
  return F;
}

/// Indirect call sites of a one-block function whose rdx result is read.
llvm::DenseSet<uint64_t> indirectPairSites(const std::vector<uint8_t> &Code,
                                           bool ReturnsPair = false) {
  llvm::DenseSet<uint64_t> Targets, Sites;
  PairReturnScanner().scan(oneBlock(Code), Targets, ReturnsPair, nullptr,
                           &Sites);
  return Sites;
}

TEST(PairReturns, VtableCallThroughReturnedRdxMarksThePair) {
  // slint's send_exit_events: a Rust-ABI method returns `&dyn Trait` in
  // rax:rdx and the caller dispatches through the returned vtable. Without
  // the pair, rdx was undef after the first call, the load through it was
  // UB, and the optimizer deleted the rest of the path.
  //   call [rcx+0x50]; nop; mov rcx, rax; call [rdx+0xa0]; ret
  llvm::DenseSet<uint64_t> Sites =
      indirectPairSites({0xff, 0x51, 0x50, 0x90, 0x48, 0x89, 0xc1, 0xff, 0x92,
                         0xa0, 0x00, 0x00, 0x00, 0xc3});
  EXPECT_EQ(Sites.size(), 1u);
  EXPECT_TRUE(Sites.count(0x140001000));
}

TEST(PairReturns, VtableCallThroughReloadedRdxIsNoPair) {
  //   call [rcx+0x50]; mov rdx, rax; call [rdx+0x8]; ret
  llvm::DenseSet<uint64_t> Sites = indirectPairSites(
      {0xff, 0x51, 0x50, 0x48, 0x89, 0xc2, 0xff, 0x52, 0x08, 0xc3});
  EXPECT_TRUE(Sites.empty());
}

TEST(PairReturns, VtableCallReachingAPairReturnMarksThePair) {
  // `Waker::clone` returns the vtable's `clone` result: rax:rdx reach the
  // `ret` unchanged. Lifted as one word, the cloned waker's data pointer
  // was lost and tokio woke a null task.
  //   sub rsp, 0x28; mov rax, [rcx]; call rax; nop; add rsp, 0x28; ret
  std::vector<uint8_t> Code = {0x48, 0x83, 0xec, 0x28, 0x48, 0x8b, 0x01, 0xff,
                               0xd0, 0x90, 0x48, 0x83, 0xc4, 0x28, 0xc3};
  EXPECT_TRUE(indirectPairSites(Code, /*ReturnsPair=*/false).empty());
  llvm::DenseSet<uint64_t> Sites = indirectPairSites(Code, /*ReturnsPair=*/true);
  EXPECT_EQ(Sites.size(), 1u);
  EXPECT_TRUE(Sites.count(0x140001007));
}

TEST(PairReturns, RegisterCallToAnImportIsNoPair) {
  // An o3 `io::Error::last_os_error` caller keeps `GetLastError` in rsi;
  // the import leaves rdx scratch, so the pair return's rdx is not its.
  //   sub rsp, 0x28; mov rsi, [rip + 0x100]; call rsi; nop;
  //   add rsp, 0x28; ret
  std::vector<uint8_t> Code = {0x48, 0x83, 0xec, 0x28, 0x48, 0x8b, 0x35,
                               0x00, 0x01, 0x00, 0x00, 0xff, 0xd6, 0x90,
                               0x48, 0x83, 0xc4, 0x28, 0xc3};
  std::map<Va, Extern> Imports;
  Imports[Va(0x14000110b)] = {Va(0x14000110b), "kernel32.dll!GetLastError"};
  PairReturnScanner Scanner;
  Scanner.setImports(&Imports);
  llvm::DenseSet<uint64_t> Targets, Sites;
  Scanner.scan(oneBlock(Code), Targets, /*ReturnsPair=*/true, nullptr, &Sites);
  EXPECT_TRUE(Sites.empty());
  // Without the import table the same call is an unknown pointer's.
  EXPECT_EQ(indirectPairSites(Code, /*ReturnsPair=*/true).size(), 1u);
}

TEST(PairReturns, TailForwardReportsTheCallee) {
  // `clone_waker`: sub rsp, 0x38; call raw_waker; nop; add rsp, 0x38; ret
  llvm::SmallVector<uint64_t, 2> Callees;
  EXPECT_TRUE(PairReturnScanner().forwardsAtReturns(
      oneBlock({0x48, 0x83, 0xec, 0x38, 0xe8, 0x00, 0x00, 0x00, 0x00, 0x90,
                0x48, 0x83, 0xc4, 0x38, 0xc3}),
      Callees));
  ASSERT_EQ(Callees.size(), 1u);
  EXPECT_EQ(Callees[0], 0x140001009u);
}

TEST(PairReturns, RaxRewrittenAfterTheCallIsNoForward) {
  //   call next; mov rax, rcx; ret
  llvm::SmallVector<uint64_t, 2> Callees;
  EXPECT_FALSE(PairReturnScanner().forwardsAtReturns(
      oneBlock({0xe8, 0x00, 0x00, 0x00, 0x00, 0x48, 0x89, 0xc8, 0xc3}),
      Callees));
}

} // namespace
