//===- ImageModel.cpp - one array for the image's data in source ----------===//

#include "ImageModel.h"

#include "revenant/IR/Contract.h"
#include "revenant/Lift/LiftFunction.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalAlias.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Endian.h"

#include <functional>

#include <algorithm>
#include <map>
#include <vector>

using namespace llvm;

namespace revenant {
namespace {

// revenant:: has its own Function and BasicBlock (the analyzed CFG).
using llvm::BasicBlock;
using llvm::Function;

class ImageModel {
public:
  ImageModel(Module &M, const Program &P, bool EmitBlobInit = true,
             const DenseMap<uint64_t, std::string> *ExternalFns = nullptr,
             ImageBlobWords *OutWords = nullptr,
             const SharedImageModelData *Shared = nullptr)
      : M(M), P(P), Img(*P.Img), Ctx(M.getContext()),
        I64(Type::getInt64Ty(Ctx)), I8(Type::getInt8Ty(Ctx)),
        EmitBlobInit(EmitBlobInit), ExternalFns(ExternalFns),
        OutWords(OutWords), Shared(Shared) {}

  void run() {
    Base = Img.Base.Value;
    uint64_t End = Base;
    for (const Section &S : Img.Sections)
      End = std::max(End, S.end().Value);
    if (End == Base)
      return;
    Span = alignTo(End - Base, 8);
    indexFunctions();
    if (Shared) {
      RelocValuesPtr = &Shared->RelocValues;
    } else {
      for (Va Slot : Img.PointerSlots)
        if (auto V = Img.readU64(Slot))
          OwnedRelocValues.insert(*V);
      RelocValuesPtr = &OwnedRelocValues;
    }
    Blob = new GlobalVariable(M, ArrayType::get(I64, Span / 8),
                              /*isConstant=*/false,
                              EmitBlobInit ? GlobalValue::InternalLinkage
                                           : GlobalValue::ExternalLinkage,
                              nullptr, ImageArrayName);
    Blob->setAlignment(Align(16));
    rebaseRvas();
    rehomeGlobals();
    if (EmitBlobInit) {
      if (OutWords) {
        fillBlobWords(*OutWords);
        Blob->setInitializer(
            ConstantAggregateZero::get(cast<ArrayType>(Blob->getValueType())));
      } else {
        Blob->setInitializer(initializer());
      }
    }
    rewriteConstants();
    patchThrowInfos();
  }

  /// `x - <image base>` is an RVA, and the runtime that reads it resolves
  /// it against the module holding the data: Rust's panic_unwind fills its
  /// ThrowInfo at run time (`xchg [catchable_type], f - __ImageBase`). The
  /// image base stays the recompiled module's, `__ImageBase`, not the
  /// image array's start.
  bool isBaseVal(Value *V) const {
    if (auto *CE = dyn_cast<ConstantExpr>(V);
        CE && (CE->getOpcode() == Instruction::PtrToInt ||
               CE->getOpcode() == Instruction::Trunc))
      return isBaseVal(CE->getOperand(0));
    if (auto *CI = dyn_cast<CastInst>(V);
        CI && (isa<PtrToIntInst>(CI) || isa<TruncInst>(CI)))
      return isBaseVal(CI->getOperand(0));
    if (auto *GV = dyn_cast<GlobalVariable>(V))
      return ir::getGlobalVA(*GV) == Base;
    if (auto *CI = dyn_cast<ConstantInt>(V))
      return CI->getBitWidth() == 64 && CI->getZExtValue() == Base;
    return false;
  }

  Constant *rewriteBaseExpr(ConstantExpr *CE) {
    if (CE->getOpcode() == Instruction::Sub && isBaseVal(CE->getOperand(1))) {
      Type *Ty = CE->getType();
      Constant *Real = ConstantExpr::getPtrToInt(imageBase(), I64);
      if (Ty != I64)
        Real = ConstantExpr::getTrunc(Real, Ty);
      return ConstantExpr::getSub(CE->getOperand(0), Real);
    }
    SmallVector<Constant *, 4> Ops;
    bool Changed = false;
    for (Value *Op : CE->operands()) {
      Constant *New = nullptr;
      if (auto *SubCE = dyn_cast<ConstantExpr>(Op))
        New = rewriteBaseExpr(SubCE);
      Ops.push_back(New ? New : cast<Constant>(Op));
      Changed |= New != nullptr;
    }
    return Changed ? CE->getWithOperands(Ops) : nullptr;
  }

