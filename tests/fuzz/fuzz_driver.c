/* A deterministic driver for the fuzz targets, for builds without libFuzzer.
 *
 * Each target in this directory is a plain LLVMFuzzerTestOneInput function
 * whose body is a set of properties that must hold for every input. libFuzzer
 * supplies interesting inputs; it does not supply the properties. So the same
 * entry point is useful without it, driven over a fixed corpus, and that is
 * what this does.
 *
 * Two reasons it is worth having rather than relying on the fuzz preset:
 *
 *   - libFuzzer needs Clang's sanitizer runtime (libclang-rt-18-dev), which
 *     is not installed on every machine, including the reference development
 *     one. Without this driver the properties would be checked only in CI.
 *   - A fuzzer finds a crashing input once; a corpus keeps checking it. Any
 *     input a fuzzer does find belongs in the corpus below, so the bug it
 *     found stays fixed.
 *
 * With file arguments it reads each as one input, so a crash file produced by
 * libFuzzer can be replayed directly:
 *
 *   ./seq_fuzzcheck_path crash-da39a3ee
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <stdint.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

/* Inputs chosen to hit the branches the targets care about, including every
 * UTF-8 rejection class and every path rule. Byte strings with an explicit
 * length, because several contain an interior NUL. */
typedef struct CorpusEntry {
  const char *bytes;
  size_t size;
} CorpusEntry;

#define ENTRY(literal) {literal, sizeof(literal) - 1u}

static const CorpusEntry kCorpus[] = {
    /* Trivial and boundary. */
    ENTRY(""),
    ENTRY("a"),
    ENTRY("/"),
    ENTRY("//"),
    ENTRY("."),
    ENTRY(".."),
    ENTRY("..."),
    ENTRY("./"),
    ENTRY("../"),
    /* Paths that must be accepted. */
    ENTRY("a/b/c.txt"),
    ENTRY("output/report.png"),
    ENTRY("caf\xC3\xA9.txt"),
    ENTRY("a..b"),
    /* Paths that must be refused, one per rule. */
    ENTRY("/etc/passwd"),
    ENTRY("a/../../etc/passwd"),
    ENTRY("a//b"),
    ENTRY("a/"),
    ENTRY("a\\b"),
    ENTRY("a\nb"),
    ENTRY("a\x7F" "b"),
    {"a\0b", 3u},
    /* UTF-8: valid, including the edges of each length class. */
    ENTRY("\x7F"),
    ENTRY("\xC2\x80"),
    ENTRY("\xDF\xBF"),
    ENTRY("\xE0\xA0\x80"),
    ENTRY("\xEF\xBF\xBF"),
    ENTRY("\xF0\x90\x80\x80"),
    ENTRY("\xF4\x8F\xBF\xBF"),
    /* UTF-8: overlong forms. */
    ENTRY("\xC0\xAF"),
    ENTRY("\xC1\xBF"),
    ENTRY("\xE0\x80\xAF"),
    ENTRY("\xE0\x9F\xBF"),
    ENTRY("\xF0\x80\x80\xAF"),
    ENTRY("\xF0\x8F\xBF\xBF"),
    /* UTF-8: surrogates and out of range. */
    ENTRY("\xED\xA0\x80"),
    ENTRY("\xED\xBF\xBF"),
    ENTRY("\xF4\x90\x80\x80"),
    ENTRY("\xF5\x80\x80\x80"),
    /* UTF-8: truncated and stray continuations. */
    ENTRY("\xC3"),
    ENTRY("\xE2\x82"),
    ENTRY("\xF0\x9F\x92"),
    ENTRY("\x80"),
    ENTRY("\xBF"),
    ENTRY("\xFE"),
    ENTRY("\xFF"),
    ENTRY("\xFF\xFF\xFF\xFF"),
    /* Mixtures, which is where an off-by-one in the walk shows up. */
    ENTRY("a\xC3\xA9/b"),
    ENTRY("\xC3\xA9\xC3"),
    ENTRY("dir/\xED\xA0\x80/file"),
    ENTRY("\xF0\x9F\x92\xA9/ok"),
    /* JSON, for fuzz_json: the shapes a model response takes, and the ones a
     * depth or escape bug hides in. */
    ENTRY("{}"),
    ENTRY("[]"),
    ENTRY("null"),
    ENTRY("{\"a\":1}"),
    ENTRY("{\"a\":[1,2,{\"b\":null}]}"),
    ENTRY("\"\\u0041\\u00e9\\ud83d\\udca9\""),
    ENTRY("\"\\ud800\""),
    ENTRY("\"\\u0000\""),
    ENTRY("[[[[[[[[[[[[[[[[[[[[]]]]]]]]]]]]]]]]]]]]"),
    ENTRY("{\"a\":{\"a\":{\"a\":{\"a\":{\"a\":1}}}}}"),
    ENTRY("1e400"),
    ENTRY("-0.0"),
    ENTRY("{\"a\":1,\"a\":2}"),
    /* Seq source, for fuzz_source: a workflow that must validate, and the
     * mistakes around it. A corpus entry that parses is as important as one
     * that does not, since properties 5 and 6 only apply when it does. */
    ENTRY("model(\"https://huggingface.co/Qwen/Qwen2.5-Coder-1.5B-Instruct\")\n"
          "backend.C()\n"
          "name = \"w\"\n"
          "step {\n"
          "  ask(\"do something\")\n"
          "}\n"),
    ENTRY("model(\"x\")\nbackend.C()\nname = \"w\"\nstep { ask(\"a\") }\n"),
    ENTRY("name = \"w\"\n"),
    ENTRY("step {\n"),
    ENTRY("step { ask(\"unterminated\n"),
    ENTRY("name = \"\xED\xA0\x80\"\n"),
    ENTRY("\xEF\xBB\xBFname = \"w\"\r\n"),
    ENTRY("# comment only\n"),
    ENTRY("backend.Rust()\n"),
    ENTRY("ask(\"outside a step\")\n"),
    /* Settings, for fuzz_config: the TOML subset and the ways a value can be
     * written that the subset does not accept. */
    ENTRY("[limits]\ncpu_seconds = 30\n"),
    ENTRY("[model]\nendpoint = \"http://127.0.0.1:8080\"\n"),
    ENTRY("[build]\nsanitize_acceptance = true\n"),
    ENTRY("key = \"no section\"\n"),
    ENTRY("[a]\n[b]\nk = 1\n"),
    ENTRY("[a]\nk = \"unterminated\n"),
    ENTRY("[a]\nk = 'single'\n"),
    ENTRY("[a]\nk = \"a\\\"b\"\n"),
    ENTRY("[a.b]\nk = 1\n"),
    ENTRY("[a]\nk=1\nk=2\n"),
    ENTRY("[\n"),
    ENTRY("[]\nk = 1\n"),
    ENTRY("[a]\n = 1\n"),
    ENTRY("[a]\nk = \n"),
};

