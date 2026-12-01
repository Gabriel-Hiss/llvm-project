//===- SourceVectors.h - vector values as wide integers in source -*- C++ -*-===//
//
// The scalarizer leaves vector values only where lanes meet whole values:
// insertelement chains that rebuild a vector, extractelement of a vector
// bitcast from an integer, vector loads and stores. The C/C++ emitters spell
// a vector as the integer of the same width, so these become integer shifts
// and masks on that integer.
//
//===----------------------------------------------------------------------===//
#ifndef REVENANT_LIB_CAPI_SOURCEVECTORS_H
#define REVENANT_LIB_CAPI_SOURCEVECTORS_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringSet.h"
#include <cstdint>

namespace llvm {
class Function;
class Module;
} // namespace llvm

namespace revenant {

/// Rewrites every fixed-vector value of `F` whose lanes are integers or
/// floats into the integer of the same bit width (lane 0 in the low bits):
/// insertelement, extractelement, shufflevector, bitcast, select, phi, load
/// and store. Vector values a call passes or returns stay vectors.
void lowerVectorsToIntegers(llvm::Function &F);

/// Rewrites every arithmetic constant expression operand of `F` (binary
/// operators, compares, selects over constants) into an instruction at its
/// use, simplified where it folds (`xor x, x` from a lifted `xor ecx, ecx`
/// over a register that held an address). The C/C++ emitters spell only
/// address and cast constant expressions; anything else would print its
/// first operand alone.
void expandConstantExpressions(llvm::Function &F);

/// A call through a constant expression (`call i64 inttoptr (i64 C to
/// ptr)(...)`, an unresolved image pointer) calls an instruction computing
/// it instead: the rustc fork spells an indirect callee as a value.
void materializeConstantCallees(llvm::Function &F);

/// Splits each store of an integer wider than 128 bits (a lifted ymm/zmm
/// value) into 64-bit stores: the emitters spell integers up to 128 bits.
void splitWideStores(llvm::Function &F);

/// Rewrites each read of 64 bits or less out of an integer wider than 128
/// bits (`trunc (lshr X, 64k)`) to the piece of X it reads, and each
/// equality compare of such integers to the compares of their pieces, built
/// from X's own pieces: the emitters spell integers up to 128 bits.
void narrowWideReads(llvm::Function &F);

/// `llvm.x86.sse42.pcmp[ei]strm128` with a constant control byte, spelled
/// element by element: the emitters have no instruction for it. Runs while
/// values are still vectors.
void expandStringCompares(llvm::Function &F);

/// Rust output: each `llvm.x86.*` call the emitter defines (AES-NI, CLMUL,
/// SHA, rcpps, crc32, xgetbv, `int N`) and the `cpuid` inline asm become
/// calls to `revenant.x86.<name>` taking and returning vectors as i128; the
/// 256-bit AES/CLMUL/rcp forms become one call per 128-bit lane. The rustc
/// fork defines each helper over the matching `core::arch` intrinsic or
/// instruction, so the recompiled program executes the original
/// instruction. Runs while values are still vectors.
void lowerX86Intrinsics(llvm::Function &F);

/// `llvm.experimental.memset.pattern` (a lifted `rep stosw/stosd/stosq` of
/// a value whose bytes differ) becomes its store loop: neither emitter
/// spells the intrinsic.
void expandMemSetPatterns(llvm::Function &F);

/// Unoptimized functions split their frame into one alloca per slot
/// (`stack_<offset>`), inferring each escaped object's extent. When any
/// slot's address escapes, the source rejoins them into one object with
/// the binary's layout, since the code that address reaches may cross
/// into the neighbouring slots.
void mergeEscapedFrameSlots(llvm::Function &F);

/// Expands bit and arithmetic intrinsics the C/C++ emitters have no
/// spelling for into plain IR: bswap, ctpop, ctlz, cttz, fshl, fshr, abs,
/// minnum/maxnum. A call to one would otherwise print as a call to its
/// sanitized name, which nothing defines.
void expandIntrinsicsForSource(llvm::Function &F);

/// Expands `llvm.[su](add|sub|mul).with.overflow` whose results are only
/// read through `extractvalue` into the wrapping operation and a computed
/// overflow bit. A pair merged by a phi or select is split into one merge
/// per field first. Runs before the storage pipeline, which would otherwise
/// store the `{ iN, i1 }` pair in a local no emitter can spell.
void expandOverflowIntrinsics(llvm::Function &F);

/// Rust output: rewrites each defined function returning an integer pair
/// (`{ iN, iM }`, the rax:rdx return) to return one i128 with the first
/// field in the low half, and its direct calls to read the fields back.
/// The rustc fork has no aggregate values; i128 it spells natively. A
/// declaration returning a pair (a C routine linked by name) returns its
/// first field, rax: `extern "C"` would return the i128 in xmm0.
void packPairReturns(llvm::Module &M,
                     const llvm::StringSet<> *PairDefNames = nullptr);

/// The lifted code reads its thread-local data as the original image did:
/// `TEB.ThreadLocalStoragePointer[_tls_index]` (gs:[0x58], or gs:[0x30]
/// then +0x58). The recompiled program's own TLS block has another layout
/// and the image's `_tls_index` is never assigned, so each such read
/// becomes the address of one thread-local copy of the image's TLS
/// template (`rv_tls`). The MSVC thread-safe static guard reads its epoch
/// there, and Rust std its panic count. `Words` makes the copy an i64
/// array, the word blob the Rust emitter prints as a `thread_local!`.
void emulateImageTls(llvm::Module &M, llvm::ArrayRef<uint8_t> Template,
                     bool Words = false);

} // namespace revenant

#endif
