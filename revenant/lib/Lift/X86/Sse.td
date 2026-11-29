//===- Sse.td - SSE/SSE2/SSE4.1/SSE4.2/SSSE3 lift semantics -------------===//
//
// Lane moves, scalar float ops on lane 0, cvt*, shuffles/unpack/pshufb,
// packed integer ops, compare masks, movmsk, ptest, pblendvb, pcmpe stri.
// Ports crates/lift/src/sse.rs and packed.rs (h-merge reference).
//
// Conventions (per Swe2LiftGen's frozen hook list):
// - Vector regs are i128 values in the DSL. rv_op N reads the Nth declared
//   operand (outs first); use positional form everywhere except $dst, whose
//   name is stable across every def here.
// - Legacy SSE forms merge into the destination (rv_set); VEX 128-bit forms
//   zero the upper lanes of the root (rv_setz).
// - Scalar float ops work on lane 0 only: rv_xlane0f32/f64 extracts it,
//   rv_xsetlane0f* merges a new lane 0 over the old upper lanes (legacy
//   reg-reg, VEX merge), rv_xnewlane0f* builds a fresh vector with undef
//   upper lanes (memory loads, matching the reference).
// - rv_fcmpf and rv_ptest are flags-only and store ZF/PF/CF eagerly;
//   rv_cpred reads the flag slots directly.
// - RVMatch globs cover _ND/_EVEX/_NF twins of the same base name; exact
//   RVLift entries are used where operand names or arity differ.
//
//===----------------------------------------------------------------------===//

// DSL operators (emitted by -gen-revenant-lift; implemented on
// X86LiftContext::vop or as direct IRBuilder calls).
class RVOp;
def rv_xlane0f32    : RVOp; // (rv_xlane0f32 x_i128): float lane 0
def rv_xlane0f64    : RVOp; // (rv_xlane0f64 x_i128): double lane 0
def rv_xsetlane0f32 : RVOp; // (rv_xsetlane0f32 x_i128, f): keep upper lanes
def rv_xsetlane0f64 : RVOp; // (rv_xsetlane0f64 x_i128, f): keep upper lanes
def rv_xnewlane0f32 : RVOp; // (rv_xnewlane0f32 f): fresh vector, undef upper
def rv_xnewlane0f64 : RVOp; // (rv_xnewlane0f64 f): fresh vector, undef upper
def rv_floadf32     : RVOp; // (rv_floadf32 addr_i64): float load
def rv_floadf64     : RVOp; // (rv_floadf64 addr_i64): double load
def rv_pshufd       : RVOp; // (rv_pshufd x, imm)
def rv_pshufhw      : RVOp; // (rv_pshufhw x, imm)
def rv_pshuflw      : RVOp; // (rv_pshuflw x, imm)
def rv_shufps       : RVOp; // (rv_shufps a, b, imm)
def rv_shufpd       : RVOp; // (rv_shufpd a, b, imm)
def rv_phadd        : RVOp; // (rv_phadd ebits, a, b): per-128-lane pairwise add
def rv_pmulh        : RVOp; // (rv_pmulh signed, a, b): packed i16 high multiply
def rv_punpckl      : RVOp; // (rv_punpckl ebits, a, b): interleave low half
def rv_punpckh      : RVOp; // (rv_punpckh ebits, a, b): interleave high half
def rv_pshufb       : RVOp; // (rv_pshufb a, b): SSSE3 byte shuffle
def rv_pinsrw       : RVOp; // (rv_pinsrw x, val, imm)
def rv_pinsrb       : RVOp; // (rv_pinsrb x, val, imm)
def rv_vec          : RVOp; // (rv_vec "kind", ebits, args...): typed vecOp at the operand width
def rv_vshift       : RVOp; // (rv_vshift "psrl"|"psll"|"psra", ebits, vec, cnt)
def rv_pslldq       : RVOp; // (rv_pslldq x, imm): whole-register shift left
def rv_psrldq       : RVOp; // (rv_psrldq x, imm): whole-register shift right
def rv_pmovmskb     : RVOp; // (rv_pmovmskb x): i128 -> i32 sign mask
def rv_movmskps     : RVOp; // (rv_movmskps x): i128 -> i32
def rv_movmskpd     : RVOp; // (rv_movmskpd x): i128 -> i32
def rv_ptest        : RVOp; // (rv_ptest a, b[, sign element bits]): flags-only
def rv_maskload : RVOp; // (rv_maskload width, element bits, mask, address)
def rv_maskstore : RVOp; // (rv_maskstore width, element bits, address, mask, data)
def rv_vbroadcast : RVOp; // (rv_vbroadcast width, ebits, scalar): repeat scalar
def rv_vbroadcastb  : RVOp; // (rv_vbroadcastb val): low byte splat -> i128
def rv_vcvtdq2ps   : RVOp; // (rv_vcvtdq2ps x): signed 4xi32 -> 4xf32
def rv_vcvtps2dq   : RVOp; // (rv_vcvtps2dq x): 4xf32 -> rounded 4xi32
def rv_vcvttps2dq  : RVOp; // (rv_vcvttps2dq x): 4xf32 -> truncated 4xi32
def rv_vcvttpd2dq  : RVOp; // (rv_vcvttpd2dq x): 2xf64 -> truncated 2xi32, zero high lanes
def rv_vcvtdq2pd   : RVOp; // (rv_vcvtdq2pd x): low 2xi32 -> 2xf64 as i128
def rv_vcvtps2pd   : RVOp; // (rv_vcvtps2pd x): low 2xf32 -> 2xf64 as i128
def rv_vcvtpd2ps   : RVOp; // (rv_vcvtpd2ps x): low 2xf64 -> 2xf32 as i128
def rv_xroundsd     : RVOp; // (rv_xroundsd x, imm): round lane 0 double
def rv_xroundss     : RVOp; // (rv_xroundss x, imm): round lane 0 float
def rv_pcmpextest   : RVOp; // (rv_pcmpextest kind, x, m, imm): pcmpestr flags-only
def rv_pcmpistest   : RVOp; // (rv_pcmpistest kind, x, m, imm): pcmpistr flags-only
def rv_cmps         : RVOp; // (rv_cmps "ss"|"sd", merge, a, b, imm): CMPSS/CMPSD mask

// ---- unaligned/alignment-insensitive full-vector moves ----------------------
// The aligned forms (MOVAPS/MOVAPD/MOVDQA) come from pattern inversion for
// free; the unaligned/integer-domain twins have no direct patterns, so they
// are spelled out here. All are plain 128-bit copies.
foreach I = [MOVDQUrm, MOVDQArm] in
def : RVLift { let Insn = I; dag Body = (rv_set $dst, (rv_op 0)); }
foreach I = [MOVDQUmr, MOVDQAmr] in
def : RVLift { let Insn = I; dag Body = (rv_store (rv_addr $dst), (rv_op 1)); }
def : RVMatch { string Glob = "MOVDQArr"; dag Body = (rv_set $dst, (rv_op 0)); }
def : RVMatch { string Glob = "MOVDQUrr"; dag Body = (rv_set $dst, (rv_op 0)); }
def : RVMatch { string Glob = "MOVAPSrr"; dag Body = (rv_set $dst, (rv_op 0)); }
def : RVMatch { string Glob = "MOVAPDrr"; dag Body = (rv_set $dst, (rv_op 0)); }
def : RVMatch { string Glob = "MOVUPSrr"; dag Body = (rv_set $dst, (rv_op 0)); }
def : RVMatch { string Glob = "VMOVDQUrr"; dag Body = (rv_setz $dst, (rv_op 0)); }
def : RVMatch { string Glob = "VMOVDQArr*"; dag Body = (rv_setz $dst, (rv_op 0)); }
def : RVMatch { string Glob = "VMOVAPSrr"; dag Body = (rv_setz $dst, (rv_op 0)); }
def : RVMatch { string Glob = "VMOVAPDrr*"; dag Body = (rv_setz $dst, (rv_op 0)); }
def : RVMatch { string Glob = "VMOVUPSrr"; dag Body = (rv_setz $dst, (rv_op 0)); }
// YMM-only: low 128 unmodeled, upper lanes untouched by this slice.

