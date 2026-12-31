/* Rejected by the memory-safety policy: a generated test is C now and is held
 * to the same rules as the program it tests. */
SEQ_TEST(Files, UsesMalloc) {
  seq_ctx ctx;
  char *buffer = malloc(32);
  seq_ctx_init(&ctx);
  strcpy(buffer, "total.txt");
  SEQ_EXPECT_EQ(0, seq_step_1(&ctx));
  free(buffer);
}
