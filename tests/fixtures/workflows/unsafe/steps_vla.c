/* Planted defect 2: a variable length array. No forbidden name appears, so the
 * policy scan passes it; the compiler rejects it. */
int seq_step_1(seq_ctx *ctx) {
  int count = 0;
  FILE *out = seq_output_open("numbers.txt", "w");
  if (out == NULL) {
    return seq_fail(ctx, "cannot create numbers.txt");
  }
  for (int i = 1; i <= 5; ++i) {
    fprintf(out, "%d\n", i);
    ++count;
  }
  fclose(out);
  {
    long values[count];
    for (int i = 0; i < count; ++i) {
      values[i] = i;
    }
    if (values[0] != 0) {
      return seq_fail(ctx, "impossible");
    }
  }
  return 0;
}

int seq_step_2(seq_ctx *ctx) {
  (void)ctx;
  return 0;
}
