/*
 * libhakios-weather.dylib: the state Weather saves written in the order it is read (iOS 27.2, 24B119;
 * etc/inject.conf names Weather and the processes of its bundle that link WeatherCore).
 *
 * Weather saves its state when it leaves the screen (/var/mobile/Library/Weather/com.apple.weather/
 * StateRestoration, TeaFoundation's binary encoding: fields one after the other, no tags) and reads it at
 * the next launch: the last city with its forecast already worked out, so the city's page and its sky
 * (the animated clouds, rain, snow behind it) come at once instead of waiting for the network. In 24B119
 * no saved state was ever read back: the write and the read of six of its pieces disagree on what goes
 * where, and each disagreement fails the whole read ("Failed to read state from disk"). Without the
 * state the page is built before the forecast arrives and keeps its plain background: no sky at all.
 *
 * Each piece's write or read is made to match the other, here, in order:
 *
 *   1. AppConfiguration (WeatherCore): two fields written early, read late -- the write reordered.
 *   2. PreprocessedWeatherData (Weather): five components written as Optionals, read as values --
 *      the read given their Bools.
 *   3. parasolHourly: a dictionary read and never written -- read as the empty one.
 *   4. the wind forecast's day: a byte written before two Strings, read after them -- taken early.
 *   5. the wind forecast's day: its hour chart read and never written -- written.
 *   6. the precipitation forecast's day: a Double read and never written -- written.
 *
 * With all of them a state of 135 KB reads back whole ("Read state data from disk with size 135 kb",
 * "Keep fresh state"), and the sky behind the city's page is drawn within 6 s of a cold launch (24.11;
 * before, the page kept its plain blue background). The first launch after the fix may still find a
 * state written the old way and fail on it once; the one after reads.
 *
 * 1 is WeatherCore's, mended in every process named; 2..6 are Weather's own code (its main program only).
 * Calls the GOT can redirect are redirected there; the rest are branches in Weather's __TEXT and short
 * code in the zeros after its last section (0x100e33f00..0x100e33f54, past __eh_frame), which leaves the
 * process's signature valid (no NOT_CODESIGNED: Weather keeps its app-group container and its cities).
 * Every word is checked against the build's before any is written; on another build nothing is touched.
 *
 * 1, AppConfiguration, in detail:
 *
 * AppConfiguration is one field of the state Weather saves when it leaves the screen
 * (/var/mobile/Library/Weather/com.apple.weather/StateRestoration, TeaFoundation's binary encoding:
 * fields one after the other, no tags). That state is what lets the next launch show the last city and
 * its sky at once. In 24B119 the two halves disagree on where two fields go:
 *
 *   AppConfiguration.write (WeatherCore 0x1cb82c55c): ... widget, highlights, forecastComponent,
 *       languages, a string, [Int64], [Int32]
 *   AppConfiguration.read  (WeatherCore 0x1cb82ce10): ... widget, languages, a string, [Int64], [Int32],
 *       highlights (0x1cb82e06c, an Optional), forecastComponent (0x1cb82e0e8)
 *
 * so the read takes the 57 bytes of highlights and forecastComponent for the languages' count and fails
 * (TeaFoundation.BinaryDecoder.Error.valueOutOfBounds, "Failed to read state from disk"), on every
 * launch: no saved state is ever read back. Leaving the two fields out of the write is not the cure --
 * the read then takes them from the next field of the state and fails there (valueNotSupported in the
 * UV index's category, Weather 0x100879f84).
 *
 * The write is put in the read's order: the same instructions where they are, the branches between them
 * changed (11 words). After the widget the write goes on with the languages; after [Int32] it comes back
 * for highlights and forecastComponent, then returns. Every error check keeps its exit: x21 holds the
 * error at each check, so the checks go to the exit's second instruction (0x1cb82c9c0), past its
 * `mov x21, x19`, and need no `mov x19, x21` of their own -- which is where the room comes from.
 *
 *   0x1cb82c934  cbnz x21, exit+4          (was mov x19, x21: the widget's error)
 *   0x1cb82c938  b    languages (0x974)    (was cbnz x21, exit)
 *   0x1cb82c93c  highlights, as it was:    ldrsw x20 .. bl Optional.write (7 words, unchanged)
 *   0x1cb82c958  cbnz x21, exit+4
 *   0x1cb82c95c  forecastComponent:        ldrsw x8, [x24, #0x8c]; bl OUTLINED_21; bl FCC.write
 *   0x1cb82c968  b    exit+4
 *   0x1cb82c96c  nop, nop
 *   0x1cb82ca38  cbnz x21, exit+4          (was mov x19, x21: [Int32]'s error)
 *   0x1cb82ca3c  b    highlights (0x93c)   (was b exit)
 *
 * x19 is the error the outlined helpers copy into x21 before each call (OUTLINED_FUNCTION_30/21/31:
 * mov x21, x19); it was last set by [Int64]'s check, 0, as each helper needs. Nothing else branches into
 * the words changed (the function's other branches go to the exit, 0x1cb82c9bc, which stays).
 *
 * Every word is checked against the build's before any is written; on another build nothing is touched.
 * A state saved before the fix still fails once (it was written in the old order); the next is read.
 */
#include <dlfcn.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <ptrauth.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void
say(const char *format, ...)
{
	char line[300];
	va_list ap;
	int fd;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		write(fd, line, strlen(line));
		close(fd);
	}
}

