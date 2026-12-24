/*
 * Darwin arch/um: the part of Arm's Mali kbase driver's user interface (job manager GPUs, interface 11.x: r32p1 to
 * r38p1 and later) that kbase_drm.c uses -- the ioctls' numbers and structures as the driver's uapi headers have them
 * (include/uapi/gpu/arm/.../mali_kbase_ioctl.h, jm/mali_kbase_jm_ioctl.h, mali_base_common_kernel.h,
 * jm/mali_base_jm_kernel.h). Facts of an ABI, written out here.
 */
#ifndef DARWIN_MALI_KBASE_UAPI_H
#define DARWIN_MALI_KBASE_UAPI_H

#include <stdint.h>
#include <sys/ioctl.h>

#define KBASE_IOCTL_TYPE                0x80
#define KBASE_UK_MAJOR                  11
#define KBASE_UK_MINOR                  35      /* (the driver answers with its own; 11.x the same for what is here) */

struct kbase_ioctl_version_check {
	uint16_t major, minor;
};
struct kbase_ioctl_set_flags {
	uint32_t create_flags;
};
struct kbase_ioctl_job_submit {
	uint64_t addr;
	uint32_t nr_atoms, stride;
};
struct kbase_ioctl_get_gpuprops {
	uint64_t buffer;
	uint32_t size, flags;
};
union kbase_ioctl_mem_alloc {
	struct {
		uint64_t va_pages, commit_pages, extension, flags;
	} in;
	struct {
		uint64_t flags, gpu_va;
	} out;
};
struct kbase_ioctl_mem_free {
	uint64_t gpu_addr;
};
struct kbase_ioctl_mem_exec_init {
	uint64_t va_pages;
};
struct kbase_ioctl_mem_sync {
	uint64_t handle, user_addr, size;
	uint8_t type, padding[7];
};
#define BASE_SYNCSET_OP_MSYNC           1       /* the CPU's writes to memory, for the GPU */
#define BASE_SYNCSET_OP_CSYNC           2       /* the GPU's writes to the CPU: its cached lines dropped */
union kbase_ioctl_mem_import {
	struct {
		uint64_t flags, phandle;        /* phandle: the address of an int, the dma-buf's fd (UMM) */
		uint32_t type, padding;
	} in;
	struct {
		uint64_t flags, gpu_va, va_pages;
	} out;
};
#define BASE_MEM_IMPORT_TYPE_UMM        2       /* a dma-buf */
#define BASE_MEM_IMPORT_TYPE_USER_BUFFER 3      /* the process's own memory: phandle the address of a */
struct base_mem_import_user_buffer {
	uint64_t ptr, length;
};
struct kbase_ioctl_sticky_resource_map {
	uint64_t count, address;                /* address: an array of count GPU addresses */
};

#define KBASE_IOCTL_VERSION_CHECK       _IOWR(KBASE_IOCTL_TYPE, 0, struct kbase_ioctl_version_check)
#define KBASE_IOCTL_SET_FLAGS           _IOW(KBASE_IOCTL_TYPE, 1, struct kbase_ioctl_set_flags)
#define KBASE_IOCTL_JOB_SUBMIT          _IOW(KBASE_IOCTL_TYPE, 2, struct kbase_ioctl_job_submit)
#define KBASE_IOCTL_GET_GPUPROPS        _IOW(KBASE_IOCTL_TYPE, 3, struct kbase_ioctl_get_gpuprops)
#define KBASE_IOCTL_MEM_ALLOC           _IOWR(KBASE_IOCTL_TYPE, 5, union kbase_ioctl_mem_alloc)
#define KBASE_IOCTL_MEM_FREE            _IOW(KBASE_IOCTL_TYPE, 7, struct kbase_ioctl_mem_free)
#define KBASE_IOCTL_MEM_SYNC            _IOW(KBASE_IOCTL_TYPE, 15, struct kbase_ioctl_mem_sync)
#define KBASE_IOCTL_MEM_IMPORT          _IOWR(KBASE_IOCTL_TYPE, 22, union kbase_ioctl_mem_import)
#define KBASE_IOCTL_STICKY_RESOURCE_MAP _IOW(KBASE_IOCTL_TYPE, 29, struct kbase_ioctl_sticky_resource_map)
#define KBASE_IOCTL_STICKY_RESOURCE_UNMAP _IOW(KBASE_IOCTL_TYPE, 30, struct kbase_ioctl_sticky_resource_map)
#define KBASE_IOCTL_MEM_EXEC_INIT       _IOW(KBASE_IOCTL_TYPE, 38, struct kbase_ioctl_mem_exec_init)

/* memory: the allocation's flags; the tracking page, whose mapping makes the context the process's */
#define BASE_MEM_PROT_CPU_RD            (1ULL << 0)
#define BASE_MEM_PROT_CPU_WR            (1ULL << 1)
#define BASE_MEM_PROT_GPU_RD            (1ULL << 2)
#define BASE_MEM_PROT_GPU_WR            (1ULL << 3)
#define BASE_MEM_PROT_GPU_EX            (1ULL << 4)
#define BASE_MEM_GPU_VA_SAME_4GB_PAGE   (1ULL << 6)
#define BASE_MEM_GROW_ON_GPF            (1ULL << 9)
#define BASE_MEM_COHERENT_LOCAL         (1ULL << 11)     /* inner shareable: the GPU's units see each other's writes */
#define BASE_MEM_CACHED_CPU             (1ULL << 12)
#define BASE_MEM_SAME_VA                (1ULL << 13)
#define BASE_MEM_NEED_MMAP              (1ULL << 14)     /* (out) a cookie: mapping it puts the memory at its address */
#define BASE_MEM_MAP_TRACKING_HANDLE    (3UL << 12)
#define BASE_MEM_COOKIE_BASE            (64UL << 12)

