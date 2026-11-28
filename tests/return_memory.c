/*
 * The property that distinguishes zmalloc from a plain fast allocator: freed
 * memory goes back to the kernel.  Only enforced when running on zmalloc
 * (ZMALLOC_TEST_ON=1, set by tests/run.sh); on another allocator the numbers
 * are printed for comparison and the test passes.
 *
 *   - 256 MB in 64 KB blocks: after free, RSS must fall back to within the
 *     retain cap (16 MB default) plus slack of the starting point
 *   - 100 MB in 100-byte objects: same, once every run is empty
 *   - malloc_trim(0) releases what the cap kept
 */
#include <malloc.h>
#include "test.h"

/* musl has no malloc_trim; a weak reference resolves to zmalloc's (preloaded or
   linked in), to glibc's, or to NULL */
extern int malloc_trim(size_t) __attribute__((weak));

#define SLACK_KB (24 * 1024)   /* retain cap 16 MB + cached chunk + libc noise */

int main(void)
{
    int strict = t_on_zmalloc();
    enum { NL = 4096, NS = 1000000 };
    static unsigned char *large[NL];
    static unsigned char *small[NS];
    memset(large, 0, sizeof large);             /* fault the pointer tables in before measuring */
    memset(small, 0, sizeof small);
    long base = t_rss_kb();

    /* page-tier blocks */
    for (int i = 0; i < NL; i++) { large[i] = malloc(65536); if (large[i]) memset(large[i], 1, 65536); }
    long peak = t_rss_kb();
    CHECK(peak - base > 200 * 1024, "RSS did not grow after touching 256 MB (%ld -> %ld kB)", base, peak);
    for (int i = 0; i < NL; i++) free(large[i]);
    long after = t_rss_kb();
    fprintf(stderr, "  large: base %ld kB, peak %ld kB, after free %ld kB\n", base, peak, after);
    if (strict) CHECK(after - base < SLACK_KB, "RSS after freeing 256 MB of 64 KB blocks still %ld kB above start", after - base);

    /* small objects */
    for (int i = 0; i < NS; i++) { small[i] = malloc(100); if (small[i]) memset(small[i], 2, 100); }
    long peak2 = t_rss_kb();
    CHECK(peak2 - base > 90 * 1024, "RSS did not grow after 1M small objects (%ld -> %ld kB)", base, peak2);
    for (int i = 0; i < NS; i++) free(small[i]);
    long after2 = t_rss_kb();
    fprintf(stderr, "  small: peak %ld kB, after free %ld kB\n", peak2, after2);
    if (strict) CHECK(after2 - base < SLACK_KB, "RSS after freeing 1M small objects still %ld kB above start", after2 - base);

    /* malloc_trim releases the retained remainder (musl has no malloc_trim: look it up) */
    if (strict) CHECK(malloc_trim != NULL, "malloc_trim not exported");
    if (malloc_trim) malloc_trim(0);
    long trimmed = t_rss_kb();
    fprintf(stderr, "  after malloc_trim: %ld kB\n", trimmed);
    if (strict) CHECK(trimmed - base < 4 * 1024, "RSS after malloc_trim still %ld kB above start", trimmed - base);

    /* a 40 MB block: freed at once, nothing retained */
    unsigned char *huge = malloc(40u << 20);
    if (huge) memset(huge, 3, 40u << 20);
    long peak3 = t_rss_kb();
    free(huge);
    long after3 = t_rss_kb();
    CHECK(peak3 - base > 38 * 1024, "RSS did not grow with a 40 MB block");
    if (strict) CHECK(after3 - base < 4 * 1024, "RSS after freeing a 40 MB block still %ld kB above start", after3 - base);

    T_END("return_memory");
}
