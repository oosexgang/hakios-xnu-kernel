/* kalloc_data() of the driver under test, its memory kept for the test to look through (gsi_drivers_test.c) */
#include <kern/kalloc.h>
#undef kalloc_data
#define kalloc_data(size, flags)        kept_calloc(size)
void *kept_calloc(size_t size);