// ---- movd/movq lane moves ---------------------------------------------------
// movd/movq xmm<->gpr/mem: zero-extend into the xmm, truncate out of it.
def : RVMatch {
  string Glob = "MOVDI2PDIrr";
  dag Body = (rv_set $dst, (rv_zext 128, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VMOVDI2PDIrr";
  dag Body = (rv_setz $dst, (rv_zext 128, (rv_op 0)));
}
def : RVMatch {
  string Glob = "MOVDI2PDIrm";
  dag Body = (rv_set $dst, (rv_zext 128, (rv_load 32, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VMOVDI2PDIrm";
  dag Body = (rv_setz $dst, (rv_zext 128, (rv_load 32, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "MOV64toPQIrr";
  dag Body = (rv_set $dst, (rv_zext 128, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VMOV64toPQIrr";
  dag Body = (rv_setz $dst, (rv_zext 128, (rv_op 0)));
}
def : RVMatch {
  string Glob = "MOVQI2PQIrm";
  dag Body = (rv_set $dst, (rv_zext 128, (rv_load 64, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VMOVQI2PQIrm";
  dag Body = (rv_setz $dst, (rv_zext 128, (rv_load 64, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "MOVPQIto64rr";
  dag Body = (rv_set $dst, (rv_trunc 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VMOVPQIto64rr";
  dag Body = (rv_set $dst, (rv_trunc 64, (rv_op 0)));
}
// movd/movq xmm -> mem truncates the low lane.
def : RVMatch {
  string Glob = "MOVPDI2DImr";
  dag Body = (rv_store (rv_addr $dst), (rv_trunc 32, (rv_op 1)));
}
def : RVMatch {
  string Glob = "MOVPQIto64mr";
  dag Body = (rv_store (rv_addr $dst), (rv_trunc 64, (rv_op 1)));
}
def : RVMatch {
  string Glob = "VMOVPDI2DImr";
  dag Body = (rv_store (rv_addr $dst), (rv_trunc 32, (rv_op 1)));
}
def : RVMatch {
  string Glob = "VMOVPQIto64mr";
  dag Body = (rv_store (rv_addr $dst), (rv_trunc 64, (rv_op 1)));
}
// movq m64, xmm (66 0F D6) stores the low qword only; movq xmm, xmm
// (66 0F D6 and F3 0F 7E register forms) copies it and zeroes the upper one.
def : RVMatch {
  string Glob = "MOVPQI2QImr";
  dag Body = (rv_store (rv_addr $dst), (rv_trunc 64, (rv_op 1)));
}
def : RVMatch {
  string Glob = "VMOVPQI2QImr";
  dag Body = (rv_store (rv_addr $dst), (rv_trunc 64, (rv_op 1)));
}
def : RVMatch {
  string Glob = "MOVPQI2QIrr";
  dag Body = (rv_set $dst, (rv_zext 128, (rv_trunc 64, (rv_op 1))));
}
def : RVMatch {
  string Glob = "VMOVPQI2QIrr";
  dag Body = (rv_setz $dst, (rv_zext 128, (rv_trunc 64, (rv_op 1))));
}
def : RVMatch {
  string Glob = "MOVZPQILo2PQIrr";
  dag Body = (rv_set $dst, (rv_zext 128, (rv_trunc 64, (rv_op 1))));
}
def : RVMatch {
  string Glob = "VMOVZPQILo2PQIrr";
  dag Body = (rv_setz $dst, (rv_zext 128, (rv_trunc 64, (rv_op 1))));
}

// ---- scalar float moves (lane 0, keep/zero upper) ---------------------------
// Legacy reg-reg: keep upper lanes. Memory loads: fresh lane 0 (reference
// leaves the upper lanes undef). Memory stores: lane 0 only.
def : RVMatch {
  string Glob = "MOVSSrr";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0), (rv_xlane0f32 (rv_op 1))));
}
def : RVMatch {
  string Glob = "MOVSDrr";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0), (rv_xlane0f64 (rv_op 1))));
}
def : RVMatch {
  string Glob = "MOVSSrm";
  dag Body = (rv_set $dst, (rv_xnewlane0f32 (rv_floadf32 (rv_addr $src))));
}
def : RVMatch {
  string Glob = "MOVSDrm";
  dag Body = (rv_set $dst, (rv_xnewlane0f64 (rv_floadf64 (rv_addr $src))));
}
def : RVMatch {
  string Glob = "MOVSSmr";
  dag Body = (rv_store (rv_addr $dst), (rv_xlane0f32 (rv_op 1)));
}
def : RVMatch {
  string Glob = "MOVSDmr";
  dag Body = (rv_store (rv_addr $dst), (rv_xlane0f64 (rv_op 1)));
}
// VEX blends: dst = src1 with lane 0 from src2 (reg or memory).
def : RVMatch {
  string Glob = "VMOVSSrr*";
  dag Body = (rv_setz $dst, (rv_xsetlane0f32 (rv_op 0), (rv_xlane0f32 (rv_op 1))));
}
def : RVMatch {
  string Glob = "VMOVSDrr*";
  dag Body = (rv_setz $dst, (rv_xsetlane0f64 (rv_op 0), (rv_xlane0f64 (rv_op 1))));
}
def : RVMatch {
  string Glob = "VMOVSSrm";
  dag Body = (rv_setz $dst, (rv_xnewlane0f32 (rv_floadf32 (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VMOVSDrm";
  dag Body = (rv_setz $dst, (rv_xnewlane0f64 (rv_floadf64 (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VMOVSSmr";
  dag Body = (rv_store (rv_addr $dst), (rv_xlane0f32 (rv_op 1)));
}
def : RVMatch {
  string Glob = "VMOVSDmr";
  dag Body = (rv_store (rv_addr $dst), (rv_xlane0f64 (rv_op 1)));
}
// Partial low/high moves keep the other half of the destination: the halves
// are 128-bit shifts (a 64-bit mask constant reaches only the low qword).
foreach Op = ["MOVLPDrm", "MOVLPSrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_or (rv_shl (rv_lshr $src1, (rv_imm 64)), (rv_imm 64)),
                                    (rv_zext 128, (rv_load 64, (rv_addr $src2))))); }
foreach Op = ["VMOVLPDrm", "VMOVLPSrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_setz $dst, (rv_or (rv_shl (rv_lshr $src1, (rv_imm 64)), (rv_imm 64)),
                                     (rv_zext 128, (rv_load 64, (rv_addr $src2))))); }
foreach Op = ["MOVHPDrm", "MOVHPSrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_or (rv_zext 128, (rv_trunc 64, $src1)),
      (rv_shl (rv_zext 128, (rv_load 64, (rv_addr $src2))), (rv_imm 64)))); }
foreach Op = ["VMOVHPDrm", "VMOVHPSrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_setz $dst, (rv_or (rv_zext 128, (rv_trunc 64, $src1)),
      (rv_shl (rv_zext 128, (rv_load 64, (rv_addr $src2))), (rv_imm 64)))); }
foreach Op = ["MOVLPDmr", "MOVLPSmr", "VMOVLPDmr", "VMOVLPSmr"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_store (rv_addr $dst), (rv_trunc 64, $src)); }
foreach Op = ["MOVHPDmr", "MOVHPSmr", "VMOVHPDmr", "VMOVHPSmr"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_store (rv_addr $dst), (rv_trunc 64, (rv_lshr $src, (rv_imm 64)))); }
// movhlps: high qword of the second source into the low half; movlhps: the
// low qword of the second source into the high half.
def : RVMatch { string Glob = "MOVHLPSrr";
  dag Body = (rv_set $dst, (rv_or (rv_shl (rv_lshr $src1, (rv_imm 64)), (rv_imm 64)),
                                  (rv_lshr $src2, (rv_imm 64)))); }
def : RVMatch { string Glob = "VMOVHLPSrr";
  dag Body = (rv_setz $dst, (rv_or (rv_shl (rv_lshr $src1, (rv_imm 64)), (rv_imm 64)),
                                   (rv_lshr $src2, (rv_imm 64)))); }
def : RVMatch { string Glob = "MOVLHPSrr";
  dag Body = (rv_set $dst, (rv_or (rv_zext 128, (rv_trunc 64, $src1)),
    (rv_shl (rv_zext 128, (rv_trunc 64, $src2)), (rv_imm 64)))); }
def : RVMatch { string Glob = "VMOVLHPSrr";
  dag Body = (rv_setz $dst, (rv_or (rv_zext 128, (rv_trunc 64, $src1)),
    (rv_shl (rv_zext 128, (rv_trunc 64, $src2)), (rv_imm 64)))); }
// movshdup/movsldup duplicate the odd/even dwords (pshufd 0xF5 / 0xA0).
foreach Op = ["MOVSHDUPrr", "MOVSHDUPrm"] in
  def : RVMatch { string Glob = Op; dag Body = (rv_set $dst, (rv_pshufd $src, 245)); }
foreach Op = ["VMOVSHDUPrr", "VMOVSHDUPrm"] in
  def : RVMatch { string Glob = Op; dag Body = (rv_setz $dst, (rv_pshufd $src, 245)); }
foreach Op = ["MOVSLDUPrr", "MOVSLDUPrm"] in
  def : RVMatch { string Glob = Op; dag Body = (rv_set $dst, (rv_pshufd $src, 160)); }
foreach Op = ["VMOVSLDUPrr", "VMOVSLDUPrm"] in
  def : RVMatch { string Glob = Op; dag Body = (rv_setz $dst, (rv_pshufd $src, 160)); }
// addsubps/addsubpd (see vecOp).
foreach Op = ["ADDSUBPSrr", "ADDSUBPSrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_vec "addsub", 32, $src1, $src2)); }
foreach Op = ["ADDSUBPDrr", "ADDSUBPDrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_vec "addsub", 64, $src1, $src2)); }
foreach Op = ["VADDSUBPSrr", "VADDSUBPSrm", "VADDSUBPSYrr", "VADDSUBPSYrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_setz $dst, (rv_vec "addsub", 32, $src1, $src2)); }
foreach Op = ["VADDSUBPDrr", "VADDSUBPDrm", "VADDSUBPDYrr", "VADDSUBPDYrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_setz $dst, (rv_vec "addsub", 64, $src1, $src2)); }
def : RVMatch {
  string Glob = "MOVDDUPrm";
  dag Body = (rv_set $dst, (rv_or (rv_zext 128, (rv_load 64, (rv_addr $src))),
                                     (rv_shl (rv_zext 128, (rv_load 64, (rv_addr $src))), (rv_imm 64))));
}
def : RVMatch {
  string Glob = "MOVDDUPrr";
  dag Body = (rv_set $dst, (rv_or (rv_zext 128, (rv_trunc 64, (rv_op 0))),
                                     (rv_shl (rv_zext 128, (rv_trunc 64, (rv_op 0))), (rv_imm 64))));
}

// ---- scalar float arithmetic (lane 0) ---------------------------------------
// Legacy: dst lane 0 = dst lane 0 OP src (reg lane 0 or memory scalar),
// upper lanes kept. VEX: dst = src1 with lane 0 replaced.
def : RVMatch {
  string Glob = "ADDSSrr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0),
    (rv_ffadd (rv_xlane0f32 (rv_op 0)), (rv_xlane0f32 (rv_op 1)))));
}
def : RVMatch {
  string Glob = "ADDSDrr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0),
    (rv_ffadd (rv_xlane0f64 (rv_op 0)), (rv_xlane0f64 (rv_op 1)))));
}
def : RVMatch {
  string Glob = "SUBSSrr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0),
    (rv_ffsub (rv_xlane0f32 (rv_op 0)), (rv_xlane0f32 (rv_op 1)))));
}
def : RVMatch {
  string Glob = "SUBSDrr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0),
    (rv_ffsub (rv_xlane0f64 (rv_op 0)), (rv_xlane0f64 (rv_op 1)))));
}
def : RVMatch {
  string Glob = "MULSSrr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0),
    (rv_ffmul (rv_xlane0f32 (rv_op 0)), (rv_xlane0f32 (rv_op 1)))));
}
def : RVMatch {
  string Glob = "MULSDrr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0),
    (rv_ffmul (rv_xlane0f64 (rv_op 0)), (rv_xlane0f64 (rv_op 1)))));
}
def : RVMatch {
  string Glob = "DIVSSrr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0),
    (rv_ffdiv (rv_xlane0f32 (rv_op 0)), (rv_xlane0f32 (rv_op 1)))));
}
def : RVMatch {
  string Glob = "DIVSDrr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0),
    (rv_ffdiv (rv_xlane0f64 (rv_op 0)), (rv_xlane0f64 (rv_op 1)))));
}
def : RVMatch {
  string Glob = "MINSSrr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0),
    (rv_fminnum (rv_xlane0f32 (rv_op 0)), (rv_xlane0f32 (rv_op 1)))));
}
def : RVMatch {
  string Glob = "MINSDrr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0),
    (rv_fminnum (rv_xlane0f64 (rv_op 0)), (rv_xlane0f64 (rv_op 1)))));
}
def : RVMatch {
  string Glob = "MAXSSrr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0),
    (rv_fmaxnum (rv_xlane0f32 (rv_op 0)), (rv_xlane0f32 (rv_op 1)))));
}
def : RVMatch {
  string Glob = "MAXSDrr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0),
    (rv_fmaxnum (rv_xlane0f64 (rv_op 0)), (rv_xlane0f64 (rv_op 1)))));
}
def : RVMatch {
  string Glob = "SQRTSSr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0),
    (rv_fsqrt (rv_xlane0f32 (rv_op 1)))));
}
def : RVMatch {
  string Glob = "SQRTSDr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0),
    (rv_fsqrt (rv_xlane0f64 (rv_op 1)))));
}
// Memory RHS forms: scalar loaded from the address operand.
def : RVMatch {
  string Glob = "ADDSSrm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0),
    (rv_ffadd (rv_xlane0f32 (rv_op 0)), (rv_floadf32 (rv_addr $src2)))));
}
def : RVMatch {
  string Glob = "ADDSDrm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0),
    (rv_ffadd (rv_xlane0f64 (rv_op 0)), (rv_floadf64 (rv_addr $src2)))));
}
def : RVMatch {
  string Glob = "SUBSSrm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0),
    (rv_ffsub (rv_xlane0f32 (rv_op 0)), (rv_floadf32 (rv_addr $src2)))));
}
def : RVMatch {
  string Glob = "SUBSDrm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0),
    (rv_ffsub (rv_xlane0f64 (rv_op 0)), (rv_floadf64 (rv_addr $src2)))));
}
def : RVMatch {
  string Glob = "MULSSrm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0),
    (rv_ffmul (rv_xlane0f32 (rv_op 0)), (rv_floadf32 (rv_addr $src2)))));
}
def : RVMatch {
  string Glob = "MULSDrm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0),
    (rv_ffmul (rv_xlane0f64 (rv_op 0)), (rv_floadf64 (rv_addr $src2)))));
}
def : RVMatch {
  string Glob = "DIVSSrm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0),
    (rv_ffdiv (rv_xlane0f32 (rv_op 0)), (rv_floadf32 (rv_addr $src2)))));
}
def : RVMatch {
  string Glob = "DIVSDrm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0),
    (rv_ffdiv (rv_xlane0f64 (rv_op 0)), (rv_floadf64 (rv_addr $src2)))));
}
def : RVMatch {
  string Glob = "MINSSrm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0),
    (rv_fminnum (rv_xlane0f32 (rv_op 0)), (rv_floadf32 (rv_addr $src2)))));
}
def : RVMatch {
  string Glob = "MINSDrm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0),
    (rv_fminnum (rv_xlane0f64 (rv_op 0)), (rv_floadf64 (rv_addr $src2)))));
}
def : RVMatch {
  string Glob = "MAXSSrm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0),
    (rv_fmaxnum (rv_xlane0f32 (rv_op 0)), (rv_floadf32 (rv_addr $src2)))));
}
def : RVMatch {
  string Glob = "MAXSDrm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0),
    (rv_fmaxnum (rv_xlane0f64 (rv_op 0)), (rv_floadf64 (rv_addr $src2)))));
}
def : RVMatch {
  string Glob = "SQRTSSm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0),
    (rv_fsqrt (rv_floadf32 (rv_addr $src2)))));
}
def : RVMatch {
  string Glob = "SQRTSDm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0),
    (rv_fsqrt (rv_floadf64 (rv_addr $src2)))));
}

