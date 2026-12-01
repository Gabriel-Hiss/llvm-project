//===- SourceVectors.cpp - vector values as wide integers in source -------===//

#include "SourceVectors.h"

#include "llvm/Analysis/ConstantFolding.h"
#include "llvm/Analysis/InstructionSimplify.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/Module.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Transforms/Utils/LowerMemIntrinsics.h"

#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/IntrinsicsX86.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/ValueHandle.h"
#include "llvm/Transforms/Utils/Local.h"

using namespace llvm;

namespace revenant {
namespace {

class VectorLowering {
public:
  explicit VectorLowering(Function &F) : F(F), Ctx(F.getContext()) {}

  void run() {
    for (BasicBlock *BB : ReversePostOrderTraversal<Function *>(&F))
      for (Instruction &I : make_early_inc_range(*BB))
        visit(I);
    for (auto &[Old, New] : Phis)
      for (unsigned K = 0; K < Old->getNumIncomingValues(); ++K) {
        BasicBlock *From = Old->getIncomingBlock(K);
        IRBuilder<> B(From->getTerminator());
        New->addIncoming(asInt(Old->getIncomingValue(K), B), From);
      }
    keepVectorUsers();
    for (Instruction *I : Dead)
      I->dropAllReferences();
    for (Instruction *I : Dead)
      I->eraseFromParent();
  }

private:
  Function &F;
  LLVMContext &Ctx;
  /// Vector-typed value -> its integer of the same width.
  DenseMap<Value *, Value *> Ints;
  SmallVector<std::pair<PHINode *, PHINode *>, 4> Phis;
  SmallVector<Instruction *, 16> Dead;
  SmallPtrSet<Instruction *, 16> DeadSet;

  static FixedVectorType *lanes(Type *T) {
    auto *V = dyn_cast<FixedVectorType>(T);
    if (!V)
      return nullptr;
    Type *E = V->getElementType();
    return E->isIntegerTy() || E->isFloatingPointTy() ? V : nullptr;
  }
  IntegerType *intOf(FixedVectorType *V) {
    return IntegerType::get(Ctx, V->getPrimitiveSizeInBits().getFixedValue());
  }
  void kill(Instruction &I) {
    if (DeadSet.insert(&I).second)
      Dead.push_back(&I);
  }

  /// The lane value `X` as an integer of the lane width.
  Value *laneBits(Value *X, IRBuilder<> &B) {
    if (X->getType()->isFloatingPointTy())
      return B.CreateBitCast(
          X, IntegerType::get(Ctx, X->getType()->getPrimitiveSizeInBits()));
    return X;
  }
  Value *laneOf(Value *Bits, Type *Lane, IRBuilder<> &B) {
    return Lane->isFloatingPointTy() ? B.CreateBitCast(Bits, Lane) : Bits;
  }

  Value *asInt(Value *V, IRBuilder<> &B) {
    auto *VT = lanes(V->getType());
    if (!VT)
      return V;
    if (Value *I = Ints.lookup(V))
      return I;
    IntegerType *IT = intOf(VT);
    if (auto *C = dyn_cast<Constant>(V)) {
      unsigned Bits = VT->getScalarSizeInBits();
      APInt R(IT->getBitWidth(), 0);
      bool Plain = true;
      for (unsigned K = 0; K < VT->getNumElements() && Plain; ++K) {
        Constant *E = C->getAggregateElement(K);
        APInt L(Bits, 0);
        if (!E || isa<UndefValue>(E))
          ;
        else if (auto *CI = dyn_cast<ConstantInt>(E))
          L = CI->getValue();
        else if (auto *CF = dyn_cast<ConstantFP>(E))
          L = CF->getValueAPF().bitcastToAPInt();
        else
          Plain = false;
        R.insertBits(L, K * Bits);
      }
      if (Plain)
        return Ints[V] = ConstantInt::get(IT, R);
      return Ints[V] = ConstantExpr::getBitCast(C, IT);
    }
    // A vector this lowering did not define (argument, call result): one
    // bitcast right after its definition.
    IRBuilder<> At(Ctx);
    if (auto *I = dyn_cast<Instruction>(V)) {
      if (isa<PHINode>(I))
        At.SetInsertPoint(I->getParent(), I->getParent()->getFirstInsertionPt());
      else
        At.SetInsertPoint(I->getParent(), std::next(I->getIterator()));
    } else {
      At.SetInsertPoint(F.getEntryBlock().getFirstInsertionPt());
    }
    return Ints[V] = At.CreateBitCast(V, IT);
  }

  Value *shiftFor(Value *Idx, unsigned Bits, IntegerType *IT, IRBuilder<> &B) {
    Value *I = B.CreateZExtOrTrunc(Idx, IT);
    return B.CreateMul(I, ConstantInt::get(IT, Bits));
  }

  void visit(Instruction &I) {
    IRBuilder<> B(&I);
    if (auto *IE = dyn_cast<InsertElementInst>(&I)) {
      auto *VT = lanes(IE->getType());
      if (!VT)
        return;
      IntegerType *IT = intOf(VT);
      unsigned Bits = VT->getScalarSizeInBits();
      Value *W = asInt(IE->getOperand(0), B);
      Value *X = B.CreateZExt(laneBits(IE->getOperand(1), B), IT);
      Value *Sh = shiftFor(IE->getOperand(2), Bits, IT, B);
      Value *Mask = B.CreateNot(
          B.CreateShl(ConstantInt::get(IT, APInt::getLowBitsSet(
                                               IT->getBitWidth(), Bits)),
                      Sh));
      Ints[IE] = B.CreateOr(B.CreateAnd(W, Mask), B.CreateShl(X, Sh));
      kill(I);
      return;
    }
    if (auto *EE = dyn_cast<ExtractElementInst>(&I)) {
      auto *VT = lanes(EE->getVectorOperandType());
      if (!VT)
        return;
      IntegerType *IT = intOf(VT);
      unsigned Bits = VT->getScalarSizeInBits();
      Value *W = asInt(EE->getVectorOperand(), B);
      Value *Lane = B.CreateTrunc(
          B.CreateLShr(W, shiftFor(EE->getIndexOperand(), Bits, IT, B)),
          IntegerType::get(Ctx, Bits));
      EE->replaceAllUsesWith(laneOf(Lane, VT->getElementType(), B));
      kill(I);
      return;
    }
    if (auto *SV = dyn_cast<ShuffleVectorInst>(&I)) {
      auto *VT = lanes(SV->getType());
      auto *ST = lanes(SV->getOperand(0)->getType());
      if (!VT || !ST)
        return;
      IntegerType *IT = intOf(VT);
      unsigned Bits = VT->getScalarSizeInBits();
      unsigned N = ST->getNumElements();
      Value *A = asInt(SV->getOperand(0), B);
      Value *C = asInt(SV->getOperand(1), B);
      IntegerType *ST_ = intOf(ST);
      Value *R = ConstantInt::get(IT, 0);
      for (unsigned K = 0; K < VT->getNumElements(); ++K) {
        int M = SV->getMaskValue(K);
        if (M < 0)
          continue;
        Value *Src = unsigned(M) < N ? A : C;
        unsigned Lane = unsigned(M) % N;
        Value *L = B.CreateTrunc(
            B.CreateLShr(Src, ConstantInt::get(ST_, Lane * Bits)),
            IntegerType::get(Ctx, Bits));
        R = B.CreateOr(R, B.CreateShl(B.CreateZExt(L, IT), K * Bits));
      }
      Ints[SV] = R;
      kill(I);
      return;
    }
    if (auto *BC = dyn_cast<BitCastInst>(&I)) {
      auto *To = lanes(BC->getType());
      auto *From = lanes(BC->getSrcTy());
      if (!To && !From)
        return;
      Value *Src = From ? asInt(BC->getOperand(0), B) : BC->getOperand(0);
      if (To) {
        IntegerType *IT = intOf(To);
        Ints[BC] = Src->getType() == IT ? Src : B.CreateBitCast(Src, IT);
      } else {
        Value *R = Src->getType() == BC->getType()
                       ? Src
                       : B.CreateBitCast(Src, BC->getType());
        BC->replaceAllUsesWith(R);
      }
      kill(I);
      return;
    }
    if (auto *LI = dyn_cast<LoadInst>(&I)) {
      auto *VT = lanes(LI->getType());
      if (!VT)
        return;
      LoadInst *N = B.CreateAlignedLoad(intOf(VT), LI->getPointerOperand(),
                                        LI->getAlign(), LI->isVolatile());
      N->copyMetadata(*LI);
      Ints[LI] = N;
      kill(I);
      return;
    }
    if (auto *SI = dyn_cast<StoreInst>(&I)) {
      if (!lanes(SI->getValueOperand()->getType()))
        return;
      StoreInst *N = B.CreateAlignedStore(asInt(SI->getValueOperand(), B),
                                          SI->getPointerOperand(),
                                          SI->getAlign(), SI->isVolatile());
      N->copyMetadata(*SI);
      kill(I);
      return;
    }
    if (auto *Sel = dyn_cast<SelectInst>(&I)) {
      if (!lanes(Sel->getType()) || Sel->getCondition()->getType()->isVectorTy())
        return;
      Ints[Sel] = B.CreateSelect(Sel->getCondition(),
                                 asInt(Sel->getTrueValue(), B),
                                 asInt(Sel->getFalseValue(), B));
      kill(I);
      return;
    }
    if (auto *Phi = dyn_cast<PHINode>(&I)) {
      auto *VT = lanes(Phi->getType());
      if (!VT)
        return;
      PHINode *N = PHINode::Create(intOf(VT), Phi->getNumIncomingValues(),
                                   Phi->getName(), Phi->getIterator());
      Ints[Phi] = N;
      Phis.push_back({Phi, N});
      kill(I);
    }
  }