  void rebaseRvas() {
    for (Function &F : M)
      for (BasicBlock &BB : F)
        for (Instruction &I : BB) {
          if (auto *BO = dyn_cast<BinaryOperator>(&I);
              BO && BO->getOpcode() == Instruction::Sub &&
              isBaseVal(BO->getOperand(1))) {
            IRBuilder<> B(BO);
            Value *Real = B.CreatePtrToInt(imageBase(), I64);
            if (BO->getType() != I64)
              Real = B.CreateTrunc(Real, BO->getType());
            BO->setOperand(1, Real);
            continue;
          }
          for (unsigned Op = 0, E = I.getNumOperands(); Op < E; ++Op)
            if (auto *CE = dyn_cast<ConstantExpr>(I.getOperand(Op)))
              if (Constant *New = rewriteBaseExpr(CE))
                I.setOperand(Op, New);
        }
  }

  GlobalVariable *imageBase() {
    GlobalVariable *G = M.getGlobalVariable("__ImageBase");
    if (!G)
      G = new GlobalVariable(M, I8, /*isConstant=*/false,
                             GlobalValue::ExternalLinkage, nullptr,
                             "__ImageBase");
    return G;
  }

private:
  Module &M;
  const Program &P;
  const Image &Img;
  LLVMContext &Ctx;
  Type *I64;
  Type *I8;
  bool EmitBlobInit = true;
  const DenseMap<uint64_t, std::string> *ExternalFns = nullptr;
  ImageBlobWords *OutWords = nullptr;
  const SharedImageModelData *Shared = nullptr;
  uint64_t Base = 0;
  uint64_t Span = 0;
  GlobalVariable *Blob = nullptr;
  /// Entry VA (definitions) or IAT slot VA (imports) -> function.
  mutable DenseMap<uint64_t, Function *> ByVa;
  DenseSet<uint64_t> OwnedRelocValues;
  const DenseSet<uint64_t> *RelocValuesPtr = nullptr;

  bool inImage(uint64_t V) const { return V >= Base && V - Base < Span; }

  /// True for a VA inside a non-executable section, or inside recorded data
  /// of an executable one.
  bool isData(uint64_t V) const {
    const Section *S = Img.sectionOf(Va(V));
    if (!S)
      return false;
    return !S->Flags.Execute || Img.inInlineData(Va(V));
  }

  void indexFunctions() {
    for (Function &F : M)
      if (auto VA = ir::getFunctionVA(F))
        ByVa.try_emplace(*VA, &F);
    // Callees the module only declares carry no VA: find them by the name
    // the lifter gives the function at that entry.
    if (Shared) {
      for (Function &F : M) {
        if (F.isIntrinsic())
          continue;
        auto It = Shared->DefNameToVas.find(F.getName());
        if (It != Shared->DefNameToVas.end())
          for (uint64_t EntryVa : It->second)
            ByVa.try_emplace(EntryVa, &F);
      }
      return;
    }
    for (const auto &[Entry, Rec] : P.Functions) {
      if (ByVa.count(Entry.Value))
        continue;
      if (Function *F = M.getFunction(lift::definitionName(Rec)))
        ByVa.try_emplace(Entry.Value, F);
    }
  }

  Function *lookupOrDeclareFn(uint64_t V) const {
    if (V == ~0ULL || V == ~1ULL)
      return nullptr;
    if (Function *F = ByVa.lookup(V))
      return F;
    if (!ExternalFns)
      return nullptr;
    auto It = ExternalFns->find(V);
    if (It == ExternalFns->end())
      return nullptr;
    Function *F = M.getFunction(It->second);
    if (!F) {
      F = Function::Create(FunctionType::get(Type::getVoidTy(Ctx), false),
                           GlobalValue::ExternalLinkage, It->second, &M);
    }
    ByVa[V] = F;
    return F;
  }

