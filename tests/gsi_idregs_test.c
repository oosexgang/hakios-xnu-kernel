/*
 * The ID registers the GSI's kernel is given on a Linux that does not answer its MRS of them (before 4.11:
 * gsi/kernel/gsi_idregs.h), made of AT_HWCAP. Built for aarch64 and run under qemu-aarch64 as several processors
 * (run.sh: an ARMv8.0 Cortex-A53 and A57 up to -cpu max), each of which answers the MRS itself, as Linux 4.11 and
 * later do: every field AT_HWCAP speaks of must be what the processor says, as far as AT_HWCAP can say it (an
 * ATOMIC of 3 is LSE's 2 there, a TS of 2 FlagM's 1). The pointer authentication's fields (which algorithm) are
 * not in AT_HWCAP and are left out; SSBS is 2 where AT_HWCAP says so. MPIDR_EL1 and REVIDR_EL1 as the processor
 * answers them there (qemu-aarch64 answers them as Linux does), MIDR_EL1 the launcher's. The instructions it decodes.
 * And the MIDR the launcher makes of /proc/cpuinfo (gsi/host/midr.h), of the text of real phones' Linux; and whether
 * it finds a Cortex-A53 among the processors (gsi_boot's errata), by MIDR and by /proc/cpuinfo, as Linux's own lists of
 * the A53's errata name its cores (ARM's part 0xd03, Qualcomm's Kryo 2xx Silver 0x801; not the A55s, nor Kryo 3xx/4xx).
 *
 *   gsi_idregs_test SCENARIO         one scenario a process
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>

#include "../gsi/kernel/gsi_idregs.h"
#include "../gsi/host/midr.h"

static int failures;
#define CHECK(cond, ...)                                                                                               \
	do {                                                                                                           \
		if (!(cond)) {                                                                                         \
			if (failures++ < 20) {                                                                         \
				printf("  FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);                               \
				printf(__VA_ARGS__);                                                                   \
				printf("\n");                                                                          \
			}                                                                                              \
		}                                                                                                      \
	} while (0)

#define READ(name) ({ uint64_t v_; __asm__ volatile ("mrs %0, " name : "=r"(v_)); v_; })

/* a field: its register's index here, where it is, and the most AT_HWCAP can say of it */
static const struct field {
	const char *name;
	unsigned reg, shift, most;
} fields[] = {
	{ "ISAR0.AES", 0, 4, 2 }, { "ISAR0.SHA1", 0, 8, 1 }, { "ISAR0.SHA2", 0, 12, 2 }, { "ISAR0.CRC32", 0, 16, 1 },
	{ "ISAR0.ATOMIC", 0, 20, 2 }, { "ISAR0.RDM", 0, 28, 1 }, { "ISAR0.SHA3", 0, 32, 1 }, { "ISAR0.SM3", 0, 36, 1 },
	{ "ISAR0.SM4", 0, 40, 1 }, { "ISAR0.DP", 0, 44, 1 }, { "ISAR0.FHM", 0, 48, 1 }, { "ISAR0.TS", 0, 52, 1 },
	{ "ISAR1.DPB", 1, 0, 1 }, { "ISAR1.JSCVT", 1, 12, 1 }, { "ISAR1.FCMA", 1, 16, 1 }, { "ISAR1.LRCPC", 1, 20, 2 },
	{ "ISAR1.SB", 1, 36, 1 },
	{ "PFR0.FP", 2, 16, 15 }, { "PFR0.AdvSIMD", 2, 20, 15 }, { "PFR0.SVE", 2, 32, 1 }, { "PFR0.DIT", 2, 48, 1 },
	{ "MMFR2.AT", 3, 32, 1 },
};

