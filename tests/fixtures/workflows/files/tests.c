SEQ_TEST(Files, StepsRunInOrder) {
  seq_ctx ctx;
  seq_ctx_init(&ctx);
  SEQ_ASSERT_EQ(0, seq_step_1(&ctx));
  SEQ_ASSERT_EQ(0, seq_step_2(&ctx));
}

SEQ_TEST(Files, TotalIsFifteen) {
  seq_ctx ctx;
  char total[32];
  seq_ctx_init(&ctx);
  SEQ_ASSERT_EQ(0, seq_step_1(&ctx));
  SEQ_ASSERT_EQ(0, seq_step_2(&ctx));
  SEQ_ASSERT_TRUE(seq_test_read_file("total.txt", total, sizeof(total)) >= 0);
  SEQ_EXPECT_EQ(15, atol(total));
}
