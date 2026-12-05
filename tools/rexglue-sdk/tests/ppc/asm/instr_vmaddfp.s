test_vmaddfp_1:
  #_ REGISTER_IN v4 [3f800000, 3fc00000, 3f8ccccd, 3ff33333]
  # 1.0, 1.5, 1.1, 1.9
  vmaddfp v3, v4, v4, v4
  blr
  # Fused single-rounding per PowerISA / AltiVec PEM (see tools/bench/oracle_disputes.md):
  # lane 2: fmaf(0x3f8ccccd, 0x3f8ccccd, 0x3f8ccccd) == 0x4013d70b (unfused gave 0x4013d70a).
  #_ REGISTER_OUT v3 [40000000, 40700000, 4013d70b, 40b051eb]
  #_ REGISTER_OUT v4 [3f800000, 3fc00000, 3f8ccccd, 3ff33333]

test_vmaddfp_fused_cancellation:
  # (1 + 2^-23) * (1 + 2^-23) + -(1 + 2^-22)
  # Fused:   2^-46 (0x28800000)
  # Unfused: float((1+2^-23)^2) == 1+2^-22, so sum == 0.0 (0x00000000)
  #_ REGISTER_IN v4 [3f800001, 3f800001, 3f800001, 3f800001]
  #_ REGISTER_IN v5 [3f800001, 3f800001, 3f800001, 3f800001]
  #_ REGISTER_IN v6 [bf800002, bf800002, bf800002, bf800002]
  vmaddfp v3, v4, v5, v6
  blr
  #_ REGISTER_OUT v3 [28800000, 28800000, 28800000, 28800000]
  #_ REGISTER_OUT v4 [3f800001, 3f800001, 3f800001, 3f800001]
  #_ REGISTER_OUT v5 [3f800001, 3f800001, 3f800001, 3f800001]
  #_ REGISTER_OUT v6 [bf800002, bf800002, bf800002, bf800002]

test_vmaddfp_2:
  #_ REGISTER_IN v4 [3f800000, 3f800000, 3f800000, 3f800000]
  #_ REGISTER_IN v5 [3f800000, 3f800000, 3f800000, 3f800000]
  #_ REGISTER_IN v6 [3f800000, 3f800000, 3f800000, 3f800000]
  # 1.0, 1.5, 1.1, 1.9
  vmaddfp v3, v4, v5, v6
  blr
  #_ REGISTER_OUT v3 [40000000, 40000000, 40000000, 40000000]
  #_ REGISTER_OUT v4 [3f800000, 3f800000, 3f800000, 3f800000]
  #_ REGISTER_OUT v5 [3f800000, 3f800000, 3f800000, 3f800000]
  #_ REGISTER_OUT v6 [3f800000, 3f800000, 3f800000, 3f800000]
  
test_vmaddfp_3:
  # v4 = 5, 5, 1, 1
  # v5 = 5, 5, 1, 1
  # v6 = 1, 1, 1, 1
  #_ REGISTER_IN v4 [40a00000, 40a00000, 3f800000, 3f800000]
  #_ REGISTER_IN v5 [40a00000, 40a00000, 3f800000, 3f800000]
  #_ REGISTER_IN v6 [3f800000, 3f800000, 3f800000, 3f800000]
  # 1.0, 1.5, 1.1, 1.9
  vmaddfp v3, v4, v5, v6
  blr
  # v3 = 26.0, 26.0, 2.0, 2.0
  #_ REGISTER_OUT v3 [41d00000, 41d00000, 40000000, 40000000]
  #_ REGISTER_OUT v4 [40a00000, 40a00000, 3f800000, 3f800000]
  #_ REGISTER_OUT v5 [40a00000, 40a00000, 3f800000, 3f800000]
  #_ REGISTER_OUT v6 [3f800000, 3f800000, 3f800000, 3f800000]
  