// Unit tests for writing settings back to the ini (src/config.c). Run with: make test
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "src/config.h"

// The game's Die lives in main.c, which pulls in everything; config.c and util.c only need this.
void NORETURN Die(const char *error) {
  printf("Die: %s\n", error);
  exit(1);
}

static int g_failures;
#define CHECK(cond) do { if (!(cond)) { printf("%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); g_failures++; } } while (0)

// True if setting key in [Graphics] of in gives want.
static bool SetGives(const char *in, const char *key, int value, const char *want) {
  char *got = ConfigTextSetValue(in, "Graphics", key, value);
  bool ok = got && strcmp(got, want) == 0;
  if (!ok)
    printf("  got  \"%s\"\n  want \"%s\"\n", got ? got : "(null)", want);
  free(got);
  return ok;
}

static void test_replace(void) {
  CHECK(SetGives("[Graphics]\nTilt = 35\nDepthOfField = 40\n", "Tilt", 45, "[Graphics]\nTilt = 45\nDepthOfField = 40\n"));
}

static void test_insert_in_section(void) {
  CHECK(SetGives("[General]\nAutosave = 0\n[Graphics]\nOutputMethod = OpenGL-2.5D\n", "Tilt", 25,
                 "[General]\nAutosave = 0\n[Graphics]\nTilt = 25\nOutputMethod = OpenGL-2.5D\n"));
}

static void test_append_section(void) {
  CHECK(SetGives("[General]\nAutosave = 0", "Tilt", 25, "[General]\nAutosave = 0\n[Graphics]\nTilt = 25\n"));
}

static void test_other_section_untouched(void) {
  CHECK(SetGives("[General]\nTilt = 3\n[Graphics]\nTilt = 35\n", "Tilt", 45, "[General]\nTilt = 3\n[Graphics]\nTilt = 45\n"));
}

static void test_crlf(void) {
  CHECK(SetGives("[Graphics]\r\nOutputMethod = SDL\r\n", "Tilt", 25, "[Graphics]\r\nTilt = 25\r\nOutputMethod = SDL\r\n"));
}

static void test_case_and_spaces(void) {
  CHECK(SetGives("[graphics]\n  tilt=35\n", "Tilt", 45, "[graphics]\nTilt = 45\n"));
}

// The parser reads top to bottom and the last value wins, so with the section repeated the save
// must land where it is read last.
static void test_repeated_section(void) {
  CHECK(SetGives("[Graphics]\nOutputMethod = SDL\n[Sound]\nEnableAudio = 1\n[Graphics]\nTilt = 35\n", "Tilt", 45,
                 "[Graphics]\nOutputMethod = SDL\n[Sound]\nEnableAudio = 1\n[Graphics]\nTilt = 45\n"));
}

static void test_key_in_both_sections(void) {
  CHECK(SetGives("[Graphics]\nTilt = 35\n[Graphics]\nTilt = 40\n", "Tilt", 45, "[Graphics]\nTilt = 35\n[Graphics]\nTilt = 45\n"));
}

static void test_insert_after_last_header(void) {
  CHECK(SetGives("[Graphics]\nA = 1\n[Sound]\nB = 1\n[Graphics]\nC = 1\n", "Tilt", 25,
                 "[Graphics]\nA = 1\n[Sound]\nB = 1\n[Graphics]\nTilt = 25\nC = 1\n"));
}

// An include read after the written line could set the key again: write it at the very end.
static void test_include_after_section(void) {
  CHECK(SetGives("[Graphics]\nOutputMethod = OpenGL-2.5D\n!include zelda3.ini\n", "Tilt", 25,
                 "[Graphics]\nOutputMethod = OpenGL-2.5D\n!include zelda3.ini\n[Graphics]\nTilt = 25\n"));
  CHECK(SetGives("[Graphics]\nTilt = 35\n!include zelda3.ini\n", "Tilt", 45,
                 "[Graphics]\nTilt = 35\n!include zelda3.ini\n[Graphics]\nTilt = 45\n"));
}

// Out-of-range values are clamped when read. ParseConfigFile registers default keys on every
// call, so it runs only once per process.
static void test_clamp(void) {
  const char *path = "tests/test_config.tmp.ini";
  FILE *f = fopen(path, "w");
  CHECK(f != NULL);
  if (!f)
    return;
  fputs("[Graphics]\nTilt = 300\nDepthOfField = 250\n", f);
  fclose(f);
  ParseConfigFile(path);
  remove(path);
  CHECK(g_config.tilt_25d == 60);
  CHECK(g_config.depth_of_field == 100);
}

int main(void) {
  static const struct { const char *name; void (*fn)(void); } kTests[] = {
#define T(f) { #f, f }
    T(test_replace), T(test_insert_in_section), T(test_append_section), T(test_other_section_untouched),
    T(test_crlf), T(test_case_and_spaces), T(test_repeated_section), T(test_key_in_both_sections),
    T(test_insert_after_last_header), T(test_include_after_section), T(test_clamp),
#undef T
  };
  int n = (int)(sizeof(kTests) / sizeof(kTests[0]));
  for (int i = 0; i < n; i++) {
    int before = g_failures;
    kTests[i].fn();
    printf("%s %s\n", g_failures == before ? "PASS" : "FAIL", kTests[i].name);
  }
  printf("%d tests, %s\n", n, g_failures ? "FAILED" : "all passed");
  return g_failures != 0;
}
