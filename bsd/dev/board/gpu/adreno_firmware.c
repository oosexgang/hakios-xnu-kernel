/*
 * The GPU's firmware files, and TrustZone, which checks the one that matters: the "zap shader", the signed image without which the 3D core
 * stays locked in secure mode. Steps 11, 12 and 19.
 */
#include "adreno.h"

/* ---- step 11: TrustZone -------------------------------------------------------------------------------- */

/*
 * The 3D core comes out of reset in "secure" mode, and on a phone only TrustZone lets it out: it
 * does when handed the vendor's signed zap shader to authenticate (a6xx_gpu.c: a6xx_hw_init;
 * qcom_scm.c: qcom_scm_pas_*; the GPU is image 13). Whether it will do that for this kernel
 * decides whether there can be a GPU at all. Questions that pass no memory show whether it
 * listens: the one Linux asks before anything else (is the call "is this call available"
 * available), whether the calls that authenticate an image are, and which images it says it
 * "supports". The last is asked of the GPU's and, for comparison, of images this phone is known
 * to start that way (dt: qcom,pas-id of the audio, modem and video firmware): no GPU driver asks
 * it, Linux's or the vendor's, so what the answer for the GPU means is not known beforehand.
 * A call is an SMC, which the hypervisor passes on; convention: qcom_scm-smc.c.
 */
#define PAS_GPU                 13

/* One call. What TrustZone returns: 0 or an error of its own, and a word of answer. */
static int32_t
scm(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third,
    uint64_t *answer)
{
	int result;

	step_say("about to ask TrustZone %s: smc %#llx, arguments %#llx, %#llx, %#llx\n", what, function, first, second, third);
	step_did("asked TrustZone %#llx(%#llx, %#llx)", function, first, second);
	hold(true);
	result = darwin_scm_call(function, arguments, first, second, third, answer);
	if (result == SCM_GAVE_UP) {
		step_say("TrustZone keeps saying the call was interrupted\n");
		return -1;
	}
	step_say("TrustZone returns %d, answer %#llx\n", result, *answer);
	return result;
}

bool
adreno_step_trustzone(void)
{
	static const struct {
		const char *name;
		uint32_t id;
	} images[] = { { "audio", 1 }, { "modem", 4 }, { "video", 9 }, { "GPU zap shader", PAS_GPU } };
	uint64_t answer = 0, how = SCM_FAST | SCM_64 | SCM_SIP;
	uint32_t fast[4] = { 0 }, slow[4] = { 0 };

	announce("ask TrustZone what Linux asks it first: is the call \"is this call available\" available");
	if (scm("whether it can be asked", how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE, SCM_SIP | SCM_IS_CALL_AVAILABLE, 0,
	    0, &answer) != 0 || answer != 1) {
		how = SCM_FAST | SCM_SIP;       /* the same with 32-bit arguments, Linux's second try */
		if (scm("the same, the 32-bit way", how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE, SCM_SIP | SCM_IS_CALL_AVAILABLE,
		    0, 0, &answer) != 0 || answer != 1) {
			step_say("TrustZone does not answer the way it answers Linux\n");
			return false;
		}
	}

	announce("ask TrustZone whether it has the calls that authenticate a firmware image");
	scm("for the call that takes an image's signature", how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE,
	    SCM_SIP | SCM_PAS_INIT_IMAGE, 0, 0, &answer);
	scm("for the call that authenticates and starts an image", how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE,
	    SCM_SIP | SCM_PAS_AUTH_AND_RESET, 0, 0, &answer);

	announce("ask TrustZone which images it \"supports\": three this phone starts through it, and the GPU's; each asked "
	    "both ways, at once and (as Linux does) as a call that may be preempted");
	for (unsigned i = 0; i < 4; i++) {
		answer = 0;
		fast[i] = scm(images[i].name, how | SCM_PAS_IS_SUPPORTED, SCM_ONE_VALUE, images[i].id, 0, 0, &answer) == 0 && answer;
		answer = 0;
		slow[i] = scm(images[i].name, (how & ~SCM_FAST) | SCM_PAS_IS_SUPPORTED, SCM_ONE_VALUE, images[i].id, 0,
		    0, &answer) == 0 && answer;
	}
	step_say("\"supported\", asked at once / as Linux asks: audio %u/%u, modem %u/%u, video %u/%u, GPU %u/%u\n", fast[0],
	    slow[0], fast[1], slow[1], fast[2], slow[2], fast[3], slow[3]);
	step_say("%s\n", fast[3] || slow[3] ? "TrustZone lists the GPU's zap shader" :
	    fast[0] || slow[0] || fast[1] || slow[1] || fast[2] || slow[2] ?
	    "TrustZone lists others but not the GPU's: step 12 will show whether that matters" :
	    "TrustZone lists none, not even those the phone starts: this question tells nothing here");
	return true;
}

/* ---- step 12: the zap shader's signature ----------------------------------------------------------------- */

/*
 * A file of the phone's own firmware: what the loader read from the phone's partitions, unless the small image that
 * travels with the kernel has one of that name in its fw/. That one is found in the memory of the RAM disk itself: at
 * this point of the start the image is the root if there is no system image, and not mounted at all if there is one
 * (it is /dev/md1 then; see stage0.c).
 */
