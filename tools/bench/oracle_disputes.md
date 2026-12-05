# Oracle Disputes Log

When two reference oracles (§7.2 of `RECOMP_ACCURACY_AUDIT.md`) disagree on expected instruction semantics, record the dispute here with the PowerISA / AltiVec manual verdict before updating any test expectations.

---

## Dispute 1 — `vmaddfp` / `vnmsubfp` Fused vs. Double-Rounded Arithmetic

- **Instructions:** `vmaddfp` (`vmaddfp128`, `vmaddcfp128`), `vnmsubfp` (`vnmsubfp128`)
- **Triggering Case:** `tools/rexglue-sdk/tests/ppc/asm/instr_vmaddfp.s` (`test_vmaddfp_1`, lane 2: `vA = vC = vB = 0x3f8ccccd` (`1.1f`))
  - Exact single-precision fused multiply-add `fmaf(1.1f, 1.1f, 1.1f)` = **`0x4013d70b`**
  - Double-rounded `(float(1.1f * 1.1f)) + 1.1f` = **`0x4013d70a`**
- **Oracles:**
  - **Existing `instr_vmaddfp.s` (inherited from Xenia cpu-tests):** expected `0x4013d70a` (double-rounded / unfused).
  - **AltiVec Technology Programming Environments Manual (Motorola/Freescale) & Power ISA v2.03+ (Book I, Vector Facility):** specifies that `vmaddfp` and `vnmsubfp` compute the intermediate product without rounding, add/subtract the third operand, and perform a **single** rounding to IEEE single precision (fused multiply-add).
- **Verdict:** Follow Rank 1 oracle (PowerISA / AltiVec PEM): **`vmaddfp` and `vnmsubfp` are fused (single-rounding)**. Updated `instr_vmaddfp.s` (`test_vmaddfp_1` lane 2 -> `0x4013d70b`) and added explicit fused-vs-unfused cancellation tests in `instr_vmaddfp.s` and `instr_vnmsubfp.s`.
