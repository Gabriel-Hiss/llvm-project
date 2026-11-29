# Engine and `revenant-decompile`

`RevenantCAPI` (lib/CAPI) holds the engine that `revenant-decompile` and the
C ABI (`include/revenant-c/revenant.h`) share. A `Session` opens a PE, runs
analysis and producer detection once, then decompiles any set of functions.

## Stages

Every stage runs its real implementation. Binary-level setup and artifact
errors fail the run. A returned per-function asm or lift error records a
failed stage and skips that function while the remaining functions continue.

| stage | implementation |
|---|---|
| load | `PeFile::load` |
| analysis | `revenant::analyze` with the x86 `TargetHooks` |
| detect | `detectProducer` (language of the output when `--lang` is absent) |
| asm | `Disasm` listing of each function |
| sigs | `analyzeSignatures` over the whole program, cached per session, converted to the lifter's `lift::Signatures` |
| lift (ir-raw) | `lift::liftFunction`, then the module verifier |
| ir-clean | `CleanupPipeline` + `revenant-idioms`, then the verifier |
| ir-final | shared: `revenant-uncxx` (C++ output), unopt passes, `revenant-unhotcold` (module pass), `revenant-types`; then the storage tail `revenant-frame-slots` (one alloca per frame object even where frame addresses escape; object bounds are inferred from the frame's direct accesses), `revenant-locals-to-slots`, `revenant-structure` (and `revenant-patterns` with `--patterns`), then the verifier. A rustc binary takes the source tail here too: rustc's unoptimized IR keeps scalar locals in SSA values. In a rustc binary's optimized functions `revenant-optimized-dse` follows the frame split: the stores of an outgoing argument area nobody reads are dead there |
| source | the storage tail `revenant-ssaout`, `revenant-structure` (and `revenant-patterns`) over the shared ir-final input, then C/C++: `RevenantClangCore` + `printTranslationUnit`; Rust: the rustc fork. With artifacts on, the ir-final tail runs on a worker thread over a bitcode copy of the shared input, in its own LLVMContext, while the source tail and emit run on the main module |

`lock`-prefixed read-modify-writes lift to `atomicrmw` and every memory
`cmpxchg`/`cmpxchg8b`/`cmpxchg16b` to an IR `cmpxchg seq_cst`. Lifted as a
load, select and store, a concurrent write between them is lost, and a
retry loop around it may hoist the load and spin on a stale value: tokio's
mutexes in backupD hung or resumed a finished `async fn`. `lock bts`/`btr`/
`btc` on memory is an `atomicrmw or`/`and`/`xor` of the bit mask, with CF
taken from the old value; an imm8 offset wraps inside the operand. tokio's
channel blocks publish ready slots with `lock bts [reg + 0x80], 0`.

The verifier runs after lift and after each individual cleanup or final
function pass. Invalid pass output restores the function's previous valid
body and records the function, stage and pass. Subsequent passes and source
emission continue. Assertions are pass bugs, not valid output.
Mixed pipelines also support module passes. Their cross-function changes
are verified together and, on verifier failure, the entire module pass is
rolled back. Function-pass adaptors still retain per-function isolation.
`--emit asm|ir-raw|ir-clean|ir-final|source` stops after the requested stage.

### Recompilable source

The source stage prepares the module so the emitted translation unit
compiles and links on its own. ir-final is not affected by these steps.

- Masked vector loads and stores become guarded scalar accesses
  (`scalarize-masked-mem-intrin`), before `revenant-structure`: the guards
  are new blocks, and blocks added after it would shift the block indices
  its region annotations record. Vectors become integers, constant
  expressions become instructions (one that folds to a plain constant is
  that constant: a float immediate built as `bitcast (extractelement
  (bitcast <1 x double> ...))`), and stores wider than 128 bits split
  into 64-bit pieces (a wide load feeding them splits the same way, since C
  has no wider integer). An equality compare of integers wider than 128
  bits (a lifted `vptest ymm` or-reduces and tests for zero) compares
  their 64-bit pieces. `expandIntrinsicsForSource` rewrites intrinsics C
  has no spelling for (bswap, ctpop, ctlz, cttz, funnel shifts, abs,
  minnum/maxnum, bitreverse; fma calls the CRT's `fma`/`fmaf`). `fabs` is
  a sign-bit clear: the UCRT exports no `fabsf` (it is an inline in
  `math.h`), so a call would not link from Rust. Assume-like intrinsics
  are dropped.
- Library functions link against their real symbol. A function qualifies
  when its matched name is a plain identifier or an MSVC decorated name
  without `$` (funclets), it is not a short stub shared by several
  functions, and the matched archive exports the symbol. A plain name
  replaces `sub_<VA>`, except for C runtime archives, whose names C headers
  declare with their own prototypes: those become `rv_<name>`. Decorated
  and `rv_` names carry `revenant.link-name` and `revenant.link-lib`,
  printed as `#pragma comment(linker, "/alternatename:<c name>=<symbol>")`
  and `#pragma comment(lib, ...)` (cl, clang-cl and lld all honor both).
  Every other library match keeps its lifted body, renamed `sub_<VA>` when
  the name is shared. A user function carrying a library name is renamed
  `sub_<VA>`, except a linkable C runtime routine longer than a 16-byte
  stub, which links to the runtime (`_malloc_base` called from main reads
  the heap handle only the real runtime initializes). A library function
  named by `--func` that does not come from
  the C/C++ runtime keeps its body and defines its own symbol. A renamed
  library declaration keeps its VA (`revenant.va`), so the image model
  binds data slots naming that address to it.
- `--map <file>` reads an MSVC linker map: each definition at a public
  symbol of the image's own objects (not archive members, not a
  leading-underscore name or a library match) defines that symbol, a
  decorated one through `/alternatename:<symbol>=<c name>`. An exportless
  DLL's test driver links by these names.
- With `--func`, C and C++ output adds the closure the chosen functions
  need: non-linkable callees, address-taken functions, EH handlers and
  ThrowInfo code fields.
- A `.decl` declaration (a callee the lift met with another type) binds to
  the definition of the same name; a `sub_0x<va>` declaration (a call
  target that is no discovered function) gets a trapping body.
- A `main` with more than three parameters becomes `sub_<VA>`, and a
  hosted `main(argc, argv, envp)` calls it. A DLL's traced entry is not
  named `main`.
- `buildImageModel` places the image's data in one `rv_image` array with
  named aliases, and `patchThrowInfos` stores the ThrowInfo RVAs relative
  to `__ImageBase` before each `_CxxThrowException`.
- C++ EH funclets are inlined into their parent. The establisher frame
  comes from the parent's UNWIND_INFO, and funclet frame accesses are
  rebased onto the parent's stack, so the frame split keeps them as
  accesses. A funclet whose address the code takes (an `f_` global) keeps
  its definition: identical code folding makes one body both a cleanup
  funclet and a vtable entry (backupD).
- For C++ output the source deopt runs without `revenant-uncxx`; the
  ir-final worker applies it to its own copy.
- `mergeEscapedFrameSlots` rejoins the slots of one escape-split frame
  (marked `revenant.frame.slot` = !{function/frame@va, offset, frame
  size}) into one byte array, up to the frame's end, when any of them
  escapes: the inferred object bounds are only a guess once a callee
  writes through the address, and the slots past the last one kept (the
  /GS cookie) are still reachable. `expandOverflowIntrinsics` rewrites
  `*.with.overflow` into plain arithmetic and compares; a result pair that
  a phi or select merges (GVN's partial redundancy elimination) is split
  into one merge per field first.
- A copy run (a fixed-size memcpy the backend expanded into load/store
  pairs) is found per move: pairs sharing the far base, direction, block
  and offset delta chain by offset, so another copy over the same bytes
  cannot cut it short. `revenant-o0-slots` merges a run's slots per frame
  (the frame-offset mark names the frame: one function holds a frame per
  inlined call, all at the same offsets), and a merged slot takes part in
  later, overlapping runs. opendevin's JSON parser hands a 72-byte value
  to its insert by its first address; its last word (the map's hasher
  `k1`) used to stay a write-only slot that the Rust `.dbg.spill` rule
  then deleted, and every lookup missed.
- Rust output only: `packPairReturns` turns `{iN, iM}` returns into i128,
  at definitions, direct and indirect call sites, and invokes. An invoke's
  fields are read in a block of its normal edge alone. A declaration
  returning a pair (a C runtime routine linked by name whose callers read
  rdx, backupD's `__scrt_dllmain_crt_thread_detach`) returns its first
  field: a C function returns rax, and `extern "C"` would return the i128
  in xmm0. The second field a caller reads is undefined, as rdx was.
- `emulateImageTls` (C/C++): the image's thread-local reads
  (`TEB.ThreadLocalStoragePointer[_tls_index]`, through gs:[0x58] or
  gs:[0x30]) become the address of one `thread_local` copy of the image's
  TLS template (`rv_tls`); the recompiled program never assigns the
  image's `_tls_index`. The MSVC thread-safe static guard reads its epoch
  there, also where the segment read is an invoke inside a try region.
- A C++ reference catch (`catch (const T &e)`) stores `&e` in the parent
  frame slot the MSVC HandlerType names (`dispCatchObj`), where the
  inlined funclet reads the caught object.
- `expandStringCompares` rewrites `pcmpestrm`/`pcmpistrm` element by element.
- When `libucrt.lib` links, the unit adds
  `#pragma comment(lib, "legacy_stdio_definitions.lib")` (`_swprintf`).
- A call to `_setjmp`/`_setjmpex`/`__intrinsic_setjmp` passes a null frame
  (no unwinding through recompiled frames), is `returns_twice`, and its
  jmp_buf is re-placed 16-byte aligned. An alloca aligned to 16 or more
  prints `__attribute__((aligned(N)))`. In Rust, its `[u128; K]` storage
  grows by the slack and the pointer moves up to the next multiple: a frame
  realigned by `and rsp, -0x80` reads `rbx + 0x70` as `rbx | 0x70`, and a
  16-byte base made tracing's event field array land 16 bytes off. The
  storage local binds a pointer, so a whole load or store of the slot (a
  vector phi the source stage demoted) reads and writes through it; an
  assignment would turn the 128-bit value into the pointer and keep 64
  bits (sha2's SHA-NI state lost its upper half).
- The rustc fork gets 20 minutes per crate, under the semantic harness's
  own cap (which on Windows would orphan the fork).
- A constant expression the source stage expands that simplifies straight
  back into one (`add (ptrtoint @g, 256)`) stays an instruction. Rust
  output calls a constant-expression callee (`inttoptr (i64 C to ptr)`)
  through an instruction computing it.
- Data the user code references is walked for function pointers in every
  output language, plain words between the slots included (zlib's
  `configuration_table`), so the functions it names are emitted.
- Rust output: `lowerX86Intrinsics` turns each `llvm.x86.*` call the fork
  defines (AES-NI, CLMUL, SHA, `rcpps`, crc32, `xgetbv`, `int N`) and the
  `cpuid` inline asm into a `revenant.x86.<name>` helper over u128 vectors;
  256-bit AES/CLMUL/rcp forms run one 128-bit call per lane. The fork
  defines each helper over the `core::arch` intrinsic or instruction under
  its target feature (an immediate dispatches to the const-generic form),
  so the recompiled program executes the original instruction. An
  intrinsic or opaque instruction the fork cannot spell, or a call through
  `poison` (a site the optimizer proved unreachable), calls
  `rv_unsupported`, which aborts where it runs, typed through `if true {
  .. } else { 0 as T }` so the local it binds keeps its type; `pause` is
  `core::hint::spin_loop()`.
- `llvm.experimental.memset.pattern` (a lifted `rep stosw/stosd/stosq` of a
  value whose bytes differ) becomes its store loop in the source stage.

Several analysis and lift rules exist for source parity; no function of the
quick ir-final fidelity set scores lower with them.

- Win64 passes arguments by position, so a signature keeps every register
  slot below the last one the body reads (and all four when it has stack
  arguments). A variadic function keeps rdx, r8 and r9 as parameters, so
  callers pass the arguments its va_list reads, and it takes as stack
  parameters the most stack arguments any direct caller stores. A function
  is variadic when its va_list starts at a home slot it spilled (MSVC
  spills all four registers, clang only the variadic run ending at r9) or,
  with nothing spilled, at the first stack argument. Outgoing stack
  arguments count through a copy of rsp too (clang -O0's `mov rax, rsp;
  mov [rax + 0x20], edx`). A slot the caller reads back before the call is
  one of its locals (clang -O0 puts them right above the home area), and
  arguments fill the slots from the first one up. Each call of a variadic
  function passes only the stack arguments that site stores; the rest are
  undefined. Stack parameters read wider than 64 bits split into 8-byte
  slots, and a home slot spilled through `lea reg, [home]` counts as
  spilled. An indirect call with stack arguments passes all four register
  slots and the outgoing slots it stores (a virtual call's fifth argument).
  An indirect call passes every argument register set on all paths into
  it, not only those its own block writes.
- `mov eax, N; call f; sub rsp, rax` is a stack probe even when `f` has no
  name (a static `__chkstk`): all three stack walks (`StackPtr`, the
  signature frame model, the lifter's) count the allocation as N.
- A call to `__security_check_cookie`, recognised by its first instruction
  comparing rcx with the load config's `SecurityCookie`, clobbers only the
  flags, so the return value computed before it survives.
- A computed jump the analysis resolved to no jump table lifts as an
  indirect tail call. A jump-table dispatch whose block derives the table
  index from the traced register (`mov r8d, r12d; shr r8d, 6`) dispatches
  on the table load's index register.
- A catch continuation that starts with `endbr64` (`-fcf-protection`)
  continues at the instruction after it.
- `pmulhw`/`pmulhuw` lift to a widening lane multiply (`rv_pmulh`).
- `revenant-lift-normalize` takes the symbol of `index + ptrtoint @g`
  (scale-1 `mul` included) as the address base, and rebases a GEP an
  earlier run built on the register once the symbol shows up; a register
  base would start a pointer phi at 0 and make the store look undefined.
  Of `x + y` with neither a pointer, an operand known to be constant (an
  -O0 index `mov eax, 8; imul rax, rax, 0`) is the offset: as the base it
  made `gep null, y`, and SQLite's `walIndexHdr` lost its body.
- rustc pair returns: a callee returns rax:rdx when its caller reads rdx
  after the call, returns it unchanged while itself returning a pair, or
  passes it unchanged to the next direct call whose signature takes rdx.
  An indirect call or jump that addresses through rdx (`call [rdx +
  0xa0]`) reads it: a Rust-ABI method returned `&dyn Trait` and the caller
  dispatches through its vtable. With rdx clobbered instead, the load was
  UB and the optimizer deleted the rest of the path (slint's
  `send_exit_events` lost its `lock inc`/`lock dec` reference counts).
  Such a read also outweighs a float return guessed from xmm0 traffic
  (slint's `ModelRc::model_tracker` forwards a `&dyn` pair).
  An indirect call whose rdx reaches the `ret` of a pair-returning
  function returns a pair too (`Waker::clone` returns what the vtable's
  `clone` left in rax:rdx), unless the call goes through a register
  loaded from an import slot (`GetLastError` leaves rdx scratch). A
  function with no direct caller returns a pair when every `ret` follows
  a direct call to a pair-returning callee with rax and rdx untouched
  (tokio's `clone_waker` ends in `call raw_waker; ret`). Returned as one
  word, the cloned waker lost its data pointer and tokio's timer woke a
  null task. A direct caller decides by its own rdx reads instead:
  `sqlite3_bind_text64` ends in `call bindText; ret` and returns `int`.
- A library prototype that returns a class, struct or union by value
  leaves the signature the body shows: MSVC returns it through a hidden
  pointer (rcx, or rdx after `this`) unless it is a 1/2/4/8-byte POD, and
  the decorated name says neither. The UCRT's
  `find_or_allocate_unused_stream_nolock` lost its rcx and every return.
- A direct call keeps the volatile registers its callee never writes. Past
  a leaf callee the set joins every direct callee and tail-call target
  (`Signatures::CallClobbers`, computed once per program), and a kept
  register survives only where an instruction after the call reads it:
  MSVC's static SQLite `rowSetListToTree` keeps r11 for its caller.
- A call with no known target counts as a rax write for the return
  inference, so `call [rdx + 0x18]; ret` (a vtable dispatch) returns the
  callee's result when callers read rax. A function whose every return
  path last sets rax from a returning call returns a value when its callers
  read rax. An exported or callerless function returns xmm0 when its last
  return write is xmm0. A caller that returns right after the call (`call
  f; nop; ret`) hands the value on: its own callers decide whether the
  result is read.
- `vtestps`/`vtestpd` lift as `ptest` on each element's sign bit.
- No instruction a corpus program's user code executes stays opaque:
  `cpuid` (inline asm) and `xgetbv`, the memory and VEX/VAES forms of
  AES-NI and CLMUL, and SHA-1/SHA-256 lift to their `llvm.x86.*`
  intrinsics; `pmaddwd`, `pmaddubsw` and `psadbw` to plain vector
  arithmetic; `rcpps` to `llvm.x86.sse.rcp.ps` (its approximation is the
  processor's); `pinsrb`, the store forms of `pextrb`/`pextrw`, and `lddqu`
  to inserts, stores and loads. `vbroadcasti128`/`vbroadcastf128` load 16
  bytes and repeat them in both halves.
- `movlps`/`movlpd`/`movhps`/`movhpd` (loads and stores), `movhlps`,
  `movlhps` and their VEX forms move one 64-bit half and keep the other
  through 128-bit shifts; `movshdup`/`movsldup` are `pshufd` 0xF5/0xA0;
  `addsubps`/`addsubpd` subtract the even lanes and add the odd ones.
- `stosw`/`stosd`/`stosq` (with `rep`) store the whole accumulator per
  element (`llvm.experimental.memset.pattern`, a plain memset when all its
  bytes are equal); only `stosb` is a byte fill. DF starts clear in every
  lifted function, as the Win64 ABI guarantees on entry, so the string
  ops' index updates step forward.
- After a dynamic realignment (`and rsp, -0x80`) every rsp-relative slot
  goes through the realigned rsp (`LiftState::rspSlot`): memory operands,
  `lea`, push/pop, a call's stack arguments and the fused compare's
  re-read operand. The static frame offset named a slot nothing wrote
  (backupD's mock run dropped a null `Arc` read from a stack argument).
- `RevenantLiftSemanticsTests` `CorpusSweep` runs, natively and lifted,
  one case per operand shape of every instruction form the corpus
  programs' emitted functions execute (`unittests/Lift/CorpusSweep.txt`,
  1044 forms, generated from the semantic harness's asm listings; control
  flow, stack-pointer writes, string ops, division and x87 are left to the
  hand-written cases).
- An indirect tail jump (`jmp r10`) passes the argument registers its block
  sets, like an indirect call, beyond the caller's own parameters.
- `cmpss`/`cmpsd` lift to a plain `fcmp` with a sign-extended mask
  (`rv_cmps`). `pmovsx*`/`pmovzx*` (SSE4.1, AVX, AVX2) extend the low lanes
  (`rv_pmovsx`, `rv_pmovzx`). `movq m64, xmm` stores the low qword only and
  `movq xmm, xmm` zeroes the upper one.
- The frame split keeps a frame address turned into an integer (`mov rax,
  rsp`) one object with every slot its constant arithmetic reaches
  (`[rax + 0x28]`), followed through register slots and adds. An object
  known only by its escaped address owns the rest of its 8-byte slot, so
  it takes the write-only field after it (a visitor's second word). It
  also takes the field after it that holds the second half of a two-word
  value whose first half it stores (consecutive arguments, or fields 0
  and 1 of one aggregate) when the escaped address points at that value,
  and the function fills both before handing the address out and reads
  the field only afterwards (every store dominates an escape, every load
  is dominated by one): the callee may
  rewrite it. std's `catch_unwind` spills a two-word closure from rcx:rdx
  into the data union `__rust_try` hands to `do_call`; cut after the
  first word, backupD -O0's `do_register` dropped an `Option<Waker>` with
  a garbage data word and tokio's `drop_waker` saw null. Without the pair
  test the rule took /GS cookie slots and other long-lived locals into
  neighbouring objects in 40 targets. The
  frame pointer (`lea rbp, [rsp + 0x80]`) parked in its register slot is
  no reader: every rbp-relative access is already a frame GEP and no load
  the store reaches sees it. Counted as an escape, it made the field it
  lands in a separate object, and DSE deleted the closure state's last
  word (backupD -O0's `extend_trusted` lost its buffer pointer). A
  `memcpy`, `memmove` or `memset` of constant length through an escaped
  address, called directly or through its import thunk (`jmp
  [__imp_memcpy]`, arguments still in register slots), covers that many
  bytes: backupD -O0's B-tree `SplitResult`, copied whole (0x58 bytes),
  had been cut at the next field read, and `ascend` read a null node. The
  parallel clean lifts the caller and the thunk in different shards, where
  the thunk is a bare declaration, so the lifter names a thunk's import on
  every declaration and definition of it (`revenant.import-thunk`).
  OpenDevin -O3 lost 0.01-0.02 on 33 functions whose old objects were
  smaller than the copies through them. A callee that copies or fills a
  constant length through a pointer argument covers that many bytes too:
  rustc -O0 passes a by-value argument by pointer and moves it (`mov rdx,
  rcx; mov r8d, 0x100; call memcpy` in `Arc::new`). Signature analysis
  follows the parameter through register copies and frame spills in the
  entry block, past a stack probe; a spill slot nothing else writes,
  addresses or rebases keeps the parameter in every later block, where
  rustc reloads it after a call or an enum branch. The lifter records
  `<argument>:<bytes>` on the callee (`revenant.arg-copies`), its body
  possibly in another shard. backupD -O0's blocking-pool `Inner` had been
  cut at 0xb8 of its 0x100 bytes: `thread_cap` read 0, tokio spawned no
  worker and `block_on` waited forever. Its pipeline future (0x4a8 bytes)
  passes through `scheduler::Handle::spawn`, `bind_new_task` and
  `Cell::new`, which copy it only past a branch, a call or a probe. A
  copy through an escape of an object another one absorbs extends the
  absorbing object, again until no new escape joins: the future's address
  escapes 8 bytes into an object another escape reaches through an
  integer, and measured only from the first escape, the object ended at
  the fields stored behind the future; the task's first poll cloned a
  null `Arc<Shared>`. The integer reach of an absorbed escape counts only
  along values that provably hold its address: in general it follows
  every later load of the register the address passed through, and
  chained, it merged neighbouring locals (`advance_by`'s `upper`, `_18`
  and `_21` into one 160-byte object); the exact part covers the next
  element of an array the function fills (femtovg's three 144-byte
  paints, the third copied past the object through `add rcx, 0x90`).
  The address reaches a copy through more than one register: a store to
  a register reaches its later loads in other blocks when every path back
  finds that store (rustc -O0 parks an object's address in rbp on entry
  and copies through it blocks later: the 0x28-byte `memcpy` in
  `DateTime::fmt`'s caller overran a 16-byte slot, and `push_str` got a
  garbage length). A frame slot is its offset: -O0 spills a reference
  local and reloads it through another address computation of the same
  offset (hyper's `Callback::drop` copied 264 bytes out of a 256-byte
  slot). Only the address itself is followed into a frame slot, and once
  it comes back from one, registers only to the loads that read it: an
  inexact value spilled there, or every later load of a register a reload
  passed through, carries other locals' addresses (minecalc -O0's poll
  loop merged its argument spill into the `Poll` it reads back; fmt's
  `buffered_file::close` merged a 1-byte compile-time string into the
  `fstring` beside it). A reloaded reference walks on exactly through
  constant offsets, as a GEP or as an integer, and the copies and
  accesses through it count: rustc -O3's zeno `render_into` copied its
  16 KiB coverage buffer from 80 bytes into an object cut at 32. A copy
  through an integer counts only along register round trips that
  provably hold the address, `lea rdx, [rsp + k]; add rdx, 4` before
  copying a `Result`'s payload included: `rcx` reaches every call, so
  any load of it would merge the whole frame. A load first reached that
  way inexactly is visited again when the exact path arrives (zune-jpeg's
  3476-byte Huffman tables had been cut at the 4-byte tag). The lifter's
  `rep movsb` and MSVC /Od's struct copies are memory intrinsics with
  register operands, and count the same way
  (SQLite's `daysAfterJan01` copied a 48-byte `DateTime` into a 12-byte
  slot); their count is the lifter's `select i1 true, (mul rcx, 1), 1`
  (aws-lc's `rep stosb` zeroed a 64-byte Ed25519 key into a 32-byte
  slot). Which value a register or frame-slot load reads is computed once
  per split.
- The lifted frame is 16-byte aligned, and its base sits 16k + 8 bytes
  below the entry rsp (itself 8 past a boundary), so a frame offset is
  aligned as its address was. Each split slot and slot part takes its
  offset's alignment, up to 16, and the source stage rejoins escaped
  slots from the 16-byte boundary below the first. Code reads low
  address bits: `fmt::Arguments` tags a plain string as `len << 1 | 1`
  in its args pointer, and backupd -O0's `DateTime::fmt` args array,
  rejoined 65 bytes into a frame that started at a 1-byte slot,
  formatted the year as a 40 MB string. With the slots' low bits known
  zero, InstCombine writes `slot + 8` as `or disjoint`; the pointer
  rewrite reads that as an add when one side is a pointer, and leaves an
  `or` with no pointer side as the integer tag it is (`io::Error`'s
  `ptr << 2 | 1`).
- An unoptimized function spills each argument it reads in its prologue;
  an argument it never reads (`main`'s argv) and `xor edx, edx` (a zeroing
  read) carry no evidence.
- A rustc binary is unoptimized when at least a quarter of its user
  functions with stack evidence have a write-only rsp slot (rustc -O0's
  `.dbg.spill`). A funclet (a store to the caller's home area before the
  prologue moves rsp, `mov [rsp + 0x10], rdx`) is no evidence: it comes
  with unwinding at every level, and counted as write-only it made
  opendevin -O3 an unoptimized binary, whose escape-split frames lost the
  SipHash state a callee writes. Measured: -O0 46-89%, -O3 0-10%.
- Image data that starts with a base-relocated pointer (and an analyzer
  string with any relocation inside) is no constant: a folded load would
  bake in the file's unrelocated address.
- Library matching: a database record may carry trailing int3/nop padding
  up to 63 bytes past the image function (ucrt `_free_base`), and a
  hand-written routine object needs 16 fixed prefix bytes (vcruntime
  `memcpy`, ucrt `strlen`). A match on a body of at most two instructions
  that only reads registers or read-only data before `ret` is dropped: it
  matches every such stub, and lifting it is exact. So is one that ends in
  a direct tail `jmp`. A prototype slot is corrected by its type spelling:
  a pointer, reference, array or function is a 64-bit integer, an enum a
  32-bit integer and a class, struct or union by value a 64-bit integer
  (`floating_point_value &` is no double).
- Argument liveness matches a register by its alias group, so a float
  argument read as `xmm0` counts. A scalar convert, move or round reads its
  destination only for the upper lanes it keeps (`cvtsi2sd xmm3, eax`): no
  argument. A float argument is `float` when its first reader is a
  single-precision form, else `double`.
- A frame-relative memory operand keeps its index register (`[rbp + rax*4 -
  0x10]`, a local array) on every base form: rsp, rbp, a dynamic rsp and a
  funclet's parent frame. rbp is a frame pointer only when nothing but its
  setup (`mov rbp, rsp`, `lea rbp, [rsp + X]`) and `pop rbp` writes it: an
  optimized function that loads `rsp + X` into rbp and later reassigns it
  (miniz's radix sort swapping buffers) keeps rbp a plain register.
- The disassembler folds `rep`/`repne` into the instruction's flags, and
  the lifter reads them there: `rep stosb` clears `rcx` bytes, not one.
- An indirect call passes argument k in `xmm k` when the straight-line path
  before it (back to the previous call, through blocks that fall into the
  call's block) last writes `xmm k`, never writes the integer register k,
  and stores nothing from `xmm k` (a copy buffer). nlohmann's virtual
  `number_float(double, const string &)` gets its double that way.
- A thunk whose body is a chain of chunks (`jmp 0x14006c5d0`, a folded
  `jmp free_base`) forwards its target's arguments, so `operator delete`
  passes the pointer to `free`. Its return stays what the analysis found
  (`void`).
- An address `add` of an offset induction (a register that starts at zero,
  `xor r8d, r8d`, and steps) and a pointer takes the pointer as its base. A
  pointer phi built for the induction would start at null, and the
  optimizer would prove the loop's accesses undefined and delete it
  (yaml's vector reallocation).
- A tail jump to another function returns that function's value: its
  callers decide whether the result is read (`strtod` is `xor r8d, r8d;
  jmp common_strtod_l`, and its callers read xmm0). A function that returns
  a value and also leaves through a tail jump hands back the target's rax on
  that path, so the target returns when it defines rax: tracing's
  `event_enabled` (`xor eax, eax; ret`, else `jmp registry::event_enabled`)
  sits behind a `dyn Subscriber` slot no call site reads, and the lost
  `setne al` filtered out every event. A float result also
  counts when the caller reads xmm0 past a branch, as long as no other call
  comes first (`call lua_version; cmp rdi, 0x88; jne`, then `ucomisd`).
  A caller that returns right after the call hands its callers' reads on,
  unless another call comes first: the xmm0 it returns is then that call's
  (slint's `layout_info` derefs its item tree, then returns what `call rax`
  leaves; typed `double`, the deref wrapper lost its pointer and the
  dereference became undefined).
  A body that runs into another function's range tail-calls it too, with
  no `jmp` (ring's perlasm win64 prologue saves rdi/rsi, then `.pdata`
  opens the body at `$L$SEH_begin`). A thunk forwards the target's
  argument registers it leaves untouched and, when nothing before the
  transfer moves rsp, its stack arguments (`ChaCha20_ctr32`'s counter at
  `[rsp + 0x28]`).
- A jump-table index chain counts `dec`/`inc` as `sub`/`add` 1 (fmt's
  `dec eax; cmp eax, 0xe; ja`), so case values match the source switch.
  When the guard block is not next to the dispatch in decode order, the
  trace reads the guard block itself, not the instructions laid out before
  the dispatch. Before the dispatch, the trace ends on the extended register
  of a narrow load or move (`movsx eax, bl`: md4c's block type sits below
  its flags), on the base of `lea ecx, [rax - 0x101]` with the offset, and
  on a register masked or shifted in place (lua's `and eax, 0x7f`). It also
  ends on any other write to the traced register outside the dispatch block
  (`mov r14d, 5`, `xor r14d, r14d`, a call clobbering a volatile register):
  an older producer in decode order sits on one path only (rustc's
  enum-state loop in tracing-subscriber sets `lea r14, [r10 + 4]` on one path
  and clears r14 on another), and `mov [slot], imm` ends a trace on a memory
  slot the same way. Inside the dispatch block the lifter reads the value
  from before those instructions, so the trace continues past them. When the
  trace ends on a memory slot that the dispatch block loads and reshapes
  (zlib's `mov eax, [hold]; shr eax, 1; and eax, 3; jmp [table + rax*8]`),
  the switch reads the table load's index register right before that load.
- Discovery resolves a table before the case blocks that loop back to its
  dispatch exist. Once the CFG is complete, each switch is traced again:
  a step counts only when its block dominates the dispatch and no path from
  it to the dispatch rewrites the registers it relates (the chain's own
  in-place steps aside). When that trace reaches the same targets, each
  with as many case values, its index location and case values replace
  discovery's.
- A `cmov` into the traced register is a step only when one of its two
  values is a constant that fails the guard; the trace then follows the
  other value. The constant is the register's one reaching definition, a
  `mov reg, imm`, so this needs the complete CFG. `mov eax, 4; cmovae rax,
  rdx; cmp rax, 3; ja` indexes by rdx, and `sub rax, 2; cmovb rax, rbx` (rbx
  = 4) by rax before the cmov. Any other cmov ends the trace: `mov edx, 3;
  cmovae edx, r8d; cmp edx, 4; ja` reaches case 3 through the constant.
  Taking a cmov for a plain `mov` had switched OpenDevin's enum drops on a
  constant, and the optimizer folded their cases away.
- Inside the dispatch block the lifter reads the traced location at block
  entry, so a load or move there whose source register the block wrote
  first (`mov rdx, rcx; mov rax, [rdx]`) ends the trace. When the switch
  falls back to the table load's index register, that load is the scaled
  load writing the `jmp reg` target; other loads scheduled between it and
  the jump (`movzx ecx, word [rbx + 0x24]`) are skipped. A relative table
  writes its entry to another register (`movsxd rcx, [rax + 4*rcx]; add
  rax, rcx; jmp rax`), and then the last scaled load is the table load:
  without it, rustc -O0's `unguarded_kind_match` switched on the enum's
  address instead of its tag. A memory slot is read at the width and
  signedness of the load that produced the index: rustc's async state
  machines dispatch on `movzx eax, byte [rdx + 0x1d0]`, and the 8-byte read
  took the drop flag at +0x1d3 into the switch. backupD's second
  `MailboxTask::new` future then dispatched as resumed after completion.
- A table base kept in a callee-saved register follows full-width register
  copies backwards: a loop that saves it (`mov r15, r14`), reuses r14 for
  another table, and restores it (`mov r14, r15`) still dispatches through
  the first table; the VA-nearest `lea r14` named the other one, and
  backupD's parser switch was lifted as an indirect jump into itself.
- In a two-level `movzx eax, byte [rax + r12]` either register may hold the
  byte table. The constant comes from the register's write nearest by
  address (or, once the CFG is complete, its one reaching write): decode
  order is breadth-first and showed another block's `lea rax, [table]`,
  which made rax the table and r12 the index.
- An UNWIND_INFO without EHANDLER or UHANDLER has no language handler: the
  dword after its codes belongs to the next record. Reading it as a handler
  gave ring's `gcm::Key::new` a FuncInfo whose handlers were ordinary drop
  glue, and those functions were lifted as empty funclets.
- `[rax + r8]` with both registers still in their slots (before mem2reg)
  does not pick a pointer base: the runs after promotion choose it from the
  phis. Choosing rax there let a counter that starts at 0 become a null
  base, and the optimizer deleted every access (ring's `table_select`).
- `pcmpeq x, x` is all ones and `pcmpgt x, x` zero, whatever `x` holds: a
  callee-saved xmm the function never wrote would otherwise lift as two
  independent undefs that compare unequal (zlib's `slide_hash` mask).
- An analyzer string with control bytes is a table, not text (pugixml's
  chartype table starts `\3\3\3`): its global is the image's bytes, not
  the 32 the scan stopped at. A text string keeps its terminator. Rust text
  has none, so the scan can take the printable head of a larger constant
  (`Ts\ne` inside sha2's round-constant table): a string global grows to
  the furthest byte a constant-offset load or store through it reaches,
  since the optimizer folds bytes past a global's end to zero.
- A catch funclet continues at the address rax holds at its `ret`: the
  last store to rax in the returning block (fmt's catch first loads a
  string address into rax for a call).
- A direct call clobbers the four argument registers (a stack probe after
  `mov eax, N` does not): a read after it is the callee's value, never an
  incoming argument (`call _Stodx; movsd [rcx], xmm0`). A zeroing idiom
  (`xor eax, eax`, `vxorps xmm0, xmm0, xmm0`) reads nothing. Argument
  positions count xmm k and the k-th integer register as one slot.
- A function forwards an argument register to a direct callee that no path
  from its entry has written: in its entry block always, past it only when
  the callee's own body reads that register. An indirect call takes the
  untouched registers below the highest one it sets up (spdlog's sink call
  sets rcx and r8 and leaves rdx as it came in). A stack argument whose
  address the body takes (`lea rax, [rsp + 0xc8]`, passed by reference) is
  a parameter too.
- A catch runs after the runtime unwinds the frame to the try's low state:
  each unwind-map action between the call's state and that state becomes a
  cleanup pad ahead of the catchswitch, and the source nests a
  `try { } catch (...) { cleanup; throw; }` per pad inside the catch's try.
  Shared unwind destinations (invokes and cleanups) are cloned until each
  edge has its own.
- A data image slot run that code addresses (a vtable) brings the
  functions it names into a chosen function set, so an empty virtual method
  no instruction calls still gets a body.
- A function that jumps into another function's `.pdata` range, at blocks
  that function's own flow never reaches, owns a copy of that run: LLVM
  places a funclet's loop body among the parent's bytes (minecalc-o0's
  cleanup at 0x1400021f0 jumps to 0x1400021d9 and back). A parent with an
  unresolved indirect jump keeps the run to itself.
- Library matching: a lone `jmp` thunk whose target matched the worker its
  candidate calls is that candidate (`_localtime64_s`, `_fsopen`); among
  candidates with equal callee evidence the one plain C name wins; a long
  UCRT prefix (64 fixed bytes) names a function whose cold blocks follow
  its body (`common_fsopen<char>`). A runtime body the source still emits
  takes its address name, so it does not collide with the runtime's own
  object.
- `movmskps`/`movmskpd` read the whole vector (the general `MOV*rr` move
  rule used to copy the low bits).
- Signatures: a direct or conditional tail jump (`je push_back_grow`) and
  an indirect tail jump through a register (`mov rcx, [rcx]; jmp r8`)
  forward the argument registers the function left alone; an import
  thunk (`jmp [IAT slot]`) keeps the import's own signature. A body that
  writes no xmm0 passes its callee's float through at the width the
  callers read (`return strtod(s, 0)` is a double); when callers read
  both registers, such a body returns rax. A function that leaves only
  through tail jumps (`assert(s); jmp strlen`) defines rax there, a lone
  `jmp` thunk excepted. A 32-bit return its callers read as 64 bits
  widens (`xor eax, eax` on one path, a pointer on the other). A call
  followed by a `jmp` to a shared epilogue still returns its result.
  The C routines of fixed arity (`memcpy`, `strlen`, `strcmp`, ...) take
  exactly their standard argument count whatever the call sites store,
  and a caller forwards the ones it left alone, directly or through a
  `jmp [IAT slot]` thunk (`memcpy(dst, rdx, 0x28)`). A `<math.h>` import
  (`round`, `pow`, `ldexpf`, ...) takes its C prototype: call sites pass
  its floating values in xmm, which the integer-register inference never
  counts (MineCalc's `round` came out `i64 round()`, and the remainder 0).
- A PE section maps `VirtualSize` bytes, not `min(VirtualSize,
  SizeOfRawData)` as LLVM's `SectionRef::getSize()` answers for an image:
  the zero-filled tail of `.data` (merged `.bss`) is image data, and a
  relocated pointer into it becomes an `rv_image` address (Rust's stdout
  `ReentrantLock` lives there).
- Library linking takes a name only from the target toolchain's archives
  (`.lib` for MSVC, `.a` for MinGW): a libgcc `__bid_*` match in an MSVC
  image is a lifted body. An exact match needs only the entry chunk of a
  function whose cold blocks lie elsewhere (`~_Lockit` jumping to
  `LeaveCriticalSection(&_Lock0)`) when 16 bytes of it are fixed. On MSVC
  a jump into a library function is a tail call, not user code. The
  prefix pass (a hand-written CRT object's label opening a longer
  function) filters the database once, not once per function: backupD's
  219k functions classified in 15 min, now 1.5 min.
- rustc binaries: a stack probe call (`mov eax, N; call X; sub rsp, rax`)
  preserves rdx, so no pair return is inferred from a read after it. An
  indirect call whose rdx the code reads, or hands to a callee taking
  rdx, returns a pair, and so does an address-taken function that sets
  rdx before every `ret` (a vtable method returning `&dyn Any`), over a
  float guess. A `&dyn Trait` argument sizes its frame object from the
  vtable's size word, so fields written past the parts the function
  reads stay with it (std's panic payload `inner` pointer).
- `x - <image base>` is an RVA a runtime resolves against the module
  holding the data: the source stage subtracts `__ImageBase` instead
  (panic_unwind fills its ThrowInfo at run time). The image's TLS
  template is a `thread_local!` word array in Rust as it is a
  `thread_local` copy in C/C++.
- A source emit for a chosen function set (C, C++ and Rust) brings along
  every referenced function the runtime does not provide by name: a
  CRT-shaped stub in a Rust image (`lea rax, [x]; ret` matching
  `__local_stdio_printf_options`) is lifted, not linked. So does every
  non-startup, non-library function a relocated slot in writable data
  names: a Rust `Lazy` keeps its initializer in a `Cell<Option<fn()>>`
  inside the static, where no instruction addresses it, and the slot kept
  the original VA (tracing-log's `INFO_FIELDS`). The set follows tail-call
  edges as well as branch targets, so a function that falls into the next
  one's range brings it along.
- Winsock's import library binds its 1.1 API by ordinal; those ordinals
  are a fixed ABI, so `ws2_32`/`wsock32` ordinal imports take their names
  (`ws2_32!#7` is `getsockopt`).
- A 64-bit read of an IAT slot (`mov rbx, [WaitOnAddress]` before a loop
  that calls `rbx`) is the import's address, as the loader binds it. The
  slot's file bytes are the hint/name RVA, and an image global would fold
  the call target to that number. Cleanup then folds the register call
  into a call of the import that keeps the call site's own type;
  `revenant-lift-abi` rewrites only call sites typed like the callee, so
  such a call keeps its type when the declaration's signature changes.

The Clang frontend prints C++ free functions as `extern "C"` and
`noexcept(false)`, so `/EHsc` keeps the try blocks around their calls. Each
invoke gets its own try; a dispatch block several invokes share is cloned
per invoke. A loop tests at the header only when its exit edge leads to the
loop's follow, and the continuing edge is the successor that reaches the
latch without passing the header; a while-loop latch that also exits keeps
its exit test, and an edge into such a latch is a goto to its label, not a
`continue` that would skip the test. `atomicrmw` prints as a call of the
preamble's `revenant_atomic_rmw<W>` (a compare-exchange loop on `__sync`
or `_InterlockedCompareExchange*`), and `cmpxchg` as `revenant_cmpxchg<W>`
returning the old value; its success bit prints as `old == expected`. A
128-bit `cmpxchg` (`cmpxchg16b`) has no helper and names an undefined one,
so the build fails instead of exchanging non-atomically. A switch case extends by the condition's own signedness, so
`case 255` on an `unsigned char` stays 255. A call's static type is its
callee's return type, converted to the value's recovered type. Narrow
add/sub/mul/shl results are cast back to their type (C computes them in
int), and an equality between narrow operands of different signedness
casts the right side to the left's type. A load or store whose debug type
has another width than the IR integer uses the IR width. A function passed
to a pointer or integer parameter decays, then casts. A switch edge
leaving the structured region becomes a goto. A store to the return slot
becomes `return v` only when the return block holds nothing else with a
side effect. A loop prints as `for (init; ; step)` only when the latch is
the header's one in-loop predecessor: another edge back to the header
prints as `continue`, which would run the step. An `if` arm whose entry
block is no member of the region is a jump to it, never a fall into the
blocks it dominates. A latch ending in an invoke (`++it` with cleanups)
prints its call. An instruction's debug type comes from the records that
describe it; the parameter records placed before it say nothing about it.
A function's recovered return type that contradicts its IR return (an
integer for a double, another width, `void` for a value) yields to the IR.
`trunc` to `i1` tests bit 0 (`(x & 1)`), floating add and multiply keep
the parentheses of a right operand (rounding happens at each step), and an
integer-to-float conversion casts its operand to the instruction's
signedness first. A `for` header claims its init and step stores only
when it prints, and only when the step is the latch's one store (a
pointer twin of the induction variable would be lost); a loop printed as
labels keeps them. A loop's body is the blocks that reach its latch
without passing its header: an outer loop that re-enters the header is no
part of it. Pointer offsets and subscripts print signed (`p + -8LL`):
clang lowers an unsigned offset to `getelementptr inbounds nuw`, and a
lifted negative offset would be poison. A parameter whose recovered type
contradicts its IR type (an integer for a double in xmm1) takes the IR
type, and an integer slot wider than 128 bits (`i256`, a ymm copy) is an
array of 64-bit words, so accesses past the first 8 bytes stay in bounds.
A memory read prints inline only where every use of its chain still sees
the same memory: a chain value with several uses (`here = lcode + (hold &
lmask)`) gets its read in a temporary when a use follows a write, or sits
in another block than a direct successor with no write before it. Address
arithmetic whose base is a constant integer turned into a pointer (LLVM
folds `vector<bool>` index math into `gep (inttoptr 0xE000000000000000)`)
adds in `unsigned long long`: it relies on 64-bit wraparound, which C
pointer arithmetic leaves undefined.

## Driver

```text
revenant-decompile <pe> [--func <va|name>]... [--lang c|cpp|rust]
                        [--meta none|embedded|pdb]
revenant-decompile <pe> [--func <va|name>]... [--func-file <path>]
                        [--lang c|cpp|rust]
                        [--emit asm|ir-raw|ir-clean|ir-final|source]
                        [-o <base>] [--patterns] [--list [--classify]]
                        [--libdb <path>] [--map <path>] [--time]
```


`--meta` defaults to `embedded`. `none` keeps imported symbols for linking
and uses generic names for functions and data. `pdb` is accepted but reports
`not implemented yet`.
`embedded` keeps exports, retained COFF symbols and RTTI names. It attaches
source locations, panic messages, EH catch types, assertion/file/function
strings, and RTTI class/vtable data to IR as `!rev.source`, `!rev.panic`,
`!rev.eh.types`, `!rev.class`, `!rev.strings`, and `!rev.types`. `none` drops
embedded names and metadata, but retains data bytes and import names.

`--list --classify --libdb=<path>` prints `user-entry<TAB><va>` followed by
one row per function with its name and `user`, `library`, or `startup`
classification. It traces the PE entry through CRT startup to the user entry
(including MinGW's startup call convention), follows direct calls and
address-taken function pointers from user code, and stops at library matches.
Execution that runs off an instruction into another function's start (a
hand-written routine whose entry points are a one-line prologue before a
shared body, backupD's `vzeroupper` stubs) reaches that function: the lift
emits the edge as a tail call, so the body must be emitted too.
When the user's first call reaches an unmatched MinGW constructor-list
dispatcher, that hook and code reachable only through it are treated as
runtime. An adjacent `libdb.json` is optional by default; an explicitly
supplied missing database is an error. `--func-file=<path>` reads one selector
per line.

`-o <base>` writes `<base>.asm.txt`, `<base>.ir-raw.ll`, `<base>.ir-clean.ll`,
`<base>.ir-final.ll`, `<base>.source.<c|cpp|rs>` and `<base>.manifest.txt`
(only the stages that ran). `--time` prints the elapsed time of each stage.
`--no-artifacts` prints the requested stage on stdout without writing any
artifact file. The ir-final artifact text is printed on a background thread
while the source stage reads the same module.
`REVENANT_SERIAL_ARTIFACT_PRINT=1` keeps that print on the main thread, and
`REVENANT_ARTIFACT_TIMING=1` reports what the artifact path costs.

`--list --classify` uses `Session::classifyFunctions`. It traces the user
entry and reachability from the PE entry even without a library database;
without a database, functions outside those reachable sets are reported as
`unclassified`. With a database, matched functions are reported as `library`
and their names are used in the listing. The IR pipeline adds
`"revenant.user"="true"` to user-reachable definitions and
`"revenant.lib"="<name>"` to matched library definitions, independent of
metadata mode. C++ deoptimization uses these attributes to keep runtime and
startup functions out of user-code transformations.

For MinGW executables, startup reaches `main` through the CRT after loading
`argc`, `argv`, and `envp` into the Windows argument registers. The classifier
uses that call setup to find `main` instead of selecting the largest reachable
tail target. It also keeps the first `main` call that reaches a constructor-table
dispatcher in the runtime set, rather than marking the dispatcher as user code.
Without `--func` every discovered function is decompiled; a Windows command
line holds a few hundred `--func` arguments, so chunk large sets or use
`--func-file`.

`test/meta-mode/invariant.py` samples 300 functions per release binary with
seed 211009, normalizes identifiers, type names and block labels, then
compares final IR for `none` and `embedded`. Names and types may differ
between the modes; control flow, statements and call argument counts may
not. A function that crashes in both modes is counted separately and
excluded; a one-mode crash or differing IR fails the check.
For a full-binary run without retaining intermediate `.ll` dumps, add
`--whole`; this also passes `--no-artifacts` to the driver. A binary that
crashes the driver in both modes prints `SKIP` there and is excluded the
same way, because the two modes agree and the crash itself is an engine
bug to file on the bug board.
`test/meta-mode/recovery-report.py` compares sampled real names with oracle
PDB or map symbols. Both scripts accept `--all-release`.

```text
python test/meta-mode/invariant.py --exe <revenant-decompile.exe> --corpus <target/parity> --all-release --sample 300 --seed 211009
python test/meta-mode/recovery-report.py --exe <revenant-decompile.exe> --corpus <target/parity> --pdbutil <llvm-pdbutil.exe> --all-release --sample 300 --seed 211009
python test/meta-mode/invariant.py --exe <revenant-decompile.exe> --corpus <target/parity> --targets c-o2 cpp-o2 rust-o2 cpp-gcc-o2 --whole
```

## Rust path

The `source` stage runs `rustc -Zrevenant-decompile=<file.ll> -` from the
fork's stage-1 build (`REVENANT_RUSTC` overrides the path). rustc requires an
input name, the fork never reads it, and the generated crate comes back on
stdout. A pair-returning indirect call targets lifted code, so it calls
through the Rust ABI (rax:rdx), not `extern "C"` (xmm0 for i128). The
panic runtime entry `__rustc::__rust_start_panic` hands the payload's
`Box<dyn Any + Send>` (from its vtable's `take_box`) to the host std's
`resume_unwind`: a lifted throw carries the original image's canary,
which the host catch rejects as foreign. LLVM's named float constants
(`+inf`, `-qnan`, `nan(0x1)`) become `f64::from_bits`, and an `i1` call
argument (or one whose callee prints the parameter as `bool`) is tested
for its low bit, since no integer `as` reaches a `bool` parameter. The
memory intrinsics and the C memory routines become `core::ptr::copy` and
`write_bytes` behind a zero-length guard: a lifted caller hands `memcpy`
equal pointers, or null with length 0, both of which `core::ptr`'s
debug checks reject. A signed `icmp` on pointer operands (`len >= 0` on a
pointer-typed value) compares them as `i64`: Rust orders raw pointers as
unsigned addresses (a `null` operand is `0i64`, having no pointee type).
`atomicrmw` is `AtomicUN::from_ptr(p).fetch_<op>(v, SeqCst)`, and `cmpxchg`
calls the crate's `rv_cmpxchg_uN` (`compare_exchange` with SeqCst, either
result is the old value); a 128-bit one is `rv_unsupported`.

A call names its callee by the identifier the callee is printed under
(its debug name, which the lift keeps when it renames a shared library
name to `sub_<VA>`). A direct call whose arguments or result differ in
number or in float-ness from the callee's declaration (a `.decl` bound to
the definition, a library routine linked by name whose lifted signature
is not the runtime's: backupD's `truncf(f64)` against a 4-parameter
`truncf`) calls the callee's address as a function pointer typed from the
call site, in the callee's own ABI (`extern "C"` for a declaration, Rust
for a lifted definition); a variadic callee is always called directly.
An indirect call types each argument from its own operand. A return
prints as `bool` exactly when the IR returns `i1`, whatever the debug
type says: the body returns an `i1` bare and casts other integers with
`as _`, and neither reaches the other. `uitofp`/`sitofp` of an `i1` go
through `u8`/`i8` (true is 1.0 and -1.0), since no `bool as f64` exists,
and an undefined float (`truncf(float undef)`) is `0.0`.

The fork must stay linear in the module and in each function: backupD's
650 MB source IR, with one 193k-instruction function of byte shuffles,
went from never finishing to 4 min. The dump shares one
`ModuleSlotTracker`, never asks a `void` instruction for its slot, and
takes every instruction's text from one print of the whole module (an
annotation writer records each span): `Instruction::print` builds a writer
that walks all global objects per call. In a body, fresh names resume
their suffix per base; a pure value is cached for reuse only when bound
(single-use chains would copy their subtree at every level); inside the
dispatch loop a bound value reads its function-scope binding even before
its block is printed (inlining it would unfold the DAG of its operands);
spilled allocas index their mentions once; and the signedness walk is
skipped when no param or local carries a DI type.

## Checking a binary

```text
revenant-decompile target\parity\c-o0\c-o0.exe --lang c --time -o out\c-o0 \
    --func 0x140001000 --func 0x140001080 ...
clang-cl /c out\c-o0.source.c
```

On `c-o0`, `cpp-o2` and `rust-o0` the first 20 functions take 0.2 to 0.7 s per
run; the analysis stage dominates.

## Corpus robustness

`tools/revenant-decompile/robustness.py` scans every immediate corpus
directory for PE headers, including files without an executable extension.
It runs final IR and C/C++ emission for every PE with a separate timeout.
It copies the executable and adjacent DLLs before starting, so runs never
lock the integrator's executable. Results resume only for the same
executable SHA-256. A changed executable reruns every target.

```text
python tools/revenant-decompile/robustness.py --exe <revenant-decompile.exe> \
  --corpus <target/parity> --output <scratch/results> \
  --report docs/robustness.md --timeout 180 --workers 6
```

The report includes completed/expected invocation counts, final definition
counts, returned failures by stage and process-failure clusters. `unknown`
counts mean the process stopped before producing final IR. Crash stack
entries identify the current lift VA or function-pass name without logging
every successful function.