const uint8_t *
adreno_image_file(const char *directory, const char *name, uint64_t *size)
{
	int disk = -1;
	const uint8_t *data = darwin_image_file(directory, name, size, &disk);  /* (bsd/dev/board/storage/image.c) */

	if (data == NULL) {
		step_say("no %s/%s: the loader found no %s on the phone's partitions, and the small image has none\n", directory, name,
		    name);
		return NULL;
	}
	if (disk < 0) {
		step_say("%s: %llu bytes, from the phone's partitions\n", name, *size);
	} else {
		step_say("%s/%s: %llu bytes in the image of /dev/md%d\n", directory, name, *size, disk);
	}
	return data;
}

/* Whether such a file is there at all: without a word. */
bool
adreno_image_is_there(const char *directory, const char *name)
{
	uint64_t size;
	int disk = -1;

	return darwin_image_file(directory, name, &size, &disk) != NULL;
}

/*
 * The first of the three calls with which Linux has a zap shader loaded (mdt_loader.c:
 * qcom_mdt_pas_init, qcom_scm.c: qcom_scm_pas_init_image): TrustZone is given the image's header --
 * the ELF header and the block of hashes and certificates, which is all of the file a660_zap.mdt
 * -- and checks the signature. Nothing of the GPU is involved, so it can be asked now. The other
 * two (where the image will be, and "authenticate and start") need the 3D core powered.
 *
 * The header goes in memory of ours, page-aligned and in one piece. Qualcomm's note at that
 * call says that for these calls the hypervisor itself arranges TrustZone's access to the memory
 * ("creates SHM bridges on behalf of Linux"), and that TrustZone protects the memory while it
 * works: so it is not touched again here, and never freed.
 */
/* The zap shader's header in a page of ours, as TrustZone wants it; where that page is in physical memory. */
static bool
zap_header(uint64_t *phys)
{
	const uint8_t *header;
	vm_offset_t page = 0;
	uint64_t size = 0;
	uint32_t segments, hashes;

	header = adreno_image_file(adreno_profile ? adreno_profile->firmware_directory : "fw", "a660_zap.mdt", &size);
	if (header == NULL) {
		return false;
	}
	/* a 32-bit ELF: the count of segments at 44, the table of them at 52, 32 bytes each, the file size of one at +16 */
	if (size < 52 + 2 * 32 || size > PAGE_SIZE) {
		step_say("that is not such a header (%llu bytes)\n", size);
		return false;
	}
	segments = header[44] | header[45] << 8;
	if (memcmp(header, "\177ELF\1", 5) != 0 || segments < 2) {
		step_say("that is not such a header (%02x %02x %02x %02x, %u segments)\n", header[0], header[1], header[2],
		    header[3], segments);
		return false;
	}
	memcpy(&hashes, header + 52 + 32 + 16, sizeof(hashes));
	step_say("an ELF header of %u segments, %u bytes with its table, then %llu bytes; by the table, %u of hashes\n", segments,
	    52 + 32 * segments, size - (52 + 32 * segments), hashes);
	if (52 + 32 * segments + (uint64_t)hashes != size) {
		step_say("the file is not the header followed by the hashes alone: not what TrustZone takes\n");
		return false;
	}
	if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		step_say("no memory\n");
		return false;
	}
	memcpy((void *)page, header, size);
	adreno_to_memory(page, PAGE_SIZE);             /* TrustZone reads memory, not this processor's cache */
	*phys = kvtophys(page);
	return true;
}

bool
adreno_step_zap_signature(void)
{
	uint64_t header = 0, answer = ~0ull;
	int32_t result;

	announce("find the zap shader's header, fw/a660_zap.mdt, in the small image that came with the kernel");
	if (!zap_header(&header)) {
		return false;
	}
	announce("hand the header to TrustZone to check its signature (image 13); a call that may be preempted, as Linux's is");
	result = scm("to take the zap shader's signature", SCM_64 | SCM_SIP | SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, PAS_GPU,
	    header, 0, &answer);
	if (result == 0 && answer == 0) {
		step_say("TRUSTZONE ACCEPTS THE ZAP SHADER'S SIGNATURE FROM THIS KERNEL\n");
		return true;
	}
	step_say("TrustZone does not take it: the call returns %d, its answer is %#llx\n", result, answer);
	return false;
}

/* ---- step 19: the zap shader, loaded -------------------------------------------------------------------- */

