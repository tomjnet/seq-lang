SEQ_TEST(Chart, AllStepsSucceed) {
  seq_ctx ctx;
  seq_ctx_init(&ctx);
  SEQ_ASSERT_EQ(0, seq_step_1(&ctx));
  SEQ_ASSERT_EQ(0, seq_step_2(&ctx));
  SEQ_ASSERT_EQ(0, seq_step_3(&ctx));
}

SEQ_TEST(Chart, WritesFiveTransactions) {
  seq_ctx ctx;
  seq_ctx_init(&ctx);
  SEQ_ASSERT_EQ(0, seq_step_1(&ctx));
  SEQ_EXPECT_EQ(5, seq_test_count_lines("company.txt"));
}

SEQ_TEST(Chart, ProducesPng) {
  seq_ctx ctx;
  char signature[16];
  seq_ctx_init(&ctx);
  SEQ_ASSERT_EQ(0, seq_step_1(&ctx));
  SEQ_ASSERT_EQ(0, seq_step_2(&ctx));
  SEQ_ASSERT_EQ(0, seq_step_3(&ctx));
  SEQ_ASSERT_TRUE(seq_test_read_file("top3.png", signature,
                                     sizeof(signature)) >= 4);
  SEQ_EXPECT_EQ('P', signature[1]);
  SEQ_EXPECT_EQ('N', signature[2]);
  SEQ_EXPECT_EQ('G', signature[3]);
}
