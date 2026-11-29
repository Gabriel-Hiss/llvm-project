//===- ExprMemory.cpp - memory expression lowering -------*- C++ -*-===//
//
// Loads, stores, GEP member/subscript shapes. Part of RevenantClangExpr.
//
//===----------------------------------------------------------------------===//

#include "ExprBuilderImpl.h"

#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/ExprCXX.h"
#include "clang/Basic/LangOptions.h"
#include "clang/Basic/TargetInfo.h"
#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/DebugProgramInstruction.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Operator.h"
#include "clang/AST/RecordLayout.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/raw_ostream.h"


namespace revenant::clangx {
using namespace clang;
using namespace llvm::dwarf;

// ---- memory: loads, stores, GEPs ------------------------------------------

static bool isOrderIndependentCompoundRHS(llvm::Value *Root) {
  llvm::SmallVector<llvm::Value *, 16> Worklist{Root};
  llvm::SmallPtrSet<llvm::Value *, 16> Visited;
  while (!Worklist.empty()) {
    llvm::Value *V = Worklist.pop_back_val();
    if (!Visited.insert(V).second)
      continue;
    auto *I = llvm::dyn_cast<llvm::Instruction>(V);
    if (!I)
      continue;
    if (llvm::isa<llvm::CallBase>(I))
      return false;
    if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(I)) {
      if (Load->isVolatile() || Load->isAtomic())
        return false;
    } else if (I->mayHaveSideEffects()) {
      return false;
    }
    for (llvm::Use &Operand : I->operands())
      Worklist.push_back(Operand.get());
  }
  return true;
}

Expr *ExprBuilderImpl::decayToPointer(Expr *E, QualType Pointee) {
  QualType T = E->getType();
  if (T->isArrayType()) {
    const clang::ArrayType *AT = clang::cast<clang::ArrayType>(T.getTypePtr());
    QualType P = AST->getPointerType(AT->getElementType());
    return makeImplicit(P, CK_ArrayToPointerDecay, E);
  }
  if (T->isFunctionType()) {
    QualType P = AST->getPointerType(T);
    return makeImplicit(P, CK_FunctionToPointerDecay, E);
  }
  if (!T->isPointerType())
    return makeCStyleCast(AST->getPointerType(Pointee),
                          CK_IntegralToPointer, E);
  QualType WantPtr = AST->getPointerType(Pointee);
  if (T != WantPtr)
    return makeCStyleCast(WantPtr, CK_BitCast, E);
  return E;
}

Expr *ExprBuilderImpl::derefPointer(Expr *Ptr, QualType Pointee) {
  // `*&x` is `x` when the access type is the variable's own type.
  if (auto *AddrOf = llvm::dyn_cast<clang::UnaryOperator>(Ptr);
      AddrOf && AddrOf->getOpcode() == UO_AddrOf &&
      AST->hasSameType(AddrOf->getSubExpr()->getType(), Pointee))
    return AddrOf->getSubExpr();
  Expr *P = decayToPointer(Ptr, Pointee);
  // A byte-array global read as i64 decays to `unsigned char *`: view it as a
  // pointer to the accessed type instead of reading one element.
  if (const auto *PT = P->getType()->getAs<clang::PointerType>())
    if (!Pointee->isVoidType() &&
        AST->getCanonicalType(PT->getPointeeType().getUnqualifiedType()) !=
            AST->getCanonicalType(Pointee.getUnqualifiedType()))
      P = makeCStyleCast(AST->getPointerType(Pointee), CK_BitCast, P);
  // Clang's printer does not parenthesize unary operands itself
  // (Sema normally inserts ParenExpr); wrap anything below postfix so
  // `*(p + k)` does not print as `*p + k`.
  Expr *Op = parenIfNeeded(P, Prec::Unary);
  clang::UnaryOperator *D = UnaryOperator::Create(
      *AST, Op, UO_Deref, Pointee, VK_LValue, OK_Ordinary, SourceLocation(),
      false, FPOptionsOverride());
  return D;
}

