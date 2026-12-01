//===- LiftNormalize.cpp - machine state to compiler IR ------------------===//
#include "revenant/Transforms/LiftNormalize/LiftNormalize.h"
#include "revenant/IR/Contract.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Dominators.h"
#include "llvm/Transforms/Utils/PromoteMemToReg.h"
#include "llvm/Transforms/Utils/Local.h"
#include "llvm/Support/MathExtras.h"
#include <algorithm>
#include <tuple>
using namespace llvm;
namespace revenant {
namespace {
void provenance(Value *V, const Instruction &From) {
  if (auto *I = dyn_cast<Instruction>(V)) {
    if (From.hasMetadataOtherThanDebugLoc()) {
      for (StringRef Kind : {"revenant.va", "revenant.opaque", "revenant.region"})
        if (MDNode *MD = From.getMetadata(Kind))
          I->setMetadata(Kind, MD);
    }
    I->setDebugLoc(From.getDebugLoc());
  }
}
struct Access {
  Instruction *I;
  int64_t Offset;
  uint64_t Size;
  /// Null for a memory intrinsic, which moves untyped bytes.
  Type *Ty;
  /// The intrinsic's pointer operand that addresses the frame.
  Use *U = nullptr;
};
// Frame offset of a slot `splitFrame` made for an unoptimized function.
constexpr StringLiteral FrameOffsetMD = "revenant.frame.off";
// Frame and offset of a slot an escape-allowing split made; kept for the
// source stage (see mergeEscapedFrameSlots in lib/CAPI/SourceVectors.h).
constexpr StringLiteral FrameSlotMD = "revenant.frame.slot";
// One memory access to a frame or slot: the instruction, its byte offset
// and its width.
struct Placed {
  Instruction *I;
  uint64_t Off;
  uint64_t Size;
};
// The base a pointer addresses and its constant byte offset from it, through
// constant GEPs and, in raw lifted IR, `inttoptr (add X, C)`.
std::pair<const Value *, int64_t> movedBase(const Value *P, const DataLayout &DL) {
  using namespace PatternMatch;
  APInt O(64, 0);
  const Value *B = P->stripAndAccumulateConstantOffsets(DL, O, true);
  int64_t Off = O.getSExtValue();
  if (auto *I2P = dyn_cast<IntToPtrInst>(B)) {
    Value *X = I2P->getOperand(0), *Y = nullptr;
    ConstantInt *C = nullptr;
    B = X;
    if (match(X, m_Add(m_Value(Y), m_ConstantInt(C)))) {
      B = Y;
      Off += C->getSExtValue();
    }
  }
  return {B, Off};
}
// Byte ranges [Begin, End) a function moves as a unit. The backend expands
// a fixed-size memcpy into load/store pairs at consecutive offsets with one
// other base on the far side, at the same relative offsets; such a range is
// one object (`revenant-copyruns` folds the pairs back once they address
// one). `Sorted` is ordered by offset; a run spans at least 16 bytes and
// two pairs in one block.
SmallVector<std::pair<uint64_t, uint64_t>, 4> copyRuns(ArrayRef<Placed> Sorted,
                                                       const DataLayout &DL) {
  struct Moved {
    uint64_t Off, Size;
    const Value *Other;
    int64_t OtherOff;
    bool Load;
    const BasicBlock *BB;
  };
  SmallVector<Moved, 16> M;
  for (const Placed &X : Sorted) {
    if (auto *L = dyn_cast<LoadInst>(X.I)) {
      auto *S = L->hasOneUse() ? dyn_cast<StoreInst>(L->user_back()) : nullptr;
      if (!S || S->getValueOperand() != L || !S->isSimple() ||
          S->getParent() != L->getParent())
        continue;
      auto [B, O] = movedBase(S->getPointerOperand(), DL);
      M.push_back({X.Off, X.Size, B, O, true, L->getParent()});
    } else if (auto *S = dyn_cast<StoreInst>(X.I)) {
      auto *L = dyn_cast<LoadInst>(S->getValueOperand());
      if (!L || !L->hasOneUse() || !L->isSimple() || L->getParent() != S->getParent())
        continue;
      auto [B, O] = movedBase(L->getPointerOperand(), DL);
      M.push_back({X.Off, X.Size, B, O, false, S->getParent()});
    }
  }
  // One move's pairs share the far base, the direction, the block and the
  // distance between the two sides; chain each such group by offset.
  // Another move over the same bytes (opendevin's parser copies its 72-byte
  // value out and, elsewhere, 56 bytes of it back) interleaves with it in
  // offset order, so walking the sorted list as one sequence would stop the
  // run at the first foreign pair.
  llvm::stable_sort(M, [](const Moved &X, const Moved &Y) {
    int64_t DX = X.OtherOff - int64_t(X.Off), DY = Y.OtherOff - int64_t(Y.Off);
    return std::tie(X.Other, X.Load, X.BB, DX, X.Off) <
           std::tie(Y.Other, Y.Load, Y.BB, DY, Y.Off);
  });
  auto sameMove = [](const Moved &X, const Moved &Y) {
    return X.Other == Y.Other && X.Load == Y.Load && X.BB == Y.BB &&
           X.OtherOff - int64_t(X.Off) == Y.OtherOff - int64_t(Y.Off);
  };
  SmallVector<std::pair<uint64_t, uint64_t>, 4> Runs;
  for (size_t I = 0; I < M.size();) {
    size_t J = I + 1, Pairs = 1;
    uint64_t End = M[I].Off + M[I].Size;
    for (; J < M.size() && sameMove(M[I], M[J]); ++J) {
      if (M[J].Off < End)
        continue; // another access to the same bytes
      if (M[J].Off != End)
        break;
      End = M[J].Off + M[J].Size;
      ++Pairs;
    }
    if (End - M[I].Off >= 16 && Pairs >= 2)
      Runs.push_back({M[I].Off, End});
    I = J;
  }
  llvm::sort(Runs);
  return Runs;
}
// A use of a frame address that leaves the frame (a call argument, a
// ptrtoint, a stored pointer) at a constant byte offset.
struct Escape {
  Use *U;
  int64_t Offset;
  // Only parked in a register slot nothing reads (see parkedUnread).
  bool Parked = false;
};
// Cached per-register-alloca summary for `parkedUnread`: avoids rescanning
// thousands of loads and calling `isPotentiallyReachable` on loads shadowed
// by an earlier store in their own basic block.
struct RegParkInfo {
  bool NonLoadStore = false;
  SmallVector<LoadInst *, 8> ExposedLoads;
  DenseSet<const StoreInst *> ReadInBlock;
};

// A frame address only parked in register slots no later load reads: the
// frame pointer (`lea rbp, [rsp + 0x80]`) once the lifter has resolved every
// rbp-relative access into a frame GEP. The prologue's load of the slot
// comes before the store and the epilogue overwrites it, so the address
// reaches no one. A load the store can reach without another store to the
// slot first may see it (`lea rsp, [rbp + k]` in another block).
bool parkedUnread(PtrToIntInst &P2I,
                  DenseMap<const AllocaInst *, RegParkInfo> &ParkCache) {
  for (User *U : P2I.users()) {
    auto *S = dyn_cast<StoreInst>(U);
    auto *Reg = S ? dyn_cast<AllocaInst>(S->getPointerOperand()) : nullptr;
    if (!Reg || S->getValueOperand() != &P2I || Reg->getName().contains("frame"))
      return false;
    auto [It, New] = ParkCache.try_emplace(Reg);
    RegParkInfo &Info = It->second;
    if (New) {
      for (User *RU : Reg->users()) {
        if (auto *St = dyn_cast<StoreInst>(RU); St && St->getPointerOperand() == Reg)
          continue;
        auto *L = dyn_cast<LoadInst>(RU);
        if (!L) {
          Info.NonLoadStore = true;
          break;
        }
        const StoreInst *Last = nullptr;
        for (Instruction *P = L->getPrevNode(); P && !Last; P = P->getPrevNode())
          if (auto *St = dyn_cast<StoreInst>(P); St && St->getPointerOperand() == Reg)
            Last = St;
        if (!Last)
          Info.ExposedLoads.push_back(L);
        else
          Info.ReadInBlock.insert(Last);
      }
    }
    if (Info.NonLoadStore || Info.ReadInBlock.contains(S))
      return false;
    for (LoadInst *L : Info.ExposedLoads)
      if (isPotentiallyReachable(S, L))
        return false;
  }
  return true;
}
// The lifter has already resolved StackPtr's instruction-dependent deltas
// into constant byte GEPs. Without `Escapes` only a closed, nonescaping
// frame qualifies: replacing an escaped byte range with independent objects
// changes aliasing. With it, escaping uses are recorded instead.
bool collectFrame(Value *P, int64_t Offset, const DataLayout &DL,
                  SmallVectorImpl<Access> &Accesses,
                  SmallPtrSetImpl<Value *> &Seen,
                  DenseMap<const AllocaInst *, RegParkInfo> &ParkCache,
                  SmallVectorImpl<Escape> *Escapes = nullptr) {
  if (!Seen.insert(P).second)
    return false;
  for (Use &Use : P->uses()) {
    User *U = Use.getUser();
    if (auto *G = dyn_cast<GetElementPtrInst>(U)) {
      APInt O(DL.getIndexTypeSizeInBits(G->getType()), 0);
      if (!G->accumulateConstantOffset(DL, O))
        return false;
      int64_t Next;
      if (AddOverflow(Offset, O.getSExtValue(), Next) ||
          !collectFrame(G, Next, DL, Accesses, Seen, ParkCache, Escapes))
        return false;
      continue;
    }
    Type *Ty = nullptr;
    if (auto *L = dyn_cast<LoadInst>(U)) {
      if (L->getPointerOperand() != P || L->isVolatile() || L->isAtomic())
        return false;
      Ty = L->getType();
    } else if (auto *S = dyn_cast<StoreInst>(U);
               S && Use.getOperandNo() == StoreInst::getPointerOperandIndex()) {
      if (S->getValueOperand() == P || S->isVolatile() || S->isAtomic())
        return false;
      Ty = S->getValueOperand()->getType();
    } else if (auto *MI = dyn_cast<MemIntrinsic>(U);
               MI && !MI->isVolatile() && isa<ConstantInt>(MI->getLength()) &&
               (Use.getOperandNo() == 0 ||
                (Use.getOperandNo() == 1 && isa<MemTransferInst>(MI)))) {
      // A fixed-size copy or fill reads or writes [Offset, Offset + len).
      uint64_t Len = cast<ConstantInt>(MI->getLength())->getZExtValue();
      if (!Len)
        return false;
      Accesses.push_back({MI, Offset, Len, nullptr, &Use});
      continue;
    } else if (Escapes && !isa<PHINode>(U) && !isa<SelectInst>(U)) {
      // An address computation nothing reads (the lifter forms `rsp + k`
      // for every access) hands the address to no one.
      if (auto *I = dyn_cast<Instruction>(U); I && I->use_empty() && !I->mayHaveSideEffects())
        continue;
      auto *P2I = dyn_cast<PtrToIntInst>(U);
      Escapes->push_back({&Use, Offset, P2I && parkedUnread(*P2I, ParkCache)});
      continue;
    } else {
      return false;
    }
    TypeSize Size = DL.getTypeStoreSize(Ty);
    if (Size.isScalable() || !Size.getFixedValue())
      return false;
    Accesses.push_back({cast<Instruction>(U), Offset, Size.getFixedValue(), Ty});
  }
  return true;
}
// The object size a Rust vtable records: `[drop, size, align, methods...]`
// as an image global's bytes. A power-of-two alignment up to 4096 and a
// first method pointer tell a vtable from other data.
std::optional<uint64_t> vtableObjectSize(Value *V) {
  if (auto *CE = dyn_cast<ConstantExpr>(V); CE && CE->getOpcode() == Instruction::PtrToInt)
    V = CE->getOperand(0);
  auto *GV = dyn_cast<GlobalVariable>(V);
  if (!GV || !GV->hasInitializer())
    return std::nullopt;
  auto *Data = dyn_cast<ConstantDataArray>(GV->getInitializer());
  if (!Data || !Data->getElementType()->isIntegerTy(8) || Data->getNumElements() < 32)
    return std::nullopt;
  auto word = [&](unsigned K) {
    uint64_t W = 0;
    for (unsigned B = 0; B < 8; ++B)
      W |= Data->getElementAsInteger(8 * K + B) << (8 * B);
    return W;
  };
  uint64_t Size = word(1), Align = word(2);
  if (!Size || Size > 0x10000 || !isPowerOf2_64(Align) || Align > 4096 || !word(3))
    return std::nullopt;
  return Size;
}
// The C memory routine a call reaches: `memcpy`, `memmove` or `memset`
// itself, the LLVM intrinsic (the lifter's `rep movsb`, MSVC /Od's struct
// copy), or a function whose body only hands its arguments on to one (the
// import thunk `jmp [__imp_memcpy]` rustc and clang code calls). Empty when
// neither. The thunk may not be cleaned up yet: its arguments then go
// through register slots (`store %0, %rcx` ... `load %rcx`). A thunk lifted
// in another parallel clean shard is a declaration here; the lifter named
// its import (`revenant.import-thunk`).
StringRef memRoutine(const CallBase &CB) {
  if (isa<MemSetInst>(CB))
    return "memset";
  if (isa<MemMoveInst>(CB))
    return "memmove";
  if (isa<MemTransferInst>(CB))
    return "memcpy";
  auto strip = [](const Value *V) {
    for (unsigned Depth = 0; Depth < 8; ++Depth) {
      if (auto *C = dyn_cast<CastInst>(V)) {
        V = C->getOperand(0);
        continue;
      }
      auto *L = dyn_cast<LoadInst>(V);
      if (!L || !isa<AllocaInst>(L->getPointerOperand()))
        break;
      const Value *Stored = nullptr;
      for (const Instruction *P = L->getPrevNode(); P && !Stored; P = P->getPrevNode())
        if (auto *S = dyn_cast<StoreInst>(P);
            S && S->getPointerOperand() == L->getPointerOperand())
          Stored = S->getValueOperand();
      if (!Stored)
        break;
      V = Stored;
    }
    return V;
  };
  const Function *F = CB.getCalledFunction();
  for (unsigned Depth = 0; F && Depth < 3; ++Depth) {
    StringRef N = F->getName();
    if (N == "memcpy" || N == "memmove" || N == "memset")
      return N;
    StringRef Import = F->getFnAttribute("revenant.import-thunk").getValueAsString();
    if (Import == "memcpy" || Import == "memmove" || Import == "memset")
      return Import;
    if (F->isDeclaration() || F->size() != 1 || F->arg_size() < 3)
      return {};
    const CallBase *Inner = nullptr;
    for (const Instruction &I : F->getEntryBlock())
      if (auto *C = dyn_cast<CallBase>(&I)) {
        if (Inner)
          return {};
        Inner = C;
      }
    if (!Inner || Inner->arg_size() < 3)
      return {};
    for (unsigned K = 0; K < 3; ++K)
      if (strip(Inner->getArgOperand(K)) != F->getArg(K))
        return {};
    F = Inner->getCalledFunction();
  }
  return {};
}
// One object of the split frame: the bytes [Begin, Limit), the accesses
// and escapes that land in them, and its type when it is an array of
// write-only elements.
struct FrameObject {
  uint64_t Begin;
  uint64_t Limit;
  SmallVector<const Access *, 4> Accesses;
  SmallVector<const Escape *, 2> Escapes;
  Type *Ty = nullptr;
};
// Splits the lifted frame into one alloca per object. Overlapping accesses
// stay one byte object; exact, consistently typed slots become scalar
// allocas, ready for mem2reg; no structs are invented. With
// `AllowEscapes`, a frame whose addresses escape splits too: an escaped
// address starts an object that takes the write-only objects directly
// after it (the fields this function initializes before handing the
// object out) and reaches up to the next directly accessed offset (the
// callee may read anything up to there). Escaped objects never overlap.
// The object bounds are inferred, not proven: a callee that reads past the
// next accessed offset, or a field this function also reads, would land
// in another object. Only the ir-final storage tail asks for this.
// `ScalarSlots` receives the scalar allocas no escape reaches; `AllSlots`
// every alloca the split creates.
bool splitFrame(AllocaInst &Frame, const DataLayout &DL,
                bool AllowEscapes = false,
                SmallVectorImpl<AllocaInst *> *ScalarSlots = nullptr,
                SmallVectorImpl<AllocaInst *> *AllSlots = nullptr,
                function_ref<DominatorTree &()> GetDT = nullptr) {
  auto *AT = dyn_cast<ArrayType>(Frame.getAllocatedType());
  if (!AT || !AT->getElementType()->isIntegerTy(8) ||
      !Frame.getName().contains("frame") || !Frame.isStaticAlloca())
    return false;
  const uint64_t FrameSize = AT->getNumElements();
  SmallVector<Access, 32> A;
  SmallVector<Escape, 8> E;
  SmallPtrSet<Value *, 32> Seen;
  DenseMap<const AllocaInst *, RegParkInfo> ParkCache;
  if (!collectFrame(&Frame, 0, DL, A, Seen, ParkCache,
                    AllowEscapes ? &E : nullptr) ||
      (A.empty() && E.empty()))
    return false;
  for (const Access &X : A)
    if (X.Offset < 0 || uint64_t(X.Offset) > FrameSize ||
        X.Size > FrameSize - uint64_t(X.Offset))
      return false;
  for (const Escape &X : E)
    if (X.Offset < 0 || uint64_t(X.Offset) >= FrameSize)
      return false;
  llvm::stable_sort(A, [](const Access &X, const Access &Y) {
    return X.Offset < Y.Offset;
  });
  llvm::stable_sort(E, [](const Escape &X, const Escape &Y) {
    return X.Offset < Y.Offset;
  });
  // Objects from overlapping direct accesses.
  SmallVector<FrameObject, 16> Objects;
  for (const Access &X : A) {
    uint64_t End = uint64_t(X.Offset) + X.Size;
    if (!Objects.empty() && uint64_t(X.Offset) < Objects.back().Limit) {
      Objects.back().Limit = std::max(Objects.back().Limit, End);
    } else {
      Objects.push_back({uint64_t(X.Offset), End, {}, {}});
    }
    Objects.back().Accesses.push_back(&X);
  }
  // Bytes the function moves as a unit stay one object (see copyRuns).
  {
    SmallVector<Placed, 32> P;
    for (const Access &X : A)
      if (!X.U)
        P.push_back({X.I, uint64_t(X.Offset), X.Size});
    for (const auto &Run : copyRuns(P, DL)) {
      const uint64_t Begin = Run.first, End = Run.second;
      auto First = llvm::partition_point(Objects, [Begin](const FrameObject &O) {
        return O.Limit <= Begin;
      });
      if (First == Objects.end() || First->Begin < Begin)
        continue;
      auto Last = First + 1;
      while (Last != Objects.end() && Last->Limit <= End) {
        First->Limit = std::max(First->Limit, Last->Limit);
        First->Accesses.append(Last->Accesses.begin(), Last->Accesses.end());
        ++Last;
      }
      Objects.erase(First + 1, Last);
    }
  }
  if (!E.empty()) {
    // Orders fills and read-backs against the escapes (see
    // FilledThenReadBack); the IR does not change while objects are measured.
    std::optional<DominatorTree> LocalDT;
    DominatorTree &DT =
        GetDT ? GetDT() : LocalDT.emplace(*Frame.getFunction());
    // Each escape joins the object it points into, or starts one.
    for (const Escape &X : E) {
      uint64_t At = X.Offset;
      auto It = llvm::partition_point(Objects, [&](const FrameObject &O) {
        return O.Limit <= At;
      });
      if (It == Objects.end() || It->Begin > At)
        It = Objects.insert(It, FrameObject{At, At + 1, {}, {}});
      It->Escapes.push_back(&X);
    }
    // A frame slot is its offset: -O0 spills a value to its stack slot and
    // reloads it through another address computation of the same offset.
    DenseMap<const Instruction *, int64_t> SlotOff;
    DenseMap<int64_t, SmallVector<LoadInst *, 2>> SlotLoads;
    for (const Access &X : A)
      if (X.Ty) {
        SlotOff[X.I] = X.Offset;
        if (auto *L = dyn_cast<LoadInst>(X.I))
          SlotLoads[X.Offset].push_back(L);
      }
    // The value each register or frame-slot load reads (see storedBefore),
    // computed once: the IR does not change while objects are measured.
    DenseMap<const LoadInst *, Value *> StoredCache;
    // Cached load lists for register allocas so `reloads` does not repeatedly
    // traverse thousands of users on big functions.
    DenseMap<const AllocaInst *, SmallVector<LoadInst *, 16>> RegLoads;
    // An escaped object takes the write-only objects that directly follow
    // it (fields it initializes before handing it out), then reaches up to
    // the next object.
    SmallVector<FrameObject, 16> Merged;
    for (size_t I = 0; I < Objects.size(); ++I) {
      FrameObject O = std::move(Objects[I]);
      if (!O.Escapes.empty()) {
        // A parked frame pointer leaves the fields around it write-only.
        auto WriteOnly = [](const FrameObject &N) {
          return llvm::all_of(N.Escapes, [](const Escape *X) { return X->Parked; }) &&
                 llvm::all_of(N.Accesses, [](const Access *X) {
                   return isa<StoreInst>(X->I);
                 });
        };
        // The second word of a two-word value (consecutive arguments, or
        // fields 0 and 1 of one aggregate) that this function fills before
        // handing the object out and reads only once it has (every store
        // dominates an escape, every load is dominated by one) belongs to
        // the object: -O0 spills a two-word closure from rcx:rdx and passes
        // `catch_unwind`'s data union to `__rust_try`, whose `do_call` reads
        // both words (backupD's `do_register` dropped an `Option<Waker>`
        // whose data word stayed in a slot of its own; the callee read
        // garbage). Any field filled before and read after would take a /GS
        // cookie's slot too, so the two stores must be one value's halves.
        auto FilledThenReadBack = [&](const FrameObject &N) {
          if (!N.Escapes.empty())
            return false;
          auto EscapeUser = [](const Escape *X) {
            return dyn_cast<Instruction>(X->U->getUser());
          };
          bool Stored = false, Loaded = false;
          for (const Access *X : N.Accesses) {
            if (isa<StoreInst>(X->I)) {
              Stored = true;
              if (!llvm::any_of(O.Escapes, [&](const Escape *E) {
                    Instruction *EI = EscapeUser(E);
                    return EI && DT.dominates(X->I, EI);
                  }))
                return false;
            } else if (isa<LoadInst>(X->I)) {
              Loaded = true;
              if (!llvm::any_of(O.Escapes, [&](const Escape *E) {
                    Instruction *EI = EscapeUser(E);
                    return EI && DT.dominates(EI, X->I);
                  }))
                return false;
            } else {
              return false;
            }
          }
          return Stored && Loaded;
        };
        uint64_t Reach = O.Limit;
        using namespace PatternMatch;
        // A `&dyn Trait` hands a callee the object's address and its
        // vtable, whose second word is the object's size (std's panic
        // payload: 32 bytes, its `inner` pointer written past the 24 its
        // string field covers). The object is that many bytes. During
        // cleanup the registers are still allocas: a value stored to one
        // reaches its later loads, in other blocks too when every path
        // back to a store finds the same value (-O0's frame pointer: `lea
        // rbp, [rsp + 0x88]` on entry, `mov rcx, rbp` for a 0x28-byte
        // `memcpy` blocks later; cut at the next field read, the copy
        // overran its slot and `push_str` got a garbage length). Calls
        // clobber with explicit undef stores, so those paths disagree.
        // A frame slot is followed the same way: -O0 spills a reference
        // local (`let src = &mut x`) and reloads it for the copy (backupD's
        // hyper `Callback::drop` copied 264 bytes out of a 256-byte slot,
        // its last field in a slot of its own). A frame slot outlives the
        // calls in between; a store through a computed address could
        // change it unseen, a stale value only merges more.
        auto storedBefore = [&](LoadInst *L) -> Value * {
          if (auto It = StoredCache.find(L); It != StoredCache.end())
            return It->second;
          Value *Result = nullptr;
          auto Done = make_scope_exit([&] { StoredCache[L] = Result; });
          Value *Reg = L->getPointerOperand();
          auto LOff = SlotOff.find(L);
          const bool InFrame = LOff != SlotOff.end();
          if (!InFrame && !isa<AllocaInst>(Reg))
            return nullptr;
          auto writes = [&](const StoreInst *S) {
            if (!InFrame)
              return S->getPointerOperand() == Reg;
            auto It = SlotOff.find(S);
            return It != SlotOff.end() && It->second == LOff->second;
          };
          auto lastStore = [&](Instruction *From) -> Value * {
            for (Instruction *P = From; P; P = P->getPrevNode())
              if (auto *S = dyn_cast<StoreInst>(P); S && writes(S))
                return S->getValueOperand();
            return nullptr;
          };
          if (Value *V = lastStore(L->getPrevNode()))
            return Result = V;
          Value *Found = nullptr;
          SmallVector<BasicBlock *, 16> Work(predecessors(L->getParent()));
          SmallPtrSet<BasicBlock *, 32> Visited;
          if (Work.empty())
            return nullptr;
          while (!Work.empty()) {
            BasicBlock *B = Work.pop_back_val();
            if (!Visited.insert(B).second)
              continue;
            if (Visited.size() > 1024)
              return nullptr;
            if (Value *V = lastStore(&B->back())) {
              if (Found && Found != V)
                return nullptr;
              Found = V;
              continue;
            }
            if (pred_empty(B))
              return nullptr;
            Work.append(pred_begin(B), pred_end(B));
          }
          return Result = Found;
        };
        // The loads that may read what S stored: a register's, or a frame
        // slot's.
        auto reloads = [&](StoreInst *S) -> ArrayRef<LoadInst *> {
          if (auto It = SlotOff.find(S); It != SlotOff.end()) {
            if (auto L = SlotLoads.find(It->second); L != SlotLoads.end())
              return L->second;
            return {};
          }
          if (auto *Reg = dyn_cast<AllocaInst>(S->getPointerOperand())) {
            auto [It, New] = RegLoads.try_emplace(Reg);
            if (New) {
              for (User *RU : Reg->users())
                if (auto *L = dyn_cast<LoadInst>(RU))
                  It->second.push_back(L);
            }
            return It->second;
          }
          return {};
        };
        // The value V carries: through casts, register and frame-slot round
        // trips, and the lifter's `rep` count (`select i1 true, (mul rcx,
        // 1), 1`: aws-lc's `rep stosb` zeroed a 64-byte key into a
        // 32-byte slot).
        auto resolve = [&](Value *V) {
          for (unsigned Depth = 0; Depth < 8; ++Depth) {
            Value *X;
            if (auto *C = dyn_cast<CastInst>(V)) {
              V = C->getOperand(0);
            } else if (auto *L = dyn_cast<LoadInst>(V)) {
              Value *S = storedBefore(L);
              if (!S)
                break;
              V = S;
            } else if (auto *Sel = dyn_cast<SelectInst>(V);
                       Sel && isa<ConstantInt>(Sel->getCondition())) {
              V = cast<ConstantInt>(Sel->getCondition())->isOne() ? Sel->getTrueValue()
                                                                  : Sel->getFalseValue();
            } else if (match(V, m_Mul(m_Value(X), m_One()))) {
              V = X;
            } else {
              break;
            }
          }
          return V;
        };
        // N's word at N.Begin is the second half of the value whose first
        // half O stores 8 bytes before it, and the address handed out is
        // that value's own (a C++ -O0 frame spills two parameters next to
        // each other inside a larger local whose address escapes).
        auto PairTail = [&](const FrameObject &N) {
          auto Half = [&](const FrameObject &In, uint64_t At) {
            SmallVector<Value *, 2> Out;
            for (const Access *X : In.Accesses)
              if (auto *S = dyn_cast<StoreInst>(X->I);
                  S && uint64_t(X->Offset) == At && X->Size == 8)
                Out.push_back(resolve(S->getValueOperand()));
            return Out;
          };
          if (N.Begin < O.Begin + 8 ||
              llvm::none_of(O.Escapes, [&](const Escape *X) {
                return uint64_t(X->Offset) == N.Begin - 8;
              }))
            return false;
          for (Value *Lo : Half(O, N.Begin - 8))
            for (Value *Hi : Half(N, N.Begin)) {
              auto *ALo = dyn_cast<Argument>(Lo), *AHi = dyn_cast<Argument>(Hi);
              if (ALo && AHi && AHi->getArgNo() == ALo->getArgNo() + 1)
                return true;
              auto *ELo = dyn_cast<ExtractValueInst>(Lo);
              auto *EHi = dyn_cast<ExtractValueInst>(Hi);
              if (ELo && EHi && ELo->getAggregateOperand() == EHi->getAggregateOperand() &&
                  ELo->getIndices() == ArrayRef<unsigned>{0} &&
                  EHi->getIndices() == ArrayRef<unsigned>{1})
                return true;
            }
          return false;
        };
        // The bytes a call covers through argument V: a `&dyn Trait`'s
        // vtable size, a fixed-size copy or fill, or a size the lifter
        // recorded for a callee (see below). Zero when none.
        auto CallCovers = [&](CallBase *CB, Value *V) -> uint64_t {
          uint64_t Covers = 0;
          for (unsigned K = 0; K + 1 < CB->arg_size(); ++K)
            if (CB->getArgOperand(K) == V)
              if (std::optional<uint64_t> Size =
                      vtableObjectSize(resolve(CB->getArgOperand(K + 1))))
                Covers = std::max(Covers, *Size);
          // A fixed-size copy or fill through the address covers that
          // many bytes (an -O0 `SplitResult` moved whole by `memcpy(dst,
          // src, 0x58)`: cut at the next field read, the copy overran
          // its 8-byte slot and `ascend` got a null node).
          if (StringRef R = memRoutine(*CB); !R.empty() && CB->arg_size() >= 3 &&
              (CB->getArgOperand(0) == V ||
               (R != "memset" && CB->getArgOperand(1) == V))) {
            Value *Len = resolve(CB->getArgOperand(2));
            if (auto *CE = dyn_cast<ConstantExpr>(Len); CE && CE->isCast())
              Len = CE->getOperand(0);
            if (auto *C = dyn_cast<ConstantInt>(Len); C && C->getZExtValue() <= FrameSize)
              Covers = std::max(Covers, C->getZExtValue());
          }
          // A callee that copies or fills a fixed size through its
          // pointer argument on entry (-O0 `Arc::new(inner)` moving a
          // 0x100-byte `Inner`: cut at the next field store, the
          // copy left `thread_cap` behind and tokio spawned no
          // worker). Its body may be in another clean shard: the
          // lifter recorded the sizes on the function.
          if (const Function *Callee = CB->getCalledFunction()) {
            StringRef Copies =
                Callee->getFnAttribute("revenant.arg-copies").getValueAsString();
            while (!Copies.empty()) {
              auto [Item, Rest] = Copies.split(',');
              Copies = Rest;
              auto [ArgText, BytesText] = Item.split(':');
              unsigned K;
              uint64_t Bytes;
              if (!ArgText.getAsInteger(10, K) && !BytesText.getAsInteger(10, Bytes) &&
                  K < CB->arg_size() && CB->getArgOperand(K) == V && Bytes <= FrameSize)
                Covers = std::max(Covers, Bytes);
            }
          }
          return Covers;
        };
        // An address turned into an integer (`mov rax, rsp; mov [rax +
        // 0x28], r11`) reaches the offsets its constant arithmetic computes:
        // the objects up to the farthest such access belong to this one, or
        // those accesses land outside it. A call covering bytes through
        // such an integer counts only along register round trips that
        // provably hold it (`rcx` reaches every call): -O0 filling an array
        // of two 40-byte elements, `memcpy(arr, a, 40)` then `memcpy(arr +
        // 40, b, 40)`, cut after the first, wrote the second past its slot.
        // With `OnlyExact`, only values that provably hold the address
        // count (see the absorbed escapes below). The walk starts at P2I,
        // the address as an integer, Off bytes into the frame.
        auto IntegerWalk = [&](PtrToIntInst *P2I, int64_t Start, bool OnlyExact) {
          struct Step {
            Value *V;
            int64_t Off;
            bool Exact;
            // Came back from a frame slot.
            bool Spilled;
          };
          SmallVector<Step, 8> Work{{P2I, Start, true, false}};
          // Visited values, and whether a visit held the address exactly:
          // a register's every load is reached inexactly through each
          // store to it, and one of them visited first must not hide the
          // exact path (`lea rdx, [rsp + k]; add rdx, 4` before a copy).
          DenseMap<Value *, bool> Seen;
          while (!Work.empty()) {
            auto [V, Off, Exact, Spilled] = Work.pop_back_val();
            if (OnlyExact && !Exact)
              continue;
            auto [It, New] = Seen.try_emplace(V, Exact);
            if (!New && (It->second || !Exact))
              continue;
            It->second |= Exact;
            for (User *U : V->users()) {
              const APInt *C;
              if (match(U, m_Add(m_Specific(V), m_APInt(C))) ||
                  match(U, m_Add(m_APInt(C), m_Specific(V)))) {
                Work.push_back({U, Off + C->getSExtValue(), Exact, Spilled});
              } else if (match(U, m_Sub(m_Specific(V), m_APInt(C)))) {
                Work.push_back({U, Off - C->getSExtValue(), Exact, Spilled});
              } else if (auto *St = dyn_cast<StoreInst>(U);
                         St && St->getValueOperand() == V) {
                // Through a register slot (`store %rsp, %rax` then loads of
                // %rax): registers are still allocas when this runs. A frame
                // slot is followed only for the address itself, to the loads
                // that read this store, and from there on registers only to
                // the loads that read it too: an inexact value (any load of
                // `rcx`) spilled there carries other locals' addresses
                // (minecalc -O0's poll loop merged its argument spill into
                // the `Poll` it reads back), and so does every later load of
                // the register a reload passes through (`str::EncodeUtf16`'s
                // `buf` took the locals the slice was copied into).
                const bool ToFrame = SlotOff.count(St);
                if (ToFrame && !Exact)
                  continue;
                for (LoadInst *L : reloads(St)) {
                  const bool Holds = storedBefore(L) == V;
                  if (Holds || (!ToFrame && !Spilled))
                    Work.push_back({L, Off, Exact && Holds, Spilled || ToFrame});
                }
              } else if (auto *I2P = dyn_cast<IntToPtrInst>(U)) {
                for (User *M : I2P->users()) {
                  Type *Ty = nullptr;
                  if (auto *L = dyn_cast<LoadInst>(M))
                    Ty = L->getType();
                  else if (auto *S = dyn_cast<StoreInst>(M);
                           S && S->getPointerOperand() == I2P)
                    Ty = S->getValueOperand()->getType();
                  else if (auto *CB = dyn_cast<CallBase>(M); CB && Exact && Off >= 0)
                    Reach = std::max<uint64_t>(Reach, Off + CallCovers(CB, I2P));
                  if (Ty && Off >= 0)
                    Reach = std::max<uint64_t>(
                        Reach, Off + DL.getTypeStoreSize(Ty).getFixedValue());
                }
              } else if (auto *CB = dyn_cast<CallBase>(U); CB && Exact && Off >= 0) {
                Reach = std::max<uint64_t>(Reach, Off + CallCovers(CB, V));
              }
            }
          }
        };
        auto IntegerReach = [&](const Escape *X, bool OnlyExact) {
          if (auto *P2I = dyn_cast<PtrToIntInst>(X->U->getUser()))
            IntegerWalk(P2I, X->Offset, OnlyExact);
        };
        // The values carrying the address, and how far into the frame each
        // points: casts and round trips through registers and frame slots.
        // A reloaded reference (rustc -O3 keeps one to a local in a frame
        // slot) walks on exactly through constant offsets, as a pointer or
        // as an integer, and the copies and accesses through it count:
        // zeno's `render_into` read its 16 KiB coverage buffer 80 bytes
        // into the object the reference points at, past the 32 it was cut
        // to.
        auto CopyReach = [&](const Escape *X) {
          struct Carrier {
            Value *V;
            int64_t Off;
            // A reloaded reference, or what it computes.
            bool Reloaded;
          };
          SmallVector<Carrier, 8> Carriers{{X->U->get(), X->Offset, false}};
          SmallPtrSet<Value *, 8> SeenCarrier;
          for (unsigned N = 0; N < Carriers.size() && N < 32; ++N) {
            auto [V, Off, Reloaded] = Carriers[N];
            if (!SeenCarrier.insert(V).second)
              continue;
            for (User *U : V->users()) {
              if (auto *P2I = dyn_cast<PtrToIntInst>(U); P2I && Reloaded) {
                IntegerWalk(P2I, Off, /*OnlyExact=*/true);
              } else if (isa<CastInst>(U)) {
                Carriers.push_back({U, Off, Reloaded});
              } else if (auto *G = dyn_cast<GetElementPtrInst>(U); G && Reloaded) {
                APInt C(DL.getIndexTypeSizeInBits(G->getType()), 0);
                if (G->getPointerOperand() == V && G->accumulateConstantOffset(DL, C))
                  Carriers.push_back({G, Off + C.getSExtValue(), true});
              } else if (auto *S = dyn_cast<StoreInst>(U); S && S->getValueOperand() == V) {
                for (LoadInst *L : reloads(S))
                  if (storedBefore(L) == V)
                    Carriers.push_back({L, Off, true});
              } else if (auto *CB = dyn_cast<CallBase>(U); CB && Off >= 0) {
                Reach = std::max<uint64_t>(Reach, Off + CallCovers(CB, V));
              } else if (Reloaded && Off >= 0) {
                Type *Ty = nullptr;
                if (auto *L = dyn_cast<LoadInst>(U))
                  Ty = L->getType();
                else if (auto *St = dyn_cast<StoreInst>(U); St && St->getPointerOperand() == V)
                  Ty = St->getValueOperand()->getType();
                if (Ty)
                  Reach = std::max<uint64_t>(Reach,
                                             Off + DL.getTypeStoreSize(Ty).getFixedValue());
              }
            }
          }
        };
        // A field is a whole slot: an object known only by its escaped
        // address ([0x90, 0x91), a visitor handed to a callee) still owns
        // the rest of its 8 bytes, so the store to the field after it
        // (`[rsp + 0x98]`) directly follows it. A copy through an escape of
        // an object this one takes counts too (backupD -O0's pipeline
        // future, escaped 8 bytes into an object reached through an
        // integer: cut at the fields stored behind it, `Handle::spawn`'s
        // 0x4a8-byte copy lost its `Arc<Shared>` and the task cloned null).
        // Their integer reach counts only where it provably holds the
        // address: in general it follows every later load of the register
        // the address went through, other locals' addresses too, and
        // chained, it merged neighbouring locals (`advance_by`). The exact
        // part covers the next element of an array the function fills
        // (`lea rcx, [rsp + k]; add rcx, 0x90` before a copy: femtovg's
        // three 144-byte paints, the third copied past its slot).
        const size_t Own = O.Escapes.size();
        size_t Reached = 0;
        do {
          for (; Reached < O.Escapes.size(); ++Reached) {
            IntegerReach(O.Escapes[Reached], /*OnlyExact=*/Reached >= Own);
            CopyReach(O.Escapes[Reached]);
          }
          while (I + 1 < Objects.size() &&
                 (Objects[I + 1].Begin < Reach ||
                  (Objects[I + 1].Begin <= alignTo(O.Limit, 8) &&
                   (WriteOnly(Objects[I + 1]) ||
                    (FilledThenReadBack(Objects[I + 1]) &&
                     PairTail(Objects[I + 1])))))) {
            FrameObject &N = Objects[++I];
            O.Limit = std::max(O.Limit, N.Limit);
            O.Accesses.append(N.Accesses.begin(), N.Accesses.end());
            O.Escapes.append(N.Escapes.begin(), N.Escapes.end());
          }
        } while (Reached < O.Escapes.size());
        O.Limit = std::max(O.Limit, Reach);
        O.Limit = std::max(O.Limit, I + 1 < Objects.size()
                                        ? Objects[I + 1].Begin
                                        : FrameSize);
      }
      Merged.push_back(std::move(O));
    }
    Objects = std::move(Merged);
    // A run of adjacent write-only slots of one type is an array this
    // function fills and something else reads (an initializer list): one
    // object, not dead scalars.
    Merged.clear();
    auto Element = [&](const FrameObject &O) -> Type * {
      if (!O.Escapes.empty() || O.Accesses.empty())
        return nullptr;
      Type *T = O.Accesses.front()->Ty;
      for (const Access *X : O.Accesses)
        if (!isa<StoreInst>(X->I) || X->Ty != T ||
            uint64_t(X->Offset) != O.Begin)
          return nullptr;
      return DL.getTypeStoreSize(T) == O.Limit - O.Begin ? T : nullptr;
    };
    for (size_t I = 0; I < Objects.size(); ++I) {
      FrameObject O = std::move(Objects[I]);
      Type *T = Element(O);
      size_t N = 1;
      while (T && I + 1 < Objects.size() &&
             Objects[I + 1].Begin == O.Limit && Element(Objects[I + 1]) == T) {
        FrameObject &Next = Objects[++I];
        O.Limit = Next.Limit;
        O.Accesses.append(Next.Accesses.begin(), Next.Accesses.end());
        ++N;
      }
      if (N > 1)
        O.Ty = ArrayType::get(T, N);
      Merged.push_back(std::move(O));
    }
    Objects = std::move(Merged);
  }
  IRBuilder<> Entry(&Frame);
  // One function can hold several frames (a funclet's next to its
  // parent's, a frame per inlined call): the frame alloca's name and
  // address tell them apart. Compute the owner string and metadata kind IDs
  // once per frame rather than per split slot.
  LLVMContext &C = Frame.getContext();
  MDString *OwnerMD = nullptr;
  unsigned FrameOffKind = 0;
  unsigned FrameSlotKind = 0;
  ConstantAsMetadata *FrameSizeMD = nullptr;
  if (AllSlots || !E.empty()) {
    std::string Owner =
        (Frame.getFunction()->getName() + "/" + Frame.getName()).str();
    if (std::optional<uint64_t> VA = ir::getInstructionVA(Frame))
      Owner += "@" + utohexstr(*VA);
    OwnerMD = MDString::get(C, Owner);
    if (AllSlots)
      FrameOffKind = C.getMDKindID(FrameOffsetMD);
    if (!E.empty()) {
      FrameSlotKind = C.getMDKindID(FrameSlotMD);
      FrameSizeMD = ConstantAsMetadata::get(Entry.getInt64(FrameSize));
    }
  }
  for (const FrameObject &O : Objects) {
    Type *Ty = O.Ty;
    if (!Ty && !O.Accesses.empty()) {
      Ty = O.Accesses.front()->Ty;
      for (const Access *X : O.Accesses)
        if (uint64_t(X->Offset) != O.Begin || X->Ty != Ty)
          Ty = nullptr;
      if (Ty && DL.getTypeStoreSize(Ty) != O.Limit - O.Begin)
        Ty = nullptr;
    }
    bool Scalar = Ty && !Ty->isAggregateType() && O.Escapes.empty();
    if (!Ty)
      Ty = ArrayType::get(Entry.getInt8Ty(), O.Limit - O.Begin);
    auto *Slot = Entry.CreateAlloca(Ty, nullptr, "stack_" + Twine(O.Begin));
    Slot->setAlignment(commonAlignment(Frame.getAlign(), O.Begin));
    provenance(Slot, Frame);
    if (Scalar && ScalarSlots)
      ScalarSlots->push_back(Slot);
    ConstantAsMetadata *BeginMD =
        (AllSlots || !E.empty())
            ? ConstantAsMetadata::get(Entry.getInt64(O.Begin))
            : nullptr;
    if (AllSlots) {
      AllSlots->push_back(Slot);
      // Where the slot sat in which frame, for `revenant-o0-slots` (see
      // mergeCopiedSlots), which drops the mark.
      Slot->setMetadata(FrameOffKind, MDNode::get(C, {BeginMD, OwnerMD}));
    }
    // An escape-split frame's object extents are inferred: mark each slot
    // with its frame, offset and the frame's size so the source stage can
    // rejoin the whole frame (`revenant.frame.slot` = !{frame owner,
    // offset, frame size}); later passes may drop the slots at its end.
    if (!E.empty())
      Slot->setMetadata(FrameSlotKind,
                        MDNode::get(C, {OwnerMD, BeginMD, FrameSizeMD}));
    for (const Access *X : O.Accesses) {
      IRBuilder<> B(X->I);
      Value *P = Slot;
      if (uint64_t(X->Offset) != O.Begin)
        P = B.CreateGEP(B.getInt8Ty(), Slot,
                        B.getInt64(uint64_t(X->Offset) - O.Begin));
      provenance(P, *X->I);
      if (X->U)
        X->U->set(P);
      else if (auto *L = dyn_cast<LoadInst>(X->I))
        L->setOperand(0, P);
      else
        cast<StoreInst>(X->I)->setOperand(1, P);
    }
    for (const Escape *X : O.Escapes) {
      Value *P = Slot;
      if (uint64_t(X->Offset) != O.Begin) {
        auto *UserI = cast<Instruction>(X->U->getUser());
        IRBuilder<> B(UserI);
        P = B.CreateGEP(B.getInt8Ty(), Slot,
                        B.getInt64(uint64_t(X->Offset) - O.Begin));
        provenance(P, *UserI);
      }
      X->U->set(P);
    }
  }
  // Delete the old address tree bottom-up once all memory users moved.
  SmallVector<Instruction *, 32> Dead;
  for (Value *V : Seen)
    if (V != &Frame)
      Dead.push_back(cast<Instruction>(V));
  while (!Dead.empty()) {
    bool Progress = false;
    for (size_t J = 0; J < Dead.size();)
      if (Dead[J]->use_empty()) {
        Dead[J]->eraseFromParent();
        Dead[J] = Dead.back();
        Dead.pop_back();
        Progress = true;
      } else {
        ++J;
      }
    if (!Progress)
      break;
  }
  if (Frame.use_empty())
    Frame.eraseFromParent();
  return true;
}
/// `ptrtoint @g` (or its `ptrtoaddr` form), seen through the `mul x, 1` the
/// lift spells a scale-1 index with; null for anything else.
Value *symbolOperand(Value *X) {
  if (auto *M = dyn_cast<BinaryOperator>(X);
      M && M->getOpcode() == Instruction::Mul)
    if (auto *One = dyn_cast<ConstantInt>(M->getOperand(1)); One && One->isOne())
      X = M->getOperand(0);
  return isa<PtrToIntOperator, PtrToAddrOperator>(X) ? X : nullptr;
}
// Integral pointers have the same modular address arithmetic as machine
// registers. Never add inbounds/no-wrap: machine arithmetic can wrap.
Value *pointerFor(Value *V, Type *PT, IRBuilder<> &B, const DataLayout &DL,
                  DenseMap<Value *, PHINode *> &PointerPhis,
                  unsigned Depth = 0) {
  if (Depth > 16 || !V->getType()->isIntegerTy(DL.getPointerTypeSizeInBits(PT)))
    return nullptr;
  // PtrToIntOperator also covers the folded ConstantExpr form, so a
  // constant `ptrtoint @g` inedge unwraps to the global directly.
  if (auto *P = dyn_cast<PtrToIntOperator>(V))
    return P->getPointerOperand()->getType() == PT ? P->getPointerOperand()
                                                 : nullptr;
  if (auto *P = dyn_cast<PtrToAddrOperator>(V))
    return P->getPointerOperand()->getType() == PT ? P->getPointerOperand()
                                                 : nullptr;
  // No other constant is pointer-derivable: lifting knows nothing about
  // absolute values, so wrapping a bare ConstantInt sentinel (-1, -2,
  // whatever the register held) in inttoptr invents a pointer from nothing
  // and hands downstream passes a ConstantExpr they must treat as opaque.
  // Refuse; the caller keeps the value integer-typed instead.
  if (isa<Constant>(V))
    return nullptr;
  if (auto *Phi = dyn_cast<PHINode>(V)) {
    auto It = PointerPhis.find(Phi);
    if (It != PointerPhis.end())
      return It->second;
    for (unsigned J = 0; J < Phi->getNumIncomingValues(); ++J) {
      BasicBlock *Pred = Phi->getIncomingBlock(J);
      if (isa<InvokeInst>(Pred->getTerminator()) || Pred->isEHPad())
        return nullptr;
      // A constant inedge must already hold a pointer-derived value
      // (ptrtoint of a symbol). Anything else, most often a -1 sentinel,
      // would arrive here only through the inttoptr fallback, which folds
      // to a ConstantExpr. The integer phi keeps the original semantics,
      // so decline before P exists: an abandoned phi could not be erased
      // once a cyclic partner already references it.
      if (isa<Constant>(Phi->getIncomingValue(J)) &&
          !pointerFor(Phi->getIncomingValue(J), PT, B, DL, PointerPhis,
                      Depth + 1))
        return nullptr;
    }
    auto *P = PHINode::Create(PT, Phi->getNumIncomingValues(),
                             Phi->getName() + ".ptr", Phi->getIterator());
    PointerPhis[Phi] = P;
    provenance(P, *Phi);
    for (unsigned J = 0; J < Phi->getNumIncomingValues(); ++J) {
      BasicBlock *Pred = Phi->getIncomingBlock(J);
      int Prior = P->getBasicBlockIndex(Pred);
      if (Prior >= 0) {
        P->addIncoming(P->getIncomingValue(Prior), Pred);
        continue;
      }
      IRBuilder<> Edge(Pred->getTerminator());
      Value *Incoming = Phi->getIncomingValue(J);
      Value *Ptr = pointerFor(Incoming, PT, Edge, DL, PointerPhis, Depth + 1);
      if (!Ptr) {
        if (isa<Constant>(Incoming)) {
          // Unreachable per the inedge scan; keep a non-folding cast so a
          // contract drift can never smuggle in a ConstantExpr.
          Ptr = CastInst::Create(Instruction::IntToPtr, Incoming, PT,
                                 Incoming->getName() + ".ptr",
                                 Pred->getTerminator()->getIterator());
        } else {
          Ptr = Edge.CreateIntToPtr(Incoming, PT);
        }
        provenance(Ptr, *Phi);
      }
      P->addIncoming(Ptr, Pred);
    }
    return P;
  }
  auto *Op = dyn_cast<BinaryOperator>(V);
  if (!Op)
    return nullptr;
  // `or disjoint` is an add without carries: InstCombine turns `add` into
  // it once a 16-byte-aligned frame slot's low bits are known zero.
  const bool IsAdd =
      Op->getOpcode() == Instruction::Add ||
      (Op->getOpcode() == Instruction::Or && cast<PossiblyDisjointInst>(Op)->isDisjoint());
  if ((!IsAdd && Op->getOpcode() != Instruction::Sub) ||
      (isa<OverflowingBinaryOperator>(Op) &&
       (Op->hasNoUnsignedWrap() || Op->hasNoSignedWrap())))
    return nullptr;
  // `index + ptrtoint @g` addresses into @g: the symbol is the base even
  // when the index is a register that a loop also steps (a pointer phi
  // built for the index would start from whatever the index started at,
  // often 0, and hand the store a null-based address).
  Value *Base = nullptr;
  Value *Offset = Op->getOperand(1);
  if (IsAdd && symbolOperand(Op->getOperand(1)) &&
      !symbolOperand(Op->getOperand(0))) {
    Base = pointerFor(symbolOperand(Op->getOperand(1)), PT, B, DL, PointerPhis,
                      Depth + 1);
    Offset = Op->getOperand(0);
  }
  // A register that starts at zero and steps (`xor r8d, r8d` ... `add r8,
  // 0x20`, an offset induction) is no base: `add r8, r15` addresses r15's
  // object. A pointer phi built for r8 would start at null, and the
  // optimizer proves every access through `gep null, ...` undefined and
  // deletes the loop (yaml's vector reallocation).
  auto zeroish = [](Value *X) {
    auto strip = [](Value *V) {
      while (auto *C = dyn_cast<CastInst>(V))
        V = C->getOperand(0);
      return V;
    };
    for (int K = 0; K < 4; ++K) {
      if (auto *C = dyn_cast<ConstantInt>(X))
        return C->isZero();
      auto *I = dyn_cast<Instruction>(X);
      if (!I)
        return false;
      // `xor r8d, r8d` lifts as `xor (trunc r8), (trunc r8)`, one trunc
      // per operand read.
      if (I->getOpcode() == Instruction::Xor &&
          strip(I->getOperand(0)) == strip(I->getOperand(1)))
        return true;
      if (!isa<ZExtInst, TruncInst, SExtInst>(I))
        return false;
      X = I->getOperand(0);
    }
    return false;
  };
  auto offsetPhi = [&](Value *X) {
    auto *Phi = dyn_cast<PHINode>(X);
    return Phi && llvm::any_of(Phi->incoming_values(),
                               [&](Value *In) { return zeroish(In); });
  };
  if (!Base && IsAdd &&
      offsetPhi(Op->getOperand(0)) && !offsetPhi(Op->getOperand(1))) {
    Base = pointerFor(Op->getOperand(1), PT, B, DL, PointerPhis, Depth + 1);
    Offset = Op->getOperand(0);
    if (!Base && Op->getOpcode() == Instruction::Add && !isa<Constant>(Op->getOperand(1))) {
      Base = B.CreateIntToPtr(Op->getOperand(1), PT, "base.ptr");
      provenance(Base, *Op);
    }
  }
  if (!Base) {
    Base = pointerFor(Op->getOperand(0), PT, B, DL, PointerPhis, Depth + 1);
    Offset = Op->getOperand(1);
  }
  if (!Base && IsAdd) {
    Base = pointerFor(Op->getOperand(1), PT, B, DL, PointerPhis, Depth + 1);
    Offset = Op->getOperand(0);
  }
  // Before mem2reg both operands of `[rax + r8]` are register-slot loads:
  // nothing tells the pointer from the counter yet. Choosing rax there
  // would let the pointer phi built after promotion start at rax's 0 (a
  // null base), and the optimizer deletes every access through it
  // (ring's `table_select`). The runs after promotion see the phis.
  // A load of a general-purpose register slot (`%rax` ... `%r15`, as the
  // lift names them). Frame slots of unoptimized code are allocas too, but
  // mem2reg never promotes them, so their loads say nothing about later.
  auto unpromoted = [](Value *X) {
    // The lift spells a scale-1 index as `mul x, 1`.
    if (auto *M = dyn_cast<BinaryOperator>(X);
        M && M->getOpcode() == Instruction::Mul)
      if (auto *One = dyn_cast<ConstantInt>(M->getOperand(1)); One && One->isOne())
        X = M->getOperand(0);
    auto *L = dyn_cast<LoadInst>(X);
    auto *A = L ? dyn_cast<AllocaInst>(L->getPointerOperand()) : nullptr;
    if (!A)
      return false;
    static constexpr StringLiteral Gprs[] = {
        "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "r8",
        "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};
    return llvm::is_contained(Gprs, A->getName());
  };
  if (!Base && IsAdd &&
      unpromoted(Op->getOperand(0)) && unpromoted(Op->getOperand(1)))
    return nullptr;
  if (!Base) {
    // A constant first operand is not pointer-derivable either; converting
    // it here would only restate the value as an inttoptr ConstantExpr.
    // An `or` with no pointer side is the integer it says: a tag set in
    // the low bits (`io::Error`'s `ptr << 2 | 1`), not an offset.
    if (isa<Constant>(Op->getOperand(0)) || Op->getOpcode() == Instruction::Or)
      return nullptr;
    // A first operand that computes to a constant (`imul rax, rax, 0` of
    // an -O0 array index) is no base either: `gep null, x` makes the
    // access undefined and the optimizer deleted SQLite's `walIndexHdr`
    // after its first call. The other operand addresses the object.
    unsigned K = 0;
    if (IsAdd &&
        computeKnownBits(Op->getOperand(0), DL).isConstant() &&
        !isa<Constant>(Op->getOperand(1)) &&
        !computeKnownBits(Op->getOperand(1), DL).isConstant())
      K = 1;
    Base = B.CreateIntToPtr(Op->getOperand(K), PT, "base.ptr");
    provenance(Base, *Op);
    Offset = Op->getOperand(1 - K);
  }
  if (Op->getOpcode() == Instruction::Sub) {
    Offset = B.CreateNeg(Offset);
    provenance(Offset, *Op);
  }
  Value *G = B.CreateGEP(B.getInt8Ty(), Base, Offset, "address");
  provenance(G, *Op);
  return G;
}
// Load/store types are the same evidence TypeInference collects for DI.
// A byte displacement may become an element index only when exactly divisible.
bool typeGEP(GetElementPtrInst &G, const DataLayout &DL) {
  if (!G.getSourceElementType()->isIntegerTy(8) || G.getNumIndices() != 1)
    return false;
  Type *Ty = nullptr;
  for (User *U : G.users()) {
    Type *T = nullptr;
    if (auto *L = dyn_cast<LoadInst>(U))
      T = L->getType();
    else if (auto *S = dyn_cast<StoreInst>(U)) {
      if (S->getPointerOperand() != &G)
        return false;
      T = S->getValueOperand()->getType();
    } else
      return false;
    if (Ty && Ty != T)
      return false;
    Ty = T;
  }
  if (!Ty || Ty->isIntegerTy(8))
    return false;
  TypeSize Size = DL.getTypeAllocSize(Ty);
  if (Size.isScalable() || !Size.getFixedValue())
    return false;
  uint64_t Bytes = Size.getFixedValue();
  Value *Index = G.getOperand(1);
  if (auto *C = dyn_cast<ConstantInt>(Index)) {
    if (C->getSExtValue() % int64_t(Bytes))
      return false;
    Index = ConstantInt::get(Index->getType(), C->getSExtValue() / int64_t(Bytes));
  } else if (auto *Op = dyn_cast<BinaryOperator>(Index)) {
    if (G.getNoWrapFlags() != GEPNoWrapFlags::none() ||
        (Op->getOpcode() != Instruction::Mul &&
         Op->getOpcode() != Instruction::Shl) ||
        !Index->getType()->isIntegerTy(DL.getIndexTypeSizeInBits(G.getType())) ||
        Op->hasNoUnsignedWrap() || Op->hasNoSignedWrap())
      return false;
    auto *C = dyn_cast<ConstantInt>(Op->getOperand(1));
    if (!C)
      return false;
    if (Op->getOpcode() == Instruction::Mul && C->equalsInt(Bytes))
      Index = Op->getOperand(0);
    else if (Op->getOpcode() == Instruction::Shl && C->getZExtValue() < 63 &&
             (uint64_t(1) << C->getZExtValue()) == Bytes)
      Index = Op->getOperand(0);
    else
      return false;
  } else
    return false;
  IRBuilder<> B(&G);
  Value *Typed = B.CreateGEP(Ty, G.getPointerOperand(), Index, "element");
  if (auto *TG = dyn_cast<GetElementPtrInst>(Typed))
    TG->setNoWrapFlags(G.getNoWrapFlags());
  provenance(Typed, G);
  G.replaceAllUsesWith(Typed);
  G.eraseFromParent();
  return true;
}
bool narrow(TruncInst &T) {
  auto *Op = dyn_cast<BinaryOperator>(T.getOperand(0));
  if (!Op || !Op->getType()->isIntegerTy(64))
    return false;
  switch (Op->getOpcode()) {
  case Instruction::Add: case Instruction::Sub: case Instruction::Mul:
    if (Op->hasNoUnsignedWrap() || Op->hasNoSignedWrap())
      return false;
    break;
  case Instruction::And: case Instruction::Or: case Instruction::Xor:
    break;
  default:
    return false;
  }
  // Low N bits of modular arithmetic depend only on low N operand bits.
  // Flags must not carry over: wide nsw/nuw says nothing about narrow overflow.
  IRBuilder<> B(&T);
  Value *L = B.CreateTrunc(Op->getOperand(0), T.getType());
  Value *R = B.CreateTrunc(Op->getOperand(1), T.getType());
  provenance(L, *Op);
  provenance(R, *Op);
  Value *V = B.CreateBinOp(Instruction::BinaryOps(Op->getOpcode()), L, R,
                         "narrow");
  provenance(V, T);
  T.replaceAllUsesWith(V);
  T.eraseFromParent();
  return true;
}
bool narrowPhi(PHINode &P) {
  if (!P.getType()->isIntegerTy(64))
    return false;
  unsigned Extension = 0;
  for (Value *V : P.incoming_values()) {
    if (V == &P || isa<ConstantInt>(V))
      continue;
    auto *C = dyn_cast<CastInst>(V);
    if (!C || !C->getSrcTy()->isIntegerTy(32) ||
        (C->getOpcode() != Instruction::ZExt &&
         C->getOpcode() != Instruction::SExt))
      return false;
    if (Extension && Extension != C->getOpcode())
      return false;
    Extension = C->getOpcode();
  }
  if (!Extension)
    return false;
  for (Value *V : P.incoming_values())
    if (auto *C = dyn_cast<ConstantInt>(V))
      if ((Extension == Instruction::ZExt && !C->getValue().isIntN(32)) ||
          (Extension == Instruction::SExt && !C->getValue().isSignedIntN(32)))
        return false;
  auto *N = PHINode::Create(Type::getInt32Ty(P.getContext()),
                            P.getNumIncomingValues(), P.getName() + ".i32",
                            P.getIterator());
  provenance(N, P);
  for (unsigned J = 0; J < P.getNumIncomingValues(); ++J) {
    Value *V = P.getIncomingValue(J);
    if (V == &P)
      V = N;
    else if (auto *C = dyn_cast<ConstantInt>(V))
      V = ConstantInt::get(N->getType(), C->getValue().trunc(32));
    else
      V = cast<CastInst>(V)->getOperand(0);
    N->addIncoming(V, P.getIncomingBlock(J));
  }
  IRBuilder<> B(&*P.getParent()->getFirstInsertionPt());
  Value *Wide = B.CreateCast(Instruction::CastOps(Extension), N, P.getType());
  provenance(Wide, P);
  P.replaceAllUsesWith(Wide);
  P.eraseFromParent();
  return true;
}
// Integer phi -> pointer phi of the same block that holds the same address
// on every edge. Lifting gives a register that holds a pointer across a
// loop a pointer phi next to its integer phi (`rax.0.ptr` next to `rax.0`)
// while the integer one still feeds a compare, and both step every
// iteration (`add i64 %rax.0, 8` and `getelementptr i8, ptr %rax.0.ptr, 8`).
using TwinPairs = DenseSet<std::pair<PHINode *, PHINode *>>;

// Whether integer A and pointer B hold the same address, given the twin
// pairs: B converts A, A converts B, both are twin phis, or both step
// same-address bases by one byte offset.
bool sameAddress(Value *A, Value *B, const TwinPairs &Pairs,
                 const DataLayout &DL, unsigned Depth = 0) {
  if (auto *IP = dyn_cast<PHINode>(A))
    if (auto *PP = dyn_cast<PHINode>(B))
      return Pairs.count({IP, PP});
  if (auto *C = dyn_cast<IntToPtrInst>(B))
    if (C->getOperand(0) == A)
      return true;
  if (auto *P = dyn_cast<PtrToIntOperator>(A))
    if (P->getPointerOperand() == B)
      return true;
  if (Depth > 4)
    return false;
  auto *Step = dyn_cast<BinaryOperator>(A);
  auto *G = dyn_cast<GEPOperator>(B);
  if (!Step || !G || Step->getOpcode() != Instruction::Add)
    return false;
  for (unsigned K = 0; K < 2; ++K) {
    Value *Offset = Step->getOperand(1 - K);
    if (!sameAddress(Step->getOperand(K), G->getPointerOperand(), Pairs, DL,
                     Depth + 1))
      continue;
    // `getelementptr i8, ptr B, Offset`, or a typed form with the same
    // constant byte offset.
    if (G->getNumIndices() == 1 && G->getSourceElementType()->isIntegerTy(8) &&
        G->getOperand(1) == Offset)
      return true;
    APInt Bytes(DL.getIndexTypeSizeInBits(G->getType()), 0);
    auto *CI = dyn_cast<ConstantInt>(Offset);
    if (CI && G->accumulateConstantOffset(DL, Bytes) &&
        Bytes.getSExtValue() == CI->getSExtValue())
      return true;
  }
  return false;
}

// The twin pairs of F: every pointer-sized integer phi with uses against
// the pointer phis of its block (only the one this run built, when there
// is one), then pairs whose edges disagree are dropped until the remaining
// pairs hold each other up (twin phis feed twin phis across blocks).
MapVector<PHINode *, PHINode *>
findTwins(Function &F, const DataLayout &DL,
          const DenseMap<Value *, PHINode *> &PointerPhis) {
  SmallVector<std::pair<PHINode *, PHINode *>, 16> Order;
  TwinPairs Pairs;
  for (BasicBlock &BB : F) {
    SmallVector<PHINode *, 8> Ptrs;
    for (PHINode &Phi : BB.phis())
      if (Phi.getType()->isPointerTy() &&
          Phi.getType()->getPointerAddressSpace() == 0)
        Ptrs.push_back(&Phi);
    if (Ptrs.empty())
      continue;
    for (PHINode &Phi : BB.phis()) {
      if (Phi.use_empty() || !Phi.getType()->isIntegerTy(
                                 DL.getPointerTypeSizeInBits(Ptrs[0]->getType())))
        continue;
      if (PHINode *Own = PointerPhis.lookup(&Phi)) {
        Order.push_back({&Phi, Own});
        continue;
      }
      for (PHINode *P : Ptrs)
        if (P->getNumIncomingValues() == Phi.getNumIncomingValues())
          Order.push_back({&Phi, P});
    }
  }
  Pairs.insert(Order.begin(), Order.end());
  auto EdgesAgree = [&](PHINode *I, PHINode *P) {
    for (unsigned J = 0; J < I->getNumIncomingValues(); ++J) {
      int K = P->getBasicBlockIndex(I->getIncomingBlock(J));
      if (K < 0 || !sameAddress(I->getIncomingValue(J), P->getIncomingValue(K),
                                Pairs, DL))
        return false;
    }
    return true;
  };
  for (bool Dropped = true; Dropped;) {
    Dropped = false;
    for (auto &Pair : Order)
      if (Pairs.count(Pair) && !EdgesAgree(Pair.first, Pair.second)) {
        Pairs.erase(Pair);
        Dropped = true;
      }
  }
  MapVector<PHINode *, PHINode *> Twins;
  for (auto &Pair : Order)
    if (Pairs.count(Pair))
      Twins.insert(Pair);
  return Twins;
}

// Integer twin webs go when nothing but compares reads them: the compares
// take the pointers, so a loop keeps one pointer variable, as the source
// has. The web is the twin phis plus `add`/`sub` steps of a twin phi by
// an offset. A member stays while any reader outside the web is not a
// compare that can take a pointer (a store, a call, a constant bound).
bool mergeTwins(Function &F, const DataLayout &DL,
                DenseMap<Value *, PHINode *> &PointerPhis) {
  MapVector<PHINode *, PHINode *> Twins = findTwins(F, DL, PointerPhis);
  if (Twins.empty())
    return false;
  // Step -> the twin phi it steps, its offset, and the pointer twin the
  // step already has when it feeds a twin phi (that phi's incoming).
  struct StepOf {
    PHINode *Base;
    Value *Offset;
    Value *Twin = nullptr;
  };
  MapVector<Instruction *, StepOf> Steps;
  for (auto &[I, P] : Twins)
    for (User *U : I->users()) {
      auto *S = dyn_cast<BinaryOperator>(U);
      if (!S || (S->getOpcode() != Instruction::Add &&
                 S->getOpcode() != Instruction::Sub))
        continue;
      Value *Offset = S->getOperand(S->getOperand(0) == I ? 1 : 0);
      if (S->getOpcode() == Instruction::Sub && S->getOperand(0) != I)
        continue;
      auto *OffsetPhi = dyn_cast<PHINode>(Offset);
      if (Offset == I || (OffsetPhi && Twins.count(OffsetPhi)))
        continue;
      Steps.insert({S, {I, Offset}});
    }
  for (auto &[I, P] : Twins)
    for (unsigned J = 0; J < I->getNumIncomingValues(); ++J)
      if (auto *S = dyn_cast<Instruction>(I->getIncomingValue(J))) {
        auto It = Steps.find(S);
        if (It != Steps.end() && !It->second.Twin)
          It->second.Twin = P->getIncomingValueForBlock(I->getIncomingBlock(J));
      }
  auto IsMember = [&](Value *V) {
    auto *Phi = dyn_cast<PHINode>(V);
    return (Phi && Twins.count(Phi)) ||
           (isa<Instruction>(V) && Steps.count(cast<Instruction>(V)));
  };
  // A compare can take pointers unless one side is a constant other than
  // null: that would invent a pointer.
  auto PointerCompare = [&](User *U) {
    auto *C = dyn_cast<ICmpInst>(U);
    if (!C)
      return false;
    for (Value *Op : C->operands())
      if (!IsMember(Op) && isa<Constant>(Op) && !isa<PtrToIntOperator>(Op) &&
          !(isa<ConstantInt>(Op) && cast<ConstantInt>(Op)->isZero()))
        return false;
    return true;
  };
  SetVector<Instruction *> Dead;
  for (auto &[I, P] : Twins)
    Dead.insert(I);
  for (auto &[S, Of] : Steps)
    Dead.insert(S);
  for (bool Dropped = true; Dropped;) {
    SmallVector<Instruction *, 8> Drop;
    for (Instruction *M : Dead)
      if (any_of(M->users(), [&](User *U) {
            return !Dead.count(cast<Instruction>(U)) && !PointerCompare(U);
          }))
        Drop.push_back(M);
    for (Instruction *M : Drop)
      Dead.remove(M);
    Dropped = !Drop.empty();
  }
  if (Dead.empty())
    return false;
  // The pointer form of member M at compare C. A twin phi sits next to its
  // integer phi, which dominates C. A step reuses its twin when that is
  // before C or can move up to C (it was built at the end of its block),
  // and is rebuilt from its base's twin otherwise.
  auto Available = [&](Value *Twin, ICmpInst *C) {
    auto *TI = dyn_cast<Instruction>(Twin);
    if (!TI)
      return true;
    if (TI->getParent() != C->getParent() || isa<PHINode>(TI))
      return false;
    if (TI->comesBefore(C))
      return true;
    for (Value *Op : TI->operands())
      if (auto *OI = dyn_cast<Instruction>(Op))
        if (OI->getParent() == C->getParent() && !isa<PHINode>(OI) &&
            !OI->comesBefore(C))
          return false;
    TI->moveBefore(C->getIterator());
    return true;
  };
  auto TwinAt = [&](Value *M, ICmpInst *C) -> Value * {
    if (auto *Phi = dyn_cast<PHINode>(M))
      return Twins.lookup(Phi);
    const StepOf &Of = Steps.find(cast<Instruction>(M))->second;
    if (Of.Twin && Available(Of.Twin, C))
      return Of.Twin;
    IRBuilder<> B(C);
    Value *Offset = Of.Offset;
    if (cast<BinaryOperator>(M)->getOpcode() == Instruction::Sub)
      Offset = B.CreateNeg(Offset);
    Value *G = B.CreateGEP(B.getInt8Ty(), Twins.lookup(Of.Base), Offset,
                           "address");
    provenance(Offset, *cast<Instruction>(M));
    provenance(G, *cast<Instruction>(M));
    return G;
  };
  SmallVector<ICmpInst *, 8> Cmps;
  for (Instruction *M : Dead)
    for (User *U : M->users())
      if (auto *C = dyn_cast<ICmpInst>(U))
        if (!is_contained(Cmps, C))
          Cmps.push_back(C);
  for (ICmpInst *C : Cmps) {
    Type *PT = Twins.front().second->getType();
    IRBuilder<> B(C);
    Value *Ops[2];
    for (unsigned K = 0; K < 2; ++K) {
      Value *Op = C->getOperand(K);
      if (IsMember(Op)) {
        Ops[K] = TwinAt(Op, C);
      } else if (isa<ConstantInt>(Op)) {
        Ops[K] = ConstantPointerNull::get(cast<PointerType>(PT));
      } else if (Value *Ptr = pointerFor(Op, PT, B, DL, PointerPhis)) {
        Ops[K] = Ptr;
      } else {
        Ops[K] = B.CreateIntToPtr(Op, PT, Op->getName() + ".ptr");
        provenance(Ops[K], *C);
      }
    }
    Value *New = B.CreateICmp(C->getPredicate(), Ops[0], Ops[1]);
    provenance(New, *C);
    New->takeName(C);
    C->replaceAllUsesWith(New);
    C->eraseFromParent();
  }
  for (Instruction *M : Dead)
    M->replaceAllUsesWith(PoisonValue::get(M->getType()));
  for (Instruction *M : Dead) {
    PointerPhis.erase(M);
    M->eraseFromParent();
  }
  return true;
}
// The allocation a frame address is derived from (through constant GEPs).
const AllocaInst *frameBase(const Value *P) {
  while (const auto *G = dyn_cast<GetElementPtrInst>(P))
    P = G->getPointerOperand();
  return dyn_cast<AllocaInst>(P);
}
bool isFrame(const AllocaInst *A) {
  return A && A->getName().contains("frame");
}
// An unoptimized build stores every register argument to the frame before
// anything else reads it: the lifted entry block reads the argument
// register once and stores that value to a frame slot (clang -O0 parameter
// allocas, MSVC /Od home slots). Optimized code keeps arguments in
// registers. Stack arguments already arrive in the frame. A function
// without arguments has no such evidence and stays optimized. The stores
// sit in the prologue: right after `sub rsp` (clang), before the
// callee-saved pushes (MSVC /Od) or after the /GS cookie. Optimized code
// that spills an argument (register pressure, a taken address) does it
// later. rustc -O0 spills only what it describes in debug info; the driver
// decides for a rustc binary as a whole (lib/CAPI/Unoptimized.h).
bool spillsArguments(Function &F) {
  if (F.arg_empty())
    return false;
  BasicBlock &Entry = F.getEntryBlock();
  // Only the raw lift has the frame byte array and the register slots; a
  // later run (after mem2reg, or with an unsplit escaping frame) would read
  // an ordinary store of an argument as its spill.
  bool HasFrame = false, HasRegisters = false;
  for (Instruction &I : Entry)
    if (auto *A = dyn_cast<AllocaInst>(&I)) {
      HasFrame |= isFrame(A);
      HasRegisters |= A->getName() == "rax";
    }
  if (!HasFrame || !HasRegisters)
    return false;
  // Position of each machine instruction of the entry block.
  DenseMap<uint64_t, unsigned> Position;
  for (Instruction &I : Entry)
    if (auto VA = ir::getInstructionVA(I))
      Position.try_emplace(*VA, Position.size());
  const unsigned PrologueLimit = F.arg_size() + 6;
  auto InPrologue = [&](Instruction &I) {
    auto VA = ir::getInstructionVA(I);
    if (!VA)
      return false;
    auto It = Position.find(*VA);
    return It != Position.end() && It->second <= PrologueLimit;
  };
  // Whether argument A is spilled as an unoptimized prologue does it. An
  // argument whose register the entry block never reads before replacing
  // it (`main`'s unused argv and envp) carries no evidence either way.
  enum class Spill { Yes, Unread, No };
  auto SpillOf = [&](Argument &A) -> Spill {
    // The register the argument arrives in: `store %A, ptr %reg`, the
    // argument possibly extended or bit-cast to the register's width.
    AllocaInst *Reg = nullptr;
    bool InFrame = false;
    SmallVector<Value *, 4> Vals{&A};
    for (unsigned K = 0; K < Vals.size() && K < 8; ++K)
      for (User *U : Vals[K]->users()) {
        if (auto *C = dyn_cast<CastInst>(U)) {
          Vals.push_back(C);
          continue;
        }
        auto *S = dyn_cast<StoreInst>(U);
        if (!S || S->getValueOperand() != Vals[K] || S->getParent() != &Entry)
          continue;
        if (auto *R = dyn_cast<AllocaInst>(S->getPointerOperand()); R && !isFrame(R))
          Reg = R;
        else if (A.getArgNo() >= 4 && isFrame(frameBase(S->getPointerOperand())))
          InFrame = true; // a stack parameter the lifter placed in the frame
      }
    if (InFrame)
      return Spill::Yes;
    if (!Reg)
      return Spill::Unread;
    // Its first read in the entry block must be stored to the frame.
    LoadInst *First = nullptr;
    for (Instruction &I : Entry) {
      if (auto *L = dyn_cast<LoadInst>(&I))
        if (L->getPointerOperand() == Reg) {
          First = L;
          break;
        }
      if (auto *S = dyn_cast<StoreInst>(&I))
        if (S->getPointerOperand() == Reg && !llvm::is_contained(Vals, S->getValueOperand()))
          return Spill::Unread;
    }
    if (!First)
      return Spill::Unread;
    // An unoptimized body never computes from the argument register again:
    // every use reloads the slot. Optimized code keeps computing from it (a
    // second load, or the lifter's cached value feeding something besides
    // the spill). A load that only merges a partial write back into the
    // register (`mov cl, [rax]`: `and old, mask | new`) is no such use.
    auto MergesOnly = [&](LoadInst *L) {
      if (!L->hasOneUse())
        return false;
      auto *And = dyn_cast<BinaryOperator>(L->user_back());
      if (!And || And->getOpcode() != Instruction::And || !isa<ConstantInt>(And->getOperand(1)) ||
          !And->hasOneUse())
        return false;
      auto *Or = dyn_cast<BinaryOperator>(And->user_back());
      if (!Or || Or->getOpcode() != Instruction::Or || !Or->hasOneUse())
        return false;
      auto *S = dyn_cast<StoreInst>(Or->user_back());
      return S && S->getPointerOperand() == Reg;
    };
    // `xor edx, edx` reads the register twice to zero it: no use either.
    auto ZeroIdiom = [&](LoadInst *L) {
      auto RootLoad = [&](Value *V) -> Value * {
        while (auto *C = dyn_cast<CastInst>(V))
          V = C->getOperand(0);
        auto *R = dyn_cast<LoadInst>(V);
        return R && R->getPointerOperand() == Reg ? R : nullptr;
      };
      Value *V = L;
      while (V->hasOneUse() && isa<CastInst>(V->user_back()))
        V = V->user_back();
      if (!V->hasOneUse())
        return false;
      auto *X = dyn_cast<BinaryOperator>(V->user_back());
      return X && X->getOpcode() == Instruction::Xor && RootLoad(X->getOperand(0)) &&
             RootLoad(X->getOperand(1));
    };
    for (Instruction *I = First->getNextNode(); I; I = I->getNextNode()) {
      if (auto *L = dyn_cast<LoadInst>(I);
          L && L->getPointerOperand() == Reg && !MergesOnly(L) && !ZeroIdiom(L))
        return Spill::No;
      if (auto *S = dyn_cast<StoreInst>(I); S && S->getPointerOperand() == Reg)
        break;
    }
    {
      SmallVector<Value *, 4> Cast{First};
      for (unsigned K = 0; K < Cast.size(); ++K)
        for (User *U : Cast[K]->users()) {
          if (isa<CastInst>(U))
            Cast.push_back(cast<Instruction>(U));
          else if (auto *S = dyn_cast<StoreInst>(U);
                   !S || S->getValueOperand() != Cast[K] ||
                   !isFrame(frameBase(S->getPointerOperand())))
            return Spill::No;
        }
    }
    SmallVector<Value *, 4> Work{First};
    bool Stored = false;
    for (unsigned Steps = 0; !Work.empty() && !Stored && Steps < 16; ++Steps) {
      Value *V = Work.pop_back_val();
      for (User *U : V->users()) {
        if (auto *S = dyn_cast<StoreInst>(U)) {
          Stored |= S->getValueOperand() == V &&
                    isFrame(frameBase(S->getPointerOperand())) && InPrologue(*S);
        } else if (auto *C = dyn_cast<CastInst>(U)) {
          Work.push_back(C);
        }
      }
    }
    return Stored ? Spill::Yes : Spill::No;
  };
  bool Any = false;
  for (Argument &A : F.args()) {
    switch (SpillOf(A)) {
    case Spill::No:
      return false;
    case Spill::Yes:
      Any = true;
      break;
    case Spill::Unread:
      break;
    }
  }
  return Any;
}
// The call that pins an unoptimized slot through cleanup.
constexpr char KeepSlotName[] = "revenant.o0.keep";
// Keep an unoptimized frame slot's memory traffic through cleanup: every
// access becomes volatile (forwarding and folding leave it alone), and the
// slot's address escapes into `revenant.o0.keep` so SROA and mem2reg keep
// the alloca whole, with the metadata on its accesses. `revenant-o0-slots`
// undoes both.
void markUnoptimizedSlot(AllocaInst &Slot) {
  MDNode *Tag = MDNode::get(Slot.getContext(), {});
  SmallVector<Value *, 8> Work{&Slot};
  while (!Work.empty()) {
    Value *P = Work.pop_back_val();
    for (Use &U : P->uses()) {
      User *Usr = U.getUser();
      if (auto *G = dyn_cast<GetElementPtrInst>(Usr)) {
        Work.push_back(G);
      } else if (auto *L = dyn_cast<LoadInst>(Usr)) {
        L->setVolatile(true);
        L->setMetadata("revenant.o0", Tag);
      } else if (auto *S = dyn_cast<StoreInst>(Usr);
                 S && U.getOperandNo() == StoreInst::getPointerOperandIndex()) {
        S->setVolatile(true);
        S->setMetadata("revenant.o0", Tag);
      }
    }
  }
  Module &M = *Slot.getModule();
  FunctionCallee Keep = M.getOrInsertFunction(
      KeepSlotName, FunctionType::get(Type::getVoidTy(M.getContext()),
                                      {PointerType::getUnqual(M.getContext())}, false));
  IRBuilder<> B(Slot.getNextNode());
  B.CreateCall(Keep, {&Slot});
}
bool isRustModule(const Module &M) {
  auto *S = dyn_cast_or_null<MDString>(M.getModuleFlag("revenant.lang"));
  return S && S->getString() == "rust";
}
} // namespace
PreservedAnalyses FrameSlotsPass::run(Function &F,
                                      FunctionAnalysisManager &FAM) {
  if (F.isDeclaration())
    return PreservedAnalyses::all();
  const DataLayout &DL = F.getDataLayout();
  SmallVector<AllocaInst *, 4> Frames;
  for (Instruction &I : F.getEntryBlock())
    if (auto *A = dyn_cast<AllocaInst>(&I))
      Frames.push_back(A);
  bool Changed = false;
  SmallVector<AllocaInst *, 16> Scalars;
  auto GetDT = [&]() -> DominatorTree & {
    return FAM.getResult<DominatorTreeAnalysis>(F);
  };
  for (AllocaInst *A : Frames)
    Changed |= splitFrame(*A, DL, /*AllowEscapes=*/true, &Scalars, nullptr, GetDT);
  if (!Changed)
    return PreservedAnalyses::all();
  // The scalars no escape reaches are compiler temporaries and spills, the
  // values a pre-optimization IR keeps in SSA form, as the cleanup does for
  // a closed frame. The escaped objects and the write-only arrays stay.
  llvm::erase_if(Scalars, [](AllocaInst *A) { return !isAllocaPromotable(A); });
  if (!Scalars.empty())
    PromoteMemToReg(Scalars, FAM.getResult<DominatorTreeAnalysis>(F));
  return PreservedAnalyses::none();
}
// Every use of the slot's address, through constant GEPs, is a load or a
// store to it: nothing else can read or write the slot.
static bool closedSlot(AllocaInst &Slot) {
  SmallVector<Value *, 8> Work{&Slot};
  while (!Work.empty()) {
    Value *P = Work.pop_back_val();
    for (Use &U : P->uses()) {
      User *Usr = U.getUser();
      if (isa<GetElementPtrInst>(Usr))
        Work.push_back(Usr);
      else if (isa<LoadInst>(Usr))
        continue;
      else if (auto *S = dyn_cast<StoreInst>(Usr);
               !S || U.getOperandNo() != StoreInst::getPointerOperandIndex())
        return false;
    }
  }
  return true;
}
// Erase the slot and the GEPs over it once no access remains.
static void eraseDeadAddresses(AllocaInst &Slot) {
  SmallVector<Instruction *, 8> Order;
  SmallVector<Instruction *, 8> Work{&Slot};
  while (!Work.empty()) {
    Instruction *P = Work.pop_back_val();
    Order.push_back(P);
    for (User *U : P->users())
      if (auto *G = dyn_cast<GetElementPtrInst>(U))
        Work.push_back(G);
  }
  for (Instruction *I : llvm::reverse(Order))
    if (I->use_empty())
      I->eraseFromParent();
}
namespace {
// (slot, byte offset) of an address made of constant GEPs over an alloca.
std::pair<AllocaInst *, int64_t> slotOffset(Value *P, const DataLayout &DL) {
  int64_t Off = 0;
  while (auto *G = dyn_cast<GetElementPtrInst>(P)) {
    APInt O(DL.getIndexTypeSizeInBits(G->getType()), 0);
    if (!G->accumulateConstantOffset(DL, O))
      return {nullptr, 0};
    Off += O.getSExtValue();
    P = G->getPointerOperand();
  }
  return {dyn_cast<AllocaInst>(P), Off};
}
struct SlotUses {
  SmallVector<LoadInst *, 4> Loads;
  SmallVector<StoreInst *, 4> Stores;
  // Any use that is not a direct load or store (GEP, escape).
  bool Indirect = false;
};
SlotUses usesOf(AllocaInst &A) {
  SlotUses U;
  for (Use &Us : A.uses()) {
    if (auto *L = dyn_cast<LoadInst>(Us.getUser()))
      U.Loads.push_back(L);
    else if (auto *S = dyn_cast<StoreInst>(Us.getUser());
             S && Us.getOperandNo() == StoreInst::getPointerOperandIndex())
      U.Stores.push_back(S);
    else
      U.Indirect = true;
  }
  return U;
}
// V re-read as a value of type Ty: the same bits through a no-op cast.
Value *asType(Value *V, Type *Ty, Instruction *Before, const DataLayout &DL) {
  if (V->getType() == Ty)
    return V;
  if (DL.getTypeStoreSize(V->getType()) != DL.getTypeStoreSize(Ty))
    return nullptr;
  IRBuilder<> B(Before);
  if (V->getType()->isPointerTy() && Ty->isIntegerTy())
    return B.CreatePtrToInt(V, Ty);
  if (V->getType()->isIntegerTy() && Ty->isPointerTy())
    return B.CreateIntToPtr(V, Ty);
  if (CastInst::isBitCastable(V->getType(), Ty))
    return B.CreateBitCast(V, Ty);
  return nullptr;
}
// One unoptimized slot whose direct accesses sit at distinct, non-overlapping
// offsets becomes one alloca per offset.
bool splitSlot(AllocaInst &Slot, const DataLayout &DL) {
  if (!Slot.isStaticAlloca())
    return false;
  struct Acc {
    Instruction *I;
    unsigned PtrOp;
    int64_t Off;
    uint64_t Size;
    Type *Ty;
  };
  SmallVector<Acc, 8> Accs;
  SmallVector<Value *, 8> Work{&Slot};
  while (!Work.empty()) {
    Value *P = Work.pop_back_val();
    for (Use &U : P->uses()) {
      User *Usr = U.getUser();
      if (isa<GetElementPtrInst>(Usr)) {
        Work.push_back(Usr);
        continue;
      }
      Type *Ty = nullptr;
      unsigned PtrOp = 0;
      if (auto *L = dyn_cast<LoadInst>(Usr)) {
        Ty = L->getType();
      } else if (auto *S = dyn_cast<StoreInst>(Usr);
                 S && U.getOperandNo() == StoreInst::getPointerOperandIndex()) {
        Ty = S->getValueOperand()->getType();
        PtrOp = 1;
      } else {
        return false;
      }
      auto *I = cast<Instruction>(Usr);
      auto [Base, Off] = slotOffset(I->getOperand(PtrOp), DL);
      TypeSize Size = DL.getTypeStoreSize(Ty);
      if (Base != &Slot || Off < 0 || Size.isScalable())
        return false;
      Accs.push_back({I, PtrOp, Off, Size.getFixedValue(), Ty});
    }
  }
  llvm::stable_sort(Accs, [](const Acc &A, const Acc &B) { return A.Off < B.Off; });
  struct Group {
    int64_t Begin;
    int64_t End;
    SmallVector<const Acc *, 4> Members;
  };
  SmallVector<Group, 4> Groups;
  for (const Acc &A : Accs) {
    int64_t End = A.Off + int64_t(A.Size);
    if (!Groups.empty() && A.Off < Groups.back().End)
      Groups.back().End = std::max(Groups.back().End, End);
    else
      Groups.push_back({A.Off, End, {}});
    Groups.back().Members.push_back(&A);
  }
  // A range the function moves as a unit stays one variable (see copyRuns).
  {
    SmallVector<Placed, 16> P;
    for (const Acc &A : Accs)
      P.push_back({A.I, uint64_t(A.Off), A.Size});
    for (const auto &Run : copyRuns(P, DL)) {
      const int64_t Begin = Run.first, End = Run.second;
      auto First = llvm::partition_point(Groups, [Begin](const Group &G) {
        return G.End <= Begin;
      });
      if (First == Groups.end() || First->Begin < Begin)
        continue;
      auto Last = First + 1;
      while (Last != Groups.end() && Last->End <= End) {
        First->End = std::max(First->End, Last->End);
        First->Members.append(Last->Members.begin(), Last->Members.end());
        ++Last;
      }
      Groups.erase(First + 1, Last);
    }
  }
  if (Groups.size() < 2)
    return false;
  IRBuilder<> Entry(&Slot);
  for (const Group &G : Groups) {
    Type *Ty = G.Members.front()->Ty;
    for (const Acc *A : G.Members)
      if (A->Off != G.Begin || A->Ty != Ty)
        Ty = nullptr;
    if (!Ty)
      Ty = ArrayType::get(Entry.getInt8Ty(), G.End - G.Begin);
    AllocaInst *Part = Entry.CreateAlloca(Ty, nullptr, Slot.getName());
    Part->setAlignment(commonAlignment(Slot.getAlign(), G.Begin));
    provenance(Part, Slot);
    // Each part keeps its place in the frame for the source stage's rejoin
    // (see mergeEscapedFrameSlots).
    if (MDNode *Mark = Slot.getMetadata(FrameSlotMD);
        Mark && Mark->getNumOperands() == 3)
      if (auto *Off = mdconst::dyn_extract<ConstantInt>(Mark->getOperand(1)))
        Part->setMetadata(
            FrameSlotMD,
            MDNode::get(Part->getContext(),
                        {Mark->getOperand(0),
                         ConstantAsMetadata::get(ConstantInt::get(
                             Off->getType(), Off->getZExtValue() + G.Begin)),
                         Mark->getOperand(2)}));
    for (const Acc *A : G.Members) {
      IRBuilder<> B(A->I);
      Value *P = Part;
      if (A->Off != G.Begin)
        P = B.CreateGEP(B.getInt8Ty(), Part, B.getInt64(A->Off - G.Begin));
      A->I->setOperand(A->PtrOp, P);
    }
  }
  eraseDeadAddresses(Slot);
  return true;
}
// Frame slots one copy run spans become one slot again. Cleanup splits the
// frame while the copy still goes through register variables, so the pairs
// a fixed-size memcpy expanded into land in separate slots; at the end of
// cleanup they address the frame directly and show the run (see copyRuns).
// Drops the frame-offset marks.
void mergeCopiedSlots(Function &F, const DataLayout &DL) {
  struct Marked {
    AllocaInst *A;
    uint64_t Off, Size;
  };
  // By frame: the slots of two frames sit at the same offsets (opendevin's
  // parser holds a dozen), and a run must only join pieces of its own.
  MapVector<MDString *, SmallVector<Marked, 16>> Frames;
  for (Instruction &I : F.getEntryBlock())
    if (auto *A = dyn_cast<AllocaInst>(&I))
      if (MDNode *MD = A->getMetadata(FrameOffsetMD)) {
        A->setMetadata(FrameOffsetMD, nullptr);
        auto *C = mdconst::dyn_extract<ConstantInt>(MD->getOperand(0));
        auto *Owner = dyn_cast<MDString>(MD->getOperand(1));
        std::optional<TypeSize> Size = A->getAllocationSize(DL);
        if (C && Owner && Size && !Size->isScalable())
          Frames[Owner].push_back({A, C->getZExtValue(), Size->getFixedValue()});
      }
  for (auto &[Owner, Slots] : Frames) {
    if (Slots.size() < 2)
      continue;
    llvm::sort(Slots, [](const Marked &X, const Marked &Y) { return X.Off < Y.Off; });
    SmallVector<Placed, 32> P;
    for (const Marked &S : Slots) {
      SmallVector<Value *, 8> Work{S.A};
      while (!Work.empty()) {
        Value *V = Work.pop_back_val();
        for (User *U : V->users()) {
          if (isa<GetElementPtrInst>(U)) {
            Work.push_back(U);
            continue;
          }
          auto *I = dyn_cast<Instruction>(U);
          Type *Ty = nullptr;
          if (auto *L = dyn_cast<LoadInst>(U); L && L->getPointerOperand() == V)
            Ty = L->getType();
          else if (auto *St = dyn_cast<StoreInst>(U); St && St->getPointerOperand() == V)
            Ty = St->getValueOperand()->getType();
          if (!Ty)
            continue;
          auto [Base, Off] = slotOffset(V, DL);
          if (Base != S.A || Off < 0)
            continue;
          P.push_back({I, S.Off + uint64_t(Off), DL.getTypeStoreSize(Ty).getFixedValue()});
        }
      }
    }
    llvm::stable_sort(P, [](const Placed &X, const Placed &Y) { return X.Off < Y.Off; });
    for (const auto &Run : copyRuns(P, DL)) {
      uint64_t Begin = Run.first, End = Run.second;
      SmallVector<Marked *, 4> In;
      bool Usable = true;
      for (Marked &S : Slots)
        if (S.A && S.Off < End && Begin < S.Off + S.Size) {
          // A slot that overlaps the previous piece: not disjoint pieces of
          // one range.
          if (!In.empty() && S.Off < In.back()->Off + In.back()->Size)
            Usable = false;
          In.push_back(&S);
          Begin = std::min(Begin, S.Off);
          End = std::max(End, S.Off + S.Size);
        }
      if (!Usable || In.size() < 2)
        continue;
      IRBuilder<> B(In.front()->A);
      auto *Whole = B.CreateAlloca(ArrayType::get(B.getInt8Ty(), End - Begin));
      Whole->setAlignment(In.front()->A->getAlign());
      provenance(Whole, *In.front()->A);
      if (MDNode *Mark = In.front()->A->getMetadata(FrameSlotMD))
        Whole->setMetadata(FrameSlotMD, Mark);
      for (Marked *S : In) {
        Value *At = Whole;
        if (S->Off != Begin) {
          B.SetInsertPoint(Whole->getNextNode());
          At = B.CreateGEP(B.getInt8Ty(), Whole, B.getInt64(S->Off - Begin));
        }
        S->A->replaceAllUsesWith(At);
        S->A->eraseFromParent();
        S->A = nullptr;
      }
      // The merged slot stands in for its pieces: an overlapping run (the
      // 72-byte value after the 56 bytes of it another move copies) grows
      // it further.
      *In.front() = {Whole, Begin, End - Begin};
      // The pieces held the name; the merged slot takes it once they are gone.
      Whole->setName("stack_" + Twine(Begin));
    }
  }
}
} // namespace
PreservedAnalyses UnoptimizedModulePass::run(Module &M, ModuleAnalysisManager &) {
  unsigned WithArgs = 0, Unoptimized = 0;
  for (const Function &F : M)
    if (!F.isDeclaration() && !F.arg_empty() &&
        F.getFnAttribute("revenant.user").getValueAsString() == "true") {
      ++WithArgs;
      Unoptimized += F.hasFnAttribute("revenant.o0");
    }
  if (!Unoptimized || 2 * Unoptimized < WithArgs)
    return PreservedAnalyses::all();
  // Everything but the code a library signature identified: the user code
  // the reachability walk missed was built with the same flags.
  bool Changed = false;
  for (Function &F : M)
    if (!F.isDeclaration() && !F.hasFnAttribute("revenant.lib") &&
        !F.hasFnAttribute("revenant.o0")) {
      F.addFnAttr("revenant.o0");
      Changed = true;
    }
  if (!Changed)
    return PreservedAnalyses::all();
  PreservedAnalyses PA;
  PA.preserveSet<CFGAnalyses>();
  return PA;
}
PreservedAnalyses UnoptimizedSlotsPass::run(Function &F,
                                            FunctionAnalysisManager &FAM) {
  if (F.isDeclaration() || !F.hasFnAttribute("revenant.o0"))
    return PreservedAnalyses::all();
  const DataLayout &DL = F.getDataLayout();
  // The frame slots' accesses are ordinary memory again. Cleanup may split
  // a slot (SROA keeps the volatile flag, not the tag), so every stack
  // access counts: the lifter never makes one volatile itself.
  unsigned O0Kind = 0;
  for (Instruction &I : instructions(F)) {
    if (auto *L = dyn_cast<LoadInst>(&I)) {
      if (L->isVolatile() && slotOffset(L->getPointerOperand(), DL).first)
        L->setVolatile(false);
    } else if (auto *S = dyn_cast<StoreInst>(&I)) {
      if (S->isVolatile() && slotOffset(S->getPointerOperand(), DL).first)
        S->setVolatile(false);
    }
    if (I.hasMetadataOtherThanDebugLoc()) {
      if (!O0Kind)
        O0Kind = F.getContext().getMDKindID("revenant.o0");
      I.setMetadata(O0Kind, nullptr);
    }
  }
  // Unpin the slots. A store of an undefined register (`push` of a register
  // the function never set, which reserves stack) and a load nothing reads
  // (the matching `pop`) are not part of any variable.
  for (Instruction &I : make_early_inc_range(instructions(F))) {
    if (auto *C = dyn_cast<CallInst>(&I)) {
      if (C->getCalledFunction() && C->getCalledFunction()->getName() == KeepSlotName)
        C->eraseFromParent();
    } else if (auto *S = dyn_cast<StoreInst>(&I)) {
      if (isa<UndefValue>(S->getValueOperand()) && slotOffset(S->getPointerOperand(), DL).first)
        S->eraseFromParent();
    } else if (auto *L = dyn_cast<LoadInst>(&I)) {
      if (L->use_empty() && !L->isVolatile() && slotOffset(L->getPointerOperand(), DL).first)
        L->eraseFromParent();
    }
  }
  mergeCopiedSlots(F, DL);
  // With the reservation gone, one frame object may hold several variables
  // at distinct offsets (two parameters inside an 8-byte `push`): one alloca
  // per variable.
  {
    SmallVector<AllocaInst *, 16> Allocas;
    for (Instruction &I : F.getEntryBlock())
      if (auto *A = dyn_cast<AllocaInst>(&I))
        Allocas.push_back(A);
    for (AllocaInst *A : Allocas)
      if (!splitSlot(*A, DL))
        eraseDeadAddresses(*A); // a reservation nothing uses (frame padding)
  }
  // Outgoing stack arguments: the caller stores them right below the call;
  // the compiler's IR passes the value as an operand instead.
  SmallPtrSet<AllocaInst *, 8> ArgSlots;
  unsigned StackArgKind = 0;
  for (Instruction &I : make_early_inc_range(instructions(F))) {
    auto *L = dyn_cast<LoadInst>(&I);
    if (!L || !L->hasMetadataOtherThanDebugLoc())
      continue;
    if (!StackArgKind)
      StackArgKind = F.getContext().getMDKindID("revenant.stackarg");
    if (!L->getMetadata(StackArgKind))
      continue;
    auto [Slot, Off] = slotOffset(L->getPointerOperand(), DL);
    if (!Slot || !closedSlot(*Slot))
      continue;
    for (Instruction *P = L->getPrevNode(); P; P = P->getPrevNode()) {
      if (auto *S = dyn_cast<StoreInst>(P)) {
        auto [SSlot, SOff] = slotOffset(S->getPointerOperand(), DL);
        if (SSlot != Slot)
          continue;
        if (SOff == Off)
          if (Value *V = asType(S->getValueOperand(), L->getType(), L, DL)) {
            L->replaceAllUsesWith(V);
            L->eraseFromParent();
            ArgSlots.insert(Slot);
          }
        break;
      }
      if (isa<CallBase>(P) && !isa<DbgInfoIntrinsic>(P))
        break;
    }
  }
  // An argument slot nothing reads any more is the outgoing-argument area.
  for (AllocaInst *Slot : ArgSlots) {
    bool Read = false;
    SmallVector<Instruction *, 8> Dead;
    SmallVector<Value *, 8> Work{Slot};
    while (!Work.empty() && !Read) {
      Value *P = Work.pop_back_val();
      for (User *U : P->users()) {
        if (auto *G = dyn_cast<GetElementPtrInst>(U))
          Work.push_back(G);
        else if (auto *S = dyn_cast<StoreInst>(U); S && S->getPointerOperand() == P)
          Dead.push_back(S);
        else
          Read = true;
      }
    }
    if (Read)
      continue;
    for (Instruction *S : Dead)
      S->eraseFromParent();
    eraseDeadAddresses(*Slot);
  }
  DominatorTree &DT = FAM.getResult<DominatorTreeAnalysis>(F);
  SmallVector<AllocaInst *, 16> Slots;
  for (Instruction &I : F.getEntryBlock())
    if (auto *A = dyn_cast<AllocaInst>(&I))
      Slots.push_back(A);
  for (AllocaInst *A : Slots) {
    SlotUses U = usesOf(*A);
    if (U.Indirect || U.Stores.empty())
      continue;
    // Only an undefined register is ever stored: a callee-saved register
    // pushed and popped around the body.
    if (llvm::all_of(U.Stores, [](StoreInst *S) { return isa<UndefValue>(S->getValueOperand()); })) {
      for (LoadInst *L : U.Loads) {
        L->replaceAllUsesWith(UndefValue::get(L->getType()));
        L->eraseFromParent();
      }
      for (StoreInst *S : U.Stores)
        S->eraseFromParent();
      A->eraseFromParent();
      continue;
    }
    // rustc -O0 writes the values it describes in debug info to slots it
    // never reads (`<name>.dbg.spill`); those are debug info, not program
    // state, so a slot nothing reads back goes whatever it holds.
    if (U.Loads.empty() && isRustModule(*F.getParent())) {
      for (StoreInst *S : U.Stores)
        S->eraseFromParent();
      A->eraseFromParent();
      continue;
    }
    // A register-allocator spill: one store of a value that is also used
    // directly, read back only where that store dominates. A value used
    // only by the store is a spill too when it is read back once in the
    // same block (RegAllocFast keeps a temporary across a call or a
    // division that needs its register); arguments and loaded values stay,
    // those are parameter homes and copies between variables.
    if (U.Stores.size() != 1)
      continue;
    StoreInst *S = U.Stores.front();
    Value *V = S->getValueOperand();
    if (!isa<Instruction>(V) && !isa<Argument>(V))
      continue;
    if (V->hasOneUse()) {
      bool Temporary = isa<Instruction>(V) && !isa<LoadInst>(V) &&
                       U.Loads.size() == 1 &&
                       U.Loads.front()->getParent() == S->getParent();
      // The return value kept across the epilogue (the /GS check call):
      // the compiler's IR returns the loaded value itself.
      bool Returned = isa<Instruction>(V) && U.Loads.size() == 1 &&
                      U.Loads.front()->hasOneUse() &&
                      isa<ReturnInst>(U.Loads.front()->user_back());
      if (!Temporary && !Returned)
        continue;
    }
    if (!llvm::all_of(U.Loads, [&](LoadInst *L) {
          return L->getType() == V->getType() && DT.dominates(S, L);
        }))
      continue;
    for (LoadInst *L : U.Loads) {
      L->replaceAllUsesWith(V);
      L->eraseFromParent();
    }
    S->eraseFromParent();
    A->eraseFromParent();
  }
  // Cleanup's instcombine rewrote source subtractions: `x - c` became
  // `x + -c`, and `y - x / c` became `y + x / -c`. The compiler's -O0 IR
  // has the subtraction.
  for (Instruction &I : make_early_inc_range(instructions(F))) {
    auto *Add = dyn_cast<BinaryOperator>(&I);
    if (!Add || Add->getOpcode() != Instruction::Add)
      continue;
    auto Negated = [](Value *V) -> Constant * {
      auto *C = dyn_cast<ConstantInt>(V);
      if (!C || !C->isNegative() || C->isMinValue(/*IsSigned=*/true))
        return nullptr;
      return ConstantInt::get(C->getType(), -C->getValue());
    };
    IRBuilder<> B(Add);
    Value *Sub = nullptr;
    if (Constant *C = Negated(Add->getOperand(1))) {
      Sub = B.CreateSub(Add->getOperand(0), C, "", /*HasNUW=*/false,
                        Add->hasNoSignedWrap());
    } else {
      for (unsigned K = 0; K < 2 && !Sub; ++K) {
        auto *Div = dyn_cast<BinaryOperator>(Add->getOperand(K));
        if (!Div || Div->getOpcode() != Instruction::SDiv || !Div->hasOneUse())
          continue;
        if (Constant *C = Negated(Div->getOperand(1))) {
          Value *Pos = B.CreateSDiv(Div->getOperand(0), C, "", Div->isExact());
          Sub = B.CreateSub(Add->getOperand(1 - K), Pos);
        }
      }
    }
    if (!Sub)
      continue;
    if (auto *SI = dyn_cast<Instruction>(Sub))
      provenance(SI, *Add);
    Sub->takeName(Add);
    Add->replaceAllUsesWith(Sub);
    RecursivelyDeleteTriviallyDeadInstructions(Add);
  }
  return PreservedAnalyses::none();
}
PreservedAnalyses LiftNormalizePass::run(Function &F,
                                         FunctionAnalysisManager &FAM) {
  if (F.isDeclaration())
    return PreservedAnalyses::all();
  const DataLayout &DL = F.getDataLayout();
  bool Changed = false;
  DenseMap<Value *, PHINode *> PointerPhis;
  SmallVector<AllocaInst *, 4> Frames;
  bool AnyAlloca = false;
  for (Instruction &I : F.getEntryBlock())
    if (auto *A = dyn_cast<AllocaInst>(&I)) {
      AnyAlloca = true;
      if (auto *AT = dyn_cast<ArrayType>(A->getAllocatedType());
          AT && AT->getElementType()->isIntegerTy(8) &&
          A->getName().contains("frame") && A->isStaticAlloca())
        Frames.push_back(A);
    }
  // An unoptimized function keeps its frame: every slot becomes its own
  // alloca (escaped ones too) and its accesses survive cleanup, as the
  // compiler's -O0 IR keeps one alloca per variable. The first run sees the
  // raw lift and decides; later runs find the attribute. A rustc binary is
  // decided as a whole by the driver, which sets the attribute before
  // cleanup (lib/CAPI/Unoptimized.h).
  bool Unoptimized = F.hasFnAttribute("revenant.o0");
  if (!Unoptimized && AnyAlloca && !isRustModule(*F.getParent()) && spillsArguments(F)) {
    F.addFnAttr("revenant.o0");
    Unoptimized = true;
  }
  auto GetDT = [&]() -> DominatorTree & {
    return FAM.getResult<DominatorTreeAnalysis>(F);
  };
  SmallVector<AllocaInst *, 16> Slots;
  for (AllocaInst *A : Frames)
    Changed |= Unoptimized ? splitFrame(*A, DL, /*AllowEscapes=*/true, nullptr, &Slots, GetDT)
                           : splitFrame(*A, DL, false, nullptr, nullptr, GetDT);
  for (AllocaInst *S : Slots)
    markUnoptimizedSlot(*S);
  for (BasicBlock &BB : F)
    for (PHINode &P : make_early_inc_range(BB.phis()))
      Changed |= narrowPhi(P);
  // `gep (inttoptr reg), (ptrtoint @g)`: an earlier run took the register
  // as the base before the symbol was known (SROA folded it in later).
  // The symbol is the object; the register is the index.
  for (Instruction &I : make_early_inc_range(instructions(F))) {
    auto *G = dyn_cast<GetElementPtrInst>(&I);
    if (!G || G->getNumIndices() != 1 ||
        !G->getSourceElementType()->isIntegerTy(8))
      continue;
    auto *Base = dyn_cast<IntToPtrInst>(G->getPointerOperand());
    Value *Symbol = symbolOperand(G->idx_begin()->get());
    if (!Base || !Symbol || symbolOperand(Base->getOperand(0)))
      continue;
    Value *SymbolPtr = cast<Operator>(Symbol)->getOperand(0);
    Value *Index = Base->getOperand(0);
    if (SymbolPtr->getType() != G->getType() ||
        Index->getType() != G->idx_begin()->get()->getType())
      continue;
    IRBuilder<> B(G);
    auto *N = cast<Instruction>(
        B.CreateGEP(B.getInt8Ty(), SymbolPtr, Index, G->getName()));
    N->copyMetadata(*G);
    G->replaceAllUsesWith(N);
    G->eraseFromParent();
    Changed = true;
  }
  for (Instruction &I : make_early_inc_range(instructions(F))) {
    if (auto *P = dyn_cast<IntToPtrInst>(&I)) {
      if (DL.isNonIntegralPointerType(P->getType()))
        continue;
      IRBuilder<> B(P);
      if (Value *V = pointerFor(P->getOperand(0), P->getType(), B, DL,
                                PointerPhis)) {
        P->replaceAllUsesWith(V);
        P->eraseFromParent();
        Changed = true;
      }
    } else if (auto *T = dyn_cast<TruncInst>(&I))
      Changed |= narrow(*T);
  }
  // Twins this run made, and those an earlier run left (cleanup runs this
  // pass three times).
  Changed |= mergeTwins(F, DL, PointerPhis);
  // A register phi whose value only feeds its own step (`rax.0` and
  // `add i64 %rax.0, 8` after its address uses moved to the pointer twin)
  // is a dead cycle that DCE keeps; storage passes would give it a local.
  SmallVector<WeakTrackingVH, 16> Phis;
  for (BasicBlock &BB : F)
    for (PHINode &Phi : BB.phis())
      Phis.push_back(&Phi);
  for (WeakTrackingVH &VH : Phis)
    if (auto *Phi = dyn_cast_or_null<PHINode>(VH))
      Changed |= RecursivelyDeleteDeadPHINode(Phi);
  for (Instruction &I : make_early_inc_range(instructions(F)))
    if (auto *G = dyn_cast<GetElementPtrInst>(&I))
      Changed |= typeGEP(*G, DL);
  if (!Changed)
    return PreservedAnalyses::all();
  PreservedAnalyses PA;
  PA.preserveSet<CFGAnalyses>();
  return PA;
}
} // namespace revenant
