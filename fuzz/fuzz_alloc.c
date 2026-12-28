/* Allocation fault injector for the libogg fuzz targets. */
#include <stdlib.h>

static int countdown = -1; /* <0: disarmed */
static int failed = 0;

void fuzz_alloc_arm(int n) {
  countdown = n;
  failed = 0;
}

int fuzz_alloc_failed(void) { return failed; }

static int should_fail(void) {
  if (countdown < 0) return 0;
  if (countdown-- == 0) {
    failed = 1;
    return 1;
  }
  return 0;
}

void *fuzz_malloc(size_t size) { return should_fail() ? NULL : malloc(size); }

void *fuzz_calloc(size_t nmemb, size_t size) {
  return should_fail() ? NULL : calloc(nmemb, size);
}

void *fuzz_realloc(void *ptr, size_t size) {
  return should_fail() ? NULL : realloc(ptr, size);
}