const llvm::DICompositeType *
ExprBuilderImpl::compositeBehindPointer(const llvm::DIType *DI) {
  while (DI) {
    if (auto *CT = llvm::dyn_cast<llvm::DICompositeType>(DI))
      return CT;
    if (auto *DD = llvm::dyn_cast<llvm::DIDerivedType>(DI)) {
      unsigned Tag = DD->getTag();
      if (Tag == llvm::dwarf::DW_TAG_pointer_type ||
          Tag == llvm::dwarf::DW_TAG_reference_type ||
          Tag == llvm::dwarf::DW_TAG_rvalue_reference_type ||
          Tag == llvm::dwarf::DW_TAG_typedef ||
          Tag == llvm::dwarf::DW_TAG_const_type ||
          Tag == llvm::dwarf::DW_TAG_volatile_type) {
        DI = DD->getBaseType();
        continue;
      }
    }
    break;
  }
  return nullptr;
}

FieldDecl *ExprBuilderImpl::fieldAtOffset(RecordDecl *Rec, uint64_t BitOff) {
  if (!Rec)
    return nullptr;
  Rec = Rec->getDefinitionOrSelf();
  // Records under construction (no definition yet, e.g. while Core is
  // still declaring fields) have no layout; getASTRecordLayout asserts
  // on them, so bail out and let the caller use the byte-offset path.
  if (!Rec || !Rec->getDefinitionOrSelf() || !Rec->isCompleteDefinition())
    return nullptr;
  const ASTRecordLayout &Layout = AST->getASTRecordLayout(Rec);
  for (FieldDecl *FD : Rec->fields()) {
    if (Layout.getFieldOffset(FD->getFieldIndex()) == BitOff)
      return FD;
  }
  return nullptr;
}

Expr *ExprBuilderImpl::buildLoadValue(llvm::LoadInst &I, ExprScope &Scope) {
  Expr *Ptr = value(I.getPointerOperand(), Scope);
  // A scalar alloca's value is `&x`; a load through it reads `x`.
  if (auto *AddrOf = llvm::dyn_cast<clang::UnaryOperator>(Ptr);
      AddrOf && AddrOf->getOpcode() == UO_AddrOf &&
      llvm::isa<llvm::AllocaInst>(I.getPointerOperand()))
    Ptr = AddrOf->getSubExpr();
  QualType Pointee = Types.typeOf(I.getType(), debugTypeOf(&I));
  // A recovered type of another width (`int` for an i64 copy) would read
  // the wrong number of bytes: the IR width decides.
  if (I.getType()->isIntegerTy() && Pointee->isIntegerType() &&
      !Pointee->isBooleanType() &&
      AST->getTypeSize(Pointee) != I.getType()->getIntegerBitWidth())
    Pointee = Types.typeOf(I.getType(), nullptr);
  // `this`-relative or struct GEP pointers already build clang::MemberExpr /
  // subscript shapes via buildGEPValue; a load through them is just the
  // lvalue itself (implicit lvalue-to-rvalue on use). The same holds for
  // a bound alloca/global VarDecl of non-pointer type: the DeclRef names
  // the variable, not its address.
  if (llvm::isa<clang::ArraySubscriptExpr>(Ptr) ||
      llvm::isa<clang::MemberExpr>(Ptr) ||
      isStoredVar(I.getPointerOperand(), Ptr)) {
    QualType UseType = Pointee;
    // In opaque-pointer IR, the load does not retain the declared pointee
    // type. Prefer the bound variable/member type when it is more specific.
    if (Pointee->isPointerType() && Ptr->getType()->isPointerType()) {
      auto *PT = Ptr->getType()->getAs<clang::PointerType>();
      if (PT && !PT->getPointeeType()->isVoidType())
        UseType = Ptr->getType();
    }
    // The variable's own type is what the printed name reads; an integer
    // load typed otherwise (an `unsigned char` load of a `signed char`
    // local) converts explicitly, or a later widening would sign-extend
    // where the IR zero-extends.
    QualType VarType = Ptr->getType();
    if (UseType->isIntegerType() && VarType->isIntegerType() &&
        !AST->hasSameType(UseType, VarType)) {
      Expr *Read = makeImplicit(VarType, CK_LValueToRValue, Ptr);
      return ensureTemp(&I, Scope,
                        makeCStyleCast(UseType, CK_IntegralCast, Read));
    }
    Expr *Use = makeImplicit(UseType, CK_LValueToRValue, Ptr);
    return ensureTemp(&I, Scope, Use);
  }
  Expr *D = derefPointer(Ptr, Pointee);
  Expr *Use = makeImplicit(Pointee, CK_LValueToRValue, D);
  return ensureTemp(&I, Scope, Use);
}

