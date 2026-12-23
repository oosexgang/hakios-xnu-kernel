/*
 * The fake kernel's mach_vm_region() and what goes with it: what arch/arm64/kernel/a64emu.c asks of the map to read an
 * instruction from a page the process may run and not read (an execute-only page), and to rewrite one in
 * JavaScriptCore's JIT code. A test that includes this defines current_map(), mach_vm_region(), pmap_find_pa(),
 * ml_phys_read_word(), phystokv(), CleanPoU_DcacheRegion() and InvalidatePoU_IcacheRegion(), its models of the map,
 * the memory and the caches (workbench/a64emu_test.c).
 */
#pragma once
#include "../fakekernel.h"

typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;
typedef unsigned int mach_msg_type_number_t;
typedef unsigned int mach_port_t;
#define MACH_PORT_NULL                  0u
typedef int vm_prot_t;
#define VM_PROT_NONE                    0
#define VM_PROT_READ                    1
#define VM_PROT_WRITE                   2
#define VM_PROT_EXECUTE                 4
typedef int *vm_region_info_t;
#define VM_REGION_EXTENDED_INFO         13
typedef struct {
	vm_prot_t       protection;
	unsigned int    user_tag, pages_resident, pages_shared_now_private, pages_swapped_out, pages_dirtied, ref_count;
	unsigned short  shadow_depth;
	unsigned char   external_pager, share_mode;
	unsigned int    pages_reusable;
} vm_region_extended_info_data_t;
#define VM_REGION_EXTENDED_INFO_COUNT   ((mach_msg_type_number_t)(sizeof(vm_region_extended_info_data_t) / sizeof(int)))
#define KERN_INVALID_ADDRESS            1

typedef uint64_t pmap_paddr_t;
struct fake_vm_map {
	void *pmap;
};
typedef struct fake_vm_map *vm_map_t;

vm_map_t current_map(void);
kern_return_t mach_vm_region(vm_map_t map, mach_vm_address_t *address, mach_vm_size_t *size, int flavor,
    vm_region_info_t info, mach_msg_type_number_t *count, mach_port_t *object_name);
pmap_paddr_t pmap_find_pa(void *pmap, uint64_t va);
unsigned int ml_phys_read_word(vm_offset_t paddr);
vm_offset_t phystokv(pmap_paddr_t pa);
void CleanPoU_DcacheRegion(vm_offset_t va, size_t length);
void InvalidatePoU_IcacheRegion(vm_offset_t va, size_t length);
