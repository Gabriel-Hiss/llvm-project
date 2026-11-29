//==- unittests/Analysis/JumpTableTest.cpp - jump-table recovery -----------==//
//
// Exercise the target operand adapter and a region-bounded table recovery
// regression from crates/analysis/src/jump_table.rs.
//
//===----------------------------------------------------------------------===//

#include "revenant/Analysis/JumpTable.h"
#include "revenant/Disasm/Disasm.h"

#include "gtest/gtest.h"
#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <vector>

#include "llvm/Support/Endian.h"
using namespace revenant;

namespace {

class Hooks final : public TargetHooks {
public:
  llvm::StringRef mnemonic(const Instr &) const override { return {}; }
  bool isFiller(const Instr &) const override { return false; }
  TrapKind trapKind(const Instr &) const override { return TrapKind::NotTrap; }
  bool isNopOrInt3(const Instr &) const override { return false; }
  bool isOpaqueTailJmp(const Image &, const Instr &) const override {
    return false;
  }
  std::optional<int64_t> stackDelta(const Instr &) const override {
    return std::nullopt;
  }
  StackSlots stackSlots(const Instr &) const override { return {}; }
  FpEstablish fpEstablish(const Instr &) const override { return {}; }
  bool restoresSpFromFp(const Instr &) const override { return false; }
  std::optional<int64_t> movEaxImm(const Instr &) const override {
    return std::nullopt;
  }
  bool writesSpDynamically(const Instr &) const override { return false; }
  const JtInsnOps *jumpTableInsnOps() const override {
    return getX86JumpTableInsnOps();
  }
  std::optional<JumpTableInfo>
  matchJumpTable(const Image &, llvm::ArrayRef<std::pair<Va, Va>>,
                 llvm::ArrayRef<BasicBlock>, llvm::ArrayRef<Instr>, size_t,
                 const std::vector<Va> &, const std::vector<Va> &,
                 const std::map<Va, uint64_t> &) const override {
    return std::nullopt;
  }
};

static std::vector<Instr> decode(const Image &Img, Va Start, Va End) {
  auto D = Disasm::create(Img);
  EXPECT_TRUE((bool)D);
  if (!D)
    return {};
  std::vector<Instr> Out;
  for (Va P = Start; P < End;) {
    auto I = D->decodeOne(P);
    if (!I)
      break;
    P = I->nextVa();
    Out.push_back(std::move(*I));
  }
  return Out;
}

class JumpTableOperandTest : public testing::Test {
protected:
  Image Img;
  std::optional<Disasm> Decoder;

