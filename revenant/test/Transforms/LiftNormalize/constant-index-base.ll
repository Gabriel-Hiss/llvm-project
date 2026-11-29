; RUN: %revenant-opt -passes='function(revenant-lift-normalize),verify' -S %s | %FileCheck %s
; `[rax + rcx]` where rax is an -O0 array index that computes to 0
; (`mov eax, 8; imul rax, rax, 0`) and rcx the loaded pointer. Choosing the
; index as the base made the access `gep null, rcx`: instcombine proved the
; load undefined and SQLite's `walIndexHdr` lost everything after its first
; call. Reduced from opendevin-o0.
target datalayout = "e-p:64:64-i64:64-n8:16:32:64"
target triple = "x86_64-pc-windows-msvc"

; CHECK-LABEL: define i64 @wal_index_hdr(
; CHECK: %base.ptr = inttoptr i64 %sc to ptr
; CHECK-NEXT: %address = getelementptr i8, ptr %base.ptr, i64 %idx
define i64 @wal_index_hdr(ptr %obj) {
entry:
  %s = sext i64 8 to i128
  %m = mul i128 %s, 0
  %idx = trunc i128 %m to i64
  %f = getelementptr i8, ptr %obj, i64 48
  %v = load i64, ptr %f
  %sc = mul i64 %v, 1
  %a = add i64 %idx, %sc
  %p = inttoptr i64 %a to ptr
  %r = load i64, ptr %p
  ret i64 %r
}
