//===- StructuredStmtBuilder.cpp - region-annotated CFG -> clang::Stmt ---===//
//
// Structured StmtBuilder (lib/Stmt/): consumes `!revenant.region`
// annotations produced by RevenantStructure on header terminators and emits
// CompoundStmt/IfStmt/WhileStmt/DoStmt/ForStmt/SwitchStmt. Blocks no
// annotation covers fall back to LabelStmt + GotoStmt, matching the
// GotoStmtBuilder reference emission in lib/Core/.
//
// Region schema (all block operands are i32 indices into the function's
// basic-block list order, same order Swe2Structure emits):
//   !revenant.region !{!"if", i32 <follow>}
//   !revenant.region !{!"while"|"dowhile"|"for", i32 <header>, i32 <latch>,
//                    i32 <exit>}
//   !revenant.region !{!"switch", i32 <follow>}
//   !revenant.region !{!"sc", i32 <partner>}  (member of an "if" region)
//
// Control-flow emission rules are a port of crates/emit-c and
// crates/emit-cpp: else-if chains, `if (!c) break;` flattening for
// else-arms that are a bare jump out, `for` loops recovered from the
// canonical `init; while(cond-refs-v) {...; v=v+k}` shape, and implicit
// `break` insertion on non-fallthrough switch cases.
//
//===----------------------------------------------------------------------===//

#include "revenant/Clang/StmtBuilder.h"
#include "revenant/Clang/ExprBuilder.h"
#include "revenant/Clang/FrontendContext.h"
#include "revenant/Clang/TypeBuilder.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/StmtCXX.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/CFG.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/Transforms/Utils/ValueMapper.h"
#include "llvm/Support/Casting.h"

using namespace clang;
using namespace llvm;

namespace revenant::clangx {

namespace {

/// Gives every unwind edge its own EH dispatch: an unwind destination
/// shared by several invokes (one cleanup for every call in a scope), or by
/// several cleanups that unwind on to it (an unwind-map chain), is cloned,
/// with its funclet blocks, for each edge but the first. The builder spells
/// a handler inside the try of its invoke, so a shared handler would print
/// in one try and be missing (no rethrow either) from the others. Cloning a
/// cleanup gives the pad it unwinds to a second user, so this runs to a
/// fixed point. Clones go after the original blocks, so the region indices
/// of the original CFG stay valid.
void uniqueEHPads(Function &F) {
  for (bool Changed = true; Changed;) {
  Changed = false;
  MapVector<BasicBlock *, SmallVector<Instruction *, 4>> Users;
  for (BasicBlock &BB : F) {
    if (auto *II = dyn_cast<InvokeInst>(BB.getTerminator()))
      Users[II->getUnwindDest()].push_back(II);
    else if (auto *CR = dyn_cast<CleanupReturnInst>(BB.getTerminator());
             CR && CR->hasUnwindDest())
      Users[CR->getUnwindDest()].push_back(CR);
  }
  for (auto &[Dispatch, Invokes] : Users) {
    if (Invokes.size() < 2)
      continue;
    // The funclet: the dispatch, its handlers and what they reach before
    // returning (catchret), finishing (cleanupret) or unwinding further.
    // A block other code also reaches (a shared noreturn tail) is not the
    // funclet's own: the clone branches to the one copy.
    DominatorTree DT(F);
    SmallVector<BasicBlock *, 8> Blocks;
    SmallPtrSet<BasicBlock *, 8> Inside;
    SmallVector<BasicBlock *, 8> Work{Dispatch};
    while (!Work.empty()) {
      BasicBlock *BB = Work.pop_back_val();
      if (!DT.dominates(Dispatch, BB) || !Inside.insert(BB).second)
        continue;
      Blocks.push_back(BB);
      Instruction *T = BB->getTerminator();
      if (auto *SW = dyn_cast<CatchSwitchInst>(T)) {
        for (BasicBlock *H : SW->handlers())
          Work.push_back(H);
      } else if (auto *II = dyn_cast<InvokeInst>(T)) {
        Work.push_back(II->getNormalDest());
      } else if (!isa<CatchReturnInst>(T) && !isa<CleanupReturnInst>(T) &&
                 !isa<ResumeInst>(T)) {
        for (BasicBlock *Succ : successors(BB))
          Work.push_back(Succ);
      }
    }
    // A value the funclet defines and code outside reads would lose its
    // dominating definition in a clone.
    bool Escapes = false;
    for (BasicBlock *BB : Blocks)
      for (Instruction &I : *BB)
        for (User *U : I.users())
          if (auto *UI = dyn_cast<Instruction>(U);
              UI && !Inside.contains(UI->getParent()) && !isa<PHINode>(UI))
            Escapes = true;
    if (Escapes)
      continue;
    Changed = true;
    for (size_t K = 1; K < Invokes.size(); ++K) {
      ValueToValueMapTy VMap;
      SmallVector<BasicBlock *, 8> Clones;
      for (BasicBlock *BB : Blocks) {
        BasicBlock *C = CloneBasicBlock(BB, VMap, ".eh" + Twine(K), &F);
        VMap[BB] = C;
        Clones.push_back(C);
      }
      remapInstructionsInBlocks(Clones, VMap);
      BasicBlock *From = Invokes[K]->getParent();
      auto *NewDispatch = cast<BasicBlock>(VMap[Dispatch]);
      for (PHINode &Phi : Dispatch->phis())
        Phi.removeIncomingValue(From, /*DeletePHIIfEmpty=*/false);
      for (PHINode &Phi : NewDispatch->phis())
        for (unsigned I = Phi.getNumIncomingValues(); I-- > 0;)
          if (Phi.getIncomingBlock(I) != From)
            Phi.removeIncomingValue(I, /*DeletePHIIfEmpty=*/false);
      if (auto *II = dyn_cast<InvokeInst>(Invokes[K]))
        II->setUnwindDest(NewDispatch);
      else
        cast<CleanupReturnInst>(Invokes[K])->setUnwindDest(NewDispatch);
      for (size_t B = 0; B < Blocks.size(); ++B) {
        // Edges out of the funclet (the catch continuation) gain the
        // clone as a predecessor.
        for (BasicBlock *Succ : successors(Clones[B])) {
          if (Inside.contains(Succ) || llvm::is_contained(Clones, Succ))
            continue;
          for (PHINode &Phi : Succ->phis()) {
            int Index = Phi.getBasicBlockIndex(Blocks[B]);
            if (Index >= 0)
              Phi.addIncoming(
                  MapValue(Phi.getIncomingValue(Index), VMap), Clones[B]);
          }
        }
        // Region annotations index the original CFG.
        for (Instruction &I : *Clones[B])
          I.setMetadata("revenant.region", nullptr);
      }
    }
  }
  }
}

enum class RegionKind { If, While, DoWhile, For, Loop, Switch };

static bool isLoopKind(RegionKind K) {
  return K == RegionKind::While || K == RegionKind::DoWhile ||
         K == RegionKind::For || K == RegionKind::Loop;
}

/// Parsed `!revenant.region` annotation on a header block.
struct Region {
  RegionKind Kind = RegionKind::If;
  BasicBlock *Header = nullptr;
  BasicBlock *Follow = nullptr; // merge/exit block, outside the region
  BasicBlock *Latch = nullptr;  // loops only
  BasicBlock *Preheader = nullptr;
  bool ForShape = false;
  Stmt *ForInit = nullptr;
  Expr *ForStep = nullptr;
  bool ForPiecesAttempted = false;
  /// The stores a printed `for` header replaces. Claimed (skipped as
  /// statements) only when that header is built: a loop printed some other
  /// way keeps them.
  StoreInst *ForInitStore = nullptr;
  StoreInst *ForStepStore = nullptr;
  /// Pure loop-exit ifs can be emitted at each predecessor; keep the body
  /// after the first emission so ExprBuilder's one-shot temp assignments
  /// are reused as AST nodes, not silently omitted.
  Stmt *InlineLoopFollowBody = nullptr;
  /// Members: for if/switch, blocks dominated by Header and post-dominated
  /// by Follow; for loops, dominated by Header and able to reach Latch
  /// without passing through Follow. Header itself is always a member for
  /// loops, never for if/switch.
  SmallPtrSet<BasicBlock *, 16> Members;
  /// Set when an outside edge targets a member: the region degrades to
  /// label+goto emission for its blocks.
  bool Degraded = false;
};

/// A `!"sc"` tag: member of an "if" region whose condition folds into the
/// header's compound condition (the `Partner` operand is the folded peer).
struct ScTag {
  BasicBlock *Partner = nullptr;
};

/// Sanitize a block name into a C label, mirroring structure::label_of
/// (`bb_1A2B` -> `L_bb_1A2B`).
static std::string labelName(const BasicBlock &BB) {
  StringRef N = BB.getName();
  std::string S;
  S.reserve(N.size() + 2);
  S += "L_";
  for (char C : N)
    S.push_back(isAlnum(C) || C == '_' ? C : '_');
  if (S == "L_")
    S += "anon";
  return S;
}

/// Read operand I of a region MDNode as either a string tag (Str set) or
/// an i32 index (Idx set). Returns false when out of range.
static bool regionOperand(MDNode *N, unsigned I, StringRef &Str,
                          int64_t &Idx) {
  if (I >= N->getNumOperands())
    return false;
  Metadata *M = N->getOperand(I).get();
  if (auto *S = dyn_cast<MDString>(M)) {
    Str = S->getString();
    return true;
  }
  if (auto *CM = dyn_cast<ConstantAsMetadata>(M))
    if (auto *CI = dyn_cast<ConstantInt>(CM->getValue())) {
      Idx = CI->getSExtValue();
      return true;
    }
  return false;
}

class StructuredStmtBuilder final : public StmtBuilder {
public:
  StructuredStmtBuilder(FrontendContext &Ctx, TypeBuilder &Types)
      : Ctx(Ctx), Types(Types) {}

  CompoundStmt *buildBody(Function &F, FunctionDecl *FD, ExprBuilder &Exprs,
                          ExprScope &Scope) override;

private:
  // ---- setup ---------------------------------------------------------
  void collectRegions();
  bool parseRegion(BasicBlock *BB, Region &R);
  void computeIfMembers(Region &R);
  void computeLoopMembers(Region &R);

  // ---- queries -------------------------------------------------------
  BasicBlock *blockOf(int64_t Idx) {
    return Idx >= 0 && uint64_t(Idx) < Layout.size() ? Layout[Idx] : nullptr;
  }
  Region *regionOf(BasicBlock *BB) {
    auto It = Regions.find(BB);
    return It == Regions.end() ? nullptr : It->second.get();
  }
  /// Smallest region strictly containing BB (BB may be a header itself).
  Region *enclosingRegion(BasicBlock *BB);
  Expr *caseValue(const ConstantInt *V, QualType CT);
  /// When any IR case needs the high bit, widen a signed switch
  /// condition to its unsigned type (same bit-pattern dispatch, but
  /// C++ narrowing accepts the cases). Updates CT; returns the
  /// condition to emit.
  Expr *widenSwitchCond(Expr *Cond, QualType &CT, SwitchInst *SI);
  LabelDecl *labelFor(BasicBlock *BB);
  void ensureLabel(BasicBlock *BB) { NeededLabels.insert(BB); }
  Stmt *gotoTo(BasicBlock *BB);
  /// The loop body ends with the latch's own exit test (a conditional
  /// while-latch, see emitLoop); edges to the latch must not skip it.
  static bool latchTestsExit(const Region &Loop) {
    if (!Loop.Latch || Loop.Kind == RegionKind::For || Loop.ForShape)
      return false;
    auto *BI = dyn_cast<BranchInst>(Loop.Latch->getTerminator());
    return BI && BI->isConditional();
  }

  // ---- emission ------------------------------------------------------
  void emitBlockStmts(BasicBlock *BB, SmallVectorImpl<Stmt *> &Out);
  void collectReturnStores();
  StoreInst *returnStoreForEdge(BasicBlock *Target, BasicBlock *Pred);
  Stmt *emitTerminator(BasicBlock *BB, const Region *Rgn);
  void emitMembers(const Region &R, const SmallPtrSetImpl<BasicBlock *> &Set,
                   SmallVectorImpl<Stmt *> &Out);
  Stmt *emitRegionHeader(Region &R, const Region *Outer);
  Stmt *emitIf(Region &R, const Region *Outer);
  Stmt *emitLoop(Region &R, const Region *Outer);
  Stmt *emitSwitch(Region &R, const Region *Outer);
  /// The try statement for one invoke: the call as the protected body, one
  /// handler per EH pad, each spelling its funclet's blocks with every exit
  /// as a goto (catchret) or a rethrow (cleanupret/resume). Null when the
  /// unwind destination has no handler this builder knows.
  Stmt *tryTry(InvokeInst *II);
  /// The handler's blocks: the pad block and everything reachable from it
  /// without leaving through catchret, cleanupret or an invoke's unwind.
  void handlerBlocks(BasicBlock *Pad, SmallVectorImpl<BasicBlock *> &Out);
  void emitHandler(BasicBlock *Pad, SmallVectorImpl<Stmt *> &Out);
  VarDecl *catchVariable(MDNode *TypeMD);
  void emitCatchBlockStmts(BasicBlock *BB, SmallVectorImpl<Stmt *> &Out);
  Expr *condOf(BranchInst *BI, BasicBlock *ContinueSucc);
  Expr *inverted(Value *V);
  /// Canonical for-shape: match `init = store -> IV` in the preheader and
  /// `step = store (binop load IV, k) -> IV` in the latch; on match claim
  /// the instructions and build the init statement and step expression.
  Stmt *tryForPieces(Region &R, Expr *&Step);
  void prepareForLoop(Region &R);
  /// Does the member list end in a statement that already transfers
  /// control (return/break/continue/goto)?
  static bool endsTerminal(ArrayRef<Stmt *> SS);
  /// Instructions of BB whose value the already-emitted condition
  /// expression reads by name. Emitting those again would run them
  /// after the test, so callers skip exactly this set — not the whole
  /// dataflow cone, most of which has no inline spelling in Cond.
  SmallPtrSet<Instruction *, 8> condFeeds(Expr *Cond, BasicBlock *BB);

  FrontendContext &Ctx;
  TypeBuilder &Types;

  Function *Fn = nullptr;
  FunctionDecl *FD = nullptr;
  ExprBuilder *Exprs = nullptr;
  ExprScope *Scope = nullptr;
  ASTContext *AST = nullptr;

