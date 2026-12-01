//==- lib/CAPI/Session.cpp - session setup and lookups -------------------==//
//
// crates/engine Session::open ported: parse the PE, build the disassembler,
// run analysis, collect symbol names, detect the producer language.
//
//===----------------------------------------------------------------------===//

#include "revenant/Engine/Session.h"

#include "revenant/Disasm/Disasm.h"
#include "revenant/Object/PeFile.h"
#include "revenant/Target/TargetHooks.h"

#include "revenant/Analysis/Analysis.h"
#include "revenant/Analysis/EmbeddedMeta.h"
#include "revenant/Analysis/EHTables.h"
#include "revenant/Analysis/Resolver.h"
#include "revenant/Analysis/LibMatch.h"
#include "revenant/Core/Instr.h"

#include <queue>
#include <tuple>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringExtras.h"

#include "llvm/Support/Error.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"

using namespace llvm;

namespace revenant {

namespace {
/// Names -> disasm operand resolution: externs by IAT slot, then the
/// program name table, then referenced strings.
class SessionNames : public NameProvider {
public:
  SessionNames(const Program &P) : P(P) {}
  std::optional<std::string> nameFor(Va Addr, RefKind Kind) const override {
    if (P.Externs) {
      if (auto It = P.Externs->find(Addr); It != P.Externs->end())
        return It->second.Name;
    }
    if (P.Names) {
      if (auto It = P.Names->find(Addr); It != P.Names->end())
        return It->second;
    }
    // Inside a function: name+off.
    auto Fit = P.Functions.upper_bound(Addr);
    if (Fit != P.Functions.begin()) {
      --Fit;
      if (Addr >= Fit->second.Start && Addr < Fit->second.End) {
        uint64_t Off = Addr.Value - Fit->second.Start.Value;
        if (Off)
          return formatv("{0}+0x{1:x}", Fit->second.Name, Off).str();
        return Fit->second.Name;
      }
    }
    if (P.Strings && (Kind == RefKind::Data || Kind == RefKind::AddrOf)) {
      if (auto It = P.Strings->find(Addr); It != P.Strings->end())
        return formatv("\"{0}\"", It->second).str();
    }
    return std::nullopt;
  }

private:
  const Program &P;
};
} // namespace

Session::Session() = default;
Session::~Session() = default;
Session::Session(Session &&) = default;
Session &Session::operator=(Session &&) = default;

/// Microseconds since `Start`.
static uint64_t microsSince(std::chrono::steady_clock::time_point Start) {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now() - Start)
      .count();
}

Expected<std::unique_ptr<Session>> Session::open(StringRef Path,
                                                 MetaMode InitialMeta) {
  auto Start = std::chrono::steady_clock::now();
  auto PeOrErr = PeFile::load(Path);
  if (!PeOrErr)
    return PeOrErr.takeError();
  uint64_t LoadMicros = microsSince(Start);
  auto S = create(std::move(*PeOrErr), InitialMeta);
  if (!S)
    return S.takeError();
  (*S)->SetupStages.insert((*S)->SetupStages.begin(),
                           {"load", "ok", Path.str(), "", LoadMicros});
  return S;
}

Expected<std::unique_ptr<Session>> Session::create(PeFile Pe,
                                                   MetaMode InitialMeta) {
  auto S = std::unique_ptr<Session>(new Session());
  S->Pe = std::make_unique<PeFile>(std::move(Pe));
  if (auto E = S->setup(InitialMeta))
    return std::move(E);
  return S;
}

Error Session::setup(MetaMode InitialMeta) {
  auto DOrErr = Disasm::create(*Pe->Img);
  if (!DOrErr)
    return DOrErr.takeError();
  Dis = std::make_unique<Disasm>(std::move(*DOrErr));

  if (auto E = analyze(InitialMeta))
    return E;

  // Symbol names for detection: imports, exports, function names.
  for (const Import &I : Pe->Imports) {
    if (I.Name)
      SymNames.push_back(*I.Name);
    if (auto It = Prog.Externs->find(I.IatVa); It != Prog.Externs->end())
      SymNames.push_back(It->second.Name);
  }
  for (const Export &E : Pe->Exports)
    SymNames.push_back(E.Name);
  for (const auto &[Start, Rec] : Prog.Functions)
    SymNames.push_back(Rec.Name);
  llvm::sort(SymNames);
  SymNames.erase(std::unique(SymNames.begin(), SymNames.end()), SymNames.end());

  auto DetectStart = std::chrono::steady_clock::now();
  Compiler = detectProducer(*Pe, SymNames, *Pe->Img);
  SetupStages.push_back(
      {"detect", "ok",
       formatv("{0} via {1}: {2}", langName(Compiler.Language),
               compilerName(Compiler.Producer),
               Compiler.Evidence.empty() ? StringRef("no evidence")
                                         : StringRef(Compiler.Evidence[0]))
           .str(),
       "", microsSince(DetectStart)});
  return Error::success();
}

