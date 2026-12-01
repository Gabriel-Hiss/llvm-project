#include "AnalysisImpl.h"
#include "Orphan.h"

#include "revenant/Analysis/Noreturn.h"
#include "revenant/Analysis/Padding.h"
#include "revenant/Analysis/Resolver.h"
#include "revenant/Analysis/Strings.h"
#include "revenant/Analysis/Xrefs.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/Error.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace revenant {
namespace {

using Range = std::pair<Va, Va>;
using PdataMap = std::map<Va, Range>;
using PdataGroups = std::map<Va, std::vector<Range>>;

std::optional<Va> pdataPrimary(const PdataMap &Pdata, Va Address) {
  auto It = Pdata.upper_bound(Address);
  if (It == Pdata.begin())
    return std::nullopt;
  --It;
  return Address < It->second.second ? std::optional<Va>(It->second.first)
                                     : std::nullopt;
}

void addClaim(std::map<Va, Va> &Claims, Va Start, Va End) {
  auto It = Claims.lower_bound(Start);
  if (It != Claims.begin()) {
    auto Prev = std::prev(It);
    if (Prev->second >= Start) {
      Start = Prev->first;
      End = std::max(End, Prev->second);
      It = Claims.erase(Prev);
    }
  }
  while (It != Claims.end() && It->first <= End) {
    End = std::max(End, It->second);
    It = Claims.erase(It);
  }
  Claims.emplace(Start, End);
}

bool claimedAt(const std::map<Va, Va> &Claims, Va V) {
  auto It = Claims.upper_bound(V);
  if (It == Claims.begin())
    return false;
  --It;
  return V < It->second;
}

bool claimsOverlap(const std::map<Va, Va> &Claims, const Range &R) {
  auto It = Claims.lower_bound(R.first);
  if (It != Claims.begin()) {
    auto Prev = std::prev(It);
    if (Prev->second > R.first)
      return true;
  }
  return It != Claims.end() && It->first < R.second;
}

std::string defaultName(Va Start) {
  return ("sub_" + llvm::utohexstr(Start.Value));
}

void setFunctionName(Function &F, const std::map<Va, std::string> &Names) {
  auto It = Names.find(F.Start);
  F.Name = It == Names.end() ? defaultName(F.Start) : It->second;
}

bool validStart(const Image &Img, const PdataMap &Pdata, Va Start) {
  if (!Img.isExecutable(Start) || !Img.isBacked(Start) ||
      Img.inInlineData(Start))
    return false;
  if (auto Primary = pdataPrimary(Pdata, Start); Primary && *Primary != Start)
    return false;
  return true;
}

/// Reusable thread pool where each worker holds its own Disasm instance.
/// Lazily spawns workers on the first batch large enough to benefit, so
/// small binaries and unit tests pay no thread-creation overhead.
class AnalyzePool {
public:
  AnalyzePool(const Image &Img, const Disasm &MainDis)
      : Img(Img), MainDis(MainDis) {
    unsigned HW = std::thread::hardware_concurrency();
    if (const char *V = std::getenv("REVENANT_THREADS"))
      HW = std::max(1u, static_cast<unsigned>(std::atoi(V)));
    NumThreads = std::clamp(HW, 1u, 20u);
  }

  ~AnalyzePool() {
    if (Workers.empty())
      return;
    {
      std::lock_guard<std::mutex> Lock(Mu);
      Stop = true;
      ++Gen;
    }
    CvStart.notify_all();
    for (std::thread &T : Workers)
      T.join();
  }

  void run(size_t Count, std::function<void(size_t, const Disasm &)> Fn) {
    if (Count == 0)
      return;
    if (Count < 8 || NumThreads <= 1) {
      for (size_t I = 0; I < Count; ++I)
        Fn(I, MainDis);
      return;
    }
    if (!Started)
      startWorkers();
    if (Workers.empty()) {
      for (size_t I = 0; I < Count; ++I)
        Fn(I, MainDis);
      return;
    }
    {
      std::lock_guard<std::mutex> Lock(Mu);
      TaskFn = &Fn;
      TaskCount = Count;
      NextIdx.store(0, std::memory_order_relaxed);
      Pending = Workers.size();
      ++Gen;
    }
    CvStart.notify_all();
    // Main thread also participates using MainDis.
    constexpr size_t Batch = 16;
    for (;;) {
      size_t Lo = NextIdx.fetch_add(Batch, std::memory_order_relaxed);
      if (Lo >= Count)
        break;
      size_t Hi = std::min(Count, Lo + Batch);
      for (size_t I = Lo; I < Hi; ++I)
        Fn(I, MainDis);
    }
    std::unique_lock<std::mutex> Lock(Mu);
    CvDone.wait(Lock, [&] { return Pending == 0; });
    TaskFn = nullptr;
  }

private:
  void startWorkers() {
    Started = true;
    unsigned Extra = NumThreads - 1;
    std::vector<Disasm> LocalDis;
    LocalDis.reserve(Extra);
    for (unsigned W = 0; W < Extra; ++W) {
      auto D = Disasm::create(Img);
      if (!D) {
        llvm::consumeError(D.takeError());
        break;
      }
      LocalDis.push_back(std::move(*D));
    }
    Workers.reserve(LocalDis.size());
    for (unsigned W = 0; W < LocalDis.size(); ++W) {
      Workers.emplace_back([this, D = std::move(LocalDis[W])]() mutable {
        uint64_t Seen = 0;
        for (;;) {
          std::function<void(size_t, const Disasm &)> *Fn = nullptr;
          size_t Count = 0;
          {
            std::unique_lock<std::mutex> Lock(Mu);
            CvStart.wait(Lock, [&] { return Stop || Gen != Seen; });
            if (Stop)
              return;
            Seen = Gen;
            Fn = TaskFn;
            Count = TaskCount;
          }
          constexpr size_t Batch = 16;
          for (;;) {
            size_t Lo = NextIdx.fetch_add(Batch, std::memory_order_relaxed);
            if (Lo >= Count)
              break;
            size_t Hi = std::min(Count, Lo + Batch);
            for (size_t I = Lo; I < Hi; ++I)
              (*Fn)(I, D);
          }
          {
            std::lock_guard<std::mutex> Lock(Mu);
            if (--Pending == 0)
              CvDone.notify_one();
          }
        }
      });
    }
  }

