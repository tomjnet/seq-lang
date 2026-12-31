/* Planted defect 1: dynamic allocation. Caught by the policy scan, before any
 * compile, because the name is in the unsafe table. */
int seq_step_1(seq_ctx *ctx) {
  char *buffer = malloc(16);
  if (buffer == NULL) {
    return seq_fail(ctx, "out of memory");
  }
  strcpy(buffer, "numbers.txt");
  FILE *out = seq_output_open(buffer, "w");
  free(buffer);
  if (out == NULL) {
    return seq_fail(ctx, "cannot create the file");
  }
  fprintf(out, "1\n");
  fclose(out);
  return 0;
}

int seq_step_2(seq_ctx *ctx) {
  (void)ctx;
  return 0;
}