// ---- scalar float conversions -----------------------------------------------
def : RVMatch {
  string Glob = "CVTSI2SSrr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0), (rv_sitofpf32 (rv_op 1))));
}
def : RVMatch {
  string Glob = "CVTSI642SSrr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0), (rv_sitofpf32 (rv_op 1))));
}
def : RVMatch {
  string Glob = "CVTSI2SDrr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0), (rv_sitofpf64 (rv_op 1))));
}
def : RVMatch {
  string Glob = "CVTSI642SDrr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0), (rv_sitofpf64 (rv_op 1))));
}
def : RVMatch {
  string Glob = "CVTSI2SSrm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0),
    (rv_sitofpf32 (rv_load 32, (rv_addr $src2)))));
}
def : RVMatch {
  string Glob = "CVTSI642SSrm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0),
    (rv_sitofpf32 (rv_load 64, (rv_addr $src2)))));
}
def : RVMatch {
  string Glob = "CVTSI2SDrm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0),
    (rv_sitofpf64 (rv_load 32, (rv_addr $src2)))));
}
def : RVMatch {
  string Glob = "CVTSI642SDrm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0),
    (rv_sitofpf64 (rv_load 64, (rv_addr $src2)))));
}
def : RVMatch {
  string Glob = "CVTTSS2SIrr_Int";
  dag Body = (rv_set $dst, (rv_fptosi 32, (rv_xlane0f32 (rv_op 0))));
}
def : RVMatch {
  string Glob = "CVTTSS2SI64rr_Int";
  dag Body = (rv_set $dst, (rv_fptosi 64, (rv_xlane0f32 (rv_op 0))));
}
def : RVMatch {
  string Glob = "CVTTSD2SIrr_Int";
  dag Body = (rv_set $dst, (rv_fptosi 32, (rv_xlane0f64 (rv_op 0))));
}
def : RVMatch {
  string Glob = "CVTTSD2SI64rr_Int";
  dag Body = (rv_set $dst, (rv_fptosi 64, (rv_xlane0f64 (rv_op 0))));
}
def : RVMatch {
  string Glob = "CVTSS2SDrr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0),
    (rv_fpext (rv_xlane0f32 (rv_op 1)))));
}
def : RVMatch {
  string Glob = "CVTSD2SSrr_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0),
    (rv_fptrunc (rv_xlane0f64 (rv_op 1)))));
}
def : RVMatch {
  string Glob = "CVTSS2SDrm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f64 (rv_op 0),
    (rv_fpext (rv_floadf32 (rv_addr $src2)))));
}
def : RVMatch {
  string Glob = "CVTSD2SSrm_Int";
  dag Body = (rv_set $dst, (rv_xsetlane0f32 (rv_op 0),
    (rv_fptrunc (rv_floadf64 (rv_addr $src2)))));
}
def : RVMatch {
  string Glob = "CVTSD2SIrr_Int";
  dag Body = (rv_set $dst, (rv_fptosi 32, (rv_xlane0f64 (rv_op 0))));
}
def : RVMatch {
  string Glob = "CVTSD2SI64rr_Int";
  dag Body = (rv_set $dst, (rv_fptosi 64, (rv_xlane0f64 (rv_op 0))));
}
def : RVMatch {
  string Glob = "CVTSS2SIrr_Int";
  dag Body = (rv_set $dst, (rv_fptosi 32, (rv_xlane0f32 (rv_op 0))));
}
def : RVMatch {
  string Glob = "CVTSS2SI64rr_Int";
  dag Body = (rv_set $dst, (rv_fptosi 64, (rv_xlane0f32 (rv_op 0))));
}

