; RUN: %revenant-opt -passes='function(revenant-lift-normalize),verify' -S %s | %FileCheck %s
; `lea rdx, [rsp + 0x28]` into a 16-byte-aligned frame slot: InstCombine
; knows the slot's low bits are zero and writes the add as `or disjoint`.
; It is still the slot plus 8, an address, not an integer made a pointer.
; Reduced from opendevin-o0.
target datalayout = "e-p:64:64-i64:64-n8:16:32:64"
target triple = "x86_64-pc-windows-msvc"

declare void @use(ptr, ptr)

; CHECK-LABEL: define void @aligned_slot(
; CHECK: %address = getelementptr i8, ptr %slot, i64 8
; CHECK-NOT: inttoptr
define void @aligned_slot() {
entry:
  %slot = alloca [32 x i8], align 16
  %bits = ptrtoint ptr %slot to i64
  %plus = or disjoint i64 %bits, 8
  %p = inttoptr i64 %plus to ptr
  call void @use(ptr %slot, ptr %p)
  ret void
}

; A tag in the low bits of a shifted integer (`io::Error`'s `ptr << 2 | 1`)
; has no pointer side and stays the integer it is.
; CHECK-LABEL: define void @tagged(
; CHECK: %tag = or disjoint i64 %shifted, 1
; CHECK-NEXT: %p = inttoptr i64 %tag to ptr
define void @tagged(i64 %x) {
entry:
  %shifted = shl i64 %x, 2
  %tag = or disjoint i64 %shifted, 1
  %p = inttoptr i64 %tag to ptr
  call void @use(ptr %p, ptr %p)
  ret void
}
