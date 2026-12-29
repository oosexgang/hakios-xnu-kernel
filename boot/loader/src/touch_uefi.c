/* Part of the loader (included by loader.c, not compiled alone): universal UEFI pointer (EFI_ABSOLUTE_POINTER_PROTOCOL) polled from Core 0 for /dev/darwin-touch. */

#define LOADER_TOUCH_MAGIC   0x4843554f54574452ULL
#define LOADER_TOUCH_VERSION 1u

struct loader_touch {
	uint64_t magic;
	uint32_t version;
	uint32_t size;
	volatile uint32_t sequence;
	volatile uint32_t active;
	volatile uint32_t down;
	volatile uint32_t x;
	volatile uint32_t y;
	volatile uint32_t max_x;
	volatile uint32_t max_y;
	volatile uint64_t polls;
} __attribute__((aligned(64)));

static struct loader_touch touch_uefi_shared = {
	.magic = LOADER_TOUCH_MAGIC,
	.version = LOADER_TOUCH_VERSION,
	.size = (uint32_t)sizeof(struct loader_touch),
};
static efi_absolute_pointer *touch_uefi_proto;
static int touch_uefi_enabled;
static uint32_t touch_uefi_last_down, touch_uefi_last_x, touch_uefi_last_y;

static uint32_t
touch_uefi_scale(uint64_t val, uint64_t min_v, uint64_t max_v)
{
	uint64_t span;

	if (max_v <= min_v || val <= min_v) {
		return 0;
	}
	if (val >= max_v) {
		return 65535u;
	}
	span = max_v - min_v;
	return (uint32_t)(((val - min_v) * 65535ULL) / span);
}

static int
touch_uefi_start(void)
{
	static const efi_guid abs_guid = EFI_ABSOLUTE_POINTER_GUID;
	void *p = NULL;
	efi_status s;

	touch_uefi_enabled = 0;
	touch_uefi_proto = NULL;
	touch_uefi_shared.active = 0;
	touch_uefi_shared.down = 0;
	touch_uefi_shared.sequence = 0;
	touch_uefi_shared.polls = 0;
	touch_uefi_last_down = 0;
	touch_uefi_last_x = 0;
	touch_uefi_last_y = 0;
	if (BS == NULL) {
		return 0;
	}
	s = BS->locate_protocol(&abs_guid, NULL, &p);
	if (EFI_ERROR(s) || p == NULL) {
		clean_dcache((uint64_t)(uintptr_t)&touch_uefi_shared,
		    (uint64_t)(uintptr_t)&touch_uefi_shared + sizeof(touch_uefi_shared));
		return 0;
	}
	touch_uefi_proto = (efi_absolute_pointer *)p;
	if (touch_uefi_proto->reset != NULL) {
		(void)touch_uefi_proto->reset(touch_uefi_proto, 0);
	}
	if (touch_uefi_proto->mode != NULL) {
		uint64_t span_x = touch_uefi_proto->mode->abs_max_x > touch_uefi_proto->mode->abs_min_x ?
		    touch_uefi_proto->mode->abs_max_x - touch_uefi_proto->mode->abs_min_x : 0;
		uint64_t span_y = touch_uefi_proto->mode->abs_max_y > touch_uefi_proto->mode->abs_min_y ?
		    touch_uefi_proto->mode->abs_max_y - touch_uefi_proto->mode->abs_min_y : 0;
		touch_uefi_shared.max_x = (uint32_t)(span_x > 0xffffffffULL ? 0xffffffffULL : span_x);
		touch_uefi_shared.max_y = (uint32_t)(span_y > 0xffffffffULL ? 0xffffffffULL : span_y);
	}
	touch_uefi_shared.active = 1;
	touch_uefi_shared.sequence = 2;
	touch_uefi_enabled = 1;
	clean_dcache((uint64_t)(uintptr_t)&touch_uefi_shared,
	    (uint64_t)(uintptr_t)&touch_uefi_shared + sizeof(touch_uefi_shared));
	print("touch: UEFI AbsolutePointer active (%ux%u)\n",
	    (unsigned)touch_uefi_shared.max_x, (unsigned)touch_uefi_shared.max_y);
	return 1;
}

static void
touch_uefi_poll(void)
{
	efi_absolute_pointer_state st;
	efi_status s;
	uint32_t down, sx, sy;
	uint64_t min_x = 0, max_x = 65535, min_y = 0, max_y = 65535;

	if (!touch_uefi_enabled || touch_uefi_proto == NULL || touch_uefi_proto->get_state == NULL) {
		return;
	}
	s = touch_uefi_proto->get_state(touch_uefi_proto, &st);
	touch_uefi_shared.polls++;
	if (EFI_ERROR(s)) {
		return;
	}
	if (touch_uefi_proto->mode != NULL) {
		min_x = touch_uefi_proto->mode->abs_min_x;
		max_x = touch_uefi_proto->mode->abs_max_x;
		min_y = touch_uefi_proto->mode->abs_min_y;
		max_y = touch_uefi_proto->mode->abs_max_y;
	}
	down = (st.active_buttons & 1u) ? 1u : 0u;
	sx = touch_uefi_scale(st.current_x, min_x, max_x);
	sy = touch_uefi_scale(st.current_y, min_y, max_y);
	if (down != touch_uefi_last_down || (down && (sx != touch_uefi_last_x || sy != touch_uefi_last_y))) {
		touch_uefi_shared.sequence++;
		__asm__ volatile ("dmb ishst" ::: "memory");
		touch_uefi_shared.down = down;
		touch_uefi_shared.x = sx;
		touch_uefi_shared.y = sy;
		__asm__ volatile ("dmb ishst" ::: "memory");
		touch_uefi_shared.sequence++;
		clean_dcache((uint64_t)(uintptr_t)&touch_uefi_shared,
		    (uint64_t)(uintptr_t)&touch_uefi_shared + sizeof(touch_uefi_shared));
		touch_uefi_last_down = down;
		touch_uefi_last_x = sx;
		touch_uefi_last_y = sy;
	}
}

static void
touch_uefi_stop(void)
{
	touch_uefi_enabled = 0;
	touch_uefi_shared.active = 0;
	touch_uefi_shared.down = 0;
	touch_uefi_proto = NULL;
	clean_dcache((uint64_t)(uintptr_t)&touch_uefi_shared,
	    (uint64_t)(uintptr_t)&touch_uefi_shared + sizeof(touch_uefi_shared));
}