// Memory-source forms of the float-to-int conversions: the memory cell is
// exactly the scalar element width, so readOp loads the same bits the
// register lane carries and the register body applies verbatim (x86
// out-of-range/NaN results are the hardware's 0x80..0 indefinite).
def : RVMatch {
  string Glob = "CVTTSS2SIrm_Int";
  dag Body = (rv_set $dst, (rv_fptosi 32, (rv_xlane0f32 (rv_op 0))));
}
def : RVMatch {
  string Glob = "CVTTSS2SI64rm_Int";
  dag Body = (rv_set $dst, (rv_fptosi 64, (rv_xlane0f32 (rv_op 0))));
}
def : RVMatch {
  string Glob = "CVTTSD2SIrm_Int";
  dag Body = (rv_set $dst, (rv_fptosi 32, (rv_xlane0f64 (rv_op 0))));
}
def : RVMatch {
  string Glob = "CVTTSD2SI64rm_Int";
  dag Body = (rv_set $dst, (rv_fptosi 64, (rv_xlane0f64 (rv_op 0))));
}
def : RVMatch {
  string Glob = "CVTSD2SIrm_Int";
  dag Body = (rv_set $dst, (rv_fptosi 32, (rv_xlane0f64 (rv_op 0))));
}
def : RVMatch {
  string Glob = "CVTSD2SI64rm_Int";
  dag Body = (rv_set $dst, (rv_fptosi 64, (rv_xlane0f64 (rv_op 0))));
}
def : RVMatch {
  string Glob = "CVTSS2SIrm_Int";
  dag Body = (rv_set $dst, (rv_fptosi 32, (rv_xlane0f32 (rv_op 0))));
}
def : RVMatch {
  string Glob = "CVTSS2SI64rm_Int";
  dag Body = (rv_set $dst, (rv_fptosi 64, (rv_xlane0f32 (rv_op 0))));
}