Error Session::analyze(MetaMode InitialMeta) {
  auto Start = std::chrono::steady_clock::now();
  Prog = revenant::analyze(*Pe, *createX86TargetHooks());
  if (InitialMeta != MetaMode::None) {
    applyEmbeddedMetadata(Prog, *Pe);
  } else if (Prog.Names && !Pe->CoffSymbols.empty()) {
    // Keep COFF symbols briefly for producer detection before setMetaMode(None)
    // clears them, without spending hundreds of ms scanning RTTI/locations.
    for (const CoffSymbol &Symbol : Pe->CoffSymbols) {
      if (!Symbol.Address.Value || Symbol.Name.empty())
        continue;
      auto Function = Prog.Functions.find(Symbol.Address);
      if (Function != Prog.Functions.end()) {
        auto Existing = Prog.Names->find(Symbol.Address);
        if (Existing == Prog.Names->end() ||
            StringRef(Existing->second).starts_with("sub_")) {
          (*Prog.Names)[Symbol.Address] = Symbol.Name;
          Function->second.Name = Symbol.Name;
        }
      } else {
        Prog.Names->emplace(Symbol.Address, Symbol.Name);
      }
    }
  }
  if (!Prog.Resolver)
    Prog.Resolver = std::make_shared<SessionNames>(Prog);
  OriginalFunctionNames.clear();
  for (const auto &[Start, Rec] : Prog.Functions)
    OriginalFunctionNames.emplace(Start, Rec.Name);
  SetupStages.push_back(
      {"analysis", "ok",
       formatv("RevenantAnalysis: {0} functions", Prog.Functions.size()).str(),
       "", microsSince(Start)});
  return Error::success();
}

void Session::setMetaMode(MetaMode Mode) {
  if (Mode == MetaMode::Embedded) {
    applyEmbeddedMetadata(Prog, *Pe);
    return;
  }
  Prog.Embedded.clear();
  Prog.EmbeddedTypes.clear();
  if (Mode != MetaMode::None)
    return;

  // Imports are needed to keep external calls linked. Other names are
  // optional metadata and must not leak into none-mode output.
  std::map<Va, std::string> AvailableNames;
  if (Prog.Externs)
    for (const auto &[Slot, Ext] : *Prog.Externs)
      AvailableNames.emplace(Slot, Ext.Name);
  for (auto &[Start, Rec] : Prog.Functions) {
    Rec.Name = "sub_" + utohexstr(Start.Value);
    AvailableNames.insert_or_assign(Start, Rec.Name);
  }
  if (Prog.Names)
    *Prog.Names = std::move(AvailableNames);
  Prog.Resolver = makeResolver(Prog.Names, Prog.Externs, nullptr);
  SymNames.clear();
  if (Prog.Externs)
    for (const auto &[Slot, Ext] : *Prog.Externs) {
      (void)Slot;
      SymNames.push_back(Ext.Name);
    }
  llvm::sort(SymNames);
  SymNames.erase(std::unique(SymNames.begin(), SymNames.end()), SymNames.end());
  Pe->CoffSymbols.clear();
}


std::string Session::nameFor(Va Addr) const {
  if (Prog.Externs)
    if (auto It = Prog.Externs->find(Addr); It != Prog.Externs->end())
      return It->second.Name;
  if (Prog.Names)
    if (auto It = Prog.Names->find(Addr); It != Prog.Names->end())
      return It->second;
  if (Prog.Functions.count(Addr))
    return Prog.Functions.at(Addr).Name;
  return formatv("sub_{0:x-8}", Addr.Value).str();
}

std::optional<Va> Session::functionByName(StringRef Name) const {
  for (const auto &[Start, Rec] : Prog.Functions)
    if (Rec.Name == Name)
      return Start;
  if (Prog.Names)
    for (const auto &[Addr, N] : *Prog.Names)
      if (N == Name && Prog.Functions.count(Addr))
        return Addr;
  // `sub_<hex>` names resolve even for records not yet named.
  if (Name.starts_with("sub_"))
    if (uint64_t V; !Name.drop_front(4).getAsInteger(16, V))
      if (Prog.Functions.count(Va(V)))
        return Va(V);
  return std::nullopt;
}

namespace {
/// One id per general register, shared by its 64-bit and 32-bit spellings so
/// a value moved between widths still matches. Narrower spellings never carry
/// a 32-bit argument, so they stay unmatched.
std::optional<unsigned> regId(StringRef Name) {
  static const char *const Wide[][2] = {
      {"rax", "eax"}, {"rcx", "ecx"}, {"rdx", "edx"}, {"rbx", "ebx"},
      {"rsp", "esp"}, {"rbp", "ebp"}, {"rsi", "esi"}, {"rdi", "edi"},
      {"r8", "r8d"},   {"r9", "r9d"},   {"r10", "r10d"}, {"r11", "r11d"},
      {"r12", "r12d"}, {"r13", "r13d"}, {"r14", "r14d"}, {"r15", "r15d"},
  };
  for (unsigned I = 0; I != 16; ++I)
    if (Name == Wide[I][0] || Name == Wide[I][1])
      return I;
  return std::nullopt;
}

/// Opcode and operands of one instruction, as printed by the disassembler.
/// The returned references point into `Text`, which must outlive them.
struct InstrParts {
  StringRef Opcode;
  StringRef Dest;
  StringRef Src;
};

InstrParts splitInstr(StringRef Text) {
  StringRef Assembly = Text.trim();
  size_t Sep = Assembly.find_first_of(" \t");
  if (Sep == StringRef::npos)
    return {Assembly, "", ""};
  auto Split = Assembly.drop_front(Sep).trim().split(',');
  return {Assembly.take_front(Sep).trim(), Split.first.trim(),
          Split.second.trim()};
}
} // namespace

