/*
 * A page cache's pages (sys/ubc.h, vm/vm_pageout_xnu.h, vm/vm_ubc.h), as a disk's driver is handed them: a list of page
 * numbers. Which memory a number stands for is the test's to say.
 */
#ifndef _FAKEKERNEL_SYS_UBC_H_
#define _FAKEKERNEL_SYS_UBC_H_

#include "../fakekernel.h"

#define FAKE_UPL_PAGES                  16
struct fake_upl {
	uint32_t data_offset;           /* where in the first page the data begins */
	ppnum_t pages[FAKE_UPL_PAGES];
	bool vector;                    /* several UPLs in one */
};
typedef struct fake_upl *upl_t;
typedef struct fake_upl upl_page_info_t;
#define ubc_upl_pageinfo(upl)           (upl)
#define upl_phys_page(pl, index)        ((pl)->pages[index])
#define upl_get_data_offset(upl)        ((upl)->data_offset)
#define vector_upl_is_valid(upl)        ((upl)->vector)

#endif
