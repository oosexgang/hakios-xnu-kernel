/*
 * The kernel's own UFS driver (bsd/dev/board/storage/ufshc.c), as bsd/dev/board/storage/ufs.c uses it.
 */
#ifndef _DARWIN_UFSHC_H_
#define _DARWIN_UFSHC_H_

#include <stdbool.h>
#include <stdint.h>

/* what the loader's page says about it (struct loader_block's native sections) */
struct ufshc_loader {
	uint64_t hc_pa;                         /* the controller's registers; 0: not offered */
	uint64_t area_pa;                       /* the loader's memory for this kernel's list and command descriptors */
	uint32_t area_size, ucd_offset, ucd_size, slots;
	uint32_t uefi_lo, uefi_hi;              /* UEFI's list */
	volatile uint32_t *take_back;           /* the loader's: it takes the controller back, send nothing more */
	volatile uint32_t *list_in;             /* this kernel's: its list is in */
	uint32_t *switched_in, *switched_out;
	volatile uint32_t *cnr_at_switch;       /* this kernel's: UTRLCNR when its list went in */
};

/* Physical geometry and identity discovered by SCSI probing of a LUN. */
struct ufshc_lun_info {
	bool present;
	uint32_t block_size;
	uint64_t blocks;
	char vendor[9];
	char product[17];
	char rev[5];
};

bool ufshc_probe(const struct ufshc_loader *loader, bool only);
bool ufshc_init_standalone(uint64_t phys_addr, uint32_t spi_irq);
bool ufshc_is_standalone(void);
int ufshc_probe_lun(uint8_t lun, struct ufshc_lun_info *info);
bool ufshc_available(void);
void ufshc_set_luns(uint32_t mask);
int ufshc_switch_in(bool prove);
int ufshc_switch_out(const char *why);
bool ufshc_list_in(void);
int ufshc_read(uint8_t lun, uint64_t offset, uint8_t *dst, uint64_t len);
/* the same, the waiter looking at its request for SPIN_US before it sleeps (0: as ufshc_read) */
int ufshc_read_spin(uint8_t lun, uint64_t offset, uint8_t *dst, uint64_t len, uint32_t spin_us);
/* writes: only into registered windows (bsd/dev/board/storage/ufshc.c, "Writes") */
int ufshc_set_write_window(uint8_t lun, uint64_t first, uint64_t end);
int ufshc_add_write_window(uint8_t lun, uint64_t first, uint64_t end);
bool ufshc_can_write(void);
int ufshc_write(uint8_t lun, uint64_t offset, const uint8_t *src, uint64_t len);
int ufshc_flush(uint8_t lun);
void ufshc_report(const char *when);

#endif