Stmt *ExprBuilderImpl::buildStore(llvm::StoreInst &I, ExprScope &Scope) {
  Expr *Ptr = value(I.getPointerOperand(), Scope);
  if (auto *AddrOf = llvm::dyn_cast<clang::UnaryOperator>(Ptr);
      AddrOf && AddrOf->getOpcode() == UO_AddrOf &&
      llvm::isa<llvm::AllocaInst>(I.getPointerOperand()))
    Ptr = AddrOf->getSubExpr();
  QualType Pointee = Types.typeOf(I.getValueOperand()->getType(),
                                  debugTypeOf(I.getValueOperand()));
  if (I.getValueOperand()->getType()->isIntegerTy() &&
      Pointee->isIntegerType() && !Pointee->isBooleanType() &&
      AST->getTypeSize(Pointee) !=
          I.getValueOperand()->getType()->getIntegerBitWidth())
    Pointee = Types.typeOf(I.getValueOperand()->getType(), nullptr);
  Expr *Dst;
  if (llvm::isa<clang::ArraySubscriptExpr>(Ptr) ||
      llvm::isa<clang::MemberExpr>(Ptr) ||
      isStoredVar(I.getPointerOperand(), Ptr))
    Dst = Ptr;
  else
    Dst = derefPointer(Ptr, Pointee);
  QualType DestType = Dst->getType();

  auto *Update = llvm::dyn_cast<llvm::BinaryOperator>(I.getValueOperand());
  llvm::Value *UpdateRHS = Update ? Update->getOperand(1) : nullptr;
  auto *OldValue =
      Update ? llvm::dyn_cast<llvm::LoadInst>(Update->getOperand(0)) : nullptr;
  bool IsCommutativeInt = Update && Update->getType()->isIntegerTy() &&
                          (Update->getOpcode() == llvm::Instruction::Add ||
                           Update->getOpcode() == llvm::Instruction::Mul ||
                           Update->getOpcode() == llvm::Instruction::And ||
                           Update->getOpcode() == llvm::Instruction::Or ||
                           Update->getOpcode() == llvm::Instruction::Xor);
  if ((!OldValue ||
       OldValue->getPointerOperand() != I.getPointerOperand()) &&
      IsCommutativeInt) {
    OldValue = llvm::dyn_cast<llvm::LoadInst>(Update->getOperand(1));
    if (OldValue &&
        OldValue->getPointerOperand() == I.getPointerOperand())
      UpdateRHS = Update->getOperand(0);
  }
  BinaryOperatorKind CompoundOp = BO_Assign;
  bool SameDestinationType = AST->hasSameType(DestType, Pointee);
  if (!SameDestinationType && DestType->isIntegerType() &&
      Pointee->isIntegerType())
    SameDestinationType =
        AST->getTypeSize(DestType) == AST->getTypeSize(Pointee) &&
        DestType->isSignedIntegerType() == Pointee->isSignedIntegerType();
  bool CanCompound =
      OldValue && OldValue->getPointerOperand() == I.getPointerOperand() &&
      !OldValue->isVolatile() && !OldValue->isAtomic() && !I.isVolatile() &&
      !I.isAtomic() && !I.getValueOperand()->getType()->isAggregateType() &&
      !I.getValueOperand()->getType()->isVectorTy() &&
      Update->getOperand(0)->getType() == I.getValueOperand()->getType() &&
      Update->getOperand(1)->getType() == I.getValueOperand()->getType() &&
      SameDestinationType && !Dst->HasSideEffects(*AST) &&
      // A wide record has no compound operators: `x = helper(x, y)`.
      !isWideIntRecord(DestType) &&
      isOrderIndependentCompoundRHS(UpdateRHS);
  if (CanCompound) {
    switch (Update->getOpcode()) {
    case llvm::Instruction::Add:
    case llvm::Instruction::FAdd:
      CompoundOp = BO_AddAssign;
      break;
    case llvm::Instruction::Sub:
    case llvm::Instruction::FSub:
      CompoundOp = BO_SubAssign;
      break;
    case llvm::Instruction::Mul:
    case llvm::Instruction::FMul:
      CompoundOp = BO_MulAssign;
      break;
    case llvm::Instruction::SDiv:
      if (!DestType->isSignedIntegerType()) {
        CanCompound = false;
        break;
      }
      CompoundOp = BO_DivAssign;
      break;
    case llvm::Instruction::UDiv:
      if (!DestType->isUnsignedIntegerType()) {
        CanCompound = false;
        break;
      }
      CompoundOp = BO_DivAssign;
      break;
    case llvm::Instruction::FDiv:
      CompoundOp = BO_DivAssign;
      break;
    case llvm::Instruction::SRem:
      if (!DestType->isSignedIntegerType()) {
        CanCompound = false;
        break;
      }
      CompoundOp = BO_RemAssign;
      break;
    case llvm::Instruction::URem:
      if (!DestType->isUnsignedIntegerType()) {
        CanCompound = false;
        break;
      }
      CompoundOp = BO_RemAssign;
      break;
    case llvm::Instruction::And:
      CompoundOp = BO_AndAssign;
      break;
    case llvm::Instruction::Or:
      CompoundOp = BO_OrAssign;
      break;
    case llvm::Instruction::Xor:
      CompoundOp = BO_XorAssign;
      break;
    case llvm::Instruction::Shl:
      CompoundOp = BO_ShlAssign;
      break;
    case llvm::Instruction::LShr:
      if (!DestType->isUnsignedIntegerType()) {
        CanCompound = false;
        break;
      }
      CompoundOp = BO_ShrAssign;
      break;
    case llvm::Instruction::AShr:
      if (!DestType->isSignedIntegerType()) {
        CanCompound = false;
        break;
      }
      CompoundOp = BO_ShrAssign;
      break;
    default:
      CanCompound = false;
      break;
    }
  }
  if (CanCompound) {
    // A step of one spells as `++`/`--`, and a negative step spells as the
    // opposite compound assignment: `i + -2` is `i -= 2`.
    if (DestType->isIntegerType())
      if (auto *CI = llvm::dyn_cast<llvm::ConstantInt>(UpdateRHS)) {
        const llvm::APInt &Amount = CI->getValue();
        bool IsAdd = Update->getOpcode() == llvm::Instruction::Add;
        bool IsSub = Update->getOpcode() == llvm::Instruction::Sub;
        if ((IsAdd && Amount.isOne()) ||
            (IsSub && Amount.isOne()) ||
            (IsAdd && Amount.isAllOnes()) ||
            (IsSub && Amount.isAllOnes())) {
          bool Increment = (IsAdd && Amount.isOne()) ||
                           (IsSub && Amount.isAllOnes());
          return UnaryOperator::Create(
              *AST, Dst, Increment ? UO_PreInc : UO_PreDec, DestType,
              Ctx.isCPlusPlus() ? VK_LValue : VK_PRValue, OK_Ordinary,
              SourceLocation(), false, FPOptionsOverride());
        }
        if (IsAdd && Amount.isNegative()) {
          CompoundOp = BO_SubAssign;
          UpdateRHS = llvm::ConstantInt::get(UpdateRHS->getType(), -Amount);
        } else if (IsSub && Amount.isNegative()) {
          CompoundOp = BO_AddAssign;
          UpdateRHS = llvm::ConstantInt::get(UpdateRHS->getType(), -Amount);
        }
      }
    Expr *RHS = value(UpdateRHS, Scope);
    return clang::CompoundAssignOperator::Create(
        *AST, Dst, RHS, CompoundOp, DestType, VK_PRValue, OK_Ordinary,
        SourceLocation(), FPOptionsOverride(), DestType, DestType);
  }

  Expr *Val = value(I.getValueOperand(), Scope);
  if (Val->getType() != DestType && !DestType.isNull()) {
    // A wide destination has no cast rule of its own.
    if (isWideIntRecord(DestType) || isWideIntRecord(Val->getType()))
      return makeWideStore(*AST, Dst, Val);
    if (Val->getType()->isIntegerType() && DestType->isIntegerType())
      Val = makeCStyleCast(DestType, CK_IntegralCast, Val);
    else if (Val->getType()->isPointerType() && DestType->isPointerType())
      Val = makeCStyleCast(DestType, CK_BitCast, Val);
    else if (Val->getType()->isFloatingType() &&
             DestType->isFloatingType())
      Val = makeCStyleCast(DestType, CK_FloatingCast, Val);
    else if (Val->getType()->isIntegerType() && DestType->isPointerType())
      Val = makeCStyleCast(DestType, CK_IntegralToPointer, Val);
    else if (Val->getType()->isPointerType() && DestType->isIntegerType())
      Val = makeCStyleCast(DestType, CK_PointerToIntegral, Val);
  }
  return BinaryOperator::Create(*AST, Dst, Val, BO_Assign, Dst->getType(),
                                VK_PRValue, OK_Ordinary, SourceLocation(),
                                FPOptionsOverride());
}