  /// The address `V` names in the recompiled program: the module's function
  /// at that entry, else the same offset inside `rv_image`. Null for code
  /// without a function and for addresses outside the image.
  Constant *pointerFor(uint64_t V) const {
    if (!inImage(V))
      return nullptr;
    if (P.Functions.count(Va(V)))
      if (Function *F = lookupOrDeclareFn(V))
        return F;
    if (!isData(V))
      return nullptr;
    return ConstantExpr::getInBoundsGetElementPtr(
        I8, Blob, ConstantInt::get(I64, V - Base));
  }

  /// Each image global becomes one alias of its address inside `rv_image`,
  /// and a stand-in for a function entry becomes the function itself.
  void rehomeGlobals() {
    std::vector<GlobalVariable *> Globals;
    for (GlobalVariable &G : M.globals())
      if (&G != Blob)
        Globals.push_back(&G);
    std::map<uint64_t, GlobalAlias *> Aliases;
    for (GlobalVariable *G : Globals) {
      auto VA = ir::getGlobalVA(*G);
      if (!VA || !inImage(*VA))
        continue;
      Constant *To = nullptr;
      if (P.Functions.count(Va(*VA))) {
        To = lookupOrDeclareFn(*VA);
        if (!To) {
          auto *Decl = cast<Function>(
              M.getOrInsertFunction(
                   lift::definitionName(P.Functions.at(Va(*VA))),
                   FunctionType::get(Type::getVoidTy(Ctx), false))
                  .getCallee());
          ByVa[*VA] = Decl;
          To = Decl;
        }
      } else {
        GlobalAlias *&A = Aliases[*VA];
        if (!A) {
          A = GlobalAlias::create(
              I8, 0, GlobalValue::InternalLinkage, "",
              ConstantExpr::getInBoundsGetElementPtr(
                  I8, Blob, ConstantInt::get(I64, *VA - Base)),
              &M);
        }
        To = A;
      }
      G->replaceAllUsesWith(To);
      G->eraseFromParent();
    }
    // Names last: the erased copies held the canonical spelling until now.
    // In sharded mode (`ExternalFns != nullptr`), two shards may share the
    // same `globalNameFor` base for different VAs (e.g. duplicate string
    // prefixes), so key each alias by its VA to prevent merge collisions.
    for (auto &[VA, A] : Aliases)
      A->setName(ExternalFns ? ("rv_a_" + utohexstr(VA))
                             : lift::globalNameFor(P, Va(VA)));
  }

  void fillBlobWords(ImageBlobWords &Out) {
    std::vector<uint8_t> Bytes(Span, 0);
    for (const Section &S : Img.Sections) {
      uint64_t Off = S.SecVa.Value - Base;
      size_t N = std::min<size_t>(S.Data.size(), Span - Off);
      if (!S.Flags.Execute) {
        std::copy_n(S.Data.begin(), N, Bytes.begin() + Off);
        continue;
      }
      for (const VaRange &R : Img.InlineData) {
        if (!S.contains(R.Start))
          continue;
        uint64_t From = R.Start - S.SecVa;
        uint64_t To = std::min<uint64_t>(R.End - S.SecVa, N);
        if (From < To)
          std::copy(S.Data.begin() + From, S.Data.begin() + To,
                    Bytes.begin() + Off + From);
      }
    }
    const DataLayout &DL = M.getDataLayout();
    std::map<uint64_t, std::pair<std::string, int64_t>> Words;
    auto recordPtr = [&](uint64_t Off, Constant *To) {
      APInt Delta(64, 0);
      const Value *BaseVal = To->stripAndAccumulateConstantOffsets(
          DL, Delta, /*AllowNonInbounds=*/true);
      if (auto *GV = dyn_cast<GlobalValue>(BaseVal))
        Words[Off] = {GV->getName().str(), Delta.getSExtValue()};
    };
    for (Va Slot : Img.PointerSlots) {
      uint64_t Off = Slot.Value - Base;
      if (!inImage(Slot.Value) || Off % 8 || Off + 8 > Span)
        continue;
      if (Constant *To = pointerFor(
              support::endian::read64le(Bytes.data() + Off)))
        recordPtr(Off, To);
    }
    if (P.Externs)
      for (const auto &[Slot, E] : *P.Externs) {
        uint64_t Off = Slot.Value - Base;
        if (!inImage(Slot.Value) || Off % 8)
          continue;
        if (Function *F = lookupOrDeclareFn(Slot.Value); F && F->isDeclaration())
          Words[Off] = {F->getName().str(), 0};
      }
    Out.Raw.resize(Span / 8);
    for (size_t I = 0; I < Out.Raw.size(); ++I)
      Out.Raw[I] = support::endian::read64le(Bytes.data() + I * 8);
    Out.Relocs.clear();
    Out.Relocs.reserve(Words.size());
    for (auto &[Off, SymOff] : Words)
      Out.Relocs.push_back(
          {static_cast<size_t>(Off / 8), std::move(SymOff.first), SymOff.second});
  }