  /// Emission order: reverse post-order, so a region's entry block prints
  /// before the members it reaches (a later-laid-out preheader must not
  /// fall after the loop it initializes). Unreachable blocks go last.
  SmallVector<BasicBlock *, 32> Blocks;
  /// Function layout order: region annotations index blocks by position.
  SmallVector<BasicBlock *, 32> Layout;
  DenseMap<const BasicBlock *, LabelDecl *> Labels;
  DenseSet<const IdentifierInfo *> LabelNames;
  SmallPtrSet<BasicBlock *, 8> NeededLabels;
  DenseMap<BasicBlock *, std::unique_ptr<Region>> Regions;
  /// Regions in header block order, and enclosingRegion answers. Region
  /// membership is final once collectRegions built every region.
  SmallVector<Region *, 16> RegionsInOrder;
  DenseMap<BasicBlock *, Region *> Enclosing;
  DenseMap<BasicBlock *, ScTag> ScTags;
  std::unique_ptr<DominatorTree> DT;
  std::unique_ptr<PostDominatorTree> PDT;
  /// Instructions consumed by a for-init or for-step; skipped during leaf
  /// emission.
  DenseSet<Instruction *> ForClaimed;
  SmallVector<Region *, 4> ActiveLoops;
  DenseMap<StoreInst *, BasicBlock *> ReturnStoreFollows;
  /// EH dispatch and handler blocks: they print inside the try statement
  /// of the invoke that unwinds to them, never on their own.
  SmallPtrSet<BasicBlock *, 8> EHClaimed;
  /// Blocks whose code already printed: nested if regions sharing one
  /// follow each claim the shared tail in their arm sets, so without
  /// this the same block (and its label) prints once per nesting
  /// level. First emission wins; later ones skip.
  DenseSet<BasicBlock *> Emitted;
};
LabelDecl *StructuredStmtBuilder::labelFor(BasicBlock *BB) {
  auto It = Labels.find(BB);
  if (It != Labels.end())
    return It->second;
  StringRef BlockName = BB->getName();
  std::string FunctionName = FD->getNameAsString();
  for (char &C : FunctionName)
    if (!isAlnum(C) && C != '_')
      C = '_';
  std::string Name =
      FunctionName + "_" +
      (BlockName.empty() ? "L_anon" + Twine(Labels.size()).str()
                         : labelName(*BB));
  IdentifierInfo *II = Ctx.ident(Name);

  if (LabelNames.contains(II)) {
    Name += "_" + Twine(Labels.size()).str();
    II = Ctx.ident(Name);
    while (LabelNames.contains(II)) {
      Name += "_";
      II = Ctx.ident(Name);
    }
  }
  LabelNames.insert(II);
  LabelDecl *LD = LabelDecl::Create(*AST, FD, SourceLocation(), II);
  Labels[BB] = LD;
  return LD;
}

Stmt *StructuredStmtBuilder::gotoTo(BasicBlock *BB) {
  ensureLabel(BB);
  return new (*AST)
      GotoStmt(labelFor(BB), SourceLocation(), SourceLocation());
}

bool StructuredStmtBuilder::parseRegion(BasicBlock *BB, Region &R) {
  MDNode *N = BB->getTerminator()->getMetadata("revenant.region");
  if (!N || N->getNumOperands() == 0)
    return false;

  SmallVector<MDNode *, 4> Descriptors;
  if (isa<MDString>(N->getOperand(0))) {
    Descriptors.push_back(N);
  } else {
    for (const MDOperand &Op : N->operands())
      if (auto *D = dyn_cast_or_null<MDNode>(Op.get()))
        Descriptors.push_back(D);
  }

  auto indexArg = [](MDNode *D, unsigned I, int64_t &Idx) {
    StringRef Tag;
    return regionOperand(D, I, Tag, Idx) && Tag.empty();
  };
  int BestRank = -1;
  Region Best;
  for (MDNode *D : Descriptors) {
    StringRef Tag;
    int64_t Unused = -1;
    if (!regionOperand(D, 0, Tag, Unused) || Tag.empty())
      continue;
    if (Tag == "sc") {
      int64_t PartnerIdx = -1;
      if (indexArg(D, 1, PartnerIdx))
        if (BasicBlock *Partner = blockOf(PartnerIdx))
          ScTags[BB] = ScTag{Partner};
      continue;
    }

    Region Candidate;
    Candidate.Header = BB;
    if (Tag == "if")
      Candidate.Kind = RegionKind::If;
    else if (Tag == "switch")
      Candidate.Kind = RegionKind::Switch;
    else if (Tag == "while")
      Candidate.Kind = RegionKind::While;
    else if (Tag == "dowhile")
      Candidate.Kind = RegionKind::DoWhile;
    else if (Tag == "for")
      Candidate.Kind = RegionKind::For;
    else if (Tag == "loop")
      Candidate.Kind = RegionKind::Loop;
    else
      continue;

    int64_t FollowIdx = -1;
    if (isLoopKind(Candidate.Kind)) {
      int64_t HeaderIdx = -1, LatchIdx = -1;
      if (!indexArg(D, 1, HeaderIdx) || blockOf(HeaderIdx) != BB ||
          !indexArg(D, 2, LatchIdx) || !indexArg(D, 3, FollowIdx))
        continue;
      Candidate.Latch = blockOf(LatchIdx);
      if (!Candidate.Latch)
        continue;
    } else if (!indexArg(D, 1, FollowIdx)) {
      continue;
    }
    if (FollowIdx < -1)
      continue;
    Candidate.Follow = FollowIdx == -1 ? nullptr : blockOf(FollowIdx);
    if (FollowIdx >= 0 && !Candidate.Follow)
      continue;

    int Rank = isLoopKind(Candidate.Kind)
                   ? 3
                   : Candidate.Kind == RegionKind::Switch ? 2 : 1;
    if (Rank > BestRank) {
      BestRank = Rank;
      Best.Kind = Candidate.Kind;
      Best.Header = Candidate.Header;
      Best.Latch = Candidate.Latch;
      Best.Follow = Candidate.Follow;
    }
  }

  if (BestRank < 0)
    return false;
  R.Kind = Best.Kind;
  R.Header = Best.Header;
  R.Latch = Best.Latch;
  R.Follow = Best.Follow;
  return true;
}

void StructuredStmtBuilder::computeIfMembers(Region &R) {
  for (BasicBlock *BB : Blocks) {
    if (BB == R.Header || BB == R.Follow ||
        !DT->dominates(R.Header, BB))
      continue;
    if (R.Follow) {
      if (!PDT->dominates(R.Follow, BB))
        continue;
      // Post-dominance is vacuous for non-terminating exits, so require a
      // path from each member to the region's follow as well.
      SmallVector<BasicBlock *, 16> Stack{BB};
      SmallPtrSet<BasicBlock *, 16> Seen;
      bool ReachesFollow = false;
      while (!Stack.empty() && !ReachesFollow) {
        BasicBlock *N = Stack.pop_back_val();
        if (N == R.Follow) {
          ReachesFollow = true;
          break;
        }
        if (!Seen.insert(N).second || !DT->dominates(R.Header, N))
          continue;
        for (BasicBlock *S : successors(N))
          Stack.push_back(S);
      }
      if (ReachesFollow)
        R.Members.insert(BB);
    }
  }

  if (R.Follow)
    return;

  // With no merge, keep the arm that continues through the function outside
  // the if. The other dominated blocks form the terminating arm(s).
  BasicBlock *Continuation = nullptr;
  for (BasicBlock *BB : llvm::reverse(Blocks)) {
    if (BB == R.Header || !DT->dominates(R.Header, BB))
      continue;
    for (BasicBlock *Succ : successors(R.Header))
      if (Succ != BB && DT->dominates(Succ, BB)) {
        Continuation = Succ;
        break;
      }
    break;
  }
  for (BasicBlock *BB : Blocks) {
    if (BB == R.Header || !DT->dominates(R.Header, BB))
      continue;
    if (Continuation &&
        (BB == Continuation || DT->dominates(Continuation, BB)))
      continue;
    R.Members.insert(BB);
  }
}

void StructuredStmtBuilder::computeLoopMembers(Region &R) {
  BasicBlock *Exit = R.Follow;
  R.Members.insert(R.Header);
  for (BasicBlock *BB : Blocks) {
    if (BB == R.Header || BB == Exit || !DT->dominates(R.Header, BB))
      continue;
    SmallVector<BasicBlock *, 16> Stack{BB};
    SmallPtrSet<BasicBlock *, 16> Seen;
    bool ReachesLatch = false;
    while (!Stack.empty() && !ReachesLatch) {
      BasicBlock *N = Stack.pop_back_val();
      // A path back through the header is the next iteration (or an outer
      // loop re-entering this one, lua's upvalue scan): it does not make a
      // block part of this loop's body.
      if (N == Exit || N == R.Header)
        continue;
      if (N == R.Latch) {
        ReachesLatch = true;
        break;
      }
      if (!Seen.insert(N).second)
        continue;
      for (BasicBlock *S : successors(N))
        if (S != Exit && S != R.Header)
          Stack.push_back(S);
    }
    if (ReachesLatch)
      R.Members.insert(BB);
  }
}

void StructuredStmtBuilder::collectRegions() {
  for (BasicBlock &BB : *Fn) {
    Region R;
    if (!parseRegion(&BB, R))
      continue;
    if (isLoopKind(R.Kind))
      computeLoopMembers(R);
    else
      computeIfMembers(R);
    if (isLoopKind(R.Kind)) {
      for (BasicBlock *P : predecessors(R.Header)) {
        auto *BI = dyn_cast<BranchInst>(P->getTerminator());
        if (!R.Members.contains(P) && BI && BI->isUnconditional() &&
            BI->getSuccessor(0) == R.Header) {
          if (R.Preheader) {
            R.Preheader = nullptr;
            break;
          }
          R.Preheader = P;
        }
      }
    }
    Regions[&BB] = std::make_unique<Region>(std::move(R));
  }
  // Same-exit generic regions can appear either around a concrete loop or
  // nested inside one. If either header belongs to the other's loop body,
  // keep the concrete descriptor and leave the generic region as labels.
  SmallVector<BasicBlock *, 8> RedundantGenericLoops;
  for (const auto &Entry : Regions) {
    Region &Generic = *Entry.second;
    if (Generic.Kind != RegionKind::Loop || !Generic.Follow)
      continue;
    for (const auto &Other : Regions) {
      Region &Concrete = *Other.second;
      if (Concrete.Kind == RegionKind::Loop || !isLoopKind(Concrete.Kind) ||
          Concrete.Follow != Generic.Follow)
        continue;
      if (Generic.Members.contains(Concrete.Header) ||
          Concrete.Members.contains(Generic.Header)) {
        RedundantGenericLoops.push_back(Generic.Header);
        break;
      }
    }
  }
  for (BasicBlock *Header : RedundantGenericLoops)
    Regions.erase(Header);

  for (BasicBlock *BB : Blocks)
    if (Region *R = regionOf(BB))
      RegionsInOrder.push_back(R);
  collectReturnStores();
  // An edge entering the interior of a region from outside forces a label
  // on the target and degrades that region to goto emission. Members
  // branching inward stay structured; only foreign entries degrade.
  for (BasicBlock &BB : *Fn) {
    Instruction *T = BB.getTerminator();
    for (unsigned I = 0, E = T->getNumSuccessors(); I != E; ++I) {
      BasicBlock *S = T->getSuccessor(I);
      // Region emission order does not follow CFG reachability. Determine
      // label needs before emitting any region so later gotos can target
      // blocks whose structured bodies already printed.
      ensureLabel(S);
      Region *SR = enclosingRegion(S);
      if (SR && !SR->Members.contains(&BB) && SR->Header != &BB)
        SR->Degraded = true;
    }
  }
}
void StructuredStmtBuilder::collectReturnStores() {
  ReturnStoreFollows.clear();
  for (BasicBlock *Hdr : Blocks) {
    Region *RP = regionOf(Hdr);
    if (!RP)
      continue;
    Region &R = *RP;
    if (R.Kind != RegionKind::If || !R.Follow)
      continue;
    auto *RI = dyn_cast<ReturnInst>(R.Follow->getTerminator());
    auto *ReturnLoad =
        RI ? dyn_cast_or_null<LoadInst>(RI->getReturnValue()) : nullptr;
    auto *Slot = ReturnLoad
                     ? dyn_cast<AllocaInst>(ReturnLoad->getPointerOperand())
                     : nullptr;
    if (!Slot || ReturnLoad->isVolatile() || ReturnLoad->isAtomic())
      continue;
    // `return v` in place of the jump skips the follow block: it may hold
    // nothing but the slot read (an out-parameter store before the `ret`
    // must still run).
    if (llvm::any_of(*R.Follow, [&](Instruction &I) {
          return &I != ReturnLoad && &I != RI && !isa<PHINode>(I) &&
                 !isa<DbgInfoIntrinsic>(I) && I.mayHaveSideEffects();
        }))
      continue;

    bool SlotEscapes = false;
    for (User *U : Slot->users()) {
      if (isa<DbgInfoIntrinsic>(U))
        continue;
      if (auto *Load = dyn_cast<LoadInst>(U)) {
        SlotEscapes |= Load->getPointerOperand() != Slot;
        continue;
      }
      if (auto *Store = dyn_cast<StoreInst>(U)) {
        SlotEscapes |= Store->getPointerOperand() != Slot;
        continue;
      }
      SlotEscapes = true;
      break;
    }
    if (SlotEscapes)
      continue;

    for (BasicBlock *BB : Blocks) {
      if (!R.Members.contains(BB))
        continue;
      auto *BI = dyn_cast<BranchInst>(BB->getTerminator());
      if (!BI || !BI->isUnconditional() ||
          BI->getSuccessor(0) != R.Follow)
        continue;
      StoreInst *LastStore = nullptr;
      for (Instruction &I : llvm::reverse(*BB)) {
        if (I.isTerminator() || isa<PHINode>(I) || isa<DbgInfoIntrinsic>(I))
          continue;
        LastStore = dyn_cast<StoreInst>(&I);
        break;
      }
      if (!LastStore || LastStore->isVolatile() || LastStore->isAtomic() ||
          LastStore->getPointerOperand() != Slot)
        continue;
      ReturnStoreFollows[LastStore] = R.Follow;
    }
  }
}


StoreInst *StructuredStmtBuilder::returnStoreForEdge(BasicBlock *Target,
                                                     BasicBlock *Pred) {
  if (Emitted.contains(Target) || pred_size(Target) != 1 ||
      *pred_begin(Target) != Pred)
    return nullptr;

  StoreInst *ReturnStore = nullptr;
  for (Instruction &I : *Target)
    if (auto *S = dyn_cast<StoreInst>(&I);
        S && ReturnStoreFollows.contains(S))
      ReturnStore = S;
  if (!ReturnStore)
    return nullptr;

  SmallPtrSet<const Value *, 16> Needed;
  SmallVector<const Value *, 16> Work{ReturnStore->getValueOperand()};
  while (!Work.empty()) {
    const Value *V = Work.pop_back_val();
    auto *I = dyn_cast<Instruction>(V);
    if (!I || I->getParent() != Target || !Needed.insert(V).second)
      continue;
    for (const Use &Operand : I->operands())
      Work.push_back(Operand.get());
  }
  for (Instruction &I : *Target) {
    if (I.isTerminator() || isa<PHINode>(I) || isa<DbgInfoIntrinsic>(I) ||
        &I == ReturnStore)
      continue;
    if (!Needed.contains(&I) || isa<StoreInst>(I))
      return nullptr;
  }
  Emitted.insert(Target);
  return ReturnStore;
}

Region *StructuredStmtBuilder::enclosingRegion(BasicBlock *BB) {
  auto [Cached, New] = Enclosing.try_emplace(BB, nullptr);
  if (!New)
    return Cached->second;
  // Walk candidates in block order so the answer never depends on
  // DenseMap pointer-hash order (ASLR makes it differ per process).
  // A region whose header is itself a member of the current best is the
  // inner one and wins outright; non-nested overlapping regions pick the
  // smaller member set, then the earlier header in block order.
  Region *Best = nullptr;
  for (Region *R : RegionsInOrder) {
    if (!R->Members.contains(BB) || R->Header == BB)
      continue;
    if (!Best || Best->Members.contains(R->Header)) {
      Best = R;
      continue;
    }
    if (!R->Members.contains(Best->Header) &&
        R->Members.size() < Best->Members.size())
      Best = R;
  }
  Enclosing[BB] = Best;
  return Best;
}

/// Non-terminator statements of a block (phis, debug intrinsics and
/// instructions claimed by a for-header are skipped). Instructions the
/// emitted condition folds inline return no statement from instr(); a
/// multi-use condition operand materializes a temp whose initializer
/// instr() emits here, so nothing may be skipped by hand.
void StructuredStmtBuilder::emitBlockStmts(BasicBlock *BB,
                                           SmallVectorImpl<Stmt *> &Out) {
  for (Instruction &I : *BB) {
    if (I.isTerminator() || isa<PHINode>(I) || isa<DbgInfoIntrinsic>(I))
      continue;
    if (ForClaimed.contains(&I))
      continue;
    if (auto *Store = dyn_cast<StoreInst>(&I);
        Store && ReturnStoreFollows.contains(Store))
      continue;
    if (Stmt *S = Exprs->instr(I, *Scope))
      Out.push_back(S);
  }
}

/// Condition for a conditional branch where `ContinueSucc` is the
/// successor that keeps control inside the construct.
Expr *StructuredStmtBuilder::condOf(BranchInst *BI,
                                    BasicBlock *ContinueSucc) {
  if (BI->getSuccessor(0) == ContinueSucc)
    return Exprs->cond(BI->getCondition(), *Scope);
  return inverted(BI->getCondition());
}

Expr *StructuredStmtBuilder::inverted(Value *V) {
  // Predicate flip or a parenthesized `!`, as the expression builder decides.
  return Exprs->inverted(V, *Scope);
}

Expr *StructuredStmtBuilder::caseValue(const ConstantInt *V, QualType CT) {
  if (CT->isEnumeralType())
    CT = AST->getPromotedIntegerType(CT);
  if (!CT->isIntegerType())
    CT = AST->IntTy;
  // The condition's own signedness decides how a case value extends: an
  // `unsigned char` condition promotes to int holding 0..255, so case 0xFF
  // is 255, not -1.
  const bool Signed = CT->isSignedIntegerType();
  // Promote small int types to int to avoid Ui8/Ui16 suffixes
  if (CT->isIntegerType() && AST->getTypeSize(CT) < 32)
    CT = AST->IntTy;
  unsigned W = (unsigned)AST->getIntWidth(CT);
  APInt Raw = V->getValue();
  if (Signed)
    Raw = Raw.sextOrTrunc(W);
  else if (Raw.getBitWidth() != W)
    Raw = Raw.zextOrTrunc(W);
  return IntegerLiteral::Create(*AST, Raw, CT, SourceLocation());
}

Expr *StructuredStmtBuilder::widenSwitchCond(Expr *Cond, QualType &CT,
                                             SwitchInst *SI) {
  // The checker types the switch by the PRINTED condition: an
  // ImplicitCast (lvalue-to-rvalue) prints as its operand, so the
  // declared variable type governs, not the load's type. When that
  // printed type is signed and any case needs the high bit, wrap the
  // condition in an explicit unsigned cast (same bit-pattern
  // dispatch) so C++ narrowing accepts the cases.
  if (!CT->isIntegerType()) {
    unsigned Bits = SI->getCondition()->getType()->getIntegerBitWidth();
    QualType IntegerTy = AST->getIntTypeForBitwidth(Bits, false);
    if (IntegerTy.isNull())
      return Cond;
    CastKind K = Cond->getType()->isPointerType() ? CK_PointerToIntegral
                                                  : CK_IntegralCast;
    CT = IntegerTy;
    return CStyleCastExpr::Create(*AST, IntegerTy, VK_PRValue, K, Cond,
                                  nullptr, FPOptionsOverride(),
                                  AST->getTrivialTypeSourceInfo(IntegerTy),
                                  SourceLocation(), SourceLocation());
  }
  Expr *Stripped = Cond;
  while (auto *IC = dyn_cast<ImplicitCastExpr>(Stripped))
    Stripped = IC->getSubExpr();
  QualType Printed = Stripped ? Stripped->getType() : CT;
  if (!Printed->isSignedIntegerType())
    return Cond;
  for (auto &Case : SI->cases())
    if (Case.getCaseValue()->getValue().isNegative()) {
      if (Printed->isSignedIntegerType() || Printed->isUnsignedIntegerType()) {
        QualType U = AST->getCorrespondingUnsignedType(Printed);
        if (U.isNull())
          return Cond;
        TypeSourceInfo *TSI = AST->getTrivialTypeSourceInfo(U);
        CT = U;
        return CStyleCastExpr::Create(*AST, U, VK_PRValue, CK_IntegralCast,
                                      Cond, nullptr, FPOptionsOverride(), TSI,
                                      SourceLocation(), SourceLocation());
      }
    }
  return Cond;
}
Stmt *StructuredStmtBuilder::emitTerminator(BasicBlock *BB,
                                            const Region *Rgn) {
  Instruction *T = BB->getTerminator();
  if (auto *RI = dyn_cast<ReturnInst>(T))
    return ReturnStmt::Create(*AST, SourceLocation(),
                              Exprs->retVal(RI->getReturnValue(), *Scope),
                              nullptr);
  if (isa<UnreachableInst>(T))
    return nullptr;
  auto loopTransfer = [&](BasicBlock *Target) -> Stmt * {
    if (ActiveLoops.empty())
      return nullptr;
    Region *Loop = ActiveLoops.back();
    if (Target == Loop->Follow)
      return new (*AST) BreakStmt(SourceLocation());
    if (Target == Loop->Header)
      return new (*AST) ContinueStmt(SourceLocation());
    if (Target != Loop->Latch)
      return nullptr;
    for (Instruction &I : *Target) {
      if (I.isTerminator() || isa<PHINode>(I) || isa<DbgInfoIntrinsic>(I) ||
          ForClaimed.contains(&I))
        continue;
      if (Loop->ForShape && !I.mayHaveSideEffects())
        continue;
      if (Loop->Kind == RegionKind::Loop)
        return gotoTo(Target);
      return nullptr;
    }
    // A while-latch that also leaves the loop prints its exit test at the
    // end of the body; `continue` would jump past it (yaml's block-map
    // loop, whose `BLOCK_MAP_END` arm only clears the keep-going flag).
    if (latchTestsExit(*Loop))
      return gotoTo(Target);
    return new (*AST) ContinueStmt(SourceLocation());
  };
  auto inlineLoopFollowIf = [&](BasicBlock *Target) -> Stmt * {
    if (ActiveLoops.empty())
      return nullptr;
    Region *Loop = ActiveLoops.back();
    Region *Nested = regionOf(Target);
    auto *BI = dyn_cast<BranchInst>(Target->getTerminator());
    if (!Nested || Nested->Kind != RegionKind::If || Nested->Degraded ||
        Nested->Follow != Loop->Follow || !BI || !BI->isConditional())
      return nullptr;
    if (Nested->InlineLoopFollowBody)
      return Nested->InlineLoopFollowBody;
    if (Emitted.contains(Target))
      return gotoTo(Target);

    for (Instruction &I : *Target)
      if (!I.isTerminator() && !isa<PHINode>(I) &&
          !isa<DbgInfoIntrinsic>(I) && I.mayHaveSideEffects() &&
          !ForClaimed.contains(&I))
        return nullptr;

    SmallPtrSet<BasicBlock *, 8> Consumed;
    auto transfer = [&](BasicBlock *Start) -> Stmt * {
      BasicBlock *Current = Start;
      SmallPtrSet<BasicBlock *, 8> Seen;
      while (Current && Seen.insert(Current).second) {
        if (Stmt *S = loopTransfer(Current)) {
          if (Current != Loop->Follow)
            Consumed.insert(Current);
          return S;
        }
        if (pred_size(Current) != 1)
          return nullptr;
        auto *Edge = dyn_cast<BranchInst>(Current->getTerminator());
        if (!Edge || !Edge->isUnconditional())
          return nullptr;
        for (Instruction &I : *Current)
          if (!I.isTerminator() && !isa<PHINode>(I) &&
              !isa<DbgInfoIntrinsic>(I) && !ForClaimed.contains(&I))
            return nullptr;
        Consumed.insert(Current);
        Current = Edge->getSuccessor(0);
      }
      return nullptr;
    };

    Stmt *Then = transfer(BI->getSuccessor(0));
    Stmt *Else = transfer(BI->getSuccessor(1));
    if (!Then || !Else)
      return nullptr;
    for (BasicBlock *Member : Nested->Members)
      if (Member != Target && Member != Nested->Follow &&
          !Consumed.contains(Member))
        return nullptr;

    SmallVector<Stmt *, 8> Body;
    emitBlockStmts(Target, Body);
    Body.push_back(IfStmt::Create(
        *AST, SourceLocation(), IfStatementKind::Ordinary, nullptr, nullptr,
        Exprs->cond(BI->getCondition(), *Scope), SourceLocation(),
        SourceLocation(), Then, SourceLocation(), Else));
    Emitted.insert(Target);
    for (BasicBlock *Member : Consumed)
      Emitted.insert(Member);
    CompoundStmt *Inline = CompoundStmt::Create(
        *AST, Body, FPOptionsOverride(), SourceLocation(), SourceLocation());
    Nested->InlineLoopFollowBody = Inline;
    if (NeededLabels.contains(Target))
      return new (*AST) LabelStmt(SourceLocation(), labelFor(Target), Inline);
    return Inline;
  };
  auto loopTrampolineTransfer = [&](BasicBlock *Target) -> Stmt * {
    if (ActiveLoops.empty() || pred_size(Target) != 1)
      return nullptr;
    for (Instruction &I : *Target)
      if (!I.isTerminator() && !isa<PHINode>(I) &&
          !isa<DbgInfoIntrinsic>(I))
        return nullptr;
    auto *Edge = dyn_cast<BranchInst>(Target->getTerminator());
    if (!Edge || !Edge->isUnconditional())
      return nullptr;
    Stmt *Transfer = loopTransfer(Edge->getSuccessor(0));
    if (Stmt *Nested = inlineLoopFollowIf(Edge->getSuccessor(0))) {
      Emitted.insert(Target);
      return Nested;
    }
    if (Transfer)
      Emitted.insert(Target);
    return Transfer;
  };

  if (auto *BI = dyn_cast<BranchInst>(T)) {
    if (BI->isUnconditional()) {
      BasicBlock *S = BI->getSuccessor(0);
      for (Instruction &I : *BB)
        if (auto *St = dyn_cast<StoreInst>(&I)) {
          auto It = ReturnStoreFollows.find(St);
          if (It != ReturnStoreFollows.end() && It->second == S)
            return ReturnStmt::Create(
                *AST, SourceLocation(),
                Exprs->retVal(It->first->getValueOperand(), *Scope), nullptr);
        }
      if (Rgn && !Rgn->Degraded) {
        // A non-latch edge back to the header is a source-level continue;
        // in a for-loop, Clang routes it through the emitted increment.
        if (isLoopKind(Rgn->Kind) && S == Rgn->Header &&
            BB != Rgn->Latch)
          return new (*AST) ContinueStmt(SourceLocation());
        // Edges reaching an outer construct's exit stay gotos (membership
        // does not prove lexical containment).
        if ((isLoopKind(Rgn->Kind) || Rgn->Kind == RegionKind::Switch) &&
            S == Rgn->Follow)
          return new (*AST) BreakStmt(SourceLocation());
        // The latch's backedge is implicit in the loop construct.
        if (isLoopKind(Rgn->Kind) && S == Rgn->Header)
          return nullptr;
      }
      if (Stmt *Transfer = loopTransfer(S))
        return Transfer;
      if (Stmt *Nested = inlineLoopFollowIf(S))
        return Nested;
      if (Stmt *Transfer = loopTrampolineTransfer(S))
        return Transfer;
      return gotoTo(S);
    }
    // Conditional leaf: express each arm as a control statement or let it
    // flow linearly. emit-c flattens `if (c) {..} else { break; }` to
    // `if (!c) break;`; we produce the same AST shape directly.
    BasicBlock *TS = BI->getSuccessor(0), *FS = BI->getSuccessor(1);
    auto arm = [&](BasicBlock *S) -> Stmt * {
      if (TS != FS)
        if (StoreInst *Store = returnStoreForEdge(S, BB))
          return ReturnStmt::Create(
              *AST, SourceLocation(),
              Exprs->retVal(Store->getValueOperand(), *Scope), nullptr);
      if (Rgn && !Rgn->Degraded) {
        // Same rule as the unconditional edge: break only when the arm
        // exits the construct it is lexically emitted inside.
        if (isLoopKind(Rgn->Kind) && S == Rgn->Header &&
            BB != Rgn->Latch)
          return new (*AST) ContinueStmt(SourceLocation());
        if ((isLoopKind(Rgn->Kind) || Rgn->Kind == RegionKind::Switch) &&
            S == Rgn->Follow)
          return new (*AST) BreakStmt(SourceLocation());
      }
      if (Stmt *Transfer = loopTransfer(S))
        return Transfer;
      if (Stmt *Nested = inlineLoopFollowIf(S))
        return Nested;
      if (Stmt *Transfer = loopTrampolineTransfer(S))
        return Transfer;
      return gotoTo(S);
    };
    Stmt *TA = arm(TS), *FA = arm(FS);
    if (!TA && !FA)
      return nullptr;
    if (!FA)
      return IfStmt::Create(*AST, SourceLocation(), IfStatementKind::Ordinary,
                            nullptr, nullptr,
                            Exprs->cond(BI->getCondition(), *Scope),
                            SourceLocation(), SourceLocation(), TA,
                            SourceLocation(), nullptr);
    if (!TA)
      return IfStmt::Create(*AST, SourceLocation(), IfStatementKind::Ordinary,
                            nullptr, nullptr,
                            inverted(BI->getCondition()), SourceLocation(),
                            SourceLocation(), FA, SourceLocation(), nullptr);
    return IfStmt::Create(*AST, SourceLocation(), IfStatementKind::Ordinary,
                          nullptr, nullptr,
                          Exprs->cond(BI->getCondition(), *Scope),
                          SourceLocation(), SourceLocation(), TA,
                          SourceLocation(), FA);
  }

  if (auto *SI = dyn_cast<SwitchInst>(T)) {
    // Unannotated switch: goto-style dispatch (same as GotoStmtBuilder).
    Expr *CondE = Exprs->cond(SI->getCondition(), *Scope);
    QualType CT = CondE ? CondE->getType() : AST->IntTy;
    CondE = widenSwitchCond(CondE, CT, SI);
    SwitchStmt *SW = SwitchStmt::Create(*AST, nullptr, nullptr, CondE,
                                        SourceLocation(), SourceLocation());
    SmallVector<Stmt *, 8> Cases;
    for (auto &Case : SI->cases()) {
      Expr *LH = caseValue(Case.getCaseValue(), CT);
      CaseStmt *CS = CaseStmt::Create(*AST, LH, nullptr, SourceLocation(),
                                      SourceLocation(), SourceLocation());
      CS->setSubStmt(gotoTo(Case.getCaseSuccessor()));
      Cases.push_back(CS);
    }
    if (BasicBlock *Def = SI->getDefaultDest())
      Cases.push_back(new (*AST)
                          DefaultStmt(SourceLocation(), SourceLocation(),
                                      gotoTo(Def)));
    SW->setBody(CompoundStmt::Create(*AST, Cases, FPOptionsOverride(),
                                     SourceLocation(), SourceLocation()));
    return SW;
  }

  // An invoke is its call inside a try, then the normal edge.
  if (auto *II = dyn_cast<InvokeInst>(T)) {
    SmallVector<Stmt *, 2> Body;
    if (Stmt *Try = tryTry(II))
      Body.push_back(Try);
    else if (Stmt *Call = Exprs->instr(*II, *Scope))
      Body.push_back(Call);
    Body.push_back(gotoTo(II->getNormalDest()));
    return CompoundStmt::Create(*AST, Body, FPOptionsOverride(),
                                SourceLocation(), SourceLocation());
  }
  // A catch funclet returns to its continuation in the parent.
  if (auto *CR = dyn_cast<CatchReturnInst>(T))
    return gotoTo(CR->getSuccessor());
  // A cleanup that finishes while unwinding continues the unwind: inside
  // the catch-all its try spells, that is a rethrow.
  if (isa<CleanupReturnInst>(T) || isa<ResumeInst>(T)) {
    if (!Ctx.isCPlusPlus())
      return nullptr;
    return new (*AST) CXXThrowExpr(nullptr, AST->VoidTy, SourceLocation(),
                                   /*IsThrownVariableInScope=*/false);
  }

  // callbr/indirectbr and friends: emit a null statement; leaves the
  // output compilable until those terminators get real lowering.
  return new (*AST) NullStmt(SourceLocation(), false);
}

void StructuredStmtBuilder::emitMembers(
    const Region &R, const SmallPtrSetImpl<BasicBlock *> &Set,
    SmallVectorImpl<Stmt *> &Out) {
  // A while annotation can still describe a canonical for loop after
  // optimization. Discover its init/step before the preheader is emitted.
  for (auto &KV : Regions) {
    Region *Loop = KV.second.get();
    if (Loop->Kind == RegionKind::While && !Loop->Degraded)
      prepareForLoop(*Loop);
  }
  for (BasicBlock *BB : Blocks) {
    // EH dispatch and handler blocks print inside their invoke's try.
    if (!Set.contains(BB) || EHClaimed.contains(BB))
      continue;
    bool DeferIntoLoop = false;
    for (auto &KV : Regions) {
      Region *Loop = KV.second.get();
      if ((Loop->Kind != RegionKind::Loop && !Loop->ForShape) ||
          Loop->Degraded || !Loop->Preheader ||
          !Set.contains(Loop->Preheader) || Emitted.contains(Loop->Preheader) ||
          !Loop->Members.contains(BB))
        continue;
      auto BlockIt = llvm::find(Blocks, BB);
      auto PreheaderIt = llvm::find(Blocks, Loop->Preheader);
      if (BlockIt != Blocks.end() && PreheaderIt > BlockIt) {
        DeferIntoLoop = true;
        break;
      }
    }
    if (DeferIntoLoop)
      continue;
    Region *Nested = regionOf(BB);
    Region *PreheaderLoop = nullptr;
    for (auto &KV : Regions) {
      Region *Candidate = KV.second.get();
      if ((Candidate->Kind == RegionKind::Loop || Candidate->ForShape) &&
          Candidate->Preheader == BB && !Candidate->Degraded &&
          Set.contains(Candidate->Header)) {
        PreheaderLoop = Candidate;
        break;
      }
    }
    if (PreheaderLoop) {
      prepareForLoop(*PreheaderLoop);
      if (!Emitted.insert(BB).second)
        continue;
      // The loop header prints right after this preheader.
      if (PreheaderLoop->ForShape || PreheaderLoop->Kind == RegionKind::For)
        if (PreheaderLoop->ForInitStore)
          ForClaimed.insert(PreheaderLoop->ForInitStore);
      bool Labeled = NeededLabels.contains(BB);
      size_t Start = Out.size();
      emitBlockStmts(BB, Out);
      if (Labeled) {
        SmallVector<Stmt *, 8> Inner(Out.begin() + Start, Out.end());
        Out.resize(Start);
        CompoundStmt *CS =
            CompoundStmt::Create(*AST, Inner, FPOptionsOverride(),
                                 SourceLocation(), SourceLocation());
        Out.push_back(new (*AST) LabelStmt(SourceLocation(), labelFor(BB), CS));
      }
      Out.push_back(emitRegionHeader(*PreheaderLoop, &R));
      continue;
    }
    if (BB == R.Header || BB == R.Latch)
      continue; // header/latch code is consumed by the construct
    // Each block prints once per function: nested if regions sharing one
    // follow all claim the shared tail.
    if (Nested && !Nested->Degraded) {
      if (!Emitted.insert(BB).second)
        continue;
      Out.push_back(emitRegionHeader(*Nested, &R));
      continue;
    }
    if (!Emitted.insert(BB).second)
      continue;
    bool Labeled = NeededLabels.contains(BB);
    size_t Start = Out.size();
    emitBlockStmts(BB, Out);
    if (Stmt *T = emitTerminator(BB, &R))
      Out.push_back(T);
    if (Labeled) {
      // Wrap this block's emitted statements in a compound so the label
      // always labels a statement.
      SmallVector<Stmt *, 8> Inner(Out.begin() + Start, Out.end());
      Out.resize(Start);
      CompoundStmt *CS =
          CompoundStmt::Create(*AST, Inner, FPOptionsOverride(),
                               SourceLocation(), SourceLocation());
      Out.push_back(new (*AST) LabelStmt(SourceLocation(), labelFor(BB), CS));
    }
  }
}


/// Instructions of BB whose value the already-emitted condition
/// expression reads by name. Emitting those again would run them after
/// the test, so callers skip exactly this set — not the whole dataflow
/// cone, most of which has no inline spelling in Cond.
SmallPtrSet<Instruction *, 8>
StructuredStmtBuilder::condFeeds(Expr *Cond, BasicBlock *BB) {
  SmallPtrSet<Instruction *, 8> Feeds;
  if (!Cond || !BB)
    return Feeds;
  // Names of locals bound to instructions of BB.
  DenseMap<const IdentifierInfo *, Instruction *> ByName;
  for (Instruction &I : *BB) {
    if (auto *VD = dyn_cast_or_null<VarDecl>(Ctx.lookupDecl(&I)))
      if (const IdentifierInfo *II = VD->getIdentifier())
        ByName[II] = &I;
  }
  if (ByName.empty())
    return Feeds;
  // Walk the emitted expression for DeclRefExprs naming those locals.
  SmallVector<Stmt *, 32> Work{Cond};
  SmallPtrSet<const Stmt *, 32> Seen;
  while (!Work.empty()) {
    Stmt *S = Work.pop_back_val();
    if (!S || !Seen.insert(S).second)
      continue;
    if (auto *DR = dyn_cast<DeclRefExpr>(S)) {
      auto It = ByName.find(DR->getDecl()->getIdentifier());
      if (It != ByName.end())
        Feeds.insert(It->second);
      continue;
    }
    for (Stmt *C : S->children())
      Work.push_back(C);
  }
  return Feeds;
}

Stmt *StructuredStmtBuilder::emitIf(Region &R, const Region *Outer) {
  auto *BI = dyn_cast<BranchInst>(R.Header->getTerminator());
  if (!BI || !BI->isConditional()) {
    // Degenerate annotation: emit the block flat.
    SmallVector<Stmt *, 8> BS;
    emitBlockStmts(R.Header, BS);
    emitMembers(R, R.Members, BS);
    if (Stmt *T = emitTerminator(R.Header, Outer))
      BS.push_back(T);
    return CompoundStmt::Create(*AST, BS, FPOptionsOverride(),
                                SourceLocation(), SourceLocation());
  }
  BasicBlock *TS = BI->getSuccessor(0), *FS = BI->getSuccessor(1);
  auto armMembers = [&](BasicBlock *Arm) {
    SmallPtrSet<BasicBlock *, 8> Out;
    // Blocks the arm's entry dominates run only after it: without the
    // entry among the members (fmt's `%` arm, whose switch the annotation
    // left outside) the arm is a jump, not a fall into a case body.
    if (Arm == R.Follow || !R.Members.contains(Arm))
      return Out;
    Out.insert(Arm);
    for (BasicBlock *BB : Blocks)
      if (BB != Arm && R.Members.contains(BB) && DT->dominates(Arm, BB))
        Out.insert(BB);
    return Out;
  };
  SmallPtrSet<BasicBlock *, 8> TArm = armMembers(TS);
  SmallPtrSet<BasicBlock *, 8> FArm = armMembers(FS);
  // Tail-duplicated joins: a block reachable from both arms (a shared
  // successor the pass duplicated per predecessor) would emit once per
  // arm and redefine its label. Keep it in the arm that dominates it
  // and drop it from the other; control reaches it through the kept
  // copy's fallthrough.
  for (BasicBlock *BB : Blocks) {
    if (!TArm.contains(BB) || !FArm.contains(BB))
      continue;
    bool TDominates = DT->dominates(TS, BB);
    bool FDominates = DT->dominates(FS, BB);
    if (TDominates && !FDominates)
      FArm.erase(BB);
    else if (FDominates && !TDominates)
      TArm.erase(BB);
    else
      FArm.erase(BB);
  }

  // Folded compound conditions: an "sc" member whose successors split the
  // same way as the header folds into the condition. `A && B` when the
  // member's true successor is the partner/true arm and false is the
  // region false arm; `A || B` mirrored.
  Expr *C = Exprs->cond(BI->getCondition(), *Scope);
  for (BasicBlock *SC : Blocks) {
    auto It = ScTags.find(SC);
    if (It == ScTags.end())
      continue;
    BasicBlock *Partner = It->second.Partner;
    if (!Partner || !R.Members.contains(SC))
      continue;
    auto *SBI = dyn_cast<BranchInst>(SC->getTerminator());
    if (!SBI || !SBI->isConditional())
      continue;
    BasicBlock *S0 = SBI->getSuccessor(0), *S1 = SBI->getSuccessor(1);
    Expr *SCnd = Exprs->cond(SBI->getCondition(), *Scope);
    if (S0 == TS && S1 == FS)
      continue; // identical split: nothing to fold
    if (S1 == FS && (TArm.contains(S0) || S0 == TS))
      C = clang::BinaryOperator::Create(*AST, C, SCnd, BO_LAnd, AST->BoolTy,
                                 VK_PRValue, OK_Ordinary, SourceLocation(),
                                 FPOptionsOverride());
    else if (S0 == TS && (FArm.contains(S1) || S1 == FS))
      C = clang::BinaryOperator::Create(*AST, C, SCnd, BO_LOr, AST->BoolTy,
                                 VK_PRValue, OK_Ordinary, SourceLocation(),
                                 FPOptionsOverride());
  }

  // The header's leaf statements run before the branch: emit them ahead
  // of the if. Without this an if-region header that computes values
  // (spdlog-gcc-o0 @sub_140145C40: loads that feed both the test and
  // later blocks) silently loses them. Nothing is skipped: instr()
  // returns null for operands the condition folded inline, while a
  // multi-use operand emits its temp assignment here.
  SmallVector<Stmt *, 8> Head;
  emitBlockStmts(R.Header, Head);
  auto withHead = [&](Stmt *S) -> Stmt * {
    if (Head.empty())
      return S;
    Head.push_back(S);
    return CompoundStmt::Create(*AST, Head, FPOptionsOverride(),
                                SourceLocation(), SourceLocation());
  };
  auto activeLoopTransfer = [&](BasicBlock *Target) -> Stmt * {
    if (ActiveLoops.empty())
      return nullptr;
    Region *Loop = ActiveLoops.back();
    if (Target == Loop->Follow)
      return new (*AST) BreakStmt(SourceLocation());
    if (Target == Loop->Header)
      return new (*AST) ContinueStmt(SourceLocation());
    if (Target != Loop->Latch)
      return nullptr;
    for (Instruction &I : *Loop->Latch) {
      if (I.isTerminator() || isa<PHINode>(I) || isa<DbgInfoIntrinsic>(I) ||
          ForClaimed.contains(&I))
        continue;
      if (Loop->ForShape && !I.mayHaveSideEffects())
        continue;
      return gotoTo(Target);
    }
    if (latchTestsExit(*Loop))
      return gotoTo(Target);
    return new (*AST) ContinueStmt(SourceLocation());
  };
  auto emitArm = [&](BasicBlock *Arm,
                     const SmallPtrSetImpl<BasicBlock *> &Mem) -> Stmt * {
    if (!ActiveLoops.empty() && Arm != R.Follow && pred_size(Arm) == 1) {
      bool Empty = true;
      for (Instruction &I : *Arm)
        if (!I.isTerminator() && !isa<PHINode>(I) &&
            !isa<DbgInfoIntrinsic>(I)) {
          Empty = false;
          break;
        }
      auto *Edge = dyn_cast<BranchInst>(Arm->getTerminator());
      if (Empty && Edge && Edge->isUnconditional())
        if (Stmt *Transfer = activeLoopTransfer(Edge->getSuccessor(0))) {
          Emitted.insert(Arm);
          return Transfer;
        }
    }
    if (Stmt *Transfer = activeLoopTransfer(Arm))
      return Transfer;
    // Even the follow is a jump: it is not always the next statement.
    if (Arm == R.Follow)
      return gotoTo(Arm);
    // An arm that leaves the region somewhere other than the follow is a
    // jump: dropping it would fall through into the follow instead.
    if (Mem.empty())
      return gotoTo(Arm);
    SmallVector<Stmt *, 8> SS;
    emitMembers(R, Mem, SS);
    if (SS.size() == 1)
      return SS.front();
    return CompoundStmt::Create(*AST, SS, FPOptionsOverride(),
                                SourceLocation(), SourceLocation());
  };

  Stmt *Then = emitArm(TS, TArm);
  Stmt *Else = emitArm(FS, FArm);

  // `else` arm is a bare break/continue/return-shaped single jump: emit-c
  // flattens to `if (!c) <jump>;` and un-nests the then-arm. In AST terms
  // the parent region emits `IfStmt(!c, jump)` followed by the then-arm's
  // statements. We express that here by returning a CompoundStmt when the
  // else is a lone jump and the then side is a multi-statement block —
  // but only the flattening that changes AST shape matters: swap the
  // condition so `if (!c) elseJump` and the then-arm runs linearly. The
  // caller (emitMembers) sees regions as one statement, so we return a
  // compound with [if(!c) jump, then-stmts...] to match emit-c's text.
  bool ElseSingleJump =
      Else && (isa<BreakStmt>(Else) || isa<ContinueStmt>(Else) ||
               isa<ReturnStmt>(Else) || isa<GotoStmt>(Else));
  if (ElseSingleJump && Then && isa<CompoundStmt>(Then)) {
    SmallVector<Stmt *, 8> Flat;
    Flat.push_back(IfStmt::Create(*AST, SourceLocation(),
                                  IfStatementKind::Ordinary, nullptr,
                                  nullptr, inverted(BI->getCondition()),
                                  SourceLocation(), SourceLocation(), Else,
                                  SourceLocation(), nullptr));
    for (Stmt *S : cast<CompoundStmt>(Then)->body())
      Flat.push_back(S);
    return withHead(CompoundStmt::Create(*AST, Flat, FPOptionsOverride(),
                                         SourceLocation(), SourceLocation()));
  }

  if (!Then && Else) {
    // Guard-only arm on the false edge: `if (!c) { else }`.
    return withHead(IfStmt::Create(
        *AST, SourceLocation(), IfStatementKind::Ordinary, nullptr, nullptr,
        inverted(BI->getCondition()), SourceLocation(), SourceLocation(),
        Else, SourceLocation(), nullptr));
  }
  if (!Then)
    Then = new (*AST) NullStmt(SourceLocation());
  return withHead(IfStmt::Create(*AST, SourceLocation(),
                                 IfStatementKind::Ordinary, nullptr, nullptr,
                                 C, SourceLocation(), SourceLocation(),
                                 Then, SourceLocation(), Else));
}

/// Match `init; while(cond refs v) {...; v=v+k}` and claim the pieces.
/// Mirrors structure::refine_for: init is the preheader's tail store into
/// the IV slot, step is the latch's tail `store (add|sub (load IV), k)`
/// into the same slot, and the header icmp must reference a load of IV.
Stmt *StructuredStmtBuilder::tryForPieces(Region &R, Expr *&Step) {
  Step = nullptr;
  BasicBlock *Pre = nullptr;
  for (BasicBlock *P : predecessors(R.Header)) {
    if (R.Members.contains(P))
      continue;
    auto *BI = dyn_cast<BranchInst>(P->getTerminator());
    if (!BI || !BI->isUnconditional() || BI->getSuccessor(0) != R.Header)
      continue;
    if (Pre)
      return nullptr; // ambiguous preheader
    Pre = P;
  }
  if (!Pre || !R.Latch)
    return nullptr;
  // Every other edge back to the header prints as `continue`, which runs
  // the step: a block that jumps there itself (fmt's parser storing the
  // resumed position into the IV) would step once more than the binary.
  for (BasicBlock *P : predecessors(R.Header))
    if (P != Pre && P != R.Latch)
      return nullptr;
  R.Preheader = Pre;

  auto lastStore = [](BasicBlock *BB) -> StoreInst * {
    for (Instruction &I : llvm::reverse(*BB)) {
      if (I.isTerminator())
        continue;
      if (isa<DbgInfoIntrinsic>(I))
        continue;
      return dyn_cast<StoreInst>(&I);
    }
    return nullptr;
  };
  StoreInst *StepStore = lastStore(R.Latch);
  auto *HBI = dyn_cast<BranchInst>(R.Header->getTerminator());
  ICmpInst *Cmp =
      (HBI && HBI->isConditional()) ? dyn_cast<ICmpInst>(HBI->getCondition())
                                    : nullptr;
  if (!StepStore || !Cmp)
    return nullptr;
  auto *Upd = dyn_cast<llvm::BinaryOperator>(StepStore->getValueOperand());
  if (!Upd || (Upd->getOpcode() != Instruction::Add &&
               Upd->getOpcode() != Instruction::Sub))
    return nullptr;
  Value *IV = StepStore->getPointerOperand();
  auto *StepLd = dyn_cast<LoadInst>(Upd->getOperand(0));
  if (!StepLd || StepLd->getPointerOperand() != IV)
    return nullptr;
  // The step is the latch's only effect: another store there (the pointer
  // twin of the IV, lua's upvalue scan) would be lost from the `for` header.
  for (Instruction &I : *R.Latch)
    if (&I != StepStore && !I.isTerminator() && I.mayHaveSideEffects() &&
        !isa<DbgInfoIntrinsic>(I))
      return nullptr;
  StoreInst *InitStore = nullptr;
  for (Instruction &I : *Pre)
    if (auto *Store = dyn_cast<StoreInst>(&I);
        Store && Store->getPointerOperand() == IV) {
      if (InitStore)
        return nullptr;
      InitStore = Store;
    }
  if (!InitStore)
    return nullptr;

  bool RefsIV = false;
  SmallPtrSet<const Value *, 8> Seen;
  SmallVector<const Value *, 8> Work;
  for (Value *Op : Cmp->operands())
    Work.push_back(Op);
  while (!Work.empty() && !RefsIV) {
    const Value *V = Work.pop_back_val();
    if (!Seen.insert(V).second)
      continue;
    if (auto *L = dyn_cast<LoadInst>(V)) {
      RefsIV |= L->getPointerOperand() == IV;
      continue;
    }
    if (auto *I = dyn_cast<Instruction>(V))
      if (I->getParent() == R.Header && !I->mayHaveSideEffects())
        for (const Use &Op : I->operands())
          Work.push_back(Op.get());
  }
  if (!RefsIV)
    return nullptr;

  R.ForInitStore = InitStore;
  R.ForStepStore = StepStore;
  // IV is the induction slot's alloca: its value() is `&iv`; the init and
  // step write the variable itself.
  Expr *IVe = Exprs->value(IV, *Scope);
  if (auto *AddrOf = dyn_cast<clang::UnaryOperator>(IVe);
      AddrOf && AddrOf->getOpcode() == UO_AddrOf)
    IVe = AddrOf->getSubExpr();
  Expr *InitE = Exprs->value(InitStore->getValueOperand(), *Scope);
  QualType T = IVe->getType();
  Stmt *Init = clang::BinaryOperator::Create(*AST, IVe, InitE, BO_Assign, T,
                                      VK_PRValue, OK_Ordinary,
                                      SourceLocation(), FPOptionsOverride());
  if (auto *StepAmount = dyn_cast<ConstantInt>(Upd->getOperand(1));
      StepAmount && StepAmount->isOne() &&
      (Upd->getOpcode() == Instruction::Add ||
       Upd->getOpcode() == Instruction::Sub)) {
    Step = clang::UnaryOperator::Create(
        *AST, IVe, Upd->getOpcode() == Instruction::Add ? UO_PreInc
                                                        : UO_PreDec,
        T, VK_PRValue, OK_Ordinary, SourceLocation(), false,
        FPOptionsOverride());
  } else {
    Expr *Amount = Exprs->value(Upd->getOperand(1), *Scope);
    Step = clang::CompoundAssignOperator::Create(
        *AST, IVe, Amount,
        Upd->getOpcode() == Instruction::Add ? BO_AddAssign : BO_SubAssign, T,
        VK_PRValue, OK_Ordinary, SourceLocation(), FPOptionsOverride(), T, T);
  }
  return Init;
}
void StructuredStmtBuilder::prepareForLoop(Region &R) {
  // A degraded loop prints as labels and gotos: claiming its init and step
  // stores for a `for` header that never prints would drop them.
  if (R.ForPiecesAttempted || R.Degraded ||
      (R.Kind != RegionKind::For && R.Kind != RegionKind::Loop &&
       R.Kind != RegionKind::While))
    return;
  R.ForInit = tryForPieces(R, R.ForStep);
  R.ForPiecesAttempted = true;
  // A While descriptor can still have canonical for-loop pieces: the
  // structured CFG shape, not the original spelling, determines this.
  R.ForShape = (R.Kind == RegionKind::Loop || R.Kind == RegionKind::While) &&
               R.ForInit && R.ForStep;
}


bool StructuredStmtBuilder::endsTerminal(ArrayRef<Stmt *> SS) {
  if (SS.empty())
    return false;
  Stmt *Last = SS.back();
  return isa<ReturnStmt, BreakStmt, ContinueStmt, GotoStmt>(Last);
}

Stmt *StructuredStmtBuilder::emitLoop(Region &R, const Region *Outer) {
  ActiveLoops.push_back(&R);
  Expr *Cond = nullptr;
  Expr *Step = nullptr;
  Stmt *Init = nullptr;
  SmallVector<Stmt *, 8> Body;
  SmallVector<Stmt *, 8> LatchBody;
  // A latch ending in an invoke (`++it` of a range-for over a container
  // with cleanups) makes its call there; the normal edge is the backedge.
  auto emitLatchInvoke = [&](BasicBlock *Latch, SmallVectorImpl<Stmt *> &Out) {
    auto *II = dyn_cast<InvokeInst>(Latch->getTerminator());
    if (!II)
      return;
    if (Stmt *Try = tryTry(II))
      Out.push_back(Try);
    else if (Stmt *Call = Exprs->instr(*II, *Scope))
      Out.push_back(Call);
  };
  // Header temporaries named by the condition are assigned in the condition
  // itself so they are refreshed before every test, including the first.
  SmallVector<Expr *, 8> ConditionSeeds;

  prepareForLoop(R);
  Init = R.ForInit;
  Step = R.ForStep;
  if (R.ForInitStore && (R.Kind == RegionKind::For || R.ForShape)) {
    // A preheader printed elsewhere already ran the init statement.
    if (!ForClaimed.contains(R.ForInitStore))
      Init = nullptr;
    ForClaimed.insert(R.ForStepStore);
  }

  if (R.Kind == RegionKind::DoWhile) {
    // Body first, test last: condition comes from the latch's conditional
    // branch (continue edge -> header). For do-while, the latch branches
    // back to header when the condition is TRUE (continue), so the emitted
    // do-while condition is the *negation* of the latch's branch condition
    // when the true arm goes to the header.
    auto *BI = dyn_cast<BranchInst>(R.Latch->getTerminator());
    if (BI && BI->isConditional()) {
      // If the true arm goes to header, the condition is negated
      BasicBlock *TrueSucc = BI->getSuccessor(0);
      BasicBlock *FalseSucc = BI->getSuccessor(1);
      if (TrueSucc == R.Header) {
        // True arm continues -> negate
        Expr *RawCond = condOf(BI, R.Header);
        Cond = clang::UnaryOperator::Create(*AST, RawCond, clang::UO_LNot,
                                     RawCond->getType(), VK_PRValue,
                                     OK_Ordinary, SourceLocation(),
                                     false, FPOptionsOverride());
      } else {
        // False arm continues -> use as-is
        Cond = condOf(BI, R.Header);
      }
    } else {
      Cond = IntegerLiteral::Create(*AST, APInt(32, 1), AST->IntTy,
                                    SourceLocation());
    }
    // Header and latch leaf code belong to the body; latch code sits at
    // the end (this includes the increment).
    emitBlockStmts(R.Header, Body);
    for (BasicBlock *BB : Blocks) {
      if (!R.Members.contains(BB) || BB == R.Header || BB == R.Latch)
        continue;
      if (Region *Nested = regionOf(BB); Nested && !Nested->Degraded) {
        if (!Emitted.insert(BB).second)
          continue;
        Body.push_back(emitRegionHeader(*Nested, &R));
        continue;
      }
      if (!Emitted.insert(BB).second)
        continue;
      if (NeededLabels.contains(BB))
        Body.push_back(new (*AST)
                           LabelStmt(SourceLocation(), labelFor(BB),
                                     new (*AST) NullStmt(SourceLocation())));
      emitBlockStmts(BB, Body);
      if (Stmt *T = emitTerminator(BB, &R))
        Body.push_back(T);
    }
    // The latch may already have printed through an overlapping region's
    // arm; skip it then, otherwise its label is defined twice.
    if (Emitted.insert(R.Latch).second) {
      if (NeededLabels.contains(R.Latch))
        Body.push_back(new (*AST)
                           LabelStmt(SourceLocation(), labelFor(R.Latch),
                                     new (*AST) NullStmt(SourceLocation())));
      emitBlockStmts(R.Latch, Body);
    }
    Stmt *B = CompoundStmt::Create(*AST, Body, FPOptionsOverride(),
                                   SourceLocation(), SourceLocation());
    Stmt *Loop = new (*AST) DoStmt(B, Cond, SourceLocation(), SourceLocation(),
                                   SourceLocation());
    ActiveLoops.pop_back();
    return Loop;
  }

  // Generic loops run until an explicit break; other loop kinds test at the header.
  auto *BI = dyn_cast<BranchInst>(R.Header->getTerminator());
  // `while (c)` evaluates only `c` before the body. The header runs its
  // whole block before the test, so a header statement that does not feed
  // the condition (a call, a store, a value used past the test) must stay
  // ahead of it: emit `while (1) { header; if (!c) break; ... }` instead.
  bool TestOnly = true;
  if (R.Kind != RegionKind::Loop && BI && BI->isConditional()) {
    SmallPtrSet<Instruction *, 8> Feeds;
    SmallVector<Instruction *, 8> Work;
    if (auto *C = dyn_cast<Instruction>(BI->getCondition());
        C && C->getParent() == R.Header)
      Work.push_back(C);
    while (!Work.empty()) {
      Instruction *I = Work.pop_back_val();
      if (!Feeds.insert(I).second)
        continue;
      for (Use &Op : I->operands())
        if (auto *OI = dyn_cast<Instruction>(Op.get());
            OI && OI->getParent() == R.Header && !isa<PHINode>(OI))
          Work.push_back(OI);
    }
    for (Instruction &I : *R.Header) {
      if (I.isTerminator() || isa<PHINode>(I) || isa<DbgInfoIntrinsic>(&I) ||
          ForClaimed.contains(&I))
        continue;
      if (!Feeds.contains(&I) || I.mayWriteToMemory())
        TestOnly = false;
    }
  }
  // The successor that reaches the latch without passing the header again
  // continues the loop. The region's follow and members can both miss the
  // exit edge (an inner loop exiting to the outer loop's latch, which the
  // outer iteration leads back here from).
  auto ReachesLatch = [&](BasicBlock *From) {
    if (!R.Latch)
      return false;
    SmallPtrSet<BasicBlock *, 16> Seen;
    SmallVector<BasicBlock *, 16> Work{From};
    while (!Work.empty()) {
      BasicBlock *BB = Work.pop_back_val();
      if (BB == R.Latch)
        return true;
      if (BB == R.Header || !Seen.insert(BB).second)
        continue;
      for (BasicBlock *Succ : successors(BB))
        Work.push_back(Succ);
    }
    return false;
  };
  BasicBlock *Cont = nullptr;
  if (R.Kind != RegionKind::Loop && BI && BI->isConditional()) {
    BasicBlock *S0 = BI->getSuccessor(0), *S1 = BI->getSuccessor(1);
    bool L0 = ReachesLatch(S0), L1 = ReachesLatch(S1);
    Cont = L0 != L1 ? (L0 ? S0 : S1) : (S0 == R.Follow ? S1 : S0);
    // `while (c) body` leaves to the code after the loop: an exit edge to
    // another block needs the header inside the loop with its own goto.
    if ((Cont == S0 ? S1 : S0) != R.Follow)
      TestOnly = false;
  }
  if (R.Kind == RegionKind::Loop || !TestOnly) {
    Cond = R.ForShape
               ? nullptr
               : IntegerLiteral::Create(*AST, APInt(32, 1), AST->IntTy,
                                        SourceLocation());
    emitBlockStmts(R.Header, Body);
    if (Stmt *T = emitTerminator(R.Header, &R))
      Body.push_back(T);
  } else if (BI && BI->isConditional()) {
    Cond = condOf(BI, Cont);
    // Header definitions named by the condition must run before every test.
    // Put the assignments in a comma expression so both while and for forms
    // recompute them after each latch, not just once in the preheader.
    SmallPtrSet<Instruction *, 8> Folded = condFeeds(Cond, R.Header);
    SmallPtrSet<Instruction *, 8> Seed;
    SmallVector<Instruction *, 8> Work(Folded.begin(), Folded.end());
    Seed.insert(Folded.begin(), Folded.end());
    while (!Work.empty()) {
      Instruction *I = Work.pop_back_val();
      for (Use &Op : I->operands())
        if (auto *OI = dyn_cast<Instruction>(Op.get()))
          if (OI->getParent() == R.Header && Seed.insert(OI).second)
            Work.push_back(OI);
    }
    for (Instruction &I : *R.Header) {
      if (I.isTerminator() || isa<PHINode>(I) || isa<DbgInfoIntrinsic>(&I))
        continue;
      if (ForClaimed.contains(&I))
        continue;
      if (Seed.contains(&I)) {
        auto *D = llvm::dyn_cast_or_null<ValueDecl>(Ctx.lookupDecl(&I));
        auto It = Scope->PendingInitializers.find(&I);
        if (D && It != Scope->PendingInitializers.end()) {
          Expr *Ref = DeclRefExpr::Create(
              *AST, NestedNameSpecifierLoc(), SourceLocation(), D, false,
              SourceLocation(), D->getType(), VK_LValue);
          ConditionSeeds.push_back(clang::BinaryOperator::Create(
              *AST, Ref, It->second, BO_Assign, D->getType(), VK_PRValue,
              OK_Ordinary, SourceLocation(), FPOptionsOverride()));
          Scope->PendingInitializers.erase(It);
          continue;
        }
        if (!D)
          continue; // This value already folds into Cond.
      }
      if (Folded.contains(&I) && !Ctx.lookupDecl(&I))
        continue;
      if (Stmt *S = Exprs->instr(I, *Scope))
        Body.push_back(S);
    }
    for (Expr *SeedExpr : llvm::reverse(ConditionSeeds))
      Cond = clang::BinaryOperator::Create(
          *AST, SeedExpr, Cond, BO_Comma, Cond->getType(), VK_PRValue,
          OK_Ordinary, SourceLocation(), FPOptionsOverride());
  } else {
    Cond = R.Kind == RegionKind::For
               ? nullptr
               : IntegerLiteral::Create(*AST, APInt(32, 1), AST->IntTy,
                                        SourceLocation());
  }

  for (BasicBlock *BB : Blocks) {
    if (!R.Members.contains(BB) || BB == R.Header)
      continue;
    // Defer latch code to the loop-body epilogue. An edge to the latch must
    // execute its updates before the implicit backedge, regardless of block
    // layout.
    if (BB == R.Latch) {
      if (!Emitted.insert(BB).second)
        continue;
      if (NeededLabels.contains(BB))
        LatchBody.push_back(new (*AST)
                                LabelStmt(SourceLocation(), labelFor(BB),
                                          new (*AST) NullStmt(SourceLocation())));
      emitBlockStmts(BB, LatchBody);
      emitLatchInvoke(BB, LatchBody);
      // A latch that also leaves the loop (`if (state == 0) continue;`
      // with the other states handled after the loop) keeps its exit test;
      // the backedge arm is implicit. A for-loop's step sits in the
      // increment, after this test, so only while-loops take it.
      if (auto *LBI = dyn_cast<BranchInst>(BB->getTerminator());
          LBI && LBI->isConditional() && R.Kind != RegionKind::For &&
          !R.ForShape)
        if (Stmt *T = emitTerminator(BB, &R))
          LatchBody.push_back(T);
      continue;
    }
    if (Region *Nested = regionOf(BB); Nested && !Nested->Degraded) {
      if (!Emitted.insert(BB).second)
        continue;
      Body.push_back(emitRegionHeader(*Nested, &R));
      continue;
    }
    if (!Emitted.insert(BB).second)
      continue;
    if (NeededLabels.contains(BB))
      Body.push_back(new (*AST)
                         LabelStmt(SourceLocation(), labelFor(BB),
                                   new (*AST) NullStmt(SourceLocation())));
    // ForClaimed already filters the instructions a for-init/step
    // consumed, so the latch can go through the normal leaf path.
    emitBlockStmts(BB, Body);
    if (Stmt *T = emitTerminator(BB, &R))
      Body.push_back(T);
  }
  Body.append(LatchBody.begin(), LatchBody.end());
  Stmt *B = CompoundStmt::Create(*AST, Body, FPOptionsOverride(),
                                 SourceLocation(), SourceLocation());
  Stmt *Loop = nullptr;
  if (R.Kind == RegionKind::For || R.ForShape)
    Loop = new (*AST)
        ForStmt(*AST, Init, Cond, nullptr, Step, B, SourceLocation(),
                SourceLocation(), SourceLocation());
  else
    Loop = WhileStmt::Create(*AST, nullptr, Cond, B, SourceLocation(),
                             SourceLocation(), SourceLocation());
  ActiveLoops.pop_back();
  return Loop;
}

Stmt *StructuredStmtBuilder::emitSwitch(Region &R, const Region *Outer) {
  auto *SI = dyn_cast<SwitchInst>(R.Header->getTerminator());
  if (!SI) {
    SmallVector<Stmt *, 8> BS;
    emitBlockStmts(R.Header, BS);
    emitMembers(R, R.Members, BS);
    return CompoundStmt::Create(*AST, BS, FPOptionsOverride(),
                                SourceLocation(), SourceLocation());
  }
  Expr *Cond = Exprs->cond(SI->getCondition(), *Scope);
  QualType CT = Cond ? Cond->getType() : AST->IntTy;
  Cond = widenSwitchCond(Cond, CT, SI);
  SwitchStmt *SW = SwitchStmt::Create(*AST, nullptr, nullptr, Cond,
                                      SourceLocation(), SourceLocation());

  // Header leaf statements run before the dispatch; emit them ahead of
  // the switch. instr() returns null for operands the condition folded
  // inline and emits the temp assignment for multi-use ones.
  SmallVector<Stmt *, 8> Head;
  emitBlockStmts(R.Header, Head);

  // Group case values by destination, preserving switch order; shared
  // destinations print as stacked labels over one body.
  SmallVector<BasicBlock *, 8> DestOrder;
  DenseMap<BasicBlock *, SmallVector<ConstantInt *, 4>> DestCases;
  SmallPtrSet<BasicBlock *, 8> DestSet;
  for (auto &Case : SI->cases()) {
    BasicBlock *D = Case.getCaseSuccessor();
    if (!DestCases.count(D)) {
      DestCases[D];
      DestOrder.push_back(D);
    }
      DestCases[D].push_back(Case.getCaseValue());
    DestSet.insert(D);
  }
  BasicBlock *Def = SI->getDefaultDest();
  if (Def)
    DestSet.insert(Def);

  SmallVector<Stmt *, 8> Body;
  auto emitCase = [&](BasicBlock *D) -> Stmt * {
    // The case body is D plus region members dominated by D that are not
    // dominated by another case destination or the follow.
    SmallVector<Stmt *, 8> SS;
    if (D != R.Follow && R.Members.contains(D)) {
      SmallPtrSet<BasicBlock *, 8> Mem;
      Mem.insert(D);
      for (BasicBlock *BB : Blocks)
        if (BB != D && R.Members.contains(BB) && DT->dominates(D, BB)) {
          bool Stolen = false;
          for (BasicBlock *O : DestSet)
            if (O != D && O != R.Follow && DT->dominates(O, BB))
              Stolen = true;
          if (!Stolen)
            Mem.insert(BB);
        }
      emitMembers(R, Mem, SS);
    } else if (D != R.Follow) {
      // A destination outside the region (a case block that rejoins past
      // the follow) is a jump, not a break to the follow.
      SS.push_back(gotoTo(D));
    }
    // Implicit break when the body does not already transfer control and
    // does not end in a goto into another case destination
    // (emit-c: `!fall && !terminal -> break`).
    bool EndsInCaseGoto = false;
    if (!SS.empty())
      if (auto *G = dyn_cast<GotoStmt>(SS.back())) {
        for (BasicBlock *LBB : Blocks)
          if (DestSet.contains(LBB) && Labels.lookup(LBB) == G->getLabel())
            EndsInCaseGoto = true;
      }
    if (!endsTerminal(SS) && !EndsInCaseGoto)
      SS.push_back(new (*AST) BreakStmt(SourceLocation()));
    if (SS.size() == 1)
      return SS.front();
    if (SS.empty())
      return new (*AST) NullStmt(SourceLocation());
    return CompoundStmt::Create(*AST, SS, FPOptionsOverride(),
                                SourceLocation(), SourceLocation());
  };

  for (BasicBlock *D : DestOrder) {
    Stmt *CaseBody = emitCase(D);
    bool SharesDefault = Def == D;
    Stmt *First = nullptr;
    SwitchCase *Prev = nullptr;
    auto setSubStmt = [&](SwitchCase *Label, Stmt *Sub) {
      if (auto *Case = dyn_cast<CaseStmt>(Label))
        Case->setSubStmt(Sub);
      else
        cast<DefaultStmt>(Label)->setSubStmt(Sub);
    };
    auto appendLabel = [&](SwitchCase *Label) {
      if (Prev)
        setSubStmt(Prev, Label);
      else
        First = Label;
      Prev = Label;
    };
    if (SharesDefault)
      appendLabel(new (*AST)
                      DefaultStmt(SourceLocation(), SourceLocation(), nullptr));
    for (ConstantInt *V : DestCases[D]) {
      Expr *LH = caseValue(V, CT);
      appendLabel(CaseStmt::Create(*AST, LH, nullptr, SourceLocation(),
                                   SourceLocation(), SourceLocation()));
    }
    setSubStmt(Prev, CaseBody);
    Body.push_back(First);
  }
  if (Def && !DestCases.count(Def))
    Body.push_back(new (*AST)
                       DefaultStmt(SourceLocation(), SourceLocation(),
                                   emitCase(Def)));
  SW->setBody(CompoundStmt::Create(*AST, Body, FPOptionsOverride(),
                                   SourceLocation(), SourceLocation()));
  if (Head.empty())
    return SW;
  Head.push_back(SW);
  return CompoundStmt::Create(*AST, Head, FPOptionsOverride(),
                              SourceLocation(), SourceLocation());
}

Stmt *StructuredStmtBuilder::emitRegionHeader(Region &R,
                                              const Region *Outer) {
  Emitted.insert(R.Header);
  Stmt *S = nullptr;
  switch (R.Kind) {
  case RegionKind::If:
    S = emitIf(R, Outer);
    break;
  case RegionKind::While:
  case RegionKind::DoWhile:
  case RegionKind::For:
  case RegionKind::Loop:
    S = emitLoop(R, Outer);
    break;
  case RegionKind::Switch:
    S = emitSwitch(R, Outer);
    break;
  }
  // A loop or switch left by `break` continues at its follow, which need
  // not be the next statement printed: jump there explicitly and let
  // elideFallthroughGotos drop the jump when it is.
  // An EH pad, or a block only its handler reaches, is entered only by
  // unwinding: a region whose exits all leave through invokes has no
  // normal follow edge.
  if (R.Kind != RegionKind::If && R.Follow && !R.Follow->isEHPad() &&
      !EHClaimed.contains(R.Follow)) {
    Stmt *Parts[] = {S, gotoTo(R.Follow)};
    S = CompoundStmt::Create(*AST, Parts, FPOptionsOverride(),
                             SourceLocation(), SourceLocation());
  }
  if (NeededLabels.contains(R.Header))
    return new (*AST) LabelStmt(SourceLocation(), labelFor(R.Header), S);
  return S;
}

/// Catch/cleanup handler block statements: pad instructions are structural
/// (no C spelling), catchret/cleanupret/resume terminators are control
/// flow consumed by the try construct. Everything else emits normally.
void StructuredStmtBuilder::emitCatchBlockStmts(
    BasicBlock *BB, SmallVectorImpl<Stmt *> &Out) {
  for (Instruction &I : *BB) {
    if (I.isTerminator() || isa<PHINode>(I) || isa<DbgInfoIntrinsic>(I))
      continue;
    if (isa<CatchPadInst>(I) || isa<CleanupPadInst>(I) ||
        isa<LandingPadInst>(I))
      continue;
    if (auto *CI = dyn_cast<CallInst>(&I)) {
      if (Function *Callee = CI->getCalledFunction()) {
        StringRef N = Callee->getName();
        if (N == "__cxa_begin_catch" || N == "__cxa_end_catch" ||
            N == "llvm.eh.exceptioncode" || N == "llvm.eh.typeid.for")
          continue;
      }
    }
    if (Stmt *S = Exprs->instr(I, *Scope))
      Out.push_back(S);
  }
}
VarDecl *StructuredStmtBuilder::catchVariable(MDNode *TypeMD) {
  auto *TypeName = TypeMD && TypeMD->getNumOperands() == 1
                       ? dyn_cast<MDString>(TypeMD->getOperand(0))
                       : nullptr;
  if (!TypeName || !FD)
    return nullptr;
  StringRef Decorated = TypeName->getString();
  SmallVector<StringRef, 4> Parts;
  if (Decorated.starts_with("St")) {
    StringRef Encoded = Decorated.drop_front(2);
    size_t Digits = 0;
    while (Digits < Encoded.size() && isDigit(Encoded[Digits]))
      ++Digits;
    unsigned Length = 0;
    if (!Digits || Encoded.take_front(Digits).getAsInteger(10, Length) ||
        Length == 0 || Length > Encoded.size() - Digits)
      return nullptr;
    Parts.push_back(Encoded.drop_front(Digits).take_front(Length));
    Parts.push_back("std");
  } else {
    if (!Decorated.starts_with(".?AV") && !Decorated.starts_with(".?AU"))
      return nullptr;
    StringRef Body = Decorated.drop_front(4);
    if (!Body.ends_with("@@"))
      return nullptr;
    Body = Body.drop_back(2);
    Body.split(Parts, '@');
  }
  if (Parts.size() < 2 || Parts.front().empty())
    return nullptr;

  DeclContext *DC = AST->getTranslationUnitDecl();
  NestedNameSpecifier Qualifier = NestedNameSpecifier::getGlobal();
  for (auto It = Parts.rbegin(); It != Parts.rend() - 1; ++It) {
    IdentifierInfo *II = Ctx.ident(*It);
    NamespaceDecl *NS = nullptr;
    for (NamedDecl *D : DC->lookup(II))
      if ((NS = dyn_cast<NamespaceDecl>(D)))
        break;
    if (!NS) {
      NS = NamespaceDecl::Create(*AST, DC, false, SourceLocation(),
                                 SourceLocation(), II, nullptr, false);
      DC->addDecl(NS);
    }
    Qualifier = NestedNameSpecifier(*AST, NS, Qualifier);
    DC = NS;
  }

  IdentifierInfo *TypeId = Ctx.ident(Parts.front());
  CXXRecordDecl *Record = nullptr;
  for (NamedDecl *D : DC->lookup(TypeId))
    if ((Record = dyn_cast<CXXRecordDecl>(D)))
      break;
  if (!Record) {
    Record = CXXRecordDecl::Create(*AST, TagTypeKind::Class, DC, SourceLocation(),
                                   SourceLocation(), TypeId, nullptr);
    DC->addDecl(Record);
    Record->startDefinition();
    Record->completeDefinition();
  }

  QualType RecordType = AST->getTypeDeclType(
      ElaboratedTypeKeyword::None,
      Qualifier, Record);
  QualType CatchType =
      AST->getLValueReferenceType(AST->getConstType(RecordType));
  return VarDecl::Create(*AST, FD, SourceLocation(), SourceLocation(),
                         Ctx.ident("e"), CatchType,
                         AST->getTrivialTypeSourceInfo(CatchType), SC_None);
}

void StructuredStmtBuilder::handlerBlocks(BasicBlock *Pad,
                                          SmallVectorImpl<BasicBlock *> &Out) {
  SmallPtrSet<BasicBlock *, 8> Seen;
  SmallVector<BasicBlock *, 8> Work{Pad};
  while (!Work.empty()) {
    BasicBlock *BB = Work.pop_back_val();
    // A block the normal path also reaches prints outside, where the
    // handler's goto (a jump out of a handler is legal) reaches its label.
    if ((BB != Pad && DT && !DT->dominates(Pad, BB)) || !Seen.insert(BB).second)
      continue;
    Out.push_back(BB);
    Instruction *T = BB->getTerminator();
    if (!T || isa<CatchReturnInst>(T) || isa<CleanupReturnInst>(T) ||
        isa<ResumeInst>(T))
      continue;
    if (auto *II = dyn_cast<InvokeInst>(T)) {
      Work.push_back(II->getNormalDest());
      continue;
    }
    for (BasicBlock *Succ : successors(BB))
      Work.push_back(Succ);
  }
}

/// A handler's blocks as labeled statements. Each block ends in its own
/// terminator: gotos inside the handler, a goto out on catchret (legal: a
/// jump may leave a handler), a rethrow on cleanupret/resume.
void StructuredStmtBuilder::emitHandler(BasicBlock *Pad,
                                        SmallVectorImpl<Stmt *> &Out) {
  SmallVector<BasicBlock *, 8> Members;
  handlerBlocks(Pad, Members);
  for (BasicBlock *BB : Members) {
    if (!Emitted.insert(BB).second)
      continue;
    SmallVector<Stmt *, 8> Body;
    emitCatchBlockStmts(BB, Body);
    if (Stmt *T = emitTerminator(BB, nullptr))
      Body.push_back(T);
    Out.push_back(new (*AST) LabelStmt(
        SourceLocation(), labelFor(BB),
        CompoundStmt::Create(*AST, Body, FPOptionsOverride(),
                             SourceLocation(), SourceLocation())));
  }
}

/// Try statement from an invoke whose unwind edge reaches EH pads.
/// Shapes (mirroring clang -cc1 lowering, x86_64-pc-windows-msvc):
/// - MSVC/Itanium catch: dispatch holds catchswitch (or landingpad with
///   catch clauses); each handler block holds a catchpad. Emits
///   `try { call } catch (T &e) { handler; goto continuation; }`.
/// - SEH: dispatch holds catchswitch, handler catchpad has a single null
///   selector. Personality __C_specific_handler selects __try/__except;
///   the filter expression stays opaque (constant 1).
/// - Cleanup-only (cleanuppad/cleanupret, landingpad cleanup): a catch-all
///   handler that runs the cleanup and rethrows.
/// An SEH shape in a C module on a non-MSVC triple emits the call alone
/// (see the gate below): neither __try nor try/catch is valid C there.
Stmt *StructuredStmtBuilder::tryTry(InvokeInst *II) {
  BasicBlock *Dispatch = II->getUnwindDest();
  if (!Dispatch)
    return nullptr;
  Instruction *PadI = &*Dispatch->getFirstNonPHIIt();
  auto *SW = dyn_cast<CatchSwitchInst>(PadI);
  auto *LP = dyn_cast<LandingPadInst>(PadI);
  auto *CP = dyn_cast<CleanupPadInst>(PadI);
  if (!SW && !LP && !CP)
    return nullptr;
  SmallVector<BasicBlock *, 2> Handlers;
  if (SW)
    for (BasicBlock *H : SW->handlers())
      Handlers.push_back(H);
  else
    Handlers.push_back(Dispatch);
  if (Handlers.empty())
    return nullptr;

  // Personality decides the spelling: __C_specific_handler -> SEH.
  // For non-MSVC targets (gcc/MinGW), never emit SEH.
  bool IsSEH = false;
  bool IsSehShape = false;
  if (Fn && Fn->hasPersonalityFn()) {
    llvm::StringRef Triple = Fn->getParent()->getTargetTriple().str();
    if (const auto *PF = dyn_cast<llvm::Function>(
            Fn->getPersonalityFn()->stripPointerCasts()))
      IsSehShape =
          PF->getName() == "__C_specific_handler" ||
          PF->getFnAttribute("revenant.link-name").getValueAsString() ==
              "__C_specific_handler";
    if (Triple.contains("msvc") && IsSehShape)
      IsSEH = true;
  }

  SmallVector<Stmt *, 2> TryBody;
  if (Stmt *Call = Exprs->instr(*II, *Scope))
    TryBody.push_back(Call);
  if (TryBody.empty())
    TryBody.push_back(new (*AST) NullStmt(SourceLocation(), false));
  auto compound = [&](ArrayRef<Stmt *> Body) {
    return CompoundStmt::Create(*AST, Body, FPOptionsOverride(),
                                SourceLocation(), SourceLocation());
  };

  // A C translation unit has no spelling for an SEH handler off an MSVC
  // target: `__try/__except` is an MSVC extension and try/catch is C++.
  // MinGW gcc images unwind through __C_specific_handler as well, so their
  // CRT startup reaches this shape on a gnu triple. Keep the call: the
  // handler only runs on the exceptional path, so the normal path stays
  // exact and the TU stays compilable.
  if (IsSehShape && !IsSEH && !Ctx.isCPlusPlus())
    return compound(TryBody);
  // C has no try/catch: a C++ EH shape (statically linked C++ runtime
  // code a C program reaches) keeps its normal path only.
  if (!IsSehShape && !Ctx.isCPlusPlus())
    return compound(TryBody);

  if (IsSEH && CP && CP->getMetadata("revenant.finally")) {
    SmallVector<Stmt *, 4> FinallyBody;
    emitCatchBlockStmts(Dispatch, FinallyBody);
    Emitted.insert(Dispatch);
    if (FinallyBody.empty())
      FinallyBody.push_back(new (*AST) NullStmt(SourceLocation(), false));
    Stmt *Handler =
        SEHFinallyStmt::Create(*AST, SourceLocation(), compound(FinallyBody));
    return SEHTryStmt::Create(*AST, false, SourceLocation(),
                              compound(TryBody), Handler);
  }
  if (IsSEH) {
    SmallVector<Stmt *, 4> HandlerBody;
    for (BasicBlock *H : Handlers)
      emitHandler(H, HandlerBody);
    if (HandlerBody.empty())
      HandlerBody.push_back(new (*AST) NullStmt(SourceLocation(), false));
    // Filter expression is opaque (real filters stay asm calls); emit 1.
    Expr *Filter = IntegerLiteral::Create(*AST, APInt(32, 1), AST->IntTy,
                                          SourceLocation());
    Stmt *Handler = SEHExceptStmt::Create(*AST, SourceLocation(), Filter,
                                          compound(HandlerBody));
    return SEHTryStmt::Create(*AST, false, SourceLocation(),
                              compound(TryBody), Handler);
  }

  // C++ try/catch (MSVC catchpad, MinGW landingpad, cleanuppad). Catch
  // types come from MSVC RTTI metadata; a pad without one is catch (...).
  auto catchesFor = [&](ArrayRef<BasicBlock *> Pads) {
    SmallVector<Stmt *, 2> CatchStmts;
    for (BasicBlock *H : Pads) {
      VarDecl *ExceptionDecl = nullptr;
      CatchPadInst *CatchPad = nullptr;
      for (Instruction &I : *H) {
        if (auto *Pad = dyn_cast<CatchPadInst>(&I)) {
          CatchPad = Pad;
          ExceptionDecl = catchVariable(Pad->getMetadata("revenant.catchtype"));
        } else if (auto *Land = dyn_cast<LandingPadInst>(&I))
          ExceptionDecl = catchVariable(Land->getMetadata("revenant.catchtype"));
        if (ExceptionDecl)
          break;
      }
      SmallVector<Stmt *, 4> HandlerBody;
      // A reference catch's body reads the caught object through the frame
      // slot the runtime filled (the catchpad's object operand): fill it
      // with the object's address, `*(void **)slot = (void *)&e;`.
      if (ExceptionDecl && CatchPad && CatchPad->arg_size() == 3 &&
          !isa<ConstantPointerNull>(CatchPad->getArgOperand(2)))
        if (Expr *Slot = Exprs->value(CatchPad->getArgOperand(2), *Scope)) {
          QualType VoidPtr = AST->VoidPtrTy;
          QualType VoidPtrPtr = AST->getPointerType(VoidPtr);
          Expr *SlotPtr = CStyleCastExpr::Create(
              *AST, VoidPtrPtr, VK_PRValue, CK_BitCast,
              new (*AST) ParenExpr(SourceLocation(), SourceLocation(), Slot), nullptr,
              FPOptionsOverride(), AST->getTrivialTypeSourceInfo(VoidPtrPtr),
              SourceLocation(), SourceLocation());
          Expr *Target = clang::UnaryOperator::Create(
              *AST, SlotPtr, UO_Deref, VoidPtr, VK_LValue, OK_Ordinary,
              SourceLocation(), false, FPOptionsOverride());
          QualType Object = ExceptionDecl->getType().getNonReferenceType();
          Expr *Ref = DeclRefExpr::Create(*AST, NestedNameSpecifierLoc(),
                                          SourceLocation(), ExceptionDecl, false,
                                          SourceLocation(), Object, VK_LValue);
          Expr *Address = clang::UnaryOperator::Create(
              *AST, Ref, UO_AddrOf, AST->getPointerType(Object), VK_PRValue,
              OK_Ordinary, SourceLocation(), false, FPOptionsOverride());
          Expr *AsVoid = CStyleCastExpr::Create(
              *AST, VoidPtr, VK_PRValue, CK_BitCast, Address, nullptr,
              FPOptionsOverride(), AST->getTrivialTypeSourceInfo(VoidPtr),
              SourceLocation(), SourceLocation());
          HandlerBody.push_back(clang::BinaryOperator::Create(
              *AST, Target, AsVoid, BO_Assign, VoidPtr, VK_LValue, OK_Ordinary,
              SourceLocation(), FPOptionsOverride()));
        }
      emitHandler(H, HandlerBody);
      if (HandlerBody.empty())
        HandlerBody.push_back(new (*AST) NullStmt(SourceLocation(), false));
      CatchStmts.push_back(new (*AST) CXXCatchStmt(SourceLocation(),
                                                   ExceptionDecl,
                                                   compound(HandlerBody)));
    }
    return CatchStmts;
  };
  Stmt *Try = CXXTryStmt::Create(*AST, SourceLocation(), compound(TryBody),
                                 catchesFor(Handlers));
  // A cleanup that unwinds on inside this function (to the next cleanup,
  // or to the catch of an enclosing try) rethrows into a try around it, so
  // the cleanups run innermost first and the catch last, as the runtime
  // unwinds the frame before calling it.
  for (auto *Pad = CP; Pad;) {
    BasicBlock *Next = nullptr;
    for (User *U : Pad->users())
      if (auto *CR = dyn_cast<CleanupReturnInst>(U))
        Next = CR->getUnwindDest();
    if (!Next)
      break;
    Instruction *NextPad = &*Next->getFirstNonPHIIt();
    SmallVector<BasicBlock *, 2> NextHandlers;
    if (auto *NextSW = dyn_cast<CatchSwitchInst>(NextPad))
      NextHandlers.append(NextSW->handler_begin(), NextSW->handler_end());
    else if (isa<CleanupPadInst>(NextPad))
      NextHandlers.push_back(Next);
    else
      break;
    Try = CXXTryStmt::Create(*AST, SourceLocation(), compound({Try}),
                             catchesFor(NextHandlers));
    Pad = dyn_cast<CleanupPadInst>(NextPad);
  }
  return Try;
}

/// The builder spells every edge as a `goto`. Removes each goto whose
/// target label is the statement control reaches anyway once the goto is
/// gone, then each label no goto names any more.
class FallthroughElision {
public:
  FallthroughElision(ASTContext &A, CompoundStmt *Body) : A(A), Body(Body) {}

