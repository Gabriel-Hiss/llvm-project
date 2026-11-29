//===- TranslationUnit.cpp - IR module -> clang::ASTContext -----*- C++ -*-===//
//
// Host: stands up a bare clang::ASTContext for the module's triple and
// `revenant.lang`, declares globals/imports/functions with DI-backed names
// and types, attaches bodies via StmtBuilder/ExprBuilder, prints the TU.
//
//===----------------------------------------------------------------------===//

#include "revenant/Clang/ClangFrontend.h"
#include "revenant/Clang/ExprBuilder.h"
#include "revenant/Clang/FrontendContext.h"
#include "revenant/Clang/StmtBuilder.h"
#include "revenant/Clang/TypeBuilder.h"
#include "revenant/Clang/WideIntModel.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Attr.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/Stmt.h"
#include "clang/AST/Type.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/FileManager.h"
#include "clang/Basic/FileSystemOptions.h"
#include "clang/Basic/IdentifierTable.h"
#include "clang/Basic/LangOptions.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/Basic/TargetOptions.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DebugInfo.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/GlobalAlias.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/FormatVariadic.h"
#include <unordered_set>


using llvm::APInt;
using llvm::ArrayRef;
using llvm::DenseMap;
using llvm::SmallVector;
using llvm::StringRef;
using llvm::Twine;

namespace revenant::clangx {

namespace c = clang;

TranslationUnit::~TranslationUnit() = default;
SourceLang langFor(const llvm::Module &M, const ClangFrontendOptions &Opts) {
  if (!Opts.Lang.empty())
    return (Opts.Lang == "cpp" || Opts.Lang == "c++" || Opts.Lang == "cxx")
               ? SourceLang::CPlusPlus
               : SourceLang::C;
  return moduleLang(M);
}

llvm::Expected<std::unique_ptr<TranslationUnit>>
createASTContext(llvm::Module &M, const ClangFrontendOptions &Opts) {
  SourceLang Lang = langFor(M, Opts);
  auto T = std::make_unique<TranslationUnit>();
  T->LangOpts = std::make_unique<c::LangOptions>();
  c::LangOptions &LO = *T->LangOpts;
  LO.CPlusPlus = Lang == SourceLang::CPlusPlus;
  LO.CPlusPlus11 = LO.CPlusPlus14 = LO.CPlusPlus17 = LO.CPlusPlus;
  LO.Bool = true;
  // The emitted text must also compile with GCC/Clang, not just MSVC.
  LO.MicrosoftExt = LO.MSVCCompat = false;
  LO.DeclSpecKeyword = true;
  LO.WChar = true;

  llvm::IntrusiveRefCntPtr<c::DiagnosticIDs> DiagIDs(new c::DiagnosticIDs);
  T->DiagOpts = std::make_unique<c::DiagnosticOptions>();
  T->Diags = std::make_unique<c::DiagnosticsEngine>(
      DiagIDs, *T->DiagOpts, new c::IgnoringDiagConsumer());
  c::FileSystemOptions FSO;
  T->Files = std::make_unique<c::FileManager>(FSO, nullptr);
  T->Sources = std::make_unique<c::SourceManager>(*T->Diags, *T->Files,
                                                  /*UserFilesAreVolatile=*/
                                                  false);

  auto TargetOpts = std::make_shared<c::TargetOptions>();
  std::string TripleStr = M.getTargetTriple().str();
  if (TripleStr.empty())
    TripleStr = "x86_64-pc-windows-msvc";
  TargetOpts->Triple = TripleStr;
  T->Target.reset(c::TargetInfo::CreateTargetInfo(*T->Diags, *TargetOpts));

  T->Idents = std::make_unique<c::IdentifierTable>(LO);
  T->Selectors = std::make_unique<c::SelectorTable>();
  T->Builtins = std::make_unique<c::Builtin::Context>();
  T->AST = std::make_unique<c::ASTContext>(
      LO, *T->Sources, *T->Idents, *T->Selectors, *T->Builtins, c::TU_Complete);
  if (T->Target)
    T->AST->InitBuiltinTypes(*T->Target);
  T->Builtins->initializeBuiltins(*T->Idents, LO);
  T->TU = T->AST->getTranslationUnitDecl();
  T->FCtx = std::make_unique<FrontendContext>(*T->AST, M, Lang);
  return std::move(T);
}

/// A DILocalVariable bound to `AI` via debug declare records, if any.
static const llvm::DILocalVariable *dbgVarFor(llvm::AllocaInst &AI) {
  for (auto *DVR : llvm::findDVRDeclares(&AI))
    if (auto *V = DVR->getVariable())
      return V;
  return nullptr;
}


/// Use a recovered array DI type only when its extent and element storage
/// shape agree with the LLVM alloca. A wrong element stride changes every
/// GEP-based access, even when total byte size happens to match.
static bool arrayDIShapeMatches(c::ASTContext &AST,
                                const llvm::DataLayout &DL,
                                llvm::Type *IRTy, c::QualType DIQT) {
  auto *IRArray = llvm::dyn_cast<llvm::ArrayType>(IRTy);
  auto *DIArray =
      llvm::dyn_cast<c::ConstantArrayType>(DIQT.getTypePtr());
  if (!IRArray || !DIArray ||
      DIArray->getSize().getZExtValue() != IRArray->getNumElements())
    return false;

  llvm::Type *IRElem = IRArray->getElementType();
  c::QualType DIElem = DIArray->getElementType();
  bool SameCategory =
      (IRElem->isIntegerTy() && DIElem->isIntegerType()) ||
      (IRElem->isFloatingPointTy() && DIElem->isFloatingType()) ||
      (IRElem->isPointerTy() && DIElem->isPointerType()) ||
      (IRElem->isStructTy() && DIElem->isRecordType()) ||
      (IRElem->isArrayTy() && DIElem->isArrayType()) ||
      (IRElem->isVectorTy() && DIElem->isVectorType());
  if (!SameCategory)
    return false;

  llvm::TypeSize ElemBits = DL.getTypeStoreSizeInBits(IRElem);
  llvm::TypeSize ArrayBits = DL.getTypeAllocSizeInBits(IRArray);
  return !ElemBits.isScalable() && !ArrayBits.isScalable() &&
         AST.getTypeSize(DIElem) == ElemBits.getFixedValue() &&
         AST.getTypeSize(DIArray) == ArrayBits.getFixedValue();
}

static StringRef vtableClassName(StringRef Name) {
  if (!Name.starts_with("??_7"))
    return {};
  return Name.drop_front(4).split("@@").first;
}
namespace {
/// Builds the address constants of image data: `rv_image` words that hold
/// a pointer, and the aliases that name an offset inside it.
class AddressExprs {
public:
  AddressExprs(FrontendContext &FCtx, TypeBuilder &Types)
      : FCtx(FCtx), Types(Types), AST(FCtx.ast()),
        BytePtr(AST.getPointerType(AST.UnsignedCharTy)) {}