  Constant *initializer() {
    std::vector<uint8_t> Bytes(Span, 0);
    for (const Section &S : Img.Sections) {
      uint64_t Off = S.SecVa.Value - Base;
      size_t N = std::min<size_t>(S.Data.size(), Span - Off);
      if (!S.Flags.Execute) {
        std::copy_n(S.Data.begin(), N, Bytes.begin() + Off);
        continue;
      }
      for (const VaRange &R : Img.InlineData) {
        if (!S.contains(R.Start))
          continue;
        uint64_t From = R.Start - S.SecVa;
        uint64_t To = std::min<uint64_t>(R.End - S.SecVa, N);
        if (From < To)
          std::copy(S.Data.begin() + From, S.Data.begin() + To,
                    Bytes.begin() + Off + From);
      }
    }
    std::map<uint64_t, Constant *> Words;
    for (Va Slot : Img.PointerSlots) {
      uint64_t Off = Slot.Value - Base;
      if (!inImage(Slot.Value) || Off % 8 || Off + 8 > Span)
        continue;
      if (Constant *To = pointerFor(
              support::endian::read64le(Bytes.data() + Off)))
        Words[Off] = ConstantExpr::getPtrToInt(To, I64);
    }
    if (P.Externs)
      for (const auto &[Slot, E] : *P.Externs) {
        uint64_t Off = Slot.Value - Base;
        if (!inImage(Slot.Value) || Off % 8)
          continue;
        if (Function *F = lookupOrDeclareFn(Slot.Value); F && F->isDeclaration())
          Words[Off] = ConstantExpr::getPtrToInt(F, I64);
      }
    std::vector<uint64_t> Raw(Span / 8);
    for (size_t I = 0; I < Raw.size(); ++I)
      Raw[I] = support::endian::read64le(Bytes.data() + I * 8);
    if (Words.empty())
      return ConstantDataArray::get(Ctx, Raw);
    std::vector<Constant *> Elems(Raw.size());
    for (size_t I = 0; I < Raw.size(); ++I)
      Elems[I] = ConstantInt::get(I64, Raw[I]);
    for (auto &[Off, C] : Words)
      Elems[Off / 8] = C;
    return ConstantArray::get(cast<ArrayType>(Blob->getValueType()), Elems);
  }

  /// The pointer an i64 constant spells, when cleanup folded one: a value a
  /// relocation slot stores, or an address inside image data.
  Constant *foldedPointer(Constant *C) const {
    auto *CI = dyn_cast<ConstantInt>(C);
    if (!CI || CI->getBitWidth() != 64)
      return nullptr;
    uint64_t V = CI->getZExtValue();
    if (!inImage(V))
      return nullptr;
    if (!isData(V) && !RelocValuesPtr->count(V))
      return nullptr;
    return pointerFor(V);
  }

  Constant *rewriteConstant(Constant *C) const {
    if (Constant *Ptr = foldedPointer(C))
      return ConstantExpr::getPtrToInt(Ptr, I64);
    if (auto *CE = dyn_cast<ConstantExpr>(C);
        CE && CE->getOpcode() == Instruction::IntToPtr)
      if (Constant *Ptr = foldedPointer(CE->getOperand(0)))
        return Ptr;
    auto *VT = dyn_cast<FixedVectorType>(C->getType());
    if (!VT || VT->getElementType() != I64 || isa<ConstantAggregateZero>(C))
      return nullptr;
    SmallVector<Constant *, 4> Lanes;
    bool Changed = false;
    for (unsigned I = 0; I < VT->getNumElements(); ++I) {
      Constant *Lane = C->getAggregateElement(I);
      if (!Lane)
        return nullptr;
      if (Constant *Ptr = foldedPointer(Lane)) {
        Lane = ConstantExpr::getPtrToInt(Ptr, I64);
        Changed = true;
      }
      Lanes.push_back(Lane);
    }
    return Changed ? ConstantVector::get(Lanes) : nullptr;
  }

