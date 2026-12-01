//===- ImageModel.h - one array for the image's data in source ---*- C++ -*-===//
//
// The lifter gives every function its own copy of each global it touches,
// one per referenced address and up to 4 KiB long, so copies overlap and
// never share stores, and pointers stored in the image stay preferred-base
// integers. Recompiled source needs the original layout instead: one array
// holding the mapped image, every image global an address inside it, and
// every relocated pointer a real pointer again.
//
//===----------------------------------------------------------------------===//
#ifndef REVENANT_LIB_CAPI_IMAGEMODEL_H
#define REVENANT_LIB_CAPI_IMAGEMODEL_H

#include "revenant/Core/Program.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"

#include <cstdint>
#include <string>
#include <vector>

namespace llvm {
class Module;
} // namespace llvm

namespace revenant {

/// Name of the array `buildImageModel` creates.
inline constexpr const char *ImageArrayName = "rv_image";

/// Rewrites the source-stage module onto one `[N x i64]` global, `rv_image`,
/// that holds the image from its base: non-executable sections byte for
/// byte, data inside executable sections (`Image::InlineData`), zeros for
/// code and headers. Inside it:
///   - each `.reloc` DIR64 slot holds the `ptrtoint` of what it points at:
///     the module's function at that entry, else the address inside
///     `rv_image`;
///   - each IAT slot of an import the module declares holds that import.
/// Every global with a VA inside the image becomes an internal alias of the
/// address inside `rv_image` (one alias per VA, named by
/// `lift::globalNameFor`; the per-function `.N` copies fold into it), and a
/// global standing for a function entry becomes that function. An i64
/// constant operand equal to a relocated pointer value or inside a
/// non-executable section is the same pointer folded by cleanup, and
/// becomes the `ptrtoint` of that address too.
/// Every call to `_CxxThrowException` with a ThrowInfo inside the image is
/// preceded by stores that rebase the ThrowInfo's image-relative fields
/// (destructor, catchable types, type descriptors, copy constructors) onto
/// the recompiled image (`__ImageBase`), since the runtime resolves them
/// against the module that holds the ThrowInfo.
/// Raw `rv_image` word initializer exported directly to the rustc dump writer
/// so huge PE images do not materialize millions of LLVM `ConstantInt` nodes
/// inside a `ConstantArray` only to serialize and immediately destroy them.
struct ImageBlobWords {
  struct RelocWord {
    size_t Index = 0;
    std::string Symbol;
    int64_t Offset = 0;
  };
  std::vector<uint64_t> Raw;
  std::vector<RelocWord> Relocs;
};

/// Precomputed whole-program tables shared across shards in `buildImageModel`
/// so each shard does not rescan all `Program::Functions` or `Img.PointerSlots`.
struct SharedImageModelData {
  llvm::StringMap<llvm::SmallVector<uint64_t, 1>> DefNameToVas;
  llvm::DenseSet<uint64_t> RelocValues;
};

SharedImageModelData buildSharedImageModelData(const Program &P);

void buildImageModel(
    llvm::Module &M, const Program &P, bool EmitBlobInit = true,
    const llvm::DenseMap<uint64_t, std::string> *ExternalFns = nullptr,
    ImageBlobWords *OutWords = nullptr,
    const SharedImageModelData *Shared = nullptr);

/// One image-relative (RVA) field of an MSVC ThrowInfo graph.
struct RvaField {
  uint64_t Field;  ///< VA of the 32-bit field.
  uint64_t Target; ///< VA it names.
  bool Code;       ///< The target is a function entry (dtor, copy ctor).
};

/// Decodes the x64 ThrowInfo at `VA` (ThrowInfo -> CatchableTypeArray ->
/// CatchableType -> TypeDescriptor) and lists its nonzero RVA fields.
/// Empty when the bytes are not a well-formed ThrowInfo.
std::vector<RvaField> decodeThrowInfo(const Image &Img, uint64_t VA);

} // namespace revenant

#endif