// SSE2 packed conversions used by vectorized compiler-generated code.
def : RVMatch {
  string Glob = "CVTDQ2PDrm";
  dag Body = (rv_set $dst, (rv_vcvtdq2pd
    (rv_zext 128, (rv_load 64, (rv_addr $src)))));
}
def : RVMatch {
  string Glob = "CVTDQ2PDrr";
  dag Body = (rv_set $dst, (rv_vcvtdq2pd (rv_op 0)));
}
def : RVMatch {
  string Glob = "CVTDQ2PSrm";
  dag Body = (rv_set $dst, (rv_vcvtdq2ps (rv_op 0)));
}
def : RVMatch {
  string Glob = "CVTDQ2PSrr";
  dag Body = (rv_set $dst, (rv_vcvtdq2ps (rv_op 0)));
}
def : RVMatch {
  string Glob = "CVTPS2DQrm";
  dag Body = (rv_set $dst, (rv_vcvtps2dq (rv_op 0)));
}
def : RVMatch {
  string Glob = "CVTPS2DQrr";
  dag Body = (rv_set $dst, (rv_vcvtps2dq (rv_op 0)));
}
def : RVMatch {
  string Glob = "CVTTPS2DQrm";
  dag Body = (rv_set $dst, (rv_vcvttps2dq (rv_op 0)));
}
def : RVMatch {
  string Glob = "CVTTPS2DQrr";
  dag Body = (rv_set $dst, (rv_vcvttps2dq (rv_op 0)));
}
def : RVMatch {
  string Glob = "CVTTPD2DQrm";
  dag Body = (rv_set $dst, (rv_vcvttpd2dq (rv_op 0)));
}
def : RVMatch {
  string Glob = "CVTTPD2DQrr";
  dag Body = (rv_set $dst, (rv_vcvttpd2dq (rv_op 0)));
}
// ---- SSE4.1 packed conversions and scalar rounding ------------------------------
// CVTPS2PD/CVTPD2PS: packed convert on the low 64 bits. Legacy forms keep
// upper lanes; VEX forms zero them.
def : RVMatch {
  string Glob = "CVTPS2PDrr";
  dag Body = (rv_set $dst, (rv_vcvtps2pd (rv_op 0)));
}
def : RVMatch {
  string Glob = "CVTPS2PDrm";
  dag Body = (rv_set $dst, (rv_vcvtps2pd
    (rv_zext 128, (rv_load 64, (rv_addr $src)))));
}
def : RVMatch {
  string Glob = "VCVTPS2PDrr";
  dag Body = (rv_setz $dst, (rv_vcvtps2pd (rv_op 0)));
}
def : RVMatch {
  string Glob = "VCVTPS2PDrm";
  dag Body = (rv_setz $dst, (rv_vcvtps2pd
    (rv_zext 128, (rv_load 64, (rv_addr $src)))));
}
def : RVMatch {
  string Glob = "CVTPD2PSrr";
  dag Body = (rv_set $dst, (rv_vcvtpd2ps (rv_op 0)));
}
def : RVMatch {
  string Glob = "CVTPD2PSrm";
  dag Body = (rv_set $dst, (rv_vcvtpd2ps (rv_op 0)));
}
def : RVMatch {
  string Glob = "VCVTPD2PSrr";
  dag Body = (rv_setz $dst, (rv_vcvtpd2ps (rv_op 0)));
}
def : RVMatch {
  string Glob = "VCVTPD2PSrm";
  dag Body = (rv_setz $dst, (rv_vcvtpd2ps (rv_op 0)));
}
// ROUNDSD/ROUNDSS: scalar round with imm8 rounding mode. Legacy forms keep
// upper lanes; VEX forms zero them.
def : RVMatch {
  string Glob = "ROUNDSDri";
  dag Body = (rv_set $dst, (rv_xroundsd (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "ROUNDSDmi";
  dag Body = (rv_set $dst, (rv_xroundsd
    (rv_zext 128, (rv_load 64, (rv_addr $src))), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VROUNDSDri";
  dag Body = (rv_setz $dst, (rv_xroundsd (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VROUNDSDmi";
  dag Body = (rv_setz $dst, (rv_xroundsd
    (rv_zext 128, (rv_load 64, (rv_addr $src))), (rv_op 1)));
}
def : RVMatch {
  string Glob = "ROUNDSSri";
  dag Body = (rv_set $dst, (rv_xroundss (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "ROUNDSSmi";
  dag Body = (rv_set $dst, (rv_xroundss
    (rv_zext 128, (rv_load 32, (rv_addr $src))), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VROUNDSSri";
  dag Body = (rv_setz $dst, (rv_xroundss (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VROUNDSSmi";
  dag Body = (rv_setz $dst, (rv_xroundss
    (rv_zext 128, (rv_load 32, (rv_addr $src))), (rv_op 1)));
}
// The VEX spelling rounds the second source and keeps the upper lanes of
// the first one, unlike the legacy form which keeps the destination's.
// The rounding mode is the instruction's immediate (the third input).
def : RVMatch {
  string Glob = "VROUNDSSri_Int";
  dag Body = (rv_setz $dst, (rv_xsetlane0f32 (rv_op 0),
    (rv_xlane0f32 (rv_xroundss (rv_op 1), (rv_op 2)))));
}
def : RVMatch {
  string Glob = "VROUNDSDri_Int";
  dag Body = (rv_setz $dst, (rv_xsetlane0f64 (rv_op 0),
    (rv_xlane0f64 (rv_xroundsd (rv_op 1), (rv_op 2)))));
}
// Internal variants are direct RVLift entries because RVMatch does not see
// these codegen-only forms.
def : RVLift {
  let Insn = ROUNDSDri_Int;
  dag Body = (rv_set $dst, (rv_xroundsd (rv_op 1), (rv_op 2)));
}
def : RVLift {
  let Insn = ROUNDSDmi_Int;
  dag Body = (rv_set $dst, (rv_xroundsd
    (rv_zext 128, (rv_load 64, (rv_addr $src2))), (rv_op 2)));
}
def : RVLift {
  let Insn = ROUNDSSri_Int;
  dag Body = (rv_set $dst, (rv_xroundss (rv_op 1), (rv_op 2)));
}
def : RVLift {
  let Insn = ROUNDSSmi_Int;
  dag Body = (rv_set $dst, (rv_xroundss
    (rv_zext 128, (rv_load 32, (rv_addr $src2))), (rv_op 2)));
}

// ---- scalar float compares (flags only) --------------------------------------
def : RVMatch {
  string Glob = "COMISSrr";
  dag Body = (rv_fcmpf (rv_xlane0f32 (rv_op 0)), (rv_xlane0f32 (rv_op 1)));
}
def : RVMatch {
  string Glob = "COMISDrr";
  dag Body = (rv_fcmpf (rv_xlane0f64 (rv_op 0)), (rv_xlane0f64 (rv_op 1)));
}
def : RVMatch {
  string Glob = "UCOMISSrr";
  dag Body = (rv_fcmpf (rv_xlane0f32 (rv_op 0)), (rv_xlane0f32 (rv_op 1)));
}
def : RVMatch {
  string Glob = "UCOMISDrr";
  dag Body = (rv_fcmpf (rv_xlane0f64 (rv_op 0)), (rv_xlane0f64 (rv_op 1)));
}
def : RVMatch {
  string Glob = "COMISSrm";
  dag Body = (rv_fcmpf (rv_xlane0f32 (rv_op 0)), (rv_floadf32 (rv_addr $src)));
}
def : RVMatch {
  string Glob = "COMISDrm";
  dag Body = (rv_fcmpf (rv_xlane0f64 (rv_op 0)), (rv_floadf64 (rv_addr $src)));
}
def : RVMatch {
  string Glob = "UCOMISSrm";
  dag Body = (rv_fcmpf (rv_xlane0f32 (rv_op 0)), (rv_floadf32 (rv_addr $src)));
}
def : RVMatch {
  string Glob = "UCOMISDrm";
  dag Body = (rv_fcmpf (rv_xlane0f64 (rv_op 0)), (rv_floadf64 (rv_addr $src)));
}

// ---- scalar compare to a lane-0 mask (CMPSS/CMPSD, VEX forms) ------------------
def : RVMatch {
  string Glob = "CMPSSrri_Int";
  dag Body = (rv_set $dst, (rv_cmps "ss", (rv_op 0), (rv_op 0), (rv_op 1), (rv_op 2)));
}
def : RVMatch {
  string Glob = "CMPSDrri_Int";
  dag Body = (rv_set $dst, (rv_cmps "sd", (rv_op 0), (rv_op 0), (rv_op 1), (rv_op 2)));
}
def : RVMatch {
  string Glob = "CMPSSrmi_Int";
  dag Body = (rv_set $dst, (rv_cmps "ss", (rv_op 0), (rv_op 0),
    (rv_zext 128, (rv_load 32, (rv_addr $src2))), (rv_op 2)));
}
def : RVMatch {
  string Glob = "CMPSDrmi_Int";
  dag Body = (rv_set $dst, (rv_cmps "sd", (rv_op 0), (rv_op 0),
    (rv_zext 128, (rv_load 64, (rv_addr $src2))), (rv_op 2)));
}
def : RVMatch {
  string Glob = "VCMPSSrri_Int";
  dag Body = (rv_setz $dst, (rv_cmps "ss", (rv_op 0), (rv_op 0), (rv_op 1), (rv_op 2)));
}
def : RVMatch {
  string Glob = "VCMPSDrri_Int";
  dag Body = (rv_setz $dst, (rv_cmps "sd", (rv_op 0), (rv_op 0), (rv_op 1), (rv_op 2)));
}
def : RVMatch {
  string Glob = "VCMPSSrmi_Int";
  dag Body = (rv_setz $dst, (rv_cmps "ss", (rv_op 0), (rv_op 0),
    (rv_zext 128, (rv_load 32, (rv_addr $src2))), (rv_op 2)));
}
def : RVMatch {
  string Glob = "VCMPSDrmi_Int";
  dag Body = (rv_setz $dst, (rv_cmps "sd", (rv_op 0), (rv_op 0),
    (rv_zext 128, (rv_load 64, (rv_addr $src2))), (rv_op 2)));
}

// ---- packed FP logic on the whole 128-bit value ------------------------------
// The PS forms come from patterns; the PD twins and memory folds do not.
def : RVMatch {
  string Glob = "ANDPDrr";
  dag Body = (rv_set $dst, (rv_and (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "ANDPDrm";
  dag Body = (rv_set $dst, (rv_and (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "ORPDrr";
  dag Body = (rv_set $dst, (rv_or (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "ORPDrm";
  dag Body = (rv_set $dst, (rv_or (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "XORPDrr";
  dag Body = (rv_set $dst, (rv_xor (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "XORPDrm";
  dag Body = (rv_set $dst, (rv_xor (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "ANDNPDrr";
  dag Body = (rv_set $dst, (rv_and (rv_not (rv_op 0)), (rv_op 1)));
}
def : RVMatch {
  string Glob = "ANDNPDrm";
  dag Body = (rv_set $dst, (rv_and (rv_not (rv_op 0)), (rv_op 1)));
}

// Lane-wise integer arithmetic, bitwise ops and compares come from the
// typed pattern inversion (X86LiftVector.cpp); the width-blind DSL entries
// that used to sit here treated xmm values as 64-bit integers.

def : RVMatch {
  string Glob = "PUNPCKLBWr*";
  dag Body = (rv_set $dst, (rv_punpckl 8, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PUNPCKLWDr*";
  dag Body = (rv_set $dst, (rv_punpckl 16, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PUNPCKLDQr*";
  dag Body = (rv_set $dst, (rv_punpckl 32, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PUNPCKLQDQr*";
  dag Body = (rv_set $dst, (rv_punpckl 64, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PUNPCKHBWr*";
  dag Body = (rv_set $dst, (rv_punpckh 8, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PUNPCKHWDr*";
  dag Body = (rv_set $dst, (rv_punpckh 16, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PUNPCKHDQr*";
  dag Body = (rv_set $dst, (rv_punpckh 32, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PUNPCKHQDQr*";
  dag Body = (rv_set $dst, (rv_punpckh 64, (rv_op 0), (rv_op 1)));
}

// ---- horizontal adds ----------------------------------------------------------
// dst pairs (a0+a1, a2+a3, b0+b1, b2+b3) per 128-bit lane; rv_set keeps
// the merge-destination semantics, rv_setz the VEX zeroing form.
def : RVMatch {
  string Glob = "PHADDDr*";
  dag Body = (rv_set $dst, (rv_phadd 32, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PHADDWr*";
  dag Body = (rv_set $dst, (rv_phadd 16, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VPHADDDr*";
  dag Body = (rv_setz $dst, (rv_phadd 32, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VPHADDWr*";
  dag Body = (rv_setz $dst, (rv_phadd 16, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VPHADDDYr*";
  dag Body = (rv_setz $dst, (rv_phadd 32, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VPHADDWYr*";
  dag Body = (rv_setz $dst, (rv_phadd 16, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PMULHUWr*";
  dag Body = (rv_set $dst, (rv_pmulh 0, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PMULHWr*";
  dag Body = (rv_set $dst, (rv_pmulh 1, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VPMULHUWr*";
  dag Body = (rv_setz $dst, (rv_pmulh 0, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VPMULHWr*";
  dag Body = (rv_setz $dst, (rv_pmulh 1, (rv_op 0), (rv_op 1)));
}

// ---- sign masks ----------------------------------------------------------------
// Exact names: the general-register `MOV*rr` move glob would capture them
// otherwise and copy the low bits (pugixml's iterator `!=` compares both
// halves through `movmskpd eax, xmm0; cmp eax, 3`).
def : RVMatch {
  string Glob = "MOVMSKPSrr";
  dag Body = (rv_set $dst, (rv_movmskps (rv_op 0)));
}
def : RVMatch {
  string Glob = "MOVMSKPDrr";
  dag Body = (rv_set $dst, (rv_movmskpd (rv_op 0)));
}

// ---- shuffles ------------------------------------------------------------------
def : RVMatch {
  string Glob = "PSHUFDri";
  dag Body = (rv_set $dst, (rv_pshufd (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PSHUFDmi";
  dag Body = (rv_set $dst, (rv_pshufd (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PSHUFHWri";
  dag Body = (rv_set $dst, (rv_pshufhw (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PSHUFLWri";
  dag Body = (rv_set $dst, (rv_pshuflw (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VPSHUFDri";
  dag Body = (rv_setz $dst, (rv_pshufd (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VPSHUFHWri";
  dag Body = (rv_setz $dst, (rv_pshufhw (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VPSHUFLWri";
  dag Body = (rv_setz $dst, (rv_pshuflw (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "SHUFPSrri";
  dag Body = (rv_set $dst, (rv_shufps (rv_op 0), (rv_op 1), (rv_op 2)));
}
def : RVMatch {
  string Glob = "SHUFPDrri";
  dag Body = (rv_set $dst, (rv_shufpd (rv_op 0), (rv_op 1), (rv_op 2)));
}
def : RVMatch {
  string Glob = "PSHUFBrr";
  dag Body = (rv_set $dst, (rv_pshufb (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PSHUFBrm";
  dag Body = (rv_set $dst, (rv_pshufb (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VPSHUFBrr";
  dag Body = (rv_setz $dst, (rv_pshufb (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VPSHUFBrm";
  dag Body = (rv_setz $dst, (rv_pshufb (rv_op 0), (rv_op 1)));
}

// ---- packed shifts ---------------------------------------------------------------
def : RVMatch {
  string Glob = "PSRLWri";
  dag Body = (rv_set $dst, (rv_vshift "psrl", 16, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PSRLDri";
  dag Body = (rv_set $dst, (rv_vshift "psrl", 32, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PSRLQri";
  dag Body = (rv_set $dst, (rv_vshift "psrl", 64, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PSLLWri";
  dag Body = (rv_set $dst, (rv_vshift "psll", 16, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PSLLDri";
  dag Body = (rv_set $dst, (rv_vshift "psll", 32, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PSLLQri";
  dag Body = (rv_set $dst, (rv_vshift "psll", 64, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PSRAWri";
  dag Body = (rv_set $dst, (rv_vshift "psra", 16, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PSRADri";
  dag Body = (rv_set $dst, (rv_vshift "psra", 32, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VPSRLWri";
  dag Body = (rv_setz $dst, (rv_vshift "psrl", 16, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VPSRLDri";
  dag Body = (rv_setz $dst, (rv_vshift "psrl", 32, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VPSRLQri";
  dag Body = (rv_setz $dst, (rv_vshift "psrl", 64, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VPSLLDri";
  dag Body = (rv_setz $dst, (rv_vshift "psll", 32, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VPSRAWri";
  dag Body = (rv_setz $dst, (rv_vshift "psra", 16, (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VPSRADri";
  dag Body = (rv_setz $dst, (rv_vshift "psra", 32, (rv_op 0), (rv_op 1)));
}
// Whole-register byte shifts: imm8 byte count as an i128 logical shift.
def : RVMatch {
  string Glob = "PSRLDQri";
  dag Body = (rv_set $dst, (rv_psrldq (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "PSLLDQri";
  dag Body = (rv_set $dst, (rv_pslldq (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VPSRLDQri";
  dag Body = (rv_setz $dst, (rv_psrldq (rv_op 0), (rv_op 1)));
}
def : RVMatch {
  string Glob = "VPSLLDQri";
  dag Body = (rv_setz $dst, (rv_pslldq (rv_op 0), (rv_op 1)));
}

// ---- lane insert / extract ---------------------------------------------------------
def : RVMatch {
  string Glob = "PINSRWrri";
  dag Body = (rv_set $dst, (rv_pinsrw (rv_op 0), (rv_op 1), (rv_op 2)));
}
def : RVMatch {
  string Glob = "PINSRWrmi";
  dag Body = (rv_set $dst, (rv_pinsrw (rv_op 0), (rv_op 1), (rv_op 2)));
}
def : RVMatch {
  string Glob = "VPINSRWrri";
  dag Body = (rv_setz $dst, (rv_pinsrw (rv_op 0), (rv_op 1), (rv_op 2)));
}
def : RVMatch {
  string Glob = "VPINSRWrmi";
  dag Body = (rv_setz $dst, (rv_pinsrw (rv_op 0), (rv_op 1), (rv_op 2)));
}
def : RVMatch {
  string Glob = "PEXTRDrri";
  dag Body = (rv_set $dst, (rv_zext 32, (rv_trunc 32, (rv_lshr (rv_op 0), (rv_mul (rv_and (rv_op 1), (rv_imm 3)), (rv_imm 32))))));
}
def : RVMatch {
  string Glob = "PEXTRQrri";
  dag Body = (rv_set $dst, (rv_lshr (rv_op 0), (rv_mul (rv_and (rv_op 1), (rv_imm 1)), (rv_imm 64))));
}
def : RVMatch {
  string Glob = "VPEXTRDrri";
  dag Body = (rv_set $dst, (rv_zext 32, (rv_trunc 32, (rv_lshr (rv_op 0), (rv_mul (rv_and (rv_op 1), (rv_imm 3)), (rv_imm 32))))));
}
def : RVMatch {
  string Glob = "PEXTRWrri";
  dag Body = (rv_set $dst, (rv_zext 32, (rv_trunc 16, (rv_lshr (rv_op 0), (rv_mul (rv_and (rv_op 1), (rv_imm 7)), (rv_imm 16))))));
}
def : RVMatch {
  string Glob = "VPEXTRWrri";
  dag Body = (rv_set $dst, (rv_zext 32, (rv_trunc 16, (rv_lshr (rv_op 0), (rv_mul (rv_and (rv_op 1), (rv_imm 7)), (rv_imm 16))))));
}
def : RVMatch {
  string Glob = "PEXTRBrri";
  dag Body = (rv_set $dst, (rv_zext 32, (rv_trunc 8, (rv_lshr (rv_op 0), (rv_mul (rv_and (rv_op 1), (rv_imm 15)), (rv_imm 8))))));
}
def : RVMatch {
  string Glob = "VPEXTRBrri";
  dag Body = (rv_set $dst, (rv_zext 32, (rv_trunc 8, (rv_lshr (rv_op 0), (rv_mul (rv_and (rv_op 1), (rv_imm 15)), (rv_imm 8))))));
}

// ---- masks, test, blend ---------------------------------------------------------------
def : RVMatch {
  string Glob = "PTESTrr";
  dag Body = (rv_ptest (rv_op 0), (rv_op 1));
}
def : RVMatch {
  string Glob = "PTESTrm";
  dag Body = (rv_ptest (rv_op 0), (rv_op 1));
}
def : RVMatch {
  string Glob = "VPTESTrr";
  dag Body = (rv_ptest (rv_op 0), (rv_op 1));
}
def : RVMatch {
  string Glob = "VPTESTrm";
  dag Body = (rv_ptest (rv_op 0), (rv_op 1));
}
def : RVMatch {
  string Glob = "VPTESTYrr";
  dag Body = (rv_ptest (rv_op 0), (rv_op 1));
}
def : RVMatch {
  string Glob = "VPTESTYrm";
  dag Body = (rv_ptest (rv_op 0), (rv_op 1));
}
// VTESTPS/PD: PTEST on each element's sign bit only.
def : RVMatch {
  string Glob = "VTESTPS*";
  dag Body = (rv_ptest (rv_op 0), (rv_op 1), 32);
}
def : RVMatch {
  string Glob = "VTESTPD*";
  dag Body = (rv_ptest (rv_op 0), (rv_op 1), 64);
}
def : RVMatch {
  string Glob = "VMASKMOVPSrm";
  dag Body = (rv_setz $dst, (rv_maskload 128, 32, (rv_op 0), (rv_addr $src2)));
}
def : RVMatch {
  string Glob = "VMASKMOVPSYrm";
  dag Body = (rv_set $dst, (rv_maskload 256, 32, (rv_op 0), (rv_addr $src2)));
}
def : RVMatch {
  string Glob = "VMASKMOVPDYrm";
  dag Body = (rv_set $dst, (rv_maskload 256, 64, (rv_op 0), (rv_addr $src2)));
}
def : RVMatch {
  string Glob = "VMASKMOVPDrm";
  dag Body = (rv_setz $dst, (rv_maskload 128, 64, (rv_op 0), (rv_addr $src2)));
}
def : RVMatch {
  string Glob = "VMASKMOVPSmr";
  dag Body = (rv_maskstore 128, 32, (rv_addr $dst), $src1, $src2);
}
def : RVMatch {
  string Glob = "VMASKMOVPSYmr";
  dag Body = (rv_maskstore 256, 32, (rv_addr $dst), $src1, $src2);
}
def : RVMatch {
  string Glob = "VMASKMOVPDmr";
  dag Body = (rv_maskstore 128, 64, (rv_addr $dst), $src1, $src2);
}
def : RVMatch {
  string Glob = "VMASKMOVPDYmr";
  dag Body = (rv_maskstore 256, 64, (rv_addr $dst), $src1, $src2);
}
def : RVMatch {
  string Glob = "VPMASKMOVDrm";
  dag Body = (rv_setz $dst, (rv_maskload 128, 32, (rv_op 0), (rv_addr $src2)));
}
def : RVMatch {
  string Glob = "VPMASKMOVDYrm";
  dag Body = (rv_set $dst, (rv_maskload 256, 32, (rv_op 0), (rv_addr $src2)));
}
def : RVMatch {
  string Glob = "VPMASKMOVDmr";
  dag Body = (rv_maskstore 128, 32, (rv_addr $dst), $src1, $src2);
}
def : RVMatch {
  string Glob = "VPMASKMOVDYmr";
  dag Body = (rv_maskstore 256, 32, (rv_addr $dst), $src1, $src2);
}
// AVX2 64-bit masked moves: the same shape as VPMASKMOVD with qword lanes.
def : RVMatch {
  string Glob = "VPMASKMOVQrm";
  dag Body = (rv_setz $dst, (rv_maskload 128, 64, (rv_op 0), (rv_addr $src2)));
}
def : RVMatch {
  string Glob = "VPMASKMOVQYrm";
  dag Body = (rv_set $dst, (rv_maskload 256, 64, (rv_op 0), (rv_addr $src2)));
}
def : RVMatch {
  string Glob = "VPMASKMOVQmr";
  dag Body = (rv_maskstore 128, 64, (rv_addr $dst), $src1, $src2);
}
def : RVMatch {
  string Glob = "VPMASKMOVQYmr";
  dag Body = (rv_maskstore 256, 64, (rv_addr $dst), $src1, $src2);
}
// AVX2 scalar broadcasts from XMM sources or scalar memory cells.
def : RVMatch {
  string Glob = "VPBROADCASTBrr";
  dag Body = (rv_setz $dst, (rv_vbroadcast 128, 8, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPBROADCASTBrm";
  dag Body = (rv_setz $dst, (rv_vbroadcast 128, 8, (rv_load 8, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPBROADCASTBYrr";
  dag Body = (rv_setz $dst, (rv_vbroadcast 256, 8, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPBROADCASTBYrm";
  dag Body = (rv_setz $dst, (rv_vbroadcast 256, 8, (rv_load 8, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPBROADCASTWrr";
  dag Body = (rv_setz $dst, (rv_vbroadcast 128, 16, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPBROADCASTWrm";
  dag Body = (rv_setz $dst, (rv_vbroadcast 128, 16, (rv_load 16, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPBROADCASTWYrr";
  dag Body = (rv_setz $dst, (rv_vbroadcast 256, 16, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPBROADCASTWYrm";
  dag Body = (rv_setz $dst, (rv_vbroadcast 256, 16, (rv_load 16, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPBROADCASTDrr";
  dag Body = (rv_setz $dst, (rv_vbroadcast 128, 32, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPBROADCASTDrm";
  dag Body = (rv_setz $dst, (rv_vbroadcast 128, 32, (rv_load 32, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPBROADCASTDYrr";
  dag Body = (rv_setz $dst, (rv_vbroadcast 256, 32, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPBROADCASTDYrm";
  dag Body = (rv_setz $dst, (rv_vbroadcast 256, 32, (rv_load 32, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPBROADCASTQrr";
  dag Body = (rv_setz $dst, (rv_vbroadcast 128, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPBROADCASTQrm";
  dag Body = (rv_setz $dst, (rv_vbroadcast 128, 64, (rv_load 64, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPBROADCASTQYrr";
  dag Body = (rv_setz $dst, (rv_vbroadcast 256, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPBROADCASTQYrm";
  dag Body = (rv_setz $dst, (rv_vbroadcast 256, 64, (rv_load 64, (rv_addr $src))));
}
// pblendvb selects per byte from xmm0's sign bits: (mask, if-set, if-clear).
// (rv_vec is declared with the family ops above.)
def : RVMatch {
  string Glob = "PBLENDVBrr0";
  dag Body = (rv_set $dst, (rv_vec "blendv", 8, (rv_reg "XMM0"), (rv_op 1), (rv_op 0)));
}
def : RVMatch {
  string Glob = "PBLENDVBrm0";
  dag Body = (rv_set $dst, (rv_vec "blendv", 8, (rv_reg "XMM0"), (rv_op 1), (rv_op 0)));
}

// ---- string-search compares (flags only; vector results stay opaque) ------------------
// The reference models these as opaque calls; the DSL keeps the flag effects
// the corpus actually consumes (ECX + ZF/SF/CF/OF per the SDM) so jcc/setcc
// after pcmpistri/pcmpestri lift without an opaque call.
def : RVMatch {
  string Glob = "PCMPESTRIrri";
  dag Body = (rv_pcmpextest "estri", (rv_op 0), (rv_op 1), (rv_op 2));
}
def : RVMatch {
  string Glob = "PCMPESTRMrri";
  dag Body = (rv_pcmpextest "estrm", (rv_op 0), (rv_op 1), (rv_op 2));
}
def : RVMatch {
  string Glob = "PCMPESTRMrmi";
  dag Body = (rv_pcmpextest "estrm", (rv_op 0), (rv_op 1), (rv_op 2));
}
def : RVMatch {
  string Glob = "PCMPISTRIrri";
  dag Body = (rv_pcmpistest "istri", (rv_op 0), (rv_op 1), (rv_op 2));
}
def : RVMatch {
  string Glob = "PCMPISTRMrri";
  dag Body = (rv_pcmpistest "istrm", (rv_op 0), (rv_op 1), (rv_op 2));
}

// AES and carry-less multiply are represented by the same target intrinsics
// used by clang's x86 builtins.
def : RVMatch {
  string Glob = "AESENCrr*";
  dag Body = (rv_set $dst, (rv_aes "enc", $src1, $src2, 0));
}
def : RVMatch {
  string Glob = "AESENCLASTrr*";
  dag Body = (rv_set $dst, (rv_aes "enclast", $src1, $src2, 0));
}
def : RVMatch {
  string Glob = "AESDECrr*";
  dag Body = (rv_set $dst, (rv_aes "dec", $src1, $src2, 0));
}
def : RVMatch {
  string Glob = "AESDECLASTrr*";
  dag Body = (rv_set $dst, (rv_aes "declast", $src1, $src2, 0));
}
def : RVMatch {
  string Glob = "AESIMCrr";
  dag Body = (rv_set $dst, (rv_aes "imc", $src1, (rv_imm 0), 0));
}
def : RVMatch {
  string Glob = "AESKEYGENASSISTrri";
  dag Body = (rv_set $dst,
    (rv_aes "keygen", $src1, (rv_imm 0), $src2));
}
// Memory forms read the second source at the operand width; the VEX forms
// (VAES 256 included) zero the destination above it.
foreach Op = ["AESENCrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_aes "enc", $src1, $src2, 0)); }
foreach Op = ["AESENCLASTrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_aes "enclast", $src1, $src2, 0)); }
foreach Op = ["AESDECrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_aes "dec", $src1, $src2, 0)); }
foreach Op = ["AESDECLASTrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_aes "declast", $src1, $src2, 0)); }
foreach Op = ["VAESENCrr", "VAESENCrm", "VAESENCYrr", "VAESENCYrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_setz $dst, (rv_aes "enc", $src1, $src2, 0)); }
foreach Op = ["VAESENCLASTrr", "VAESENCLASTrm", "VAESENCLASTYrr",
              "VAESENCLASTYrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_setz $dst, (rv_aes "enclast", $src1, $src2, 0)); }
foreach Op = ["VAESDECrr", "VAESDECrm", "VAESDECYrr", "VAESDECYrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_setz $dst, (rv_aes "dec", $src1, $src2, 0)); }
foreach Op = ["VAESDECLASTrr", "VAESDECLASTrm", "VAESDECLASTYrr",
              "VAESDECLASTYrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_setz $dst, (rv_aes "declast", $src1, $src2, 0)); }
def : RVMatch { string Glob = "AESIMCrm";
  dag Body = (rv_set $dst, (rv_aes "imc", $src1, (rv_imm 0), 0)); }
foreach Op = ["VAESIMCrr", "VAESIMCrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_setz $dst, (rv_aes "imc", $src1, (rv_imm 0), 0)); }
def : RVMatch { string Glob = "AESKEYGENASSISTrmi";
  dag Body = (rv_set $dst, (rv_aes "keygen", $src1, (rv_imm 0), $src2)); }
foreach Op = ["VAESKEYGENASSISTrri", "VAESKEYGENASSISTrmi"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_setz $dst, (rv_aes "keygen", $src1, (rv_imm 0), $src2)); }
// The legacy SSE form keeps the destination's upper ymm bits.
foreach Op = ["PCLMULQDQrri", "PCLMULQDQrmi"] in
  def : RVMatch {
    string Glob = Op;
    dag Body = (rv_set $dst, (rv_pclmul "clmul", $src1, $src2, $src3));
  }
foreach Op = ["VPCLMULQDQrri", "VPCLMULQDQrmi", "VPCLMULQDQYrri",
              "VPCLMULQDQYrmi", "VPCLMULQDQZrri", "VPCLMULQDQZ128rri",
              "VPCLMULQDQZ256rri"] in
  def : RVMatch {
    string Glob = Op;
    dag Body = (rv_setz $dst, (rv_pclmul "clmul", $src1, $src2, $src3));
  }

// SHA-1 and SHA-256 rounds and message schedule, as the llvm.x86.sha*
// intrinsics. SHA256RNDS2 reads its round constants from xmm0.
foreach Op = ["SHA1RNDS4rri", "SHA1RNDS4rmi"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_sha "1rnds4", $src1, $src2, $src3)); }
foreach Op = ["SHA1NEXTErr", "SHA1NEXTErm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_sha "1nexte", $src1, $src2, 0)); }
foreach Op = ["SHA1MSG1rr", "SHA1MSG1rm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_sha "1msg1", $src1, $src2, 0)); }
foreach Op = ["SHA1MSG2rr", "SHA1MSG2rm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_sha "1msg2", $src1, $src2, 0)); }
foreach Op = ["SHA256RNDS2rr", "SHA256RNDS2rm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_sha "256rnds2", $src1, $src2, 0)); }
foreach Op = ["SHA256MSG1rr", "SHA256MSG1rm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_sha "256msg1", $src1, $src2, 0)); }
foreach Op = ["SHA256MSG2rr", "SHA256MSG2rm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_sha "256msg2", $src1, $src2, 0)); }

// Multiply-add and sum of absolute differences (see vecOp).
foreach Op = ["PMADDWDrr", "PMADDWDrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_vec "pmaddwd", 16, $src1, $src2)); }
foreach Op = ["VPMADDWDrr", "VPMADDWDrm", "VPMADDWDYrr", "VPMADDWDYrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_setz $dst, (rv_vec "pmaddwd", 16, $src1, $src2)); }
foreach Op = ["PMADDUBSWrr", "PMADDUBSWrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_vec "pmaddubsw", 8, $src1, $src2)); }
foreach Op = ["VPMADDUBSWrr", "VPMADDUBSWrm", "VPMADDUBSWYrr",
              "VPMADDUBSWYrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_setz $dst, (rv_vec "pmaddubsw", 8, $src1, $src2)); }
foreach Op = ["PSADBWrr", "PSADBWrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_vec "psadbw", 8, $src1, $src2)); }
foreach Op = ["VPSADBWrr", "VPSADBWrm", "VPSADBWYrr", "VPSADBWYrm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_setz $dst, (rv_vec "psadbw", 8, $src1, $src2)); }
foreach Op = ["RCPPSr", "RCPPSm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_vec "rcp", 32, $src)); }
foreach Op = ["VRCPPSr", "VRCPPSm", "VRCPPSYr", "VRCPPSYm"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_setz $dst, (rv_vec "rcp", 32, $src)); }

// Byte inserts and the store forms of the byte/word extracts.
foreach Op = ["PINSRBrri", "PINSRBrmi"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_set $dst, (rv_pinsrb (rv_op 0), (rv_op 1), (rv_op 2))); }
foreach Op = ["VPINSRBrri", "VPINSRBrmi"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_setz $dst, (rv_pinsrb (rv_op 0), (rv_op 1), (rv_op 2))); }
foreach Op = ["PEXTRBmri", "VPEXTRBmri"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_store (rv_addr $dst), (rv_trunc 8, (rv_lshr $src1,
      (rv_mul (rv_and $src2, (rv_imm 15)), (rv_imm 8))))); }
foreach Op = ["PEXTRWmri", "VPEXTRWmri"] in
  def : RVMatch { string Glob = Op;
    dag Body = (rv_store (rv_addr $dst), (rv_trunc 16, (rv_lshr $src1,
      (rv_mul (rv_and $src2, (rv_imm 7)), (rv_imm 16))))); }
// lddqu is an unaligned 128/256-bit load.
def : RVMatch { string Glob = "LDDQUrm"; dag Body = (rv_set $dst, $src); }
foreach Op = ["VLDDQUrm", "VLDDQUYrm"] in
  def : RVMatch { string Glob = Op; dag Body = (rv_setz $dst, $src); }

def : RVMatch {
  string Glob = "CRC32*";
  dag Body = (rv_set $dst, (rv_crc32 $src1, $src2));
}

// ---- pmovsx/pmovzx: extend the low lanes of the source ---------------------------------
def rv_pmovsx : RVOp; // (rv_pmovsx width, source ebits, result ebits, source)
def rv_pmovzx : RVOp; // (rv_pmovzx width, source ebits, result ebits, source)
def : RVMatch {
  string Glob = "PMOVSXBWrr";
  dag Body = (rv_set $dst, (rv_pmovsx 128, 8, 16, (rv_op 0)));
}
def : RVMatch {
  string Glob = "PMOVSXBWrm";
  dag Body = (rv_set $dst, (rv_pmovsx 128, 8, 16, (rv_load 64, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVSXBWrr";
  dag Body = (rv_setz $dst, (rv_pmovsx 128, 8, 16, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVSXBWrm";
  dag Body = (rv_setz $dst, (rv_pmovsx 128, 8, 16, (rv_load 64, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVSXBWYrr";
  dag Body = (rv_setz $dst, (rv_pmovsx 256, 8, 16, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVSXBWYrm";
  dag Body = (rv_setz $dst, (rv_pmovsx 256, 8, 16, (rv_load 128, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "PMOVSXBDrr";
  dag Body = (rv_set $dst, (rv_pmovsx 128, 8, 32, (rv_op 0)));
}
def : RVMatch {
  string Glob = "PMOVSXBDrm";
  dag Body = (rv_set $dst, (rv_pmovsx 128, 8, 32, (rv_load 32, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVSXBDrr";
  dag Body = (rv_setz $dst, (rv_pmovsx 128, 8, 32, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVSXBDrm";
  dag Body = (rv_setz $dst, (rv_pmovsx 128, 8, 32, (rv_load 32, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVSXBDYrr";
  dag Body = (rv_setz $dst, (rv_pmovsx 256, 8, 32, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVSXBDYrm";
  dag Body = (rv_setz $dst, (rv_pmovsx 256, 8, 32, (rv_load 64, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "PMOVSXBQrr";
  dag Body = (rv_set $dst, (rv_pmovsx 128, 8, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "PMOVSXBQrm";
  dag Body = (rv_set $dst, (rv_pmovsx 128, 8, 64, (rv_load 16, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVSXBQrr";
  dag Body = (rv_setz $dst, (rv_pmovsx 128, 8, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVSXBQrm";
  dag Body = (rv_setz $dst, (rv_pmovsx 128, 8, 64, (rv_load 16, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVSXBQYrr";
  dag Body = (rv_setz $dst, (rv_pmovsx 256, 8, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVSXBQYrm";
  dag Body = (rv_setz $dst, (rv_pmovsx 256, 8, 64, (rv_load 32, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "PMOVSXWDrr";
  dag Body = (rv_set $dst, (rv_pmovsx 128, 16, 32, (rv_op 0)));
}
def : RVMatch {
  string Glob = "PMOVSXWDrm";
  dag Body = (rv_set $dst, (rv_pmovsx 128, 16, 32, (rv_load 64, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVSXWDrr";
  dag Body = (rv_setz $dst, (rv_pmovsx 128, 16, 32, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVSXWDrm";
  dag Body = (rv_setz $dst, (rv_pmovsx 128, 16, 32, (rv_load 64, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVSXWDYrr";
  dag Body = (rv_setz $dst, (rv_pmovsx 256, 16, 32, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVSXWDYrm";
  dag Body = (rv_setz $dst, (rv_pmovsx 256, 16, 32, (rv_load 128, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "PMOVSXWQrr";
  dag Body = (rv_set $dst, (rv_pmovsx 128, 16, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "PMOVSXWQrm";
  dag Body = (rv_set $dst, (rv_pmovsx 128, 16, 64, (rv_load 32, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVSXWQrr";
  dag Body = (rv_setz $dst, (rv_pmovsx 128, 16, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVSXWQrm";
  dag Body = (rv_setz $dst, (rv_pmovsx 128, 16, 64, (rv_load 32, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVSXWQYrr";
  dag Body = (rv_setz $dst, (rv_pmovsx 256, 16, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVSXWQYrm";
  dag Body = (rv_setz $dst, (rv_pmovsx 256, 16, 64, (rv_load 64, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "PMOVSXDQrr";
  dag Body = (rv_set $dst, (rv_pmovsx 128, 32, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "PMOVSXDQrm";
  dag Body = (rv_set $dst, (rv_pmovsx 128, 32, 64, (rv_load 64, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVSXDQrr";
  dag Body = (rv_setz $dst, (rv_pmovsx 128, 32, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVSXDQrm";
  dag Body = (rv_setz $dst, (rv_pmovsx 128, 32, 64, (rv_load 64, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVSXDQYrr";
  dag Body = (rv_setz $dst, (rv_pmovsx 256, 32, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVSXDQYrm";
  dag Body = (rv_setz $dst, (rv_pmovsx 256, 32, 64, (rv_load 128, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "PMOVZXBWrr";
  dag Body = (rv_set $dst, (rv_pmovzx 128, 8, 16, (rv_op 0)));
}
def : RVMatch {
  string Glob = "PMOVZXBWrm";
  dag Body = (rv_set $dst, (rv_pmovzx 128, 8, 16, (rv_load 64, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVZXBWrr";
  dag Body = (rv_setz $dst, (rv_pmovzx 128, 8, 16, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVZXBWrm";
  dag Body = (rv_setz $dst, (rv_pmovzx 128, 8, 16, (rv_load 64, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVZXBWYrr";
  dag Body = (rv_setz $dst, (rv_pmovzx 256, 8, 16, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVZXBWYrm";
  dag Body = (rv_setz $dst, (rv_pmovzx 256, 8, 16, (rv_load 128, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "PMOVZXBDrr";
  dag Body = (rv_set $dst, (rv_pmovzx 128, 8, 32, (rv_op 0)));
}
def : RVMatch {
  string Glob = "PMOVZXBDrm";
  dag Body = (rv_set $dst, (rv_pmovzx 128, 8, 32, (rv_load 32, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVZXBDrr";
  dag Body = (rv_setz $dst, (rv_pmovzx 128, 8, 32, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVZXBDrm";
  dag Body = (rv_setz $dst, (rv_pmovzx 128, 8, 32, (rv_load 32, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVZXBDYrr";
  dag Body = (rv_setz $dst, (rv_pmovzx 256, 8, 32, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVZXBDYrm";
  dag Body = (rv_setz $dst, (rv_pmovzx 256, 8, 32, (rv_load 64, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "PMOVZXBQrr";
  dag Body = (rv_set $dst, (rv_pmovzx 128, 8, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "PMOVZXBQrm";
  dag Body = (rv_set $dst, (rv_pmovzx 128, 8, 64, (rv_load 16, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVZXBQrr";
  dag Body = (rv_setz $dst, (rv_pmovzx 128, 8, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVZXBQrm";
  dag Body = (rv_setz $dst, (rv_pmovzx 128, 8, 64, (rv_load 16, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVZXBQYrr";
  dag Body = (rv_setz $dst, (rv_pmovzx 256, 8, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVZXBQYrm";
  dag Body = (rv_setz $dst, (rv_pmovzx 256, 8, 64, (rv_load 32, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "PMOVZXWDrr";
  dag Body = (rv_set $dst, (rv_pmovzx 128, 16, 32, (rv_op 0)));
}
def : RVMatch {
  string Glob = "PMOVZXWDrm";
  dag Body = (rv_set $dst, (rv_pmovzx 128, 16, 32, (rv_load 64, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVZXWDrr";
  dag Body = (rv_setz $dst, (rv_pmovzx 128, 16, 32, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVZXWDrm";
  dag Body = (rv_setz $dst, (rv_pmovzx 128, 16, 32, (rv_load 64, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVZXWDYrr";
  dag Body = (rv_setz $dst, (rv_pmovzx 256, 16, 32, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVZXWDYrm";
  dag Body = (rv_setz $dst, (rv_pmovzx 256, 16, 32, (rv_load 128, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "PMOVZXWQrr";
  dag Body = (rv_set $dst, (rv_pmovzx 128, 16, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "PMOVZXWQrm";
  dag Body = (rv_set $dst, (rv_pmovzx 128, 16, 64, (rv_load 32, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVZXWQrr";
  dag Body = (rv_setz $dst, (rv_pmovzx 128, 16, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVZXWQrm";
  dag Body = (rv_setz $dst, (rv_pmovzx 128, 16, 64, (rv_load 32, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVZXWQYrr";
  dag Body = (rv_setz $dst, (rv_pmovzx 256, 16, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVZXWQYrm";
  dag Body = (rv_setz $dst, (rv_pmovzx 256, 16, 64, (rv_load 64, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "PMOVZXDQrr";
  dag Body = (rv_set $dst, (rv_pmovzx 128, 32, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "PMOVZXDQrm";
  dag Body = (rv_set $dst, (rv_pmovzx 128, 32, 64, (rv_load 64, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVZXDQrr";
  dag Body = (rv_setz $dst, (rv_pmovzx 128, 32, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVZXDQrm";
  dag Body = (rv_setz $dst, (rv_pmovzx 128, 32, 64, (rv_load 64, (rv_addr $src))));
}
def : RVMatch {
  string Glob = "VPMOVZXDQYrr";
  dag Body = (rv_setz $dst, (rv_pmovzx 256, 32, 64, (rv_op 0)));
}
def : RVMatch {
  string Glob = "VPMOVZXDQYrm";
  dag Body = (rv_setz $dst, (rv_pmovzx 256, 32, 64, (rv_load 128, (rv_addr $src))));
}
