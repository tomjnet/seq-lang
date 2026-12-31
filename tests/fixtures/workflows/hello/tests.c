SEQ_TEST(Hello, StepSucceeds) {
  seq_ctx ctx;
  seq_ctx_init(&ctx);
  SEQ_EXPECT_EQ(0, seq_step_1(&ctx));
}

SEQ_TEST(Hello, StepLeavesNoErrorMessage) {
  seq_ctx ctx;
  seq_ctx_init(&ctx);
  SEQ_ASSERT_EQ(0, seq_step_1(&ctx));
  SEQ_EXPECT_STREQ("", ctx.message);
}