  void run() {
    record(Body, nullptr);
    for (bool Changed = true; Changed;) {
      Changed = false;
      for (GotoStmt *G : Gotos) {
        if (Dead.contains(G))
          continue;
        Stmt *Next = next(G);
        if (!Next || !labels(Next, G->getLabel()))
          continue;
        auto *Null = new (A) NullStmt(G->getGotoLoc());
        if (!replace(G, Null))
          continue;
        Parent[Null] = Parent[G];
        Dead.insert(G);
        Changed = true;
      }
    }
    DenseMap<LabelDecl *, unsigned> Uses;
    for (GotoStmt *G : Gotos)
      if (!Dead.contains(G))
        ++Uses[G->getLabel()];
    for (LabelStmt *L : Labels)
      if (!Uses.lookup(L->getDecl()))
        replace(L, L->getSubStmt());
  }

private:
  ASTContext &A;
  CompoundStmt *Body;
  DenseMap<Stmt *, Stmt *> Parent;
  SmallVector<GotoStmt *, 32> Gotos;
  SmallVector<LabelStmt *, 32> Labels;
  SmallPtrSet<GotoStmt *, 32> Dead;

  void record(Stmt *S, Stmt *P) {
    if (!S)
      return;
    Parent[S] = P;
    if (auto *G = dyn_cast<GotoStmt>(S))
      Gotos.push_back(G);
    if (auto *L = dyn_cast<LabelStmt>(S))
      Labels.push_back(L);
    // Expressions hold no statements that matter here.
    if (isa<Expr>(S))
      return;
    for (Stmt *C : S->children())
      record(C, S);
  }