  const Image &Img;
  const Disasm &MainDis;
  unsigned NumThreads = 1;
  bool Started = false;
  std::vector<std::thread> Workers;
  std::mutex Mu;
  std::condition_variable CvStart;
  std::condition_variable CvDone;
  bool Stop = false;
  uint64_t Gen = 0;
  size_t Pending = 0;
  std::function<void(size_t, const Disasm &)> *TaskFn = nullptr;
  size_t TaskCount = 0;
  std::atomic<size_t> NextIdx{0};
};

} // namespace

Program analyze(const PeFile &Pe, const TargetHooks &Hooks) {
  Program P;
  P.Img = Pe.Img;
  P.Names = std::make_shared<std::map<Va, std::string>>();
  P.Externs = std::make_shared<std::map<Va, Extern>>();
  P.Strings = std::make_shared<std::map<Va, std::string>>();
  P.GuardCFCheckPtr = Pe.GuardCFCheckPtr;
  P.GuardCFDispatchPtr = Pe.GuardCFDispatchPtr;
  P.SecurityCookie = Pe.SecurityCookie;
  if (!P.Img)
    return P;

  // Winsock's import library binds its 1.1 API by ordinal; the ordinals are
  // a fixed ABI (the system ws2_32.dll exports these names at them), and a
  // named import links again.
  auto winsockName = [](uint16_t Ord) -> const char * {
    switch (Ord) {
    case 1: return "accept";        case 2: return "bind";
    case 3: return "closesocket";   case 4: return "connect";
    case 5: return "getpeername";   case 6: return "getsockname";
    case 7: return "getsockopt";    case 8: return "htonl";
    case 9: return "htons";         case 10: return "ioctlsocket";
    case 11: return "inet_addr";    case 12: return "inet_ntoa";
    case 13: return "listen";       case 14: return "ntohl";
    case 15: return "ntohs";        case 16: return "recv";
    case 17: return "recvfrom";     case 18: return "select";
    case 19: return "send";         case 20: return "sendto";
    case 21: return "setsockopt";   case 22: return "shutdown";
    case 23: return "socket";       case 51: return "gethostbyaddr";
    case 52: return "gethostbyname"; case 53: return "getprotobyname";
    case 54: return "getprotobynumber"; case 55: return "getservbyname";
    case 56: return "getservbyport"; case 57: return "gethostname";
    case 111: return "WSAGetLastError"; case 112: return "WSASetLastError";
    case 115: return "WSAStartup";  case 116: return "WSACleanup";
    case 151: return "__WSAFDIsSet";
    default: return nullptr;
    }
  };
  for (const Import &I : Pe.Imports) {
    std::string Dll = I.Dll;
    if (llvm::StringRef(Dll).ends_with(".dll"))
      Dll.resize(Dll.size() - 4);
    std::string Name = Dll + "!";
    llvm::StringRef Module = llvm::StringRef(I.Dll).take_until([](char C) { return C == '.'; });
    const char *Winsock = !I.Name && I.Ordinal &&
                                  (Module.equals_insensitive("ws2_32") ||
                                   Module.equals_insensitive("wsock32"))
                              ? winsockName(*I.Ordinal)
                              : nullptr;
    if (I.Name)
      Name += *I.Name;
    else if (Winsock)
      Name += Winsock;
    else
      Name += "#" + std::to_string(I.Ordinal.value_or(0));
    (*P.Externs)[I.IatVa] = {I.IatVa, Name, isNoreturnImport(Name)};
    (*P.Names)[I.IatVa] = Name;
  }
  for (const Export &E : Pe.Exports) {
    (*P.Names)[E.ExportVa] = E.Name;
    if (!E.Forwarder && P.Img && P.Img->isExecutable(E.ExportVa))
      P.Exports.insert(E.ExportVa);
  }
  (*P.Names)[Pe.EntryPoint] = "entry";

  auto ExpectedDis = Disasm::create(*P.Img);
  if (!ExpectedDis) {
    llvm::consumeError(ExpectedDis.takeError());
    return P;
  }
  Disasm Dis = std::move(*ExpectedDis);
  AnalyzePool Pool(*P.Img, Dis);

  PdataMap Pdata;
  PdataGroups Groups;
  for (const RuntimeFunction &R : Pe.Pdata) {
    const Va Primary = R.ChainedTo.value_or(R.Begin);
    Pdata[R.Begin] = {Primary, R.End};
    Groups[Primary].emplace_back(R.Begin, R.End);
  }
  for (auto &[Primary, Ranges] : Groups) {
    (void)Primary;
    llvm::sort(Ranges);
  }

  std::set<Va> Seeds = analysis_detail::collectStrongStarts(Pe, *P.Img);
  std::set<Va> Starts;
  std::set<Va> Weak = analysis_detail::collectInitialWeakCandidates(Pe);
  std::set<Va> SharedRipRefs;
  std::vector<Va> Worklist;
  Worklist.reserve(Seeds.size());
  auto IsNoreturn = [&](Va Address) {
    auto It = P.Externs->find(Address);
    if (It != P.Externs->end() && It->second.Noreturn)
      return true;
    auto Name = P.Names->find(Address);
    return Name != P.Names->end() && nameIsNoreturn(Name->second);
  };
  auto enqueueStrong = [&](Va Candidate, std::set<Va> &TargetStarts,
                           std::vector<Va> &Pending) {
    if (auto Head = fillerHead(Dis, Candidate))
      Candidate = *Head;
    if (TargetStarts.count(Candidate) || !validStart(*P.Img, Pdata, Candidate))
      return;
    TargetStarts.insert(Candidate);
    Pending.push_back(Candidate);
  };
  for (Va Seed : Seeds)
    enqueueStrong(Seed, Starts, Worklist);

  // Strong discovery collects direct call targets before weak pointers are
  // accepted. The sorted worklist makes output independent of thread order.
  // Build full functions during discovery so Iteration 1 can reuse every
  // function unaffected by newly discovered starts or shared RIP refs
  // (avoiding a redundant full-binary decode pass).
  std::map<Va, Function> Built;
  std::set<Va> Processed;
  std::vector<Va> DiscoveredDuringLoop;
  bool FirstDiscoveryPass = true;
  auto IsNamedNoreturnOnly = [&](Va Address) {
    auto Ext = P.Externs->find(Address);
    if (Ext != P.Externs->end() && Ext->second.Noreturn)
      return false;
    auto Name = P.Names->find(Address);
    return Name != P.Names->end() && nameIsNoreturn(Name->second);
  };
  auto hasJumpTable = [](const Function &F) {
    if (!F.UnresolvedIndirects.empty() || !F.DataRanges.empty())
      return true;
    for (const BasicBlock &B : F.Blocks)
      if (B.SwitchIndex)
        return true;
    return false;
  };
  while (!Worklist.empty()) {
    std::vector<Va> ExecWork;
    ExecWork.reserve(Worklist.size());
    for (Va Start : Worklist)
      if (P.Img->isExecutable(Start))
        ExecWork.push_back(Start);
    std::vector<analysis_detail::BuildResult> Results(ExecWork.size());
    auto IsExternNoreturn = [&](Va Target) {
      auto It = P.Externs->find(Target);
      return It != P.Externs->end() && It->second.Noreturn;
    };
    Pool.run(ExecWork.size(), [&](size_t I, const Disasm &LocalDis) {
      Results[I] = analysis_detail::buildFunction(
          *P.Img, LocalDis, Hooks, ExecWork[I], Starts, Pdata, Groups,
          SharedRipRefs, IsExternNoreturn, /*DiscoveryOnly=*/false);
    });
    std::vector<Va> Calls;
    std::vector<Va> RipBatch;
    for (analysis_detail::BuildResult &Result : Results) {
      Calls.insert(Calls.end(), Result.F.CallTargets.begin(),
                   Result.F.CallTargets.end());
      Weak.insert(Result.LeaTargets.begin(), Result.LeaTargets.end());
      Weak.insert(Result.ForeignTargets.begin(), Result.ForeignTargets.end());
      RipBatch.insert(RipBatch.end(), Result.RipRefs.begin(),
                      Result.RipRefs.end());
      bool NeedsRebuild = hasJumpTable(Result.F);
      if (!NeedsRebuild) {
        for (Va Call : Result.F.CallTargets)
          if (IsNamedNoreturnOnly(Call)) {
            NeedsRebuild = true;
            break;
          }
      }
      if (!NeedsRebuild) {
        const Va Start = Result.F.Start;
        Built.insert_or_assign(Start, std::move(Result.F));
        Processed.insert(Start);
      }
    }
    // Destroy remaining temporary discovery BuildResults in parallel.
    Pool.run(Results.size(), [&](size_t I, const Disasm &) {
      Results[I] = analysis_detail::BuildResult{};
    });
    SharedRipRefs.insert(RipBatch.begin(), RipBatch.end());
    Worklist.clear();
    for (Va Call : Calls)
      enqueueStrong(Call, Starts, Worklist);
    if (!Worklist.empty())
      DiscoveredDuringLoop.insert(DiscoveredDuringLoop.end(), Worklist.begin(),
                                  Worklist.end());
    FirstDiscoveryPass = false;
  }
  (void)FirstDiscoveryPass;
  // Any cached function that jumped to a newly discovered start, or whose
  // chunks contain a newly discovered start, must rebuild so block splits and
  // tail-call edges classify identically to building after discovery.
  if (!DiscoveredDuringLoop.empty()) {
    llvm::sort(DiscoveredDuringLoop);
    DiscoveredDuringLoop.erase(
        std::unique(DiscoveredDuringLoop.begin(), DiscoveredDuringLoop.end()),
        DiscoveredDuringLoop.end());
    llvm::DenseSet<uint64_t> NewlyDiscovered;
    NewlyDiscovered.reserve(DiscoveredDuringLoop.size());
    for (Va V : DiscoveredDuringLoop)
      NewlyDiscovered.insert(V.Value);
    std::vector<Va> Invalidate;
    for (const auto &[Start, F] : Built) {
      bool Bad = false;
      for (const Range &R : F.Chunks) {
        auto It = std::lower_bound(DiscoveredDuringLoop.begin(),
                                   DiscoveredDuringLoop.end(), R.first);
        while (It != DiscoveredDuringLoop.end() && *It < R.second) {
          if (*It != Start) {
            Bad = true;
            break;
          }
          ++It;
        }
        if (Bad)
          break;
      }
      if (!Bad) {
        for (const BasicBlock &B : F.Blocks) {
          for (const Edge &E : B.Edges)
            if (NewlyDiscovered.contains(E.To.Value)) {
              Bad = true;
              break;
            }
          if (Bad)
            break;
        }
      }
      if (Bad)
        Invalidate.push_back(Start);
    }
    for (Va V : Invalidate) {
      Built.erase(V);
      Processed.erase(V);
    }
  }

  // ---- full descent, weak candidates, orphan sweep ------------------------
  // Mirrors the `analyze_with` iteration in crates/analysis/src/lib.rs:
  // strong starts build first, weak candidates (relocation targets, lea and
  // foreign edge targets) are accepted only into unclaimed bytes, the orphan
  // sweep runs once, and call targets found along the way promote to strong
  // starts for the next round.
  std::set<Va> StrongStarts = Starts;
  bool OrphanDone = false;
  std::vector<Function> Functions;
  constexpr size_t BatchSize = 64;

  auto promotableCall = [&](Va Target) -> std::optional<Va> {
    if (auto Head = fillerHead(Dis, Target))
      Target = *Head;
    if (!P.Img->isExecutable(Target))
      return std::nullopt;
    auto Primary = pdataPrimary(Pdata, Target);
    if (Primary && *Primary != Target)
      return std::nullopt;
    return Target;
  };
  auto chunksAllZero = [&](const Function &F) {
    return std::all_of(F.Chunks.begin(), F.Chunks.end(), [&](const Range &C) {
      llvm::ArrayRef<uint8_t> Bytes =
          P.Img->dataAt(C.first, (size_t)(C.second - C.first));
      return std::all_of(Bytes.begin(), Bytes.end(),
                         [](uint8_t B) { return B == 0; });
    });
  };

  // One bounded speculative descent per candidate in a gap between claimed
  // bytes; a probe is kept only when it decodes cleanly and every path ends.
  auto orphanProbe = [&](Va Lo, Va Hi, std::map<Va, Va> &Claimed,
                         std::vector<Function> &Out) {
    Va Cur = Lo;
    while (Cur < Hi) {
      if (auto End = analysis_detail::pointerTableEnd(*P.Img, Cur)) {
        Cur = *End;
        continue;
      }
      if (uint64_t Pad = padLen(Dis, *P.Img, Cur)) {
        Cur = Cur.wrappingAdd(Pad);
        continue;
      }
      auto Containing = Claimed.upper_bound(Cur);
      if (Containing != Claimed.begin()) {
        --Containing;
        if (Cur < Containing->second) {
          Cur = std::max(Containing->second, Cur.wrappingAdd(1));
          continue;
        }
      }
      auto NextClaim = Claimed.lower_bound(Cur.wrappingAdd(1));
      const Va BoundEnd =
          NextClaim == Claimed.end() ? Hi : std::min(NextClaim->first, Hi);
      const std::vector<Range> Bound{{Cur, BoundEnd}};
      analysis_detail::BuildResult Result = analysis_detail::buildFunction(
          *P.Img, Dis, Hooks, Cur, Starts, Pdata, Groups, SharedRipRefs,
          IsNoreturn, false, nullptr, Bound);
      SharedRipRefs.insert(Result.RipRefs.begin(), Result.RipRefs.end());
      Function &F = Result.F;
      // A probe whose bytes are all zeros decoded padding or a pointer table
      // as `add [rax],al`, never real code.
      if (!F.Instrs.empty() && chunksAllZero(F))
        F.Instrs.clear();
      if (analysis_detail::orphanFunctionOk(*P.Img, F, BoundEnd, Hooks)) {
        F.Orphan = true;
        Starts.insert(Cur);
        for (const Range &R : F.Chunks)
          Claimed[R.first] = R.second;
        for (const Range &R : F.DataRanges)
          Claimed[R.first] = R.second;
        const Va End = F.Chunks.empty() ? Cur : F.Chunks.back().second;
        Out.push_back(std::move(F));
        Cur = std::max(End, Cur.wrappingAdd(1));
      } else {
        Cur = Va((Cur.Value + 16) & ~uint64_t(15));
      }
    }
  };

  for (unsigned Iteration = 1; Iteration <= 8; ++Iteration) {
    std::vector<Va> NewStrong;
    std::set_difference(StrongStarts.begin(), StrongStarts.end(),
                        Processed.begin(), Processed.end(),
                        std::back_inserter(NewStrong));

    // Weak owners whose bytes a new strong start lands in are reconsidered
    // after strong code claims them.
    struct ChunkOwner {
      Va A, B, Owner;
    };
    std::vector<ChunkOwner> Chunks;
    for (const auto &[Start, F] : Built)
      for (const Range &R : F.Chunks)
        Chunks.push_back({R.first, R.second, Start});
    llvm::sort(Chunks, [](const ChunkOwner &L, const ChunkOwner &R) {
      return std::tie(L.A, L.B, L.Owner) < std::tie(R.A, R.B, R.Owner);
    });
    std::vector<Va> PrefixEnd;
    PrefixEnd.reserve(Chunks.size());
    Va RunningEnd(0);
    for (const ChunkOwner &C : Chunks) {
      RunningEnd = std::max(RunningEnd, C.B);
      PrefixEnd.push_back(RunningEnd);
    }
    std::set<Va> Dirty;
    for (Va Start : NewStrong) {
      size_t I = std::partition_point(Chunks.begin(), Chunks.end(),
                                      [&](const ChunkOwner &C) {
                                        return C.A <= Start;
                                      }) -
                 Chunks.begin();
      while (I > 0 && PrefixEnd[I - 1] > Start) {
        --I;
        const ChunkOwner &C = Chunks[I];
        if (C.A <= Start && Start < C.B && C.Owner != Start)
          Dirty.insert(C.Owner);
      }
    }
    std::set<Va> Rebuild(NewStrong.begin(), NewStrong.end());
    for (Va Owner : Dirty) {
      if (StrongStarts.count(Owner)) {
        Rebuild.insert(Owner);
      } else {
        Built.erase(Owner);
        Weak.insert(Owner);
      }
    }

    {
      std::vector<Va> Batch(Rebuild.begin(), Rebuild.end());
      std::vector<analysis_detail::BuildResult> Results(Batch.size());
      Pool.run(Batch.size(), [&](size_t I, const Disasm &LocalDis) {
        Results[I] = analysis_detail::buildFunction(
            *P.Img, LocalDis, Hooks, Batch[I], StrongStarts, Pdata, Groups,
            SharedRipRefs, IsNoreturn);
      });
      for (analysis_detail::BuildResult &Result : Results) {
        Weak.insert(Result.LeaTargets.begin(), Result.LeaTargets.end());
        Weak.insert(Result.ForeignTargets.begin(), Result.ForeignTargets.end());
        SharedRipRefs.insert(Result.RipRefs.begin(), Result.RipRefs.end());
        const Va Start = Result.F.Start;
        Built.insert_or_assign(Start, std::move(Result.F));
      }
    }
    Processed.insert(NewStrong.begin(), NewStrong.end());

    auto buildMergedClaims = [](std::vector<Range> &Ranges) {
      std::map<Va, Va> Out;
      if (Ranges.empty())
        return Out;
      llvm::sort(Ranges, [](const Range &A, const Range &B) {
        return A.first != B.first ? A.first < B.first : A.second < B.second;
      });
      Va CurStart = Ranges[0].first;
      Va CurEnd = Ranges[0].second;
      for (size_t I = 1; I < Ranges.size(); ++I) {
        if (Ranges[I].first <= CurEnd) {
          if (Ranges[I].second > CurEnd)
            CurEnd = Ranges[I].second;
        } else {
          Out.emplace_hint(Out.end(), CurStart, CurEnd);
          CurStart = Ranges[I].first;
          CurEnd = Ranges[I].second;
        }
      }
      Out.emplace_hint(Out.end(), CurStart, CurEnd);
      return Out;
    };
    std::vector<Range> StrongRanges;
    StrongRanges.reserve(Built.size());
    for (const auto &[Start, F] : Built)
      if (StrongStarts.count(Start))
        StrongRanges.insert(StrongRanges.end(), F.Chunks.begin(),
                            F.Chunks.end());
    std::map<Va, Va> StrongClaims = buildMergedClaims(StrongRanges);
    for (auto It = Built.begin(); It != Built.end();) {
      if (!StrongStarts.count(It->first) && claimedAt(StrongClaims, It->first))
        It = Built.erase(It);
      else
        ++It;
    }

    std::set<Va> Pending = std::move(Weak);
    Weak.clear();
    std::set<Va> Rejected;
    std::vector<Range> AllClaimRanges;
    std::vector<Range> DataClaimRanges;
    AllClaimRanges.reserve(Built.size());
    for (const auto &[Start, F] : Built) {
      (void)Start;
      AllClaimRanges.insert(AllClaimRanges.end(), F.Chunks.begin(),
                            F.Chunks.end());
      DataClaimRanges.insert(DataClaimRanges.end(), F.DataRanges.begin(),
                             F.DataRanges.end());
    }
    std::map<Va, Va> Claims = buildMergedClaims(AllClaimRanges);
    std::map<Va, Va> DataClaims = buildMergedClaims(DataClaimRanges);
    while (!Pending.empty()) {
      std::vector<Va> Candidates;
      while (Candidates.size() < BatchSize && !Pending.empty()) {
        Va S = *Pending.begin();
        Pending.erase(Pending.begin());
        // An entry inside a filler instruction is a thunk start mid-nop;
        // build at the run's head instead unless the head is already
        // claimed, held by another pending candidate, or inside known data.
        if (auto Head = fillerHead(Dis, S); Head && *Head < S) {
          auto NextPending = Pending.lower_bound(*Head);
          if (claimedAt(Claims, *Head) || claimedAt(DataClaims, *Head) ||
              claimsOverlap(Claims, {*Head, S}) ||
              (NextPending != Pending.end() && *NextPending < S))
            continue;
          S = *Head;
        }
        // A weak candidate starting with a zero byte is data, not code.
        if (auto B = P.Img->read(S, 1); B && !B->empty() && (*B)[0] == 0x00) {
          Rejected.insert(S);
          continue;
        }
        // `.ctors`/`.refptr` pointer tables parked in `.text`.
        if (analysis_detail::pointerTableEnd(*P.Img, S)) {
          Rejected.insert(S);
          continue;
        }
        auto Primary = pdataPrimary(Pdata, S);
        if (Built.count(S) || Rejected.count(S) || !P.Img->isExecutable(S) ||
            !P.Img->isBacked(S) || P.Img->inInlineData(S) ||
            (Primary && *Primary != S) || claimedAt(Claims, S) ||
            claimedAt(DataClaims, S) || !Dis.decodeOne(S))
          continue;
        Candidates.push_back(S);
      }
      if (Candidates.empty())
        break;
      std::vector<analysis_detail::BuildResult> Results(Candidates.size());
      Pool.run(Candidates.size(), [&](size_t I, const Disasm &LocalDis) {
        Results[I] = analysis_detail::buildFunction(
            *P.Img, LocalDis, Hooks, Candidates[I], StrongStarts, Pdata, Groups,
            SharedRipRefs, IsNoreturn, false, &Claims);
      });
      for (analysis_detail::BuildResult &Result : Results) {
        Function &F = Result.F;
        if (claimedAt(Claims, F.Start)) {
          Rejected.insert(F.Start);
          continue;
        }
        if (std::any_of(F.Chunks.begin(), F.Chunks.end(),
                        [&](const Range &R) { return claimsOverlap(Claims, R); })) {
          Pending.insert(F.Start);
          continue;
        }
        if (F.Instrs.empty() ||
            analysis_detail::rejectWeakFunction(*P.Img, Hooks, F)) {
          Rejected.insert(F.Start);
          continue;
        }
        Pending.insert(Result.LeaTargets.begin(), Result.LeaTargets.end());
        Pending.insert(Result.ForeignTargets.begin(),
                       Result.ForeignTargets.end());
        SharedRipRefs.insert(Result.RipRefs.begin(), Result.RipRefs.end());
        for (const Range &R : F.Chunks)
          addClaim(Claims, R.first, R.second);
        const Va Start = F.Start;
        Built.insert_or_assign(Start, std::move(F));
      }
    }

    const size_t StrongBefore = StrongStarts.size();
    for (const auto &[Start, F] : Built) {
      (void)Start;
      for (Va Call : F.CallTargets)
        if (auto Target = promotableCall(Call))
          StrongStarts.insert(*Target);
    }
    if (StrongStarts.size() > StrongBefore && Iteration < 8)
      continue;

    Starts.clear();
    Functions.clear();
    for (auto &[Start, F] : Built) {
      Starts.insert(Start);
      Functions.push_back(std::move(F));
    }
    Built.clear();

    if (!OrphanDone) {
      // Code outside every `.pdata` range and chunk: leaf helpers with no
      // unwind data and no caller. Two passes, because arbitration inside
      // each function's run can free bytes that open new orphan runs.
      for (unsigned Pass = 0; Pass < 2; ++Pass) {
        analysis_detail::OrphanSweep Plan =
            analysis_detail::planOrphanSweep(Pe, Functions);
        for (const Range &Gap : Plan.Gaps)
          orphanProbe(Gap.first, Gap.second, Plan.Claimed, Functions);
        llvm::sort(Functions, [](const Function &A, const Function &B) {
          return A.Start < B.Start;
        });
      }
      OrphanDone = true;
    }

    // Seeds that landed inside another function's claimed code (lea /
    // reloc false positives) claim those bytes a second time. Keep a
    // no-pdata function only when something outside another function's
    // chunks remains.
    {
      struct ChunkOwner {
        Va A, B, Owner;
      };
      std::vector<ChunkOwner> All;
      for (const Function &F : Functions)
        for (const Range &R : F.Chunks)
          All.push_back({R.first, R.second, F.Start});
      llvm::sort(All, [](const ChunkOwner &L, const ChunkOwner &R) {
        return std::tie(L.A, L.B, L.Owner) < std::tie(R.A, R.B, R.Owner);
      });
      std::vector<Va> PrefixMax;
      PrefixMax.reserve(All.size());
      Va Running(0);
      for (const ChunkOwner &C : All) {
        Running = std::max(Running, C.B);
        PrefixMax.push_back(Running);
      }
      auto coveredChunk = [&](Va A, Va B, Va Own) {
        const ptrdiff_t I = std::partition_point(All.begin(), All.end(),
                                                 [&](const ChunkOwner &C) {
                                                   return C.A <= A;
                                                 }) -
                            All.begin();
        for (ptrdiff_t J = I - 1; J >= 0 && PrefixMax[J] >= B; --J)
          if (All[J].B >= B && All[J].Owner != Own)
            return true;
        return false;
      };
      llvm::erase_if(Functions, [&](const Function &F) {
        return !(F.HasPdata || F.Chunks.empty() ||
                 !std::all_of(F.Chunks.begin(), F.Chunks.end(),
                              [&](const Range &R) {
                                return coveredChunk(R.first, R.second,
                                                    F.Start);
                              }));
      });
    }

    const size_t BeforeOrphanCalls = StrongStarts.size();
    for (const Function &F : Functions)
      for (Va Call : F.CallTargets)
        if (auto Target = promotableCall(Call))
          StrongStarts.insert(*Target);
    if (StrongStarts.size() > BeforeOrphanCalls && Iteration < 8) {
      for (Function &F : Functions) {
        const Va Start = F.Start;
        Built.insert_or_assign(Start, std::move(F));
      }
      Functions.clear();
      continue;
    }

    // Noreturn fixpoint, then re-descent for callers whose block still has a
    // path continuing past a noreturn call.
    for (Function &F : Functions)
      setFunctionName(F, *P.Names);
    std::set<Va> NoreturnStarts =
        propagateNoreturn(Functions, *P.Externs, *P.Names, Hooks);
    for (unsigned Pass = 0; Pass < 4; ++Pass) {
      llvm::DenseSet<uint64_t> NrSet;
      NrSet.reserve(P.Externs->size() + NoreturnStarts.size() + 32);
      for (const auto &[Addr, Ext] : *P.Externs)
        if (Ext.Noreturn && Addr.Value != ~0ULL && Addr.Value != ~1ULL)
          NrSet.insert(Addr.Value);
      for (const auto &[Addr, Name] : *P.Names)
        if (nameIsNoreturn(Name) && Addr.Value != ~0ULL && Addr.Value != ~1ULL)
          NrSet.insert(Addr.Value);
      for (Va Addr : NoreturnStarts)
        if (Addr.Value != ~0ULL && Addr.Value != ~1ULL)
          NrSet.insert(Addr.Value);
      auto IsNoreturn2 = [&](Va Target) {
        return Target.Value != ~0ULL && Target.Value != ~1ULL &&
               NrSet.contains(Target.Value);
      };
      std::vector<uint8_t> DirtyFlags(Functions.size(), 0);
      Pool.run(Functions.size(), [&](size_t Fi, const Disasm &) {
        const Function &F = Functions[Fi];
        for (const Instr &I : F.Instrs) {
          auto Target = callSiteTarget(I);
          if (!Target || !IsNoreturn2(*Target))
            continue;
          const BasicBlock *B = F.blockContaining(I.Addr);
          if (!B || B->EndKind == BlockEnd::Noreturn ||
              B->InstrsEnd == B->InstrsBegin)
            continue;
          if (I.Addr != F.Instrs[B->InstrsEnd - 1].Addr) {
            DirtyFlags[Fi] = 1;
            break;
          }
        }
      });
      std::vector<Va> DirtyBatch;
      for (size_t Fi = 0; Fi < Functions.size(); ++Fi)
        if (DirtyFlags[Fi])
          DirtyBatch.push_back(Functions[Fi].Start);
      if (DirtyBatch.empty())
        break;
      std::vector<analysis_detail::BuildResult> DirtyResults(DirtyBatch.size());
      Pool.run(DirtyBatch.size(), [&](size_t I, const Disasm &LocalDis) {
        DirtyResults[I] = analysis_detail::buildFunction(
            *P.Img, LocalDis, Hooks, DirtyBatch[I], StrongStarts, Pdata, Groups,
            SharedRipRefs, IsNoreturn2);
      });
      llvm::DenseMap<uint64_t, size_t> FnIdx;
      FnIdx.reserve(Functions.size());
      for (size_t I = 0; I < Functions.size(); ++I)
        FnIdx[Functions[I].Start.Value] = I;
      for (size_t I = 0; I < DirtyBatch.size(); ++I) {
        analysis_detail::BuildResult &Result = DirtyResults[I];
        setFunctionName(Result.F, *P.Names);
        if (auto It = FnIdx.find(DirtyBatch[I].Value); It != FnIdx.end())
          Functions[It->second] = std::move(Result.F);
        SharedRipRefs.insert(Result.RipRefs.begin(), Result.RipRefs.end());
      }
      NoreturnStarts =
          propagateNoreturn(Functions, *P.Externs, *P.Names, Hooks);
    }
    // A function that jumps into another function's `.pdata` range, at code
    // that function's own flow never reaches, owns that code: LLVM places a
    // cleanup or catch funclet's loop body among the parent's bytes, and the
    // funclet jumps there and back (minecalc-o0 0x1400021f0 runs its drop
    // loop at 0x1400021d9). The parent's region sweep keeps those blocks as
    // roots no edge reaches; the funclet's jump stayed a tail call to no
    // function, which trapped whenever an exception or panic unwound
    // through it. A parent with an unresolved indirect jump may reach the
    // code through it, so it keeps its bytes.
    for (unsigned Pass = 0; Pass < 4; ++Pass) {
      std::map<Va, const Function *> ByStart;
      for (const Function &F : Functions)
        ByStart.emplace(F.Start, &F);
      // Per owner: its blocks no edge reaches from its entry, as runs of
      // address-adjacent blocks, start -> run end.
      std::map<const Function *, std::map<Va, Va>> Unreached;
      auto unreachedRuns = [&](const Function &G) -> const std::map<Va, Va> & {
        auto [It, New] = Unreached.try_emplace(&G);
        if (!New)
          return It->second;
        std::set<Va> Seen{G.Start};
        std::vector<Va> Work{G.Start};
        while (!Work.empty()) {
          const BasicBlock *B = G.blockContaining(Work.back());
          Work.pop_back();
          if (!B)
            continue;
          for (const Edge &E : B->Edges)
            if (E.Kind != EdgeKind::TailCall && G.contains(E.To) &&
                Seen.insert(E.To).second)
              Work.push_back(E.To);
        }
        std::map<Va, Va> &Runs = It->second;
        std::optional<std::pair<Va, Va>> Run;
        for (const BasicBlock &B : G.Blocks) {
          if (Seen.count(B.Start)) {
            if (Run)
              Runs.insert(*Run);
            Run.reset();
            continue;
          }
          if (Run && Run->second == B.Start)
            Run->second = B.End;
          else {
            if (Run)
              Runs.insert(*Run);
            Run = std::make_pair(B.Start, B.End);
          }
        }
        if (Run)
          Runs.insert(*Run);
        return Runs;
      };
      std::set<Va> Grown;
      for (const Function &F : Functions) {
        if (!F.HasPdata)
          continue;
        for (const BasicBlock &B : F.Blocks)
          for (const Edge &E : B.Edges) {
            const Va X = E.To;
            if (E.Kind != EdgeKind::TailCall || ByStart.count(X))
              continue;
            auto Range = Pdata.upper_bound(X);
            if (Range == Pdata.begin())
              continue;
            --Range;
            const auto [Primary, RangeEnd] = Range->second;
            if (X >= RangeEnd || Primary == F.Start)
              continue;
            auto Owner = ByStart.find(Primary);
            if (Owner == ByStart.end() ||
                !Owner->second->UnresolvedIndirects.empty())
              continue;
            const std::map<Va, Va> &Runs = unreachedRuns(*Owner->second);
            auto Run = Runs.upper_bound(X);
            if (Run == Runs.begin() || X >= std::prev(Run)->second)
              continue;
            --Run;
            auto &Group = Groups[F.Start];
            if (llvm::is_contained(Group, *Run))
              continue;
            Group.push_back(*Run);
            llvm::sort(Group);
            Grown.insert(F.Start);
          }
      }
      if (Grown.empty())
        break;
      std::vector<size_t> GrownIndices;
      for (size_t I = 0; I < Functions.size(); ++I)
        if (Grown.count(Functions[I].Start))
          GrownIndices.push_back(I);
      std::vector<analysis_detail::BuildResult> GrownResults(
          GrownIndices.size());
      auto IsNoreturnGrown = [&](Va Target) {
        return IsNoreturn(Target) || NoreturnStarts.count(Target) != 0;
      };
      Pool.run(GrownIndices.size(), [&](size_t I, const Disasm &LocalDis) {
        GrownResults[I] = analysis_detail::buildFunction(
            *P.Img, LocalDis, Hooks, Functions[GrownIndices[I]].Start,
            StrongStarts, Pdata, Groups, SharedRipRefs, IsNoreturnGrown);
      });
      for (size_t I = 0; I < GrownIndices.size(); ++I) {
        analysis_detail::BuildResult &Result = GrownResults[I];
        setFunctionName(Result.F, *P.Names);
        SharedRipRefs.insert(Result.RipRefs.begin(), Result.RipRefs.end());
        Functions[GrownIndices[I]] = std::move(Result.F);
      }
    }
    break;
  }
  llvm::sort(Functions, [](const Function &A, const Function &B) {
    return A.Start < B.Start;
  });
  for (Function &F : Functions) {
    setFunctionName(F, *P.Names);
    P.Names->insert_or_assign(F.Start, F.Name);
  }
  P.Xr = collectXrefs(*P.Img, Functions, Dis);
  *P.Strings = collectStrings(*P.Img, P.Xr);

  std::vector<Range> AllChunks;
  std::vector<Range> AllData;
  for (const Function &F : Functions) {
    AllChunks.insert(AllChunks.end(), F.Chunks.begin(), F.Chunks.end());
    AllData.insert(AllData.end(), F.DataRanges.begin(), F.DataRanges.end());
  }
  llvm::sort(AllData);
  AllData.erase(std::unique(AllData.begin(), AllData.end()), AllData.end());
  P.Padding = decodePadding(Pe, AllChunks, AllData);
  for (Function &F : Functions)
    insertFunction(P, std::move(F));
  // Release moved-from Function instruction/block buffers in parallel.
  Pool.run(Functions.size(),
           [&](size_t I, const Disasm &) { Functions[I] = Function{}; });
  buildChunkIndex(P);
  P.Resolver = makeResolver(P.Names, P.Externs, P.Strings);
  return P;
}

} // namespace revenant