#undef ENTRY

static int run_file(const char *path) {
  FILE *const file = fopen(path, "rb");
  if (file == NULL) {
    (void)fprintf(stderr, "fuzz_driver: cannot open %s\n", path);
    return 1;
  }
  /* 1 MiB is far above anything a target needs and bounds a bad argument. */
  static uint8_t buffer[1u << 20];
  const size_t size = fread(buffer, 1u, sizeof(buffer), file);
  const int read_error = ferror(file);
  (void)fclose(file);
  if (read_error != 0) {
    (void)fprintf(stderr, "fuzz_driver: cannot read %s\n", path);
    return 1;
  }
  (void)LLVMFuzzerTestOneInput(buffer, size);
  return 0;
}

int main(int argc, char *argv[]) {
  if (argc > 1) {
    for (int i = 1; i < argc; ++i) {
      if (run_file(argv[i]) != 0) {
        return 1;
      }
    }
    (void)printf("fuzz_driver: replayed %d input(s)\n", argc - 1);
    return 0;
  }

  const size_t count = sizeof(kCorpus) / sizeof(kCorpus[0]);
  for (size_t i = 0u; i < count; ++i) {
    (void)LLVMFuzzerTestOneInput((const uint8_t *)kCorpus[i].bytes,
                                 kCorpus[i].size);
  }

  /* Also run every single byte on its own and every two-byte pair, which is
   * cheap and covers the lead-byte and continuation-byte tables exhaustively.
   * A property violation in either is then caught without a fuzzer. */
  for (unsigned value = 0u; value < 256u; ++value) {
    const uint8_t one = (uint8_t)value;
    (void)LLVMFuzzerTestOneInput(&one, 1u);
  }
  for (unsigned first = 0u; first < 256u; ++first) {
    for (unsigned second = 0u; second < 256u; ++second) {
      const uint8_t pair[2] = {(uint8_t)first,
                               (uint8_t)second};
      (void)LLVMFuzzerTestOneInput(pair, 2u);
    }
  }

  (void)printf("fuzz_driver: %zu corpus inputs and 65792 exhaustive inputs, "
               "all properties held\n",
               count);
  return 0;
}
