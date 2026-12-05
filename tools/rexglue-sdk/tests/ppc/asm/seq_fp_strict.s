test_fp_strict_rounding_cse:
  # Verify -ffp-model=strict prevents CSE/reordering of identical FP ops
  # across a runtime FPSCR rounding-mode change via mtfsf.
  # f2 = 1.0, f3 = 2^-53
  # Under RN=0 (nearest-even): 1.0 + 2^-53 == 1.0 (0x3FF0000000000000)
  # Under RN=2 (+Inf):         1.0 + 2^-53 == 1.0 + 2^-52 (0x3FF0000000000001)
  #_ REGISTER_IN f2 0x3FF0000000000000
  #_ REGISTER_IN f3 0x3CA0000000000000
  #_ REGISTER_IN f5 0x0000000000000002
  #_ REGISTER_IN f6 0x0000000000000000
  fadd f7, f2, f3
  mtfsf 0xFF, f5
  fadd f8, f2, f3
  mtfsf 0xFF, f6
  blr
  #_ REGISTER_OUT f7 0x3FF0000000000000
  #_ REGISTER_OUT f8 0x3FF0000000000001

test_fp_no_contract:
  # Verify -ffp-contract=off prevents separate fmul + fadd from fusing into FMA.
  # f2 = f3 = 1 + 2^-52 (0x3FF0000000000001), f4 = -(1 + 2^-51) (0xBFF0000000000002)
  # Separate fmul + fadd: double(f2 * f3) == 1 + 2^-51, sum == 0.0
  # Fused fmadd:          2^-104 (0x3970000000000000)
  #_ REGISTER_IN f2 0x3FF0000000000001
  #_ REGISTER_IN f3 0x3FF0000000000001
  #_ REGISTER_IN f4 0xBFF0000000000002
  fmul f7, f2, f3
  fadd f7, f7, f4
  fmadd f8, f2, f3, f4
  blr
  #_ REGISTER_OUT f7 0x0000000000000000
  #_ REGISTER_OUT f8 0x3970000000000000