static void
scenario_registers(void)
{
	const uint64_t hwcap = getauxval(AT_HWCAP);
	const uint64_t real[4] = {
		READ("ID_AA64ISAR0_EL1"), READ("ID_AA64ISAR1_EL1"), READ("ID_AA64PFR0_EL1"), READ("ID_AA64MMFR2_EL1"),
	};
	const uint64_t made[4] = { gsi_idreg_isar0(hwcap), gsi_idreg_isar1(hwcap), gsi_idreg_pfr0(hwcap),
		gsi_idreg_mmfr2(hwcap) };
	unsigned said = 0;

	for (unsigned i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
		const struct field *f = &fields[i];
		unsigned r = (unsigned)(real[f->reg] >> f->shift) & 15, m = (unsigned)(made[f->reg] >> f->shift) & 15;

		/* (FP and AdvSIMD: 0 there, 1 with half precision, 15 none; the rest a level, of which AT_HWCAP says so much) */
		if (f->most != 15 && r > f->most) {
			r = f->most;
		}
		CHECK(r == m, "%s: the processor's %u, made of AT_HWCAP %#llx %u", f->name, r, (unsigned long long)hwcap, m);
		said += r != 0 && r != 15;
	}
	/* SSBS: AT_HWCAP has its 2 (with the MSR) alone, from Linux 5.0 on (and not from qemu-aarch64 at all) */
	const unsigned ssbs = (unsigned)(READ("ID_AA64PFR1_EL1") >> 4) & 15;
	CHECK(((gsi_idreg_pfr1(hwcap) >> 4) & 15) == ((hwcap & GSI_HWCAP_SSBS) ? 2u : 0u) &&
	    (!(hwcap & GSI_HWCAP_SSBS) || ssbs >= 2), "PFR1.SSBS %u", ssbs);
	printf("  AT_HWCAP %#llx: %u fields of the processor's said\n", (unsigned long long)hwcap, said);
	/* MPIDR and REVIDR as the processor (Linux) answers them; MIDR is the launcher's, given */
	uint64_t v = 0x1234;
	const uint64_t mpidr = READ("MPIDR_EL1"), revidr = READ("REVIDR_EL1"), midr = READ("MIDR_EL1");
	CHECK(gsi_idreg_mrs(0xd53800a0, hwcap, 0x5555, &v) && v == mpidr, "mpidr: %#llx, the processor's %#llx",
	    (unsigned long long)v, (unsigned long long)mpidr);
	CHECK(gsi_idreg_mrs(0xd53800c0, hwcap, 0x5555, &v) && v == revidr, "revidr: %#llx, the processor's %#llx",
	    (unsigned long long)v, (unsigned long long)revidr);
	CHECK(gsi_idreg_mrs(0xd5380000, hwcap, midr, &v) && v == midr, "midr given %#llx: %#llx", (unsigned long long)midr,
	    (unsigned long long)v);
	/* (the run under cortex-a53 is to be an ARMv8.0 processor's: no LSE) */
	CHECK(!!(hwcap & GSI_HWCAP_ATOMICS_BIT) == ((real[0] >> 20 & 15) >= 2), "LSE %#llx", (unsigned long long)real[0]);
}

/* the MRS gsi_idreg_mrs() takes (op0 3, op1 0, CRn 0) and leaves (everything else) */
static void
scenario_decode(void)
{
	uint64_t v = 0x1234;

	CHECK(gsi_idreg_mrs(0xd5380600, GSI_HWCAP_ATOMICS_BIT, 0, &v) && v == 2u << 20, "mrs x0, id_aa64isar0_el1: %#llx",
	    (unsigned long long)v);
	CHECK(gsi_idreg_mrs(0xd538062b, 0, 0, &v) && v == 0, "mrs x11, id_aa64isar1_el1");
	CHECK(gsi_idreg_mrs(0xd538041f, GSI_HWCAP_FP | GSI_HWCAP_ASIMD, 0, &v) && v == 0x11, "mrs xzr, id_aa64pfr0_el1: %#llx",
	    (unsigned long long)v);
	/* MIDR the one given (two, so neither is a constant), MPIDR bit 31, REVIDR 0, whatever AT_HWCAP is */
	CHECK(gsi_idreg_mrs(0xd5380000, ~0ull, 0x410fd034, &v) && v == 0x410fd034, "mrs x0, midr_el1: %#llx",
	    (unsigned long long)v);
	CHECK(gsi_idreg_mrs(0xd5380009, 0, 0x51af8014, &v) && v == 0x51af8014, "mrs x9, midr_el1: %#llx",
	    (unsigned long long)v);
	CHECK(gsi_idreg_mrs(0xd53800a3, ~0ull, 0x410fd034, &v) && v == 0x80000000u, "mrs x3, mpidr_el1: %#llx",
	    (unsigned long long)v);
	CHECK(gsi_idreg_mrs(0xd53800c4, ~0ull, 0x410fd034, &v) && v == 0, "mrs x4, revidr_el1: %#llx",
	    (unsigned long long)v);
	CHECK(gsi_idreg_mrs(0xd5380742, GSI_HWCAP_USCAT, 0, &v) && v == 1ull << 32, "mrs x2, id_aa64mmfr2_el1");
	/* no FP, no AdvSIMD: 0xf each */
	CHECK(gsi_idreg_mrs(0xd5380400, 0, 0, &v) && v == (0x11 | 0xfull << 16 | 0xfull << 20), "pfr0 without FP: %#llx",
	    (unsigned long long)v);
	static const uint32_t others[] = {
		0xd53b4200,     /* mrs x0, nzcv */
		0xd53be040,     /* mrs x0, cntvct_el0 */
		0xd53bd040,     /* mrs x0, tpidr_el0 */
		0xd5180600,     /* msr id_aa64isar0_el1, x0 (a write) */
		0xd5390600,     /* op1 1 */
		0xd5381000,     /* CRn 1: sctlr_el1 */
		0xd503201f,     /* nop */
	};
	for (unsigned i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
		CHECK(!gsi_idreg_mrs(others[i], ~0ull, 0x410fd034, &v), "%08x taken", others[i]);
	}
}