  /// Whether `S`, a label chain at the fallthrough point, names `L`.
  static bool labels(Stmt *S, LabelDecl *L) {
    while (auto *LS = dyn_cast<LabelStmt>(S)) {
      if (LS->getDecl() == L)
        return true;
      S = LS->getSubStmt();
    }
    return false;
  }

  /// The statement `S` starts executing with: itself, or the first
  /// statement inside a compound (an empty one passes control on).
  Stmt *first(Stmt *S) {
    if (auto *CS = dyn_cast<CompoundStmt>(S))
      return CS->body_empty() ? next(CS) : first(CS->body_front());
    if (isa<NullStmt>(S))
      return next(S);
    return S;
  }

  /// The statement control reaches when `S` completes normally, or null
  /// when that is not a statement (loop back edge, function end).
  Stmt *next(Stmt *S) {
    Stmt *P = Parent.lookup(S);
    if (!P)
      return nullptr;
    if (auto *CS = dyn_cast<CompoundStmt>(P)) {
      Stmt **It = llvm::find(CS->body(), S);
      if (It != CS->body_end() && It + 1 != CS->body_end())
        return first(*(It + 1));
      return next(CS);
    }
    if (isa<IfStmt>(P) || isa<LabelStmt>(P) || isa<SwitchStmt>(P))
      return next(P);
    if (isa<SwitchCase>(P)) {
      // A case body falls into the statement after the case label.
      return next(P);
    }
    return nullptr;
  }

