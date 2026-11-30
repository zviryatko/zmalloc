/* zmalloc's request heap: a second heap next to malloc's, for memory that
 * lives exactly as long as one request.  Blocks from it must be freed with
 * zmalloc_heap_free (or left to the reset), never with free().
 *
 *   zmalloc_heap_reset()  frees every block at once; keeps the first chunks
 *                         holding ZMALLOC_HEAP_KEEP_KB (4096) resident for
 *                         the next request and unmaps the rest.
 *
 * The functions are exported by libzmalloc.so; look them up with dlsym() to
 * use them only when zmalloc is loaded. */
#ifndef ZMALLOC_H
#define ZMALLOC_H
#include <stddef.h>
void  *zmalloc_heap_malloc(size_t size);
void  *zmalloc_heap_calloc(size_t n, size_t size);
void  *zmalloc_heap_realloc(void *p, size_t size);
void   zmalloc_heap_free(void *p);
size_t zmalloc_heap_usable_size(void *p);
void   zmalloc_heap_reset(void);
#endif
