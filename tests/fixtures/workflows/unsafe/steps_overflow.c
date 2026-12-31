/* Planted defect 4: signed integer overflow. Not a name, not a VLA, not an
 * out-of-bounds access; undefined behaviour that the optimizer is entitled to
 * assume cannot happen. Only the undefined-behaviour sanitizer sees it. */
int seq_step_1(seq_ctx *ctx) {
  FILE *out = seq_output_open("numbers.txt", "w");
  if (out == NULL) {
    return seq_fail(ctx, "cannot create numbers.txt");
  }
  fprintf(out, "2147483647\n");
  fclose(out);
  return 0;
}

int seq_step_2(seq_ctx *ctx) {
  char line[32];
  int value = 0;
  FILE *in = seq_output_open("numbers.txt", "r");
  if (in == NULL) {
    return seq_fail(ctx, "cannot open numbers.txt");
  }
  if (fgets(line, (int)sizeof(line), in) == NULL) {
    fclose(in);
    return seq_fail(ctx, "cannot read numbers.txt");
  }
  fclose(in);
  value = (int)atol(line);
  /* INT_MAX + 1. */
  value = value + 1;

  FILE *out = seq_output_open("total.txt", "w");
  if (out == NULL) {
    return seq_fail(ctx, "cannot create total.txt");
  }
  fprintf(out, "%d\n", value);
  fclose(out);
  printf("sum=%d\n", value);
  return 0;
}