/*
 * The rest of what Linux does with the zap shader (mdt_loader.c: qcom_mdt_pas_init,
 * qcom_mdt_load; adreno_gpu.c: zap_shader_load_mdt): after the header (step 12), TrustZone is
 * told where the image will be -- the two pages the device tree reserves for it
 * (reserved-memory gpu_micro_code, the zap-shader node's memory-region; gpu { } zap-memory) --, the image's
 * one segment (the file a660_zap.b02, relocatable: at the start of that memory) is put there,
 * and TrustZone is asked to authenticate it and run it. The vendor's driver does this before it
 * starts the 3D core's command processor (a6xx_rb_start: a6xx_microcode_load), Linux after;
 * this phone's own order is kept. Once that is done the memory is TrustZone's, and nothing
 * here can see whether it is so; to write there again would be the end of the run. Our kernels
 * come and go without the phone restarting, so a kernel leaves no zap shader behind: when it
 * gives the GPU back it has TrustZone take the shader away again (adreno_block_stop(); the
 * vendor's driver does the same when it is unloaded: kgsl_zap_shader_unload), and the next one
 * loads it as if the phone had just started. A kernel that did not end in order cannot have
 * done that. So the same request is made here first: TrustZone answers it with success whether
 * it had a shader or not, and hands the memory back cleared (it then reads as zeroes). Should
 * it ever refuse, and then refuse the header or the place too, that is taken to mean that it
 * has a zap shader from before and keeps it: it is used as it is, and nothing is written.
 * (Step 21 is what tells whether the 3D core gets out of secure mode with it.) There was a
 * boot-arg adreno_zap=0 for the second and later runs of a started phone; nothing reads it now.
 */
#define ZAP_MEMORY              (adreno_profile->zap_memory)   /* (never 0: darwin_adreno_init()) */
#define ZAP_MEMORY_SIZE         0x2000u

/* TrustZone is to give the zap shader up, and its memory with it. */
bool
adreno_zap_unload(void)
{
	uint64_t answer = ~0ull;

	return scm("to give up the zap shader", SCM_64 | SCM_SIP | SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, PAS_GPU, 0, 0, &answer) == 0 &&
	       answer == 0;
}

bool
adreno_step_zap_load(void)
{
	const uint8_t *segment;
	volatile uint8_t *memory;
	uint64_t size = 0, header = 0, answer = ~0ull;

	if (!adreno_cx_ready() || !adreno_is.core_on) {
		return false;
	}
	announce("ask TrustZone to give up a zap shader that a kernel before this one may have left");
	step_say("%s\n", adreno_zap_unload() ? "TrustZone has given up what it had (it says so with none, too)" :
	    "TRUSTZONE DOES NOT GIVE IT UP: the next answers tell whether it keeps one");
	segment = adreno_image_file(adreno_profile ? adreno_profile->firmware_directory : "fw", "a660_zap.b02", &size);
	if (segment == NULL || size == 0 || size > 0x1000) {
		return false;
	}
	announce("hand the zap shader's header to TrustZone, tell it where the image goes, put the image there, and ask "
	    "TrustZone to authenticate and run it");
	if (!zap_header(&header)) {
		return false;
	}
	if (scm("to take the zap shader's signature", SCM_64 | SCM_SIP | SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, PAS_GPU,
	    header, 0, &answer) != 0 || answer != 0) {
		step_say("TrustZone does not take the signature (%#llx)\n", answer);
		if (adreno_profile != NULL && adreno_profile->zap_must_authenticate) {
			printf("adreno: %s: authentication not confirmed; GPU startup stops\n", adreno_profile->board);
			return false;
		}
		printf("adreno: using the zap shader presumed to remain from before\n");
		adreno_is.zap_loaded = true;
		return true;
	}
	if (scm("where the image will be", SCM_64 | SCM_SIP | SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, PAS_GPU, ZAP_MEMORY, 0x1000,
	    &answer) != 0 || answer != 0) {
		step_say("TrustZone does not take the place (%#llx)\n", answer);
		if (adreno_profile != NULL && adreno_profile->zap_must_authenticate) {
			printf("adreno: %s: zap memory setup not confirmed; GPU startup stops\n", adreno_profile->board);
			return false;
		}
		printf("adreno: using the zap shader presumed to remain from before\n");
		adreno_is.zap_loaded = true;
		return true;
	}
	/* (the memory is looked at only now: TrustZone has just said that it is not its own) */
	memory = (volatile uint8_t *)ml_io_map_wcomb(ZAP_MEMORY, ZAP_MEMORY_SIZE);
	step_say("the reserved memory begins %02x %02x %02x %02x, the zap shader %02x %02x %02x %02x\n", memory[0], memory[1],
	    memory[2], memory[3], size > 0 ? segment[0] : 0, size > 1 ? segment[1] : 0, size > 2 ? segment[2] : 0,
	    size > 3 ? segment[3] : 0);     /* (a file of fewer than four bytes: not read past) */
	step_say("about to write %llu bytes at %#llx\n", size, ZAP_MEMORY);
	step_did("wrote the zap shader into memory at %#llx", ZAP_MEMORY);
	hold(true);
	for (uint64_t i = 0; i < 0x1000; i++) {
		memory[i] = i < size ? segment[i] : 0;
	}
	darwin_barrier();
	if (scm("to authenticate the zap shader and run it", SCM_64 | SCM_SIP | SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, PAS_GPU, 0,
	    0, &answer) != 0 || answer != 0) {
		step_say("TrustZone does not authenticate the zap shader (%#llx)\n", answer);
		return false;
	}
	step_say("TRUSTZONE HAS AUTHENTICATED AND STARTED THE ZAP SHADER\n");
	adreno_is.zap_loaded = true;
	return true;
}