/// A GEP index is a signed byte or element count. Clang lowers `p + u` and
/// `p[u]` with an unsigned `u` to `getelementptr inbounds nuw`, so an
/// offset printed as `18446744073709551615ULL` (a lifted -1) becomes
/// poison: print it signed.
Expr *ExprBuilderImpl::signedIndex(Expr *E) {
  QualType T = E->getType();
  if (!T->isIntegerType() || T->isSignedIntegerType() || T->isBooleanType() ||
      isWideIntRecord(T))
    return E;
  QualType S = AST->getTypeSize(T) <= 32 ? AST->IntTy : AST->LongLongTy;
  if (auto *Lit = dyn_cast<IntegerLiteral>(E->IgnoreParenImpCasts())) {
    llvm::APInt V = Lit->getValue().zextOrTrunc(AST->getTypeSize(S));
    if (!V.isMinSignedValue())
      return IntegerLiteral::Create(*AST, V, S, SourceLocation());
  }
  return makeCStyleCast(S, CK_IntegralCast, parenIfNeeded(E, Prec::Unary));
}

Expr *ExprBuilderImpl::buildGEPValue(llvm::GetElementPtrInst &I, ExprScope &Scope) {
  llvm::SmallVector<llvm::Value *, 4> Idxs(I.indices());
  llvm::Type *ElemTy = I.getSourceElementType();
  if (Idxs.size() == 1 && I.hasOneUse() &&
      !ElemTy->isAggregateType() && !ElemTy->isVectorTy()) {
    llvm::Value *Use = *I.user_begin();
    llvm::LoadInst *Load = nullptr;
    llvm::StoreInst *Store = nullptr;
    if (auto *L = llvm::dyn_cast<llvm::LoadInst>(Use))
      if (L->getPointerOperand() == &I)
        Load = L;
    if (auto *S = llvm::dyn_cast<llvm::StoreInst>(Use))
      if (S->getPointerOperand() == &I)
        Store = S;
    auto *IndexConstant = llvm::dyn_cast<llvm::ConstantInt>(Idxs[0]);
    if ((Load || Store) && !(IndexConstant && IndexConstant->isZero())) {
      QualType AccessType =
          Load ? Types.typeOf(Load->getType(), debugTypeOf(Load))
               : Types.typeOf(Store->getValueOperand()->getType(),
                              debugTypeOf(Store->getValueOperand()));
      if (!AccessType.isNull() && !AccessType->isVoidType() &&
          !AccessType->isAggregateType() && !AccessType->isVectorType()) {
        unsigned long long ElementSize =
            CurF->getParent()->getDataLayout().getTypeAllocSize(ElemTy);
        unsigned long long AccessSize =
            AST->getTypeSize(AccessType) / AST->getCharWidth();
        if (ElementSize == AccessSize) {
          Expr *Base = value(I.getPointerOperand(), Scope);
          Expr *TypedBase = decayToPointer(Base, AccessType);
          QualType WantPointer = AST->getPointerType(AccessType);
          if (!AST->hasSameType(TypedBase->getType(), WantPointer))
            TypedBase = makeCStyleCast(WantPointer, CK_BitCast, TypedBase);
          Expr *Index = signedIndex(value(Idxs[0], Scope));
          return new (*AST) clang::ArraySubscriptExpr(
              parenIfNeeded(TypedBase, Prec::Postfix),
              parenIfNeeded(Index, Prec::Ternary), AccessType, VK_LValue,
              OK_Ordinary, SourceLocation());
        }
      }
    }
  }
  return buildGEPFrom(value(I.getPointerOperand(), Scope),
                      I.getSourceElementType(), I.getPointerOperand(), Idxs,
                      Scope);
}