  /// `(unsigned char *)G + Off` for a GEP into a global, `&F` for a
  /// function. Null for any other constant.
  c::Expr *address(llvm::Constant *C) {
    C = C->stripPointerCasts();
    if (auto *F = llvm::dyn_cast<llvm::Function>(C)) {
      auto *FD = llvm::dyn_cast_or_null<c::FunctionDecl>(FCtx.lookupDecl(F));
      if (!FD)
        FD = FCtx.functionDecl(*F, Types);
      c::Expr *Ref = ref(FD);
      return c::UnaryOperator::Create(
          AST, Ref, c::UO_AddrOf, AST.getPointerType(FD->getType()),
          c::VK_PRValue, c::OK_Ordinary, L, false, c::FPOptionsOverride());
    }
    llvm::APInt Off(64, 0);
    llvm::Value *Base = C;
    if (auto *GEP = llvm::dyn_cast<llvm::GEPOperator>(C)) {
      if (!GEP->accumulateConstantOffset(FCtx.module().getDataLayout(), Off))
        return nullptr;
      Base = GEP->getPointerOperand()->stripPointerCasts();
    }
    auto *GV = llvm::dyn_cast<llvm::GlobalVariable>(Base);
    if (!GV)
      return nullptr;
    c::VarDecl *VD = FCtx.globalDecl(*GV, Types);
    c::Expr *Ptr = ref(VD);
    if (VD->getType()->isArrayType())
      Ptr = c::ImplicitCastExpr::Create(
          AST, AST.getDecayedType(VD->getType()), c::CK_ArrayToPointerDecay,
          Ptr, nullptr, c::VK_PRValue, c::FPOptionsOverride());
    Ptr = cast(BytePtr, c::CK_BitCast, Ptr);
    if (Off.isZero())
      return Ptr;
    c::Expr *Sum = c::BinaryOperator::Create(
        AST, Ptr, int64(Off.getZExtValue()), c::BO_Add, BytePtr,
        c::VK_PRValue, c::OK_Ordinary, L, c::FPOptionsOverride());
    return new (AST) c::ParenExpr(L, L, Sum);
  }

  /// One `rv_image` word: an integer literal or a pointer cast to it.
  c::Expr *word(llvm::Constant *C) {
    c::QualType U64 = AST.UnsignedLongLongTy;
    if (auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(C);
        CE && CE->getOpcode() == llvm::Instruction::PtrToInt)
      if (c::Expr *Ptr = address(CE->getOperand(0)))
        return cast(U64, c::CK_PointerToIntegral, Ptr);
    uint64_t V = 0;
    if (auto *CI = llvm::dyn_cast<llvm::ConstantInt>(C))
      V = CI->getZExtValue();
    return c::IntegerLiteral::Create(AST, APInt(64, V), U64, L);
  }

private:
  FrontendContext &FCtx;
  TypeBuilder &Types;
  c::ASTContext &AST;
  c::QualType BytePtr;
  c::SourceLocation L;

