; RUN: %revenant-opt -passes='function(revenant-lift-normalize),verify' -S %s | %FileCheck %s
; An unoptimized frame whose address escapes splits into objects. The lifter
; computes `rsp + k` for every access, so a field the function writes before
; handing out the object's address has an address computation of its own
; that nothing reads. That is not an escape: the field stays in the object
; the callee receives (an iterator's two words here), not in a slot of its
; own that looks write-only.
target datalayout = "e-p:64:64-i64:64-n8:16:32:64"

declare i64 @next(i64)

; CHECK-LABEL: define i64 @iterate(
; CHECK: %stack_0 = alloca
; CHECK-NOT: %stack_8
; CHECK: store volatile i64 %begin, ptr %stack_0
; CHECK: %[[HI:.*]] = getelementptr i64, ptr %stack_0, i64 1
; CHECK: store volatile i64 %end, ptr %[[HI]]
; CHECK: ret i64
define i64 @iterate(i64 %begin, i64 %end) "revenant.o0" {
  %frame = alloca [32 x i8], align 1
  store i64 %begin, ptr %frame, align 1
  %hi = getelementptr inbounds i8, ptr %frame, i64 8
  %dead = ptrtoint ptr %hi to i64
  store i64 %end, ptr %hi, align 1
  %arg = ptrtoint ptr %frame to i64
  %r = call i64 @next(i64 %arg)
  ret i64 %r
}

; The frame pointer (`lea rbp, [rsp + 0x80]`) lands inside the last field of
; an object the function fills and hands out, a closure state copied by
; value. Every rbp-relative access is already a frame GEP, so nothing reads
; the register slot after the store: the field stays in the object. Split
; off as a slot of its own, it was write-only, and the callee read zero
; (backupD's `extend_trusted` lost its buffer pointer).
declare void @consume(i64)

; CHECK-LABEL: define void @closure(
; CHECK: %stack_0 = alloca [64 x i8]
; CHECK-NOT: %stack_32
; CHECK: %[[LAST:.*]] = getelementptr i128, ptr %stack_0, i64 2
; CHECK: store volatile i128 %y, ptr %[[LAST]]
; CHECK: call void @consume(
define void @closure(i64 %a, i128 %x, i128 %y) "revenant.o0" {
  %rbp = alloca i64, align 8
  %frame = alloca [64 x i8], align 1
  %caller = load i64, ptr %rbp, align 8
  %fp = getelementptr inbounds i8, ptr %frame, i64 40
  %fpi = ptrtoint ptr %fp to i64
  store i64 %fpi, ptr %rbp, align 8
  store i64 %a, ptr %frame, align 1
  %f1 = getelementptr inbounds i8, ptr %frame, i64 8
  store i64 3, ptr %f1, align 1
  %f2 = getelementptr inbounds i8, ptr %frame, i64 16
  store i128 %x, ptr %f2, align 1
  %f3 = getelementptr inbounds i8, ptr %frame, i64 32
  store i128 %y, ptr %f3, align 1
  %arg = ptrtoint ptr %frame to i64
  call void @consume(i64 %arg)
  store i64 %caller, ptr %rbp, align 8
  ret void
}

; A fixed-size copy into the escaped address fills that many bytes, here
; through the import thunk (`jmp [__imp_memcpy]`) before its own cleanup,
; its arguments still in register slots. Cut at the next field read, the
; 88-byte copy overran an 8-byte slot (backupD's B-tree `SplitResult`, whose
; node `ascend` then read as null).
declare i64 @memcpy(i64, i64, i64)
declare void @ascend(i64, i64)

; CHECK-LABEL: define void @split(
; CHECK: %stack_0 = alloca [96 x i8]
; CHECK-NOT: %stack_8 =
; CHECK: %stack_96 = alloca
define void @split(i64 %src) "revenant.o0" {
  %rcx = alloca i64, align 8
  %r8 = alloca i64, align 8
  %frame = alloca [104 x i8], align 1
  %dst = ptrtoint ptr %frame to i64
  store i64 %dst, ptr %rcx, align 8
  store i64 88, ptr %r8, align 8
  %a = load i64, ptr %rcx, align 8
  %n = load i64, ptr %r8, align 8
  %c = call i64 @memcpy_thunk(i64 %a, i64 %src, i64 %n)
  %node = load i64, ptr %frame, align 1
  %h = getelementptr inbounds i8, ptr %frame, i64 8
  %height = load i64, ptr %h, align 1
  %t = getelementptr inbounds i8, ptr %frame, i64 96
  store i64 %height, ptr %t, align 1
  call void @ascend(i64 %node, i64 %height)
  ret void
}

define i64 @memcpy_thunk(i64 %0, i64 %1, i64 %2) {
  %rcx = alloca i64, align 8
  %rdx = alloca i64, align 8
  %r8 = alloca i64, align 8
  store i64 %0, ptr %rcx, align 8
  store i64 %1, ptr %rdx, align 8
  store i64 %2, ptr %r8, align 8
  %a = load i64, ptr %rcx, align 8
  %b = load i64, ptr %rdx, align 8
  %c = load i64, ptr %r8, align 8
  %r = call i64 @memcpy(i64 %a, i64 %b, i64 %c)
  ret i64 %r
}

; The thunk lifted in another parallel clean shard: a declaration the lifter
; named the import of.
; CHECK-LABEL: define void @split_shard(
; CHECK: %stack_0 = alloca [96 x i8]
; CHECK-NOT: %stack_8 =
define void @split_shard(i64 %src) "revenant.o0" {
  %rcx = alloca i64, align 8
  %frame = alloca [104 x i8], align 1
  %dst = ptrtoint ptr %frame to i64
  store i64 %dst, ptr %rcx, align 8
  %a = load i64, ptr %rcx, align 8
  %c = call i64 @shard_thunk(i64 %a, i64 %src, i64 88)
  %node = load i64, ptr %frame, align 1
  %h = getelementptr inbounds i8, ptr %frame, i64 8
  %height = load i64, ptr %h, align 1
  %t = getelementptr inbounds i8, ptr %frame, i64 96
  store i64 %height, ptr %t, align 1
  call void @ascend(i64 %node, i64 %height)
  ret void
}

declare i64 @shard_thunk(i64, i64, i64) "revenant.import-thunk"="memcpy"

; A callee that copies a fixed size from its pointer argument on entry, its
; body in another shard: the lifter recorded the size. rustc -O0 moves a
; by-value argument through a pointer (`Arc::new(inner)` copies the 0x100
; bytes of tokio's blocking-pool `Inner`). Cut at the field the function
; reads back, the copy lost `thread_cap` and tokio spawned no worker.
declare i64 @arc_new(i64, i64) "revenant.arg-copies"="0:32"

; CHECK-LABEL: define i64 @move_in(
; CHECK: %stack_0 = alloca [32 x i8]
; CHECK-NOT: %stack_16 =
; CHECK: %stack_32 = alloca
define i64 @move_in(i64 %a, i64 %cap) "revenant.o0" {
  %frame = alloca [48 x i8], align 1
  store i64 %a, ptr %frame, align 1
  %f2 = getelementptr inbounds i8, ptr %frame, i64 16
  store i64 %cap, ptr %f2, align 1
  %f4 = getelementptr inbounds i8, ptr %frame, i64 32
  store i64 %a, ptr %f4, align 1
  %arg = ptrtoint ptr %frame to i64
  %r = call i64 @arc_new(i64 %arg, i64 %cap)
  %back = load i64, ptr %f2, align 1
  %own = load i64, ptr %f4, align 1
  %s = add i64 %r, %back
  %t = add i64 %s, %own
  ret i64 %t
}

; The copied argument escapes 8 bytes into an object another escape reaches
; through an integer (`[rax + 8]`), so it joins that object, and its copy
; covers the fields stored behind it. Without the copy the object ended at
; them: backupD -O0's pipeline future lost the `Arc<Shared>` the function
; stores at its end, and the spawned task cloned null.
declare i64 @spawn(i64) "revenant.arg-copies"="0:32"
declare void @use(i64)

; CHECK-LABEL: define i64 @move_in_merged(
; CHECK: %stack_0 = alloca [40 x i8]
; CHECK-NOT: %stack_24 =
; CHECK-NOT: %stack_32 =
; CHECK: %stack_40 = alloca
define i64 @move_in_merged(i64 %a, i64 %shared) "revenant.o0" {
  %frame = alloca [48 x i8], align 1
  store i64 %a, ptr %frame, align 1
  %base = ptrtoint ptr %frame to i64
  %tag = add i64 %base, 8
  %tagp = inttoptr i64 %tag to ptr
  store i64 0, ptr %tagp, align 1
  call void @use(i64 %base)
  %f3 = getelementptr inbounds i8, ptr %frame, i64 24
  store i64 %a, ptr %f3, align 1
  %f4 = getelementptr inbounds i8, ptr %frame, i64 32
  store i64 %shared, ptr %f4, align 1
  %fut = getelementptr inbounds i8, ptr %frame, i64 8
  %futi = ptrtoint ptr %fut to i64
  %r = call i64 @spawn(i64 %futi)
  %f5 = getelementptr inbounds i8, ptr %frame, i64 40
  %own = load i64, ptr %f5, align 1
  %t = add i64 %r, %own
  ret i64 %t
}

; The frame pointer holds an object's address from the entry block (`lea
; rbp, [rsp + 8]`); a later block copies a fixed size into it through the
; register (`mov rcx, rbp`). The copy covers the fields read behind it:
; cut at the first, backupD -O0's 0x28-byte `memcpy` overran a 16-byte slot
; and the next field read memory nothing wrote.
; CHECK-LABEL: define i64 @copy_via_frame_pointer(
; CHECK: %stack_8 = alloca [40 x i8]
; CHECK-NOT: %stack_24 =
; CHECK-NOT: %stack_40 =
define i64 @copy_via_frame_pointer(i64 %src, i1 %c) "revenant.o0" {
entry:
  %rbp = alloca i64, align 8
  %rcx = alloca i64, align 8
  %frame = alloca [48 x i8], align 1
  %fp = getelementptr inbounds i8, ptr %frame, i64 8
  %fpi = ptrtoint ptr %fp to i64
  store i64 %fpi, ptr %rbp, align 8
  br i1 %c, label %copy, label %other

other:
  store i64 0, ptr %rcx, align 8
  br label %copy

copy:
  %r = load i64, ptr %rbp, align 8
  store i64 %r, ptr %rcx, align 8
  %a = load i64, ptr %rcx, align 8
  %m = call i64 @shard_thunk(i64 %a, i64 %src, i64 40)
  %lo = load i128, ptr %fp, align 1
  %f2 = getelementptr inbounds i8, ptr %frame, i64 24
  %hi = load i128, ptr %f2, align 1
  %f4 = getelementptr inbounds i8, ptr %frame, i64 40
  %last = load i64, ptr %f4, align 1
  %l = trunc i128 %lo to i64
  %h = trunc i128 %hi to i64
  %s = add i64 %l, %h
  %t = add i64 %s, %last
  ret i64 %t
}

; An array of two 40-byte elements filled by copies: the second through the
; first's address plus 40, held in a register. Cut after the first element,
; backupD -O0 wrote the second past its slot.
; CHECK-LABEL: define i64 @copy_via_integer(
; CHECK: %stack_0 = alloca [88 x i8]
; CHECK-NOT: %stack_40 =
define i64 @copy_via_integer(i64 %a, i64 %b) "revenant.o0" {
  %rcx = alloca i64, align 8
  %frame = alloca [88 x i8], align 1
  %base = ptrtoint ptr %frame to i64
  %m1 = call i64 @shard_thunk(i64 %base, i64 %a, i64 40)
  %second = add i64 %base, 40
  store i64 %second, ptr %rcx, align 8
  %d = load i64, ptr %rcx, align 8
  %m2 = call i64 @shard_thunk(i64 %d, i64 %b, i64 40)
  %f = getelementptr inbounds i8, ptr %frame, i64 40
  %v = load i64, ptr %f, align 1
  ret i64 %v
}

; -O0 spills a reference local to its frame slot and reloads it for the
; copy. The copy reads 24 bytes, so the field stored behind the 16 copied
; in belongs to the object: backupD's hyper `Callback::drop` copied 264
; bytes out of a 256-byte slot, its last field in a slot of its own.
; CHECK-LABEL: define i64 @copy_via_spill(
; CHECK: %stack_16 = alloca [24 x i8]
; CHECK-NOT: %stack_32 =
define i64 @copy_via_spill(i64 %a) "revenant.o0" {
  %frame = alloca [64 x i8], align 1
  %obj = getelementptr inbounds nuw i8, ptr %frame, i64 16
  %spill = getelementptr inbounds nuw i8, ptr %frame, i64 8
  store ptr %obj, ptr %spill, align 1
  %m1 = call i64 @shard_thunk_p(ptr %obj, i64 %a, i64 16)
  %tail = getelementptr inbounds nuw i8, ptr %frame, i64 32
  store i64 %a, ptr %tail, align 1
  %src = load ptr, ptr %spill, align 1
  %dst = getelementptr inbounds nuw i8, ptr %frame, i64 40
  %m2 = call i64 @shard_thunk_pp(ptr %dst, ptr %src, i64 24)
  %v = load i64, ptr %dst, align 1
  ret i64 %v
}

declare i64 @shard_thunk_p(ptr, i64, i64) "revenant.import-thunk"="memcpy"
declare i64 @shard_thunk_pp(ptr, ptr, i64) "revenant.import-thunk"="memcpy"

; MSVC /Od copies a struct with `rep movsb`: the lifter's memmove takes the
; destination and the length from registers. The 24 bytes are one object:
; cut at the field read after it, SQLite's `daysAfterJan01` copied a
; 48-byte `DateTime` into a 12-byte slot.
; CHECK-LABEL: define i64 @rep_movsb(
; CHECK: %stack_8 = alloca [24 x i8]
; CHECK-NOT: %stack_16 =
define i64 @rep_movsb(ptr %src) "revenant.o0" {
  %rdi = alloca i64, align 8
  %rcx = alloca i64, align 8
  %frame = alloca [40 x i8], align 1
  %obj = getelementptr inbounds nuw i8, ptr %frame, i64 8
  %obji = ptrtoint ptr %obj to i64
  store i64 %obji, ptr %rdi, align 8
  store i64 24, ptr %rcx, align 8
  %d = load i64, ptr %rdi, align 8
  %n = load i64, ptr %rcx, align 8
  %dp = inttoptr i64 %d to ptr
  call void @llvm.memmove.p0.p0.i64(ptr align 1 %dp, ptr align 1 %src, i64 %n, i1 false)
  %f = getelementptr inbounds nuw i8, ptr %frame, i64 16
  %v = load i64, ptr %f, align 1
  %g = getelementptr inbounds nuw i8, ptr %frame, i64 32
  %w = load i64, ptr %g, align 1
  %s = add i64 %v, %w
  ret i64 %s
}

; The lifted -O0 spill: the address goes through `rcx` into its stack slot
; and comes back through another address computation of the same offset
; (`mov [rsp + 8], rcx` ... `mov rdx, [rsp + 8]`) as the source of a copy
; that reads the field stored behind the 16 bytes copied in.
; CHECK-LABEL: define i64 @copy_via_frame_spill(
; CHECK: %stack_16 = alloca [24 x i8]
; CHECK-NOT: %stack_32 =
define i64 @copy_via_frame_spill(i64 %src) "revenant.o0" {
  %rcx = alloca i64, align 8
  %rdx = alloca i64, align 8
  %frame = alloca [64 x i8], align 1
  %sp0 = getelementptr inbounds i8, ptr %frame, i64 64
  %obj = getelementptr inbounds i8, ptr %sp0, i64 -48
  %obji = ptrtoint ptr %obj to i64
  store i64 %obji, ptr %rcx, align 8
  %r = load i64, ptr %rcx, align 8
  %s1 = getelementptr inbounds i8, ptr %sp0, i64 -56
  store i64 %r, ptr %s1, align 1
  %m1 = call i64 @shard_thunk(i64 %r, i64 %src, i64 16)
  %tail = getelementptr inbounds i8, ptr %sp0, i64 -32
  store i64 %src, ptr %tail, align 1
  %s2 = getelementptr inbounds i8, ptr %sp0, i64 -56
  %p = load i64, ptr %s2, align 1
  store i64 %p, ptr %rdx, align 8
  %d = load i64, ptr %rdx, align 8
  %dst = getelementptr inbounds i8, ptr %sp0, i64 -24
  %dsti = ptrtoint ptr %dst to i64
  %m2 = call i64 @shard_thunk(i64 %dsti, i64 %d, i64 24)
  %v = load i64, ptr %dst, align 1
  ret i64 %v
}

; `lea rdx, [rsp + 8]; add rdx, 4` before a copy out of a `Result`'s
; payload: the copy's source is the second load of `rdx`, which the first
; store reaches too, inexactly. Cut at the tag, zune-jpeg's 3476-byte
; Huffman table copy read the error variant's slot behind it.
; CHECK-LABEL: define i64 @copy_after_add(
; CHECK: %stack_8 = alloca [32 x i8]
; CHECK-NOT: %stack_16 =
; CHECK: %stack_40 = alloca
define i64 @copy_after_add(i64 %dst) "revenant.o0" {
entry:
  %rdx = alloca i64, align 8
  %frame = alloca [48 x i8], align 1
  %res = getelementptr inbounds i8, ptr %frame, i64 8
  %resi = ptrtoint ptr %res to i64
  call void @use(i64 %resi)
  br label %lea

copy:
  %r2 = load i64, ptr %rdx, align 8
  %m = call i64 @shard_thunk(i64 %dst, i64 %r2, i64 24)
  %lastp = getelementptr inbounds i8, ptr %frame, i64 40
  %last = load i64, ptr %lastp, align 1
  %tag = load i32, ptr %res, align 1
  %err = getelementptr inbounds i8, ptr %frame, i64 16
  %e = load i64, ptr %err, align 1
  %t = zext i32 %tag to i64
  %s = add i64 %t, %e
  %u = add i64 %s, %last
  ret i64 %u

lea:
  store i64 %resi, ptr %rdx, align 8
  %r1 = load i64, ptr %rdx, align 8
  %pay = add i64 %r1, 4
  store i64 %pay, ptr %rdx, align 8
  br label %copy
}

; An array of three 16-byte elements: the first two copied in whole, the
; third through the second's address plus 16 in a register. The second's
; escape joins the array's object, and its exact integer reach still
; counts: femtovg's three 144-byte paints had the third copied past the
; object.
; CHECK-LABEL: define i64 @absorbed_element(
; CHECK: %stack_0 = alloca [48 x i8]
; CHECK-NOT: %stack_32 =
; CHECK: %stack_48 = alloca
define i64 @absorbed_element(i64 %a, i64 %b) "revenant.o0" {
  %rcx = alloca i64, align 8
  %frame = alloca [64 x i8], align 1
  %base = ptrtoint ptr %frame to i64
  %m1 = call i64 @shard_thunk(i64 %base, i64 %a, i64 32)
  %second = getelementptr inbounds i8, ptr %frame, i64 16
  %secondi = ptrtoint ptr %second to i64
  store i64 %secondi, ptr %rcx, align 8
  %r = load i64, ptr %rcx, align 8
  %third = add i64 %r, 16
  store i64 %third, ptr %rcx, align 8
  %d = load i64, ptr %rcx, align 8
  %m2 = call i64 @shard_thunk(i64 %d, i64 %b, i64 16)
  %f = getelementptr inbounds i8, ptr %frame, i64 32
  %v = load i64, ptr %f, align 1
  %g = getelementptr inbounds i8, ptr %frame, i64 48
  %w = load i64, ptr %g, align 1
  %s = add i64 %v, %w
  ret i64 %s
}

; The lifter's `rep stosb` count: `select i1 true, (mul rcx, 1), 1`. The
; fill covers 24 bytes: cut at the field read after it, aws-lc's Ed25519
; self-test zeroed its 64-byte key into a 32-byte slot.
; CHECK-LABEL: define i64 @rep_stosb(
; CHECK: %stack_8 = alloca [24 x i8]
; CHECK-NOT: %stack_16 =
define i64 @rep_stosb() "revenant.o0" {
  %rdi = alloca i64, align 8
  %rcx = alloca i64, align 8
  %frame = alloca [40 x i8], align 1
  %obj = getelementptr inbounds nuw i8, ptr %frame, i64 8
  %obji = ptrtoint ptr %obj to i64
  store i64 %obji, ptr %rdi, align 8
  store i64 24, ptr %rcx, align 8
  %c = load i64, ptr %rcx, align 8
  %m = mul i64 %c, 1
  %n = select i1 true, i64 %m, i64 1
  %d = load i64, ptr %rdi, align 8
  %dp = inttoptr i64 %d to ptr
  call void @llvm.memset.p0.i64(ptr align 1 %dp, i8 0, i64 %n, i1 false)
  %f = getelementptr inbounds nuw i8, ptr %frame, i64 16
  %v = load i64, ptr %f, align 1
  %g = getelementptr inbounds nuw i8, ptr %frame, i64 32
  %w = load i64, ptr %g, align 1
  %s = add i64 %v, %w
  ret i64 %s
}

; A reference to a local kept in a frame slot, reloaded, turned into an
; integer and offset before a copy: the copy reads the object's bytes
; behind the field that cut it (zeno's 16 KiB coverage buffer, 80 bytes
; into an object cut at 32).
; CHECK-LABEL: define i64 @copy_via_reference(
; CHECK: %stack_8 = alloca [48 x i8]
; CHECK-NOT: %stack_24 =
; CHECK: %stack_56 = alloca
define i64 @copy_via_reference(i64 %dst) "revenant.o0" {
  %frame = alloca [72 x i8], align 1
  %obj = getelementptr inbounds nuw i8, ptr %frame, i64 8
  store ptr %obj, ptr %frame, align 1
  %head = load i64, ptr %obj, align 1
  %p = load ptr, ptr %frame, align 1
  %pi = ptrtoint ptr %p to i64
  %src = add i64 %pi, 16
  %m = call i64 @shard_thunk(i64 %dst, i64 %src, i64 32)
  %f = getelementptr inbounds nuw i8, ptr %frame, i64 24
  %v = load i64, ptr %f, align 1
  %g = getelementptr inbounds nuw i8, ptr %frame, i64 56
  %w = load i64, ptr %g, align 1
  %s = add i64 %head, %v
  %t = add i64 %s, %w
  ret i64 %t
}

; The same through a typed pointer: with the callee's signature known, the
; reload plus 16 is a GEP of the reference, not integer arithmetic.
; CHECK-LABEL: define i64 @copy_via_reference_gep(
; CHECK: %stack_8 = alloca [48 x i8]
; CHECK-NOT: %stack_24 =
; CHECK: %stack_56 = alloca
define i64 @copy_via_reference_gep(ptr %dst) "revenant.o0" {
  %frame = alloca [72 x i8], align 1
  %obj = getelementptr inbounds nuw i8, ptr %frame, i64 8
  store ptr %obj, ptr %frame, align 1
  %head = load i64, ptr %obj, align 1
  %p = load ptr, ptr %frame, align 1
  %src = getelementptr i8, ptr %p, i64 16
  %m = call i64 @shard_thunk_pp(ptr %dst, ptr %src, i64 32)
  %f = getelementptr inbounds nuw i8, ptr %frame, i64 24
  %v = load i64, ptr %f, align 1
  %g = getelementptr inbounds nuw i8, ptr %frame, i64 56
  %w = load i64, ptr %g, align 1
  %s = add i64 %head, %v
  %t = add i64 %s, %w
  ret i64 %t
}

; A slot is as aligned as its offset in a 16-byte-aligned frame: an
; escaped object 8 past a boundary keeps the low bits of its address
; clear, which `fmt::Arguments` tags.
; CHECK-LABEL: define i64 @slot_alignment(
; CHECK-DAG: %stack_4 = alloca i32, align 4
; CHECK-DAG: %stack_8 = alloca [24 x i8], align 8
; CHECK-DAG: %stack_32 = alloca i64, align 16
define i64 @slot_alignment(ptr %dst) "revenant.o0" {
  %frame = alloca [48 x i8], align 16
  %a = getelementptr inbounds nuw i8, ptr %frame, i64 4
  store i32 1, ptr %a, align 1
  %obj = getelementptr inbounds nuw i8, ptr %frame, i64 8
  %m = call i64 @shard_thunk_pp(ptr %dst, ptr %obj, i64 16)
  %b = getelementptr inbounds nuw i8, ptr %frame, i64 32
  %v = load i64, ptr %b, align 1
  ret i64 %v
}

; A two-word value filled from rcx:rdx, its address handed out, both words
; read back afterwards: the callee may rewrite either (std's `catch_unwind`
; spills its closure into the data union `__rust_try` passes to `do_call`).
; Cut after the first word, the second stayed in a slot of its own and the
; callee read garbage (backupD's `do_register` dropped a null waker).
declare i32 @rust_try(i64, i64)

; CHECK-LABEL: define { i64, i64 } @catch_unwind(
; CHECK: %stack_0 = alloca [16 x i8]
; CHECK-NOT: %stack_8 =
define { i64, i64 } @catch_unwind(i64 %vt, i64 %data) "revenant.o0" {
  %frame = alloca [16 x i8], align 16
  store i64 %vt, ptr %frame, align 1
  %hi = getelementptr inbounds nuw i8, ptr %frame, i64 8
  store i64 %data, ptr %hi, align 1
  %arg = ptrtoint ptr %frame to i64
  %r = call i32 @rust_try(i64 1, i64 %arg)
  %a = load i64, ptr %frame, align 1
  %b = load i64, ptr %hi, align 1
  %p = insertvalue { i64, i64 } poison, i64 %a, 0
  %q = insertvalue { i64, i64 } %p, i64 %b, 1
  ret { i64, i64 } %q
}

; A field filled before and read after the hand-out that is not the other
; half of the first word's value stays a slot of its own (a /GS cookie).
; CHECK-LABEL: define i64 @cookie(
; CHECK: %stack_0 = alloca i64
; CHECK: %stack_8 = alloca i64
define i64 @cookie(i64 %x, i64 %y, i64 %guard) "revenant.o0" {
  %frame = alloca [16 x i8], align 16
  store i64 %x, ptr %frame, align 1
  %hi = getelementptr inbounds nuw i8, ptr %frame, i64 8
  store i64 %guard, ptr %hi, align 1
  %arg = ptrtoint ptr %frame to i64
  %r = call i32 @rust_try(i64 1, i64 %arg)
  %a = load i64, ptr %frame, align 1
  %b = load i64, ptr %hi, align 1
  %s = add i64 %a, %b
  ret i64 %s
}
