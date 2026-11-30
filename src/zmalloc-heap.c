/* The request heap: zmalloc.c built a second time under zmalloc_heap_* names,
   with its own chunks, so that a runtime can put the memory of one request in
   it and drop all of it with zmalloc_heap_reset() instead of freeing block by
   block.  See zmalloc.h. */
#define ZMALLOC_REQUEST_HEAP
#include "zmalloc.c"