Expected<FunctionClassification>
Session::classifyFunctions(Lang Out, StringRef LibraryDBPath) const {
  FunctionClassification Result;
  if (!LibraryDBPath.empty()) {
    auto DBOrErr = loadLibraryDatabaseCached(LibraryDBPath);
    if (!DBOrErr)
      return DBOrErr.takeError();
    const LibraryDatabase &DB = **DBOrErr;
    if (CachedLibDBPath != LibraryDBPath) {
      CachedLibMatches = matchLibraryFunctions(Prog, DB);
      extendLibraryMatchesByCalleeEvidence(Prog, DB, CachedLibMatches);
      CachedLibDBPath = LibraryDBPath.str();
    }
    const std::vector<LibraryMatch> &Matches = CachedLibMatches;
    // The record a function is, when the candidates disagree and callee
    // evidence settles it (`fclose` and `_close_nolock` are the same `ptd`
    // wrapper around different workers): only that candidate names it.
    // Starts left ambiguous keep every candidate, as before.
    const std::map<Va, uint32_t> Chosen = chooseLibraryMatches(Prog, Matches, DB);
    std::map<Va, std::vector<uint32_t>> CandidatesOf;
    for (const LibraryMatch &Match : Matches)
      if (Match.FunctionIndex < DB.Functions.size())
        CandidatesOf[Match.Start].push_back(Match.FunctionIndex);
    // A direct-jump thunk's candidate is confirmed by what it jumps to:
    // `_localtime64_s` is one `jmp common_localtime_s<__int64>`, and the
    // target matched that worker. Of the candidates it confirms, the one
    // plain C name is the library's symbol (the header templates that
    // forward to the same worker compile to the same jump).
    auto confirmedThunk = [&](Va Start, Va Target) -> std::optional<uint32_t> {
      auto Targets = CandidatesOf.find(Target);
      auto Mine = CandidatesOf.find(Start);
      if (Targets == CandidatesOf.end() || Mine == CandidatesOf.end())
        return std::nullopt;
      std::optional<uint32_t> Pick;
      for (uint32_t I : Mine->second) {
        const LibraryFunction &F = DB.Functions[I];
        bool Reaches = llvm::any_of(F.Callees, [&](const std::string &C) {
          return llvm::any_of(Targets->second, [&](uint32_t T) {
            return DB.Functions[T].Name == C;
          });
        });
        if (!Reaches || StringRef(F.Name).contains("::") ||
            StringRef(F.Name).contains('<'))
          continue;
        if (Pick && DB.Functions[*Pick].Name != F.Name)
          return std::nullopt;
        Pick = I;
      }
      return Pick;
    };
    // Cache decoded 1-2 instruction stubs by VA so duplicate match candidates
    // on the same short function do not decode twice or construct full CFGs.
    DenseMap<uint64_t, SmallVector<Instr, 2>> ShortInstrCache;
    auto shortInstrsOf = [&](const FuncRecord &Rec)
        -> const SmallVector<Instr, 2> & {
      auto [It, Inserted] = ShortInstrCache.try_emplace(Rec.Start.Value);
      if (Inserted && Prog.Img) {
        for (uint32_t Rva : Rec.InstrRvas) {
          if (auto I = Dis->decodeOne(Prog.Img->vaOfRva(Rva)))
            It->second.push_back(std::move(*I));
        }
      }
      return It->second;
    };
    for (const LibraryMatch &Match : Matches) {
      if (auto C = Chosen.find(Match.Start);
          C != Chosen.end() && C->second != Match.FunctionIndex)
        continue;
      // A lone direct `jmp` (an incremental-link or ICF thunk) or a lone
      // `jmp [IAT slot]` (an import thunk) has no identity of its own: every
      // such thunk matches every library thunk's bytes, and the function is
      // whatever it jumps to, unless the target confirms one candidate.
      bool Confirmed = false;
      auto Rec = Prog.Functions.find(Match.Start);
      if (Rec != Prog.Functions.end() && Rec->second.InstrRvas.size() == 1) {
        const auto &Instrs = shortInstrsOf(Rec->second);
        if (Instrs.size() == 1) {
          const Instr &Jump = Instrs[0];
          if (Jump.Flow == FlowKind::Branch && Jump.HasTarget) {
            if (confirmedThunk(Match.Start, Jump.Target) != Match.FunctionIndex)
              continue;
            Confirmed = true;
          } else if (Jump.Flow == FlowKind::IndirectBranch && Jump.HasMemTarget &&
                     Prog.Externs && Prog.Externs->count(Jump.MemTarget)) {
            continue;
          }
        }
      }
      // `load reg, [rip + constant]; ret` (`nan`, `nanl`, any function that
      // returns one constant) matches every other such stub: the masked
      // relocation is the only content. So does a register-only body before
      // `ret` (`xor eax, eax; ret`, a virtual `ToElement` returning null that
      // matches a `std::messages` member) or before a direct tail jump
      // (`xor r8d, r8d; jmp common_strtod` matching `_mbsupr_s`). The body is
      // the whole meaning, so lifting it is exact.
      if (!Confirmed && Rec != Prog.Functions.end() &&
          Rec->second.InstrRvas.size() <= 2) {
        const auto &Instrs = shortInstrsOf(Rec->second);
        if (!Instrs.empty() &&
            (Instrs.back().Flow == FlowKind::Return ||
             (Instrs.back().Flow == FlowKind::Branch &&
              Instrs.back().HasTarget)) &&
            llvm::all_of(llvm::drop_end(Instrs), [&](const Instr &I) {
              return I.Flow == FlowKind::None &&
                     (!I.HasMemTarget || !Pe->Img->isWritable(I.MemTarget));
            })) {
          continue;
        }
      }
      Result.LibraryStarts.insert(Match.Start);
      if (Match.FunctionIndex < DB.Functions.size()) {
        const LibraryFunction &F = DB.Functions[Match.FunctionIndex];
        Result.LibraryNames[Match.Start] = F.Name;
        if (!F.MangledName.empty())
          Result.LibrarySymbols[Match.Start] = F.MangledName;
        else
          Result.LibrarySymbols.erase(Match.Start);
        Result.LibraryArchives[Match.Start] = F.Archive;
      }
    }
  }

  auto functionName = [&](Va Start, const FuncRecord &Rec) -> StringRef {
    auto It = OriginalFunctionNames.find(Start);
    return It == OriginalFunctionNames.end() ? StringRef(Rec.Name)
                                              : StringRef(It->second);
  };
  if (Out != Lang::Rust) {
    for (const auto &[Start, Rec] : Prog.Functions) {
      StringRef Name = functionName(Start, Rec);
      if (Name == "main" || Name == "wmain" || Name == "WinMain" ||
          Name == "wWinMain") {
        Result.UserEntry = Start;
        break;
      }
    }
  }
  if (!Result.UserEntry && Out != Lang::Rust) {
    for (const auto &[At, Name] : Result.LibraryNames) {
      bool Wide = Name == "invoke_wmain";
      if (Name != "invoke_main" && !Wide &&
          Name.find("__tmainCRTStartup") == std::string::npos)
        continue;
      auto Invoke = materialize(At);
      if (!Invoke) {
        consumeError(Invoke.takeError());
        continue;
      }
      for (const Instr &I : Invoke->Instrs)
        if (I.Flow == FlowKind::Branch && I.HasTarget &&
            Prog.Functions.count(I.Target) &&
            !Result.LibraryStarts.count(I.Target)) {
          Result.UserEntry = I.Target;
          // The startup path tells narrow from wide: record the entry
          // spelling so the C emitter's main normalization fires.
          // mainCRTStartup/wmainCRTStartup disambiguate the same way.
          if (Wide || Name.find("wmain") != std::string::npos)
            Result.UserEntryName = "wmain";
          else
            Result.UserEntryName = "main";
          break;
        }
      if (Result.UserEntry)
        break;
    }
  }
  // The CRT reaches the user entry by passing argc, argv and envp to it in
  // ecx/edx/r8 and feeding its result to the exit path. `/OPT:ICF` folds
  // `invoke_main` into its caller, so the name route above can miss the user
  // entry entirely: the folded startup then swallows it as CRT code and the
  // tail heuristic lands on an unrelated user helper. The argument setup is
  // the shape that survives, so match it.
  if (!Result.UserEntry && Out != Lang::Rust && !Result.LibraryNames.empty()) {
    auto Entry = Prog.Functions.upper_bound(Pe->EntryPoint);
    if (Entry != Prog.Functions.begin()) {
      --Entry;
      std::queue<Va> Pending;
      std::set<Va> Seen;
      Pending.push(Entry->first);
      while (!Pending.empty() && !Result.UserEntry) {
        Va At = Pending.front();
        Pending.pop();
        if (!Seen.insert(At).second)
          continue;
        auto FOrErr = materialize(At);
        if (!FOrErr) {
          consumeError(FOrErr.takeError());
          continue;
        }
        const Function &F = *FOrErr;
        for (size_t Idx = 0; Idx != F.Instrs.size(); ++Idx) {
          const Instr &Call = F.Instrs[Idx];
          if (Call.Flow != FlowKind::Call || !Call.HasTarget ||
              !Prog.Functions.count(Call.Target) || Call.Target == At)
            continue;
          auto Callee = Prog.Functions.find(Call.Target);
          if (Callee->second.InstrRvas.size() <= 8 ||
              Result.LibraryStarts.count(Call.Target))
            continue;
          // ecx, edx and r8d are each assigned in the run of instructions
          // right before the call: the argc/argv/envp setup.
          unsigned ArgsSeen = 0;
          for (size_t Back = 1; Back <= 4 && Idx >= Back; ++Back) {
            std::string Text = Dis->format(F.Instrs[Idx - Back]);
            InstrParts Parts = splitInstr(Text);
            if (Parts.Opcode != "mov")
              continue;
            auto DestId = regId(Parts.Dest);
            if (!DestId)
              continue;
            if (*DestId == regId("ecx"))
              ArgsSeen |= 1;
            else if (*DestId == regId("edx"))
              ArgsSeen |= 2;
            else if (*DestId == regId("r8d"))
              ArgsSeen |= 4;
          }
          if (ArgsSeen != 7)
            continue;
          Result.UserEntry = Call.Target;
          break;
        }
        for (const Instr &I : F.Instrs)
          if (I.HasTarget && Prog.Functions.count(I.Target) &&
              (I.Flow == FlowKind::Call || I.Flow == FlowKind::Branch))
            Pending.push(I.Target);
      }
    }
  }
  // MinGW's CRT passes argc, argv, and envp to main from stored startup
  // values. This register setup is stronger evidence than the largest
  // reachable tail target, which can be an unrelated runtime helper.
  auto isMoveFrom = [&](const Instr &I, StringRef Dest, StringRef Source,
                        bool MemorySource) {
    std::string Text = Dis->format(I);
    StringRef Assembly = StringRef(Text).trim();
    size_t Separator = Assembly.find_first_of(" \t");
    if (Separator == StringRef::npos)
      return false;
    StringRef Opcode = Assembly.take_front(Separator).trim();
    StringRef Operands = Assembly.drop_front(Separator).trim();
    if (Opcode != "mov")
      return false;
    auto [ActualDest, ActualSource] = Operands.split(',');
    if (ActualDest.trim() != Dest)
      return false;
    ActualSource = ActualSource.trim();
    return MemorySource ? ActualSource.starts_with(Source)
                        : ActualSource == Source;
  };
  auto isMingwMainCall = [&](const std::vector<Instr> &Instrs,
                             size_t CallIndex) {
    if (CallIndex < 5)
      return false;
    return isMoveFrom(Instrs[CallIndex - 5], "rcx", "qword ptr [", true) &&
           isMoveFrom(Instrs[CallIndex - 4], "rdx", "qword ptr [", true) &&
           isMoveFrom(Instrs[CallIndex - 3], "eax", "dword ptr [", true) &&
           isMoveFrom(Instrs[CallIndex - 2], "r8", "rcx", false) &&
           isMoveFrom(Instrs[CallIndex - 1], "ecx", "eax", false);
  };

  // GCC's __main hook walks an indexed constructor table through an indirect
  // call. A one-time guard wrapper around that dispatcher is a runtime hook
  // too, not user code.
  auto isCtorTableDispatcher = [&](const Function &F) {
    bool HasIndirectCall = false;
    bool HasIndexedLoad = false;
    bool HasBackwardLoop = false;
    for (const Instr &I : F.Instrs) {
      HasIndirectCall |= I.Flow == FlowKind::Call && !I.HasTarget;
      if (I.Flow == FlowKind::CondBranch && I.HasTarget &&
          I.Target.Value <= I.Addr.Value)
        HasBackwardLoop = true;
      std::string Text = Dis->format(I);
      StringRef Assembly(Text);
      HasIndexedLoad |= Assembly.contains("qword ptr [") &&
                        Assembly.contains("*");
    }
    return HasIndirectCall && HasIndexedLoad && HasBackwardLoop;
  };
  auto callsCtorTableDispatcher = [&](Va Start) {
    std::queue<std::pair<Va, unsigned>> Work;
    std::set<Va> Seen;
    Work.push({Start, 0});
    while (!Work.empty()) {
      auto [At, Depth] = Work.front();
      Work.pop();
      if (!Seen.insert(At).second)
        continue;
      auto FOrErr = materialize(At);
      if (!FOrErr) {
        consumeError(FOrErr.takeError());
        continue;
      }
      if (isCtorTableDispatcher(*FOrErr))
        return true;
      if (Depth == 1)
        continue;
      for (const Instr &I : FOrErr->Instrs)
        if (I.Flow == FlowKind::Call && I.HasTarget &&
            Prog.Functions.count(I.Target))
          Work.push({I.Target, Depth + 1});
    }
    return false;
  };

  std::set<Va> MinGWRuntimeHooks;
  auto recordMinGWRuntimeHook = [&] {
    auto MainOrErr = materialize(*Result.UserEntry);
    if (!MainOrErr) {
      consumeError(MainOrErr.takeError());
      return;
    }
    for (const Instr &I : MainOrErr->Instrs) {
      if (I.Flow != FlowKind::Call || !I.HasTarget ||
          !Prog.Functions.count(I.Target))
        continue;
      if (callsCtorTableDispatcher(I.Target)) {
        MinGWRuntimeHooks.insert(I.Target);
        break;
      }
    }
  };

  if (!Result.UserEntry) {
    auto PeEntry = Prog.Functions.upper_bound(Pe->EntryPoint);
    if (PeEntry != Prog.Functions.begin()) {
      --PeEntry;
      std::queue<std::pair<Va, unsigned>> Pending;
      std::set<Va> Seen;
      // (size, user entry, the function handing it to lang_start).
      std::optional<std::tuple<size_t, Va, Va>> PointerEntry;
      std::optional<std::tuple<unsigned, size_t, Va>> TailEntry;
      Pending.push({PeEntry->first, 0});
      while (!Pending.empty()) {
        auto [At, Depth] = Pending.front();
        Pending.pop();
        if (!Seen.insert(At).second || Depth > 6)
          continue;
        auto FunctionOrErr = materialize(At);
        if (!FunctionOrErr) {
          consumeError(FunctionOrErr.takeError());
          continue;
        }
        std::optional<Va> PendingCodePointer;

        for (size_t InstrIndex = 0;
             InstrIndex < FunctionOrErr->Instrs.size(); ++InstrIndex) {
          const Instr &I = FunctionOrErr->Instrs[InstrIndex];
          if (Out != Lang::Rust && I.Flow == FlowKind::Call && I.HasTarget &&
              Prog.Functions.count(I.Target) &&
              !Result.LibraryStarts.count(I.Target) &&
              isMingwMainCall(FunctionOrErr->Instrs, InstrIndex)) {
            Result.UserEntry = I.Target;
            break;
          }
          if (I.HasMemTarget && Prog.Functions.count(I.MemTarget))
            PendingCodePointer = I.MemTarget;
          if (!I.HasTarget || !Prog.Functions.count(I.Target))
            continue;
          if (Out == Lang::Rust && I.Flow == FlowKind::Call &&
              PendingCodePointer &&
              !Result.LibraryStarts.count(*PendingCodePointer)) {
            size_t Size =
                Prog.Functions.find(*PendingCodePointer)->second.InstrRvas.size();
            if (!PointerEntry || Size > std::get<0>(*PointerEntry))
              PointerEntry = {Size, *PendingCodePointer, At};
            PendingCodePointer.reset();
          }
          if (I.Flow == FlowKind::Branch && I.Target != At &&
              !Result.LibraryStarts.count(I.Target)) {
            auto Candidate = Prog.Functions.find(I.Target);
            if (Candidate != Prog.Functions.end() &&
                Candidate->second.InstrRvas.size() > 2 &&
                (!TailEntry || Depth > std::get<0>(*TailEntry) ||
                 (Depth == std::get<0>(*TailEntry) &&
                  Candidate->second.InstrRvas.size() >
                      std::get<1>(*TailEntry))))
              TailEntry =
                  {Depth, Candidate->second.InstrRvas.size(), I.Target};
            if (Depth < 6)
              Pending.push({I.Target, Depth + 1});
          }
          if (I.Flow == FlowKind::Call)
            Pending.push({I.Target, Depth + 1});
        }
      }
      if (Out == Lang::Rust && PointerEntry) {
        Result.UserEntry = std::get<1>(*PointerEntry);
        Result.HostEntry = std::get<2>(*PointerEntry);
      } else if (!Result.UserEntry && TailEntry) {
        Result.UserEntry = std::get<2>(*TailEntry);
      }
    }
  }
  if (Out != Lang::Rust && Result.UserEntry)
    recordMinGWRuntimeHook();


  auto Entry = Prog.Functions.upper_bound(Pe->EntryPoint);
  if (Entry != Prog.Functions.begin()) {
    --Entry;
    std::queue<Va> Pending;
    Pending.push(Entry->first);
    while (!Pending.empty()) {
      Va At = Pending.front();
      Pending.pop();
      if ((Result.UserEntry && At == *Result.UserEntry) ||
          !Result.Startup.insert(At).second)
        continue;
      auto FOrErr = materialize(At);
      if (!FOrErr) {
        consumeError(FOrErr.takeError());
        continue;
      }
      for (const Instr &I : FOrErr->Instrs)
        if (I.HasTarget && Prog.Functions.count(I.Target) &&
            (I.Flow == FlowKind::Call || I.Flow == FlowKind::Branch) &&
            (!Result.UserEntry || I.Target != *Result.UserEntry))
          Pending.push(I.Target);
    }
  }

  if (!Result.UserEntry)
    return Result;

  // Compiler-runtime memory helpers: the CRT ships them (libvcruntime's
  // memset.obj defines memset_repstos), so a recompile that also emits the
  // lifted body collides with the runtime library at link time. User code
  // reaches them through conditional branches into the helper (clang's
  // inlined memset pattern), which the call guard below does not cover, so
  // they are filtered by name at pop time and stay library-classified.
  auto isRuntimeProvidedName = [](StringRef Name) {
    return Name == "memset_repstos" || Name == "memset_repstos_amd";
  };
  auto isRuntimeProvided = [&](Va Start) {
    if (isRuntimeProvidedName(functionName(Start, Prog.Functions.at(Start))))
      return true;
    auto Lib = Result.LibraryNames.find(Start);
    return Lib != Result.LibraryNames.end() &&
           isRuntimeProvidedName(Lib->second);
  };

  // Rust output links only the C runtime, by plain C name: a matched Rust
  // std/core/alloc function has no stable symbol in the recompiled crate
  // (its hash differs per build), and a C++ runtime template has no C
  // name, so user code reaching one needs its lifted body.
  auto linksAsLibrary = [&](Va Start) {
    if (!Result.LibraryStarts.count(Start))
      return false;
    if (Out != Lang::Rust)
      return true;
    auto Archive = Result.LibraryArchives.find(Start);
    if (Archive == Result.LibraryArchives.end())
      return true;
    auto Name = Result.LibraryNames.find(Start);
    if (Name == Result.LibraryNames.end() || Name->second.empty() ||
        !all_of(Name->second, [](char Ch) { return isAlnum(Ch) || Ch == '_'; }))
      return false;
    StringRef File = sys::path::filename(Archive->second);
    for (StringRef Prefix : {"libucrt", "libvcruntime", "libcmt", "msvcrt",
                             "ucrt", "vcruntime"})
      if (File.starts_with_insensitive(Prefix))
        return true;
    return false;
  };

  // Rust output: a function's catch and cleanup funclets are lifted into it,
  // so whatever they call needs a definition too. The EH tables are the
  // only reference to them.
  std::map<Va, std::vector<Va>> Funclets;
  if (Out == Lang::Rust)
    for (const FunctionEH &EH : decodeEHTables(*Pe)) {
      std::vector<Va> &List = Funclets[EH.Function];
      for (const EHHandler &H : EH.Handlers)
        List.push_back(H.Address);
      for (const EHCleanup &C : EH.Cleanups)
        List.push_back(C.Address);
    }

  std::queue<Va> UserPending;
  UserPending.push(*Result.UserEntry);
  if (Result.HostEntry)
    UserPending.push(*Result.HostEntry);
  // Prebuild O(1) membership tables so the user-reachability BFS avoids tens
  // of millions of std::map lookups per binary.
  DenseSet<uint64_t> KnownFns;
  KnownFns.reserve(Prog.Functions.size());
  for (const auto &[Start, Rec] : Prog.Functions)
    KnownFns.insert(Start.Value);
  DenseSet<uint64_t> LibLinkSet;
  LibLinkSet.reserve(Result.LibraryStarts.size());
  for (Va Start : Result.LibraryStarts)
    if (linksAsLibrary(Start))
      LibLinkSet.insert(Start.Value);
  const bool IsMinGwGcc = Compiler.Producer == revenant::Compiler::MinGwGcc;

  // Data the user code references names functions through relocated
  // pointer slots, with plain words between them (a vtable's size and
  // align, zlib's `configuration_table` of four u16 then a function). Walk
  // each referenced object's slots; Rust output also follows the objects
  // they point to (fmt argument tables, statics), a few levels deep.
  std::vector<std::pair<Va, unsigned>> DataPending;
  DenseSet<uint64_t> DataSeen;
  auto walkData = [&](Va Start, unsigned Depth) {
    if (!DataSeen.insert(Start.Value).second)
      return;
    const std::vector<Va> &Slots = Pe->Img->PointerSlots;
    auto It = std::lower_bound(Slots.begin(), Slots.end(), Start);
    unsigned Gap = 0;
    for (unsigned K = 0; K < 64 && Gap <= 3; ++K) {
      Va Slot = Start + 8 * K;
      while (It != Slots.end() && *It < Slot)
        ++It;
      if (It == Slots.end() || *It != Slot) {
        ++Gap;
        continue;
      }
      Gap = 0;
      ++It;
      auto Target = Pe->Img->readU64(Slot);
      if (!Target)
        continue;
      Va To(*Target);
      if (KnownFns.contains(To.Value)) {
        if (!LibLinkSet.contains(To.Value))
          UserPending.push(To);
      } else if (Out == Lang::Rust && Depth < 3) {
        DataPending.push_back({To, Depth + 1});
      }
    }
  };
  auto scanFunction = [&](Va At, const Function &Fn,
                          SmallVectorImpl<Va> &OutFns,
                          SmallVectorImpl<Va> &OutData) {
    const std::vector<Va> &Slots = Pe->Img->PointerSlots;
    for (const Instr &I : Fn.Instrs) {
      if (I.HasTarget && KnownFns.contains(I.Target.Value)) {
        if (LibLinkSet.contains(I.Target.Value) &&
            (I.Flow == FlowKind::Call || !IsMinGwGcc))
          continue;
        OutFns.push_back(I.Target);
      }
      if (I.HasMemTarget && KnownFns.contains(I.MemTarget.Value) &&
          !LibLinkSet.contains(I.MemTarget.Value))
        OutFns.push_back(I.MemTarget);
      if ((I.Flow == FlowKind::None || I.Flow == FlowKind::Call ||
           I.Flow == FlowKind::CondBranch) &&
          I.nextVa() != At && KnownFns.contains(I.nextVa().Value) &&
          !LibLinkSet.contains(I.nextVa().Value))
        OutFns.push_back(I.nextVa());
      if (I.HasMemTarget && !KnownFns.contains(I.MemTarget.Value)) {
        auto It = std::lower_bound(Slots.begin(), Slots.end(), I.MemTarget);
        for (Va Expect = I.MemTarget; It != Slots.end() && *It == Expect;
             ++It, Expect = Expect + 8) {
          auto Target = Pe->Img->readU64(*It);
          if (Target && KnownFns.contains(*Target) &&
              !LibLinkSet.contains(*Target))
            OutFns.push_back(Va(*Target));
        }
        OutData.push_back(I.MemTarget);
      }
      for (unsigned OpIdx = 0; OpIdx < I.Inst.getNumOperands(); ++OpIdx) {
        const MCOperand &Operand = I.Inst.getOperand(OpIdx);
        if (!Operand.isImm() || Operand.getImm() < 0)
          continue;
        Va Target(static_cast<uint64_t>(Operand.getImm()));
        if (KnownFns.contains(Target.Value) &&
            !LibLinkSet.contains(Target.Value))
          OutFns.push_back(Target);
      }
    }
  };
  const unsigned BfsThreads = std::min<unsigned>(
      std::max(1u, std::thread::hardware_concurrency()), 20u);
  // Persistent BFS worker pool: keeps one Disasm per worker across all waves
  // instead of spawning thousands of OS threads and LLVM disassemblers.
  struct BatchOut {
    SmallVector<Va, 6> Fns;
    SmallVector<Va, 2> Data;
  };
  struct BfsPool {
    const Program &Prog;
    const Image &Img;
    std::function<void(Va, const Function &, SmallVectorImpl<Va> &,
                       SmallVectorImpl<Va> &)>
        Scan;
    std::vector<std::thread> Workers;
    std::mutex Mu;
    std::condition_variable CvStart, CvDone;
    const std::vector<Va> *CurBatch = nullptr;
    std::vector<BatchOut> *CurOuts = nullptr;
    std::atomic<size_t> Next{0};
    unsigned Epoch = 0;
    unsigned Active = 0;
    bool Stop = false;

    BfsPool(const Program &P, const Image &I, unsigned N,
            std::function<void(Va, const Function &, SmallVectorImpl<Va> &,
                               SmallVectorImpl<Va> &)>
                Fn)
        : Prog(P), Img(I), Scan(std::move(Fn)) {
      Workers.reserve(N);
      for (unsigned W = 0; W < N; ++W) {
        Workers.emplace_back([this] {
          auto LocalDis = Disasm::create(Img);
          if (!LocalDis) {
            consumeError(LocalDis.takeError());
            return;
          }
          unsigned SeenEpoch = 0;
          for (;;) {
            {
              std::unique_lock<std::mutex> Lk(Mu);
              CvStart.wait(Lk, [&] { return Stop || Epoch != SeenEpoch; });
              if (Stop)
                return;
              SeenEpoch = Epoch;
            }
            const auto &Batch = *CurBatch;
            auto &Outs = *CurOuts;
            for (;;) {
              size_t Lo = Next.fetch_add(16, std::memory_order_relaxed);
              if (Lo >= Batch.size())
                break;
              size_t Hi = std::min(Batch.size(), Lo + 16);
              for (size_t I = Lo; I < Hi; ++I) {
                Va At = Batch[I];
                auto FIt = Prog.Functions.find(At);
                if (FIt == Prog.Functions.end())
                  continue;
                Function FnObj =
                    revenant::materialize(Prog, FIt->second, *LocalDis);
                Scan(At, FnObj, Outs[I].Fns, Outs[I].Data);
              }
            }
            {
              std::lock_guard<std::mutex> Lk(Mu);
              if (--Active == 0)
                CvDone.notify_one();
            }
          }
        });
      }
    }
    ~BfsPool() {
      {
        std::lock_guard<std::mutex> Lk(Mu);
        Stop = true;
      }
      CvStart.notify_all();
      for (std::thread &W : Workers)
        W.join();
    }
    void run(const std::vector<Va> &Batch, std::vector<BatchOut> &Outs) {
      {
        std::lock_guard<std::mutex> Lk(Mu);
        CurBatch = &Batch;
        CurOuts = &Outs;
        Next.store(0, std::memory_order_relaxed);
        Active = static_cast<unsigned>(Workers.size());
        ++Epoch;
      }
      CvStart.notify_all();
      std::unique_lock<std::mutex> Lk(Mu);
      CvDone.wait(Lk, [&] { return Active == 0; });
    }
  };
  std::unique_ptr<BfsPool> Pool;
  while (!UserPending.empty() || !DataPending.empty()) {
    if (UserPending.empty()) {
      auto [Start, Depth] = DataPending.back();
      DataPending.pop_back();
      walkData(Start, Depth);
      continue;
    }
    std::vector<Va> Batch;
    while (!UserPending.empty()) {
      Va At = UserPending.front();
      UserPending.pop();
      if (MinGWRuntimeHooks.count(At))
        continue;
      if (isRuntimeProvided(At)) {
        Result.LibraryStarts.insert(At);
        Result.LibraryNames.emplace(At,
                                    functionName(At, Prog.Functions.at(At)).str());
        continue;
      }
      if (!Result.UserReachable.insert(At).second)
        continue;
      Batch.push_back(At);
    }
    if (Batch.empty())
      continue;
    for (Va At : Batch)
      if (auto It = Funclets.find(At); It != Funclets.end())
        for (Va Funclet : It->second)
          if (KnownFns.contains(Funclet.Value))
            UserPending.push(Funclet);
    if (BfsThreads > 1 && Batch.size() >= 64 && Pe && Pe->Img) {
      if (!Pool)
        Pool = std::make_unique<BfsPool>(Prog, *Pe->Img, BfsThreads, scanFunction);
      std::vector<BatchOut> Outs(Batch.size());
      Pool->run(Batch, Outs);
      for (BatchOut &O : Outs) {
        for (Va F : O.Fns)
          UserPending.push(F);
        for (Va D : O.Data)
          DataPending.push_back({D, 0});
      }
    } else {
      SmallVector<Va, 16> NextFns;
      SmallVector<Va, 8> NextData;
      for (Va At : Batch) {
        auto FOrErr = materialize(At);
        if (!FOrErr) {
          consumeError(FOrErr.takeError());
          continue;
        }
        NextFns.clear();
        NextData.clear();
        scanFunction(At, *FOrErr, NextFns, NextData);
        for (Va F : NextFns)
          UserPending.push(F);
        for (Va D : NextData)
          DataPending.push_back({D, 0});
      }
    }
  }
  return Result;
}