  bool replace(Stmt *Old, Stmt *New) {
    Stmt *P = Parent.lookup(Old);
    if (!P)
      return false;
    if (auto *CS = dyn_cast<CompoundStmt>(P)) {
      for (Stmt *&C : CS->body())
        if (C == Old) {
          C = New;
          Parent[New] = P;
          return true;
        }
      return false;
    }
    if (auto *If = dyn_cast<IfStmt>(P)) {
      if (If->getThen() == Old)
        If->setThen(New);
      else if (If->getElse() == Old)
        If->setElse(New);
      else
        return false;
    } else if (auto *L = dyn_cast<LabelStmt>(P)) {
      L->setSubStmt(New);
    } else if (auto *W = dyn_cast<WhileStmt>(P)) {
      W->setBody(New);
    } else if (auto *F = dyn_cast<ForStmt>(P)) {
      F->setBody(New);
    } else if (auto *D = dyn_cast<DoStmt>(P)) {
      D->setBody(New);
    } else if (auto *Sw = dyn_cast<SwitchStmt>(P)) {
      Sw->setBody(New);
    } else if (auto *C = dyn_cast<CaseStmt>(P)) {
      C->setSubStmt(New);
    } else if (auto *D = dyn_cast<DefaultStmt>(P)) {
      D->setSubStmt(New);
    } else {
      return false;
    }
    Parent[New] = P;
    return true;
  }
};

void elideFallthroughGotos(ASTContext &A, CompoundStmt *Body) {
  FallthroughElision(A, Body).run();
}

CompoundStmt *StructuredStmtBuilder::buildBody(Function &F, FunctionDecl *FD,
                                             ExprBuilder &Exprs,
                                             ExprScope &Scope) {
  Fn = &F;
  this->FD = FD;
  this->Exprs = &Exprs;
  this->Scope = &Scope;
  AST = &Ctx.ast();
  Blocks.clear();
  Labels.clear();
  LabelNames.clear();
  NeededLabels.clear();
  Regions.clear();
  RegionsInOrder.clear();
  Enclosing.clear();
  ScTags.clear();
  ForClaimed.clear();
  EHClaimed.clear();
  Emitted.clear();
  ActiveLoops.clear();
  Layout.clear();
  uniqueEHPads(F);
  for (BasicBlock &BB : F)
    Layout.push_back(&BB);
  {
    SmallPtrSet<BasicBlock *, 32> Reached;
    for (BasicBlock *BB : ReversePostOrderTraversal<Function *>(&F)) {
      Blocks.push_back(BB);
      Reached.insert(BB);
    }
    for (BasicBlock *BB : Layout)
      if (!Reached.contains(BB))
        Blocks.push_back(BB);
  }
  // Every edge may print as a goto, and a goto can be built after its
  // target already printed: label every block, and let
  // elideFallthroughGotos drop the labels nothing jumps to.
  for (BasicBlock *BB : Blocks)
    NeededLabels.insert(BB);

  DT = std::make_unique<DominatorTree>(F);
  PDT = std::make_unique<PostDominatorTree>(F);
  Exprs.beginFunction(F, FD, Scope);
  collectRegions();

  // Claim every EH pad and the blocks of its funclet up front.
  for (BasicBlock *BB : Blocks) {
    if (!BB->isEHPad())
      continue;
    EHClaimed.insert(BB);
    if (isa<CatchSwitchInst>(BB->getFirstNonPHIIt()))
      continue;
    SmallVector<BasicBlock *, 8> Members;
    handlerBlocks(BB, Members);
    EHClaimed.insert(Members.begin(), Members.end());
  }

  SmallVector<Stmt *, 32> Stmts;
  for (BasicBlock *BB : Blocks) {
    if (EHClaimed.contains(BB))
      continue;
    Region *Parent = enclosingRegion(BB);
    if (Region *R = regionOf(BB);
        R && !R->Degraded && (!Parent || !Parent->Degraded)) {
      // Region headers only emit at the top level when they are not
      // nested inside another region's member set.
      if (!Parent)
        Stmts.push_back(emitRegionHeader(*R, nullptr));
      continue;
    }
    if (Parent && !Parent->Degraded)
      continue; // emitted inside a structured region
    // Blocks claimed by a region's arm sets already printed through
    // the region; never print them flat as well.
    if (!Emitted.insert(BB).second)
      continue;
    // A region follow is emitted linearly after the structured construct;
    // it needs a label only when a real goto targets it.
    bool IsRegionFollow = false;
    for (BasicBlock *Hdr : Blocks) {
      Region *R = regionOf(Hdr);
      if (R && R->Follow == BB && !R->Degraded) {
        IsRegionFollow = true;
        break;
      }
    }
    SmallVector<Stmt *, 8> BS;
    emitBlockStmts(BB, BS);
    if (Stmt *T = emitTerminator(BB, Parent && Parent->Degraded ? Parent
                                                                : nullptr))
      BS.push_back(T);
    CompoundStmt *Inner = CompoundStmt::Create(*AST, BS, FPOptionsOverride(),
                                               SourceLocation(),
                                               SourceLocation());
    if (IsRegionFollow && !NeededLabels.contains(BB))
      Stmts.push_back(Inner);
    else
      Stmts.push_back(new (*AST)
                          LabelStmt(SourceLocation(), labelFor(BB), Inner));
  }
  for (BasicBlock *BB : Blocks) {
    if (EHClaimed.contains(BB) || !Emitted.insert(BB).second)
      continue;
    SmallVector<Stmt *, 8> Body;
    emitBlockStmts(BB, Body);
    if (Stmt *T = emitTerminator(BB, nullptr))
      Body.push_back(T);
    CompoundStmt *Block = CompoundStmt::Create(*AST, Body,
                                                FPOptionsOverride(),
                                                SourceLocation(),
                                                SourceLocation());
    Stmts.push_back(
        new (*AST) LabelStmt(SourceLocation(), labelFor(BB), Block));
  }
  // A goto can name a block whose code printed folded into another
  // statement (a return store, a for header) and never got its own label.
  // Print such a block on its own at the end, labeled, until every goto
  // names a printed label.
  for (;;) {
    DenseSet<LabelDecl *> Declared, Named;
    SmallVector<Stmt *, 64> Work(Stmts.begin(), Stmts.end());
    while (!Work.empty()) {
      Stmt *S = Work.pop_back_val();
      if (!S || isa<Expr>(S))
        continue;
      if (auto *L = dyn_cast<LabelStmt>(S))
        Declared.insert(L->getDecl());
      if (auto *G = dyn_cast<GotoStmt>(S))
        Named.insert(G->getLabel());
      for (Stmt *C : S->children())
        Work.push_back(C);
    }
    bool Added = false;
    for (BasicBlock *BB : Blocks) {
      LabelDecl *L = labelFor(BB);
      if (!Named.contains(L) || Declared.contains(L) || EHClaimed.contains(BB))
        continue;
      SmallVector<Stmt *, 8> Body;
      emitBlockStmts(BB, Body);
      if (Stmt *T = emitTerminator(BB, nullptr))
        Body.push_back(T);
      Stmts.push_back(new (*AST) LabelStmt(
          SourceLocation(), L,
          CompoundStmt::Create(*AST, Body, FPOptionsOverride(),
                               SourceLocation(), SourceLocation())));
      Added = true;
    }
    if (!Added)
      break;
  }
  CompoundStmt *Out = CompoundStmt::Create(*AST, Stmts, FPOptionsOverride(),
                                           SourceLocation(), SourceLocation());
  elideFallthroughGotos(*AST, Out);
  return Out;
}

} // namespace

std::unique_ptr<StmtBuilder> createStmtBuilder(FrontendContext &Ctx,
                                             TypeBuilder &Types) {
  return std::make_unique<StructuredStmtBuilder>(Ctx, Types);
}

} // namespace revenant::clangx
