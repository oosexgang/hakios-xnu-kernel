/*
 * The iPhone's screen at the panel's shape, in SpringBoard.
 *
 * The kernel's display is the iPhone's (828 x 1792 for the iPhone 11), and on a panel taller for its width it draws
 * a canvas of the iPhone's width and the panel's shape (drivers/iokit/MiniIOMobileFramebuffer.cpp: 828 x 1840 on a
 * panel of 1080 x 2400), so that nothing is stretched. SpringBoard tells the kind of screen it is on by its size in
 * points (SpringBoardHome's screen types, 24B119): the size, the scale, the artwork subtype and the home button are
 * held against every type's (SBHScreenSpecificationEqualToScreenSpecification), and a size that is no iPhone's falls
 * through to the nearest smaller type. 414 x 920 points became the iPhone X's type: its notch (209 x 30 points)
 * went to every application as the screen's exclusion area, and the status bar, which picks its layout by the
 * notch's size (STUIStatusBarVisualProvider_FixedSplit: Split828 wants 227 x 32), found none of its layouts: the
 * clock was gone from it.
 *
 * So the comparison is made here, as SpringBoardHome makes it, but a screen of the same width, scale and artwork
 * subtype is the same type whatever its height: the subtype is the iPhone's screen (its height in pixels), and on an
 * iPhone the two never differ. The function is made to branch here (ldr x16, #8; br x16; the address): its callers
 * are in the shared cache, where interposing does not reach.
 */
#include <dlfcn.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <ptrauth.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* SBHScreenSpecification (SBHGetScreenSpecification, 24B119): subtype 0 and home button -1 stand for any */
struct screen_spec {
	double width, height, scale;
	long subtype;
	long home_button;
};

static bool told;

static bool
same_screen(const struct screen_spec *a, const struct screen_spec *b)
{
	const bool same_iphone = a->subtype != 0 && a->subtype == b->subtype;
	bool same = a->width == b->width && a->scale == b->scale && (a->height == b->height || same_iphone);

	if (a->subtype != 0) {
		same = same && b->subtype != 0 && a->subtype == b->subtype;
	}
	if (a->home_button != -1 && b->home_button != -1) {
		same = same && (a->home_button == 2) == (b->home_button == 2);
	}
	if (same && a->height != b->height && !told) {
		char line[160];

		told = true;
		snprintf(line, sizeof(line), "darwin: screen: %gx%g points taken as the iPhone's %gx%g (artwork subtype %ld)\n",
		    b->width, b->height, a->width, a->height, a->subtype);
		write(2, line, strlen(line));
	}
	return same;
}

__attribute__((constructor))
static void
screen_init(void)
{
	void *at = dlsym(RTLD_DEFAULT, "SBHScreenSpecificationEqualToScreenSpecification");
	uint64_t where, target = (uint64_t)(uintptr_t)ptrauth_strip((void *)same_screen, ptrauth_key_function_pointer);
	uint32_t words[4] = { 0x58000050, 0xd61f0200, (uint32_t)target, (uint32_t)(target >> 32) };   /* ldr x16, #8; br x16 */
	vm_address_t page;
	vm_size_t len;

	if (at == NULL) {
		static const char none[] = "darwin: screen: no SBHScreenSpecificationEqualToScreenSpecification: left alone\n";
		write(2, none, sizeof(none) - 1);
		return;
	}
	where = (uint64_t)(uintptr_t)ptrauth_strip(at, ptrauth_key_function_pointer);
	page = (vm_address_t)(where & ~(uint64_t)(vm_page_size - 1));
	len = (vm_size_t)(((where + sizeof(words) + vm_page_size - 1) & ~(uint64_t)(vm_page_size - 1)) - page);
	if (vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		static const char ro[] = "darwin: screen: the comparison is not writable: left alone\n";
		write(2, ro, sizeof(ro) - 1);
		return;
	}
	memcpy((void *)(uintptr_t)where, words, sizeof(words));
	vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate((void *)(uintptr_t)where, sizeof(words));
}
