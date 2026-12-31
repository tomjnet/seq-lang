SEQ_TEST(Files, StepsRunInOrder) {
  seq_ctx ctx;
  seq_ctx_init(&ctx);
  SEQ_ASSERT_EQ(0, seq_step_1(&ctx));
}

/* Crashes the whole test binary. */
SEQ_TEST(Files, Crashes) {
  volatile int *nowhere = NULL;
  *nowhere = 1;
}