  /// Users this lowering keeps as vectors (calls, returns, vector math the
  /// scalarizer left) read the integer back through one bitcast.
  void keepVectorUsers() {
    for (Instruction *I : Dead) {
      Value *Int = Ints.lookup(I);
      if (!Int)
        continue;
      for (Use &U : make_early_inc_range(I->uses())) {
        auto *User = cast<Instruction>(U.getUser());
        if (DeadSet.contains(User))
          continue;
        Instruction *Before = User;
        if (auto *P = dyn_cast<PHINode>(User))
          Before = P->getIncomingBlock(U)->getTerminator();
        U.set(IRBuilder<>(Before).CreateBitCast(Int, I->getType()));
      }
    }
  }
};

} // namespace

void lowerVectorsToIntegers(Function &F) {
  if (!F.isDeclaration())
    VectorLowering(F).run();
}

namespace {
bool emittable(const ConstantExpr *CE) {
  switch (CE->getOpcode()) {
  case Instruction::GetElementPtr:
  case Instruction::IntToPtr:
  case Instruction::PtrToInt:
  case Instruction::BitCast:
  case Instruction::AddrSpaceCast:
    return true;
  default:
    return false;
  }
}

/// The value `CE` computes, as instructions before `Before`.
Value *materialize(ConstantExpr *CE, Instruction *Before) {
  Instruction *I = CE->getAsInstruction();
  I->insertBefore(Before->getIterator());
  for (Use &Op : I->operands())
    if (auto *Inner = dyn_cast<ConstantExpr>(Op.get());
        Inner && !emittable(Inner))
      Op.set(materialize(Inner, I));
  // Simplification may fold the instruction straight back into the
  // constant expression it came from (`add (ptrtoint @g, 256)`): keep the
  // instruction then, the emitters have no spelling for that constant.
  if (Value *S = simplifyInstruction(I, I->getModule()->getDataLayout())) {
    auto *Folded = dyn_cast<ConstantExpr>(S);
    if (!Folded || emittable(Folded)) {
      I->eraseFromParent();
      return S;
    }
  }
  return I;
}
} // namespace

void expandConstantExpressions(Function &F) {
  const DataLayout &DL = F.getDataLayout();
  for (BasicBlock &BB : F)
    for (Instruction &I : make_early_inc_range(BB))
      for (Use &Op : I.operands()) {
        auto *CE = dyn_cast<ConstantExpr>(Op.get());
        if (!CE)
          continue;
        // A constant expression that folds to a plain constant is that
        // constant (`bitcast (extractelement (bitcast <1 x double> ...))`,
        // a float immediate the lift built from an xmm constant): an
        // emittable outer cast would otherwise carry an unemittable inside.
        if (Constant *Folded = ConstantFoldConstant(CE, DL);
            Folded != CE && !isa<ConstantExpr>(Folded)) {
          Op.set(Folded);
          continue;
        }
        if (emittable(CE))
          continue;
        Instruction *Before = &I;
        if (auto *P = dyn_cast<PHINode>(&I))
          Before = P->getIncomingBlock(Op)->getTerminator();
        Op.set(materialize(CE, Before));
      }
}

void materializeConstantCallees(Function &F) {
  for (BasicBlock &BB : F)
    for (Instruction &I : BB)
      if (auto *Call = dyn_cast<CallBase>(&I))
        if (auto *CE = dyn_cast<ConstantExpr>(Call->getCalledOperand())) {
          Instruction *Callee = CE->getAsInstruction();
          Callee->insertBefore(Call->getIterator());
          Call->setCalledOperand(Callee);
        }
}

namespace {
/// Bits [64K, 64K+64) of the wide integer `V`, built without a wide shift
/// when `V` is a constant, a plain load (a 32-byte copy reads one piece at a
/// time) or a zero extension. C has no integer wider than 128 bits: a
/// shift of the emitted spelling would drop the high lanes.
Value *widePiece(IRBuilder<> &B, Value *V, unsigned K) {
  Type *I64 = B.getInt64Ty();
  if (auto *C = dyn_cast<ConstantInt>(V))
    return ConstantInt::get(I64, C->getValue().extractBitsAsZExtValue(64, K * 64));
  if (isa<UndefValue>(V) || isa<PoisonValue>(V))
    return UndefValue::get(I64);
  if (auto *LI = dyn_cast<LoadInst>(V);
      LI && !LI->isVolatile() && !LI->isAtomic()) {
    IRBuilder<> LB(LI);
    Value *Ptr = LB.CreateConstInBoundsGEP1_64(LB.getInt8Ty(),
                                               LI->getPointerOperand(), K * 8);
    LoadInst *N = LB.CreateAlignedLoad(I64, Ptr, Align(1));
    N->copyMetadata(*LI);
    return N;
  }
  unsigned Width = V->getType()->getIntegerBitWidth();
  if (K * 64 >= Width)
    return ConstantInt::get(I64, 0);
  if (auto *Z = dyn_cast<ZExtInst>(V)) {
    Value *Src = Z->getOperand(0);
    unsigned SrcBits = Src->getType()->getIntegerBitWidth();
    if (K * 64 >= SrcBits)
      return ConstantInt::get(I64, 0);
    if (SrcBits <= 64)
      return B.CreateZExt(Src, I64);
    if (SrcBits <= 128)
      return B.CreateTrunc(B.CreateLShr(Src, K * 64), I64);
    return widePiece(B, Src, K);
  }
  if (auto *BO = dyn_cast<BinaryOperator>(V)) {
    switch (BO->getOpcode()) {
    case Instruction::And:
    case Instruction::Or:
    case Instruction::Xor:
      // Bitwise: each piece of the result is the op of the pieces.
      return B.CreateBinOp(BO->getOpcode(), widePiece(B, BO->getOperand(0), K),
                           widePiece(B, BO->getOperand(1), K));
    case Instruction::Shl:
    case Instruction::LShr:
      // A shift by whole pieces moves pieces.
      if (auto *S = dyn_cast<ConstantInt>(BO->getOperand(1));
          S && S->getZExtValue() % 64 == 0 && S->getZExtValue() < Width) {
        unsigned By = unsigned(S->getZExtValue() / 64);
        if (BO->getOpcode() == Instruction::Shl)
          return K < By ? ConstantInt::get(I64, 0)
                        : widePiece(B, BO->getOperand(0), K - By);
        return widePiece(B, BO->getOperand(0), K + By);
      }
      break;
    default:
      break;
    }
  }
  if (auto *T = dyn_cast<TruncInst>(V))
    return widePiece(B, T->getOperand(0), K);
  return B.CreateTrunc(B.CreateLShr(V, K * 64), I64);
}
} // namespace

void narrowWideReads(Function &F) {
  // `icmp eq/ne X, Y` over integers wider than 128 bits (a lifted `vptest`
  // or-reduces ymm values and tests for zero): every 64-bit piece compares
  // equal, built from the operands' own pieces.
  SmallVector<ICmpInst *, 4> Compares;
  for (Instruction &I : instructions(F))
    if (auto *C = dyn_cast<ICmpInst>(&I))
      if (C->isEquality() && C->getOperand(0)->getType()->isIntegerTy() &&
          C->getOperand(0)->getType()->getIntegerBitWidth() > 128)
        Compares.push_back(C);
  for (ICmpInst *C : Compares) {
    IRBuilder<> B(C);
    unsigned Pieces = (C->getOperand(0)->getType()->getIntegerBitWidth() + 63) / 64;
    Value *Equal = nullptr;
    for (unsigned K = 0; K < Pieces; ++K) {
      Value *Piece = B.CreateICmpEQ(widePiece(B, C->getOperand(0), K),
                                    widePiece(B, C->getOperand(1), K));
      Equal = Equal ? B.CreateAnd(Equal, Piece) : Piece;
    }
    Value *Result = C->getPredicate() == ICmpInst::ICMP_EQ ? Equal : B.CreateNot(Equal);
    C->replaceAllUsesWith(Result);
    Value *L = C->getOperand(0);
    WeakTrackingVH R = C->getOperand(1);
    C->eraseFromParent();
    RecursivelyDeleteTriviallyDeadInstructions(L);
    if (R)
      RecursivelyDeleteTriviallyDeadInstructions(R);
  }
  // `trunc (lshr X, 64k)` to at most 128 bits, X wider than 128: pieces of
  // X from k on, built from X's own pieces so no value wider than 128 bits
  // is left for the emitters, which have no such integer.
  SmallVector<TruncInst *, 16> Reads;
  for (Instruction &I : instructions(F))
    if (auto *T = dyn_cast<TruncInst>(&I))
      if (T->getType()->getIntegerBitWidth() <= 128 &&
          T->getOperand(0)->getType()->getIntegerBitWidth() > 128)
        Reads.push_back(T);
  for (TruncInst *T : Reads) {
    Value *X = T->getOperand(0);
    uint64_t Shift = 0;
    if (auto *Sh = dyn_cast<BinaryOperator>(X);
        Sh && Sh->getOpcode() == Instruction::LShr)
      if (auto *S = dyn_cast<ConstantInt>(Sh->getOperand(1));
          S && S->getZExtValue() < X->getType()->getIntegerBitWidth()) {
        Shift = S->getZExtValue();
        X = Sh->getOperand(0);
      }
    if (X == T->getOperand(0) && isa<BinaryOperator>(X) &&
        cast<BinaryOperator>(X)->getOpcode() == Instruction::LShr)
      continue; // a shift by a variable amount stays as written
    IRBuilder<> B(T);
    unsigned Bits = T->getType()->getIntegerBitWidth();
    unsigned K = unsigned(Shift / 64), R = unsigned(Shift % 64);
    // The 64-bit word at bit 64k + r of X: piece k's top bits, then piece
    // k+1's low bits.
    auto word = [&](unsigned At) -> Value * {
      Value *W = widePiece(B, X, At);
      if (!R)
        return W;
      Value *Next = widePiece(B, X, At + 1);
      return B.CreateOr(B.CreateLShr(W, R), B.CreateShl(Next, 64 - R));
    };
    Value *Narrow;
    if (Bits <= 64) {
      Narrow = B.CreateTrunc(word(K), T->getType());
    } else {
      Type *I128 = B.getInt128Ty();
      Value *Lo = B.CreateZExt(word(K), I128);
      Value *Hi = B.CreateZExt(word(K + 1), I128);
      Narrow = B.CreateTrunc(B.CreateOr(Lo, B.CreateShl(Hi, 64)), T->getType());
    }
    T->replaceAllUsesWith(Narrow);
    Value *Old = T->getOperand(0);
    T->eraseFromParent();
    RecursivelyDeleteTriviallyDeadInstructions(Old);
  }
}

void mergeEscapedFrameSlots(Function &F) {
  if (F.isDeclaration())
    return;
  // The slots an escape-allowing split made, by frame: the mark
  // `revenant.frame.slot` = !{frame owner, offset, frame size} names all
  // three (inlined code brings its own frame's slots).
  struct Slot {
    AllocaInst *A;
    uint64_t Off, Size;
  };
  const DataLayout &DL = F.getDataLayout();
  MapVector<MDString *, SmallVector<Slot, 8>> Frames;
  DenseMap<MDString *, uint64_t> FrameEnd;
  for (Instruction &I : F.getEntryBlock()) {
    auto *A = dyn_cast<AllocaInst>(&I);
    MDNode *Mark = A ? A->getMetadata("revenant.frame.slot") : nullptr;
    if (!Mark || Mark->getNumOperands() != 3 || !A->isStaticAlloca())
      continue;
    auto *Owner = dyn_cast<MDString>(Mark->getOperand(0));
    auto *Off = mdconst::dyn_extract<ConstantInt>(Mark->getOperand(1));
    auto *Whole = mdconst::dyn_extract<ConstantInt>(Mark->getOperand(2));
    std::optional<TypeSize> Size = A->getAllocationSize(DL);
    if (!Owner || !Off || !Whole || !Size || Size->isScalable())
      continue;
    Frames[Owner].push_back({A, Off->getZExtValue(), Size->getFixedValue()});
    FrameEnd[Owner] = Whole->getZExtValue();
  }
  // An address used for anything but a load or store of the slot itself
  // escapes: the code it reaches can touch the neighbouring slots too (a
  // callee filling a three-word result through a pointer to its first).
  auto escapes = [](AllocaInst *A) {
    SmallVector<Value *, 8> Work{A};
    while (!Work.empty()) {
      Value *P = Work.pop_back_val();
      for (Use &U : P->uses()) {
        User *Usr = U.getUser();
        if (isa<GetElementPtrInst>(Usr)) {
          Work.push_back(Usr);
          continue;
        }
        if (isa<LoadInst>(Usr))
          continue;
        if (auto *S = dyn_cast<StoreInst>(Usr);
            S && U.getOperandNo() == StoreInst::getPointerOperandIndex())
          continue;
        if (auto *C = dyn_cast<CallInst>(Usr))
          if (Function *Callee = C->getCalledFunction();
              Callee && (Callee->isIntrinsic() ||
                         Callee->getName() == "revenant.o0.keep"))
            continue;
        return true;
      }
    }
    return false;
  };
  for (auto &[Owner, Slots] : Frames) {
    if (Slots.size() < 2 ||
        llvm::none_of(Slots, [&](const Slot &S) { return escapes(S.A); }))
      continue;
    // The original frame layout, one object again: every offset the code
    // computes from an escaped address lands where the binary put it.
    llvm::sort(Slots, [](const Slot &X, const Slot &Y) { return X.Off < Y.Off; });
    // From the 16-byte boundary below the first slot, since a lifted
    // frame's offsets are aligned as their addresses were, to the frame's
    // end: the slots past the last one kept (the /GS cookie, a
    // callee-filled tail) are gone, but an escaped address still reaches
    // them.
    uint64_t Begin = alignDown(Slots.front().Off, 16),
             End = FrameEnd.lookup(Owner);
    for (const Slot &S : Slots)
      End = std::max(End, S.Off + S.Size);
    IRBuilder<> B(&*F.getEntryBlock().getFirstInsertionPt());
    auto *Whole = B.CreateAlloca(ArrayType::get(B.getInt8Ty(), End - Begin),
                                 nullptr, "stack_frame");
    Whole->setAlignment(Align(16));
    // Every address first: the builder's insertion point can be a slot.
    SmallVector<Value *, 16> At;
    for (const Slot &S : Slots)
      At.push_back(S.Off == Begin
                       ? static_cast<Value *>(Whole)
                       : B.CreateConstInBoundsGEP1_64(B.getInt8Ty(), Whole,
                                                      S.Off - Begin));
    for (auto [S, Address] : zip(Slots, At)) {
      S.A->replaceAllUsesWith(Address);
      S.A->eraseFromParent();
    }
  }
}

void splitWideStores(Function &F) {
  for (BasicBlock &BB : F)
    for (Instruction &I : make_early_inc_range(BB)) {
      auto *SI = dyn_cast<StoreInst>(&I);
      if (!SI || SI->isVolatile() || SI->isAtomic())
        continue;
      auto *IT = dyn_cast<IntegerType>(SI->getValueOperand()->getType());
      if (!IT || IT->getBitWidth() <= 128 || IT->getBitWidth() % 64)
        continue;
      IRBuilder<> B(SI);
      Value *V = SI->getValueOperand();
      for (unsigned K = 0; K < IT->getBitWidth() / 64; ++K) {
        Value *Piece = widePiece(B, V, K);
        Value *Ptr = B.CreateConstInBoundsGEP1_64(B.getInt8Ty(),
                                                  SI->getPointerOperand(), K * 8);
        B.CreateAlignedStore(Piece, Ptr, Align(1))->copyMetadata(*SI);
      }
      SI->eraseFromParent();
      if (auto *Src = dyn_cast<Instruction>(V); Src && Src->use_empty())
        Src->eraseFromParent();
    }
}

namespace {

Value *popCount(IRBuilder<> &B, Value *V) {
  auto *T = cast<IntegerType>(V->getType());
  unsigned W = T->getBitWidth();
  auto splat = [&](uint8_t Byte) {
    return ConstantInt::get(T, APInt::getSplat(W, APInt(8, Byte)));
  };
  V = B.CreateSub(V, B.CreateAnd(B.CreateLShr(V, 1), splat(0x55)));
  V = B.CreateAdd(B.CreateAnd(V, splat(0x33)),
                  B.CreateAnd(B.CreateLShr(V, 2), splat(0x33)));
  V = B.CreateAnd(B.CreateAdd(V, B.CreateLShr(V, 4)), splat(0x0F));
  if (W > 8)
    V = B.CreateLShr(B.CreateMul(V, splat(0x01)), W - 8);
  return V;
}

Value *expandIntrinsic(IntrinsicInst &II) {
  IRBuilder<> B(&II);
  Type *T = II.getType();
  auto *IT = dyn_cast<IntegerType>(T);
  switch (II.getIntrinsicID()) {
  case Intrinsic::bswap: {
    if (!IT || IT->getBitWidth() % 16)
      return nullptr;
    unsigned W = IT->getBitWidth();
    Value *X = II.getArgOperand(0);
    Value *R = ConstantInt::get(T, 0);
    for (unsigned Byte = 0; Byte < W / 8; ++Byte) {
      Value *Piece = B.CreateAnd(B.CreateLShr(X, Byte * 8),
                                 ConstantInt::get(T, 0xFF));
      R = B.CreateOr(R, B.CreateShl(Piece, W - 8 - Byte * 8));
    }
    return R;
  }
  case Intrinsic::ctpop:
    return IT ? popCount(B, II.getArgOperand(0)) : nullptr;
  case Intrinsic::ctlz: {
    if (!IT)
      return nullptr;
    Value *X = II.getArgOperand(0);
    for (unsigned S = 1; S < IT->getBitWidth(); S *= 2)
      X = B.CreateOr(X, B.CreateLShr(X, S));
    return popCount(B, B.CreateNot(X));
  }
  case Intrinsic::cttz: {
    if (!IT)
      return nullptr;
    Value *X = II.getArgOperand(0);
    Value *Low = B.CreateAnd(X, B.CreateNeg(X));
    return popCount(B, B.CreateSub(Low, ConstantInt::get(T, 1)));
  }
  case Intrinsic::fshl:
  case Intrinsic::fshr: {
    if (!IT)
      return nullptr;
    // fshl(a, b, c) = a << c | b >> (w - c), c taken mod w; c == 0 keeps
    // a (fshl) or b (fshr) whole, since a shift by w is poison.
    unsigned W = IT->getBitWidth();
    Value *A = II.getArgOperand(0), *Bv = II.getArgOperand(1);
    Value *C = B.CreateURem(II.getArgOperand(2), ConstantInt::get(T, W));
    Value *Inv = B.CreateSub(ConstantInt::get(T, W), C);
    bool Left = II.getIntrinsicID() == Intrinsic::fshl;
    Value *Shifted = Left ? B.CreateOr(B.CreateShl(A, C), B.CreateLShr(Bv, Inv))
                          : B.CreateOr(B.CreateShl(A, Inv), B.CreateLShr(Bv, C));
    Value *Zero = B.CreateICmpEQ(C, ConstantInt::get(T, 0));
    return B.CreateSelect(Zero, Left ? A : Bv, Shifted);
  }
  case Intrinsic::abs: {
    if (!IT)
      return nullptr;
    Value *X = II.getArgOperand(0);
    return B.CreateSelect(B.CreateICmpSLT(X, ConstantInt::get(T, 0)),
                          B.CreateNeg(X), X);
  }
  case Intrinsic::fabs: {
    // The sign bit cleared: exact for every value, NaN payloads included.
    // The UCRT exports `fabs` but no `fabsf` (an inline in its math.h), so
    // a call would not link from Rust.
    if (!T->isDoubleTy() && !T->isFloatTy())
      return nullptr;
    Type *Bits = B.getIntNTy(T->getPrimitiveSizeInBits());
    Value *AsInt = B.CreateBitCast(II.getArgOperand(0), Bits);
    Value *Mask = ConstantInt::get(
        Bits, APInt::getSignedMaxValue(Bits->getIntegerBitWidth()));
    return B.CreateBitCast(B.CreateAnd(AsInt, Mask), T);
  }
  case Intrinsic::sqrt:
  case Intrinsic::floor:
  case Intrinsic::ceil:
  case Intrinsic::trunc:
  case Intrinsic::round:
  case Intrinsic::rint:
  case Intrinsic::nearbyint:
  case Intrinsic::copysign: {
    // The CRT function of the same name computes the same value.
    if (!T->isDoubleTy() && !T->isFloatTy())
      return nullptr;
    StringRef Base;
    switch (II.getIntrinsicID()) {
    case Intrinsic::sqrt: Base = "sqrt"; break;
    case Intrinsic::floor: Base = "floor"; break;
    case Intrinsic::ceil: Base = "ceil"; break;
    case Intrinsic::trunc: Base = "trunc"; break;
    case Intrinsic::round: Base = "round"; break;
    case Intrinsic::rint: Base = "rint"; break;
    case Intrinsic::nearbyint: Base = "nearbyint"; break;
    default: Base = "copysign"; break;
    }
    std::string Name = (Base + (T->isFloatTy() ? "f" : "")).str();
    SmallVector<Type *, 2> Params(II.arg_size(), T);
    SmallVector<Value *, 2> Args(II.args());
    FunctionCallee Fn = II.getModule()->getOrInsertFunction(
        Name, FunctionType::get(T, Params, false));
    return B.CreateCall(Fn, Args);
  }
  case Intrinsic::minnum:
  case Intrinsic::maxnum: {
    if (!T->isFloatingPointTy())
      return nullptr;
    // NaN operands pick the other operand, as the intrinsics define.
    Value *X = II.getArgOperand(0), *Y = II.getArgOperand(1);
    bool Min = II.getIntrinsicID() == Intrinsic::minnum;
    Value *Pick = Min ? B.CreateFCmpOLT(X, Y) : B.CreateFCmpOGT(X, Y);
    Value *XNaN = B.CreateFCmpUNO(X, X);
    return B.CreateSelect(XNaN, Y, B.CreateSelect(Pick, X, Y));
  }
  case Intrinsic::fma:
  case Intrinsic::fmuladd: {
    // The CRT's fma rounds once, as the intrinsic does.
    if (!T->isDoubleTy() && !T->isFloatTy())
      return nullptr;
    Module &M = *II.getModule();
    FunctionCallee Fma = M.getOrInsertFunction(
        T->isDoubleTy() ? "fma" : "fmaf", FunctionType::get(T, {T, T, T}, false));
    return B.CreateCall(Fma, {II.getArgOperand(0), II.getArgOperand(1),
                              II.getArgOperand(2)});
  }
  case Intrinsic::bitreverse: {
    if (!IT)
      return nullptr;
    unsigned W = IT->getBitWidth();
    Value *X = II.getArgOperand(0);
    Value *R = ConstantInt::get(T, 0);
    for (unsigned Bit = 0; Bit < W; ++Bit) {
      Value *One = B.CreateAnd(B.CreateLShr(X, Bit), ConstantInt::get(T, 1));
      R = B.CreateOr(R, B.CreateShl(One, W - 1 - Bit));
    }
    return R;
  }
  default:
    return nullptr;
  }
}

/// `{ iN, i1 } @llvm.[su](add|sub|mul).with.overflow(a, b)` whose users are
/// all `extractvalue`s: the wrapping result and its overflow bit in plain
/// arithmetic. Neither C nor Rust has a spelling for the pair, and the
/// multiply check divides instead of widening, since C has no 128-bit type.
bool expandOverflow(IntrinsicInst &II) {
  Intrinsic::ID ID = II.getIntrinsicID();
  bool Signed;
  Instruction::BinaryOps Op;
  switch (ID) {
  case Intrinsic::uadd_with_overflow: Signed = false; Op = Instruction::Add; break;
  case Intrinsic::sadd_with_overflow: Signed = true; Op = Instruction::Add; break;
  case Intrinsic::usub_with_overflow: Signed = false; Op = Instruction::Sub; break;
  case Intrinsic::ssub_with_overflow: Signed = true; Op = Instruction::Sub; break;
  case Intrinsic::umul_with_overflow: Signed = false; Op = Instruction::Mul; break;
  case Intrinsic::smul_with_overflow: Signed = true; Op = Instruction::Mul; break;
  default: return false;
  }
  for (User *U : II.users()) {
    auto *EV = dyn_cast<ExtractValueInst>(U);
    if (!EV || EV->getNumIndices() != 1)
      return false;
  }
  IRBuilder<> B(&II);
  Value *A = II.getArgOperand(0), *Bv = II.getArgOperand(1);
  auto *T = cast<IntegerType>(A->getType());
  Value *R = B.CreateBinOp(Op, A, Bv);
  Value *Zero = ConstantInt::get(T, 0);
  Value *Overflow;
  if (Op == Instruction::Add && !Signed) {
    Overflow = B.CreateICmpULT(R, A);
  } else if (Op == Instruction::Sub && !Signed) {
    Overflow = B.CreateICmpULT(A, Bv);
  } else if (Op == Instruction::Add) {
    // Both operands share a sign the result lacks.
    Value *Both = B.CreateAnd(B.CreateXor(R, A), B.CreateXor(R, Bv));
    Overflow = B.CreateICmpSLT(Both, Zero);
  } else if (Op == Instruction::Sub) {
    // The operands differ in sign and the result lost the first's.
    Value *Both = B.CreateAnd(B.CreateXor(A, Bv), B.CreateXor(A, R));
    Overflow = B.CreateICmpSLT(Both, Zero);
  } else {
    // r / a != b, with a == 0 never overflowing; for signed, a == -1
    // overflows only at b == MIN, and both divisors become 1 to keep the
    // division defined.
    Value *AZero = B.CreateICmpEQ(A, Zero);
    Value *One = ConstantInt::get(T, 1);
    if (!Signed) {
      Value *Div = B.CreateUDiv(R, B.CreateSelect(AZero, One, A));
      Overflow = B.CreateSelect(AZero, B.getFalse(), B.CreateICmpNE(Div, Bv));
    } else {
      Value *ANeg = B.CreateICmpEQ(A, ConstantInt::getSigned(T, -1));
      Value *Safe = B.CreateSelect(B.CreateOr(AZero, ANeg), One, A);
      Value *General = B.CreateICmpNE(B.CreateSDiv(R, Safe), Bv);
      Value *Min = ConstantInt::get(T, APInt::getSignedMinValue(T->getBitWidth()));
      Overflow = B.CreateSelect(
          AZero, B.getFalse(),
          B.CreateSelect(ANeg, B.CreateICmpEQ(Bv, Min), General));
    }
  }
  for (User *U : make_early_inc_range(II.users())) {
    auto *EV = cast<ExtractValueInst>(U);
    EV->replaceAllUsesWith(EV->getIndices()[0] == 0 ? R : Overflow);
    EV->eraseFromParent();
  }
  II.eraseFromParent();
  return true;
}

/// `pcmp[ei]strm128`: the PCMPxSTRM result (IntRes2 as a bit mask or as an
/// element mask) computed element by element, since neither C nor Rust
/// spells the instruction. The control byte must be a constant.
Value *expandStringCompare(IntrinsicInst &II) {
  bool Explicit = II.getIntrinsicID() == Intrinsic::x86_sse42_pcmpestrm128;
  Value *A = II.getArgOperand(0);
  Value *Bv = II.getArgOperand(Explicit ? 2 : 1);
  auto *ImmC = dyn_cast<ConstantInt>(II.getArgOperand(Explicit ? 4 : 2));
  if (!ImmC)
    return nullptr;
  unsigned Imm = ImmC->getZExtValue();
  unsigned EB = (Imm & 1) ? 16 : 8, N = 128 / EB;
  bool Signed = Imm & 2;
  IRBuilder<> B(&II);
  Type *I32 = B.getInt32Ty();
  auto *EVT = FixedVectorType::get(B.getIntNTy(EB), N);
  Value *AV = B.CreateBitCast(A, EVT), *BV = B.CreateBitCast(Bv, EVT);
  SmallVector<Value *, 16> AE, BE;
  for (unsigned K = 0; K < N; ++K) {
    Value *X = B.CreateExtractElement(AV, uint64_t(K));
    Value *Y = B.CreateExtractElement(BV, uint64_t(K));
    AE.push_back(Signed ? B.CreateSExt(X, I32) : B.CreateZExt(X, I32));
    BE.push_back(Signed ? B.CreateSExt(Y, I32) : B.CreateZExt(Y, I32));
  }
  Value *Limit = ConstantInt::get(I32, N);
  auto length = [&](Value *Reg, ArrayRef<Value *> E) -> Value * {
    if (Reg) {
      // |len| saturated to the element count.
      Value *Neg = B.CreateICmpSLT(Reg, ConstantInt::get(I32, 0));
      Value *Abs = B.CreateSelect(Neg, B.CreateNeg(Reg), Reg);
      return B.CreateSelect(B.CreateICmpUGT(Abs, Limit), Limit, Abs);
    }
    Value *Len = Limit;
    for (unsigned K = N; K-- > 0;)
      Len = B.CreateSelect(B.CreateICmpEQ(E[K], ConstantInt::get(I32, 0)),
                           ConstantInt::get(I32, K), Len);
    return Len;
  };
  Value *LA = length(Explicit ? II.getArgOperand(1) : nullptr, AE);
  Value *LB = length(Explicit ? II.getArgOperand(3) : nullptr, BE);
  auto validA = [&](unsigned K) {
    return B.CreateICmpULT(ConstantInt::get(I32, K), LA);
  };
  auto validB = [&](unsigned K) {
    return B.CreateICmpULT(ConstantInt::get(I32, K), LB);
  };
  auto le = [&](Value *X, Value *Y) {
    return Signed ? B.CreateICmpSLE(X, Y) : B.CreateICmpULE(X, Y);
  };
  SmallVector<Value *, 16> R(N);
  for (unsigned J = 0; J < N; ++J) {
    Value *Res = nullptr;
    switch ((Imm >> 2) & 3) {
    case 0: // equal any
      Res = B.getFalse();
      for (unsigned I = 0; I < N; ++I)
        Res = B.CreateOr(Res, B.CreateAnd(B.CreateAnd(validA(I), validB(J)),
                                          B.CreateICmpEQ(AE[I], BE[J])));
      break;
    case 1: // ranges
      Res = B.getFalse();
      for (unsigned I = 0; I + 1 < N; I += 2)
        Res = B.CreateOr(
            Res, B.CreateAnd(B.CreateAnd(validA(I + 1), validB(J)),
                             B.CreateAnd(le(AE[I], BE[J]), le(BE[J], AE[I + 1]))));
      break;
    case 2: { // equal each
      Value *VA = validA(J), *VB = validB(J);
      Res = B.CreateSelect(B.CreateAnd(VA, VB), B.CreateICmpEQ(AE[J], BE[J]),
                           B.CreateAnd(B.CreateNot(VA), B.CreateNot(VB)));
      break;
    }
    default: // equal ordered
      Res = B.getTrue();
      for (unsigned K = 0; J + K < N; ++K)
        Res = B.CreateAnd(
            Res, B.CreateSelect(validA(K),
                                B.CreateAnd(validB(J + K),
                                            B.CreateICmpEQ(AE[K], BE[J + K])),
                                B.getTrue()));
      break;
    }
    switch ((Imm >> 4) & 3) {
    case 1:
      Res = B.CreateNot(Res);
      break;
    case 3:
      Res = B.CreateSelect(validB(J), B.CreateNot(Res), Res);
      break;
    default:
      break;
    }
    R[J] = Res;
  }
  if (Imm & 0x40) {
    Value *Out = PoisonValue::get(EVT);
    for (unsigned J = 0; J < N; ++J)
      Out = B.CreateInsertElement(Out, B.CreateSExt(R[J], B.getIntNTy(EB)),
                                  uint64_t(J));
    return B.CreateBitCast(Out, II.getType());
  }
  Value *Bits = ConstantInt::get(B.getInt128Ty(), 0);
  for (unsigned J = 0; J < N; ++J)
    Bits = B.CreateOr(Bits, B.CreateShl(B.CreateZExt(R[J], B.getInt128Ty()), J));
  return B.CreateBitCast(Bits, II.getType());
}

} // namespace

void expandIntrinsicsForSource(Function &F) {
  for (Instruction &I : make_early_inc_range(instructions(F)))
    if (auto *II = dyn_cast<IntrinsicInst>(&I))
      if (Value *V = expandIntrinsic(*II)) {
        II->replaceAllUsesWith(V);
        II->eraseFromParent();
      }
}

void expandStringCompares(Function &F) {
  for (Instruction &I : make_early_inc_range(instructions(F)))
    if (auto *II = dyn_cast<IntrinsicInst>(&I);
        II && (II->getIntrinsicID() == Intrinsic::x86_sse42_pcmpestrm128 ||
               II->getIntrinsicID() == Intrinsic::x86_sse42_pcmpistrm128))
      if (Value *V = expandStringCompare(*II)) {
        II->replaceAllUsesWith(V);
        II->eraseFromParent();
      }
}


namespace {

/// Field `Idx` of the two-field aggregate `V`: read through the insertvalue
/// chain that built it, split across constants, phis and selects, and an
/// `extractvalue` only for anything else. `Memo` holds the field phis made
/// so far, which also closes loops through a phi.
Value *pairField(Value *V, unsigned Idx,
                 DenseMap<std::pair<Value *, unsigned>, Value *> &Memo) {
  Type *FieldTy = cast<StructType>(V->getType())->getElementType(Idx);
  while (auto *IV = dyn_cast<InsertValueInst>(V)) {
    if (IV->getNumIndices() != 1)
      break;
    if (IV->getIndices()[0] == Idx)
      return IV->getInsertedValueOperand();
    V = IV->getAggregateOperand();
  }
  if (auto *C = dyn_cast<Constant>(V)) {
    Constant *Field = C->getAggregateElement(Idx);
    return Field ? Field : PoisonValue::get(FieldTy);
  }
  if (auto It = Memo.find({V, Idx}); It != Memo.end())
    return It->second;
  if (auto *Phi = dyn_cast<PHINode>(V)) {
    PHINode *Split = PHINode::Create(FieldTy, Phi->getNumIncomingValues(),
                                     Phi->getName() + ".f" + Twine(Idx),
                                     Phi->getIterator());
    Memo[{V, Idx}] = Split;
    for (unsigned K = 0; K < Phi->getNumIncomingValues(); ++K)
      Split->addIncoming(pairField(Phi->getIncomingValue(K), Idx, Memo),
                         Phi->getIncomingBlock(K));
    return Split;
  }
  IRBuilder<> B(V->getContext());
  if (auto *Arg = dyn_cast<Argument>(V))
    B.SetInsertPoint(Arg->getParent()->getEntryBlock().getFirstInsertionPt());
  else if (auto *Invoke = dyn_cast<InvokeInst>(V))
    B.SetInsertPoint(Invoke->getNormalDest()->getFirstInsertionPt());
  else
    B.SetInsertPoint(cast<Instruction>(V)->getNextNode());
  Value *Field;
  if (auto *Select = dyn_cast<SelectInst>(V)) {
    Value *T = pairField(Select->getTrueValue(), Idx, Memo);
    Value *F = pairField(Select->getFalseValue(), Idx, Memo);
    B.SetInsertPoint(Select->getNextNode());
    Field = B.CreateSelect(Select->getCondition(), T, F);
  } else {
    Field = B.CreateExtractValue(V, Idx);
  }
  Memo[{V, Idx}] = Field;
  return Field;
}

/// `{ iN, iM }` with N, M <= 64: the rax:rdx pair a function returns.
StructType *intPairType(Type *T) {
  auto *ST = dyn_cast<StructType>(T);
  if (!ST || ST->getNumElements() != 2)
    return nullptr;
  for (Type *E : ST->elements())
    if (!E->isIntegerTy() || E->getIntegerBitWidth() > 64)
      return nullptr;
  return ST;
}

} // namespace

void expandOverflowIntrinsics(Function &F) {
  // A pair that reaches a phi or select (GVN's partial redundancy
  // elimination merges a call's result across blocks) is read field by
  // field first: each field gets its own phi, and the call's users are
  // `extractvalue`s again.
  SmallVector<Instruction *, 8> Merges;
  for (Instruction &I : instructions(F))
    if ((isa<PHINode>(I) || isa<SelectInst>(I)) && intPairType(I.getType()))
      Merges.push_back(&I);
  DenseMap<std::pair<Value *, unsigned>, Value *> Memo;
  for (Instruction *M : Merges)
    for (User *U : make_early_inc_range(M->users()))
      if (auto *EV = dyn_cast<ExtractValueInst>(U); EV && EV->getNumIndices() == 1) {
        EV->replaceAllUsesWith(pairField(M, EV->getIndices()[0], Memo));
        EV->eraseFromParent();
      }
  // A merge stays when something other than the merges reads it, or a merge
  // that stays does; the rest only fed one another (a loop's pair phi feeds
  // itself) and are dead now.
  SmallPtrSet<Instruction *, 8> MergeSet(Merges.begin(), Merges.end());
  SmallPtrSet<Instruction *, 8> Live;
  SmallVector<Instruction *, 8> Work;
  for (Instruction *M : Merges)
    if (any_of(M->users(), [&](User *U) { return !MergeSet.contains(cast<Instruction>(U)); }))
      if (Live.insert(M).second)
        Work.push_back(M);
  while (!Work.empty()) {
    Instruction *M = Work.pop_back_val();
    for (Value *Op : M->operands())
      if (auto *I = dyn_cast<Instruction>(Op); I && MergeSet.contains(I) && Live.insert(I).second)
        Work.push_back(I);
  }
  SmallVector<Instruction *, 8> Dead;
  for (Instruction *M : Merges)
    if (!Live.contains(M))
      Dead.push_back(M);
  for (Instruction *M : Dead)
    M->replaceAllUsesWith(PoisonValue::get(M->getType()));
  for (Instruction *M : Dead)
    M->eraseFromParent();
  // Collected first: the rewrite erases the extractvalues that follow the
  // call, which an in-place walk would step onto.
  SmallVector<IntrinsicInst *, 16> Intrinsics;
  for (Instruction &I : instructions(F))
    if (auto *II = dyn_cast<IntrinsicInst>(&I))
      Intrinsics.push_back(II);
  for (IntrinsicInst *II : Intrinsics)
    expandOverflow(*II);
}

void packPairReturns(Module &M, const StringSet<> *PairDefNames) {
  LLVMContext &Ctx = M.getContext();
  Type *I128 = Type::getInt128Ty(Ctx);
  // Pair-returning functions in module order: definitions, and in a shard
  // the declarations another shard defines (`PairDefNames`), which take the
  // same i128 return. Their calls are rewritten in this one order, as in
  // the whole module where both are definitions: the order places the
  // edge blocks invokes need.
  SmallVector<Function *, 16> Pairs, DeclPairs;
  for (Function &F : M)
    if (intPairType(F.getReturnType()) && !F.isIntrinsic()) {
      if (!F.isDeclaration() ||
          (PairDefNames && PairDefNames->contains(F.getName())))
        Pairs.push_back(&F);
      else
        DeclPairs.push_back(&F);
    }
  // Re-issues `Call` against `Callee` of type `NewTy` and reads the fields
  // back: out of an i128 return, or, for a declaration narrowed to its
  // first field, that field and an undefined second one.
  auto rewriteCall = [&](CallBase *Call, Value *Callee, FunctionType *NewTy,
                         StructType *ST) {
    SmallVector<Value *, 8> Args(Call->args());
    SmallVector<OperandBundleDef, 1> Bundles;
    Call->getOperandBundlesAsDefs(Bundles);
    IRBuilder<> B(Call);
    CallBase *NC;
    if (auto *Invoke = dyn_cast<InvokeInst>(Call)) {
      // The result exists on the normal edge only: read the fields in a
      // block of that edge alone, which dominates every use.
      BasicBlock *Normal = Invoke->getNormalDest();
      if (!Normal->getSinglePredecessor()) {
        BasicBlock *From = Invoke->getParent();
        BasicBlock *Edge = BasicBlock::Create(Ctx, "", From->getParent(), Normal);
        BranchInst::Create(Normal, Edge);
        Normal->replacePhiUsesWith(From, Edge);
        Invoke->setNormalDest(Edge);
        Normal = Edge;
      }
      NC = B.CreateInvoke(NewTy, Callee, Normal, Invoke->getUnwindDest(), Args,
                          Bundles);
      B.SetInsertPoint(Normal->getFirstInsertionPt());
    } else {
      auto *NewCall = B.CreateCall(NewTy, Callee, Args, Bundles);
      NewCall->setTailCallKind(cast<CallInst>(Call)->getTailCallKind());
      NC = NewCall;
    }
    NC->copyMetadata(*Call);
    NC->setCallingConv(Call->getCallingConv());
    NC->setAttributes(Call->getAttributes().removeAttributesAtIndex(
        Ctx, AttributeList::ReturnIndex));
    Value *Lo, *Hi;
    if (NewTy->getReturnType() == I128) {
      Lo = B.CreateTrunc(NC, ST->getElementType(0));
      Hi = B.CreateTrunc(B.CreateLShr(NC, 64), ST->getElementType(1));
    } else {
      Lo = NC;
      Hi = UndefValue::get(ST->getElementType(1));
    }
    // The insertion point may be a field read erased below: build the
    // rebuilt pair, when some user needs it, before touching the users.
    Value *Rebuilt = nullptr;
    if (any_of(Call->users(), [](User *CU) {
          auto *EV = dyn_cast<ExtractValueInst>(CU);
          return !EV || EV->getNumIndices() != 1;
        })) {
      Rebuilt = B.CreateInsertValue(PoisonValue::get(ST), Lo, 0);
      Rebuilt = B.CreateInsertValue(Rebuilt, Hi, 1);
    }
    // A phi may read the call on several edges: one replacement covers them
    // all, so walk each user once.
    SmallSetVector<User *, 8> Users(Call->user_begin(), Call->user_end());
    for (User *CU : Users) {
      auto *EV = dyn_cast<ExtractValueInst>(CU);
      if (EV && EV->getNumIndices() == 1) {
        EV->replaceAllUsesWith(EV->getIndices()[0] == 0 ? Lo : Hi);
        EV->eraseFromParent();
        continue;
      }
      CU->replaceUsesOfWith(Call, Rebuilt);
    }
    Call->eraseFromParent();
    RecursivelyDeleteTriviallyDeadInstructions(Lo);
    RecursivelyDeleteTriviallyDeadInstructions(Hi);
  };
  // Indirect calls returning a pair (a vtable tail call forwarding one).
  for (Function &F : M) {
    SmallVector<CallBase *, 4> Indirect;
    for (Instruction &I : instructions(F))
      if (auto *Call = dyn_cast<CallBase>(&I);
          Call && Call->isIndirectCall() && intPairType(Call->getType()))
        Indirect.push_back(Call);
    for (CallBase *Call : Indirect) {
      FunctionType *FT = Call->getFunctionType();
      rewriteCall(Call, Call->getCalledOperand(),
                  FunctionType::get(I128, FT->params(), FT->isVarArg()),
                  intPairType(Call->getType()));
    }
  }
  for (Function *F : Pairs) {
    StructType *ST = intPairType(F->getReturnType());
    auto *NewTy = FunctionType::get(I128, F->getFunctionType()->params(),
                                    F->isVarArg());
    Function *NF = Function::Create(NewTy, F->getLinkage(),
                                    F->getAddressSpace(), "", &M);
    NF->takeName(F);
    NF->copyAttributesFrom(F);
    NF->setAttributes(F->getAttributes().removeAttributesAtIndex(
        Ctx, AttributeList::ReturnIndex));
    NF->copyMetadata(F, 0);
    const bool Defined = !F->isDeclaration();
    if (Defined) {
      NF->splice(NF->end(), F);
      for (auto [Old, New] : zip(F->args(), NF->args())) {
        New.takeName(&Old);
        Old.replaceAllUsesWith(&New);
      }
    }
    // ret { lo, hi } -> ret zext(lo) | zext(hi) << 64.
    DenseMap<std::pair<Value *, unsigned>, Value *> Memo;
    for (BasicBlock &BB : *NF) {
      auto *Ret = dyn_cast<ReturnInst>(BB.getTerminator());
      if (!Ret)
        continue;
      Value *Pair = Ret->getReturnValue();
      Value *LoField = pairField(Pair, 0, Memo);
      Value *HiField = pairField(Pair, 1, Memo);
      IRBuilder<> B(Ret);
      Value *Lo = B.CreateZExt(LoField, I128);
      Value *Hi = B.CreateZExt(HiField, I128);
      Value *Packed = B.CreateOr(Lo, B.CreateShl(Hi, 64));
      auto *NewRet = B.CreateRet(Packed);
      NewRet->copyMetadata(*Ret);
      Ret->eraseFromParent();
    }
    // Direct calls and invokes read the fields back out of the i128.
    for (Use &U : make_early_inc_range(F->uses())) {
      auto *Call = dyn_cast<CallBase>(U.getUser());
      if (!Call || !Call->isCallee(&U)) {
        U.set(NF);
        continue;
      }
      rewriteCall(Call, NF, NewTy, ST);
    }
    F->eraseFromParent();
  }
  // A declaration (a runtime routine linked by name) returning a pair is a
  // C function: it returns rax alone, and the second field a caller read
  // after the call is whatever rdx held. `extern "C"` would return an i128
  // in xmm0, so the declaration returns its first field.
  for (Function *F : DeclPairs) {
    StructType *ST = intPairType(F->getReturnType());
    auto *NewTy = FunctionType::get(ST->getElementType(0), F->getFunctionType()->params(),
                                    F->isVarArg());
    Function *NF = Function::Create(NewTy, F->getLinkage(), F->getAddressSpace(), "", &M);
    NF->takeName(F);
    NF->copyAttributesFrom(F);
    NF->setAttributes(F->getAttributes().removeAttributesAtIndex(
        Ctx, AttributeList::ReturnIndex));
    NF->copyMetadata(F, 0);
    for (Use &U : make_early_inc_range(F->uses())) {
      auto *Call = dyn_cast<CallBase>(U.getUser());
      if (!Call || !Call->isCallee(&U)) {
        U.set(NF);
        continue;
      }
      rewriteCall(Call, NF, NewTy, ST);
    }
    F->eraseFromParent();
  }
  // Pair values now live only between a rebuilt call result or a pair phi
  // and the fields read from it: read each field straight from its source,
  // then drop the pairs, struct phi cycles included.
  for (Function &F : M) {
    if (F.isDeclaration())
      continue;
    DenseMap<std::pair<Value *, unsigned>, Value *> Memo;
    SmallVector<ExtractValueInst *, 16> Reads;
    for (Instruction &I : instructions(F))
      if (auto *EV = dyn_cast<ExtractValueInst>(&I))
        if (EV->getNumIndices() == 1 &&
            intPairType(EV->getAggregateOperand()->getType()) &&
            !isa<CallBase>(EV->getAggregateOperand()) &&
            !isa<LoadInst>(EV->getAggregateOperand()))
          Reads.push_back(EV);
    for (ExtractValueInst *EV : Reads) {
      Value *Field = pairField(EV->getAggregateOperand(), EV->getIndices()[0], Memo);
      if (Field == EV)
        continue;
      EV->replaceAllUsesWith(Field);
      EV->eraseFromParent();
    }
    for (bool Changed = true; Changed;) {
      Changed = false;
      SmallVector<Instruction *, 8> Dead;
      SmallPtrSet<Instruction *, 8> Phis;
      for (Instruction &I : instructions(F))
        if (intPairType(I.getType()) && !I.mayHaveSideEffects()) {
          if (I.use_empty())
            Dead.push_back(&I);
          else if (isa<PHINode>(I))
            Phis.insert(&I);
        }
      // Pair phis used only by pair phis feed nothing.
      for (Instruction *Phi : Phis)
        if (all_of(Phi->users(), [&](User *U) {
              return Phis.count(cast<Instruction>(U));
            }))
          Dead.push_back(Phi);
      for (Instruction *I : Dead)
        I->replaceAllUsesWith(PoisonValue::get(I->getType()));
      for (Instruction *I : Dead) {
        I->eraseFromParent();
        Changed = true;
      }
    }
  }
}

namespace {
// `V` as `Base + Offset` through casts, constant adds and constant GEPs.
Value *constantOffsetBase(Value *V, int64_t &Offset, const DataLayout &DL) {
  Offset = 0;
  for (unsigned Depth = 0; Depth < 16; ++Depth) {
    if (auto *C = dyn_cast<CastInst>(V);
        C && (isa<IntToPtrInst>(C) || isa<PtrToIntInst>(C) || isa<BitCastInst>(C))) {
      V = C->getOperand(0);
      continue;
    }
    if (auto *BO = dyn_cast<BinaryOperator>(V); BO && BO->getOpcode() == Instruction::Add) {
      if (auto *K = dyn_cast<ConstantInt>(BO->getOperand(1))) {
        Offset += K->getSExtValue();
        V = BO->getOperand(0);
        continue;
      }
      if (auto *K = dyn_cast<ConstantInt>(BO->getOperand(0))) {
        Offset += K->getSExtValue();
        V = BO->getOperand(1);
        continue;
      }
    }
    if (auto *G = dyn_cast<GEPOperator>(V)) {
      APInt Off(64, 0);
      if (G->accumulateConstantOffset(DL, Off)) {
        Offset += Off.getSExtValue();
        V = G->getPointerOperand();
        continue;
      }
      // `(char *)C + v`: an integer address added to a constant.
      if (G->getNumIndices() == 1 && G->getSourceElementType()->isIntegerTy(8))
        if (auto *C = dyn_cast<ConstantExpr>(G->getPointerOperand());
            C && C->getOpcode() == Instruction::IntToPtr)
          if (auto *K = dyn_cast<ConstantInt>(C->getOperand(0))) {
            Offset += K->getSExtValue();
            V = G->getOperand(1);
            continue;
          }
    }
    return V;
  }
  return V;
}

// Whether address `V` is `Array` plus any index: `Array + i * 8` or a GEP.
bool indexes(Value *V, Value *Array, const DataLayout &DL) {
  int64_t Off;
  V = constantOffsetBase(V, Off, DL);
  if (V == Array)
    return true;
  if (auto *BO = dyn_cast<BinaryOperator>(V); BO && BO->getOpcode() == Instruction::Add) {
    int64_t L, R;
    return constantOffsetBase(BO->getOperand(0), L, DL) == Array ||
           constantOffsetBase(BO->getOperand(1), R, DL) == Array;
  }
  if (auto *G = dyn_cast<GetElementPtrInst>(V)) {
    int64_t P;
    return constantOffsetBase(G->getPointerOperand(), P, DL) == Array;
  }
  return false;
}
} // namespace

void emulateImageTls(Module &M, ArrayRef<uint8_t> Template, bool Words) {
  Function *Seg = M.getFunction("revenant.segbase.gs");
  if (!Seg || Template.empty())
    return;
  const DataLayout &DL = M.getDataLayout();
  // Loads of `Base + Offset` for each use chain of `Base`.
  auto loadsAt = [&](Value *Base, int64_t Want, SmallVectorImpl<LoadInst *> &Out) {
    SmallVector<Value *, 16> Work{Base};
    SmallPtrSet<Value *, 16> Seen;
    while (!Work.empty()) {
      Value *V = Work.pop_back_val();
      if (!Seen.insert(V).second)
        continue;
      for (User *U : V->users()) {
        if (auto *L = dyn_cast<LoadInst>(U)) {
          int64_t Off;
          if (constantOffsetBase(L->getPointerOperand(), Off, DL) == Base && Off == Want)
            Out.push_back(L);
          continue;
        }
        if (isa<CastInst>(U) || isa<GEPOperator>(U) ||
            (isa<BinaryOperator>(U) &&
             cast<BinaryOperator>(U)->getOpcode() == Instruction::Add))
          Work.push_back(U);
      }
    }
  };
  SmallVector<LoadInst *, 8> Arrays;
  for (User *U : Seg->users()) {
    // Inside a try region the segment read is an invoke.
    auto *Call = dyn_cast<CallBase>(U);
    if (!Call || Call->getCalledFunction() != Seg)
      continue;
    loadsAt(Call, 0x58, Arrays);
    SmallVector<LoadInst *, 4> Teb;
    loadsAt(Call, 0x30, Teb);
    for (LoadInst *T : Teb)
      loadsAt(T, 0x58, Arrays);
  }
  if (Arrays.empty())
    return;
  LLVMContext &Ctx = M.getContext();
  // The Rust emitter turns an i64 array into a word blob; C and C++ print
  // the bytes.
  Constant *Init;
  if (Words) {
    SmallVector<uint64_t, 64> W((Template.size() + 7) / 8, 0);
    std::memcpy(W.data(), Template.data(), Template.size());
    Init = ConstantDataArray::get(Ctx, ArrayRef<uint64_t>(W));
  } else {
    Init = ConstantDataArray::get(Ctx, Template);
  }
  auto *Tls = new GlobalVariable(M, Init->getType(), false,
                                 GlobalValue::InternalLinkage, Init, "rv_tls",
                                 nullptr, GlobalValue::GeneralDynamicTLSModel);
  Tls->setAlignment(Align(16));
  for (LoadInst *Array : Arrays) {
    SmallVector<LoadInst *, 4> Blocks;
    SmallVector<Value *, 16> Work{Array};
    SmallPtrSet<Value *, 16> Seen;
    while (!Work.empty()) {
      Value *V = Work.pop_back_val();
      if (!Seen.insert(V).second)
        continue;
      for (User *U : V->users()) {
        if (auto *L = dyn_cast<LoadInst>(U)) {
          if (L->getPointerOperand() == V && indexes(V, Array, DL))
            Blocks.push_back(L);
          continue;
        }
        if (isa<CastInst>(U) || isa<GetElementPtrInst>(U) ||
            (isa<BinaryOperator>(U) &&
             cast<BinaryOperator>(U)->getOpcode() == Instruction::Add))
          Work.push_back(U);
      }
    }
    for (LoadInst *Block : Blocks) {
      IRBuilder<> B(Block);
      Value *Address = Tls;
      if (Block->getType()->isIntegerTy())
        Address = B.CreatePtrToInt(Tls, Block->getType());
      else if (Block->getType() != Tls->getType())
        continue;
      Block->replaceAllUsesWith(Address);
      Block->eraseFromParent();
    }
  }
}

namespace {

/// The `llvm.x86.*` intrinsics the Rust emitter defines as helpers
/// (`revenant.x86.<name>`), and the 256-bit forms that run as one 128-bit
/// operation per lane.
bool lowerableX86(StringRef Name) {
  static const StringSet<> Names = {
      "aesni.aesenc", "aesni.aesenclast", "aesni.aesdec",
      "aesni.aesdeclast", "aesni.aesimc", "aesni.aeskeygenassist",
      "pclmulqdq", "sha1rnds4", "sha1nexte", "sha1msg1", "sha1msg2",
      "sha256rnds2", "sha256msg1", "sha256msg2", "sse.rcp.ps",
      "sse42.crc32.32.8", "sse42.crc32.32.16", "sse42.crc32.32.32",
      "sse42.crc32.64.64", "xgetbv"};
  return Names.contains(Name);
}

StringRef laneForm(StringRef Name) {
  if (Name == "avx.rcp.ps.256")
    return "sse.rcp.ps";
  if (Name.consume_back(".256") &&
      (Name.starts_with("aesni.") || Name == "pclmulqdq"))
    return Name;
  return {};
}

} // namespace

void lowerX86Intrinsics(Function &F) {
  Module &M = *F.getParent();
  LLVMContext &C = M.getContext();
  Type *I32 = Type::getInt32Ty(C), *I128 = Type::getInt128Ty(C);
  SmallVector<CallInst *, 8> Calls;
  for (Instruction &I : instructions(F))
    if (auto *Call = dyn_cast<CallInst>(&I)) {
      if (auto *IA = dyn_cast<InlineAsm>(Call->getCalledOperand())) {
        if (IA->getAsmString() == "cpuid")
          Calls.push_back(Call);
      } else if (Function *Callee = Call->getCalledFunction();
                 Callee && Callee->getName().starts_with("llvm.x86.")) {
        StringRef N = Callee->getName().drop_front(9);
        if (lowerableX86(N) || !laneForm(N).empty() ||
            (N == "int" && isa<ConstantInt>(Call->getArgOperand(0))))
          Calls.push_back(Call);
      }
    }
  // One 128-bit helper call: vector operands and results travel as i128.
  auto helper = [&](IRBuilder<> &B, StringRef Name, ArrayRef<Value *> Args,
                    Type *Ret) {
    SmallVector<Value *, 4> Ints;
    SmallVector<Type *, 4> Tys;
    for (Value *A : Args) {
      Value *V = A->getType()->isVectorTy() ? B.CreateBitCast(A, I128) : A;
      Ints.push_back(V);
      Tys.push_back(V->getType());
    }
    Type *R = Ret->isVectorTy() ? I128 : Ret;
    FunctionCallee Fn = M.getOrInsertFunction(
        ("revenant.x86." + Name).str(), FunctionType::get(R, Tys, false));
    Value *Out = B.CreateCall(Fn, Ints);
    return Ret->isVectorTy() ? B.CreateBitCast(Out, Ret) : Out;
  };
  for (CallInst *Call : Calls) {
    IRBuilder<> B(Call);
    if (isa<InlineAsm>(Call->getCalledOperand())) {
      // eax..edx in, eax..edx out: the helper takes the leaf and subleaf
      // and packs the four registers, eax lowest. Each field read becomes
      // the matching piece; the emitters have no aggregate values, so the
      // struct is rebuilt only for any other use.
      Value *Regs = helper(B, "cpuid",
                           {Call->getArgOperand(0), Call->getArgOperand(2)},
                           I128);
      auto field = [&](IRBuilder<> &FB, unsigned K) {
        return FB.CreateTrunc(
            FB.CreateLShr(Regs, ConstantInt::get(I128, 32 * K)), I32);
      };
      for (User *U : make_early_inc_range(Call->users()))
        if (auto *EV = dyn_cast<ExtractValueInst>(U);
            EV && EV->getNumIndices() == 1) {
          IRBuilder<> FB(EV);
          EV->replaceAllUsesWith(field(FB, EV->getIndices()[0]));
          EV->eraseFromParent();
        }
      if (!Call->use_empty()) {
        Value *Struct = PoisonValue::get(Call->getType());
        for (unsigned K = 0; K < 4; ++K)
          Struct = B.CreateInsertValue(Struct, field(B, K), K);
        Call->replaceAllUsesWith(Struct);
      }
      Call->eraseFromParent();
      continue;
    }
    StringRef N = Call->getCalledFunction()->getName().drop_front(9);
    if (N == "int") {
      // `int N` raises its exception; the helper is that instruction.
      uint64_t Vector =
          cast<ConstantInt>(Call->getArgOperand(0))->getZExtValue() & 0xff;
      helper(B, ("int." + Twine(Vector)).str(), {}, Type::getVoidTy(C));
      Call->eraseFromParent();
      continue;
    }
    SmallVector<Value *, 4> Args(Call->args());
    Value *New;
    if (StringRef Lane = laneForm(N); !Lane.empty()) {
      // Each 128-bit lane of the 256-bit operands is one 128-bit operation.
      Type *Ret = Call->getType();
      auto *Half = FixedVectorType::get(
          cast<FixedVectorType>(Ret)->getElementType(),
          cast<FixedVectorType>(Ret)->getNumElements() / 2);
      auto halfOf = [&](Value *V, unsigned K) -> Value * {
        auto *VT = dyn_cast<FixedVectorType>(V->getType());
        if (!VT)
          return V;
        unsigned H = VT->getNumElements() / 2;
        SmallVector<int, 16> Mask;
        for (unsigned I = 0; I < H; ++I)
          Mask.push_back(K * H + I);
        return B.CreateShuffleVector(V, Mask);
      };
      Value *Halves[2];
      for (unsigned K = 0; K < 2; ++K) {
        SmallVector<Value *, 4> Part;
        for (Value *A : Args)
          Part.push_back(halfOf(A, K));
        Halves[K] = helper(B, Lane, Part, Half);
      }
      SmallVector<int, 16> Mask;
      for (unsigned I = 0; I < 2 * Half->getNumElements(); ++I)
        Mask.push_back(I);
      New = B.CreateShuffleVector(Halves[0], Halves[1], Mask);
    } else {
      New = helper(B, N, Args, Call->getType());
    }
    Call->replaceAllUsesWith(New);
    Call->eraseFromParent();
  }
}

void expandMemSetPatterns(Function &F) {
  SmallVector<MemSetPatternInst *, 4> Fills;
  for (Instruction &I : instructions(F))
    if (auto *P = dyn_cast<MemSetPatternInst>(&I))
      Fills.push_back(P);
  for (MemSetPatternInst *P : Fills) {
    expandMemSetPatternAsLoop(P);
    P->eraseFromParent();
  }
}

} // namespace revenant