  void SetUp() override {
    Img.Base = Va(0x140000000);
    Section Text;
    Text.Name = ".text";
    Text.SecVa = Img.Base;
    Text.Vsize = 8;
    Text.Flags = SectionFlags::rx();
    Text.Data = {0x48, 0x63, 0x04, 0x81, 0x83, 0xf8, 0x07, 0x77};
    Img.Sections.push_back(std::move(Text));
    auto D = Disasm::create(Img);
    ASSERT_TRUE((bool)D);
    Decoder = std::move(*D);
  }
};

TEST_F(JumpTableOperandTest, RecognizesSignedRelativeTableLoad) {
  auto I = Decoder->decodeOne(Img.Base);
  ASSERT_TRUE(I);
  JtInsn O = getX86JumpTableInsnOps()->operands(*I);
  EXPECT_EQ(O.Mn, JtMnemonic::Movsxd);
  EXPECT_EQ(O.Op0, JtOpKind::Reg);
  EXPECT_EQ(O.Op1, JtOpKind::Mem);
  EXPECT_NE(O.MemIndex, 0u);
  EXPECT_EQ(O.MemScale, 4u);
  EXPECT_EQ(O.MemSize, 4u);
}

TEST_F(JumpTableOperandTest, KeepsSignExtendedEightBitGuardImmediate) {
  auto I = Decoder->decodeOne(Img.Base.wrappingAdd(4));
  ASSERT_TRUE(I);
  JtInsn O = getX86JumpTableInsnOps()->operands(*I);
  EXPECT_EQ(O.Mn, JtMnemonic::Cmp);
  EXPECT_EQ(O.Op0, JtOpKind::Reg);
  EXPECT_EQ(O.Op1, JtOpKind::Imm);
  EXPECT_EQ(O.Imm, 7);
  EXPECT_EQ(O.ImmForm, JtImmForm::I8Wide);
}

TEST(JumpTableRecoveryTest, UnrelatedGuardUsesCodeRangeBound) {
  std::vector<uint8_t> Bytes(0x300, 0xcc);
  const uint8_t Code[] = {
      0x49, 0x81, 0xf8, 0xff, 0xff, 0xff, 0x7f, // cmp r8, 0x7fffffff
      0x77, 0x17,                               // ja default
      0x48, 0x8d, 0x0d, 0xf0, 0x00, 0x00, 0x00, // lea rcx, [0x1100]
      0x48, 0x63, 0x04, 0x81,                   // movsxd rax, [rcx+rax*4]
      0x48, 0x01, 0xc8,                         // add rax, rcx
      0xff, 0xe0};                              // jmp rax
  std::copy(std::begin(Code), std::end(Code), Bytes.begin());
  Bytes[0x20] = 0xc3;
  Bytes[0x21] = 0xc3;
  const int32_t Offsets[] = {-0xe0, -0xdf, 0x100};
  for (size_t I = 0; I < std::size(Offsets); ++I)
    llvm::support::endian::write32le(Bytes.data() + 0x100 + 4 * I,
                                     (uint32_t)Offsets[I]);
  Image Img;
  Img.Base = Va(0x1000);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Img.Base;
  Text.Vsize = Bytes.size();
  Text.Data = std::move(Bytes);
  Text.Flags = SectionFlags::rx();
  Img.Sections.push_back(std::move(Text));

  std::vector<Instr> Instrs = decode(Img, Va(0x1000), Va(0x1019));
  ASSERT_EQ(Instrs.size(), 6u);
  std::vector<BasicBlock> Blocks(2);
  Blocks[0].Start = Va(0x1000);
  Blocks[0].End = Va(0x1009);
  Blocks[0].InstrsBegin = 0;
  Blocks[0].InstrsEnd = 2;
  Blocks[0].Edges = {{Va(0x1020), EdgeKind::CondTaken},
                     {Va(0x1009), EdgeKind::CondNotTaken}};
  Blocks[0].EndKind = BlockEnd::Branch;
  Blocks[1].Start = Va(0x1009);
  Blocks[1].End = Va(0x1019);
  Blocks[1].InstrsBegin = 2;
  Blocks[1].InstrsEnd = Instrs.size();
  std::set<Va> Refs;
  std::map<Va, uint64_t> Limits;
  std::pair<Va, Va> Range{Va(0x1000), Va(0x1022)};
  JumpTableCtx Ctx{Img, llvm::ArrayRef<std::pair<Va, Va>>(Range), Refs, Refs,
                   Limits};
  Hooks H;
  const JtInsnOps *Ops = H.jumpTableInsnOps();
  JtInsn TableLoad = Ops->operands(Instrs[3]);
  EXPECT_EQ(TableLoad.Mn, JtMnemonic::Movsxd);
  EXPECT_EQ(TableLoad.MemScale, 4u);
  EXPECT_EQ(TableLoad.MemDisp, 0u);
  EXPECT_EQ(Ops->operands(Instrs[2]).MemDisp, 0x1100u);
  EXPECT_EQ(Instrs[5].Flow, FlowKind::IndirectBranch);
  EXPECT_TRUE(jumpTableDataSpan(Ctx, H, Instrs, Blocks, 1));
  auto Result = resolveJumpTable(Ctx, H, Blocks, Instrs, 1);
  ASSERT_TRUE(Result);
  EXPECT_FALSE(Result->Guard);
  ASSERT_EQ(Result->Targets.size(), 2u);
  EXPECT_EQ(Result->Targets[0].first, Va(0x1020));
  EXPECT_EQ(Result->Targets[1].first, Va(0x1021));
}

TEST(JumpTableRecoveryTest, MsvcImageBaseTableUsesRvaEntries) {
  std::vector<uint8_t> Bytes(0x300, 0xcc);
  const uint8_t Code[] = {0x48, 0x8d, 0x15, 0xf9, 0xff, 0xff, 0xff,
                          0x8b, 0x8c, 0x82, 0x00, 0x02, 0x00, 0x00,
                          0x48, 0x01, 0xd1, 0xff, 0xe1};
  std::copy(std::begin(Code), std::end(Code), Bytes.begin());
  llvm::support::endian::write32le(Bytes.data() + 0x200, 0x40);
  llvm::support::endian::write32le(Bytes.data() + 0x204, 0x41);
  llvm::support::endian::write32le(Bytes.data() + 0x208, 0x1000);
  Bytes[0x40] = 0xc3;
  Bytes[0x41] = 0xc3;
  Image Img;
  Img.Base = Va(0x140000000);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Img.Base;
  Text.Vsize = Bytes.size();
  Text.Data = std::move(Bytes);
  Text.Flags = SectionFlags::rx();
  Img.Sections.push_back(std::move(Text));

  std::vector<Instr> Instrs =
      decode(Img, Img.Base, Img.Base.wrappingAdd(sizeof(Code)));
  ASSERT_EQ(Instrs.size(), 4u);
  BasicBlock Dispatch;
  Dispatch.Start = Img.Base;
  Dispatch.End = Img.Base.wrappingAdd(sizeof(Code));
  Dispatch.InstrsBegin = 0;
  Dispatch.InstrsEnd = Instrs.size();
  Dispatch.EndKind = BlockEnd::UnresolvedIndirect;
  std::vector<BasicBlock> Blocks{Dispatch};
  std::set<Va> Refs;
  std::map<Va, uint64_t> Limits;
  std::pair<Va, Va> Range{Img.Base, Img.Base.wrappingAdd(0x100)};
  JumpTableCtx Ctx{Img, llvm::ArrayRef<std::pair<Va, Va>>(Range), Refs, Refs,
                   Limits};
  Hooks H;
  auto Result = resolveJumpTable(Ctx, H, Blocks, Instrs, 0);
  ASSERT_TRUE(Result);
  EXPECT_EQ(Result->Table, Img.Base.wrappingAdd(0x200));
  ASSERT_EQ(Result->Targets.size(), 2u);
  EXPECT_EQ(Result->Targets[0].first, Img.Base.wrappingAdd(0x40));
  EXPECT_EQ(Result->Targets[1].first, Img.Base.wrappingAdd(0x41));
}

// MSVC bounds the switch on a 32-bit register and copies it into the index
// (`cmp edx,N; ja default; mov eax,edx; mov eax,[r9+rax*4+T]`). The guard's
// compare names `edx` while the trace tracks `rdx`; they are the same
// location, so the guard must bound the table. Shape of sqlite-cl-o2pgo
// sqlite3VdbeSerialGet, whose cases were otherwise never discovered.
TEST(JumpTableRecoveryTest, SubRegisterGuardBoundsMsvcTable) {
  std::vector<uint8_t> Bytes(0x300, 0xcc);
  const uint8_t Code[] = {
      0x4c, 0x8d, 0x0d, 0xf9, 0xff, 0xff, 0xff, // lea r9,[rip-7] (image base)
      0x83, 0xfa, 0x02,                         // cmp edx,2
      0x77, 0x54,                               // ja +0x60 (default)
      0x8b, 0xc2,                               // mov eax,edx
      0x41, 0x8b, 0x84, 0x81, 0x00, 0x02, 0x00, 0x00, // mov eax,[r9+rax*4+200h]
      0x49, 0x03, 0xc1,                         // add rax,r9
      0xff, 0xe0};                              // jmp rax
  std::copy(std::begin(Code), std::end(Code), Bytes.begin());
  // Three cases bounded by the guard, then a fourth dword that also points
  // at code: only the guard keeps the walk from taking it.
  for (uint32_t I = 0; I < 4; ++I) {
    llvm::support::endian::write32le(Bytes.data() + 0x200 + 4 * I, 0x40 + I);
    Bytes[0x40 + I] = 0xc3;
  }
  Bytes[0x60] = 0xc3;
  Image Img;
  Img.Base = Va(0x140000000);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Img.Base;
  Text.Vsize = Bytes.size();
  Text.Data = std::move(Bytes);
  Text.Flags = SectionFlags::rx();
  Img.Sections.push_back(std::move(Text));

  std::vector<Instr> Instrs =
      decode(Img, Img.Base, Img.Base.wrappingAdd(sizeof(Code)));
  ASSERT_EQ(Instrs.size(), 7u);
  std::vector<BasicBlock> Blocks(2);
  Blocks[0].Start = Img.Base;
  Blocks[0].End = Img.Base.wrappingAdd(12);
  Blocks[0].InstrsBegin = 0;
  Blocks[0].InstrsEnd = 3;
  Blocks[0].Edges = {{Img.Base.wrappingAdd(0x60), EdgeKind::CondTaken},
                     {Img.Base.wrappingAdd(12), EdgeKind::CondNotTaken}};
  Blocks[0].EndKind = BlockEnd::Branch;
  Blocks[1].Start = Img.Base.wrappingAdd(12);
  Blocks[1].End = Img.Base.wrappingAdd(sizeof(Code));
  Blocks[1].InstrsBegin = 3;
  Blocks[1].InstrsEnd = Instrs.size();
  Blocks[1].EndKind = BlockEnd::UnresolvedIndirect;
  std::set<Va> Refs;
  std::map<Va, uint64_t> Limits;
  std::pair<Va, Va> Range{Img.Base, Img.Base.wrappingAdd(0x100)};
  JumpTableCtx Ctx{Img, llvm::ArrayRef<std::pair<Va, Va>>(Range), Refs, Refs,
                   Limits};
  Hooks H;
  auto Result = resolveJumpTable(Ctx, H, Blocks, Instrs, 1);
  ASSERT_TRUE(Result);
  EXPECT_TRUE(Result->Guard);
  EXPECT_EQ(Result->Table, Img.Base.wrappingAdd(0x200));
  ASSERT_EQ(Result->Targets.size(), 3u);
  EXPECT_EQ(Result->Targets[2].first, Img.Base.wrappingAdd(0x42));
}

TEST(JumpTableRecoveryTest, ClangTwoLevelByteTableResolvesCases) {
  std::vector<uint8_t> Bytes(0x500, 0xcc);
  const uint8_t Code[] = {
      0x48, 0x8d, 0x0d, 0xf9, 0x02, 0x00, 0x00, // lea rcx,[0x1300]
      0x0f, 0xb6, 0x84, 0x01, 0x00, 0xff, 0xff, 0xff, // movzx eax,[rcx+rax-100h]
      0x48, 0x63, 0x04, 0x81, // movsxd rax,[rcx+rax*4]
      0x48, 0x01, 0xc8,       // add rax,rcx
      0xff, 0xe0};            // jmp rax
  std::copy(std::begin(Code), std::end(Code), Bytes.begin());
  Bytes[0x40] = 0xc3;
  Bytes[0x41] = 0xc3;
  Bytes[0x200] = 0;
  Bytes[0x201] = 1;
  Bytes[0x202] = 2;
  llvm::support::endian::write32le(Bytes.data() + 0x300, (uint32_t)-0x2c0);
  llvm::support::endian::write32le(Bytes.data() + 0x304, (uint32_t)-0x2bf);
  llvm::support::endian::write32le(Bytes.data() + 0x308, 0x1000);
  Image Img;
  Img.Base = Va(0x1000);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Img.Base;
  Text.Vsize = Bytes.size();
  Text.Data = std::move(Bytes);
  Text.Flags = SectionFlags::rx();
  Img.Sections.push_back(std::move(Text));
  std::vector<Instr> Instrs =
      decode(Img, Img.Base, Img.Base.wrappingAdd(sizeof(Code)));
  ASSERT_EQ(Instrs.size(), 5u);
  BasicBlock Dispatch;
  Dispatch.Start = Img.Base;
  Dispatch.End = Img.Base.wrappingAdd(sizeof(Code));
  Dispatch.InstrsBegin = 0;
  Dispatch.InstrsEnd = Instrs.size();
  Dispatch.EndKind = BlockEnd::UnresolvedIndirect;
  std::vector<BasicBlock> Blocks{Dispatch};
  std::set<Va> Refs;
  std::map<Va, uint64_t> Limits;
  std::pair<Va, Va> Range{Img.Base, Img.Base.wrappingAdd(0x100)};
  JumpTableCtx Ctx{Img, llvm::ArrayRef<std::pair<Va, Va>>(Range), Refs, Refs,
                   Limits};
  Hooks H;
  auto Result = resolveJumpTable(Ctx, H, Blocks, Instrs, 0);
  ASSERT_TRUE(Result);
  EXPECT_EQ(Result->Table, Img.Base.wrappingAdd(0x300));
  EXPECT_EQ(Result->EnumBase, Img.Base.wrappingAdd(0x200));
  ASSERT_EQ(Result->Targets.size(), 2u);
  EXPECT_EQ(Result->Targets[0].first, Img.Base.wrappingAdd(0x40));
  EXPECT_EQ(Result->Targets[1].first, Img.Base.wrappingAdd(0x41));
}

TEST(JumpTableRecoveryTest, GccMaskedDispatchUsesTrampolinePredecessor) {
  std::vector<uint8_t> Bytes(0x600, 0xcc);
  const uint8_t Setup[] = {
      0x48, 0x8b, 0x85, 0x60, 0x0c, 0x00, 0x00,
      0x48, 0x8d, 0x50, 0x04,
      0x48, 0x89, 0x95, 0x60, 0x0c, 0x00, 0x00,
      0x8b, 0x00,
      0x89, 0x85, 0x58, 0x0c, 0x00, 0x00,
      0x8b, 0x85, 0x58, 0x0c, 0x00, 0x00,
      0x83, 0xe0, 0x7f,
      0x89, 0xc0,
      0x48, 0x8d, 0x14, 0xc5, 0x00, 0x00, 0x00, 0x00,
      0x48, 0x8d, 0x05, 0xcc, 0x04, 0x00, 0x00,
      0x48, 0x8b, 0x04, 0x02,
      0xeb, 0x02};
  std::copy(std::begin(Setup), std::end(Setup), Bytes.begin());
  Bytes[sizeof(Setup)] = 0xff;
  Bytes[sizeof(Setup) + 1] = 0xe0;
  llvm::support::endian::write64le(Bytes.data() + 0x500, 0x1200);
  llvm::support::endian::write64le(Bytes.data() + 0x508, 0x1210);
  Bytes[0x200] = 0xc3;
  Bytes[0x210] = 0xc3;
  Image Img;
  Img.Base = Va(0x1000);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Img.Base;
  Text.Vsize = Bytes.size();
  Text.Data = std::move(Bytes);
  Text.Flags = SectionFlags::rx();
  Img.Sections.push_back(std::move(Text));

  std::vector<Instr> Instrs =
      decode(Img, Va(0x1000), Va(0x1000 + sizeof(Setup) + 2));
  ASSERT_GE(Instrs.size(), 3u);
  const size_t Tail = Instrs.size() - 1;
  std::vector<BasicBlock> Blocks(2);
  Blocks[0].Start = Va(0x1000);
  Blocks[0].End = Instrs[Tail].Addr;
  Blocks[0].InstrsBegin = 0;
  Blocks[0].InstrsEnd = Tail;
  Blocks[0].Edges = {{Instrs[Tail].Addr, EdgeKind::Jump}};
  Blocks[0].EndKind = BlockEnd::Branch;
  Blocks[1].Start = Instrs[Tail].Addr;
  Blocks[1].End = Instrs[Tail].nextVa();
  Blocks[1].InstrsBegin = Tail;
  Blocks[1].InstrsEnd = Instrs.size();
  Blocks[1].EndKind = BlockEnd::UnresolvedIndirect;
  std::set<Va> Refs;
  std::map<Va, uint64_t> Limits;
  std::pair<Va, Va> Range{Va(0x1000), Va(0x1600)};
  JumpTableCtx Ctx{Img, llvm::ArrayRef<std::pair<Va, Va>>(Range), Refs, Refs,
                   Limits};
  Hooks H;
  auto Result = resolveJumpTable(Ctx, H, Blocks, Instrs, 1);
  ASSERT_TRUE(Result);
  EXPECT_FALSE(Result->Guard);
  EXPECT_EQ(Result->Table, Va(0x1500));
  ASSERT_EQ(Result->Targets.size(), 2u);
  EXPECT_EQ(Result->Targets[0].first, Va(0x1200));
  EXPECT_EQ(Result->Targets[1].first, Va(0x1210));
}

// rustc's enum-state loop (tracing-subscriber's Directive::parse in
// backupD): the dispatch indexes with r14, which one path sets with
// `lea r14, [r10 + 4]` and another clears with `xor r14d, r14d`. The index
// is r14 itself on every path; the older `lea` in decode order belongs to
// one path only, and taking it made the lifted switch read `r10 + 4`.
TEST(JumpTableRecoveryTest, UnmodelledIndexWriteEndsTheTrace) {
  std::vector<uint8_t> Bytes(0x300, 0xcc);
  const uint8_t Code[] = {
      0x4d, 0x8d, 0x72, 0x04,                   // lea r14, [r10 + 4]
      0xeb, 0x03,                               // jmp dispatch
      0x45, 0x31, 0xf6,                         // xor r14d, r14d
      0x48, 0x8d, 0x0d, 0xf0, 0x00, 0x00, 0x00, // dispatch: lea rcx, [0x1100]
      0x4a, 0x63, 0x04, 0xb1,                   // movsxd rax, [rcx + r14*4]
      0x48, 0x01, 0xc8,                         // add rax, rcx
      0xff, 0xe0};                              // jmp rax
  std::copy(std::begin(Code), std::end(Code), Bytes.begin());
  Bytes[0x20] = 0xc3;
  Bytes[0x21] = 0xc3;
  const int32_t Offsets[] = {-0xe0, -0xdf, 0x100};
  for (size_t I = 0; I < std::size(Offsets); ++I)
    llvm::support::endian::write32le(Bytes.data() + 0x100 + 4 * I,
                                     (uint32_t)Offsets[I]);
  Image Img;
  Img.Base = Va(0x1000);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Img.Base;
  Text.Vsize = Bytes.size();
  Text.Data = std::move(Bytes);
  Text.Flags = SectionFlags::rx();
  Img.Sections.push_back(std::move(Text));

  std::vector<Instr> Instrs = decode(Img, Va(0x1000), Va(0x1019));
  ASSERT_EQ(Instrs.size(), 7u);
  std::vector<BasicBlock> Blocks(3);
  Blocks[0].Start = Va(0x1000);
  Blocks[0].End = Va(0x1006);
  Blocks[0].InstrsBegin = 0;
  Blocks[0].InstrsEnd = 2;
  Blocks[0].Edges = {{Va(0x1009), EdgeKind::Jump}};
  Blocks[0].EndKind = BlockEnd::Branch;
  Blocks[1].Start = Va(0x1006);
  Blocks[1].End = Va(0x1009);
  Blocks[1].InstrsBegin = 2;
  Blocks[1].InstrsEnd = 3;
  Blocks[1].Edges = {{Va(0x1009), EdgeKind::Fallthrough}};
  Blocks[1].EndKind = BlockEnd::Fallthrough;
  Blocks[2].Start = Va(0x1009);
  Blocks[2].End = Va(0x1019);
  Blocks[2].InstrsBegin = 3;
  Blocks[2].InstrsEnd = Instrs.size();
  Blocks[2].EndKind = BlockEnd::UnresolvedIndirect;
  std::set<Va> Refs;
  std::map<Va, uint64_t> Limits;
  std::pair<Va, Va> Range{Va(0x1000), Va(0x1022)};
  JumpTableCtx Ctx{Img, llvm::ArrayRef<std::pair<Va, Va>>(Range), Refs, Refs,
                   Limits};
  Hooks H;
  auto Result = resolveJumpTable(Ctx, H, Blocks, Instrs, 2);
  ASSERT_TRUE(Result);
  ASSERT_TRUE(Result->IndexLoc);
  const JtInsnOps *Ops = H.jumpTableInsnOps();
  unsigned R14 = Ops->fullReg(Ops->operands(Instrs[4]).MemIndex);
  EXPECT_EQ(Result->IndexLoc->first.Tag, CmpOperand::Kind::Reg);
  EXPECT_EQ(Result->IndexLoc->first.Reg, R14);
  EXPECT_EQ(Result->IndexLoc->second, 0);
  ASSERT_EQ(Result->Targets.size(), 2u);
  EXPECT_EQ(Result->Targets[0].first, Va(0x1020));
  EXPECT_EQ(Result->Targets[1].first, Va(0x1021));
}

// Each path into the dispatch sets the index with its own `lea` (r10 + 4 on
// one, r11 + 2 on the other). Neither block dominates the dispatch, so over
// the whole CFG the index is r14 as the dispatch reads it, not the source of
// whichever `lea` is nearest in decode order.
TEST(JumpTableRecoveryTest, WholeCfgTraceKeepsIndexSetOnEachPath) {
  std::vector<uint8_t> Bytes(0x300, 0xcc);
  const uint8_t Code[] = {
      0x85, 0xc9,                               // test ecx, ecx
      0x74, 0x06,                               // je 0x100a
      0x4d, 0x8d, 0x72, 0x04,                   // lea r14, [r10 + 4]
      0xeb, 0x04,                               // jmp 0x100e
      0x4d, 0x8d, 0x73, 0x02,                   // lea r14, [r11 + 2]
      0x48, 0x8d, 0x0d, 0xeb, 0x00, 0x00, 0x00, // lea rcx, [0x1100]
      0x4a, 0x63, 0x04, 0xb1,                   // movsxd rax, [rcx + r14*4]
      0x48, 0x01, 0xc8,                         // add rax, rcx
      0xff, 0xe0};                              // jmp rax
  std::copy(std::begin(Code), std::end(Code), Bytes.begin());
  Bytes[0x20] = 0xc3;
  Bytes[0x21] = 0xc3;
  const int32_t Offsets[] = {-0xe0, -0xdf, 0x100};
  for (size_t I = 0; I < std::size(Offsets); ++I)
    llvm::support::endian::write32le(Bytes.data() + 0x100 + 4 * I,
                                     (uint32_t)Offsets[I]);
  Image Img;
  Img.Base = Va(0x1000);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Img.Base;
  Text.Vsize = Bytes.size();
  Text.Data = std::move(Bytes);
  Text.Flags = SectionFlags::rx();
  Img.Sections.push_back(std::move(Text));

  std::vector<Instr> Instrs = decode(Img, Va(0x1000), Va(0x101e));
  ASSERT_EQ(Instrs.size(), 9u);
  std::vector<BasicBlock> Blocks(4);
  Blocks[0].Start = Va(0x1000);
  Blocks[0].End = Va(0x1004);
  Blocks[0].InstrsBegin = 0;
  Blocks[0].InstrsEnd = 2;
  Blocks[0].Edges = {{Va(0x100a), EdgeKind::CondTaken},
                     {Va(0x1004), EdgeKind::CondNotTaken}};
  Blocks[0].EndKind = BlockEnd::Branch;
  Blocks[1].Start = Va(0x1004);
  Blocks[1].End = Va(0x100a);
  Blocks[1].InstrsBegin = 2;
  Blocks[1].InstrsEnd = 4;
  Blocks[1].Edges = {{Va(0x100e), EdgeKind::Jump}};
  Blocks[1].EndKind = BlockEnd::Branch;
  Blocks[2].Start = Va(0x100a);
  Blocks[2].End = Va(0x100e);
  Blocks[2].InstrsBegin = 4;
  Blocks[2].InstrsEnd = 5;
  Blocks[2].Edges = {{Va(0x100e), EdgeKind::Fallthrough}};
  Blocks[2].EndKind = BlockEnd::Fallthrough;
  Blocks[3].Start = Va(0x100e);
  Blocks[3].End = Va(0x101e);
  Blocks[3].InstrsBegin = 5;
  Blocks[3].InstrsEnd = Instrs.size();
  Blocks[3].EndKind = BlockEnd::UnresolvedIndirect;
  std::set<Va> Refs;
  std::map<Va, uint64_t> Limits;
  std::pair<Va, Va> Range{Va(0x1000), Va(0x1022)};
  JumpTableCtx Ctx{Img, llvm::ArrayRef<std::pair<Va, Va>>(Range), Refs, Refs,
                   Limits};
  Hooks H;
  auto Result = resolveJumpTable(Ctx, H, Blocks, Instrs, 3, Va(0x1000));
  ASSERT_TRUE(Result);
  ASSERT_TRUE(Result->IndexLoc);
  const JtInsnOps *Ops = H.jumpTableInsnOps();
  unsigned R14 = Ops->fullReg(Ops->operands(Instrs[6]).MemIndex);
  EXPECT_EQ(Result->IndexLoc->first.Tag, CmpOperand::Kind::Reg);
  EXPECT_EQ(Result->IndexLoc->first.Reg, R14);
  EXPECT_EQ(Result->IndexLoc->second, 0);
  ASSERT_EQ(Result->Targets.size(), 2u);
  EXPECT_EQ(Result->Targets[0].first, Va(0x1020));
  EXPECT_EQ(Result->Targets[1].first, Va(0x1021));
}

// `mov edx, 3; cmovae edx, r8d; cmp edx, 4; ja`: when the cmov keeps 3,
// which passes the guard, case 3 runs. The index is edx itself; following
// the cmov to r8d (and on to the loaded discriminant) loses that case.
// Shape of backupD's sub_1403D3D20.
TEST(JumpTableRecoveryTest, CmovKeepingAnInRangeConstantEndsTheTrace) {
  std::vector<uint8_t> Bytes(0x300, 0xcc);
  const uint8_t Code[] = {
      0x8b, 0x01,                               // mov eax, [rcx]
      0x41, 0x89, 0xc0,                         // mov r8d, eax
      0x41, 0x83, 0xe8, 0x02,                   // sub r8d, 2
      0xba, 0x03, 0x00, 0x00, 0x00,             // mov edx, 3
      0x41, 0x0f, 0x43, 0xd0,                   // cmovae edx, r8d
      0x83, 0xfa, 0x04,                         // cmp edx, 4
      0x77, 0x19,                               // ja 0x1030
      0x4c, 0x8d, 0x05, 0xe2, 0x00, 0x00, 0x00, // lea r8, [0x1100]
      0x49, 0x63, 0x14, 0x90,                   // movsxd rdx, [r8 + rdx*4]
      0x4c, 0x01, 0xc2,                         // add rdx, r8
      0xff, 0xe2};                              // jmp rdx
  std::copy(std::begin(Code), std::end(Code), Bytes.begin());
  for (size_t I = 0; I < 5; ++I) {
    Bytes[0x30 + I] = 0xc3;
    llvm::support::endian::write32le(Bytes.data() + 0x100 + 4 * I,
                                     (uint32_t)(int32_t)(0x30 + I - 0x100));
  }
  Image Img;
  Img.Base = Va(0x1000);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Img.Base;
  Text.Vsize = Bytes.size();
  Text.Data = std::move(Bytes);
  Text.Flags = SectionFlags::rx();
  Img.Sections.push_back(std::move(Text));

  std::vector<Instr> Instrs = decode(Img, Va(0x1000), Va(0x1027));
  ASSERT_EQ(Instrs.size(), 11u);
  std::vector<BasicBlock> Blocks(2);
  Blocks[0].Start = Va(0x1000);
  Blocks[0].End = Va(0x1017);
  Blocks[0].InstrsBegin = 0;
  Blocks[0].InstrsEnd = 7;
  Blocks[0].Edges = {{Va(0x1030), EdgeKind::CondTaken},
                     {Va(0x1017), EdgeKind::CondNotTaken}};
  Blocks[0].EndKind = BlockEnd::Branch;
  Blocks[1].Start = Va(0x1017);
  Blocks[1].End = Va(0x1027);
  Blocks[1].InstrsBegin = 7;
  Blocks[1].InstrsEnd = Instrs.size();
  Blocks[1].EndKind = BlockEnd::UnresolvedIndirect;
  std::set<Va> Refs;
  std::map<Va, uint64_t> Limits;
  std::pair<Va, Va> Range{Va(0x1000), Va(0x1035)};
  JumpTableCtx Ctx{Img, llvm::ArrayRef<std::pair<Va, Va>>(Range), Refs, Refs,
                   Limits};
  Hooks H;
  const JtInsnOps *Ops = H.jumpTableInsnOps();
  const unsigned Rdx = Ops->fullReg(Ops->operands(Instrs[8]).MemIndex);
  for (std::optional<Va> Entry : {std::optional<Va>(), std::optional<Va>(Va(0x1000))}) {
    auto Result = resolveJumpTable(Ctx, H, Blocks, Instrs, 1, Entry);
    ASSERT_TRUE(Result);
    ASSERT_TRUE(Result->IndexLoc);
    EXPECT_EQ(Result->IndexLoc->first.Tag, CmpOperand::Kind::Reg);
    EXPECT_EQ(Result->IndexLoc->first.Reg, Rdx);
    EXPECT_EQ(Result->IndexLoc->second, 0);
    EXPECT_EQ(Result->Targets.size(), 5u);
  }
}

// A loop saves the table base with `mov r15, r14`, reuses r14 for another
// table, then restores it with `mov r14, r15` before the dispatch. The base
// is the first table on every path; the VA-nearest `lea r14` names the
// other one. Shape of backupD's sub_14082F5E0 (a binary search between two
// parser tables).
TEST(JumpTableRecoveryTest, TableBaseSurvivesRegisterSaveAndRestore) {
  std::vector<uint8_t> Bytes(0x300, 0xcc);
  const uint8_t Code[] = {
      0x4c, 0x8d, 0x35, 0xf9, 0x00, 0x00, 0x00, // lea r14, [0x1100]
      0x4d, 0x89, 0xf7,                         // mov r15, r14
      0x4c, 0x8d, 0x35, 0xef, 0x01, 0x00, 0x00, // lea r14, [0x1200]
      0x4d, 0x89, 0xfe,                         // mov r14, r15
      0x83, 0xf9, 0x02,                         // cmp ecx, 2
      0x77, 0x27,                               // ja 0x1040
      0x49, 0x63, 0x04, 0x8e,                   // movsxd rax, [r14 + rcx*4]
      0x4c, 0x01, 0xf0,                         // add rax, r14
      0xff, 0xe0};                              // jmp rax
  std::copy(std::begin(Code), std::end(Code), Bytes.begin());
  for (size_t I = 0; I < 4; ++I) {
    Bytes[0x40 + I] = 0xc3;
    Bytes[0x50 + I] = 0xc3;
    llvm::support::endian::write32le(Bytes.data() + 0x100 + 4 * I,
                                     (uint32_t)(int32_t)(0x40 + I - 0x100));
    llvm::support::endian::write32le(Bytes.data() + 0x200 + 4 * I,
                                     (uint32_t)(int32_t)(0x50 + I - 0x200));
  }
  Image Img;
  Img.Base = Va(0x1000);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Img.Base;
  Text.Vsize = Bytes.size();
  Text.Data = std::move(Bytes);
  Text.Flags = SectionFlags::rx();
  Img.Sections.push_back(std::move(Text));

  std::vector<Instr> Instrs = decode(Img, Va(0x1000), Va(0x1022));
  ASSERT_EQ(Instrs.size(), 9u);
  std::vector<BasicBlock> Blocks(4);
  Blocks[0].Start = Va(0x1000);
  Blocks[0].End = Va(0x1007);
  Blocks[0].InstrsBegin = 0;
  Blocks[0].InstrsEnd = 1;
  Blocks[0].Edges = {{Va(0x1007), EdgeKind::Fallthrough}};
  Blocks[1].Start = Va(0x1007);
  Blocks[1].End = Va(0x1014);
  Blocks[1].InstrsBegin = 1;
  Blocks[1].InstrsEnd = 4;
  Blocks[1].Edges = {{Va(0x1014), EdgeKind::Fallthrough}};
  Blocks[2].Start = Va(0x1014);
  Blocks[2].End = Va(0x1019);
  Blocks[2].InstrsBegin = 4;
  Blocks[2].InstrsEnd = 6;
  Blocks[2].Edges = {{Va(0x1040), EdgeKind::CondTaken},
                     {Va(0x1019), EdgeKind::CondNotTaken}};
  Blocks[2].EndKind = BlockEnd::Branch;
  Blocks[3].Start = Va(0x1019);
  Blocks[3].End = Va(0x1022);
  Blocks[3].InstrsBegin = 6;
  Blocks[3].InstrsEnd = Instrs.size();
  Blocks[3].EndKind = BlockEnd::UnresolvedIndirect;
  std::set<Va> Refs;
  std::map<Va, uint64_t> Limits;
  std::pair<Va, Va> Range{Va(0x1000), Va(0x1060)};
  JumpTableCtx Ctx{Img, llvm::ArrayRef<std::pair<Va, Va>>(Range), Refs, Refs,
                   Limits};
  Hooks H;
  auto Result = resolveJumpTable(Ctx, H, Blocks, Instrs, 3);
  ASSERT_TRUE(Result);
  EXPECT_EQ(Result->Table, Va(0x1100));
  ASSERT_EQ(Result->Targets.size(), 3u);
  EXPECT_EQ(Result->Targets[0].first, Va(0x1040));
  EXPECT_EQ(Result->Targets[2].first, Va(0x1042));
}

// rustc's async state machines dispatch on one state byte with no guard
// (`movzx eax, byte [rdx + 0x1d0]`). The bytes after it are other fields
// of the future: the lifted switch must read only the byte (backupD's
// `MailboxTask::new` poll saw a drop flag at +0x1d3 as state 0x1000000).
TEST(JumpTableRecoveryTest, ByteStateIndexKeepsItsWidth) {
  for (uint8_t Ext : {0xb6, 0xbe}) { // movzx, movsx
    std::vector<uint8_t> Bytes(0x300, 0xcc);
    const uint8_t Code[] = {
        0x0f, Ext,  0x82, 0xd0, 0x01, 0x00, 0x00, // mov?x eax, byte [rdx+0x1d0]
        0x48, 0x8d, 0x0d, 0xf2, 0x00, 0x00, 0x00, // lea rcx, [0x1100]
        0x48, 0x63, 0x04, 0x81,                   // movsxd rax, [rcx + rax*4]
        0x48, 0x01, 0xc8,                         // add rax, rcx
        0xff, 0xe0};                              // jmp rax
    std::copy(std::begin(Code), std::end(Code), Bytes.begin());
    for (size_t I = 0; I < 4; ++I) {
      Bytes[0x40 + I] = 0xc3;
      llvm::support::endian::write32le(Bytes.data() + 0x100 + 4 * I,
                                       (uint32_t)(int32_t)(0x40 + I - 0x100));
    }
    Image Img;
    Img.Base = Va(0x1000);
    Section Text;
    Text.Name = ".text";
    Text.SecVa = Img.Base;
    Text.Vsize = Bytes.size();
    Text.Data = std::move(Bytes);
    Text.Flags = SectionFlags::rx();
    Img.Sections.push_back(std::move(Text));

    std::vector<Instr> Instrs = decode(Img, Va(0x1000), Va(0x1017));
    ASSERT_EQ(Instrs.size(), 5u);
    std::vector<BasicBlock> Blocks(1);
    Blocks[0].Start = Va(0x1000);
    Blocks[0].End = Va(0x1017);
    Blocks[0].InstrsBegin = 0;
    Blocks[0].InstrsEnd = Instrs.size();
    Blocks[0].EndKind = BlockEnd::UnresolvedIndirect;
    std::set<Va> Refs;
    std::map<Va, uint64_t> Limits;
    std::pair<Va, Va> Range{Va(0x1000), Va(0x1060)};
    JumpTableCtx Ctx{Img, llvm::ArrayRef<std::pair<Va, Va>>(Range), Refs,
                     Refs, Limits};
    Hooks H;
    auto Result = resolveJumpTable(Ctx, H, Blocks, Instrs, 0);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->Targets.size(), 4u);
    ASSERT_TRUE(Result->IndexLoc);
    const CmpOperand &Loc = Result->IndexLoc->first;
    EXPECT_EQ(Loc.Tag, CmpOperand::Kind::Mem);
    EXPECT_EQ(Loc.Disp, 0x1d0u);
    EXPECT_EQ(Loc.Size, 1u);
    EXPECT_EQ(Loc.Signed, Ext == 0xbe);
  }
}

TEST(JumpTableImmediateTest, ReadsSubByteBoundAsUnsigned) {
  Image Img;
  Img.Base = Va(0x1000);
  Section Text;
  Text.Name = ".text";
  Text.SecVa = Img.Base;
  Text.Vsize = 5;
  Text.Data = {0x80, 0xea, 0xb7, 0x77, 0x02};
  Text.Flags = SectionFlags::rx();
  Img.Sections.push_back(std::move(Text));
  auto D = Disasm::create(Img);
  ASSERT_TRUE((bool)D);
  auto Sub = D->decodeOne(Img.Base);
  ASSERT_TRUE(Sub);
  JtInsn I = getX86JumpTableInsnOps()->operands(*Sub);
  EXPECT_EQ(I.Mn, JtMnemonic::Sub);
  EXPECT_EQ(I.ImmForm, JtImmForm::I8);
  EXPECT_EQ((uint8_t)I.Imm, 0xb7);
  auto Branch = D->decodeOne(Img.Base.wrappingAdd(3));
  ASSERT_TRUE(Branch);
  EXPECT_EQ(getX86JumpTableInsnOps()->operands(*Branch).Cond, JtCond::A);
}

} // namespace