Expr *ExprBuilderImpl::buildGEPFrom(Expr *Base, llvm::Type *SrcElem, llvm::Value *PtrOp,
                                    llvm::ArrayRef<llvm::Value *> Idxs,
                                    ExprScope &Scope) {
  llvm::Type *SrcElemTy = SrcElem;
  const llvm::DataLayout &DL = CurF->getParent()->getDataLayout();

  // DI composite behind the base pointer, for member naming.
  const llvm::DICompositeType *RecDI = compositeBehindPointer(debugTypeOf(PtrOp));
  RecordDecl *Rec = nullptr;
  if (RecDI)
    Rec = Types.recordFor(RecDI);

  // A base that is a constant integer turned into a pointer (`vector<bool>`
  // index math folded by LLVM into `gep (inttoptr 0xE000000000000000), ...`)
  // relies on 64-bit wraparound. C pointer arithmetic that leaves an object
  // is undefined and clang lowers it to `getelementptr inbounds`, so it
  // adds in unsigned integers instead.
  bool IntegerBase = false;
  {
    const llvm::Value *U = llvm::getUnderlyingObject(PtrOp, 0);
    if (auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(U))
      IntegerBase = CE->getOpcode() == llvm::Instruction::IntToPtr;
    else if (auto *ITP = llvm::dyn_cast<llvm::IntToPtrInst>(U))
      IntegerBase = llvm::isa<llvm::Constant>(ITP->getOperand(0));
  }
  auto addBytes = [&](Expr *B, Expr *Off) -> Expr * {
    QualType BytePtr = AST->getPointerType(AST->UnsignedCharTy);
    if (!IntegerBase)
      return BinaryOperator::Create(*AST, B, parenIfNeeded(Off, Prec::Add),
                                    BO_Add, BytePtr, VK_PRValue, OK_Ordinary,
                                    SourceLocation(), FPOptionsOverride());
    QualType U64 = AST->UnsignedLongLongTy;
    Expr *L = makeCStyleCast(U64, CK_PointerToIntegral, B);
    Expr *R = makeCStyleCast(U64, CK_IntegralCast, parenIfNeeded(Off, Prec::Unary));
    Expr *Sum = BinaryOperator::Create(*AST, L, R, BO_Add, U64, VK_PRValue,
                                       OK_Ordinary, SourceLocation(),
                                       FPOptionsOverride());
    return makeCStyleCast(BytePtr, CK_IntegralToPointer,
                          new (*AST) ParenExpr(SourceLocation(),
                                               SourceLocation(), Sum));
  };

  // Walk indices: first index steps over the source element (folded for
  // inbounds pointer arithmetic), struct indices pick fields, array
  // indices subscript.
  bool First = true;
  Expr *Cur = Base;
  llvm::Type *CurTy = SrcElemTy;
  for (llvm::Value *Idx : Idxs) {
    if (First) {
      First = false;
      // Index 0 into the element type is the identity; anything else is
      // pointer arithmetic over whole elements.
      if (auto *CI = llvm::dyn_cast<llvm::ConstantInt>(Idx)) {
        if (CI->isZero())
          continue;
        uint64_t ElemSize = DL.getTypeAllocSize(CurTy);
        Expr *Off;
        if (ElemSize == 1) {
          Off = signedIndex(value(Idx, Scope));
        } else {
          Expr *N = signedIndex(value(Idx, Scope));
          Expr *Sz = IntegerLiteral::Create(*AST, llvm::APInt(64, ElemSize),
                                            AST->LongLongTy,
                                            SourceLocation());
          Off = BinaryOperator::Create(
              *AST, parenIfNeeded(N, Prec::Mul), Sz, BO_Mul,
              AST->LongLongTy, VK_PRValue, OK_Ordinary,
              SourceLocation(), FPOptionsOverride());
        }
        QualType BytePtr = AST->getPointerType(AST->UnsignedCharTy);
        Expr *B = decayToPointer(Cur, AST->UnsignedCharTy);
        if (B->getType() != BytePtr)
          B = makeCStyleCast(BytePtr, CK_BitCast, B);
        Cur = addBytes(B, Off);
        continue;
      }
      // Dynamic first index: p + i (elements). Scale folded like above.
      uint64_t ElemSize = DL.getTypeAllocSize(CurTy);
      Expr *N = signedIndex(value(Idx, Scope));
      if (ElemSize != 1) {
        Expr *Sz = IntegerLiteral::Create(*AST, llvm::APInt(64, ElemSize),
                                          AST->LongLongTy,
                                          SourceLocation());
        N = BinaryOperator::Create(*AST, parenIfNeeded(N, Prec::Mul), Sz,
                                   BO_Mul, AST->LongLongTy,
                                   VK_PRValue, OK_Ordinary, SourceLocation(),
                                   FPOptionsOverride());
      }
      QualType BytePtr = AST->getPointerType(AST->UnsignedCharTy);
      Expr *B = decayToPointer(Cur, AST->UnsignedCharTy);
      if (B->getType() != BytePtr)
        B = makeCStyleCast(BytePtr, CK_BitCast, B);
      Cur = addBytes(B, N);
      continue;
    }
    if (auto *ST = llvm::dyn_cast<llvm::StructType>(CurTy)) {
      unsigned FieldNo = (unsigned)llvm::cast<llvm::ConstantInt>(Idx)->getZExtValue();
      // Member access when DI knows the field: `base->field`.
      const llvm::DIType *FieldDI = nullptr;
      uint64_t BitOff = 0;
      if (RecDI) {
        llvm::DINodeArray Elems = RecDI->getElements();
        unsigned Seen = 0;
        for (llvm::DINode *N : Elems) {
          auto *M = llvm::dyn_cast<llvm::DIDerivedType>(N);
          if (!M || M->getTag() != llvm::dwarf::DW_TAG_member)
            continue;
          if (Seen++ == FieldNo) {
            FieldDI = M->getBaseType();
            BitOff = M->getOffsetInBits();
            break;
          }
        }
      } else {
        // No DI: byte offset from the LLVM layout.
        const llvm::StructLayout *SL = DL.getStructLayout(ST);
        BitOff = SL->getElementOffsetInBits(FieldNo);
      }
      FieldDecl *FD = Rec ? fieldAtOffset(Rec, BitOff) : nullptr;
      QualType ElemQT = Types.typeOf(ST->getElementType(FieldNo), FieldDI);
      if (FD) {
        // Arrow when Cur is a pointer, dot when already dereferenced.
        bool IsArrow = Cur->getType()->isPointerType();
        clang::MemberExpr *M = MemberExpr::CreateImplicit(
            *AST, parenIfNeeded(Cur, Prec::Postfix), IsArrow, FD, ElemQT,
            VK_LValue, OK_Ordinary);
        Cur = M;
      } else {
        // Unknown field: `base->field<N>` via a byte-offset pointer.
        uint64_t ByteOff = BitOff / 8;
        QualType BytePtr = AST->getPointerType(AST->UnsignedCharTy);
        Expr *B = decayToPointer(Cur, AST->UnsignedCharTy);
        if (B->getType() != BytePtr)
          B = makeCStyleCast(BytePtr, CK_BitCast, B);
        Expr *O = IntegerLiteral::Create(*AST, llvm::APInt(64, ByteOff),
                                         AST->UnsignedLongLongTy,
                                         SourceLocation());
        Expr *P = BinaryOperator::Create(
            *AST, B, O, BO_Add, BytePtr, VK_PRValue, OK_Ordinary,
            SourceLocation(), FPOptionsOverride());
        Cur = derefPointer(P, ElemQT);
      }
      CurTy = ST->getElementType(FieldNo);
      // The field's own composite becomes the record for deeper indices.
      if (FieldDI) {
        if (const llvm::DICompositeType *Sub = compositeBehindPointer(FieldDI)) {
          RecDI = Sub;
          Rec = Types.recordFor(RecDI);
        } else {
          Rec = nullptr;
        }
      }
      continue;
    }
    if (CurTy->isArrayTy() || CurTy->isVectorTy() || CurTy->isPointerTy()) {
      // Array subscript. The base must be an lvalue array/pointer;
      // pointer-arithmetic temporaries decay first.
      Expr *Index = signedIndex(value(Idx, Scope));
      llvm::Type *ElemTy = nullptr;
      if (CurTy->isArrayTy())
        ElemTy = CurTy->getArrayElementType();
      else if (CurTy->isVectorTy())
        ElemTy = llvm::cast<llvm::VectorType>(CurTy)->getElementType();
      else
        ElemTy = SrcElemTy; // opaque pointer: element type is the source
      QualType ElemQT =
          Types.typeOf(ElemTy, RecDI ? nullptr : debugTypeOf(PtrOp));
      Expr *B = Cur;
      if (!B->getType()->isArrayType() && !B->getType()->isPointerType())
        B = decayToPointer(B, ElemQT);
      // clang::ArraySubscriptExpr requires (pointer-or-vector, integer) order
      // with the value kinds Clang expects.
      if (B->getType()->isVectorType()) {
        // Vector element access shares the spelling.
      }
      clang::ArraySubscriptExpr *Sub = new (*AST) clang::ArraySubscriptExpr(
          parenIfNeeded(B, Prec::Postfix), parenIfNeeded(Index, Prec::Ternary),
          ElemQT, VK_LValue, OK_Ordinary, SourceLocation());
      Cur = Sub;
      CurTy = ElemTy;
      Rec = nullptr;
      continue;
    }
    // Scalar step (should not happen for well-formed GEPs): treat as
    // pointer arithmetic.
    Expr *Index = signedIndex(value(Idx, Scope));
    QualType P = Cur->getType();
    if (!P->isPointerType())
      P = AST->getPointerType(AST->UnsignedCharTy);
    Cur = BinaryOperator::Create(*AST, Cur, parenIfNeeded(Index, Prec::Add),
                                 BO_Add, P, VK_PRValue, OK_Ordinary,
                                 SourceLocation(), FPOptionsOverride());
  }
  if (Cur == Base)
    return Base;
  return Cur;
}

} // namespace revenant::clangx
