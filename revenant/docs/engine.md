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