/* the GPU's properties: (id << 2 | size) words, each followed by a value of 1, 2, 4 or 8 bytes */
enum {
	KBASE_GPUPROP_PRODUCT_ID = 1,
	KBASE_GPUPROP_LOG2_PROGRAM_COUNTER_SIZE = 8,
	KBASE_GPUPROP_MAX_THREADS = 18,
	KBASE_GPUPROP_RAW_SHADER_PRESENT = 25,
	KBASE_GPUPROP_RAW_TILER_PRESENT = 26,
	KBASE_GPUPROP_RAW_L2_PRESENT = 27,
	KBASE_GPUPROP_RAW_STACK_PRESENT = 28,
	KBASE_GPUPROP_RAW_L2_FEATURES = 29,
	KBASE_GPUPROP_RAW_CORE_FEATURES = 30,
	KBASE_GPUPROP_RAW_MEM_FEATURES = 31,
	KBASE_GPUPROP_RAW_MMU_FEATURES = 32,
	KBASE_GPUPROP_RAW_AS_PRESENT = 33,
	KBASE_GPUPROP_RAW_JS_PRESENT = 34,
	KBASE_GPUPROP_RAW_JS_FEATURES_0 = 35,           /* to _15, 50 */
	KBASE_GPUPROP_RAW_TILER_FEATURES = 51,
	KBASE_GPUPROP_RAW_TEXTURE_FEATURES_0 = 52,      /* _1 53, _2 54 */
	KBASE_GPUPROP_RAW_GPU_ID = 55,
	KBASE_GPUPROP_RAW_THREAD_MAX_THREADS = 56,
	KBASE_GPUPROP_RAW_THREAD_MAX_WORKGROUP_SIZE = 57,
	KBASE_GPUPROP_RAW_THREAD_MAX_BARRIER_SIZE = 58,
	KBASE_GPUPROP_RAW_THREAD_FEATURES = 59,
	KBASE_GPUPROP_RAW_COHERENCY_MODE = 60,
	KBASE_GPUPROP_COHERENCY_NUM_CORE_GROUPS = 62,
	KBASE_GPUPROP_RAW_TEXTURE_FEATURES_3 = 81,
	KBASE_GPUPROP_RAW_THREAD_TLS_ALLOC = 83,
	KBASE_GPUPROP_RAW_GPU_FEATURES = 85,
	KBASE_GPUPROP_COUNT = 96,
};

/* jobs: an atom is a job chain with its requirements and dependencies; its end, an event read from the fd */
struct base_jd_udata {
	uint64_t blob[2];
};
struct base_dependency {
	uint8_t atom_id, dependency_type;
};
struct base_jd_atom_v2 {
	uint64_t jc;
	struct base_jd_udata udata;
	uint64_t extres_list;
	uint16_t nr_extres;
	uint8_t jit_id[2];
	struct base_dependency pre_dep[2];
	uint8_t atom_number, prio, device_nr, jobslot;
	uint32_t core_req;
	uint8_t renderpass_id, padding[7];
};
_Static_assert(sizeof(struct base_jd_atom_v2) == 56, "kbase's atom");
struct base_jd_event_v2 {
	uint32_t event_code;
	uint8_t atom_number, padding[3];
	struct base_jd_udata udata;
};
_Static_assert(sizeof(struct base_jd_event_v2) == 24, "kbase's event");

#define BASE_JD_REQ_FS                  (1u << 0)       /* a fragment job chain: job slot 0 */
#define BASE_JD_REQ_CS                  (1u << 1)       /* vertex and compute jobs: job slot 1 */
#define BASE_JD_REQ_T                   (1u << 2)       /* tiler jobs */
#define BASE_JD_REQ_COHERENT_GROUP      (1u << 6)
#define BASE_JD_REQ_PERMON              (1u << 7)       /* the GPU's cycle counter and timestamps on while it runs */
#define BASE_JD_REQ_EXTERNAL_RESOURCES  (1u << 8)       /* extres_list's objects mapped for the atom's time */
#define BASE_JD_REQ_SOFT_JOB            (1u << 9)       /* a job of kbase's own, on the CPU */
#define BASE_JD_REQ_SOFT_EXT_RES_MAP    (BASE_JD_REQ_SOFT_JOB | 0xb)    /* the objects of the list at jc: sticky */
#define BASE_JD_REQ_SOFT_EXT_RES_UNMAP  (BASE_JD_REQ_SOFT_JOB | 0xc)
#define BASE_JD_REQ_EVENT_ONLY_ON_FAILURE (1u << 12)
struct base_external_resource {
	uint64_t ext_resource;                  /* a GPU address; bit 0: exclusive access */
};
struct base_external_resource_list {
	uint64_t count;
	struct base_external_resource ext_res[1];
};
#define BASE_JD_DEP_TYPE_DATA           1
#define BASE_JD_DEP_TYPE_ORDER          2
#define BASE_JD_EVENT_DONE              1
#define BASE_JD_EVENT_JOB_INVALID       0x4003  /* (kbase's own: a job it could not run, its soft jobs' failure) */
#define BASE_JD_ATOM_COUNT              256

#endif
