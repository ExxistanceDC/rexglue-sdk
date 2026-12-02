# lwarx / stwcx. and ldarx / stdcx.: the store happens and CR0.EQ is set while memory still holds
# the reserved value; neither happens once another store has changed it.

test_stwcx_success:
  #_ MEMORY_IN 10001050 00000005 CCCCCCCC
  #_ REGISTER_IN r4 0x10001050
  lwarx r3, r0, r4
  addi r3, r3, 1
  stwcx. r3, r0, r4
  blr
  #_ REGISTER_OUT r3 0x0000000000000006
  #_ REGISTER_OUT cr 0x0000000020000000
  #_ MEMORY_OUT 10001050 00000006 CCCCCCCC

test_stwcx_failure:
  #_ MEMORY_IN 10001050 00000005 CCCCCCCC
  #_ REGISTER_IN r4 0x10001050
  #_ REGISTER_IN r6 0x0000000000000009
  lwarx r3, r0, r4
  addi r3, r3, 1
  stw r6, 0(r4)
  stwcx. r3, r0, r4
  blr
  #_ REGISTER_OUT r3 0x0000000000000006
  #_ REGISTER_OUT cr 0x0000000000000000
  #_ MEMORY_OUT 10001050 00000009 CCCCCCCC

test_stwcx_high_bit:
  #_ MEMORY_IN 10001050 80000001 CCCCCCCC
  #_ REGISTER_IN r4 0x10001050
  lwarx r3, r0, r4
  addi r3, r3, 1
  stwcx. r3, r0, r4
  blr
  #_ REGISTER_OUT cr 0x0000000020000000
  #_ MEMORY_OUT 10001050 80000002 CCCCCCCC

test_stdcx_success:
  #_ MEMORY_IN 10001050 80000000 00000005
  #_ REGISTER_IN r4 0x10001050
  ldarx r3, r0, r4
  addi r3, r3, 1
  stdcx. r3, r0, r4
  blr
  #_ REGISTER_OUT r3 0x8000000000000006
  #_ REGISTER_OUT cr 0x0000000020000000
  #_ MEMORY_OUT 10001050 80000000 00000006

test_stdcx_failure:
  #_ MEMORY_IN 10001050 80000000 00000005
  #_ REGISTER_IN r4 0x10001050
  #_ REGISTER_IN r6 0x0000000000000009
  ldarx r3, r0, r4
  addi r3, r3, 1
  std r6, 0(r4)
  stdcx. r3, r0, r4
  blr
  #_ REGISTER_OUT cr 0x0000000000000000
  #_ MEMORY_OUT 10001050 00000000 00000009