/* AppConfiguration.write(to: inout Data) throws, and where its pieces are in 24B119 */
#define WRITE_SYMBOL "$s11WeatherCore16AppConfigurationV5write2toy10Foundation4DataVz_tKF"
#define WRITE_AT 0x1cb82c55cULL
#define EXIT_AT 0x1cb82c9bcULL		/* mov x21, x19; ldp ...; retab */
#define LANGUAGES_AT 0x1cb82c974ULL	/* ldrsw x8, [x24, #0x90] */
#define HIGHLIGHTS_AT 0x1cb82c93cULL	/* ldrsw x20, [x24, #0x88] */
#define HELPER_21_AT 0x1cb649170ULL	/* OUTLINED_FUNCTION_21: add x20, x23, x8; mov x0, x22; mov x21, x19 */
#define FCC_WRITE_AT 0x1cb82cbacULL	/* ForecastComponentConfiguration.write(to:) */

struct word {
	uint64_t at;
	uint32_t was, now;
};

static uint32_t
b_to(uint64_t from, uint64_t to)
{
	return 0x14000000u | ((uint32_t)((int64_t)(to - from) >> 2) & 0x3ffffffu);
}

static uint32_t
bl_to(uint64_t from, uint64_t to)
{
	return 0x94000000u | ((uint32_t)((int64_t)(to - from) >> 2) & 0x3ffffffu);
}

static uint32_t
cbnz_x21_to(uint64_t from, uint64_t to)
{
	return 0xb5000000u | (((uint32_t)((int64_t)(to - from) >> 2) & 0x7ffffu) << 5) | 21u;
}

#define NOP 0xd503201fu
#define MOV_X19_X21 0xaa1503f3u

static int done;