  void rewriteConstants() {
    for (Function &F : M) {
      for (BasicBlock &BB : F) {
        for (Instruction &I : BB) {
          // Case values and GEP indices must stay plain integers.
          if (isa<SwitchInst>(I) || isa<GetElementPtrInst>(I))
            continue;
          auto *Call = dyn_cast<CallBase>(&I);
          for (unsigned Op = 0, E = I.getNumOperands(); Op < E; ++Op) {
            Value *OpV = I.getOperand(Op);
            auto *C = dyn_cast<Constant>(OpV);
            if (!C || isa<GlobalValue>(C))
              continue;
            if (auto *CI = dyn_cast<ConstantInt>(C)) {
              if (CI->getBitWidth() != 64 || !inImage(CI->getZExtValue()))
                continue;
            } else if (!isa<ConstantExpr>(C) &&
                       !isa<FixedVectorType>(C->getType())) {
              continue;
            }
            if (Call && Op < Call->arg_size() &&
                Call->paramHasAttr(Op, Attribute::ImmArg))
              continue;
            if (Constant *New = rewriteConstant(C))
              I.setOperand(Op, New);
          }
        }
      }
    }
  }

  /// The image VA an address operand names (an alias or offset of
  /// `rv_image`, or a lifted image global).
  std::optional<uint64_t> vaOf(const Value *V) const {
    if (auto *CI = dyn_cast<ConstantInt>(V))
      return CI->getZExtValue();
    if (auto *CE = dyn_cast<ConstantExpr>(V);
        CE && CE->getOpcode() == Instruction::PtrToInt)
      V = CE->getOperand(0);
    else if (auto *P2I = dyn_cast<PtrToIntInst>(V))
      V = P2I->getOperand(0);
    if (auto *GA = dyn_cast<GlobalAlias>(V))
      V = GA->getAliasee();
    APInt Off(64, 0);
    V = V->stripAndAccumulateConstantOffsets(M.getDataLayout(), Off,
                                             /*AllowNonInbounds=*/true);
    if (V == Blob)
      return Base + Off.getZExtValue();
    if (auto *GV = dyn_cast<GlobalVariable>(V))
      if (auto VA = ir::getGlobalVA(*GV))
        return *VA + Off.getZExtValue();
    return std::nullopt;
  }