/*
 * /proc/cpuinfo's text as phones' Linux writes it, and the MIDR of its first processor, worked out by hand from the
 * fields (implementer << 24, variant << 20, 0xf << 16, part << 4, revision)
 */
static void
scenario_cpuinfo(void)
{
	static const struct {
		const char *what, *text;
		uint64_t midr;
	} cases[] = {
		{ "Snapdragon 625, Linux 3.18 (Cortex-A53 r0p4)",
		  "Processor\t: AArch64 Processor rev 4 (aarch64)\nprocessor\t: 0\nBogoMIPS\t: 38.40\n"
		  "Features\t: fp asimd evtstrm aes pmull sha1 sha2 crc32\nCPU implementer\t: 0x41\n"
		  "CPU architecture: 8\nCPU variant\t: 0x0\nCPU part\t: 0xd03\nCPU revision\t: 4\n\n"
		  "processor\t: 1\nCPU implementer\t: 0x41\nCPU variant\t: 0x0\nCPU part\t: 0xd03\nCPU revision\t: 4\n",
		  0x410fd034 },
		{ "Snapdragon 835, Linux 4.4 (Kryo 280 silver first, gold after)",
		  "processor\t: 0\nBogoMIPS\t: 38.40\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 cpuid\n"
		  "CPU implementer\t: 0x51\nCPU architecture: 8\nCPU variant\t: 0xa\nCPU part\t: 0x801\n"
		  "CPU revision\t: 4\n\nprocessor\t: 4\nCPU implementer\t: 0x51\nCPU architecture: 8\n"
		  "CPU variant\t: 0xa\nCPU part\t: 0x800\nCPU revision\t: 1\n",
		  0x51af8014 },
		{ "Snapdragon 845, Linux 4.9 (Kryo 385 silver r7p12)",
		  "processor\t: 0\nCPU implementer\t: 0x51\nCPU architecture: 8\nCPU variant\t: 0x7\n"
		  "CPU part\t: 0x803\nCPU revision\t: 12\n",
		  0x517f803c },
		{ "a Qualcomm part of variant 0x8 (the field's top bit) and revision 13 (two digits)",
		  "processor\t: 0\nCPU implementer\t: 0x51\nCPU architecture: 8\nCPU variant\t: 0x8\n"
		  "CPU part\t: 0x802\nCPU revision\t: 13\n",
		  0x518f802d },
		{ "a field missing (no revision)",
		  "processor\t: 0\nCPU implementer\t: 0x41\nCPU architecture: 8\nCPU variant\t: 0x0\n"
		  "CPU part\t: 0xd03\n", 0 },
		{ "another machine's (x86)",
		  "processor\t: 0\nvendor_id\t: GenuineIntel\ncpu family\t: 6\nmodel\t\t: 158\n", 0 },
		{ "nothing", "", 0 },
	};

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		FILE *f = fmemopen((void *)cases[i].text, strlen(cases[i].text) + 1, "r");
		const uint64_t got = f != NULL ? gsi_cpuinfo_midr(f) : ~0ull;
		if (f != NULL) {
			fclose(f);
		}
		CHECK(got == cases[i].midr, "%s: %#llx, not %#llx", cases[i].what, (unsigned long long)got,
		    (unsigned long long)cases[i].midr);
	}
}

