/* Force-included (-include) into libogg's own sources in fuzz builds so that
 * the library's allocations can be made to fail on demand.  Not included by
 * the fuzz targets themselves.
 */
#ifndef LIBOGG_FUZZ_ALLOC_H
#define LIBOGG_FUZZ_ALLOC_H

#include <stdlib.h>

void *fuzz_malloc(size_t size);
void *fuzz_calloc(size_t nmemb, size_t size);
void *fuzz_realloc(void *ptr, size_t size);

#define malloc fuzz_malloc
#define calloc fuzz_calloc
#define realloc fuzz_realloc

#endif