  void patchThrowInfos() {
    // The source stage may give the CRT entry a C name of its own and keep
    // the symbol as `revenant.link-name`.
    Function *Throw = M.getFunction("_CxxThrowException");
    for (Function &F : M)
      if (!Throw && F.getFnAttribute("revenant.link-name").getValueAsString() ==
                        "_CxxThrowException")
        Throw = &F;
    if (!Throw)
      return;
    SmallVector<CallBase *, 8> Calls;
    for (User *U : Throw->users())
      if (auto *CB = dyn_cast<CallBase>(U);
          CB && CB->getCalledOperand() == Throw && CB->arg_size() >= 2)
        Calls.push_back(CB);
    if (Calls.empty())
      return;
    GlobalVariable *ImageBase = M.getGlobalVariable("__ImageBase");
    if (!ImageBase)
      ImageBase = new GlobalVariable(M, I8, /*isConstant=*/false,
                                     GlobalValue::ExternalLinkage, nullptr,
                                     "__ImageBase");
    Type *I32 = Type::getInt32Ty(Ctx);
    for (CallBase *CB : Calls) {
      auto TI = vaOf(CB->getArgOperand(1));
      if (!TI)
        continue;
      std::vector<RvaField> Fields = decodeThrowInfo(Img, *TI);
      if (Fields.empty())
        continue;
      Instruction *At = CB;
      Value *BaseInt = new PtrToIntInst(ImageBase, I64, "imagebase", At);
      for (const RvaField &F : Fields) {
        Constant *To = pointerFor(F.Target);
        if (!To || !inImage(F.Field))
          continue;
        Value *ToInt = new PtrToIntInst(To, I64, "", At);
        Value *Rva = BinaryOperator::CreateSub(ToInt, BaseInt, "", At);
        Value *Rva32 = new TruncInst(Rva, I32, "", At);
        Constant *Slot = ConstantExpr::getInBoundsGetElementPtr(
            I8, Blob, ConstantInt::get(I64, F.Field - Base));
        new StoreInst(Rva32, Slot, /*isVolatile=*/false, Align(1), At);
      }
    }
  }
};

} // namespace

SharedImageModelData buildSharedImageModelData(const Program &P) {
  SharedImageModelData Out;
  Out.DefNameToVas =
      StringMap<SmallVector<uint64_t, 1>>(P.Functions.size());
  for (const auto &[Entry, Rec] : P.Functions)
    Out.DefNameToVas[lift::definitionName(Rec)].push_back(Entry.Value);
  if (P.Img) {
    Out.RelocValues.reserve(P.Img->PointerSlots.size());
    for (Va Slot : P.Img->PointerSlots)
      if (auto V = P.Img->readU64(Slot))
        Out.RelocValues.insert(*V);
  }
  return Out;
}

void buildImageModel(Module &M, const Program &P, bool EmitBlobInit,
                     const DenseMap<uint64_t, std::string> *ExternalFns,
                     ImageBlobWords *OutWords,
                     const SharedImageModelData *Shared) {
  if (P.Img)
    ImageModel(M, P, EmitBlobInit, ExternalFns, OutWords, Shared).run();
}

std::vector<RvaField> decodeThrowInfo(const Image &Img, uint64_t VA) {
  const uint64_t Base = Img.Base.Value;
  auto u32 = [&](uint64_t At) -> std::optional<uint32_t> {
    auto Bytes = Img.read(Va(At), 4);
    if (!Bytes)
      return std::nullopt;
    return support::endian::read32le(Bytes->data());
  };
  auto inSection = [&](uint64_t At, bool Execute) {
    const Section *S = Img.sectionOf(Va(At));
    return S && S->Flags.Execute == Execute;
  };
  std::vector<RvaField> Out;
  auto Attributes = u32(VA), Unwind = u32(VA + 4), Forward = u32(VA + 8),
       Types = u32(VA + 12);
  if (!Attributes || !Unwind || !Forward || !Types || *Attributes > 0xF ||
      !*Types || !inSection(Base + *Types, false))
    return {};
  for (auto [Off, Rva] : {std::pair{4u, *Unwind}, std::pair{8u, *Forward}}) {
    if (!Rva)
      continue;
    if (!inSection(Base + Rva, true))
      return {};
    Out.push_back({VA + Off, Base + Rva, true});
  }
  Out.push_back({VA + 12, Base + *Types, false});
  uint64_t Array = Base + *Types;
  auto Count = u32(Array);
  if (!Count || *Count == 0 || *Count > 64)
    return {};
  for (uint32_t I = 0; I < *Count; ++I) {
    uint64_t Field = Array + 4 + 4 * uint64_t(I);
    auto Type = u32(Field);
    if (!Type || !*Type || !inSection(Base + *Type, false))
      return {};
    Out.push_back({Field, Base + *Type, false});
    uint64_t Catchable = Base + *Type;
    auto Descriptor = u32(Catchable + 4), Copy = u32(Catchable + 24);
    if (!Descriptor || !Copy || !*Descriptor ||
        !inSection(Base + *Descriptor, false))
      return {};
    // TypeDescriptor: vftable pointer, spare pointer, decorated name.
    auto Name = Img.read(Va(Base + *Descriptor + 16), 3);
    if (!Name || (*Name)[0] != '.' || (*Name)[1] != '?' || (*Name)[2] != 'A')
      return {};
    Out.push_back({Catchable + 4, Base + *Descriptor, false});
    if (*Copy) {
      if (!inSection(Base + *Copy, true))
        return {};
      Out.push_back({Catchable + 24, Base + *Copy, true});
    }
  }
  return Out;
}

} // namespace revenant
