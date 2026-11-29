//==- revenant/Analysis/LibMatch.h - Static library matches ---*- C++ -*-==//
//
// Database records and runtime matching for known static-library functions.
//
//===----------------------------------------------------------------------===//

#ifndef REVENANT_ANALYSIS_LIBMATCH_H
#define REVENANT_ANALYSIS_LIBMATCH_H

#include "revenant/Core/Va.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"

namespace revenant {

struct Program;
struct Signature;
struct Signatures;

struct LibraryParam {
  std::string Name;
  std::string Type;
  uint32_t Bits = 0;
  bool Float = false;
};
struct LibraryPrototype {
  std::string ReturnType;
  uint32_t ReturnBits = 0;
  bool ReturnFloat = false;
  bool ReturnVoid = false;
  bool VarArgs = false;
  std::vector<LibraryParam> Params;
};

/// Corrects a Win64 slot hint by what the C type spelling proves: a
/// pointer, reference, array or function takes a 64-bit integer slot, an
/// enum a 32-bit integer, a class/struct/union by value a 64-bit integer
/// slot. Other spellings (typedefs, builtins) keep the recorded hint.
void normalizeLibrarySlot(llvm::StringRef Type, uint32_t &Bits, bool &Float);

struct LibraryFunction {
  std::string Name;
  std::string MangledName;
  std::string Archive;
  std::string Member;
  uint64_t Size = 0;
  /// Original function bytes. Relocation fields listed below are zeroed when
  /// matching, so database records can be inspected without losing contents.
  std::vector<uint8_t> Bytes;
  std::vector<uint32_t> MaskedRelocations;
  std::vector<std::string> Callees;
  std::optional<LibraryPrototype> Prototype;
};

struct LibraryDatabase {
  std::vector<LibraryFunction> Functions;

  static llvm::Expected<LibraryDatabase> load(llvm::StringRef Path);
  llvm::Error save(llvm::StringRef Path) const;
};

/// Load `Path` once per process and reuse the immutable database; later
/// calls return the cached instance. Thread-safe.
llvm::Expected<std::shared_ptr<const LibraryDatabase>>
loadLibraryDatabaseCached(llvm::StringRef Path);

struct LibraryMatch {
  Va Start;
  uint32_t FunctionIndex = 0;
};

/// Match exact function bytes after masking relocation fields recorded from
/// the source archive. Only one-chunk functions with matching sizes are
/// considered.
std::vector<LibraryMatch> matchLibraryFunctions(const Program &P,
                                                 const LibraryDatabase &DB);

/// Extend byte matches with name-plus-callee evidence: an unmatched function
/// whose program name equals a database record's name is matched when every
/// direct call target is already matched (or an import) and at least one
/// callee agrees with the record's callees. Iterates to a fixpoint so
/// wrappers around wrappers resolve in layers. Conservative: never matches
/// without both a name hit and a non-empty callee agreement.
void extendLibraryMatchesByCalleeEvidence(const Program &P,
                                           const LibraryDatabase &DB,
                                           std::vector<LibraryMatch> &Matches);

/// The one database record each matched function is: its only candidate,
/// candidates that all share a name, or the one whose callees agree best
/// with what the function calls (a lone `jmp`'s target counts), ties going
/// to the single plain C name. Functions left ambiguous are absent.
std::map<Va, uint32_t> chooseLibraryMatches(const Program &P,
                                            llvm::ArrayRef<LibraryMatch> Matches,
                                            const LibraryDatabase &DB);

/// Attach matched names and prototypes to the existing program and inferred
/// signatures. Ambiguous byte matches are omitted unless callee evidence picks
/// one database record.
void applyLibraryMatches(Program &P, Signatures &Sigs,
                         llvm::ArrayRef<LibraryMatch> Matches,
                         const LibraryDatabase &DB);

} // namespace revenant

#endif // REVENANT_ANALYSIS_LIBMATCH_H