/* a Cortex-A53 among the processors: of a MIDR, and of /proc/cpuinfo's processors, the first or not */
static void
scenario_a53(void)
{
	static const struct {
		const char *what;
		uint64_t midr;
		int a53;
	} midrs[] = {
		{ "Cortex-A53 r0p4", 0x410fd034, 1 }, { "Cortex-A53 r0p0", 0x410fd030, 1 },
		{ "Kryo 260/280 Silver", 0x51af8014, 1 }, { "Kryo 2xx Gold (an A73's)", 0x51af8001, 0 },
		{ "Cortex-A55", 0x412fd050, 0 }, { "Kryo 385 Silver (an A55's)", 0x517f803c, 0 },
		{ "Kryo 4xx Silver", 0x51df805e, 0 }, { "Cortex-A57", 0x411fd070, 0 }, { "Cortex-A73", 0x410fd092, 0 },
		{ "Cortex-A35 (not one)", 0x410fd040, 0 }, { "another maker's 0xd03", 0x4e0fd030, 0 }, { "none", 0, 0 },
	};
	for (unsigned i = 0; i < sizeof(midrs) / sizeof(midrs[0]); i++) {
		CHECK(gsi_midr_a53(midrs[i].midr) == midrs[i].a53, "%s (%#llx): %d", midrs[i].what,
		    (unsigned long long)midrs[i].midr, gsi_midr_a53(midrs[i].midr));
	}
	static const struct {
		const char *what, *text;
		int a53;
	} cases[] = {
		{ "Snapdragon 625 (eight A53s)",
		  "processor\t: 0\nCPU implementer\t: 0x41\nCPU architecture: 8\nCPU variant\t: 0x0\nCPU part\t: 0xd03\n"
		  "CPU revision\t: 4\n\nprocessor\t: 1\nCPU implementer\t: 0x41\nCPU part\t: 0xd03\n", 1 },
		{ "an A73 first, the A53s after (a big core numbered first)",
		  "processor\t: 0\nCPU implementer\t: 0x41\nCPU variant\t: 0x0\nCPU part\t: 0xd09\nCPU revision\t: 2\n\n"
		  "processor\t: 4\nCPU implementer\t: 0x41\nCPU variant\t: 0x0\nCPU part\t: 0xd03\nCPU revision\t: 4\n", 1 },
		{ "Snapdragon 662 (Kryo 260 Silver and Gold)",
		  "processor\t: 0\nCPU implementer\t: 0x51\nCPU variant\t: 0xa\nCPU part\t: 0x801\nCPU revision\t: 4\n\n"
		  "processor\t: 4\nCPU implementer\t: 0x51\nCPU variant\t: 0xa\nCPU part\t: 0x800\nCPU revision\t: 2\n", 1 },
		{ "Snapdragon 845 (Kryo 385)",
		  "processor\t: 0\nCPU implementer\t: 0x51\nCPU variant\t: 0x7\nCPU part\t: 0x803\nCPU revision\t: 12\n\n"
		  "processor\t: 4\nCPU implementer\t: 0x51\nCPU variant\t: 0x6\nCPU part\t: 0x802\nCPU revision\t: 13\n", 0 },
		{ "redwood (A55s and A78s)",
		  "processor\t: 0\nCPU implementer\t: 0x41\nCPU variant\t: 0x2\nCPU part\t: 0xd05\nCPU revision\t: 0\n\n"
		  "processor\t: 4\nCPU implementer\t: 0x41\nCPU variant\t: 0x1\nCPU part\t: 0xd41\nCPU revision\t: 0\n", 0 },
		/* (a processor's part with the previous one's implementer is not taken for one: each processor's own) */
		{ "an ARM processor, then a part 0xd03 of no implementer said",
		  "processor\t: 0\nCPU implementer\t: 0x41\nCPU part\t: 0xd05\n\nprocessor\t: 1\nCPU part\t: 0xd03\n", 0 },
		{ "nothing", "", 0 },
	};
	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		FILE *f = fmemopen((void *)cases[i].text, strlen(cases[i].text) + 1, "r");
		const int got = f != NULL ? gsi_cpuinfo_a53(f) : -1;
		if (f != NULL) {
			fclose(f);
		}
		CHECK(got == cases[i].a53, "%s: %d, not %d", cases[i].what, got, cases[i].a53);
	}
}

static const struct {
	const char *name;
	void (*fn)(void);
} scenarios[] = {
	{ "registers", scenario_registers },
	{ "decode", scenario_decode },
	{ "cpuinfo", scenario_cpuinfo },
	{ "a53", scenario_a53 },
};

int
main(int argc, char **argv)
{
	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].fn();
			printf("%s %s\n", failures ? "FAIL" : "ok  ", argv[1]);
			return failures != 0;
		}
	}
	printf("no scenario %s\n", argv[1]);
	return 2;
}