Expected<Function> Session::materialize(Va Start) const {
  auto It = Prog.Functions.find(Start);
  if (It == Prog.Functions.end())
    return createStringError(
        formatv("{0} is not a function start", format_hex(Start.Value, 0))
            .str()
            .c_str());
  return Dis ? revenant::materialize(Prog, It->second, *Dis)
             : revenant::materialize(Prog, It->second);
}

Expected<std::string> Session::disasmFunction(Va Start) const {
  auto FOrErr = materialize(Start);
  if (!FOrErr)
    return FOrErr.takeError();
  return formatAsm(*FOrErr);
}

std::string Session::formatAsm(const Function &F) const {
  std::string Out;
  raw_string_ostream OS(Out);
  for (const Instr &I : F.Instrs) {
    ArrayRef<uint8_t> Bytes = Pe->Img->dataAt(I.Addr, I.Size);
    std::string Hex;
    for (uint8_t B : Bytes)
      Hex += formatv("{0:x-2}", B).str() + " ";
    OS << format_hex(I.Addr.Value, 0) << ": " << left_justify(Hex, 32)
       << Dis->format(I, Prog.Resolver) << "\n";
  }
  return Out;
}

std::vector<std::pair<uint32_t, Va>> Session::firstVaPerLine(
    const std::vector<std::pair<uint32_t, std::vector<Va>>> &In) {
  std::vector<std::pair<uint32_t, Va>> Out;
  Out.reserve(In.size());
  for (auto &[Line, Vas] : In)
    if (!Vas.empty())
      Out.push_back({Line, *std::min_element(Vas.begin(), Vas.end())});
  return Out;
}

} // namespace revenant
