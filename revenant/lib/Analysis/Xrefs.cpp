//==- revenant/lib/Analysis/Xrefs.cpp - Xref table builder ---------------==//
//
// See revenant/Analysis/Xrefs.h.
//
//===----------------------------------------------------------------------===//

#include "revenant/Analysis/Xrefs.h"

#include "revenant/Disasm/Disasm.h"

#include "llvm/ADT/STLExtras.h"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <thread>
#include <utility>
#include <vector>

namespace revenant {
namespace {

// RVA of `Addr`, saturating to UINT32_MAX outside the u32 range below the
// base (Rust: `u32::try_from(va.0 - image.base.0).unwrap_or(u32::MAX)`).
Rva rvaOf(Va Base, Va Addr) {
  auto Off = Addr.offsetFrom(Base);
  if (!Off || *Off > UINT32_MAX)
    return UINT32_MAX;
  return (Rva)*Off;
}

// Reference class for one operand target: direct kinds map 1:1, plain data
// splits into Read/Write. Rust consults the instruction's memory-access
// flags here; the MC counterpart is whether the opcode may store.
XrefKind classifyRef(const Disasm &D, const Instr &I, RefKind Kind) {
  switch (Kind) {
  case RefKind::Call:
    return XrefKind::Call;
  case RefKind::Jump:
    return XrefKind::Jump;
  case RefKind::AddrOf:
    return XrefKind::AddrOf;
  case RefKind::Data:
    return D.isStore(I) ? XrefKind::Write : XrefKind::Read;
  }
  return XrefKind::Read;
}

struct FlatXref {
  uint64_t Target;
  Rva From;
  XrefKind Kind;
};

Xrefs flattenFlat(const Image &Img, std::vector<FlatXref> &Entries) {
  std::stable_sort(Entries.begin(), Entries.end(),
                   [](const FlatXref &A, const FlatXref &B) {
                     return A.Target < B.Target;
                   });
  Xrefs Out;
  Out.Base = Img.Base;
  Out.Offsets.push_back(0);
  Out.Froms.reserve(Entries.size());
  Out.Kinds.reserve(Entries.size());
  for (size_t I = 0; I < Entries.size();) {
    uint64_t T = Entries[I].Target;
    Out.Targets.push_back(rvaOf(Img.Base, Va(T)));
    while (I < Entries.size() && Entries[I].Target == T) {
      Out.Froms.push_back(Entries[I].From);
      Out.Kinds.push_back(Entries[I].Kind);
      ++I;
    }
    Out.Offsets.push_back((uint32_t)Out.Froms.size());
  }
  return Out;
}

} // end anonymous namespace

Xrefs collectXrefs(const Image &Img, llvm::ArrayRef<Function> Funcs,
                   const Disasm &D) {
  unsigned Threads = 1;
  if (Funcs.size() >= 1024) {
    unsigned HW = std::thread::hardware_concurrency();
    if (const char *V = std::getenv("REVENANT_THREADS"))
      HW = std::max(1u, static_cast<unsigned>(std::atoi(V)));
    Threads = std::clamp(HW, 1u, 20u);
  }
  std::vector<FlatXref> All;
  if (Threads <= 1) {
    for (const Function &F : Funcs)
      for (const Instr &I : F.Instrs)
        for (auto [Target, Kind] : D.refs(I))
          if (Img.sectionOf(Target))
            All.push_back({Target.Value, rvaOf(Img.Base, I.Addr),
                           classifyRef(D, I, Kind)});
  } else {
    std::vector<std::vector<FlatXref>> Parts(Threads);
    std::vector<std::thread> Workers;
    Workers.reserve(Threads - 1);
    const size_t Chunk = (Funcs.size() + Threads - 1) / Threads;
    auto RunPart = [&](unsigned W) {
      size_t Lo = W * Chunk;
      size_t Hi = std::min(Funcs.size(), Lo + Chunk);
      auto &Out = Parts[W];
      for (size_t Fi = Lo; Fi < Hi; ++Fi)
        for (const Instr &I : Funcs[Fi].Instrs)
          for (auto [Target, Kind] : D.refs(I))
            if (Img.sectionOf(Target))
              Out.push_back({Target.Value, rvaOf(Img.Base, I.Addr),
                             classifyRef(D, I, Kind)});
    };
    for (unsigned W = 1; W < Threads; ++W)
      if (W * Chunk < Funcs.size())
        Workers.emplace_back(RunPart, W);
    RunPart(0);
    for (std::thread &T : Workers)
      T.join();
    size_t Total = 0;
    for (const auto &Part : Parts)
      Total += Part.size();
    All.reserve(Total);
    for (auto &Part : Parts)
      All.insert(All.end(), Part.begin(), Part.end());
  }
  return flattenFlat(Img, All);
}

Xrefs collectXrefs(const Image &Img, llvm::ArrayRef<Instr> Instrs,
                   const Disasm &D) {
  std::vector<FlatXref> All;
  All.reserve(Instrs.size());
  for (const Instr &I : Instrs)
    for (auto [Target, Kind] : D.refs(I))
      if (Img.sectionOf(Target))
        All.push_back(
            {Target.Value, rvaOf(Img.Base, I.Addr), classifyRef(D, I, Kind)});
  return flattenFlat(Img, All);
}

} // end namespace revenant