  c::Expr *ref(c::ValueDecl *D) {
    return c::DeclRefExpr::Create(AST, c::NestedNameSpecifierLoc(), L, D,
                                  false, L, D->getType(), c::VK_LValue);
  }
  c::Expr *cast(c::QualType T, c::CastKind K, c::Expr *E) {
    return c::CStyleCastExpr::Create(AST, T, c::VK_PRValue, K, E, nullptr,
                                     c::FPOptionsOverride(),
                                     AST.getTrivialTypeSourceInfo(T), L, L);
  }
  c::Expr *int64(uint64_t V) {
    return c::IntegerLiteral::Create(AST, APInt(64, V), AST.UnsignedLongLongTy,
                                     L);
  }
};

/// Index past the last element that is not a zero integer: C zero-fills
/// the rest of an array from a shorter initializer list.
unsigned initializedPrefix(llvm::ConstantAggregate *CA) {
  unsigned N = CA->getNumOperands();
  while (N) {
    auto *CI = llvm::dyn_cast<llvm::ConstantInt>(CA->getOperand(N - 1));
    if (!CI || !CI->isZero())
      break;
    --N;
  }
  return N;
}
} // namespace

/// Initializers that take the address of functions: built after every
/// function has its declaration, so a header-prototype library function
/// keeps its one declaration.
static void buildAddressInitializers(llvm::Module &M, FrontendContext &FCtx,
                                     TypeBuilder &Types) {
  c::ASTContext &AST = FCtx.ast();
  AddressExprs Addr(FCtx, Types);
  c::SourceLocation L;
  for (llvm::GlobalVariable &GV : M.globals()) {
    if (GV.isDeclaration())
      continue;
    auto *CA = llvm::dyn_cast<llvm::ConstantArray>(GV.getInitializer());
    if (!CA)
      continue;
    c::VarDecl *VD = FCtx.globalDecl(GV, Types);
    SmallVector<c::Expr *, 64> Elems;
    for (unsigned I = 0, E = initializedPrefix(CA); I != E; ++I)
      Elems.push_back(Addr.word(CA->getOperand(I)));
    c::Expr *ILE = new (AST) c::InitListExpr(AST, L, Elems, L);
    ILE->setType(VD->getType());
    VD->setInit(ILE);
    VD->setInitStyle(c::VarDecl::CInit);
  }
}

/// An alias names an address inside image data:
/// `unsigned char *const name = (unsigned char *)rv_image + off;`.
static void buildAliases(llvm::Module &M, FrontendContext &FCtx,
                         TypeBuilder &Types) {
  c::ASTContext &AST = FCtx.ast();
  AddressExprs Addr(FCtx, Types);
  c::QualType T = AST.getPointerType(AST.UnsignedCharTy).withConst();
  for (llvm::GlobalAlias &GA : M.aliases()) {
    c::Expr *Init = Addr.address(GA.getAliasee());
    if (!Init)
      continue;
    auto *VD = c::VarDecl::Create(AST, AST.getTranslationUnitDecl(),
                                  c::SourceLocation(), c::SourceLocation(),
                                  FCtx.ident(GA.getName()), T, nullptr,
                                  c::SC_None);
    VD->setInit(Init);
    VD->setInitStyle(c::VarDecl::CInit);
    AST.getTranslationUnitDecl()->addDecl(VD);
    FCtx.bindDecl(&GA, VD);
  }
}

static void buildGlobals(llvm::Module &M, FrontendContext &FCtx,
                         TypeBuilder &Types) {
  c::ASTContext &AST = FCtx.ast();
  for (llvm::GlobalVariable &GV : M.globals()) {
    StringRef Name = GV.getName();
    StringRef Class = vtableClassName(Name);
    if (!Class.empty())
      Types.addVTable(Class, &GV);
    c::VarDecl *VD = FCtx.globalDecl(GV, Types);
    if (GV.isDeclaration())
      continue;
    llvm::Constant *Init = GV.getInitializer();
    c::SourceLocation L;
    auto *CDS = llvm::dyn_cast_or_null<llvm::ConstantDataSequential>(Init);
    if (!CDS)
      continue;
    // A string literal carries an implicit NUL, so it only fits an array of
    // N bytes when its stored data leaves room for it (C++) or exactly fills
    // the array without it (C). Drop a redundant trailing NUL from the data
    // and otherwise fall back to a braced initializer.
    if (CDS->isString()) {
      StringRef S = CDS->getRawDataValues();
      const bool DropsNul = !S.empty() && S.back() == '\0';
      StringRef Lit = DropsNul ? S.drop_back() : S;
      const bool Fits = FCtx.isCPlusPlus()
                            ? Lit.size() + 1 <= CDS->getNumElements()
                            : Lit.size() <= CDS->getNumElements();
      if (Fits) {
        c::QualType ArrTy = AST.getConstantArrayType(
            AST.CharTy, APInt(64, CDS->getNumElements()), nullptr,
            c::ArraySizeModifier::Normal, 0);
        VD->setType(ArrTy);
        VD->setInit(c::StringLiteral::Create(
            AST, Lit, c::StringLiteralKind::Ordinary, false, ArrTy, L));
        VD->setInitStyle(c::VarDecl::CInit);
        continue;
      }
    }
    if (auto *CDA = llvm::dyn_cast<llvm::ConstantDataArray>(CDS)) {
      SmallVector<c::Expr *, 64> Elems;
      c::QualType ElemTy = Types.typeOf(CDA->getElementType(), nullptr);
      // A literal typed narrower than `int` prints with the Ui8/Ui16 numeric
      // literal suffix, which gcc and clang-cl do not understand
      // ("operator\"\"Ui8\"" not found). Spell the same value with the
      // promoted literal type; the InitListExpr and the global keep ElemTy.
      c::QualType LitTy = ElemTy;
      if (LitTy->isIntegerType() && AST.getIntWidth(LitTy) < 32)
        LitTy = AST.IntTy;
      // Trailing zeros are implicit: an image array is mostly zero-fill.
      unsigned N = CDA->getNumElements();
      while (N && CDA->getElementAsInteger(N - 1) == 0)
        --N;
      for (unsigned I = 0; I != N; ++I)
        Elems.push_back(c::IntegerLiteral::Create(
            AST, APInt(AST.getIntWidth(LitTy), CDA->getElementAsInteger(I)),
            LitTy, L));
      c::Expr *ILE = new (AST) c::InitListExpr(AST, L, Elems, L);
      ILE->setType(VD->getType());
      VD->setInit(ILE);
      VD->setInitStyle(c::VarDecl::CInit);
    }
  }
  buildAliases(M, FCtx, Types);
}


namespace {
/// Prototype shape for a CRT/SDK function name, spelled with the one-letter
/// types `crtPrim` maps to Clang types.
struct CrtShape {
  llvm::StringRef Name;
  char Ret;
  llvm::StringRef Params;
};

/// One entry per CRT/SDK function name the headers this translation unit
/// already includes declare (MSVC `<stdint.h>` reaches vcruntime.h and
/// corecrt.h). `V` void, `I` int, `u` unsigned int, `U` unsigned long long,
/// `W` const wchar_t *. Each shape is
/// checked against those headers: declaring the lifted guess instead
/// redefines the header's function and the recompile dies on C2371/C2556.
const CrtShape CrtShapes[] = {
    {"_invalid_parameter_noinfo", 'V', ""},
    {"__security_init_cookie", 'V', ""},
    {"_purecall", 'I', ""},
    {"__security_check_cookie", 'V', "U"},
    {"__report_gsfailure", 'V', ""},
    {"_amsg_exit", 'V', "I"},
    {"_invoke_watson", 'V', "WWWuU"},
};


} // namespace

std::optional<CrtPrototype> crtPrototypeFor(llvm::StringRef Name) {
  for (const CrtShape &Shape : CrtShapes) {
    if (Name != Shape.Name)
      continue;
    CrtPrototype Proto;
    Proto.Ret = Shape.Ret;
    for (char Kind : Shape.Params)
      Proto.Params.push_back(Kind);
    return Proto;
  }
  return std::nullopt;
}

/// The clang spelling for one of the CRT shapes. Hand-written rather than
/// routed through `Types.typeOf`, whose fallback for an unsigned-less integer
/// is `unsigned int`: the header declares `int _purecall(void)` and a signed
/// spelling that comes out unsigned still redefines it.
c::QualType crtClangType(char Kind, c::ASTContext &AST) {
  switch (Kind) {
  case 'V':
    return AST.VoidTy;
  case 'I':
    return AST.IntTy;
  case 'u':
    return AST.UnsignedIntTy;
  case 'U':
    return AST.UnsignedLongLongTy;
  case 'W':
    return AST.getPointerType(AST.getWCharType().withConst());
  }
  return AST.VoidTy;
}

/// Declaration for a library function whose name a CRT/SDK header already
/// declares, carrying the header's prototype instead of the lifted guess.
/// Nullptr when no override applies and the caller uses the lifted type.
static c::FunctionDecl *headerPrototypeDeclFor(llvm::Function &F,
                                               FrontendContext &FCtx) {
  if (!F.hasFnAttribute("revenant.lib") && !F.isDeclaration())
    return nullptr;
  // A declaration takes the header's prototype whatever its lifted arity:
  // calls whose shape differs go through a cast. A body keeps its own
  // parameters unless they already match.
  std::optional<CrtPrototype> Proto = crtPrototypeFor(F.getName());
  if (!Proto || (!F.isDeclaration() && Proto->Params.size() != F.arg_size()))
    return nullptr;
  c::ASTContext &AST = FCtx.ast();
  SmallVector<c::QualType, 4> ParamTypes;
  for (char Kind : Proto->Params)
    ParamTypes.push_back(crtClangType(Kind, AST));
  c::QualType FT = AST.getFunctionType(crtClangType(Proto->Ret, AST),
                                       ParamTypes,
                                       c::FunctionProtoType::ExtProtoInfo());
  auto *FD = c::FunctionDecl::Create(
      AST, AST.getTranslationUnitDecl(), c::SourceLocation(),
      c::SourceLocation(), c::DeclarationName(FCtx.ident(F.getName())), FT,
      nullptr, c::SC_Extern);
  // The printer walks the type's parameters and asks for their
  // declarations, so the declaration needs one per parameter.
  {
    SmallVector<c::ParmVarDecl *, 4> FDParams;
    for (unsigned I = 0, N = ParamTypes.size(); I != N; ++I)
      FDParams.push_back(c::ParmVarDecl::Create(
          AST, FD, c::SourceLocation(), c::SourceLocation(),
          FCtx.ident("a" + std::to_string(I + 1)), ParamTypes[I], nullptr,
          c::SC_None, nullptr));
    FD->setParams(FDParams);
  }
  AST.getTranslationUnitDecl()->addDecl(FD);
  FCtx.bindDecl(&F, FD);
  return FD;
}

/// The FunctionDecl for `F` plus its ParmVarDecls: the declaration half of
/// the emission, which every caller needs (bodies included).
/// `LibraryDeclaration` asks for the declaration-only shape: no body will
/// follow, so the storage class says the body comes from elsewhere at link
/// time and a CRT/SDK name takes its header's prototype.
static c::FunctionDecl *declareFunction(llvm::Function &F,
                                        FrontendContext &FCtx,
                                        TypeBuilder &Types,
                                        bool LibraryDeclaration) {
  c::ASTContext &AST = FCtx.ast();
  c::FunctionDecl *FD = LibraryDeclaration
                            ? headerPrototypeDeclFor(F, FCtx)
                            : nullptr;
  if (!FD) {
    FD = FCtx.functionDecl(F, Types);
    if (LibraryDeclaration && FD->getStorageClass() == c::SC_None)
      FD->setStorageClass(c::SC_Extern);
  }

  // The declaration carries its parameters already: the frontend creates
  // them with the declaration, so a callee the frontend met at its call
  // site first keeps the same declarations.
  return FD;
}

static void buildFunction(llvm::Function &F, FrontendContext &FCtx,
                          TypeBuilder &Types, StmtBuilder &Stmts,
                          ExprBuilder &Exprs) {
  c::FunctionDecl *FD = declareFunction(F, FCtx, Types,
                                        /*LibraryDeclaration=*/false);

  if (F.isDeclaration())
    return;
  c::ASTContext &AST = FCtx.ast();
  // Locals: one VarDecl per alloca, DI names/types when available.
  SmallVector<c::Stmt *, 16> LocalDecls;
  for (llvm::BasicBlock &BB : F)
    for (llvm::Instruction &I : BB)
      if (auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
        const llvm::DILocalVariable *V = dbgVarFor(*AI);
        const llvm::DIType *DI = V ? V->getType() : nullptr;
        c::QualType LT = Types.typeOf(AI->getAllocatedType(), DI);
        if (AI->getAllocatedType()->isArrayTy() &&
            !arrayDIShapeMatches(AST, F.getParent()->getDataLayout(),
                                 AI->getAllocatedType(), LT))
          LT = Types.typeOf(AI->getAllocatedType(), nullptr);
        // A debug type of another size would give the variable a storage
        // the IR does not have (an `int` for an 8-byte slot).
        if (DI && AI->getAllocatedType()->isSized() &&
            !LT->isIncompleteType() && !LT->isFunctionType() &&
            AST.getTypeSize(LT) !=
                F.getParent()->getDataLayout().getTypeAllocSizeInBits(
                    AI->getAllocatedType()))
          LT = Types.typeOf(AI->getAllocatedType(), nullptr);
        // An integer slot wider than any C type (`i256` for a ymm copy,
        // md4c's renderer struct) is a byte blob: smaller storage would
        // make every access past 8 bytes out of bounds.
        if (AI->getAllocatedType()->isIntegerTy() && !LT->isIncompleteType() &&
            AST.getTypeSize(LT) <
                F.getParent()->getDataLayout().getTypeAllocSizeInBits(
                    AI->getAllocatedType())) {
          uint64_t Bits = F.getParent()->getDataLayout().getTypeAllocSizeInBits(
              AI->getAllocatedType());
          LT = AST.getConstantArrayType(
              AST.UnsignedLongLongTy, llvm::APInt(64, (Bits + 63) / 64),
              nullptr, c::ArraySizeModifier::Normal, 0);
        }
        c::IdentifierInfo *II =
            FCtx.ident(V ? V->getName()
                         : (AI->getName().empty()
                                ? Twine("v_").concat(Twine((uintptr_t)AI)).str()
                                : AI->getName().str()));
        c::VarDecl *VD = c::VarDecl::Create(AST, FD, c::SourceLocation(),
                                            c::SourceLocation(), II, LT,
                                            nullptr, c::SC_None);
        // A buffer something external aligns to 16 (setjmp's jmp_buf) keeps
        // the IR's alignment: `__attribute__((aligned(16)))`.
        if (AI->getAlign().value() >= 16)
          VD->addAttr(c::AlignedAttr::Create(
              AST, /*IsAlignmentExpr=*/true,
              c::IntegerLiteral::Create(AST,
                                        llvm::APInt(32, AI->getAlign().value()),
                                        AST.IntTy, c::SourceLocation())));
        FCtx.bindDecl(AI, VD);
        LocalDecls.push_back(new (AST) c::DeclStmt(
            c::DeclGroupRef(VD), c::SourceLocation(), c::SourceLocation()));
      }

  ExprScope Scope;
  c::CompoundStmt *Body = Stmts.buildBody(F, FD, Exprs, Scope);
  SmallVector<llvm::Instruction *, 16> Temps(Scope.PendingTemps.begin(),
                                             Scope.PendingTemps.end());
  for (llvm::Instruction *I : Temps) {
    auto *VD = llvm::dyn_cast_or_null<c::VarDecl>(FCtx.lookupDecl(I));
    if (!VD)
      continue;
    LocalDecls.push_back(new (AST) c::DeclStmt(
        c::DeclGroupRef(VD), c::SourceLocation(), c::SourceLocation()));
  }
  if (!LocalDecls.empty()) {
    SmallVector<c::Stmt *, 32> WithLocals(LocalDecls.begin(), LocalDecls.end());
    WithLocals.push_back(Body);
    Body = c::CompoundStmt::Create(AST, WithLocals, c::FPOptionsOverride(),
                                   c::SourceLocation(), c::SourceLocation());
  }

  c::QualType RT = FD->getType()->castAs<c::FunctionType>()->getReturnType();
  if (!RT->isVoidType()) {
    SmallVector<c::Stmt *, 2> Tail;
    Tail.push_back(Body);
    llvm::Constant *Zero = llvm::Constant::getNullValue(F.getReturnType());
    Tail.push_back(c::ReturnStmt::Create(
        AST, c::SourceLocation(), Exprs.retVal(Zero, Scope), nullptr));
    Body = c::CompoundStmt::Create(AST, Tail, c::FPOptionsOverride(),
                                   c::SourceLocation(), c::SourceLocation());
  }
  FD->setBody(Body);
}

void fillTranslationUnit(TranslationUnit &T, llvm::Module &M,
                         TypeBuilder &Types, StmtBuilder &Stmts,
                         ExprBuilder &Exprs, bool UserBodiesOnly) {
  buildGlobals(M, *T.FCtx, Types);
  // External declarations a CRT/SDK header also declares take the header's
  // prototype before any body refers to them, so every call binds to it.
  for (llvm::Function &F : M)
    if (F.isDeclaration() && crtPrototypeFor(F.getName()))
      declareFunction(F, *T.FCtx, Types, /*LibraryDeclaration=*/true);
  for (llvm::Function &F : M) {
    // An llvm.* intrinsic has no C name of its own: the builders lower the
    // ones the C library or a TU-level helper covers, and an unlowered one
    // must surface as an unknown identifier rather than a declaration the
    // linker could never resolve. Declaring `llvm_2e...` would do exactly
    // that, so skip them.
    if (F.getName().starts_with("llvm."))
      continue;
    // A library body is code the real CRT/SDK ships: emitting ours as well
    // redefines the header's function (MSVC C2371/C2556) and duplicates the
    // definition at link. The declaration stays so calls still resolve, and
    // its prototype follows the header when one declares the name.
    // A user-reachable function keeps its body even when it also matches a
    // database record: the classifier reached it from the user entry, so it
    // is the program's own code. ICF folding can land a CRT body on the
    // traced entry, and a body-less entry does not link at all.
    bool LibraryDeclaration = UserBodiesOnly &&
                              F.hasFnAttribute("revenant.lib") &&
                              !F.hasFnAttribute("revenant.user");
    if (LibraryDeclaration)
      declareFunction(F, *T.FCtx, Types, /*LibraryDeclaration=*/true);
    else
      buildFunction(F, *T.FCtx, Types, Stmts, Exprs);
  }
  buildAddressInitializers(M, *T.FCtx, Types);
}


static c::FunctionDecl *prototypeFor(c::FunctionDecl *Definition,
                                     c::ASTContext &AST) {
  auto *Prototype = c::FunctionDecl::Create(
      AST, AST.getTranslationUnitDecl(), c::SourceLocation(),
      c::SourceLocation(), Definition->getDeclName(), Definition->getType(),
      Definition->getTypeSourceInfo(), Definition->getStorageClass(),
      Definition->UsesFPIntrin(), Definition->isInlineSpecified());
  SmallVector<c::ParmVarDecl *, 8> Parameters;
  for (c::ParmVarDecl *Parameter : Definition->parameters()) {
    Parameters.push_back(c::ParmVarDecl::Create(
        AST, Prototype, c::SourceLocation(), c::SourceLocation(),
        Parameter->getIdentifier(), Parameter->getType(), nullptr,
        c::SC_None, nullptr));
  }
  Prototype->setParams(Parameters);
  return Prototype;
}

/// `revenant_atomic_rmw<W>(p, op, v)`: LLVM's `atomicrmw <op>` on a W-bit
/// cell, returning the old value; `op` is the AtomicRMWInst operation number
/// (xchg .. umin). One compare-exchange primitive per width carries the
/// compiler difference: gcc and clang (clang-cl too) have `__sync`, cl has
/// the `_InterlockedCompareExchange` family, declared here because the C++
/// output does not include <intrin.h>.
static void emitAtomicPreamble(llvm::raw_ostream &OS) {
  OS << R"CWRAP(
#if defined(__GNUC__) || defined(__clang__)
#define revenant_cas8(p, o, n) __sync_val_compare_and_swap((volatile unsigned char *)(p), (o), (n))
#define revenant_cas16(p, o, n) __sync_val_compare_and_swap((volatile unsigned short *)(p), (o), (n))
#define revenant_cas32(p, o, n) __sync_val_compare_and_swap((volatile unsigned int *)(p), (o), (n))
#define revenant_cas64(p, o, n) __sync_val_compare_and_swap((volatile unsigned long long *)(p), (o), (n))
#else
#ifdef __cplusplus
extern "C" {
#endif
char _InterlockedCompareExchange8(char volatile *, char, char);
short _InterlockedCompareExchange16(short volatile *, short, short);
long _InterlockedCompareExchange(long volatile *, long, long);
__int64 _InterlockedCompareExchange64(__int64 volatile *, __int64, __int64);
#ifdef __cplusplus
}
#endif
#pragma intrinsic(_InterlockedCompareExchange8, _InterlockedCompareExchange16, _InterlockedCompareExchange, _InterlockedCompareExchange64)
#define revenant_cas8(p, o, n) (unsigned char)_InterlockedCompareExchange8((char volatile *)(p), (char)(n), (char)(o))
#define revenant_cas16(p, o, n) (unsigned short)_InterlockedCompareExchange16((short volatile *)(p), (short)(n), (short)(o))
#define revenant_cas32(p, o, n) (unsigned int)_InterlockedCompareExchange((long volatile *)(p), (long)(n), (long)(o))
#define revenant_cas64(p, o, n) (unsigned long long)_InterlockedCompareExchange64((__int64 volatile *)(p), (__int64)(n), (__int64)(o))
#endif
)CWRAP";
  static const struct {
    unsigned W;
    const char *U, *S;
  } Widths[] = {{8, "unsigned char", "signed char"},
                {16, "unsigned short", "short"},
                {32, "unsigned int", "int"},
                {64, "unsigned long long", "long long"}};
  for (const auto &[W, U, S] : Widths)
    OS << llvm::formatv(R"CWRAP(static {1} revenant_atomic_rmw{0}(void *p, int op, {1} v) {{
  {1} old = *(volatile {1} *)p;
  for (;;) {{
    {1} nv;
    switch (op) {{
    case 0: nv = v; break;
    case 1: nv = ({1})(old + v); break;
    case 2: nv = ({1})(old - v); break;
    case 3: nv = old & v; break;
    case 4: nv = ({1})~(old & v); break;
    case 5: nv = old | v; break;
    case 6: nv = old ^ v; break;
    case 7: nv = ({2})old > ({2})v ? old : v; break;
    case 8: nv = ({2})old < ({2})v ? old : v; break;
    case 9: nv = old > v ? old : v; break;
    default: nv = old < v ? old : v; break;
    }
    {1} seen = ({1})revenant_cas{0}(p, old, nv);
    if (seen == old)
      return old;
    old = seen;
  }
}
)CWRAP",
                        W, U, S);
  for (const auto &[W, U, S] : Widths)
    OS << llvm::formatv(R"CWRAP(static {1} revenant_cmpxchg{0}(void *p, {1} o, {1} n) {{
  return ({1})revenant_cas{0}(p, o, n);
}
)CWRAP",
                        W, U);
  OS << "\n";
}
void printTranslationUnit(c::TranslationUnitDecl *TU, llvm::raw_ostream &OS,
                          ArrayRef<StringRef> Includes,
                          ArrayRef<std::string> ExtraIncludes) {
  c::PrintingPolicy Policy = TU->getASTContext().getPrintingPolicy();
  for (StringRef Inc : Includes)
    OS << "#include <" << Inc << ">\n";
  for (const std::string &Inc : ExtraIncludes) {
    // In C++ <intrin.h> also brings <stdlib.h> and friends, whose
    // prototypes clash with lifted library declarations. The MSVC
    // intrinsics the emitter calls only need a declaration marked as
    // intrinsic.
    if (Inc == "intrin.h" && TU->getASTContext().getLangOpts().CPlusPlus) {
      OS << "extern \"C\" void __debugbreak(void);\n"
            "extern \"C\" __declspec(noreturn) void __fastfail(unsigned int);\n"
            "extern \"C\" unsigned __int64 __readgsqword(unsigned long);\n"
            "extern \"C\" void __int2c(void);\n"
            "#pragma intrinsic(__debugbreak, __fastfail, __readgsqword, __int2c)\n";
      continue;
    }
    OS << "#include <" << Inc << ">\n";
  }
  if (!Includes.empty() || !ExtraIncludes.empty())
    OS << "\n";
  emitWideIntPreamble(OS, TU->getASTContext());
  emitAtomicPreamble(OS);
  // MSVC's /EHsc treats an extern "C" function without an exception
  // specification as non-throwing, and drops a try around its call. The
  // lifted functions and C++ runtime entries (_CxxThrowException) do throw:
  // spell them noexcept(false).
  c::ASTContext &AST = TU->getASTContext();
  if (AST.getLangOpts().CPlusPlus)
    for (c::Decl *D : TU->decls()) {
      auto *FD = llvm::dyn_cast<c::FunctionDecl>(D);
      if (!FD || llvm::isa<c::CXXMethodDecl>(FD))
        continue;
      auto *FPT = FD->getType()->getAs<c::FunctionProtoType>();
      if (!FPT || FPT->getExceptionSpecType() != c::EST_None)
        continue;
      c::FunctionProtoType::ExtProtoInfo EPI = FPT->getExtProtoInfo();
      EPI.ExceptionSpec.Type = c::EST_NoexceptFalse;
      EPI.ExceptionSpec.NoexceptExpr = c::CXXBoolLiteralExpr::Create(
          AST, false, AST.BoolTy, c::SourceLocation());
      FD->setType(AST.getFunctionType(FPT->getReturnType(),
                                      FPT->getParamTypes(), EPI));
    }
  // An assignment whose value has a different pointer (or pointer vs
  // integer) type than its destination needs an explicit conversion in
  // C++ and draws a warning in C: the builders type each side on its own
  // (recovered record pointers against `void *` and byte pointers).
  std::function<void(c::Stmt *)> ConvertAssignments = [&](c::Stmt *S) {
    if (!S)
      return;
    for (c::Stmt *Child : S->children())
      ConvertAssignments(Child);
    auto *BO = llvm::dyn_cast<c::BinaryOperator>(S);
    if (!BO || BO->getOpcode() != c::BO_Assign)
      return;
    // A variable's type can be refined after a reference to it was built:
    // the declaration is what prints.
    c::QualType To = BO->getLHS()->getType(), From = BO->getRHS()->getType();
    if (auto *Ref = llvm::dyn_cast<c::DeclRefExpr>(BO->getLHS()->IgnoreParens()))
      To = Ref->getDecl()->getType();
    if (AST.hasSameUnqualifiedType(To, From))
      return;
    c::CastKind Kind;
    if (To->isPointerType() && From->isPointerType())
      Kind = c::CK_BitCast;
    else if (To->isPointerType() && From->isIntegerType())
      Kind = c::CK_IntegralToPointer;
    else if (To->isIntegerType() && From->isPointerType())
      Kind = c::CK_PointerToIntegral;
    else
      return;
    BO->setRHS(c::CStyleCastExpr::Create(
        AST, To, c::VK_PRValue, Kind, BO->getRHS(), nullptr,
        c::FPOptionsOverride(), AST.getTrivialTypeSourceInfo(To),
        c::SourceLocation(), c::SourceLocation()));
  };
  for (c::Decl *D : TU->decls())
    if (auto *FD = llvm::dyn_cast<c::FunctionDecl>(D))
      if (FD->doesThisDeclarationHaveABody())
        ConvertAssignments(FD->getBody());
  std::unordered_set<std::string> PrintedRecords;
  for (unsigned Pass = 0; Pass != 3; ++Pass) {
    for (c::Decl *D : TU->decls()) {
      if (D->isImplicit())
        continue;
      auto *FD = llvm::dyn_cast<c::FunctionDecl>(D);
      auto *Record = llvm::dyn_cast<c::RecordDecl>(D);
      bool IsRecord = Record != nullptr;
      bool IsNamespace = llvm::isa<c::NamespaceDecl>(D);
      bool IsRecordContainer = IsRecord || IsNamespace;
      bool IsPrototype = FD && !FD->doesThisDeclarationHaveABody();
      bool HasBody = FD && FD->doesThisDeclarationHaveABody();
      if ((Pass == 0 && !IsRecordContainer) || (Pass == 1 && !FD) ||
          (Pass == 2 && (IsRecordContainer || IsPrototype)))
        continue;
      if (Pass == 0 && Record && Record->isCompleteDefinition() &&
          !Record->getName().empty()) {
        std::string Key =
            (Record->isUnion() ? "union " : "struct ") +
            Record->getNameAsString();
        if (Key == "struct rv_u128")
          continue; // defined in the MSVC helper block above
        if (!PrintedRecords.insert(std::move(Key)).second)
          continue;
      }
      // In C++ every free function the emitter declares links by its plain
      // name: lifted functions, imports and C library entries are C
      // symbols, never C++-mangled ones. The definition inherits the
      // linkage from this first declaration. External variables (linker
      // symbols such as __ImageBase) are C symbols as well.
      bool CPlusPlus = TU->getASTContext().getLangOpts().CPlusPlus;
      auto *VD = llvm::dyn_cast<c::VarDecl>(D);
      bool CLinkage =
          CPlusPlus &&
          ((Pass == 1 && FD && !llvm::isa<c::CXXMethodDecl>(FD) &&
            !FD->isMain()) ||
           (Pass == 2 && VD && VD->getStorageClass() == c::SC_Extern));
      if (CLinkage)
        OS << "extern \"C\" { ";
      if (Pass == 1 && HasBody) {
        prototypeFor(FD, TU->getASTContext())
            ->print(OS, Policy, /*Indentation=*/0, /*PrintInstantiation=*/true);
        OS << (CLinkage ? "; }\n" : ";\n");
        continue;
      }
      D->print(OS, Policy, /*Indentation=*/0, /*PrintInstantiation=*/true);
      if (!FD || IsPrototype || Pass == 1)
        OS << ";";
      if (CLinkage)
        OS << " }";
      OS << "\n";
    }
  }
}

} // namespace revenant::clangx