static void
patch(void)
{
	const uint64_t exit4 = EXIT_AT + 4;
	struct word w[] = {
		{ 0x1cb82c934, MOV_X19_X21, cbnz_x21_to(0x1cb82c934, exit4) },
		{ 0x1cb82c938, 0xb5000435, b_to(0x1cb82c938, LANGUAGES_AT) },
		/* highlights, 0x1cb82c93c..0x1cb82c954, stay: checked only */
		{ 0x1cb82c93c, 0xb9808b14, 0xb9808b14 },
		{ 0x1cb82c940, 0x97f88579, 0x97f88579 },
		{ 0x1cb82c944, 0xaa0003e1, 0xaa0003e1 },
		{ 0x1cb82c948, 0x97f8bde2, 0x97f8bde2 },
		{ 0x1cb82c94c, 0x8b1402f4, 0x8b1402f4 },
		{ 0x1cb82c950, 0x97f86a06, 0x97f86a06 },
		{ 0x1cb82c954, 0x9524507f, 0x9524507f },
		{ 0x1cb82c958, MOV_X19_X21, cbnz_x21_to(0x1cb82c958, exit4) },
		{ 0x1cb82c95c, 0xb5000315, 0xb9808f08 },	/* ldrsw x8, [x24, #0x8c] */
		{ 0x1cb82c960, 0xb9808f08, bl_to(0x1cb82c960, HELPER_21_AT) },
		{ 0x1cb82c964, 0x97f87203, bl_to(0x1cb82c964, FCC_WRITE_AT) },
		{ 0x1cb82c968, 0x94000091, b_to(0x1cb82c968, exit4) },
		{ 0x1cb82c96c, MOV_X19_X21, NOP },
		{ 0x1cb82c970, 0xb5000275, NOP },
		/* the languages' first word, where the widget now goes on: checked only */
		{ LANGUAGES_AT, 0xb9809308, 0xb9809308 },
		{ EXIT_AT, 0xaa1303f5, 0xaa1303f5 },		/* mov x21, x19: checked only */
		{ 0x1cb82ca38, MOV_X19_X21, cbnz_x21_to(0x1cb82ca38, exit4) },
		{ 0x1cb82ca3c, b_to(0x1cb82ca3c, EXIT_AT), b_to(0x1cb82ca3c, HIGHLIGHTS_AT) },
	};
	const unsigned n = sizeof(w) / sizeof(w[0]);
	void *sym;
	uint64_t fn, slide;
	vm_address_t page;
	kern_return_t kr;
	unsigned changed = 0;

	sym = dlsym(RTLD_DEFAULT, WRITE_SYMBOL);
	if (sym == NULL) {
		return;		/* not loaded yet */
	}
	done = 1;
	fn = (uint64_t)ptrauth_strip(sym, ptrauth_key_function_pointer);
	slide = fn - WRITE_AT;
	for (unsigned i = 0; i < n; i++) {
		uint32_t have = *(const uint32_t *)(uintptr_t)(w[i].at + slide);
		if (have == w[i].now && w[i].now != w[i].was) {
			say("hakios: weather: AppConfiguration.write already in the read's order\n");
			return;
		}
		if (have != w[i].was) {
			say("hakios: weather: AppConfiguration.write is not 24B119's (%#llx holds %#x, not %#x): left alone\n",
			    (unsigned long long)w[i].at, have, w[i].was);
			return;
		}
	}
	/* one 16K page holds them all (0x1cb82c000..0x1cb830000) */
	page = (vm_address_t)((0x1cb82c934ULL + slide) & ~(uint64_t)(vm_page_size - 1));
	if (((0x1cb82ca3cULL + slide) & ~(uint64_t)(vm_page_size - 1)) != page) {
		say("hakios: weather: the words span two pages here: left alone\n");
		return;
	}
	kr = vm_protect(mach_task_self(), page, vm_page_size, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		say("hakios: weather: the page of AppConfiguration.write cannot be written (%d)\n", kr);
		return;
	}
	for (unsigned i = 0; i < n; i++) {
		if (w[i].now != w[i].was) {
			*(uint32_t *)(uintptr_t)(w[i].at + slide) = w[i].now;
			changed++;
		}
	}
	vm_protect(mach_task_self(), page, vm_page_size, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate((void *)(uintptr_t)(0x1cb82c934ULL + slide), 0x1cb82ca40 - 0x1cb82c934);
	say("hakios: weather: AppConfiguration.write put in the read's order (%u words)\n", changed);
}

/*
 * The second disagreement, in Weather itself (24B119's staged Weather.app): PreprocessedWeatherData, a
 * location's forecast as the saved state keeps it. Its write (Weather 0x100759c6c) writes five of its
 * components as the Optionals they are -- TeaFoundation's Optional.write: a Bool (0: none; 1: the value
 * follows), then the value -- and its read (Weather 0x10075a39c) reads each of them as if it were always
 * there, with no Bool:
 *
 *   field (its type's binary form)                         write                 read
 *   daily       DailyForecast...Model = [DayForecastVM]    Optional.write  0x759cd4   Array.read          0x75a6c8
 *   hourly      HourlyForecast...Model                     Optional.write  0x759e60   HourlyModel.read    0x75a740
 *   parasolHourly ParasolHourlyForecast...Model            Optional.write  0x759edc   its .read           0x75a780
 *   parasolDaily  ParasolDailyForecast...Model = 3 arrays  Optional.write  0x759f1c   3 x Array.read      0x75a840/890/8e0
 *   summary     SummaryComponent...Model                   Optional.write  0x759f5c   its .read           0x75a950
 *
 * (the 0x100 of the addresses left out). What the read does with each value is an Optional's all the same:
 * the daily array is stored where some(model) keeps its buffer and none keeps 0 (0x75b114); hourly and
 * parasolHourly are read into an Optional's buffer that is then marked some (swift_storeEnumTagSinglePayload
 * case 0, 0x75a76c / 0x75a7f8 -- which writes nothing when, as here, the model has extra inhabitants);
 * summary is read into a buffer whose bytes are moved on as they are; the three parasolDaily arrays are
 * kept as they come. So the state fails to read (valueOutOfBounds) as soon as a location's forecast is in
 * it: the first Bool and the bytes after it taken for an array's count, or for a model's first field.
 *
 * The read is given the Bools, each where the write put it, read with the function TeaFoundation's
 * Optional.read reads its Bool with (0x1c9258fa8: Optional.read's call at 0x1c9259778 is checked to name
 * it). On 1 the value is read as before. On 0 the value is none: no array (0) for the daily forecast, no
 * three arrays (0, 0, 0, the Bool read before the first) for parasolDaily, and for the three models their
 * buffer zeroed and then marked none with the model's own metadata (swift_storeEnumTagSinglePayload case 1,
 * which writes the extra inhabitant that means none wherever the type keeps it). The arrays are reached
 * through Weather's GOT slot for Array.read (a trampoline that looks at the return address: every other
 * call of Array.read in Weather goes straight on); the three model reads are direct calls, so each `bl` is
 * pointed at four words written into the zeros after the last section of Weather's __TEXT (0x100e33f00, past
 * __eh_frame's end, 0x100e33728), which jump on to the trampoline here. Every word is checked first.
 */
#define TEA_OPTIONAL_READ_AT 0x1c92596f0ULL		/* Optional.read(from:), TeaFoundation */
#define TEA_BOOL_READ_AT 0x1c9258fa8ULL			/* the Bool it reads first */
#define WEATHER_CAVE 0x100e33f00ULL			/* 16 bytes of zeros, past __eh_frame, in __TEXT */
#define ARRAY_READ_SYMBOL "$sSa13TeaFoundationAA15BinaryDecodableRzAA0C9EncodableRzlE4read4fromSayxG0B04DataVz_tKFZ"
#define OPTIONAL_READ_SYMBOL "$sSq13TeaFoundationAA15BinaryDecodableRzAA0C9EncodableRzlE4read4fromxSg0B04DataVz_tKFZ"

/* the Array.read calls, by return address: daily, then parasolDaily's three */
static const uint64_t array_sites[4] = { 0x10075a6ccULL, 0x10075a844ULL, 0x10075a894ULL, 0x10075a8e4ULL };
/* the direct calls: hourly, parasolHourly, summary -- the call, the model's read, its metadata accessor */
static const struct { uint64_t call, read, metadata; uint32_t was; } model_sites[3] = {
	{ 0x10075a740ULL, 0x100871118ULL, 0x100043e6cULL, 0x94045a76u },
	{ 0x10075a780ULL, 0x10075b290ULL, 0x100034528ULL, 0x940002c4u },
	{ 0x10075a950ULL, 0x10075b6c8ULL, 0x10021b008ULL, 0x9400035eu },
};

uint64_t hk_weather_array_sites[4];	/* slid return addresses */
uint64_t hk_weather_model_sites[3];	/* slid return addresses of the direct calls */
uint64_t hk_weather_model_reads[3];	/* slid model reads */
uint64_t hk_weather_model_metadata[3];	/* slid metadata accessors */
uint64_t hk_weather_bool_read;		/* TeaFoundation's Bool read */
uint64_t hk_weather_array_read;		/* Array.read, where Weather's GOT pointed */
uint64_t hk_weather_parasol_daily_none;	/* parasolDaily's Bool was 0: its three arrays are none */

/* a model that is none: its buffer zeroed, then marked none by the runtime with the model's metadata */
void
hk_weather_model_none(void *buffer, uint64_t which)
{
	void *(*accessor)(uint64_t) = (void *(*)(uint64_t))hk_weather_model_metadata[which];
	void (*store)(void *, unsigned, unsigned, const void *) =
	    (void (*)(void *, unsigned, unsigned, const void *))dlsym(RTLD_DEFAULT, "swift_storeEnumTagSinglePayload");
	const uint64_t *metadata = accessor(0);
	const uint8_t *witnesses = (const uint8_t *)ptrauth_strip((void *)metadata[-1], ptrauth_key_process_independent_data);
	uint64_t size = *(const uint64_t *)(witnesses + 0x40);		/* ValueWitnessTable.size, after 8 functions */

	memset(buffer, 0, size);
	if (store != NULL) {
		store(buffer, 1, 1, metadata);
	}
}

/*
 * Array.read's arguments are x0 (the Data, inout), x1..x3 (the element's metadata and witness tables) and
 * the error x21 (0 on entry); it returns the array in x0. A model's read takes x0 and x8 (where the model
 * goes) and x21. The Bool read takes x0 and x21 and returns the Bool in w0; it keeps x19..x28, as every
 * Swift function does, and so do the C function and the runtime's.
 */
__asm__(".globl _hk_weather_array_read_tramp\n.p2align 2\n_hk_weather_array_read_tramp:\n"
	"adrp x16, _hk_weather_array_sites@PAGE\n add x16, x16, _hk_weather_array_sites@PAGEOFF\n mov x17, #0\n"
	"0:\n cmp x17, #4\n b.eq 9f\n ldr x9, [x16, x17, lsl #3]\n cmp x30, x9\n b.eq 1f\n add x17, x17, #1\n b 0b\n"
	"1:\n cmp x17, #2\n b.lo 2f\n"
	/* parasolDaily's second and third arrays: none if the first was (the third forgets it) */
	" adrp x16, _hk_weather_parasol_daily_none@PAGE\n add x16, x16, _hk_weather_parasol_daily_none@PAGEOFF\n ldr x9, [x16]\n"
	" cmp x17, #3\n b.ne 3f\n str xzr, [x16]\n"
	"3:\n cbz x9, 9f\n mov x0, #0\n ret\n"
	/* daily, and parasolDaily's first array: the Bool first */
	"2:\n stp x29, x30, [sp, #-0x40]!\n mov x29, sp\n stp x0, x1, [sp, #16]\n stp x2, x3, [sp, #32]\n str x17, [sp, #48]\n"
	" adrp x16, _hk_weather_bool_read@PAGE\n ldr x16, [x16, _hk_weather_bool_read@PAGEOFF]\n blr x16\n"
	" cbnz x21, 5f\n ldr x17, [sp, #48]\n cbz x17, 4f\n"
	" adrp x16, _hk_weather_parasol_daily_none@PAGE\n add x16, x16, _hk_weather_parasol_daily_none@PAGEOFF\n"
	" and x9, x0, #1\n eor x9, x9, #1\n str x9, [x16]\n"
	"4:\n tbz w0, #0, 6f\n ldp x0, x1, [sp, #16]\n ldp x2, x3, [sp, #32]\n ldp x29, x30, [sp], #0x40\n b 9f\n"
	"6:\n mov x0, #0\n"
	"5:\n ldp x29, x30, [sp], #0x40\n ret\n"
	"9:\n adrp x16, _hk_weather_array_read@PAGE\n ldr x16, [x16, _hk_weather_array_read@PAGEOFF]\n br x16\n");
extern void hk_weather_array_read_tramp(void);

__asm__(".globl _hk_weather_model_tramp\n.p2align 2\n_hk_weather_model_tramp:\n"
	"adrp x16, _hk_weather_model_sites@PAGE\n add x16, x16, _hk_weather_model_sites@PAGEOFF\n mov x17, #0\n"
	"0:\n cmp x17, #3\n b.eq 8f\n ldr x9, [x16, x17, lsl #3]\n cmp x30, x9\n b.eq 1f\n add x17, x17, #1\n b 0b\n"
	"8:\n brk #1\n"
	"1:\n stp x29, x30, [sp, #-0x40]!\n mov x29, sp\n stp x0, x8, [sp, #16]\n str x17, [sp, #32]\n"
	" adrp x16, _hk_weather_bool_read@PAGE\n ldr x16, [x16, _hk_weather_bool_read@PAGEOFF]\n blr x16\n"
	" cbnz x21, 5f\n tbz w0, #0, 6f\n"
	" ldp x0, x8, [sp, #16]\n ldr x17, [sp, #32]\n ldp x29, x30, [sp], #0x40\n"
	" adrp x16, _hk_weather_model_reads@PAGE\n add x16, x16, _hk_weather_model_reads@PAGEOFF\n ldr x16, [x16, x17, lsl #3]\n br x16\n"
	"6:\n ldr x0, [sp, #24]\n ldr x1, [sp, #32]\n bl _hk_weather_model_none\n mov x21, #0\n"
	"5:\n ldp x29, x30, [sp], #0x40\n ret\n");
extern void hk_weather_model_tramp(void);

/*
 * The third, inside parasolHourly (ParasolHourlyForecastComponentPreprocessedDataModel): its write (Weather
 * 0x10075d214) writes two Modes and a Description; its read (0x10075b290) reads a Mode, then a dictionary,
 * [HourlyIncrementalDisplaySetting: ...] (0x10075b46c, TeaFoundation's Dictionary.read), then a Mode and
 * the Description. That dictionary is never written -- no call of Dictionary.write is anywhere in the
 * write -- so there is nothing in the state to read it from: the read takes the second Mode's bytes for
 * it. The read is given what was saved, which is no dictionary: at that call Dictionary.read is not made
 * and the empty dictionary is the answer (Swift's own [:], the runtime's empty-dictionary singleton, which
 * no retain or release changes), through Weather's GOT slot for Dictionary.read as for Array.read.
 */
#define DICTIONARY_READ_SYMBOL "$sSD13TeaFoundationAA15BinaryDecodableRzAA0C9EncodableRzAaBR_AaCR_rlE4read4fromSDyxq_G0B04DataVz_tKFZ"
uint64_t hk_weather_dictionary_site;	/* the return address of the call at 0x10075b46c, slid */
uint64_t hk_weather_dictionary_read;	/* Dictionary.read */
uint64_t hk_weather_empty_dictionary;	/* the runtime's empty dictionary */

__asm__(".globl _hk_weather_dictionary_read_tramp\n.p2align 2\n_hk_weather_dictionary_read_tramp:\n"
	"adrp x16, _hk_weather_dictionary_site@PAGE\n ldr x16, [x16, _hk_weather_dictionary_site@PAGEOFF]\n"
	"cmp x30, x16\n b.ne 1f\n"
	"adrp x16, _hk_weather_empty_dictionary@PAGE\n ldr x0, [x16, _hk_weather_empty_dictionary@PAGEOFF]\n ret\n"
	"1:\n adrp x16, _hk_weather_dictionary_read@PAGE\n ldr x16, [x16, _hk_weather_dictionary_read@PAGEOFF]\n br x16\n");
extern void hk_weather_dictionary_read_tramp(void);

/*
 * The fourth, in each element of parasolDaily's wind forecast (WindDayForecastViewModel): a one-byte field
 * in two places. Its write (Weather 0x1007600dc) puts it after the three measurements and an Optional
 * (FixedSize.write at 0x1007601a4), before two Strings, an Optional and two more Strings; its read
 * (0x100760228) reads the two Strings first (the first at 0x1007606f4), then the Optional, and only then
 * the byte (FixedSize.read at 0x1007607e4, through 0x10003c7ac, into a byte at fp-0x69), then the last two
 * Strings. The byte is read where the write put it and handed to the read where it asks for it: before
 * that first String it is taken from the Data -- its value as Data's own subscript gives it, the Data
 * then moved on by one byte with the one-byte read the Optionals use -- and at that FixedSize.read nothing
 * is read and the byte is what is answered. Both through Weather's GOT (String.read, FixedSize.read), at
 * those calls only.
 */
#define STRING_READ_SYMBOL "$sSS13TeaFoundationE4read4fromSS0B04DataVz_tKFZ"
#define FIXED_READ_SYMBOL "$s13TeaFoundation26FixedSizeTypeBinaryCodablePAAE4read4fromx0B04DataVz_tKFZ"
uint64_t hk_weather_string_site;	/* the return address of the String read at 0x1007606f4, slid */
uint64_t hk_weather_string_read;	/* String.read */
uint64_t hk_weather_fixed_site;		/* the return address of the byte's read at 0x1007607e4, slid */
uint64_t hk_weather_fixed_read;		/* FixedSize.read */
uint64_t hk_weather_wind_byte;		/* the byte taken, and whether one is waiting (bit 8) */
static long (*data_start_index)(uint64_t, uint64_t);
static uint8_t (*data_subscript)(long, uint64_t, uint64_t);

/* the byte at the Data's start, and the Data moved on by one (the Bool read keeps x21 as it finds it) */
void
hk_weather_wind_take(uint64_t *data)
{
	uint64_t (*one)(uint64_t *) = (uint64_t (*)(uint64_t *))hk_weather_bool_read;
	uint8_t byte = data_subscript(data_start_index(data[0], data[1]), data[0], data[1]);

	one(data);
	hk_weather_wind_byte = 0x100u | byte;
}

__asm__(".globl _hk_weather_string_read_tramp\n.p2align 2\n_hk_weather_string_read_tramp:\n"
	"adrp x16, _hk_weather_string_site@PAGE\n ldr x16, [x16, _hk_weather_string_site@PAGEOFF]\n"
	"cmp x30, x16\n b.ne 1f\n"
	"stp x29, x30, [sp, #-0x20]!\n mov x29, sp\n str x0, [sp, #16]\n bl _hk_weather_wind_take\n"
	"ldr x0, [sp, #16]\n ldp x29, x30, [sp], #0x20\n"
	"1:\n adrp x16, _hk_weather_string_read@PAGE\n ldr x16, [x16, _hk_weather_string_read@PAGEOFF]\n br x16\n");
extern void hk_weather_string_read_tramp(void);

/* FixedSize.read: x8 the value's place, x0 the Data, x1/x2 the type and its witness table, x21 the error */
__asm__(".globl _hk_weather_fixed_read_tramp\n.p2align 2\n_hk_weather_fixed_read_tramp:\n"
	"adrp x16, _hk_weather_fixed_site@PAGE\n ldr x16, [x16, _hk_weather_fixed_site@PAGEOFF]\n"
	"cmp x30, x16\n b.ne 1f\n"
	"adrp x16, _hk_weather_wind_byte@PAGE\n add x16, x16, _hk_weather_wind_byte@PAGEOFF\n ldr x17, [x16]\n"
	"tbz x17, #8, 1f\n strb w17, [x8]\n str xzr, [x16]\n ret\n"
	"1:\n adrp x16, _hk_weather_fixed_read@PAGE\n ldr x16, [x16, _hk_weather_fixed_read@PAGEOFF]\n br x16\n");
extern void hk_weather_fixed_read_tramp(void);

/*
 * The fifth, at the end of the same wind element: its read ends with the hour chart (0x100760838,
 * WindDayForecastHourChartViewModel.read into the last field, the one at metadata+0x44), its write ends
 * with the String before it (0x100760208, the field at metadata+0x40) and never writes the chart -- the
 * chart's write (0x100761ee4) is reached only through its protocol witness. The value is in the struct
 * all the same, so the write is made to write it where the read reads it: the instruction after that last
 * String (0x10076020c, mov x19, x21) becomes a call of four words in __TEXT's zeros (0x100e33f10), which
 * jump on to the trampoline below: it does what the instruction did and, if nothing failed, writes the
 * chart with its own write -- the Data in x22, the struct in x23 and its metadata in x24, as all through
 * that write -- and leaves its error where the write's exit takes it from (x19).
 */
#define WEATHER_CAVE_2 0x100e33f10ULL			/* the next 16 bytes of zeros */
#define WIND_WRITE_LAST 0x10076020cULL			/* mov x19, x21, after the last String's write */
#define HOUR_CHART_WRITE 0x100761ee4ULL			/* WindDayForecastHourChartViewModel.write */
uint64_t hk_weather_hour_chart_write;

__asm__(".globl _hk_weather_hour_chart_tramp\n.p2align 2\n_hk_weather_hour_chart_tramp:\n"
	"mov x19, x21\n cbnz x21, 1f\n"
	"stp x29, x30, [sp, #-0x20]!\n mov x29, sp\n str x20, [sp, #16]\n"
	"mov x0, x22\n ldrsw x16, [x24, #0x44]\n add x20, x23, x16\n"
	"adrp x16, _hk_weather_hour_chart_write@PAGE\n ldr x16, [x16, _hk_weather_hour_chart_write@PAGEOFF]\n blr x16\n"
	"mov x19, x21\n ldr x20, [sp, #16]\n ldp x29, x30, [sp], #0x20\n"
	"1:\n ret\n");
extern void hk_weather_hour_chart_tramp(void);

static int weather_done;

/* Weather's GOT slots that hold `target`, made to hold the trampoline: how many there were */
static unsigned
rebind(const struct mach_header_64 *mh, uint64_t slide, uint64_t target, void (*trampoline)(void))
{
	const struct load_command *lc = (const struct load_command *)(mh + 1);
	unsigned slots = 0;

	for (uint32_t c = 0; c < mh->ncmds; c++, lc = (const struct load_command *)((const char *)lc + lc->cmdsize)) {
		const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
		const struct section_64 *sec = (const struct section_64 *)(seg + 1);

		if (lc->cmd != LC_SEGMENT_64) {
			continue;
		}
		for (uint32_t s = 0; s < seg->nsects; s++, sec++) {
			uint64_t *slot = (uint64_t *)(uintptr_t)(sec->addr + slide);

			if (strncmp(sec->sectname, "__auth_got", 16) != 0) {
				continue;
			}
			for (uint64_t j = 0; j < sec->size / 8; j++) {
				vm_address_t page;
				void *t;

				if ((uint64_t)ptrauth_strip((void *)slot[j], ptrauth_key_asia) != target) {
					continue;
				}
				page = (vm_address_t)&slot[j] & ~(vm_address_t)(vm_page_size - 1);
				if (vm_protect(mach_task_self(), page, vm_page_size, 0, VM_PROT_READ | VM_PROT_WRITE) != KERN_SUCCESS) {
					continue;
				}
				t = ptrauth_strip((void *)trampoline, ptrauth_key_function_pointer);
				slot[j] = (uint64_t)ptrauth_sign_unauthenticated(t, ptrauth_key_asia, &slot[j]);
				vm_protect(mach_task_self(), page, vm_page_size, 0, VM_PROT_READ);
				slots++;
			}
		}
	}
	return slots;
}

/* the words of Weather's text at these places, made writable and written, as AppConfiguration's are */
static bool
write_text(uint64_t at, const uint32_t *words, unsigned n)
{
	vm_address_t page = (vm_address_t)(at & ~(uint64_t)(vm_page_size - 1));
	vm_size_t len = (vm_size_t)(((at + 4 * n + vm_page_size - 1) & ~(uint64_t)(vm_page_size - 1)) - page);

	if (vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		return false;
	}
	memcpy((void *)(uintptr_t)at, words, 4 * n);
	vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate((void *)(uintptr_t)at, 4 * n);
	return true;
}

static void
patch_preprocessed(const struct mach_header_64 *mh, uint64_t slide)
{
	void *array_read = dlsym(RTLD_DEFAULT, ARRAY_READ_SYMBOL), *optional_read = dlsym(RTLD_DEFAULT, OPTIONAL_READ_SYMBOL);
	const uint64_t cave = WEATHER_CAVE + slide;
	uint64_t tea, slots = 0;

	weather_done = 1;
	if (array_read == NULL || optional_read == NULL) {
		say("hakios: weather: TeaFoundation's Array.read or Optional.read not found: the forecasts left alone\n");
		return;
	}
	tea = (uint64_t)ptrauth_strip(optional_read, ptrauth_key_function_pointer) - TEA_OPTIONAL_READ_AT;
	/* everything this relies on, before anything is written */
	if (*(const uint32_t *)(uintptr_t)(0x1c9259778ULL + tea) != bl_to(0x1c9259778ULL, TEA_BOOL_READ_AT) ||
	    *(const uint32_t *)(uintptr_t)(0x10075a6c8ULL + slide) != 0x94118aedu ||	/* bl Array.read (daily) */
	    *(const uint32_t *)(uintptr_t)(0x10075a840ULL + slide) != 0x94002fe3u ||	/* bl the parasolDaily array reads */
	    *(const uint32_t *)(uintptr_t)(0x10075a890ULL + slide) != 0x94002fcfu ||
	    *(const uint32_t *)(uintptr_t)(0x10075a8e0ULL + slide) != 0x94002fbbu ||
	    *(const uint32_t *)(uintptr_t)(0x1007667ecULL + slide) != 0x14115aa4u) {	/* ... which go on to Array.read */
		say("hakios: weather: not 24B119's Weather or TeaFoundation: the forecasts left alone\n");
		return;
	}
	for (unsigned i = 0; i < 3; i++) {
		if (*(const uint32_t *)(uintptr_t)(model_sites[i].call + slide) != model_sites[i].was ||
		    model_sites[i].was != bl_to(model_sites[i].call, model_sites[i].read)) {
			say("hakios: weather: %#llx is not 24B119's call: the forecasts left alone\n", (unsigned long long)model_sites[i].call);
			return;
		}
	}
	for (unsigned i = 0; i < 4; i++) {
		if (*(const uint32_t *)(uintptr_t)(cave + 4 * i) != 0) {
			say("hakios: weather: no zeros at %#llx: the forecasts left alone\n", (unsigned long long)WEATHER_CAVE);
			return;
		}
	}
	for (unsigned i = 0; i < 4; i++) {
		hk_weather_array_sites[i] = array_sites[i] + slide;
	}
	for (unsigned i = 0; i < 3; i++) {
		hk_weather_model_sites[i] = model_sites[i].call + 4 + slide;
		hk_weather_model_reads[i] = model_sites[i].read + slide;
		hk_weather_model_metadata[i] = model_sites[i].metadata + slide;
	}
	hk_weather_bool_read = TEA_BOOL_READ_AT + tea;
	hk_weather_array_read = (uint64_t)ptrauth_strip(array_read, ptrauth_key_function_pointer);
	/* the array reads: Weather's GOT slot for Array.read */
	slots = rebind(mh, slide, hk_weather_array_read, hk_weather_array_read_tramp);
	/* the model reads: four words in the zeros (ldr x16, #8; br x16; the trampoline's address), and the calls to them */
	{
		uint64_t to = (uint64_t)ptrauth_strip((void *)hk_weather_model_tramp, ptrauth_key_function_pointer);
		uint32_t cave_words[4] = { 0x58000050u, 0xd61f0200u, (uint32_t)to, (uint32_t)(to >> 32) };
		bool ok = slots == 1 && write_text(cave, cave_words, 4);

		for (unsigned i = 0; ok && i < 3; i++) {
			uint32_t call = bl_to(model_sites[i].call, WEATHER_CAVE);

			ok = write_text(model_sites[i].call + slide, &call, 1);
		}
		say("hakios: weather: PreprocessedWeatherData's five forecasts read as the Optionals they are written as (%s)\n",
		    ok ? "the arrays through Weather's GOT, the three models through 0x100e33f00" : "NOT ALL: the words could not be written");
	}
	{
		void *dictionary_read = dlsym(RTLD_DEFAULT, DICTIONARY_READ_SYMBOL);
		void *empty = dlsym(RTLD_DEFAULT, "_swiftEmptyDictionarySingleton");
		unsigned n = 0;

		if (dictionary_read != NULL && empty != NULL && *(const uint32_t *)(uintptr_t)(0x10075b46cULL + slide) == 0x941185f0u) {
			hk_weather_dictionary_site = 0x10075b470ULL + slide;
			hk_weather_empty_dictionary = (uint64_t)empty;
			hk_weather_dictionary_read = (uint64_t)ptrauth_strip(dictionary_read, ptrauth_key_function_pointer);
			n = rebind(mh, slide, hk_weather_dictionary_read, hk_weather_dictionary_read_tramp);
		}
		say("hakios: weather: parasolHourly's dictionary, never written, read as the empty one (%u GOT slot%s)\n", n, n == 1 ? "" : "s");
	}
	{
		void *string_read = dlsym(RTLD_DEFAULT, STRING_READ_SYMBOL), *fixed_read = dlsym(RTLD_DEFAULT, FIXED_READ_SYMBOL);
		unsigned n = 0, m = 0;

		data_start_index = (long (*)(uint64_t, uint64_t))dlsym(RTLD_DEFAULT, "$s10Foundation4DataV10startIndexSivg");
		data_subscript = (uint8_t (*)(long, uint64_t, uint64_t))dlsym(RTLD_DEFAULT, "$s10Foundation4DataVys5UInt8VSicig");
		/* the write's byte (FixedSize.write at 0x1007601a4), the read's String there and its byte's read, through 0x10003c7ac */
		if (string_read != NULL && fixed_read != NULL && data_start_index != NULL && data_subscript != NULL &&
		    *(const uint32_t *)(uintptr_t)(0x1007601a4ULL + slide) == 0x941148a2u &&
		    *(const uint32_t *)(uintptr_t)(0x1007606f4ULL + slide) == 0x9411720au &&
		    *(const uint32_t *)(uintptr_t)(0x1007607e4ULL + slide) == bl_to(0x1007607e4ULL, 0x10003c7acULL) &&
		    *(const uint32_t *)(uintptr_t)(0x10003c7c0ULL + slide) == 0x142dd717u) {
			hk_weather_string_site = 0x1007606f8ULL + slide;
			hk_weather_string_read = (uint64_t)ptrauth_strip(string_read, ptrauth_key_function_pointer);
			hk_weather_fixed_site = 0x1007607e8ULL + slide;
			hk_weather_fixed_read = (uint64_t)ptrauth_strip(fixed_read, ptrauth_key_function_pointer);
			n = rebind(mh, slide, hk_weather_string_read, hk_weather_string_read_tramp);
			m = rebind(mh, slide, hk_weather_fixed_read, hk_weather_fixed_read_tramp);
		}
		say("hakios: weather: the wind forecast's byte read where it was written (%u + %u GOT slots)\n", n, m);
	}
	{
		const uint64_t cave2 = WEATHER_CAVE_2 + slide;
		bool ok = *(const uint32_t *)(uintptr_t)(WIND_WRITE_LAST + slide) == MOV_X19_X21 &&
		    *(const uint32_t *)(uintptr_t)(WIND_WRITE_LAST - 4 + slide) == 0x97e41188u &&	/* bl the last String's write */
		    *(const uint32_t *)(uintptr_t)(WIND_WRITE_LAST - 8 + slide) == 0xb9804308u &&	/* ldrsw x8, [x24, #0x40] */
		    *(const uint32_t *)(uintptr_t)(0x1007609c0ULL + slide) == 0xb98046e8u &&	/* the read's last field: ldrsw x8, [x23, #0x44] */
		    *(const uint32_t *)(uintptr_t)(0x100762044ULL + slide) == bl_to(0x100762044ULL, HOUR_CHART_WRITE);

		for (unsigned i = 0; ok && i < 4; i++) {
			ok = *(const uint32_t *)(uintptr_t)(cave2 + 4 * i) == 0;
		}
		if (ok) {
			uint64_t to = (uint64_t)ptrauth_strip((void *)hk_weather_hour_chart_tramp, ptrauth_key_function_pointer);
			uint32_t cave_words[4] = { 0x58000050u, 0xd61f0200u, (uint32_t)to, (uint32_t)(to >> 32) };
			uint32_t call = bl_to(WIND_WRITE_LAST, WEATHER_CAVE_2);

			hk_weather_hour_chart_write = HOUR_CHART_WRITE + slide;
			ok = write_text(cave2, cave_words, 4) && write_text(WIND_WRITE_LAST + slide, &call, 1);
		}
		say("hakios: weather: the wind forecast's hour chart written where it is read (%s)\n", ok ? "0x100e33f10" : "NOT: the words are not 24B119's");
	}
	{
		/*
		 * The sixth, in each element of parasolDaily's precipitation forecast (PrecipitationDayForecastViewModel,
		 * write 0x100760c7c, read 0x100761014). After the "0%" String the read reads a Double (FixedSize.read
		 * at 0x1007613a0 with Double's witness, sub_100021570) into the field at metadata+0x28, which the
		 * write never writes. (The byte the write puts after the second of its four Strings, the field at
		 * metadata+0x38, the read does read, there, through 0x10003c7ac at 0x1007615a8: leaving it out, tried
		 * 24.11, moves the third String and fails it with valueOutOfBounds.) After the "0%" String the write
		 * goes (0x100760db0: b) to code in __TEXT's zeros at 0x100e33f20 that writes the +0x28 Double the way
		 * the write writes its FixedSize fields (the Data in x22, the struct in x23, its metadata in x24, the
		 * error in x19), then does the Precipitation block's first instruction, which the branch took the
		 * place of, and goes on.
		 */
		const uint64_t c3 = 0x100e33f20ULL, exit_at = 0x100760e98ULL, fixed_write_stub = 0x100bb242cULL;
		bool ok = *(const uint32_t *)(uintptr_t)(0x100760db0ULL + slide) == 0xb9802f08u &&	/* ldrsw x8, [x24, #0x2c] */
		    *(const uint32_t *)(uintptr_t)(0x100760e70ULL + slide) == bl_to(0x100760e70ULL, fixed_write_stub) &&
		    *(const uint32_t *)(uintptr_t)(0x1007613a0ULL + slide) == 0x9411441fu &&		/* the read's FixedSize.read */
		    *(const uint32_t *)(uintptr_t)(0x100761390ULL + slide) == bl_to(0x100761390ULL, 0x100021570ULL) &&
		    *(const uint32_t *)(uintptr_t)(0x1007617b0ULL + slide) == 0xb9802b08u;		/* the read's ldrsw x8, [x24, #0x28] */
		uint32_t code[16];
		unsigned n = 0;

		code[n++] = 0xb4000000u | (2u << 5) | 21u;		/* cbz x21, +8 */
		code[n++] = b_to(c3 + 4, exit_at);			/* b exit */
		code[n++] = 0xb9802b08u;				/* ldrsw x8, [x24, #0x28] */
		code[n++] = 0x8b0802f4u;				/* add x20, x23, x8 */
		code[n++] = 0xaa1603e0u;				/* mov x0, x22 */
		code[n] = bl_to(c3 + 4 * n, 0x100021570ULL); n++;	/* bl: x1 Double, x2 its FixedSize witness */
		code[n++] = 0xaa1303f5u;				/* mov x21, x19 */
		code[n] = bl_to(c3 + 4 * n, fixed_write_stub); n++;	/* bl FixedSize.write */
		code[n++] = 0xaa1503f3u;				/* mov x19, x21 */
		code[n++] = 0xb4000000u | (2u << 5) | 21u;		/* cbz x21, +8 */
		code[n] = b_to(c3 + 4 * n, exit_at); n++;		/* b exit */
		code[n++] = 0xb9802f08u;				/* ldrsw x8, [x24, #0x2c] */
		code[n] = b_to(c3 + 4 * n, 0x100760db4ULL); n++;	/* b the Precipitation's write */
		for (unsigned i = 0; ok && i < n; i++) {
			ok = *(const uint32_t *)(uintptr_t)(c3 + slide + 4 * i) == 0;
		}
		if (ok) {
			uint32_t to_c3 = b_to(0x100760db0ULL, c3);

			ok = write_text(c3 + slide, code, n) && write_text(0x100760db0ULL + slide, &to_c3, 1);
		}
		say("hakios: weather: the precipitation forecast's Double written where it is read (%s)\n",
		    ok ? "0x100e33f20" : "NOT: the words are not 24B119's");
	}

}

static void
added(const struct mach_header *mh, intptr_t slide)
{
	Dl_info info;

	if (dladdr(mh, &info) == 0 || info.dli_fname == NULL) {
		return;
	}
	if (!done && strstr(info.dli_fname, "/WeatherCore.framework/WeatherCore") != NULL) {
		patch();
	}
	/* (Weather's own: its main program, not an extension of its bundle) */
	if (!weather_done && mh->magic == MH_MAGIC_64 && mh->filetype == MH_EXECUTE) {
		const char *name = strrchr(info.dli_fname, '/');

		if (name != NULL && strcmp(name, "/Weather") == 0 && strstr(info.dli_fname, "/Weather.app/") != NULL) {
			patch_preprocessed((const struct mach_header_64 *)mh, (uint64_t)slide);
		}
	}
}

__attribute__((constructor)) static void
weather_init(void)
{
	/* (called at once for every image already there, WeatherCore and Weather itself among them in Weather) */
	_dyld_register_func_for_add_image(added);
}
