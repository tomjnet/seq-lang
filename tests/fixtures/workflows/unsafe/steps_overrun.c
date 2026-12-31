/* Planted defect 3: a stack buffer overrun. Every name is permitted, the
 * array size is a constant, and gcc -O3 compiles it without complaint. Only
 * the sanitizer acceptance run sees it. */
static long seq_totals[4];

int seq_step_1(seq_ctx *ctx) {
  FILE *out = seq_output_open("numbers.txt", "w");
  if (out == NULL) {
    return seq_fail(ctx, "cannot create numbers.txt");
  }
  for (int i = 1; i <= 5; ++i) {
    fprintf(out, "%d\n", i);
  }
  fclose(out);
  return 0;
}

int seq_step_2(seq_ctx *ctx) {
  char line[8];
  long sum = 0;
  int index = 0;
  FILE *in = seq_output_open("numbers.txt", "r");
  if (in == NULL) {
    return seq_fail(ctx, "cannot open numbers.txt");
  }
  while (fgets(line, (int)sizeof(line), in) != NULL) {
    /* Five values into four slots. */
    seq_totals[index] = atol(line);
    sum += seq_totals[index];
    ++index;
  }
  fclose(in);

  FILE *out = seq_output_open("total.txt", "w");
  if (out == NULL) {
    return seq_fail(ctx, "cannot create total.txt");
  }
  fprintf(out, "%ld\n", sum);
  fclose(out);
  printf("sum=%ld\n", sum);
  return 0;
}
