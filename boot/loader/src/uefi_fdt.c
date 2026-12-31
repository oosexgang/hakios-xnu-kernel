/* Part of the loader (included by loader.c, not compiled alone): live UEFI FDT discovery & board synthesis. */
/* ------------------------------------------------------------------------ */
/* UEFI Configuration Table FDT parser                                      */

#define FDT_MAGIC       0xd00dfeedu
#define FDT_BEGIN_NODE  1u
#define FDT_END_NODE    2u
#define FDT_PROP        3u
#define FDT_NOP         4u
#define FDT_END         9u
#define FDT_MAX_DEPTH   16
#define FDT_MAX_SIZE    (4u * 1024u * 1024u)
#define FDT_MAX_PHANDLES 512u
#define FDT_MAX_SPMI_BUSES 2u

#define UEFI_DTB_GUID \
	{ 0xb1b621d5u, 0xf19cu, 0x41a5u, { 0x83u, 0x0bu, 0xd9u, 0x15u, 0x2cu, 0x69u, 0xaau, 0xe0u } }

struct uefi_fdt_spmi_bus {
	uint64_t core, cnfg, observer, channels, channel_map;
	uint32_t ee, bus_id;
	uint32_t node_off;
	int disabled;
	int valid;
};

struct uefi_fdt_info {
	int found;
	char model[64];
	char soc[32];
	char board_name[32];

	/* Core platform blocks */
	uint64_t gic_dist, gic_dist_size;
	uint64_t gic_redist, gic_redist_size, gic_redist_stride;
	uint64_t uart;
	uint64_t ufs;
	uint32_t ufs_irq;
	uint64_t cpufreq_epss;
	uint64_t cpufreq_domains[4];
	uint32_t cpufreq_domain_size;
	uint32_t cpufreq_domain_cores[4];
	uint32_t cpufreq_domains_count;
	int cpufreq_osm;
	uint64_t scmi_shmem, scmi_mailbox;
	uint32_t scmi_doorbell;
	int has_scmi;
	uint64_t tlmm;
	uint32_t tlmm_phandle;
	uint64_t virtio_mmio;
	uint32_t virtio_transports;
	int psci_hvc;
	int cores;
	int core_shift;
	uint32_t small_cores;
	uint32_t cpu_freq_domain_seen;
	uint8_t cpu_freq_domain[32];
	uint8_t cpu_has_freq_domain[32];
	int has_charger;

	/* IPC & RPMh */
	uint64_t ipc_aoss;
	uint64_t ipc_ipcc;
	uint32_t ipc_ipcc_irq;
	uint64_t ipc_smem, ipc_smem_size;
	uint64_t ipc_smem_lock;
	uint64_t tcsr_mutex_base;
	uint32_t tcsr_mutex_phandle;
	uint32_t smem_hwlock_phandle, smem_hwlock_idx;
	int smem_hwlock_seen;
	uint64_t rpmh_cmd_db, rpmh_cmd_db_size;
	uint64_t rpmh_rsc;
	uint32_t rpmh_tcs_offset;

	/* SPMI arbiter & per-bus PMIC candidates */
	struct uefi_fdt_spmi_bus spmi_buses[FDT_MAX_SPMI_BUSES];
	uint32_t spmi_bus_count;
	uint64_t spmi_core, spmi_cnfg, spmi_observer, spmi_channels, spmi_channel_map;
	uint32_t spmi_ee, spmi_bus;
	int has_spmi;

	uint16_t cand_pon[FDT_MAX_SPMI_BUSES];
	char cand_pon_name[FDT_MAX_SPMI_BUSES][32];
	uint16_t cand_vol_up[FDT_MAX_SPMI_BUSES];
	char cand_vol_up_name[FDT_MAX_SPMI_BUSES][32];
	uint16_t cand_rtc[FDT_MAX_SPMI_BUSES];
	char cand_rtc_name[FDT_MAX_SPMI_BUSES][32];
	uint16_t cand_torch_flash[FDT_MAX_SPMI_BUSES];
	uint16_t cand_torch_alarm[FDT_MAX_SPMI_BUSES];
	uint16_t cand_bt_enable[FDT_MAX_SPMI_BUSES];

	uint16_t buttons_pon, buttons_vol_up;
	char buttons_pon_name[32], buttons_vol_up_name[32];
	uint16_t rtc_peripheral;
	char rtc_name[32];
	uint16_t torch_flash, torch_alarm;

	/* SMMU & streams */
	uint64_t smmu_apps;
	uint32_t apps_smmu_phandle;
	uint16_t audio_stream[2];
	uint16_t wifi_stream[2];
	uint16_t camera_stream[2];
	uint16_t sensors_stream[2];
	uint16_t ipa_stream[2];
	uint16_t ipa_uc_stream[2];

	/* Modem & IPA */
	int has_modem;
	uint64_t modem_memory, modem_memory_size;
	uint64_t modem_buffer;
	uint64_t modem_ipa_memory, modem_ipa_memory_size;
	int modem_ipa_from_gsi;
	char modem_ipa_firmware[48];
	uint64_t ipa_registers, ipa_shared, ipa_gsi, ipa_imem;
	uint64_t imem_base;

	/* ADSP, Wi-Fi & Bluetooth */
	int has_adsp;
	uint64_t adsp_memory, adsp_memory_size;
	int has_wifi;
	uint64_t wifi_dsp_memory, wifi_dsp_memory_size;
	int16_t wifi_pin[3];
	uint64_t bt_se, bt_wrapper;
	uint16_t bt_enable_ppid;
	int16_t bt_sw_ctrl;
	int has_bt_wcn6750, bt_is_wcn6750;
	char bt_supply[6][8];           /* RPMh's names of its supplies, in the order of struct darwin_board's; "": not said */
	int has_bt_uart;

	/* Clocks, display, backlight & Adreno */
	uint64_t clocks_gcc, clocks_dispcc;
	uint64_t backlight_dsi, display_intf;
	uint64_t splash_base, splash_size;
	int backlight_type; /* 0/2: soft, 1: dcs */
	uint8_t backlight_video_mode, backlight_bytes, backlight_lsb_first;
	uint32_t backlight_min, backlight_max, backlight_restore;

	uint64_t adreno_gpu, adreno_gmu, adreno_gpucc, adreno_cx_misc;
	uint64_t adreno_rscc, adreno_smmu, adreno_pdc, adreno_qfprom;
	uint32_t gpu_chip_id, gpu_gmem_bytes, gpu_highest_bank_bit;
	uint32_t gpu_primitive_fifo, gpu_hang_cycles;
	uint32_t gpu_speed_fuse, gpu_gaming_fuse, gpu_gcc_debug_gpucc;
	uint32_t gpu_speeds_khz[6], gpu_speed_levels[6];
	uint32_t gpu_speed_count, gpu_default_speed, gpu_init_pwrlevel;
	int has_gpu_init_pwrlevel;
	char gpu_model[24];
	int gpu_auto;
	uint64_t gpu_zap_memory, gpu_zap_memory_size;   /* the memory kept for the GPU's zap shader */
	uint32_t gpu_tree_speed_fuse, gpu_tree_gaming_fuse;     /* the bins' places in the fuses, as the tree has them */
	int is_yupik;                   /* an SM7325 or SC7280, whatever it is sold as: by its clock controller's name */

	uint64_t thermal_tsens[8];
	uint32_t thermal_tsens_count;

	/* Audio & haptic */
	uint64_t lpass_tx_macro, lpass_va_macro, lpass_tx_swr, lpass_tx_swr_hctl;
	uint64_t lpass_lpi, lpass_lpi_slew;
	int16_t mic_codec_reset;
	int16_t speaker_pins[4];
	int has_speaker_pins;
	int has_haptic;
	int16_t haptic_sda, haptic_scl, haptic_reset, haptic_irq;

	/* Direct I2C & SPI touch/sensors */
	int imu_kind; /* 0: none, 1: lsm6dso, 2: bmi160 */
	int16_t imu_sda, imu_scl, imu_irq;
	uint8_t imu_address;
	int has_touch_i2c;
	int16_t touch_i2c_sda, touch_i2c_scl, touch_i2c_irq, touch_i2c_reset;
	uint8_t touch_i2c_address;
	uint32_t touch_i2c_max_x, touch_i2c_max_y;

	int touch_kind; /* 0: none, 1: goodix, 2: ft3658u, 3: synaptics, 4: touch-spi */
	uint64_t touch_se;
	int16_t touch_pins[4]; /* miso, mosi, clk, cs */
	int16_t touch_irq, touch_reset, touch_avdd;
	char touch_io_supply[16], touch_analog_supply[16];
	uint32_t touch_max_x, touch_max_y;
	uint32_t touch_novatek_reg[2];
};

static struct uefi_fdt_info uefi_fdt;
static struct platform platform_uefi;
static char uefi_board_text[16384];
static uint32_t uefi_board_text_len;

struct fdt_phandle_entry {
	uint32_t phandle;
	uint32_t node_off;
	uint32_t parent_off;
	uint64_t reg0;
	uint64_t size0;
	uint32_t unit_addr;
	int16_t spmi_bus_idx;
	int16_t spmi_slave;
	char pmic_name[20];
};

static struct fdt_phandle_entry fdt_phandles[FDT_MAX_PHANDLES];
static uint32_t fdt_phandle_count;

static uint32_t
fdt_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t
fdt_be64(const uint8_t *p)
{
	return ((uint64_t)fdt_be32(p) << 32) | (uint64_t)fdt_be32(p + 4);
}

static uint64_t
fdt_cells(const uint8_t *p, uint32_t cells)
{
	if (cells == 1) {
		return (uint64_t)fdt_be32(p);
	}
	if (cells == 2) {
		return fdt_be64(p);
	}
	return 0;
}

static int
fdt_streq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++, b++;
	}
	return *a == *b;
}

static int
fdt_has_prefix(const char *s, const char *prefix)
{
	while (*prefix) {
		if (*s++ != *prefix++) {
			return 0;
		}
	}
	return 1;
}

static int
fdt_strstr(const char *hay, const char *needle)
{
	if (*needle == 0) {
		return 1;
	}
	for (; *hay; hay++) {
		const char *a = hay, *b = needle;
		while (*a && *b && *a == *b) {
			a++, b++;
		}
		if (*b == 0) {
			return 1;
		}
	}
	return 0;
}

static int
fdt_has_word(const char *hay, const char *word)
{
	uint32_t wlen = (uint32_t)str_len(word);

	for (uint32_t i = 0; hay[i] != 0; i++) {
		int left_ok = (i == 0 || hay[i - 1] == '-' || hay[i - 1] == '_' || hay[i - 1] == ' ');
		int match = 1;
		uint32_t j = 0;

		if (!left_ok) {
			continue;
		}
		for (; j < wlen; j++) {
			char a = hay[i + j];
			if (a >= 'A' && a <= 'Z') {
				a = (char)(a - 'A' + 'a');
			}
			if (a != word[j]) {
				match = 0;
				break;
			}
		}
		if (match) {
			char nxt = hay[i + wlen];
			if (nxt == 0 || nxt == '-' || nxt == '_' || nxt == ' ' || (nxt >= '0' && nxt <= '9' &&
			    (hay[i + wlen + 1] == 0 || hay[i + wlen + 1] == '-' || hay[i + wlen + 1] == '_'))) {
				return 1;
			}
		}
	}
	return 0;
}

static uint32_t
fdt_parse_unit_addr(const char *name)
{
	uint32_t v = 0;
	const char *at = NULL;

	for (const char *p = name; *p; p++) {
		if (*p == '@') {
			at = p + 1;
			break;
		}
	}
	if (at == NULL || *at == 0) {
		return 0;
	}
	for (; *at; at++) {
		char c = *at;
		uint32_t d;

		if (c >= '0' && c <= '9') {
			d = (uint32_t)(c - '0');
		} else if (c >= 'a' && c <= 'f') {
			d = (uint32_t)(c - 'a' + 10);
		} else if (c >= 'A' && c <= 'F') {
			d = (uint32_t)(c - 'A' + 10);
		} else {
			return 0;
		}
		v = (v << 4) | d;
	}
	return v;
}

/* 1 if NUL-separated string list PROP[0..LEN) contains an entry matching NEEDLE (exact or substring) */
static int
fdt_compat_has(const uint8_t *prop, uint32_t len, const char *needle, int exact)
{
	uint32_t i = 0;

	while (i < len) {
		uint32_t end = i;
		const char *item = (const char *)(prop + i);

		while (end < len && prop[end] != 0) {
			end++;
		}
		if (end == len || end == i) {
			break;
		}
		if (exact ? fdt_streq(item, needle) : fdt_strstr(item, needle)) {
			return 1;
		}
		i = end + 1;
	}
	return 0;
}

static void
fdt_copy_str(char *dst, uint32_t cap, const uint8_t *src, uint32_t len)
{
	uint32_t i = 0;

	if (cap == 0) {
		return;
	}
	while (i + 1 < cap && i < len && src[i] != 0) {
		dst[i] = (char)src[i];
		i++;
	}
	dst[i] = 0;
}

/* Copy upper-cased ASCII string into dst[0..cap) */
static void
fdt_copy_upper(char *dst, uint32_t cap, const char *src)
{
	uint32_t i = 0;

	if (cap == 0) {
		return;
	}
	while (i + 1 < cap && src[i] != 0) {
		char c = src[i];
		if (c >= 'a' && c <= 'z') {
			c = (char)(c - 'a' + 'A');
		}
		dst[i++] = c;
	}
	dst[i] = 0;
}

/* Copy firmware stem (basename without trailing .mdt/.mbn) into dst */
static void
fdt_copy_fw_stem(char *dst, uint32_t cap, const uint8_t *src, uint32_t len)
{
	uint32_t start = 0, end = 0, i = 0;

	if (cap == 0 || src == NULL) {
		return;
	}
	while (end < len && src[end] != 0) {
		if (src[end] == '/') {
			start = end + 1;
		}
		end++;
	}
	if (end - start > 4 &&
	    src[end - 4] == '.' &&
	    ((src[end - 3] == 'm' && src[end - 2] == 'd' && src[end - 1] == 't') ||
	     (src[end - 3] == 'm' && src[end - 2] == 'b' && src[end - 1] == 'n'))) {
		end -= 4;
	}
	while (start + i < end && i + 1 < cap) {
		dst[i] = (char)src[start + i];
		i++;
	}
	dst[i] = 0;
}

static void
fdt_slugify_board(char *dst, uint32_t cap, const char *src)
{
	static const char prefix[] = "uefi-";
	uint32_t out = 0;
	int last_dash = 0;

	if (cap < 8) {
		if (cap > 0) {
			dst[0] = 0;
		}
		return;
	}
	for (uint32_t i = 0; prefix[i] && out + 1 < cap; i++) {
		dst[out++] = prefix[i];
	}
	last_dash = 1;
	for (uint32_t i = 0; src[i] && out + 1 < cap; i++) {
		char c = src[i];
		if (c >= 'A' && c <= 'Z') {
			c = (char)(c - 'A' + 'a');
		}
		if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
			dst[out++] = c;
			last_dash = 0;
		} else if (!last_dash) {
			dst[out++] = '-';
			last_dash = 1;
		}
	}
	while (out > 5 && dst[out - 1] == '-') {
		out--;
	}
	if (out == 5) {
		const char *fb = "generic";
		for (uint32_t i = 0; fb[i] && out + 1 < cap; i++) {
			dst[out++] = fb[i];
		}
	}
	dst[out] = 0;
}

enum {
	FDT_NODE_NONE          = 0,
	FDT_NODE_PSCI          = 1u << 0,
	FDT_NODE_CPU           = 1u << 1,
	FDT_NODE_GICV3         = 1u << 2,
	FDT_NODE_UFSHC         = 1u << 3,
	FDT_NODE_PL011         = 1u << 4,
	FDT_NODE_CPUFREQ       = 1u << 5,
	FDT_NODE_TLMM          = 1u << 6,
	FDT_NODE_VIRTIO        = 1u << 7,
	FDT_NODE_MODEM         = 1u << 8,
	FDT_NODE_SMMU_APPS     = 1u << 9,
	FDT_NODE_TCSR_MUTEX    = 1u << 10,
	FDT_NODE_SMEM          = 1u << 11,
	FDT_NODE_CMD_DB        = 1u << 12,
	FDT_NODE_RPMH_RSC      = 1u << 13,
	FDT_NODE_AOSS          = 1u << 14,
	FDT_NODE_IPCC          = 1u << 15,
	FDT_NODE_SPMI          = 1u << 16,
	FDT_NODE_IPA           = 1u << 17,
	FDT_NODE_IMEM          = 1u << 18,
	FDT_NODE_ADSP          = 1u << 19,
	FDT_NODE_FASTRPC_SNS   = 1u << 20,
	FDT_NODE_AUDIO_ION     = 1u << 21,
	FDT_NODE_WPSS          = 1u << 22,
	FDT_NODE_GCC           = 1u << 23,
	FDT_NODE_DISPCC        = 1u << 24,
	FDT_NODE_DSI_CTRL      = 1u << 25,
	FDT_NODE_MDP           = 1u << 26,
	FDT_NODE_ADRENO_GPU    = 1u << 27,
	FDT_NODE_ADRENO_GMU    = 1u << 28,
	FDT_NODE_ADRENO_GPUCC  = 1u << 29,
	FDT_NODE_ADRENO_SMMU   = 1u << 30,
	FDT_NODE_QFPROM        = 1u << 31,
};

enum {
	FDT_NODE2_NONE         = 0,
	FDT_NODE2_TSENS        = 1u << 0,
	FDT_NODE2_I2C_GPIO     = 1u << 1,
	FDT_NODE2_IMU_LSM6DSO  = 1u << 2,
	FDT_NODE2_IMU_BMI160   = 1u << 3,
	FDT_NODE2_TOUCH_FT5X06 = 1u << 4,
	FDT_NODE2_SPMI_PMIC    = 1u << 5,
	FDT_NODE2_PMIC_PON     = 1u << 6,
	FDT_NODE2_PMIC_RTC     = 1u << 7,
	FDT_NODE2_QPNP_RTC     = 1u << 8,
	FDT_NODE2_PMIC_FLASH   = 1u << 9,
	FDT_NODE2_PMIC_TEMP    = 1u << 10,
	FDT_NODE2_GPIO_KEYS    = 1u << 11,
	FDT_NODE2_SPI_GENI     = 1u << 12,
	FDT_NODE2_UART_GENI    = 1u << 13,
	FDT_NODE2_BT_DEV       = 1u << 14,
	FDT_NODE2_TX_MACRO     = 1u << 15,
	FDT_NODE2_VA_MACRO     = 1u << 16,
	FDT_NODE2_SWR_MSTR     = 1u << 17,
	FDT_NODE2_LPI_PINCTRL  = 1u << 18,
	FDT_NODE2_HAPTIC       = 1u << 19,
	FDT_NODE2_SCMI         = 1u << 20,
	FDT_NODE2_SCMI_SHMEM   = 1u << 21,
	FDT_NODE2_CDSP         = 1u << 22,
	FDT_NODE2_CAM_IFE_SMMU = 1u << 23,
	FDT_NODE2_I2C_GENI     = 1u << 24,
	FDT_NODE2_CAMSYS_NONE  = 0,
};

#define FDT_MAX_REGS 6

struct fdt_node_state {
	char name[48];
	uint32_t node_off;
	uint32_t prop_off;
	uint32_t unit_addr;
	uint32_t child_ac;
	uint32_t child_sc;
	unsigned kind;
	unsigned kind2;
	uint64_t reg_base[FDT_MAX_REGS];
	uint64_t reg_size[FDT_MAX_REGS];
	uint32_t reg_count;
	char reg_names[160];
	uint32_t reg_names_len;
	uint32_t phandle;
	uint64_t redist_stride;
	uint32_t irq_spi;
	int has_irq_spi;
	int psci_hvc;
	int small_cpu;
	int status_disabled;
	uint32_t spmi_ee, spmi_bus;
	int has_spmi_bus_prop;
	int spmi_bus_idx;   /* -1 outside SPMI bus */
	int spmi_slave;     /* -1 outside PMIC */
	char pmic_name[20];
	uint32_t rpmh_tcs_offset;
	char fw_name[48];
	char qcom_fw_name[32];
	char label_str[32];
	/* Up to 4 iommu <phandle id mask> tuples captured against apps_smmu */
	uint16_t iommu_id[4];
	uint16_t iommu_mask[4];
	uint32_t iommu_count;
	/* Resolved gpios [sda/en/reset, scl/rst] + phandle raw args */
	int16_t gpio_pin[2];
	uint32_t gpio_arg_ph[2], gpio_arg_pin[2];
	int gpio_arg_count;
	uint32_t hwlock_phandle, hwlock_idx;
	int has_hwlock;
	uint32_t max_x, max_y;

	/* CPUFreq & SCMI */
	int cpufreq_is_epss;
	uint32_t freq_domain_idx;
	int has_freq_domain;
	uint32_t cpu_capacity;
	uint32_t shmem_phandle;
	uint32_t mbox_phandle, mbox_chan;
	int has_mbox;

	/* Reserved memory & external references */
	uint32_t mem_region_phandle;
	uint32_t pinctrl0_ph[8];
	uint32_t pinctrl0_count;
	uint32_t wcd_rst_phandle;
	uint32_t linux_code;
	int has_linux_code;

	/* Panel / backlight */
	int is_panel;
	int panel_video_mode;
	int panel_bl_dcs;
	int panel_bl_inv_dbv;
	uint32_t panel_bl_min, panel_bl_max, panel_bl_init;
	int has_bl_min, has_bl_max, has_bl_init;

	/* Adreno GPU */
	uint32_t gpu_chipid, gpu_gmem, gpu_hbb, gpu_init_pwrlevel;
	int has_gpu_init_pwrlevel;
	int in_pwrlevels;
	uint32_t fuse_bits[2];
	int has_fuse_bits;
	uint32_t pwr_freqs_khz[6], pwr_levels[6], pwr_count;

	/* SPI touch & QUP */
	int has_spi_max_freq;
	int touch_maker_mask; /* bit 0=goodix, 1=focaltech, 2=novatek, 3=synaptics */
	int16_t t_irq, t_reset, t_avdd;
	uint32_t novatek_reg[2];
	int has_novatek_reg;
	uint32_t supply_ph[2]; /* 0=io, 1=analog */
	char supply_alias[2][24];
	int has_supply_alias[2];

	/* Bluetooth, LPASS, Sound */
	uint32_t bt_reset_ph, bt_reset_pin, bt_sw_ph, bt_sw_pin;
	uint32_t bt_supply_ph[6];
	int is_wcn6750_bt, is_yupik_gcc;
	int has_bt_reset, has_bt_sw;
	uint64_t swrm_io_base, swrm_hctl, lpi_slew;
	int has_mi2s;
	uint32_t mi2s_rx, mi2s_tx;
	uint32_t i2c_client_addr;
	uint32_t haptic_sda_hint, haptic_scl_hint;
	uint32_t child_bus_seq;
};

static const struct fdt_phandle_entry *
fdt_find_phandle(uint32_t ph)
{
	if (ph == 0) {
		return NULL;
	}
	for (uint32_t i = 0; i < fdt_phandle_count; i++) {
		if (fdt_phandles[i].phandle == ph) {
			return &fdt_phandles[i];
		}
	}
	return NULL;
}

static void
fdt_record_phandle(const struct fdt_node_state *st, uint32_t parent_off, uint64_t reg0, uint64_t size0)
{
	struct fdt_phandle_entry *e;

	if (st->phandle == 0 || fdt_phandle_count >= FDT_MAX_PHANDLES) {
		return;
	}
	if (fdt_find_phandle(st->phandle) != NULL) {
		return;
	}
	e = &fdt_phandles[fdt_phandle_count++];
	memset(e, 0, sizeof(*e));
	e->phandle = st->phandle;
	e->node_off = st->prop_off;
	e->parent_off = parent_off;
	e->reg0 = reg0;
	e->size0 = size0;
	e->unit_addr = st->unit_addr;
	e->spmi_bus_idx = (int16_t)st->spmi_bus_idx;
	e->spmi_slave = (int16_t)st->spmi_slave;
	fdt_copy_str(e->pmic_name, sizeof(e->pmic_name), (const uint8_t *)st->pmic_name,
	    (uint32_t)str_len(st->pmic_name));
}

static uint64_t
fdt_reg_named(const struct fdt_node_state *st, const char *want, uint32_t fallback_idx)
{
	uint32_t i = 0, idx = 0;

	if (st->reg_names_len > 0 && want != NULL) {
		while (i < st->reg_names_len && idx < st->reg_count) {
			uint32_t end = i;
			const char *item = st->reg_names + i;

			while (end < st->reg_names_len && st->reg_names[end] != 0) {
				end++;
			}
			if (fdt_streq(item, want)) {
				return st->reg_base[idx];
			}
			if (end >= st->reg_names_len) {
				break;
			}
			i = end + 1;
			idx++;
		}
	}
	return fallback_idx < st->reg_count ? st->reg_base[fallback_idx] : 0;
}

static int
fdt_has_reg_name(const struct fdt_node_state *st, const char *want)
{
	uint32_t i = 0;

	while (i < st->reg_names_len) {
		uint32_t end = i;
		const char *item = st->reg_names + i;

		while (end < st->reg_names_len && st->reg_names[end] != 0) {
			end++;
		}
		if (fdt_streq(item, want)) {
			return 1;
		}
		if (end >= st->reg_names_len) {
			break;
		}
		i = end + 1;
	}
	return 0;
}

/*
 * Inspect properties and subnodes starting at a FDT_BEGIN_NODE property list `start_off` (depth 0 = that node).
 * Extracts pins = "gpioN" and/or qcom,resource-name.
 */
static void
fdt_inspect_subtree(const uint8_t *b, uint32_t struct_end, uint32_t off_strings, uint32_t size_strings,
    uint32_t start_off, char *res_name, uint32_t res_cap,
    int16_t *pins, uint32_t max_pins, uint32_t *pin_count,
    int16_t *spi_lanes /* [4]: miso, mosi, clk, cs */)
{
	uint32_t cur = start_off;
	int depth = 0;
	char node_name[48];
	char child_name[48];
	node_name[0] = 0;
	child_name[0] = 0;

	if (start_off == 0 || start_off >= struct_end) {
		return;
	}
	while (cur + 4u <= struct_end) {
		uint32_t tok = fdt_be32(b + cur);
		cur += 4u;
		if (tok == FDT_NOP) {
			continue;
		}
		if (tok == FDT_END) {
			break;
		}
		if (tok == FDT_BEGIN_NODE) {
			uint32_t ns = cur;
			while (cur < struct_end && b[cur] != 0) {
				cur++;
			}
			if (cur >= struct_end) {
				break;
			}
			if (depth == 0) {
				fdt_copy_str(node_name, sizeof(node_name), b + ns, cur - ns);
			} else if (depth == 1) {
				fdt_copy_str(child_name, sizeof(child_name), b + ns, cur - ns);
			}
			depth++;
			cur = (cur + 1u + 3u) & ~3u;
		} else if (tok == FDT_END_NODE) {
			if (depth == 0) {
				break;
			}
			if (depth == 1) {
				child_name[0] = 0;
			}
			depth--;
		} else if (tok == FDT_PROP) {
			uint32_t plen, nameoff;
			const uint8_t *pval;
			const char *pname;

			if (cur + 8u > struct_end) {
				break;
			}
			plen = fdt_be32(b + cur);
			nameoff = fdt_be32(b + cur + 4u);
			cur += 8u;
			if (plen > struct_end - cur || nameoff >= size_strings) {
				break;
			}
			pval = b + cur;
			pname = (const char *)(b + off_strings + nameoff);
			cur = (cur + ((plen + 3u) & ~3u));

			if (res_name != NULL && res_name[0] == 0 && fdt_streq(pname, "qcom,resource-name") && plen > 1u) {
				fdt_copy_str(res_name, res_cap, pval, plen);
			}
			if (pins != NULL && pin_count != NULL && fdt_streq(pname, "pins") && plen > 1u) {
				uint32_t i = 0;
				const char *ctx_name = depth >= 1 ? child_name : node_name;
				uint32_t local_count = 0;
				int16_t first_pin = -1;

				while (i < plen) {
					uint32_t end = i;
					const char *s = (const char *)(pval + i);
					while (end < plen && pval[end] != 0) {
						end++;
					}
					if (end == plen || end == i) {
						break;
					}
					if (fdt_has_prefix(s, "gpio") && s[4] >= '0' && s[4] <= '9') {
						uint32_t num = 0;
						int ok = 1;
						for (uint32_t k = 4; k < end - i; k++) {
							if (s[k] < '0' || s[k] > '9') {
								ok = 0;
								break;
							}
							num = num * 10u + (uint32_t)(s[k] - '0');
						}
						if (ok && num <= 255u) {
							int dup = 0;
							if (local_count == 0) {
								first_pin = (int16_t)num;
							}
							local_count++;
							for (uint32_t m = 0; m < *pin_count; m++) {
								if (pins[m] == (int16_t)num) {
									dup = 1;
									break;
								}
							}
							if (!dup && *pin_count < max_pins) {
								pins[(*pin_count)++] = (int16_t)num;
							}
						}
					}
					i = end + 1u;
				}
				if (spi_lanes != NULL && local_count == 1 && first_pin >= 0) {
					if (fdt_has_word(ctx_name, "miso") && spi_lanes[0] < 0) {
						spi_lanes[0] = first_pin;
					} else if (fdt_has_word(ctx_name, "mosi") && spi_lanes[1] < 0) {
						spi_lanes[1] = first_pin;
					} else if (fdt_has_word(ctx_name, "clk") && spi_lanes[2] < 0) {
						spi_lanes[2] = first_pin;
					} else if (fdt_has_word(ctx_name, "cs") && spi_lanes[3] < 0) {
						spi_lanes[3] = first_pin;
					}
				}
			}
		} else {
			break;
		}
	}
}

static void
fdt_resolve_supply_name(const uint8_t *b, uint32_t struct_end, uint32_t off_strings, uint32_t size_strings,
    uint32_t ph, char *dst, uint32_t cap)
{
	const struct fdt_phandle_entry *e = fdt_find_phandle(ph);

	dst[0] = 0;
	if (e == NULL) {
		return;
	}
	fdt_inspect_subtree(b, struct_end, off_strings, size_strings, e->node_off, dst, cap, NULL, 0, NULL, NULL);
	if (dst[0] == 0 && e->parent_off != 0) {
		fdt_inspect_subtree(b, struct_end, off_strings, size_strings, e->parent_off, dst, cap, NULL, 0, NULL, NULL);
	}
}

static int16_t
fdt_resolve_tlmm_pin(const struct uefi_fdt_info *info, const uint8_t *pval, uint32_t plen)
{
	uint32_t off = 0;

	while (off + 4u <= plen) {
		uint32_t ph = fdt_be32(pval + off);
		if (info->tlmm_phandle != 0 && ph == info->tlmm_phandle && off + 12u <= plen) {
			uint32_t pin = fdt_be32(pval + off + 4u);
			if (pin <= 255u) {
				return (int16_t)pin;
			}
			return -1;
		}
		if (off + 12u <= plen && ph != 0) {
			const struct fdt_phandle_entry *e = fdt_find_phandle(ph);
			if (e != NULL && info->tlmm != 0 && e->reg0 != 0 &&
			    (e->reg0 == info->tlmm || e->reg0 + 0x100000ULL == info->tlmm)) {
				uint32_t pin = fdt_be32(pval + off + 4u);
				if (pin <= 255u) {
					return (int16_t)pin;
				}
			}
		}
		off += 4u;
	}
	return -1;
}

static void
fdt_parse_iommus(const struct uefi_fdt_info *info, struct fdt_node_state *st, const uint8_t *pval, uint32_t plen)
{
	uint32_t off = 0;

	if (info->apps_smmu_phandle == 0) {
		return;
	}
	while (off + 4u <= plen) {
		uint32_t ph = fdt_be32(pval + off);
		if (ph == info->apps_smmu_phandle && off + 12u <= plen) {
			if (st->iommu_count < 4u) {
				st->iommu_id[st->iommu_count] = (uint16_t)fdt_be32(pval + off + 4u);
				st->iommu_mask[st->iommu_count] = (uint16_t)fdt_be32(pval + off + 8u);
				st->iommu_count++;
			}
			off += 12u;
		} else {
			off += 4u;
		}
	}
}

static void
fdt_parse_gpios(const struct uefi_fdt_info *info, struct fdt_node_state *st, const char *pname,
    const uint8_t *pval, uint32_t plen)
{
	uint32_t off = 0, idx = 0;

	if (fdt_streq(pname, "reset-gpios")) {
		idx = 1u;
	}
	if (fdt_streq(pname, "gpios") && plen >= 12u) {
		st->gpio_arg_ph[0] = fdt_be32(pval + 0);
		st->gpio_arg_pin[0] = fdt_be32(pval + 4u);
		st->gpio_arg_count = 1;
	}
	if (info->tlmm_phandle == 0) {
		return;
	}
	while (off + 4u <= plen && idx < 2u) {
		uint32_t ph = fdt_be32(pval + off);
		if (ph == info->tlmm_phandle && off + 12u <= plen) {
			uint32_t pin = fdt_be32(pval + off + 4u);
			if (pin <= 255u) {
				st->gpio_pin[idx++] = (int16_t)pin;
			}
			off += 12u;
		} else {
			off += 4u;
		}
	}
}

static void
fdt_commit_reserved(struct uefi_fdt_info *info, const struct fdt_node_state *st)
{
	uint64_t base = st->reg_base[0], size = st->reg_size[0];

	if (st->reg_count == 0 || base == 0) {
		return;
	}
	if ((st->kind & FDT_NODE_SMEM) || fdt_has_prefix(st->name, "smem")) {
		if (info->ipc_smem == 0) {
			info->ipc_smem = base;
			info->ipc_smem_size = size;
			if (st->has_hwlock) {
				info->smem_hwlock_phandle = st->hwlock_phandle;
				info->smem_hwlock_idx = st->hwlock_idx;
				info->smem_hwlock_seen = 1;
			}
		}
	} else if ((st->kind & FDT_NODE_CMD_DB) || fdt_has_prefix(st->name, "cmd-db") || fdt_has_prefix(st->name, "cmd_db") ||
	    fdt_strstr(st->name, "cmd_db")) {
		if (info->rpmh_cmd_db == 0) {
			info->rpmh_cmd_db = base;
			info->rpmh_cmd_db_size = size;
		}
	} else if (fdt_has_prefix(st->name, "ipa_gsi") || fdt_has_prefix(st->name, "ipa-gsi")) {
		info->modem_ipa_memory = base;
		info->modem_ipa_memory_size = size;
		info->modem_ipa_from_gsi = 1;
	} else if (fdt_has_prefix(st->name, "ipa_fw") || fdt_has_prefix(st->name, "ipa-fw")) {
		if (!info->modem_ipa_from_gsi && info->modem_ipa_memory == 0) {
			info->modem_ipa_memory = base;
			info->modem_ipa_memory_size = size;
		}
	} else if (fdt_has_prefix(st->name, "mpss") || (fdt_has_prefix(st->name, "modem") && !fdt_strstr(st->name, "ipa"))) {
		if (info->modem_memory == 0) {
			info->modem_memory = base;
			info->modem_memory_size = size;
			info->has_modem = 1;
		}
	} else if (fdt_has_prefix(st->name, "rmtfs")) {
		if (info->modem_buffer == 0) {
			info->modem_buffer = base;
		}
	} else if (fdt_has_prefix(st->name, "adsp")) {
		if (info->adsp_memory == 0) {
			info->adsp_memory = base;
			info->adsp_memory_size = size;
			info->has_adsp = 1;
		}
	} else if (fdt_has_prefix(st->name, "wlan") || fdt_has_prefix(st->name, "wpss")) {
		if (info->wifi_dsp_memory == 0) {
			info->wifi_dsp_memory = base;
			info->wifi_dsp_memory_size = size;
		}
	} else if (fdt_has_prefix(st->name, "cont_splash") || fdt_has_prefix(st->name, "cont-splash") ||
	    fdt_has_prefix(st->name, "splash") || fdt_has_prefix(st->name, "framebuffer")) {
		if (info->splash_base == 0) {
			info->splash_base = base;
			info->splash_size = size;
		}
	} else if (fdt_has_prefix(st->name, "gpu_micro") || fdt_has_prefix(st->name, "gpu-micro") || fdt_has_prefix(st->name, "zap")) {
		/* (by its name; what the GPU's own node points at goes before it: fdt_commit_zap()) */
		if (info->gpu_zap_memory == 0) {
			info->gpu_zap_memory = base;
			info->gpu_zap_memory_size = size;
		}
	}
}

/* The memory of the zap shader: the reserved region its node points at, inside the GPU's node or as an image of TrustZone's */
static void
fdt_commit_zap(struct uefi_fdt_info *info, const struct fdt_node_state *st)
{
	const struct fdt_phandle_entry *re;

	if (st->mem_region_phandle == 0 || !(fdt_strstr(st->name, "zap-shader") || fdt_strstr(st->name, "zap_shader") ||
	    fdt_strstr(st->qcom_fw_name, "_zap") || fdt_strstr(st->fw_name, "_zap"))) {
		return;
	}
	re = fdt_find_phandle(st->mem_region_phandle);
	if (re != NULL && re->reg0 != 0) {
		info->gpu_zap_memory = re->reg0;
		info->gpu_zap_memory_size = re->size0;
	}
}

/*
 * The chip ID in the name Linux's trees give a GPU: "qcom,adreno-635.0" is 0x06030500, "qcom,adreno-43050a01" is that
 * number itself (adreno_device.c, find_chipid()). 0: no such name.
 */
static uint32_t
fdt_adreno_chip(const uint8_t *pval, uint32_t plen)
{
	static const char prefix[] = "qcom,adreno-";
	const uint32_t skip = (uint32_t)sizeof(prefix) - 1u;

	for (uint32_t i = 0; i < plen;) {
		const char *s = (const char *)(pval + i);
		uint32_t n = 0, hex = 0, digits = 0;

		while (i + n < plen && s[n] != 0) {
			n++;
		}
		if (i + n >= plen) {
			break;
		}
		if (n > skip && fdt_has_prefix(s, prefix)) {
			const char *d = s + skip;

			if (n == skip + 5u && d[3] == '.' && d[0] >= '1' && d[0] <= '9' && d[1] >= '0' && d[1] <= '9' &&
			    d[2] >= '0' && d[2] <= '9' && d[4] >= '0' && d[4] <= '9') {
				return (uint32_t)(d[0] - '0') << 24 | (uint32_t)(d[1] - '0') << 16 | (uint32_t)(d[2] - '0') << 8 |
				    (uint32_t)(d[4] - '0');
			}
			for (; digits < n - skip; digits++) {
				const char c = d[digits];

				if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
					break;
				}
				hex = hex << 4 | (uint32_t)(c <= '9' ? c - '0' : c - 'a' + 10);
			}
			if (digits == 8u && n == skip + 8u) {
				return hex;
			}
		}
		i += n + 1u;
	}
	return 0;
}

struct a6xx_defaults {
	uint32_t match_val;
	uint32_t match_mask;
	const char *model;
	uint32_t gmem_bytes;
	uint32_t hbb;
	uint32_t fifo;
	uint32_t hang;
	uint32_t speed_fuse;
	uint32_t gaming_fuse;
	uint32_t debug_gpucc;
	uint32_t def_speeds_khz[4];
	uint32_t def_levels[4];
	uint32_t def_count;
};

static const struct a6xx_defaults a6xx_table[] = {
	{
		.match_val = 0x06030500u, .match_mask = 0xffffff00u, .model = "Adreno 642L",
		.gmem_bytes = 512u * 1024u, .hbb = 14u, .fifo = 0x00200000u, .hang = 0x1fffffu,
		.speed_fuse = 0x1e9u, .gaming_fuse = 0x1f5u, .debug_gpucc = 0x146u,
		.def_speeds_khz = { 315000u, 450000u, 550000u, 0u },
		.def_levels = { 64u, 128u, 192u, 0u }, .def_count = 3u,
	},
	{
		.match_val = 0x06060000u, .match_mask = 0xffff0000u, .model = "Adreno 660",
		.gmem_bytes = 1024u * 1024u, .hbb = 15u, .fifo = 0x00200000u, .hang = 0x1fffffu,
		.speed_fuse = 0u, .gaming_fuse = 0u, .debug_gpucc = 0u,
		.def_speeds_khz = { 305000u, 490000u, 587000u, 670000u },
		.def_levels = { 64u, 128u, 192u, 256u }, .def_count = 4u,
	},
};

static const struct a6xx_defaults *
fdt_find_a6xx(uint32_t chip_id)
{
	for (uint32_t i = 0; i < (uint32_t)(sizeof(a6xx_table) / sizeof(a6xx_table[0])); i++) {
		if ((chip_id & a6xx_table[i].match_mask) == a6xx_table[i].match_val) {
			return &a6xx_table[i];
		}
	}
	return NULL;
}

static void
fdt_commit_gpu(struct uefi_fdt_info *info, const struct fdt_node_state *st)
{
	const struct a6xx_defaults *def;
	uint32_t chip = st->gpu_chipid;

	if (st->reg_count >= 1 && info->adreno_gpu == 0) {
		info->adreno_gpu = fdt_reg_named(st, "kgsl_3d0_reg_memory", 0);
		info->adreno_cx_misc = fdt_reg_named(st, "cx-misc", 0xffffffffu);
		if (info->adreno_cx_misc == 0) {
			info->adreno_cx_misc = fdt_reg_named(st, "cx_misc", 0xffffffffu);
		}
		info->adreno_rscc = fdt_reg_named(st, "rscc", 0xffffffffu);
	}
	def = fdt_find_a6xx(chip);
	if (def == NULL && info->is_yupik) {
		chip = 0x06030500u;             /* (its only GPU: a tree may leave the number out, or have the name it is sold by) */
		def = fdt_find_a6xx(chip);
	}
	if (def == NULL) {
		return;
	}
	info->gpu_chip_id = chip;
	fdt_copy_str(info->gpu_model, sizeof(info->gpu_model), (const uint8_t *)def->model, (uint32_t)str_len(def->model));
	info->gpu_gmem_bytes = st->gpu_gmem ? st->gpu_gmem : def->gmem_bytes;
	info->gpu_highest_bank_bit = st->gpu_hbb ? st->gpu_hbb : def->hbb;
	info->gpu_primitive_fifo = def->fifo;
	info->gpu_hang_cycles = def->hang;
	info->gpu_speed_fuse = def->speed_fuse;
	info->gpu_gaming_fuse = def->gaming_fuse;
	info->gpu_gcc_debug_gpucc = def->debug_gpucc;
	if (st->pwr_count > 0) {
		uint32_t cnt = st->pwr_count <= 6u ? st->pwr_count : 6u;
		uint32_t khz[6], lvl[6], orig_idx[6];

		for (uint32_t i = 0; i < cnt; i++) {
			khz[i] = st->pwr_freqs_khz[i];
			lvl[i] = st->pwr_levels[i] ? st->pwr_levels[i] : (64u + i * 32u);
			orig_idx[i] = i;
		}
		for (uint32_t i = 0; i < cnt; i++) {
			for (uint32_t j = i + 1; j < cnt; j++) {
				if (khz[j] < khz[i]) {
					uint32_t t;
					t = khz[i]; khz[i] = khz[j]; khz[j] = t;
					t = lvl[i]; lvl[i] = lvl[j]; lvl[j] = t;
					t = orig_idx[i]; orig_idx[i] = orig_idx[j]; orig_idx[j] = t;
				}
			}
		}
		for (uint32_t i = 0; i < cnt; i++) {
			info->gpu_speeds_khz[i] = khz[i];
			info->gpu_speed_levels[i] = lvl[i];
		}
		info->gpu_speed_count = cnt;
		info->gpu_default_speed = cnt;
		if (st->has_gpu_init_pwrlevel) {
			for (uint32_t i = 0; i < cnt; i++) {
				if (orig_idx[i] == st->gpu_init_pwrlevel) {
					info->gpu_default_speed = i + 1u;
					break;
				}
			}
		}
	} else {
		info->gpu_speed_count = def->def_count;
		for (uint32_t i = 0; i < def->def_count; i++) {
			info->gpu_speeds_khz[i] = def->def_speeds_khz[i];
			info->gpu_speed_levels[i] = def->def_levels[i];
		}
		info->gpu_default_speed = def->def_count;
	}
	info->gpu_auto = 1;
}

static void
fdt_commit_spmi_pass1(struct uefi_fdt_info *info, struct fdt_node_state *st, const struct fdt_node_state *parent)
{
	if (st->spmi_bus_idx >= 0 || st->status_disabled) {
		return;
	}
	if (st->kind & FDT_NODE_SPMI) {
		if (fdt_has_reg_name(st, "cnfg") && info->spmi_bus_count < FDT_MAX_SPMI_BUSES) {
			struct uefi_fdt_spmi_bus *b = &info->spmi_buses[info->spmi_bus_count];
			b->core = fdt_reg_named(st, "core", 0);
			b->cnfg = fdt_reg_named(st, "cnfg", 1);
			b->observer = fdt_reg_named(st, "obsrvr", 2);
			b->channels = fdt_reg_named(st, "chnls", 3);
			b->channel_map = fdt_reg_named(st, "chnl_map", 0xffffffffu);
			b->ee = st->spmi_ee;
			b->bus_id = st->has_spmi_bus_prop ? st->spmi_bus : info->spmi_bus_count;
			b->node_off = st->prop_off;
			b->disabled = st->status_disabled;
			b->valid = (b->core != 0 && b->cnfg != 0 && b->observer != 0);
			if (b->valid) {
				st->spmi_bus_idx = (int)info->spmi_bus_count;
				info->spmi_bus_count++;
			}
		}
	} else if (parent != NULL && (parent->kind & FDT_NODE_SPMI) && fdt_has_reg_name(st, "cnfg") &&
	    info->spmi_bus_count < FDT_MAX_SPMI_BUSES) {
		struct uefi_fdt_spmi_bus *b = &info->spmi_buses[info->spmi_bus_count];
		b->core = fdt_reg_named(parent, "core", 0);
		b->observer = fdt_reg_named(parent, "obsrvr", 2);
		b->channels = fdt_reg_named(parent, "chnls", 3);
		b->channel_map = fdt_reg_named(parent, "chnl_map", 0xffffffffu);
		b->cnfg = fdt_reg_named(st, "cnfg", 0);
		b->ee = parent->spmi_ee;
		b->bus_id = st->has_spmi_bus_prop ? st->spmi_bus : info->spmi_bus_count;
		b->node_off = st->prop_off;
		b->disabled = st->status_disabled || parent->status_disabled;
		b->valid = (b->core != 0 && b->cnfg != 0 && b->observer != 0);
		if (b->valid) {
			st->spmi_bus_idx = (int)info->spmi_bus_count;
			info->spmi_bus_count++;
		}
	}
}

static void
fdt_commit_node(struct uefi_fdt_info *info, int depth, struct fdt_node_state *st,
    const struct fdt_node_state *parent, const uint8_t *b, uint32_t struct_end,
    uint32_t off_strings, uint32_t size_strings, int in_reserved, int pass)
{
	if (st->status_disabled) {
		return;
	}
	if (pass == 1) {
		if (depth == 1 && info->board_name[0] == 0) {
			if (info->model[0] != 0) {
				fdt_slugify_board(info->board_name, sizeof(info->board_name), info->model);
			} else if (info->soc[0] != 0) {
				fdt_slugify_board(info->board_name, sizeof(info->board_name), info->soc);
			}
		}
		if (st->kind & FDT_NODE_PSCI) {
			info->psci_hvc = st->psci_hvc;
		}
		if (st->is_yupik_gcc) {
			info->is_yupik = 1;
		}
		if ((st->kind & FDT_NODE_CPU) && st->reg_count >= 1) {
			uint64_t mpidr = st->reg_base[0];
			int shift = ((mpidr & 0xffULL) == 0 && (mpidr & 0xff00ULL) != 0) ? 8 : 0;
			int core = (int)(mpidr >> shift);

			if (shift > info->core_shift) {
				info->core_shift = shift;
			}
			if (core >= 0 && core < 32) {
				if (core + 1 > info->cores) {
					info->cores = core + 1;
				}
				if (st->small_cpu) {
					info->small_cores |= (1u << core);
				}
				if (st->cpu_capacity != 0) {
					/* tracked for lowest-capacity heuristic via small_cpu */
				}
				if (st->has_freq_domain) {
					info->cpu_freq_domain[core] = (uint8_t)st->freq_domain_idx;
					info->cpu_has_freq_domain[core] = 1u;
					info->cpu_freq_domain_seen = 1u;
				}
			} else if (info->cores < 32) {
				info->cores++;
			}
		}
		if ((st->kind & FDT_NODE_GICV3) && st->reg_count >= 2 && info->gic_dist == 0) {
			info->gic_dist = st->reg_base[0];
			info->gic_dist_size = st->reg_size[0];
			info->gic_redist = st->reg_base[1];
			info->gic_redist_size = st->reg_size[1];
			if (st->redist_stride != 0) {
				info->gic_redist_stride = st->redist_stride;
			}
		}
		if ((st->kind & FDT_NODE_UFSHC) && st->reg_count >= 1 && info->ufs == 0) {
			info->ufs = fdt_reg_named(st, "ufs_mem", 0);
			if (info->ufs == 0) {
				info->ufs = fdt_reg_named(st, "std", 0);
			}
			if (st->has_irq_spi) {
				info->ufs_irq = st->irq_spi;
			}
		}
		if ((st->kind & FDT_NODE_PL011) && st->reg_count >= 1 && info->uart == 0) {
			info->uart = st->reg_base[0];
		}
		if ((st->kind & FDT_NODE_CPUFREQ) && st->reg_count >= 1 && info->cpufreq_epss == 0) {
			uint64_t min_sz = st->reg_size[0];
			info->cpufreq_epss = st->reg_base[0];
			info->cpufreq_domains_count = st->reg_count <= 4u ? st->reg_count : 4u;
			for (uint32_t i = 0; i < info->cpufreq_domains_count; i++) {
				info->cpufreq_domains[i] = st->reg_base[i];
				if (st->reg_size[i] != 0 && (min_sz == 0 || st->reg_size[i] < min_sz)) {
					min_sz = st->reg_size[i];
				}
			}
			info->cpufreq_domain_size = min_sz ? (uint32_t)min_sz : 0x1000u;
			/*
			 * Which of the two layouts is the node's own word: a name with "epss" in it is one, plain "cpufreq-hw" the
			 * other (cpufreq_hw.h), on every chip (but for two: uefi_fdt_parse())
			 */
			info->cpufreq_osm = !st->cpufreq_is_epss;
		}
		if ((st->kind & FDT_NODE_TLMM) && st->reg_count >= 1 && info->tlmm == 0) {
			uint64_t base = st->reg_base[0], size = st->reg_size[0];
			info->tlmm = (size >= 0x1000000ULL && (base & 0x0ffffffULL) == 0x0000000ULL) ?
			    base + 0x100000ULL : base;
			/* Note: on many DTs base already points to 0x0f100000 with size 0x1000000 (redwood has tlmm = 0x0f100000).
			 * Keep base when base ends in 0x100000 or matches redwoods' 0x0f100000. */
			if ((base & 0xf00000ULL) == 0x100000ULL) {
				info->tlmm = base;
			} else if (size >= 0x1000000ULL) {
				info->tlmm = base + 0x100000ULL;
			}
			info->tlmm_phandle = st->phandle;
		}
		if ((st->kind & FDT_NODE_VIRTIO) && st->reg_count >= 1) {
			if (info->virtio_mmio == 0 || st->reg_base[0] < info->virtio_mmio) {
				info->virtio_mmio = st->reg_base[0];
			}
			info->virtio_transports++;
		}
		if ((st->kind & FDT_NODE_SMMU_APPS) && st->reg_count >= 1 && !fdt_strstr(st->name, "kgsl") &&
		    !fdt_strstr(st->name, "gpu") && info->smmu_apps == 0) {
			info->smmu_apps = st->reg_base[0];
			info->apps_smmu_phandle = st->phandle;
		}
		if ((st->kind & FDT_NODE_TCSR_MUTEX) && st->reg_count >= 1 && info->tcsr_mutex_base == 0) {
			info->tcsr_mutex_base = st->reg_base[0];
			info->tcsr_mutex_phandle = st->phandle;
		}
		fdt_commit_spmi_pass1(info, st, parent);
		if (in_reserved) {
			fdt_commit_reserved(info, st);
		}
		if (st->kind & FDT_NODE_MODEM) {
			info->has_modem = 1;
		}
		if (st->kind & FDT_NODE_WPSS) {
			info->has_wifi = 1;
		}
		if (st->kind & FDT_NODE_ADSP) {
			info->has_adsp = 1;
		}
		fdt_record_phandle(st, parent ? parent->prop_off : 0, st->reg_base[0], st->reg_size[0]);
		return;
	}

	/* Pass 2: resolve SoC peripherals, phandle links, streams, GPIOs */
	if ((st->kind & FDT_NODE_AOSS) && st->reg_count >= 1 && info->ipc_aoss == 0) {
		info->ipc_aoss = st->reg_base[0];
	}
	if ((st->kind & FDT_NODE_IPCC) && st->reg_count >= 1 && info->ipc_ipcc == 0) {
		info->ipc_ipcc = st->reg_base[0];
		if (st->has_irq_spi) {
			info->ipc_ipcc_irq = st->irq_spi;
		}
	}
	if ((st->kind & FDT_NODE_RPMH_RSC) && st->reg_count >= 1 && info->rpmh_rsc == 0) {
		info->rpmh_rsc = fdt_reg_named(st, "drv-2", 0);
		info->rpmh_tcs_offset = st->rpmh_tcs_offset ? st->rpmh_tcs_offset : 0xd00u;
	}
	if ((st->kind & FDT_NODE_SMEM) && st->mem_region_phandle != 0) {
		const struct fdt_phandle_entry *re = fdt_find_phandle(st->mem_region_phandle);
		if (re != NULL && re->reg0 != 0) {
			info->ipc_smem = re->reg0;
			info->ipc_smem_size = re->size0;
		}
		if (st->has_hwlock) {
			info->smem_hwlock_phandle = st->hwlock_phandle;
			info->smem_hwlock_idx = st->hwlock_idx;
			info->smem_hwlock_seen = 1;
		}
	}
	if ((st->kind2 & FDT_NODE2_SCMI) || (parent != NULL && (parent->kind2 & FDT_NODE2_SCMI))) {
		if (st->shmem_phandle != 0 && info->scmi_shmem == 0) {
			const struct fdt_phandle_entry *se = fdt_find_phandle(st->shmem_phandle);
			if (se != NULL && se->reg0 != 0) {
				info->scmi_shmem = se->reg0;
			}
		}
		if (st->has_mbox && info->scmi_mailbox == 0) {
			const struct fdt_phandle_entry *me = fdt_find_phandle(st->mbox_phandle);
			if (me != NULL && me->reg0 != 0) {
				info->scmi_mailbox = me->reg0;
				info->scmi_doorbell = st->mbox_chan >= 0x100u ? st->mbox_chan : (st->mbox_chan * 4u);
			}
		}
		if (info->scmi_shmem != 0 && info->scmi_mailbox != 0) {
			info->has_scmi = 1;
		}
	}

	/* PMIC per-bus buttons / RTC / torch */
	if (st->spmi_bus_idx >= 0 && (uint32_t)st->spmi_bus_idx < FDT_MAX_SPMI_BUSES && st->spmi_slave >= 0) {
		uint32_t bi = (uint32_t)st->spmi_bus_idx;
		uint16_t slave = (uint16_t)st->spmi_slave;

		if ((st->kind2 & FDT_NODE2_PMIC_PON) && st->unit_addr != 0 && info->cand_pon[bi] == 0) {
			info->cand_pon[bi] = (uint16_t)((slave << 8) | ((st->unit_addr >> 8) & 0xffu));
			format_into(info->cand_pon_name[bi], sizeof(info->cand_pon_name[bi]),
			    "the %s's power-on block", st->pmic_name[0] ? st->pmic_name : "PMIC");
		}
		if ((st->kind2 & FDT_NODE2_PMIC_RTC) && st->unit_addr != 0 && info->cand_rtc[bi] == 0) {
			info->cand_rtc[bi] = (uint16_t)((slave << 8) | ((st->unit_addr >> 8) & 0xffu));
			format_into(info->cand_rtc_name[bi], sizeof(info->cand_rtc_name[bi]),
			    "the %s's RTC", st->pmic_name[0] ? st->pmic_name : "PMIC");
		}
		if (parent != NULL && (parent->kind2 & FDT_NODE2_QPNP_RTC) && fdt_strstr(st->name, "rtc_rw") &&
		    st->unit_addr != 0 && info->cand_rtc[bi] == 0) {
			info->cand_rtc[bi] = (uint16_t)((slave << 8) | ((st->unit_addr >> 8) & 0xffu));
			format_into(info->cand_rtc_name[bi], sizeof(info->cand_rtc_name[bi]),
			    "the %s's RTC", st->pmic_name[0] ? st->pmic_name : "PMIC");
		}
		if ((st->kind2 & FDT_NODE2_PMIC_FLASH) && st->unit_addr != 0 && info->cand_torch_flash[bi] == 0) {
			info->cand_torch_flash[bi] = (uint16_t)((slave << 8) | ((st->unit_addr >> 8) & 0xffu));
		}
		if ((st->kind2 & FDT_NODE2_PMIC_TEMP) && st->unit_addr != 0 && info->cand_torch_alarm[bi] == 0) {
			info->cand_torch_alarm[bi] = (uint16_t)((slave << 8) | ((st->unit_addr >> 8) & 0xffu));
		}
	}
	if (parent != NULL && (parent->kind2 & FDT_NODE2_GPIO_KEYS) && st->has_linux_code && st->linux_code == 115u &&
	    st->gpio_arg_count > 0) {
		const struct fdt_phandle_entry *ge = fdt_find_phandle(st->gpio_arg_ph[0]);
		if (ge != NULL && ge->spmi_bus_idx >= 0 && (uint32_t)ge->spmi_bus_idx < FDT_MAX_SPMI_BUSES &&
		    ge->spmi_slave >= 0 && st->gpio_arg_pin[0] >= 1u && st->gpio_arg_pin[0] <= 16u) {
			uint32_t bi = (uint32_t)ge->spmi_bus_idx;
			uint32_t off_hi = ((ge->unit_addr >> 8) + st->gpio_arg_pin[0] - 1u) & 0xffu;
			info->cand_vol_up[bi] = (uint16_t)(((uint32_t)ge->spmi_slave << 8) | off_hi);
			format_into(info->cand_vol_up_name[bi], sizeof(info->cand_vol_up_name[bi]),
			    "GPIO%u of the %s", st->gpio_arg_pin[0], ge->pmic_name[0] ? ge->pmic_name : "PMIC");
		}
	}

	/* IPA & Modem */
	if ((st->kind & FDT_NODE_IPA) && st->reg_count >= 2 && info->ipa_registers == 0) {
		info->ipa_registers = fdt_reg_named(st, "ipa-base", 0xffffffffu);
		if (info->ipa_registers == 0) {
			info->ipa_registers = fdt_reg_named(st, "ipa-reg", 0);
		}
		info->ipa_shared = fdt_reg_named(st, "ipa-shared", 1);
		if (info->ipa_shared == 0 && info->ipa_registers != 0) {
			info->ipa_shared = info->ipa_registers + 0x10000ULL;
		}
		info->ipa_gsi = fdt_reg_named(st, "gsi-base", 0xffffffffu);
		if (info->ipa_gsi == 0) {
			info->ipa_gsi = fdt_reg_named(st, "gsi", 2);
		}
		if (st->fw_name[0] != 0 && info->modem_ipa_firmware[0] == 0) {
			fdt_copy_str(info->modem_ipa_firmware, sizeof(info->modem_ipa_firmware),
			    (const uint8_t *)st->fw_name, (uint32_t)str_len(st->fw_name));
		}
		if (st->iommu_count >= 1u && info->ipa_stream[0] == 0) {
			info->ipa_stream[0] = st->iommu_id[0];
			info->ipa_stream[1] = st->iommu_mask[0];
		}
		if (st->iommu_count >= 2u && info->ipa_uc_stream[0] == 0) {
			info->ipa_uc_stream[0] = st->iommu_id[1];
			info->ipa_uc_stream[1] = st->iommu_mask[1];
		}
	}
	if ((st->kind & FDT_NODE_IMEM) && st->reg_count >= 1 && info->imem_base == 0) {
		info->imem_base = st->reg_base[0];
	}
	if (fdt_has_prefix(st->name, "ipa") && parent != NULL && (parent->kind & FDT_NODE_IMEM) &&
	    st->reg_count >= 1 && info->ipa_imem == 0) {
		uint64_t r = st->reg_base[0];
		uint64_t base = (parent->reg_count >= 1 && parent->reg_base[0] != 0) ? parent->reg_base[0] : info->imem_base;
		info->ipa_imem = (r < 0x100000ULL && base != 0) ? (base + r) : r;
	} else if ((st->kind & FDT_NODE_IMEM) && fdt_strstr(st->name, "imem") && st->reg_count >= 1 && info->ipa_imem == 0) {
		/* Vendor DT qcom,msm-imem sibling when no ipa-sram child is listed */
	}
	if (st->qcom_fw_name[0] != 0 && st->mem_region_phandle != 0) {
		const struct fdt_phandle_entry *re = fdt_find_phandle(st->mem_region_phandle);
		if (re != NULL && re->reg0 != 0) {
			if (fdt_streq(st->qcom_fw_name, "modem") && info->modem_memory == 0) {
				info->modem_memory = re->reg0;
				info->modem_memory_size = re->size0;
				info->has_modem = 1;
			} else if (fdt_streq(st->qcom_fw_name, "cdsp") && info->modem_buffer == 0) {
				info->modem_buffer = re->reg0;
			} else if (fdt_streq(st->qcom_fw_name, "adsp") && info->adsp_memory == 0) {
				info->adsp_memory = re->reg0;
				info->adsp_memory_size = re->size0;
				info->has_adsp = 1;
			} else if (fdt_streq(st->qcom_fw_name, "wpss") && info->wifi_dsp_memory == 0) {
				info->wifi_dsp_memory = re->reg0;
				info->wifi_dsp_memory_size = re->size0;
				info->has_wifi = 1;
			} else if (fdt_strstr(st->qcom_fw_name, "ipa_fws")) {
				if (info->modem_ipa_memory == 0) {
					info->modem_ipa_memory = re->reg0;
					info->modem_ipa_memory_size = re->size0;
				}
				if (info->modem_ipa_firmware[0] == 0) {
					fdt_copy_str(info->modem_ipa_firmware, sizeof(info->modem_ipa_firmware),
					    (const uint8_t *)st->qcom_fw_name, (uint32_t)str_len(st->qcom_fw_name));
				}
			}
		}
	}
	if ((st->kind & FDT_NODE_MODEM) && st->fw_name[0] != 0 && fdt_strstr(st->name, "ipa") &&
	    info->modem_ipa_firmware[0] == 0) {
		fdt_copy_str(info->modem_ipa_firmware, sizeof(info->modem_ipa_firmware),
		    (const uint8_t *)st->fw_name, (uint32_t)str_len(st->fw_name));
	}
	if ((st->kind & FDT_NODE_MODEM) && st->mem_region_phandle != 0 && info->modem_memory == 0 && !fdt_strstr(st->name, "ipa")) {
		const struct fdt_phandle_entry *re = fdt_find_phandle(st->mem_region_phandle);
		if (re != NULL && re->reg0 != 0) {
			info->modem_memory = re->reg0;
			info->modem_memory_size = re->size0;
		}
	}
	if ((st->kind & FDT_NODE_ADSP) && st->mem_region_phandle != 0 && info->adsp_memory == 0) {
		const struct fdt_phandle_entry *re = fdt_find_phandle(st->mem_region_phandle);
		if (re != NULL && re->reg0 != 0) {
			info->adsp_memory = re->reg0;
			info->adsp_memory_size = re->size0;
		}
	}

	/* Wi-Fi & Bluetooth */
	if (st->kind & FDT_NODE_WPSS) {
		if (st->mem_region_phandle != 0 && info->wifi_dsp_memory == 0) {
			const struct fdt_phandle_entry *re = fdt_find_phandle(st->mem_region_phandle);
			if (re != NULL && re->reg0 != 0) {
				info->wifi_dsp_memory = re->reg0;
				info->wifi_dsp_memory_size = re->size0;
			}
		}
		if (st->iommu_count >= 1u && info->wifi_stream[0] == 0) {
			info->wifi_stream[0] = st->iommu_id[0];
			info->wifi_stream[1] = st->iommu_mask[0];
		}
		if (st->gpio_pin[0] >= 0 && info->wifi_pin[0] < 0) {
			info->wifi_pin[0] = st->gpio_pin[0];
		}
	}
	if ((st->kind2 & FDT_NODE2_BT_DEV) && parent != NULL && (parent->kind2 & FDT_NODE2_UART_GENI) &&
	    parent->reg_count >= 1 && info->bt_se == 0) {
		info->bt_se = parent->reg_base[0];
		info->has_bt_uart = 1;
		info->bt_is_wcn6750 = st->is_wcn6750_bt || fdt_strstr(st->name, "wcn6750");
		for (unsigned i = 0; i < 6u; i++) {
			if (st->bt_supply_ph[i] != 0) {
				fdt_resolve_supply_name(b, struct_end, off_strings, size_strings, st->bt_supply_ph[i],
				    info->bt_supply[i], sizeof(info->bt_supply[i]));
			}
		}
		if (st->has_bt_reset) {
			const struct fdt_phandle_entry *ge = fdt_find_phandle(st->bt_reset_ph);
			if (ge != NULL && ge->spmi_bus_idx >= 0 && (uint32_t)ge->spmi_bus_idx < FDT_MAX_SPMI_BUSES &&
			    ge->spmi_slave >= 0 && st->bt_reset_pin >= 1u && st->bt_reset_pin <= 16u) {
				uint32_t bi = (uint32_t)ge->spmi_bus_idx;
				info->cand_bt_enable[bi] = (uint16_t)(((uint32_t)ge->spmi_slave << 8) |
				    (((ge->unit_addr >> 8) + st->bt_reset_pin - 1u) & 0xffu));
			} else if (st->bt_reset_pin <= 255u && info->wifi_pin[1] < 0) {
				info->wifi_pin[1] = (int16_t)st->bt_reset_pin;
			}
		}
		if (st->has_bt_sw && st->bt_sw_pin <= 255u) {
			info->bt_sw_ctrl = (int16_t)st->bt_sw_pin;
			if (info->wifi_pin[2] < 0) {
				info->wifi_pin[2] = (int16_t)st->bt_sw_pin;
			}
		}
	}
	if ((st->kind2 & FDT_NODE2_UART_GENI) && info->has_bt_uart && info->bt_se == st->reg_base[0] &&
	    parent != NULL && parent->unit_addr != 0 && info->bt_wrapper == 0) {
		info->bt_wrapper = parent->unit_addr;
	}

	/* SMMU streams */
	if ((st->kind & FDT_NODE_FASTRPC_SNS) && st->iommu_count >= 1u && info->sensors_stream[0] == 0) {
		info->sensors_stream[0] = st->iommu_id[0];
		info->sensors_stream[1] = st->iommu_mask[0];
	}
	if ((st->kind & FDT_NODE_AUDIO_ION) && st->iommu_count >= 1u && info->audio_stream[0] == 0) {
		info->audio_stream[0] = st->iommu_id[0];
		info->audio_stream[1] = st->iommu_mask[0];
	}
	if ((st->kind2 & FDT_NODE2_CAM_IFE_SMMU) && st->iommu_count >= 1u && info->camera_stream[0] == 0) {
		info->camera_stream[0] = st->iommu_id[0];
		info->camera_stream[1] = st->iommu_mask[0];
	}

	fdt_commit_zap(info, st);
	if (parent != NULL && (parent->kind & FDT_NODE_QFPROM) && fdt_strstr(st->name, "gpu") && st->unit_addr != 0) {
		/* (the driver reads eight bits from the sixth on: another chip's bin, kept otherwise, is not read at all) */
		if (fdt_strstr(st->name, "speed") && st->has_fuse_bits && st->fuse_bits[0] == 5u && st->fuse_bits[1] == 8u) {
			info->gpu_tree_speed_fuse = st->unit_addr;
		} else if (fdt_strstr(st->name, "gaming")) {
			info->gpu_tree_gaming_fuse = st->unit_addr;
		}
	}

	/* Clocks, Display, Panel Backlight, Adreno, TSENS */
	if ((st->kind & FDT_NODE_GCC) && st->reg_count >= 1 && info->clocks_gcc == 0) {
		info->clocks_gcc = st->reg_base[0];
	}
	if ((st->kind & FDT_NODE_DISPCC) && st->reg_count >= 1 && info->clocks_dispcc == 0) {
		info->clocks_dispcc = st->reg_base[0];
	}
	if ((st->kind & FDT_NODE_DSI_CTRL) && st->reg_count >= 1 && info->backlight_dsi == 0) {
		info->backlight_dsi = fdt_reg_named(st, "dsi_ctrl", 0);
	}
	if ((st->kind & FDT_NODE_MDP) && st->reg_count >= 1 && info->display_intf == 0) {
		uint64_t intf = fdt_reg_named(st, "mdp_intf_base", 0xffffffffu);
		if (intf != 0) {
			info->display_intf = intf;
		}
	}
	if (st->is_panel && info->backlight_type == 0) {
		if (st->panel_bl_dcs) {
			info->backlight_type = 1;
			info->backlight_video_mode = (uint8_t)(st->panel_video_mode ? 1u : 0u);
			info->backlight_min = st->has_bl_min && st->panel_bl_min > 0 ? st->panel_bl_min : 1u;
			info->backlight_max = st->has_bl_max && st->panel_bl_max > info->backlight_min ? st->panel_bl_max : 255u;
			info->backlight_restore = st->has_bl_init ? st->panel_bl_init :
			    (info->backlight_min + (info->backlight_max - info->backlight_min) / 2u);
			info->backlight_bytes = (uint8_t)(info->backlight_max > 255u ? 2u : 1u);
			info->backlight_lsb_first = (uint8_t)((info->backlight_bytes == 2u && !st->panel_bl_inv_dbv) ? 1u : 0u);
		} else {
			info->backlight_type = 2;
		}
	}
	if (st->kind & FDT_NODE_ADRENO_GPU) {
		fdt_commit_gpu(info, st);
	}
	if ((st->kind & FDT_NODE_ADRENO_GMU) && st->reg_count >= 1 && info->adreno_gmu == 0) {
		info->adreno_gmu = fdt_reg_named(st, "kgsl_gmu_reg", 0);
		info->adreno_pdc = fdt_reg_named(st, "kgsl_gmu_pdc_cfg", 1);
	}
	if ((st->kind & FDT_NODE_ADRENO_GPUCC) && st->reg_count >= 1 && info->adreno_gpucc == 0) {
		info->adreno_gpucc = st->reg_base[0];
	}
	if ((st->kind & FDT_NODE_ADRENO_SMMU) && st->reg_count >= 1 && info->adreno_smmu == 0) {
		info->adreno_smmu = st->reg_base[0];
	}
	if ((st->kind & FDT_NODE_QFPROM) && st->reg_count >= 1 && info->adreno_qfprom == 0) {
		info->adreno_qfprom = st->reg_base[0];
	}
	if ((st->kind2 & FDT_NODE2_TSENS) && st->reg_count >= 1 && info->thermal_tsens_count < 8u) {
		uint64_t tm = fdt_reg_named(st, "tsens_tm_physical", 0);
		if (tm != 0) {
			int dup = 0;
			for (uint32_t i = 0; i < info->thermal_tsens_count; i++) {
				if (info->thermal_tsens[i] == tm) {
					dup = 1;
					break;
				}
			}
			if (!dup) {
				info->thermal_tsens[info->thermal_tsens_count++] = tm;
			}
		}
	}

	/* LPASS, Mic, Speaker, Haptic */
	if ((st->kind2 & FDT_NODE2_TX_MACRO) && st->reg_count >= 1 && info->lpass_tx_macro == 0) {
		info->lpass_tx_macro = st->reg_base[0];
	}
	if ((st->kind2 & FDT_NODE2_VA_MACRO) && st->reg_count >= 1 && info->lpass_va_macro == 0) {
		info->lpass_va_macro = st->reg_base[0];
	}
	if ((st->kind2 & FDT_NODE2_SWR_MSTR) && info->lpass_tx_swr == 0) {
		if (st->swrm_io_base != 0) {
			info->lpass_tx_swr = st->swrm_io_base;
		} else if (st->reg_count >= 1) {
			info->lpass_tx_swr = st->reg_base[0];
		}
		if (st->swrm_hctl != 0) {
			info->lpass_tx_swr_hctl = st->swrm_hctl;
		}
	}
	if ((st->kind2 & FDT_NODE2_LPI_PINCTRL) && st->reg_count >= 1 && info->lpass_lpi == 0) {
		info->lpass_lpi = st->reg_base[0];
		info->lpass_lpi_slew = st->lpi_slew;
	}
	if (st->wcd_rst_phandle != 0 && info->mic_codec_reset < 0) {
		const struct fdt_phandle_entry *re = fdt_find_phandle(st->wcd_rst_phandle);
		if (re != NULL) {
			/* Look up pinctrl-0 inside the reset node via its subtree */
			int16_t pbuf[4] = { -1, -1, -1, -1 };
			uint32_t pc = 0;
			fdt_inspect_subtree(b, struct_end, off_strings, size_strings, re->node_off, NULL, 0,
			    pbuf, 4u, &pc, NULL);
			if (pc > 0 && pbuf[0] >= 0) {
				info->mic_codec_reset = pbuf[0];
			}
		}
	}
	if (st->has_mi2s && st->pinctrl0_count == 4u && !info->has_speaker_pins) {
		int16_t pbuf[4] = { -1, -1, -1, -1 };
		int ok = 1;

		for (uint32_t i = 0; i < 4u; i++) {
			const struct fdt_phandle_entry *pe = fdt_find_phandle(st->pinctrl0_ph[i]);
			int16_t tmp[4] = { -1, -1, -1, -1 };
			uint32_t pc = 0;
			if (pe != NULL) {
				fdt_inspect_subtree(b, struct_end, off_strings, size_strings, pe->node_off,
				    NULL, 0, tmp, 4u, &pc, NULL);
			}
			if (pc == 0 || tmp[0] < 0) {
				ok = 0;
				break;
			}
			pbuf[i] = tmp[0];
		}
		if (ok && (st->mi2s_rx == 1u || st->mi2s_rx == 2u) &&
		    (st->mi2s_tx == 1u || st->mi2s_tx == 2u) && st->mi2s_rx != st->mi2s_tx) {
			info->speaker_pins[0] = pbuf[0];
			info->speaker_pins[1] = pbuf[1];
			info->speaker_pins[2] = pbuf[1u + st->mi2s_tx];
			info->speaker_pins[3] = pbuf[1u + st->mi2s_rx];
			info->has_speaker_pins = 1;
		}
	}
	if ((st->kind2 & FDT_NODE2_HAPTIC) && !info->has_haptic) {
		int16_t sda = -1, scl = -1;
		if (parent != NULL && (parent->kind2 & FDT_NODE2_I2C_GPIO)) {
			sda = parent->gpio_pin[0];
			scl = parent->gpio_pin[1];
		} else if (parent != NULL && (parent->kind2 & FDT_NODE2_I2C_GENI)) {
			int16_t pbuf[4] = { -1, -1, -1, -1 };
			uint32_t pc = 0;
			for (uint32_t i = 0; i < parent->pinctrl0_count && pc < 4u; i++) {
				const struct fdt_phandle_entry *pe = fdt_find_phandle(parent->pinctrl0_ph[i]);
				if (pe != NULL) {
					fdt_inspect_subtree(b, struct_end, off_strings, size_strings, pe->node_off,
					    NULL, 0, pbuf, 4u, &pc, NULL);
				}
			}
			if (pc >= 2u) {
				sda = pbuf[0];
				scl = pbuf[1];
			}
		}
		if (sda >= 0 && scl >= 0 && st->gpio_pin[1] >= 0 && st->gpio_pin[0] >= 0) {
			info->has_haptic = 1;
			info->haptic_sda = sda;
			info->haptic_scl = scl;
			info->haptic_reset = st->gpio_pin[1];
			info->haptic_irq = st->gpio_pin[0];
		}
	}

	/* Direct I2C IMU or FT5x06 on i2c-gpio */
	if (parent != NULL && (parent->kind2 & FDT_NODE2_I2C_GPIO) &&
	    parent->gpio_pin[0] >= 0 && parent->gpio_pin[1] >= 0 && st->reg_count >= 1) {
		if ((st->kind2 & FDT_NODE2_IMU_LSM6DSO) && info->imu_kind == 0) {
			info->imu_kind = 1;
			info->imu_sda = parent->gpio_pin[0];
			info->imu_scl = parent->gpio_pin[1];
			info->imu_irq = st->gpio_pin[0];
			info->imu_address = (uint8_t)st->reg_base[0];
		} else if ((st->kind2 & FDT_NODE2_IMU_BMI160) && info->imu_kind == 0) {
			info->imu_kind = 2;
			info->imu_sda = parent->gpio_pin[0];
			info->imu_scl = parent->gpio_pin[1];
			info->imu_irq = st->gpio_pin[0];
			info->imu_address = (uint8_t)st->reg_base[0];
		} else if ((st->kind2 & FDT_NODE2_TOUCH_FT5X06) && !info->has_touch_i2c) {
			info->has_touch_i2c = 1;
			info->touch_i2c_sda = parent->gpio_pin[0];
			info->touch_i2c_scl = parent->gpio_pin[1];
			info->touch_i2c_irq = st->gpio_pin[0];
			info->touch_i2c_reset = st->gpio_pin[1];
			info->touch_i2c_address = (uint8_t)st->reg_base[0];
			info->touch_i2c_max_x = st->max_x ? st->max_x : 1080u;
			info->touch_i2c_max_y = st->max_y ? st->max_y : 2400u;
		}
	}

	/* SPI Touchscreen under QUP GENI SPI */
	if (parent != NULL && (parent->kind2 & FDT_NODE2_SPI_GENI) && st->has_spi_max_freq &&
	    st->touch_maker_mask != 0 && parent->reg_count >= 1 && info->touch_kind == 0) {
		int16_t t_irq = st->t_irq >= 0 ? st->t_irq : st->gpio_pin[0];
		int16_t t_reset = st->t_reset >= 0 ? st->t_reset : st->gpio_pin[1];

		if (t_irq >= 0 && (t_reset >= 0 || (st->touch_maker_mask & (1 << 2)))) {
			int16_t found_pins[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
			int16_t spi_lanes[4] = { -1, -1, -1, -1 };
			uint32_t pc = 0;

			for (uint32_t i = 0; i < parent->pinctrl0_count; i++) {
				const struct fdt_phandle_entry *pe = fdt_find_phandle(parent->pinctrl0_ph[i]);
				if (pe != NULL) {
					fdt_inspect_subtree(b, struct_end, off_strings, size_strings, pe->node_off,
					    NULL, 0, found_pins, 8u, &pc, spi_lanes);
				}
			}
			int lanes_ok = (spi_lanes[0] >= 0 && spi_lanes[1] >= 0 && spi_lanes[2] >= 0 && spi_lanes[3] >= 0);
			if (!lanes_ok && pc == 4u) {
				/* Sort 4 pins ascending cleanly */
				for (uint32_t i = 0; i < 4u; i++) {
					for (uint32_t j = i + 1u; j < 4u; j++) {
						if (found_pins[j] < found_pins[i]) {
							int16_t tmp = found_pins[i];
							found_pins[i] = found_pins[j];
							found_pins[j] = tmp;
						}
					}
				}
				for (uint32_t i = 0; i < 4u; i++) {
					spi_lanes[i] = found_pins[i];
				}
				lanes_ok = 1;
			}
			if (lanes_ok) {
				info->touch_se = parent->reg_base[0];
				for (uint32_t i = 0; i < 4u; i++) {
					info->touch_pins[i] = spi_lanes[i];
				}
				info->touch_irq = t_irq;
				info->touch_reset = t_reset;
				info->touch_avdd = st->t_avdd;
				info->touch_max_x = st->max_x;
				info->touch_max_y = st->max_y;
				if (st->has_novatek_reg) {
					info->touch_novatek_reg[0] = st->novatek_reg[0];
					info->touch_novatek_reg[1] = st->novatek_reg[1];
				}
				if (st->supply_ph[0] != 0) {
					fdt_resolve_supply_name(b, struct_end, off_strings, size_strings, st->supply_ph[0],
					    info->touch_io_supply, sizeof(info->touch_io_supply));
				}
				if (st->supply_ph[1] != 0) {
					fdt_resolve_supply_name(b, struct_end, off_strings, size_strings, st->supply_ph[1],
					    info->touch_analog_supply, sizeof(info->touch_analog_supply));
				}
				/*
				 * Which driver begins: each goes on to the others when its own chip is not there (bsd/dev/board/core/
				 * drivers.c, darwin_touch_absent()). A Goodix or a FocalTech is one driver's, touch-goodix; a Synaptics
				 * or a Novatek the other's, touch-spi. One maker named alone gets the driver of that one.
				 */
				if (st->touch_maker_mask == (1 << 0 | 1 << 1)) {
					info->touch_kind = 1; /* touch-goodix */
				} else if ((st->touch_maker_mask & (st->touch_maker_mask - 1)) != 0 || (st->touch_maker_mask & (1 << 2))) {
					info->touch_kind = 4; /* touch-spi */
				} else if (st->touch_maker_mask & (1 << 0)) {
					info->touch_kind = 1; /* touch-goodix */
				} else if (st->touch_maker_mask & (1 << 1)) {
					info->touch_kind = 2; /* touch-ft3658u */
				} else if (st->touch_maker_mask & (1 << 3)) {
					info->touch_kind = 3; /* touch-synaptics */
				}
			}
		}
	}
}

static void
fdt_match_compatible(struct fdt_node_state *st, const uint8_t *pval, uint32_t plen)
{
	if (fdt_compat_has(pval, plen, "arm,psci", 0)) {
		st->kind |= FDT_NODE_PSCI;
	}
	if (fdt_compat_has(pval, plen, "arm,gic-v3", 1)) {
		st->kind |= FDT_NODE_GICV3;
	}
	if (fdt_compat_has(pval, plen, "qcom,ufshc", 0) || fdt_compat_has(pval, plen, "jedec,ufs", 0) ||
	    fdt_compat_has(pval, plen, "-ufshci", 0) || fdt_compat_has(pval, plen, "exynos-ufs", 0)) {
		st->kind |= FDT_NODE_UFSHC;
	}
	if (fdt_compat_has(pval, plen, "arm,pl011", 1)) {
		st->kind |= FDT_NODE_PL011;
	}
	if (fdt_compat_has(pval, plen, "qcom,cpufreq-hw", 0) || fdt_compat_has(pval, plen, "qcom,cpufreq-epss", 0) ||
	    fdt_compat_has(pval, plen, "-cpufreq-epss", 0) || fdt_compat_has(pval, plen, "-cpufreq-hw", 0)) {
		st->kind |= FDT_NODE_CPUFREQ;
		if (fdt_compat_has(pval, plen, "epss", 0)) {
			st->cpufreq_is_epss = 1;
		}
	}
	if (fdt_compat_has(pval, plen, "-tlmm", 0) || (fdt_compat_has(pval, plen, "-pinctrl", 0) &&
	    !fdt_compat_has(pval, plen, "lpi", 0) && !fdt_compat_has(pval, plen, "msm-cdc", 0))) {
		st->kind |= FDT_NODE_TLMM;
	}
	if (fdt_compat_has(pval, plen, "virtio,mmio", 1)) {
		st->kind |= FDT_NODE_VIRTIO;
	}
	if (fdt_compat_has(pval, plen, "qcom,mss", 0) || fdt_compat_has(pval, plen, "qcom,mpss", 0) ||
	    fdt_compat_has(pval, plen, "-mpss-pas", 0) || fdt_compat_has(pval, plen, "-modem-pas", 0) ||
	    fdt_compat_has(pval, plen, "modem-pas", 0) || fdt_compat_has(pval, plen, "ipa_fws", 0)) {
		st->kind |= FDT_NODE_MODEM;
	}
	if (fdt_compat_has(pval, plen, "qcom,smmu", 0) || fdt_compat_has(pval, plen, "arm,smmu", 0) ||
	    fdt_compat_has(pval, plen, "kgsl-smmu", 0) || fdt_compat_has(pval, plen, "-smmu", 0) ||
	    fdt_compat_has(pval, plen, "arm,mmu-500", 1)) {
		if (fdt_strstr(st->name, "kgsl") || fdt_strstr(st->name, "gpu") ||
		    fdt_compat_has(pval, plen, "kgsl-smmu", 0)) {
			st->kind |= FDT_NODE_ADRENO_SMMU;
		} else {
			st->kind |= FDT_NODE_SMMU_APPS;
		}
	}
	if (fdt_compat_has(pval, plen, "qcom,tcsr-mutex", 0)) {
		st->kind |= FDT_NODE_TCSR_MUTEX;
	}
	if (fdt_compat_has(pval, plen, "qcom,smem", 1)) {
		st->kind |= FDT_NODE_SMEM;
	}
	if (fdt_compat_has(pval, plen, "qcom,cmd-db", 1)) {
		st->kind |= FDT_NODE_CMD_DB;
	}
	if (fdt_compat_has(pval, plen, "qcom,rpmh-rsc", 1)) {
		st->kind |= FDT_NODE_RPMH_RSC;
	}
	if (fdt_compat_has(pval, plen, "qcom,qmp-mbox", 0) || fdt_compat_has(pval, plen, "qcom,aop-qmp", 0) ||
	    fdt_compat_has(pval, plen, "aoss-qmp", 0)) {
		st->kind |= FDT_NODE_AOSS;
	}
	if (fdt_compat_has(pval, plen, "qcom,ipcc", 0)) {
		st->kind |= FDT_NODE_IPCC;
	}
	if (fdt_compat_has(pval, plen, "spmi-pmic-arb", 0)) {
		st->kind |= FDT_NODE_SPMI;
	}
	if (fdt_compat_has(pval, plen, "qcom,spmi-pmic", 1)) {
		st->kind2 |= FDT_NODE2_SPMI_PMIC;
	}
	if (fdt_compat_has(pval, plen, "qcom,qpnp-power-on", 1) ||
	    (fdt_compat_has(pval, plen, "qcom,pm", 0) && fdt_compat_has(pval, plen, "-pon", 0))) {
		st->kind2 |= FDT_NODE2_PMIC_PON;
	}
	if (fdt_compat_has(pval, plen, "qcom,qpnp-rtc", 1)) {
		st->kind2 |= FDT_NODE2_QPNP_RTC;
	} else if (fdt_compat_has(pval, plen, "qcom,pm", 0) && fdt_compat_has(pval, plen, "-rtc", 0)) {
		st->kind2 |= FDT_NODE2_PMIC_RTC;
	}
	if (fdt_compat_has(pval, plen, "qcom,pm8350c-flash-led", 1)) {
		st->kind2 |= FDT_NODE2_PMIC_FLASH;
	}
	if (fdt_compat_has(pval, plen, "qcom,spmi-temp-alarm", 1)) {
		st->kind2 |= FDT_NODE2_PMIC_TEMP;
	}
	if (fdt_compat_has(pval, plen, "gpio-keys", 1)) {
		st->kind2 |= FDT_NODE2_GPIO_KEYS;
	}
	if (fdt_compat_has(pval, plen, "arm,scmi", 1)) {
		st->kind2 |= FDT_NODE2_SCMI;
	}
	if (fdt_compat_has(pval, plen, "qcom,ipa", 1) || fdt_compat_has(pval, plen, "-ipa", 0)) {
		if (!fdt_strstr(st->name, "fw") && !fdt_compat_has(pval, plen, "ipa_fws", 0)) {
			st->kind |= FDT_NODE_IPA;
		}
	}
	if (fdt_compat_has(pval, plen, "qcom,imem", 0) || fdt_compat_has(pval, plen, "qcom,msm-imem", 0) ||
	    fdt_compat_has(pval, plen, "-imem", 0) || fdt_compat_has(pval, plen, "syscon", 1)) {
		if (fdt_strstr(st->name, "imem") || fdt_strstr(st->name, "sram")) {
			st->kind |= FDT_NODE_IMEM;
		}
	}
	if ((fdt_compat_has(pval, plen, "qcom,lpass", 0) && fdt_compat_has(pval, plen, "pas", 0)) ||
	    fdt_compat_has(pval, plen, "-adsp-pas", 0) || fdt_compat_has(pval, plen, "-adsp-pil", 0) ||
	    fdt_compat_has(pval, plen, "-lpass-pas", 0)) {
		st->kind |= FDT_NODE_ADSP;
	}
	if ((fdt_compat_has(pval, plen, "qcom,fastrpc", 0) && (fdt_strstr(st->name, "sensors") || fdt_strstr(st->name, "sdsp"))) ||
	    fdt_compat_has(pval, plen, "qcom,msm-fastrpc-compute-cb", 1)) {
		st->kind |= FDT_NODE_FASTRPC_SNS;
	}
	if (fdt_compat_has(pval, plen, "qcom,msm-audio-ion", 0)) {
		st->kind |= FDT_NODE_AUDIO_ION;
	}
	if (fdt_compat_has(pval, plen, "qcom,wpss", 0) || fdt_compat_has(pval, plen, "-wpss", 0) ||
	    fdt_compat_has(pval, plen, "qcom,wcn6750", 0) || fdt_compat_has(pval, plen, "-wcn6750", 0)) {
		if (!fdt_compat_has(pval, plen, "-bt", 0)) {
			st->kind |= FDT_NODE_WPSS;
		}
	}
	if (fdt_compat_has(pval, plen, "qcom,spi-geni", 0) || fdt_compat_has(pval, plen, "qcom,geni-spi", 0)) {
		st->kind2 |= FDT_NODE2_SPI_GENI;
	}
	if (fdt_compat_has(pval, plen, "qcom,i2c-geni", 0) || fdt_compat_has(pval, plen, "qcom,geni-i2c", 0)) {
		st->kind2 |= FDT_NODE2_I2C_GENI;
	}
	if (fdt_compat_has(pval, plen, "qcom,msm-geni-serial-hs", 1) || fdt_compat_has(pval, plen, "qcom,geni-uart", 1)) {
		st->kind2 |= FDT_NODE2_UART_GENI;
	}
	if (fdt_compat_has(pval, plen, "bluetooth", 0) || fdt_compat_has(pval, plen, "-bt", 0)) {
		st->kind2 |= FDT_NODE2_BT_DEV;
		if (fdt_compat_has(pval, plen, "wcn6750", 0)) {
			st->is_wcn6750_bt = 1;
		}
	}
	if (fdt_compat_has(pval, plen, "qcom,tx-macro", 0)) {
		st->kind2 |= FDT_NODE2_TX_MACRO;
	}
	if (fdt_compat_has(pval, plen, "qcom,va-macro", 0)) {
		st->kind2 |= FDT_NODE2_VA_MACRO;
	}
	if (fdt_compat_has(pval, plen, "qcom,swr-mstr", 0)) {
		st->kind2 |= FDT_NODE2_SWR_MSTR;
	}
	if (fdt_compat_has(pval, plen, "qcom,lpi-pinctrl", 0)) {
		st->kind2 |= FDT_NODE2_LPI_PINCTRL;
	}
	if (fdt_compat_has(pval, plen, "awinic,aw8697", 0) || fdt_compat_has(pval, plen, "awinic,aw86927", 0) ||
	    fdt_strstr(st->name, "awinic_haptic")) {
		st->kind2 |= FDT_NODE2_HAPTIC;
	}
	if (fdt_compat_has(pval, plen, "qcom,gcc", 0) || fdt_compat_has(pval, plen, "-gcc", 0)) {
		st->kind |= FDT_NODE_GCC;
		if (fdt_compat_has(pval, plen, "yupik", 0) || fdt_compat_has(pval, plen, "sc7280", 0) ||
		    fdt_compat_has(pval, plen, "sm7325", 0)) {
			st->is_yupik_gcc = 1;
		}
	}
	if (fdt_compat_has(pval, plen, "qcom,dispcc", 0) || fdt_compat_has(pval, plen, "-dispcc", 0)) {
		st->kind |= FDT_NODE_DISPCC;
	}
	if (fdt_compat_has(pval, plen, "qcom,mdss-dsi-ctrl", 1)) {
		st->kind |= FDT_NODE_DSI_CTRL;
	}
	if (fdt_compat_has(pval, plen, "qcom,mdss-mdp", 0) || fdt_compat_has(pval, plen, "qcom,dpu", 0)) {
		st->kind |= FDT_NODE_MDP;
	}
	if (fdt_compat_has(pval, plen, "qcom,kgsl-3d0", 1) ||
	    (fdt_compat_has(pval, plen, "qcom,adreno", 0) && !fdt_compat_has(pval, plen, "gmu", 0))) {
		st->kind |= FDT_NODE_ADRENO_GPU;
		if (st->gpu_chipid == 0) {
			st->gpu_chipid = fdt_adreno_chip(pval, plen);
		}
	}
	if (fdt_compat_has(pval, plen, "qcom,gmu", 0) || fdt_compat_has(pval, plen, "qcom,kgsl-gmu", 0) ||
	    fdt_compat_has(pval, plen, "-gmu", 0)) {
		st->kind |= FDT_NODE_ADRENO_GMU;
	}
	if (fdt_compat_has(pval, plen, "qcom,gpucc", 0) || fdt_compat_has(pval, plen, "-gpucc", 0)) {
		st->kind |= FDT_NODE_ADRENO_GPUCC;
	}
	if (fdt_compat_has(pval, plen, "qcom,qfprom", 0)) {
		st->kind |= FDT_NODE_QFPROM;
	}
	if (fdt_compat_has(pval, plen, "qcom,tsens", 0)) {
		st->kind2 |= FDT_NODE2_TSENS;
	}
	if (fdt_compat_has(pval, plen, "i2c-gpio", 1)) {
		st->kind2 |= FDT_NODE2_I2C_GPIO;
	}
	if (fdt_compat_has(pval, plen, "st,lsm6dso", 0)) {
		st->kind2 |= FDT_NODE2_IMU_LSM6DSO;
	}
	if (fdt_compat_has(pval, plen, "bosch,bmi160", 1)) {
		st->kind2 |= FDT_NODE2_IMU_BMI160;
	}
	if (fdt_compat_has(pval, plen, "focaltech,ft5x06", 0) || fdt_compat_has(pval, plen, "edt,edt-ft5x06", 0)) {
		st->kind2 |= FDT_NODE2_TOUCH_FT5X06;
	}
	if (fdt_compat_has(pval, plen, "goodix,gt", 0)) {
		st->touch_maker_mask |= 1 << 0;
	}
	if (fdt_compat_has(pval, plen, "focaltech,ft", 0) && !fdt_compat_has(pval, plen, "ft5x06", 0)) {
		st->touch_maker_mask |= 1 << 1;
	}
	if (fdt_compat_has(pval, plen, "xiaomi,m20-spi", 1)) {
		st->touch_maker_mask |= 1 << 0 | 1 << 1;        /* (Xiaomi's: a Goodix or a FocalTech, which the phone's straps say) */
	}
	if (fdt_compat_has(pval, plen, "novatek,", 0)) {
		st->touch_maker_mask |= 1 << 2;
	}
	if (fdt_compat_has(pval, plen, "syna,", 0) || fdt_compat_has(pval, plen, "synaptics,", 0)) {
		st->touch_maker_mask |= 1 << 3;
	}
	if (fdt_compat_has(pval, plen, "cortex-a53", 0) || fdt_compat_has(pval, plen, "cortex-a55", 0) ||
	    fdt_compat_has(pval, plen, "cortex-a510", 0) || fdt_compat_has(pval, plen, "cortex-a520", 0)) {
		st->small_cpu = 1;
	}
}

static void
fdt_parse_prop(const uint8_t *b, uint32_t struct_end, uint32_t off_strings, uint32_t size_strings,
    struct uefi_fdt_info *info, struct fdt_node_state *stack, int depth,
    const char *pname, const uint8_t *pval, uint32_t plen, int pass)
{
	struct fdt_node_state *st = &stack[depth - 1];
	uint32_t pac = (depth >= 2) ? stack[depth - 2].child_ac : 2u;
	uint32_t psc = (depth >= 2) ? stack[depth - 2].child_sc : 2u;

	(void)b;
	(void)struct_end;
	(void)off_strings;
	(void)size_strings;

	if (fdt_streq(pname, "#address-cells") && plen == 4u) {
		st->child_ac = fdt_be32(pval);
		return;
	}
	if (fdt_streq(pname, "#size-cells") && plen == 4u) {
		st->child_sc = fdt_be32(pval);
		return;
	}
	if (fdt_streq(pname, "status")) {
		if (fdt_compat_has(pval, plen, "disabled", 1)) {
			st->status_disabled = 1;
		}
		return;
	}
	if ((fdt_streq(pname, "phandle") || fdt_streq(pname, "linux,phandle")) && plen == 4u) {
		st->phandle = fdt_be32(pval);
		return;
	}
	if (depth == 1 && fdt_streq(pname, "model")) {
		fdt_copy_str(info->model, sizeof(info->model), pval, plen);
		return;
	}
	if (depth == 1 && fdt_streq(pname, "compatible")) {
		uint32_t i = 0;
		while (i < plen) {
			uint32_t end = i;
			const char *toks = (const char *)(pval + i);
			while (end < plen && pval[end] != 0) {
				end++;
			}
			if (end == plen || end == i) {
				break;
			}
			if (fdt_has_prefix(toks, "qcom,") && toks[5] != 0) {
				fdt_copy_str(info->soc, sizeof(info->soc),
				    (const uint8_t *)(toks + 5), end - i - 5u);
			} else if (info->soc[0] == 0) {
				const char *comma = toks;
				for (uint32_t j = 0; j < end - i; j++) {
					if (toks[j] == ',') {
						comma = toks + j + 1;
						break;
					}
				}
				fdt_copy_str(info->soc, sizeof(info->soc),
				    (const uint8_t *)comma, (uint32_t)(end - i - (uint32_t)(comma - toks)));
			}
			i = end + 1u;
		}
		return;
	}
	if (fdt_streq(pname, "device_type")) {
		if (fdt_compat_has(pval, plen, "cpu", 1)) {
			st->kind |= FDT_NODE_CPU;
		}
		return;
	}
	if (fdt_streq(pname, "compatible")) {
		fdt_match_compatible(st, pval, plen);
		if (pass == 1 && (st->kind2 & FDT_NODE2_SPMI_PMIC)) {
			const char *pn = st->name;
			char tmp[20];
			const char *at = NULL;
			for (const char *c = st->name; *c && *c != '@'; c++) {
				if (*c == ',') {
					pn = c + 1;
				}
			}
			for (uint32_t i = 0; i + 1 < sizeof(tmp) && pn[i] && pn[i] != '@'; i++) {
				tmp[i] = pn[i];
				tmp[i + 1] = 0;
			}
			if (fdt_streq(tmp, "pmic")) {
				uint32_t i = 0;
				while (i < plen) {
					uint32_t end = i;
					const char *item = (const char *)(pval + i);
					while (end < plen && pval[end] != 0) {
						end++;
					}
					if (end == plen || end == i) {
						break;
					}
					if (!fdt_streq(item, "qcom,spmi-pmic")) {
						const char *comma = item;
						for (uint32_t j = 0; j < end - i; j++) {
							if (item[j] == ',') {
								comma = item + j + 1;
								break;
							}
						}
						at = comma;
						break;
					}
					i = end + 1u;
				}
			}
			fdt_copy_upper(st->pmic_name, sizeof(st->pmic_name), at != NULL ? at : tmp);
		}
		return;
	}
	if (fdt_streq(pname, "method")) {
		if (fdt_compat_has(pval, plen, "hvc", 1)) {
			st->psci_hvc = 1;
		}
	} else if (fdt_streq(pname, "redistributor-stride") && (plen == 4u || plen == 8u)) {
		st->redist_stride = fdt_cells(pval, plen / 4u);
	} else if (fdt_streq(pname, "qcom,ee") && plen == 4u) {
		st->spmi_ee = fdt_be32(pval);
	} else if (fdt_streq(pname, "qcom,bus-id") && plen == 4u) {
		st->spmi_bus = fdt_be32(pval);
		st->has_spmi_bus_prop = 1;
	} else if (fdt_streq(pname, "qcom,tcs-offset") && plen == 4u) {
		st->rpmh_tcs_offset = fdt_be32(pval);
	} else if (fdt_streq(pname, "qcom,freq-domain") && plen >= 4u) {
		st->freq_domain_idx = fdt_be32(pval + (plen >= 8u ? 4u : 0u));
		st->has_freq_domain = 1;
	} else if (fdt_streq(pname, "capacity-dmips-mhz") && plen == 4u) {
		st->cpu_capacity = fdt_be32(pval);
	} else if (fdt_streq(pname, "shmem") && plen >= 4u) {
		st->shmem_phandle = fdt_be32(pval);
	} else if (fdt_streq(pname, "mboxes") && plen >= 8u) {
		st->mbox_phandle = fdt_be32(pval);
		st->mbox_chan = fdt_be32(pval + 4u);
		st->has_mbox = 1;
	} else if (fdt_streq(pname, "memory-region") && plen >= 4u) {
		st->mem_region_phandle = fdt_be32(pval);
	} else if (fdt_streq(pname, "pinctrl-0") && plen >= 4u) {
		for (uint32_t off = 0; off + 4u <= plen && st->pinctrl0_count < 8u; off += 4u) {
			st->pinctrl0_ph[st->pinctrl0_count++] = fdt_be32(pval + off);
		}
	} else if (fdt_streq(pname, "label") && plen > 1u) {
		fdt_copy_str(st->label_str, sizeof(st->label_str), pval, plen);
		if (fdt_streq(st->label_str, "adsprpc-smd")) {
			st->kind |= FDT_NODE_FASTRPC_SNS;
		}
	} else if (fdt_streq(pname, "qcom,firmware-name") && plen > 1u) {
		fdt_copy_str(st->qcom_fw_name, sizeof(st->qcom_fw_name), pval, plen);
	} else if (fdt_streq(pname, "firmware-name") && plen > 1u) {
		fdt_copy_fw_stem(st->fw_name, sizeof(st->fw_name), pval, plen);
	} else if (fdt_streq(pname, "touchscreen-size-x") && plen == 4u) {
		st->max_x = fdt_be32(pval);
	} else if (fdt_streq(pname, "touchscreen-size-y") && plen == 4u) {
		st->max_y = fdt_be32(pval);
	} else if (fdt_streq(pname, "hwlocks") && plen >= 8u) {
		st->hwlock_phandle = fdt_be32(pval);
		st->hwlock_idx = fdt_be32(pval + 4u);
		st->has_hwlock = 1;
	} else if (fdt_streq(pname, "linux,code") && plen == 4u) {
		st->linux_code = fdt_be32(pval);
		st->has_linux_code = 1;
	} else if (fdt_streq(pname, "qcom,wcd-rst-gpio-node") && plen >= 4u) {
		st->wcd_rst_phandle = fdt_be32(pval);
	} else if (fdt_streq(pname, "swrm-io-base") && plen >= 4u) {
		st->swrm_io_base = fdt_cells(pval, plen >= 8u ? 2u : 1u);
	} else if (fdt_streq(pname, "qcom,swrm-hctl-reg") && plen >= 4u) {
		st->swrm_hctl = fdt_cells(pval, plen >= 8u ? 2u : 1u);
	} else if (fdt_streq(pname, "qcom,slew-reg") && plen >= 4u) {
		st->lpi_slew = fdt_cells(pval, plen >= 8u ? 2u : 1u);
	} else if (fdt_streq(pname, "qcom,msm-mi2s-rx-lines") && plen == 4u) {
		st->mi2s_rx = fdt_be32(pval);
		st->has_mi2s |= 1;
	} else if (fdt_streq(pname, "qcom,msm-mi2s-tx-lines") && plen == 4u) {
		st->mi2s_tx = fdt_be32(pval);
		st->has_mi2s |= 2;
	} else if (fdt_streq(pname, "qcom,mdss-dsi-panel-type") && plen > 1u) {
		st->is_panel = 1;
		if (fdt_compat_has(pval, plen, "dsi_video_mode", 1)) {
			st->panel_video_mode = 1;
		}
	} else if (fdt_streq(pname, "qcom,mdss-dsi-bl-pmic-control-type") && plen > 1u) {
		if (fdt_compat_has(pval, plen, "bl_ctrl_dcs", 1)) {
			st->panel_bl_dcs = 1;
		}
	} else if (fdt_streq(pname, "qcom,mdss-dsi-bl-min-level") && plen == 4u) {
		st->panel_bl_min = fdt_be32(pval);
		st->has_bl_min = 1;
	} else if (fdt_streq(pname, "qcom,mdss-dsi-bl-max-level") && plen == 4u) {
		st->panel_bl_max = fdt_be32(pval);
		st->has_bl_max = 1;
	} else if (fdt_streq(pname, "qcom,mdss-brightness-init-level") && plen == 4u) {
		st->panel_bl_init = fdt_be32(pval);
		st->has_bl_init = 1;
	} else if (fdt_streq(pname, "qcom,mdss-dsi-bl-inverted-dbv")) {
		st->panel_bl_inv_dbv = 1;
	} else if (fdt_streq(pname, "qcom,chipid") && plen == 4u) {
		st->gpu_chipid = fdt_be32(pval);
	} else if (fdt_streq(pname, "bits") && plen == 8u) {
		st->fuse_bits[0] = fdt_be32(pval);
		st->fuse_bits[1] = fdt_be32(pval + 4);
		st->has_fuse_bits = 1;
	} else if (fdt_has_prefix(pname, "qcom,bt-vdd-") && plen >= 4u) {
		/* (in the order the driver has them: bsd/dev/board/bluetooth/bt_wcn6750.c) */
		static const char *const rails[6] = { "io-supply", "aon-supply", "rfa1-supply", "rfa2-supply", "ipa-2p2-supply", "asd-supply" };

		for (unsigned i = 0; i < 6u; i++) {
			if (fdt_streq(pname + 12, rails[i])) {
				st->bt_supply_ph[i] = fdt_be32(pval);
			}
		}
	} else if (fdt_streq(pname, "qcom,gmem-size") && plen == 4u) {
		st->gpu_gmem = fdt_be32(pval);
	} else if (fdt_streq(pname, "qcom,highest-bank-bit") && plen == 4u) {
		st->gpu_hbb = fdt_be32(pval);
	} else if (fdt_streq(pname, "qcom,initial-pwrlevel") && plen == 4u) {
		st->gpu_init_pwrlevel = fdt_be32(pval);
		st->has_gpu_init_pwrlevel = 1;
	} else if (fdt_streq(pname, "qcom,gpu-freq") && plen == 4u && depth >= 2 && stack[depth - 2].in_pwrlevels) {
		struct fdt_node_state *gpu = (depth >= 3) ? &stack[depth - 3] : NULL;
		if (gpu != NULL && (gpu->kind & FDT_NODE_ADRENO_GPU) && gpu->pwr_count < 6u) {
			gpu->pwr_freqs_khz[gpu->pwr_count] = fdt_be32(pval) / 1000u;
		}
	} else if (fdt_streq(pname, "qcom,level") && plen == 4u && depth >= 2 && stack[depth - 2].in_pwrlevels) {
		struct fdt_node_state *gpu = (depth >= 3) ? &stack[depth - 3] : NULL;
		if (gpu != NULL && (gpu->kind & FDT_NODE_ADRENO_GPU) && gpu->pwr_count < 6u) {
			gpu->pwr_levels[gpu->pwr_count] = fdt_be32(pval);
		}
	} else if (fdt_streq(pname, "spi-max-frequency")) {
		st->has_spi_max_freq = 1;
	} else if (fdt_streq(pname, "goodix,irq-gpio") && plen >= 8u && pass == 2) {
		st->touch_maker_mask |= 1 << 0;
		st->t_irq = fdt_resolve_tlmm_pin(info, pval, plen);
	} else if (fdt_streq(pname, "goodix,reset-gpio") && plen >= 8u && pass == 2) {
		st->t_reset = fdt_resolve_tlmm_pin(info, pval, plen);
	} else if (fdt_streq(pname, "goodix,avdd-gpio") && plen >= 8u && pass == 2) {
		st->t_avdd = fdt_resolve_tlmm_pin(info, pval, plen);
	} else if (fdt_streq(pname, "goodix,panel-max-x") && plen == 4u) {
		st->max_x = fdt_be32(pval);
	} else if (fdt_streq(pname, "goodix,panel-max-y") && plen == 4u) {
		st->max_y = fdt_be32(pval);
	} else if (fdt_streq(pname, "focaltech,irq-gpio") && plen >= 8u && pass == 2) {
		st->touch_maker_mask |= 1 << 1;
		if (st->t_irq < 0) {
			st->t_irq = fdt_resolve_tlmm_pin(info, pval, plen);
		}
	} else if (fdt_streq(pname, "focaltech,reset-gpio") && plen >= 8u && pass == 2) {
		if (st->t_reset < 0) {
			st->t_reset = fdt_resolve_tlmm_pin(info, pval, plen);
		}
	} else if (fdt_streq(pname, "focaltech,display-coords") && plen >= 16u) {
		st->max_x = fdt_be32(pval + 8u);
		st->max_y = fdt_be32(pval + 12u);
	} else if (fdt_streq(pname, "novatek,irq-gpio") && plen >= 8u && pass == 2) {
		st->touch_maker_mask |= 1 << 2;
		if (st->t_irq < 0) {
			st->t_irq = fdt_resolve_tlmm_pin(info, pval, plen);
		}
	} else if (fdt_streq(pname, "novatek,reset-gpio") && plen >= 8u && pass == 2) {
		if (st->t_reset < 0) {
			st->t_reset = fdt_resolve_tlmm_pin(info, pval, plen);
		}
	} else if (fdt_streq(pname, "novatek,swrst-n8-addr") && plen == 4u) {
		st->novatek_reg[0] = fdt_be32(pval);
		st->has_novatek_reg |= 1;
	} else if (fdt_streq(pname, "novatek,spi-rd-fast-addr") && plen == 4u) {
		st->novatek_reg[1] = fdt_be32(pval);
		st->has_novatek_reg |= 2;
	} else if ((fdt_streq(pname, "synaptics,irq-gpio") || fdt_streq(pname, "syna,irq-gpio")) &&
	    plen >= 8u && pass == 2) {
		st->touch_maker_mask |= 1 << 3;
		if (st->t_irq < 0) {
			st->t_irq = fdt_resolve_tlmm_pin(info, pval, plen);
		}
	} else if ((fdt_streq(pname, "synaptics,reset-gpio") || fdt_streq(pname, "syna,reset-gpio")) &&
	    plen >= 8u && pass == 2) {
		if (st->t_reset < 0) {
			st->t_reset = fdt_resolve_tlmm_pin(info, pval, plen);
		}
	} else if ((fdt_streq(pname, "iovdd-supply") || fdt_streq(pname, "vddio-supply") ||
	    fdt_streq(pname, "vdd-io-supply") || fdt_streq(pname, "vdd_io-supply") ||
	    fdt_streq(pname, "vcc_i2c-supply") || fdt_streq(pname, "vio-supply")) && plen >= 4u) {
		if (st->supply_ph[0] == 0) {
			st->supply_ph[0] = fdt_be32(pval);
		}
	} else if ((fdt_streq(pname, "avdd-supply") || fdt_streq(pname, "vdd_ana-supply") ||
	    fdt_streq(pname, "vcc_ana-supply") || fdt_streq(pname, "vdda-supply")) && plen >= 4u) {
		if (st->supply_ph[1] == 0) {
			st->supply_ph[1] = fdt_be32(pval);
		}
	} else if (fdt_streq(pname, "interrupts-extended") && plen >= 12u && pass == 2) {
		if (st->t_irq < 0) {
			st->t_irq = fdt_resolve_tlmm_pin(info, pval, plen);
		}
		if (fdt_be32(pval + 4u) == 0u && !st->has_irq_spi && plen >= 16u) {
			st->irq_spi = fdt_be32(pval + 8u);
			st->has_irq_spi = 1;
		}
	} else if (fdt_streq(pname, "qcom,bt-reset-gpio") && plen >= 8u) {
		st->bt_reset_ph = fdt_be32(pval);
		st->bt_reset_pin = fdt_be32(pval + 4u);
		st->has_bt_reset = 1;
	} else if (fdt_streq(pname, "qcom,bt-sw-ctrl-gpio") && plen >= 8u) {
		st->bt_sw_ph = fdt_be32(pval);
		st->bt_sw_pin = fdt_be32(pval + 4u);
		st->has_bt_sw = 1;
	} else if (fdt_streq(pname, "reg-names") && plen > 1u) {
		uint32_t copy = plen < sizeof(st->reg_names) ? plen : (uint32_t)sizeof(st->reg_names);
		memcpy(st->reg_names, pval, copy);
		st->reg_names_len = copy;
	} else if (fdt_streq(pname, "iommus") && pass == 2) {
		fdt_parse_iommus(info, st, pval, plen);
	} else if ((fdt_streq(pname, "gpios") || fdt_streq(pname, "enable-gpios") ||
	    fdt_streq(pname, "wlan-en-gpio") || fdt_streq(pname, "reset-gpios") ||
	    fdt_streq(pname, "reset-gpio") || fdt_streq(pname, "interrupt-gpios") ||
	    fdt_streq(pname, "irq-gpios") || fdt_streq(pname, "irq-gpio")) && pass == 2) {
		fdt_parse_gpios(info, st, fdt_streq(pname, "reset-gpio") ? "reset-gpios" : pname, pval, plen);
	} else if (fdt_streq(pname, "interrupts") && plen >= 12u) {
		if (fdt_be32(pval) == 0u) {
			st->irq_spi = fdt_be32(pval + 4u);
			st->has_irq_spi = 1;
		}
	} else if (fdt_streq(pname, "reg") && (pac == 1u || pac == 2u) && psc <= 2u) {
		uint32_t stride = (pac + psc) * 4u;
		uint32_t off = 0, idx = 0;

		while (stride != 0 && off + stride <= plen && idx < FDT_MAX_REGS) {
			st->reg_base[idx] = fdt_cells(pval + off, pac);
			st->reg_size[idx] = psc != 0 ? fdt_cells(pval + off + pac * 4u, psc) : 0;
			off += stride;
			idx++;
		}
		st->reg_count = idx;
		if (((st->kind2 & FDT_NODE2_SPMI_PMIC) ||
		    (depth >= 2 && (stack[depth - 2].kind & FDT_NODE_SPMI) && !fdt_has_reg_name(st, "cnfg"))) &&
		    st->reg_count >= 1) {
			st->kind2 |= FDT_NODE2_SPMI_PMIC;
			st->spmi_slave = (pac == 2u && plen >= 8u) ? (int)fdt_be32(pval) : (int)st->reg_base[0];
		}
	}
}

/*
 * Walk flattened device tree in PASS (1 = core + phandles + reserved-memory; 2 = peripherals + streams).
 */
static int
fdt_walk_dtb(const uint8_t *b, uint32_t totalsize, uint32_t off_struct, uint32_t off_strings,
    uint32_t size_struct, uint32_t size_strings, struct uefi_fdt_info *info, int pass)
{
	static struct fdt_node_state stack[FDT_MAX_DEPTH];
	uint32_t cur = off_struct, struct_end = off_struct + size_struct;
	int depth = 0, reserved_depth = -1;

	(void)totalsize;
	while (cur + 4u <= struct_end) {
		uint32_t tok = fdt_be32(b + cur);
		cur += 4u;

		if (tok == FDT_NOP) {
			continue;
		}
		if (tok == FDT_END) {
			break;
		}
		if (tok == FDT_BEGIN_NODE) {
			uint32_t name_start = cur;
			uint32_t begin_off = cur - 4u;
			while (cur < struct_end && b[cur] != 0) {
				cur++;
			}
			if (cur >= struct_end) {
				return 0;
			}
			cur = (cur + 1u + 3u) & ~3u;
			if (depth < FDT_MAX_DEPTH) {
				struct fdt_node_state *st = &stack[depth];
				const struct fdt_node_state *parent = depth > 0 ? &stack[depth - 1] : NULL;

				if (pass == 1 && depth >= 1) {
					fdt_commit_spmi_pass1(info, &stack[depth - 1],
					    depth >= 2 ? &stack[depth - 2] : NULL);
				}
				memset(st, 0, sizeof(*st));
				st->node_off = begin_off;
				st->prop_off = cur;
				st->gpio_pin[0] = -1;
				st->gpio_pin[1] = -1;
				st->t_irq = -1;
				st->t_reset = -1;
				st->t_avdd = -1;
				st->spmi_bus_idx = parent != NULL ? parent->spmi_bus_idx : -1;
				st->spmi_slave = parent != NULL ? parent->spmi_slave : -1;
				if (pass == 1 && parent != NULL && (parent->kind & FDT_NODE_SPMI) &&
				    fdt_has_prefix((const char *)(b + name_start), "pmic")) {
					st->kind2 |= FDT_NODE2_SPMI_PMIC;
				}
				if (parent != NULL && parent->pmic_name[0] != 0) {
					fdt_copy_str(st->pmic_name, sizeof(st->pmic_name),
					    (const uint8_t *)parent->pmic_name, (uint32_t)str_len(parent->pmic_name));
				}
				fdt_copy_str(st->name, sizeof(st->name), b + name_start,
				    name_start < cur ? (uint32_t)str_len((const char *)(b + name_start)) : 0u);
				st->unit_addr = fdt_parse_unit_addr(st->name);
				if (pass == 2 && st->spmi_bus_idx < 0) {
					for (uint32_t bi = 0; bi < info->spmi_bus_count; bi++) {
						if (info->spmi_buses[bi].node_off == st->prop_off) {
							st->spmi_bus_idx = (int)bi;
							break;
						}
					}
				}
				st->child_ac = (depth > 0 && fdt_streq(st->name, "cpus")) ? 1u :
				    (parent != NULL ? parent->child_ac : 2u);
				st->child_sc = (depth > 0 && fdt_streq(st->name, "cpus")) ? 0u :
				    (parent != NULL ? parent->child_sc : 2u);
				if (depth == 1 && fdt_streq(st->name, "reserved-memory")) {
					reserved_depth = depth;
				}
				if (parent != NULL && fdt_streq(parent->name, "cpus") &&
				    fdt_has_prefix(st->name, "cpu")) {
					st->kind |= FDT_NODE_CPU;
				}
				if (fdt_streq(st->name, "qcom,gpu-pwrlevels")) {
					st->in_pwrlevels = 1;
				}
				if (fdt_has_prefix(st->name, "msm_cam_smmu_ife")) {
					st->kind2 |= FDT_NODE2_CAM_IFE_SMMU;
				}
				if (fdt_has_prefix(st->name, "bluetooth") && parent != NULL &&
				    (parent->kind2 & FDT_NODE2_UART_GENI)) {
					st->kind2 |= FDT_NODE2_BT_DEV;
				}
			}
			depth++;
		} else if (tok == FDT_END_NODE) {
			if (depth == 0) {
				return 0;
			}
			if (depth <= FDT_MAX_DEPTH) {
				const struct fdt_node_state *parent = depth >= 2 ? &stack[depth - 2] : NULL;
				int in_res = reserved_depth > 0 && (depth - 1) > reserved_depth;
				/* If closing a pwrlevel child node that has a frequency, commit it on grandparent GPU */
				if (pass == 2 && depth >= 4 && stack[depth - 2].in_pwrlevels &&
				    (stack[depth - 3].kind & FDT_NODE_ADRENO_GPU)) {
					struct fdt_node_state *gpu = &stack[depth - 3];
					if (gpu->pwr_count < 6u && gpu->pwr_freqs_khz[gpu->pwr_count] != 0) {
						gpu->pwr_count++;
					}
				}
				fdt_commit_node(info, depth, &stack[depth - 1], parent, b, struct_end,
				    off_strings, size_strings, in_res, pass);
			}
			if (depth - 1 == reserved_depth) {
				reserved_depth = -1;
			}
			depth--;
		} else if (tok == FDT_PROP) {
			uint32_t plen, nameoff;
			const uint8_t *pval;
			const char *pname;

			if (cur + 8u > struct_end) {
				return 0;
			}
			plen = fdt_be32(b + cur);
			nameoff = fdt_be32(b + cur + 4u);
			cur += 8u;
			if (plen > struct_end - cur || nameoff >= size_strings) {
				return 0;
			}
			pval = b + cur;
			pname = (const char *)(b + off_strings + nameoff);
			{
				uint32_t s = nameoff;
				while (s < size_strings && b[off_strings + s] != 0) {
					s++;
				}
				if (s >= size_strings) {
					return 0;
				}
			}
			cur = (cur + ((plen + 3u) & ~3u));
			if (depth > 0 && depth <= FDT_MAX_DEPTH) {
				fdt_parse_prop(b, struct_end, off_strings, size_strings, info, stack, depth,
				    pname, pval, plen, pass);
			}
		} else {
			return 0;
		}
	}
	return depth == 0;
}

static void
fdt_finalize_spmi(struct uefi_fdt_info *info)
{
	int chosen = -1;

	for (uint32_t bi = 0; bi < info->spmi_bus_count; bi++) {
		if (!info->spmi_buses[bi].valid || info->spmi_buses[bi].disabled) {
			continue;
		}
		if (info->cand_pon[bi] != 0) {
			chosen = (int)bi;
			break;
		}
	}
	if (chosen < 0) {
		int seen_cnt = 0, only = -1;
		for (uint32_t bi = 0; bi < info->spmi_bus_count; bi++) {
			if (!info->spmi_buses[bi].valid || info->spmi_buses[bi].disabled) {
				continue;
			}
			if (info->cand_vol_up[bi] || info->cand_rtc[bi] || info->cand_torch_flash[bi] ||
			    info->cand_bt_enable[bi]) {
				only = (int)bi;
				seen_cnt++;
			}
		}
		if (seen_cnt == 1) {
			chosen = only;
		}
	}
	if (chosen < 0) {
		uint32_t best_id = 0xffffffffu;
		for (uint32_t bi = 0; bi < info->spmi_bus_count; bi++) {
			if (!info->spmi_buses[bi].valid || info->spmi_buses[bi].disabled) {
				continue;
			}
			if (info->spmi_buses[bi].bus_id < best_id) {
				best_id = info->spmi_buses[bi].bus_id;
				chosen = (int)bi;
			}
		}
	}
	if (chosen < 0) {
		return;
	}
	{
		uint32_t bi = (uint32_t)chosen;
		const struct uefi_fdt_spmi_bus *b = &info->spmi_buses[bi];

		info->spmi_core = b->core;
		info->spmi_cnfg = b->cnfg;
		info->spmi_observer = b->observer;
		info->spmi_channels = b->channels;
		info->spmi_channel_map = b->channel_map;
		info->spmi_ee = b->ee;
		info->spmi_bus = b->bus_id;
		info->has_spmi = 1;

		info->buttons_pon = info->cand_pon[bi];
		info->buttons_vol_up = info->cand_vol_up[bi];
		fdt_copy_str(info->buttons_pon_name, sizeof(info->buttons_pon_name),
		    (const uint8_t *)info->cand_pon_name[bi], (uint32_t)str_len(info->cand_pon_name[bi]));
		fdt_copy_str(info->buttons_vol_up_name, sizeof(info->buttons_vol_up_name),
		    (const uint8_t *)info->cand_vol_up_name[bi], (uint32_t)str_len(info->cand_vol_up_name[bi]));

		info->rtc_peripheral = info->cand_rtc[bi];
		fdt_copy_str(info->rtc_name, sizeof(info->rtc_name),
		    (const uint8_t *)info->cand_rtc_name[bi], (uint32_t)str_len(info->cand_rtc_name[bi]));

		info->torch_flash = info->cand_torch_flash[bi];
		info->torch_alarm = info->cand_torch_alarm[bi];
		info->bt_enable_ppid = info->cand_bt_enable[bi];
	}
}

static void
fdt_finalize_cpufreq_domains(struct uefi_fdt_info *info)
{
	uint8_t seen_id[4];
	uint32_t cnt[4] = { 0, 0, 0, 0 };
	uint32_t ng = 0;

	if (!info->cpu_freq_domain_seen) {
		return;
	}
	for (int c = 0; c < info->cores && c < 32; c++) {
		uint32_t g;
		if (!info->cpu_has_freq_domain[c]) {
			return;
		}
		for (g = 0; g < ng; g++) {
			if (seen_id[g] == info->cpu_freq_domain[c]) {
				break;
			}
		}
		if (g == ng) {
			if (ng >= 4u) {
				return;
			}
			seen_id[ng++] = info->cpu_freq_domain[c];
		}
		cnt[g]++;
	}
	for (uint32_t i = 0; i < ng; i++) {
		info->cpufreq_domain_cores[i] = cnt[i];
	}
}

/*
 * Parse a flattened device tree blob of up to MAX_BYTES safely into INFO.
 * Returns 1 if the FDT header is valid and structurally parsed, 0 otherwise.
 */
static int
uefi_fdt_parse(const void *dtb, uint32_t max_bytes, struct uefi_fdt_info *info)
{
	const uint8_t *b = (const uint8_t *)dtb;
	uint32_t magic, totalsize, off_struct, off_strings, size_struct, size_strings;
	unsigned bt_supplies = 0;

	memset(info, 0, sizeof(*info));
	fdt_phandle_count = 0;
	for (unsigned i = 0; i < 3u; i++) {
		info->wifi_pin[i] = -1;
	}
	for (unsigned i = 0; i < 4u; i++) {
		info->touch_pins[i] = -1;
		info->speaker_pins[i] = -1;
	}
	info->imu_sda = info->imu_scl = info->imu_irq = -1;
	info->touch_i2c_sda = info->touch_i2c_scl = info->touch_i2c_irq = info->touch_i2c_reset = -1;
	info->touch_irq = info->touch_reset = info->touch_avdd = -1;
	info->bt_sw_ctrl = -1;
	info->mic_codec_reset = -1;
	info->haptic_sda = info->haptic_scl = info->haptic_reset = info->haptic_irq = -1;

	if (b == NULL || max_bytes < 40u) {
		return 0;
	}
	magic = fdt_be32(b + 0);
	totalsize = fdt_be32(b + 4);
	off_struct = fdt_be32(b + 8);
	off_strings = fdt_be32(b + 12);
	size_strings = fdt_be32(b + 32);
	size_struct = fdt_be32(b + 36);

	if (magic != FDT_MAGIC || totalsize < 40u || totalsize > max_bytes || totalsize > FDT_MAX_SIZE) {
		return 0;
	}
	if (off_struct < 40u || (off_struct & 3u) != 0 || size_struct > totalsize - off_struct) {
		return 0;
	}
	if (off_strings < 40u || size_strings > totalsize - off_strings) {
		return 0;
	}
	if (!fdt_walk_dtb(b, totalsize, off_struct, off_strings, size_struct, size_strings, info, 1)) {
		return 0;
	}
	if (fdt_streq(info->soc, "sm7325") || fdt_streq(info->soc, "sc7280") || fdt_streq(info->soc, "qcm6490") ||
	    fdt_streq(info->soc, "qcs6490")) {
		info->is_yupik = 1;
	}
	if (info->is_yupik || fdt_streq(info->soc, "sm8350")) {
		info->cpufreq_osm = 0;          /* (these have no OSM, whatever the node is called) */
	}
	if (!fdt_walk_dtb(b, totalsize, off_struct, off_strings, size_struct, size_strings, info, 2)) {
		return 0;
	}

	fdt_finalize_spmi(info);
	fdt_finalize_cpufreq_domains(info);

	if (info->tcsr_mutex_base != 0) {
		uint32_t lock_idx = (info->smem_hwlock_seen &&
		    (info->tcsr_mutex_phandle == 0 || info->smem_hwlock_phandle == info->tcsr_mutex_phandle)) ?
		    info->smem_hwlock_idx : 3u;
		if (lock_idx < 64u) {
			info->ipc_smem_lock = info->tcsr_mutex_base + (uint64_t)lock_idx * 0x1000ULL;
		}
	}

	/* Safe IPA firmware stem default when DTB omits firmware-name */
	if (info->modem_ipa_firmware[0] == 0 && info->modem_ipa_memory != 0 && info->ipa_registers != 0) {
		const char *def_fw = info->is_yupik ? "yupik_ipa_fws" : "ipa_fws";
		fdt_copy_str(info->modem_ipa_firmware, sizeof(info->modem_ipa_firmware),
		    (const uint8_t *)def_fw, (uint32_t)str_len(def_fw));
	}

	/* The tree's own word for where the GPU's bins are goes before the table's */
	if (info->gpu_auto && info->gpu_tree_speed_fuse != 0) {
		info->gpu_speed_fuse = info->gpu_tree_speed_fuse;
		info->gpu_gaming_fuse = info->gpu_tree_gaming_fuse;
	}

	/*
	 * That radio's driver switches the clocks of one serial engine of an SM7325's clock controller: on another chip, or with
	 * another radio on that wire, it would write to registers that are something else. And it raises six supplies to set
	 * voltages: where the tree does not name each of them, none is guessed.
	 */
	for (unsigned i = 0; i < 6u; i++) {
		bt_supplies += info->bt_supply[i][0] != 0;
	}
	if (bt_supplies == 6u && info->has_bt_uart && info->bt_is_wcn6750 && info->is_yupik && info->bt_se == 0x0099c000u && info->bt_wrapper != 0 &&
	    info->wifi_pin[1] >= 0 && info->bt_sw_ctrl >= 0) {
		info->has_bt_wcn6750 = 1;
	}

	info->found = 1;
	if (info->cores <= 0) {
		info->cores = 1;
	}
	if (info->board_name[0] == 0) {
		fdt_copy_str(info->board_name, sizeof(info->board_name), (const uint8_t *)"uefi-generic", 12);
	}
	if (info->soc[0] == 0) {
		fdt_copy_str(info->soc, sizeof(info->soc), (const uint8_t *)"unknown", 7);
	}
	if (info->model[0] == 0) {
		fdt_copy_str(info->model, sizeof(info->model), (const uint8_t *)"UEFI DeviceTree Board", 21);
	}
	return 1;
}

static void
fdt_span_add(uint64_t *lo, uint64_t *hi, uint64_t base, uint64_t size)
{
	if (base == 0 || base >= 0x40000000ULL) {
		return;
	}
	if (size == 0) {
		size = 0x10000ULL;
	}
	if (*lo == 0 || base < *lo) {
		*lo = base;
	}
	if (base + size > *hi) {
		*hi = base + size;
	}
}

/*
 * Populate P from parsed UEFI FDT INFO and firmware FB_BASE / HAS_CHARGER.
 */
static void
uefi_fill_platform(struct platform *p, const struct uefi_fdt_info *info, uint64_t fb_base, int has_charger)
{
	uint64_t io_lo = 0, io_hi = 0;

	memset(p, 0, sizeof(*p));
	p->name = info->board_name[0] ? info->board_name : "uefi-generic";
	p->gic_dist = info->gic_dist;
	p->gic_redist = info->gic_redist;
	p->gic_redist_size = info->gic_redist_size ? info->gic_redist_size : 0x100000ULL;
	p->gic_redist_stride = info->gic_redist_stride;
	p->uart = info->uart;
	p->ufs = info->ufs;
	p->ufs_irq = info->ufs_irq;
	p->psci_hvc = info->psci_hvc;
	p->uefi_charger = has_charger ? 1 : 0;
	p->cores = info->cores > 0 ? info->cores : 1;
	p->core_shift = info->core_shift;
	p->small_cores = info->small_cores;
	p->fb_base = fb_base;

	fdt_span_add(&io_lo, &io_hi, p->gic_dist, info->gic_dist_size ? info->gic_dist_size : 0x10000ULL);
	fdt_span_add(&io_lo, &io_hi, p->gic_redist, p->gic_redist_size);
	fdt_span_add(&io_lo, &io_hi, p->uart, 0x1000ULL);
	fdt_span_add(&io_lo, &io_hi, p->ufs, 0x10000ULL);
	fdt_span_add(&io_lo, &io_hi, info->cpufreq_epss, 0x10000ULL);
	fdt_span_add(&io_lo, &io_hi, info->scmi_mailbox, 0x10000ULL);
	fdt_span_add(&io_lo, &io_hi, info->tlmm, 0x1000000ULL);
	fdt_span_add(&io_lo, &io_hi, info->virtio_mmio, 0x10000ULL);
	fdt_span_add(&io_lo, &io_hi, info->ipc_aoss, 0x10000ULL);
	fdt_span_add(&io_lo, &io_hi, info->ipc_ipcc, 0x10000ULL);
	fdt_span_add(&io_lo, &io_hi, info->ipc_smem_lock, 0x10000ULL);
	fdt_span_add(&io_lo, &io_hi, info->ipa_registers, 0x20000ULL);
	fdt_span_add(&io_lo, &io_hi, info->ipa_imem, 0x40000ULL);
	fdt_span_add(&io_lo, &io_hi, info->rpmh_rsc, 0x20000ULL);
	fdt_span_add(&io_lo, &io_hi, info->spmi_core, 0x10000ULL);
	fdt_span_add(&io_lo, &io_hi, info->spmi_observer, 0x200000ULL);
	fdt_span_add(&io_lo, &io_hi, info->spmi_channels, 0x200000ULL);
	fdt_span_add(&io_lo, &io_hi, info->smmu_apps, 0x100000ULL);
	fdt_span_add(&io_lo, &io_hi, info->clocks_gcc, 0x200000ULL);
	fdt_span_add(&io_lo, &io_hi, info->clocks_dispcc, 0x100000ULL);
	fdt_span_add(&io_lo, &io_hi, info->touch_se, 0x10000ULL);
	fdt_span_add(&io_lo, &io_hi, info->bt_se, 0x10000ULL);
	fdt_span_add(&io_lo, &io_hi, info->adreno_gpu, 0x100000ULL);
	fdt_span_add(&io_lo, &io_hi, info->adreno_smmu, 0x40000ULL);
	for (uint32_t i = 0; i < info->thermal_tsens_count; i++) {
		fdt_span_add(&io_lo, &io_hi, info->thermal_tsens[i], 0x1000ULL);
	}

	if (io_lo != 0 && io_hi > io_lo) {
		uint64_t align = 0x1000000ULL;
		p->io_base = io_lo & ~(align - 1ULL);
		p->io_size = ((io_hi - p->io_base) + align - 1ULL) & ~(align - 1ULL);
	} else if (fb_base != 0) {
		p->io_base = 0x01000000ULL;
		p->io_size = 0x3f000000ULL;
	}
}

static void
buf_append(char *buf, uint32_t cap, uint32_t *len, const char *s)
{
	while (*s && *len + 1 < cap) {
		buf[(*len)++] = *s++;
	}
	buf[*len] = 0;
}

static void
buf_append_fmt_u64(char *buf, uint32_t cap, uint32_t *len, const char *key, uint64_t val)
{
	if (val != 0 && *len + 96u < cap) {
		char tmp[96];
		format_into(tmp, sizeof(tmp), "%s 0x%x\n", key, val);
		buf_append(buf, cap, len, tmp);
	}
}

static void
buf_append_fmt_u32(char *buf, uint32_t cap, uint32_t *len, const char *key, uint32_t val)
{
	if (*len + 96u < cap) {
		char tmp[96];
		format_into(tmp, sizeof(tmp), "%s %u\n", key, val);
		buf_append(buf, cap, len, tmp);
	}
}

static void
buf_append_fmt_str(char *buf, uint32_t cap, uint32_t *len, const char *key, const char *val)
{
	if (val != NULL && val[0] != 0 && *len + 96u < cap) {
		buf_append(buf, cap, len, key);
		buf_append(buf, cap, len, " ");
		buf_append(buf, cap, len, val);
		buf_append(buf, cap, len, "\n");
	}
}

static void
buf_append_fmt_i16(char *buf, uint32_t cap, uint32_t *len, const char *key, int16_t val)
{
	if (val < 0) {
		buf_append(buf, cap, len, key);
		buf_append(buf, cap, len, " -1\n");
	} else {
		buf_append_fmt_u32(buf, cap, len, key, (uint32_t)val);
	}
}

/*
 * Synthesize a "darwin-board 1\n" text from INFO and PLAT into BUF[0..CAP) so the kernel's
 * opencore_import_text() receives a full dynamic board description even without a "board" payload entry.
 */
static uint32_t
uefi_synthesize_board_text(char *buf, uint32_t cap, const struct uefi_fdt_info *info, const struct platform *plat)
{
	const char *features[24];
	unsigned nf = 0;
	uint32_t len = 0;
	char feat_line[384];
	struct text_room fr = { feat_line, sizeof(feat_line) };
	int have_ipc = (info->ipc_aoss != 0 && info->ipc_ipcc != 0 && info->ipc_smem != 0 && info->ipc_smem_lock != 0);
	int have_rpmh = (info->rpmh_cmd_db != 0 && info->rpmh_rsc != 0);
	int have_ipa = (info->ipa_registers != 0 && info->ipa_shared != 0 && info->ipa_gsi != 0);
	int have_adreno_blocks = (info->adreno_gpu != 0 && info->adreno_gmu != 0 && info->adreno_gpucc != 0 &&
	    info->adreno_cx_misc != 0 && info->adreno_rscc != 0 && info->adreno_smmu != 0 &&
	    info->adreno_pdc != 0 && info->adreno_qfprom != 0 && info->clocks_gcc != 0 && have_rpmh &&
	    info->gpu_zap_memory != 0 && info->gpu_zap_memory < 0x100000000ULL && info->gpu_zap_memory_size >= 0x2000u);

	if (cap < 64 || !info->found || plat == NULL) {
		return 0;
	}
	if (info->cpufreq_epss != 0) {
		features[nf++] = "cpufreq-epss";
	}
	if (info->has_scmi) {
		features[nf++] = "cpufreq-scmi";
	}
	if (have_rpmh) {
		features[nf++] = "ddr-rpmh";
	}
	if (info->has_charger || plat->uefi_charger) {
		features[nf++] = "battery-uefi";
	}
	if (info->buttons_pon != 0 && info->buttons_vol_up != 0 && info->has_spmi) {
		features[nf++] = "buttons-pmic";
	}
	if (info->torch_flash != 0 && info->torch_alarm != 0 && info->has_spmi) {
		features[nf++] = "torch-pm8350c";
	}
	if (info->virtio_mmio != 0) {
		features[nf++] = "virtio";
	}
	if (info->adsp_memory != 0 && info->adsp_memory_size != 0 && have_rpmh && have_ipc) {
		features[nf++] = "adsp";
	}
	if (info->modem_memory != 0 && info->modem_memory_size != 0 && have_ipa && have_rpmh && have_ipc &&
	    info->smmu_apps != 0) {
		features[nf++] = "modem-sm7325";
	}
	if (info->wifi_dsp_memory != 0 && info->wifi_dsp_memory_size != 0 && have_rpmh && have_ipc &&
	    info->tlmm != 0 && info->has_spmi && info->smmu_apps != 0 && (info->has_wifi || info->wifi_stream[0] != 0)) {
		features[nf++] = "wifi-wcn6750";
	}
	if (info->gpu_auto && have_adreno_blocks) {
		features[nf++] = "gpu-a660";
	}
	if (info->touch_kind == 1 && info->tlmm != 0 && have_rpmh) {
		features[nf++] = "touch-goodix";
	} else if (info->touch_kind == 2 && info->tlmm != 0 && have_rpmh) {
		features[nf++] = "touch-ft3658u";
	} else if (info->touch_kind == 3 && info->tlmm != 0 && have_rpmh) {
		features[nf++] = "touch-synaptics";
	} else if (info->touch_kind == 4 && info->tlmm != 0 && have_rpmh) {
		features[nf++] = "touch-spi";
	}
	if (info->has_bt_wcn6750 && info->tlmm != 0 && have_rpmh) {
		features[nf++] = "bluetooth-wcn6750";
	}
	if (info->mic_codec_reset >= 0 && info->tlmm != 0 && info->lpass_tx_macro != 0 && info->lpass_tx_swr != 0) {
		features[nf++] = "mic-wcd938x";
	}
	if (info->has_haptic && info->tlmm != 0) {
		features[nf++] = "haptic-aw86927";
	}
	if (info->imu_kind == 1 && info->tlmm != 0) {
		features[nf++] = "imu-lsm6dso";
	} else if (info->imu_kind == 2 && info->tlmm != 0) {
		features[nf++] = "imu-bmi160";
	}
	if (info->has_touch_i2c && info->tlmm != 0) {
		features[nf++] = "touch-ft5x06";
	}

	for (unsigned i = 0; i < nf; i++) {
		if (i > 0 && fr.left > 1) {
			text_put(' ', &fr);
		}
		for (const char *s = features[i]; *s; s++) {
			text_put(*s, &fr);
		}
	}
	*fr.at = 0;

	format_into(buf, cap,
	    "darwin-board 1\n"
	    "name %s\n"
	    "description %s\n"
	    "soc %s\n"
	    "features %s\n"
	    "loader.name %s\n"
	    "loader.io_base 0x%x\n"
	    "loader.io_size 0x%x\n"
	    "loader.gic_dist 0x%x\n"
	    "loader.gic_redist 0x%x\n"
	    "loader.gic_redist_size 0x%x\n"
	    "loader.uart 0x%x\n"
	    "loader.ufs 0x%x\n"
	    "loader.ufs_irq %u\n"
	    "loader.psci_hvc %d\n"
	    "loader.uefi_charger %d\n"
	    "loader.cores %d\n"
	    "loader.core_shift %d\n"
	    "loader.small_cores 0x%x\n"
	    "loader.fb_base 0x%x\n"
	    "platform.ufs 0x%x\n"
	    "platform.ufs_irq %u\n",
	    plat->name, info->model, info->soc, feat_line, plat->name,
	    (uint64_t)plat->io_base, (uint64_t)plat->io_size,
	    (uint64_t)plat->gic_dist, (uint64_t)plat->gic_redist, (uint64_t)plat->gic_redist_size,
	    (uint64_t)plat->uart, (uint64_t)plat->ufs, (unsigned)plat->ufs_irq,
	    (uint64_t)plat->psci_hvc, (uint64_t)plat->uefi_charger,
	    (uint64_t)plat->cores, (uint64_t)plat->core_shift,
	    (uint64_t)plat->small_cores, (uint64_t)plat->fb_base,
	    (uint64_t)plat->ufs, (unsigned)plat->ufs_irq);
	while (len < cap && buf[len] != 0) {
		len++;
	}

	/* Backlight */
	if (info->backlight_type == 1) {
		buf_append_fmt_u32(buf, cap, &len, "backlight.type", 1u);
		buf_append_fmt_u32(buf, cap, &len, "backlight.video_mode", info->backlight_video_mode);
		buf_append_fmt_u32(buf, cap, &len, "backlight.bytes", info->backlight_bytes);
		buf_append_fmt_u32(buf, cap, &len, "backlight.lsb_first", info->backlight_lsb_first);
		buf_append_fmt_u32(buf, cap, &len, "backlight.raw_min", info->backlight_min);
		buf_append_fmt_u32(buf, cap, &len, "backlight.raw_max", info->backlight_max);
		buf_append_fmt_u32(buf, cap, &len, "backlight.raw_restore", info->backlight_restore);
	} else {
		buf_append_fmt_u32(buf, cap, &len, "backlight.type", 2u);
	}
	buf_append_fmt_u64(buf, cap, &len, "backlight.dsi", info->backlight_dsi);

	/* CPUFreq & SCMI */
	buf_append_fmt_u64(buf, cap, &len, "cpufreq.epss", info->cpufreq_epss);
	if (info->cpufreq_epss != 0) {
		buf_append_fmt_u64(buf, cap, &len, "cpufreq.epss_domain_size",
		    info->cpufreq_domain_size ? info->cpufreq_domain_size : 0x1000ULL);
		if (info->cpufreq_osm) {
			buf_append_fmt_u32(buf, cap, &len, "cpufreq.block", 1u);
		}
		for (uint32_t i = 0; i < info->cpufreq_domains_count && i < 4u; i++) {
			char key[32];
			format_into(key, sizeof(key), "cpufreq.domains[%u]", i);
			buf_append_fmt_u64(buf, cap, &len, key, info->cpufreq_domains[i]);
		}
		for (uint32_t i = 0; i < 4u && info->cpufreq_domain_cores[i] != 0; i++) {
			char key[36];
			format_into(key, sizeof(key), "cpufreq.domain_cores[%u]", i);
			buf_append_fmt_u32(buf, cap, &len, key, info->cpufreq_domain_cores[i]);
		}
	}
	if (info->has_scmi) {
		buf_append_fmt_u64(buf, cap, &len, "scmi_perf.shmem", info->scmi_shmem);
		buf_append_fmt_u64(buf, cap, &len, "scmi_perf.mailbox", info->scmi_mailbox);
		buf_append_fmt_u32(buf, cap, &len, "scmi_perf.doorbell", info->scmi_doorbell);
	}

	buf_append_fmt_u64(buf, cap, &len, "pins.tlmm", info->tlmm);
	if (info->virtio_mmio != 0) {
		buf_append_fmt_u64(buf, cap, &len, "virtio.mmio", info->virtio_mmio);
		buf_append_fmt_u32(buf, cap, &len, "virtio.transports",
		    info->virtio_transports ? info->virtio_transports : 32u);
	}

	/* IPC & RPMh */
	buf_append_fmt_u64(buf, cap, &len, "ipc.aoss", info->ipc_aoss);
	buf_append_fmt_u64(buf, cap, &len, "ipc.ipcc", info->ipc_ipcc);
	if (info->ipc_ipcc_irq != 0) {
		buf_append_fmt_u32(buf, cap, &len, "ipc.ipcc_interrupt", info->ipc_ipcc_irq);
	}
	buf_append_fmt_u64(buf, cap, &len, "ipc.smem", info->ipc_smem);
	buf_append_fmt_u64(buf, cap, &len, "ipc.smem_size", info->ipc_smem_size);
	buf_append_fmt_u64(buf, cap, &len, "ipc.smem_lock", info->ipc_smem_lock);

	buf_append_fmt_u64(buf, cap, &len, "rpmh.cmd_db", info->rpmh_cmd_db);
	buf_append_fmt_u64(buf, cap, &len, "rpmh.cmd_db_size", info->rpmh_cmd_db_size);
	buf_append_fmt_u64(buf, cap, &len, "rpmh.rsc", info->rpmh_rsc);
	if (info->rpmh_tcs_offset != 0) {
		buf_append_fmt_u64(buf, cap, &len, "rpmh.tcs_offset", info->rpmh_tcs_offset);
	}

	/* SPMI & PMIC peripherals */
	buf_append_fmt_u64(buf, cap, &len, "spmi.core", info->spmi_core);
	buf_append_fmt_u64(buf, cap, &len, "spmi.cnfg", info->spmi_cnfg);
	buf_append_fmt_u64(buf, cap, &len, "spmi.observer", info->spmi_observer);
	buf_append_fmt_u64(buf, cap, &len, "spmi.channel_map", info->spmi_channel_map);
	buf_append_fmt_u64(buf, cap, &len, "spmi.channels", info->spmi_channels);
	if (info->has_spmi) {
		buf_append_fmt_u32(buf, cap, &len, "spmi.ee", info->spmi_ee);
		if (info->spmi_bus != 0) {
			buf_append_fmt_u32(buf, cap, &len, "spmi.bus", info->spmi_bus);
		}
	}
	if (info->buttons_pon != 0) {
		buf_append_fmt_u64(buf, cap, &len, "buttons.pon", info->buttons_pon);
		buf_append_fmt_str(buf, cap, &len, "buttons.pon_name", info->buttons_pon_name);
	}
	if (info->buttons_vol_up != 0) {
		buf_append_fmt_u64(buf, cap, &len, "buttons.volume_up", info->buttons_vol_up);
		buf_append_fmt_str(buf, cap, &len, "buttons.volume_up_name", info->buttons_vol_up_name);
	}
	if (info->rtc_peripheral != 0) {
		buf_append_fmt_u64(buf, cap, &len, "rtc.peripheral", info->rtc_peripheral);
		buf_append_fmt_str(buf, cap, &len, "rtc.name", info->rtc_name);
	}
	if (info->torch_flash != 0 && info->torch_alarm != 0) {
		buf_append_fmt_u64(buf, cap, &len, "torch.flash", info->torch_flash);
		buf_append_fmt_u64(buf, cap, &len, "torch.temp_alarm", info->torch_alarm);
	}

	/* SMMU & streams */
	buf_append_fmt_u64(buf, cap, &len, "smmu.apps", info->smmu_apps);
	if (info->audio_stream[0] != 0) {
		buf_append_fmt_u32(buf, cap, &len, "smmu.audio_stream[0]", info->audio_stream[0]);
		buf_append_fmt_u32(buf, cap, &len, "smmu.audio_stream[1]", info->audio_stream[1]);
	}
	if (info->wifi_stream[0] != 0) {
		buf_append_fmt_u32(buf, cap, &len, "smmu.wifi_stream[0]", info->wifi_stream[0]);
		buf_append_fmt_u32(buf, cap, &len, "smmu.wifi_stream[1]", info->wifi_stream[1]);
	}
	if (info->camera_stream[0] != 0) {
		buf_append_fmt_u32(buf, cap, &len, "smmu.camera_stream[0]", info->camera_stream[0]);
		buf_append_fmt_u32(buf, cap, &len, "smmu.camera_stream[1]", info->camera_stream[1]);
	}
	if (info->sensors_stream[0] != 0) {
		buf_append_fmt_u32(buf, cap, &len, "smmu.sensors_stream[0]", info->sensors_stream[0]);
		buf_append_fmt_u32(buf, cap, &len, "smmu.sensors_stream[1]", info->sensors_stream[1]);
	}
	if (info->ipa_stream[0] != 0) {
		buf_append_fmt_u32(buf, cap, &len, "smmu.ipa_stream[0]", info->ipa_stream[0]);
		buf_append_fmt_u32(buf, cap, &len, "smmu.ipa_stream[1]", info->ipa_stream[1]);
	}
	if (info->ipa_uc_stream[0] != 0) {
		buf_append_fmt_u32(buf, cap, &len, "smmu.ipa_uc_stream[0]", info->ipa_uc_stream[0]);
		buf_append_fmt_u32(buf, cap, &len, "smmu.ipa_uc_stream[1]", info->ipa_uc_stream[1]);
	}

	/* IPA & Modem */
	buf_append_fmt_u64(buf, cap, &len, "ipa.registers", info->ipa_registers);
	buf_append_fmt_u64(buf, cap, &len, "ipa.shared", info->ipa_shared);
	buf_append_fmt_u64(buf, cap, &len, "ipa.gsi", info->ipa_gsi);
	buf_append_fmt_u64(buf, cap, &len, "ipa.imem", info->ipa_imem);
	buf_append_fmt_u64(buf, cap, &len, "modem.memory", info->modem_memory);
	buf_append_fmt_u64(buf, cap, &len, "modem.memory_size", info->modem_memory_size);
	buf_append_fmt_u64(buf, cap, &len, "modem.buffer", info->modem_buffer);
	buf_append_fmt_u64(buf, cap, &len, "modem.ipa_memory", info->modem_ipa_memory);
	buf_append_fmt_u64(buf, cap, &len, "modem.ipa_memory_size", info->modem_ipa_memory_size);
	buf_append_fmt_str(buf, cap, &len, "modem.ipa_firmware", info->modem_ipa_firmware);

	/* ADSP, Wi-Fi & Bluetooth */
	if (info->adsp_memory != 0 && info->adsp_memory_size != 0) {
		buf_append(buf, cap, &len, "adsp.firmware fw\n");
		buf_append_fmt_u64(buf, cap, &len, "adsp.memory", info->adsp_memory);
		buf_append_fmt_u64(buf, cap, &len, "adsp.memory_size", info->adsp_memory_size);
	}
	if (info->wifi_dsp_memory != 0 && info->wifi_dsp_memory_size != 0) {
		buf_append_fmt_u32(buf, cap, &len, "wifi.radio_model", 0u);
		buf_append_fmt_u64(buf, cap, &len, "wifi.dsp_memory", info->wifi_dsp_memory);
		buf_append_fmt_u64(buf, cap, &len, "wifi.dsp_memory_size", info->wifi_dsp_memory_size);
		for (unsigned i = 0; i < 3u; i++) {
			char key[32];
			format_into(key, sizeof(key), "wifi.pin[%u]", i);
			buf_append_fmt_i16(buf, cap, &len, key, info->wifi_pin[i]);
		}
	}
	if (info->has_bt_wcn6750) {
		buf_append_fmt_u64(buf, cap, &len, "bt_wcn6750.serial_engine", info->bt_se);
		buf_append_fmt_u64(buf, cap, &len, "bt_wcn6750.wrapper", info->bt_wrapper);
		for (uint32_t i = 0; i < 6u; i++) {
			char key[32];

			if (info->bt_supply[i][0] != 0) {
				format_into(key, sizeof(key), "bt_wcn6750.supply[%u]", i);
				buf_append_fmt_str(buf, cap, &len, key, info->bt_supply[i]);
			}
		}
	}
	if (info->has_bt_uart) {
		buf_append_fmt_u64(buf, cap, &len, "bluetooth.serial_engine", info->bt_se);
		buf_append_fmt_u64(buf, cap, &len, "bluetooth.wrapper", info->bt_wrapper);
		if (info->bt_sw_ctrl >= 0) {
			buf_append_fmt_u32(buf, cap, &len, "bluetooth.sw_ctrl", (uint32_t)info->bt_sw_ctrl);
		}
		if (info->bt_enable_ppid != 0) {
			buf_append_fmt_u64(buf, cap, &len, "bluetooth.enable_ppid", info->bt_enable_ppid);
		}
	}

	/* Clocks, display, Adreno & TSENS */
	buf_append_fmt_u64(buf, cap, &len, "clocks.gcc", info->clocks_gcc);
	buf_append_fmt_u64(buf, cap, &len, "clocks.dispcc", info->clocks_dispcc);
	buf_append_fmt_u64(buf, cap, &len, "display.intf", info->display_intf);
	if (info->splash_base != 0 && info->splash_size != 0 &&
	    (plat->fb_base == 0 || plat->fb_base == info->splash_base)) {
		buf_append_fmt_u64(buf, cap, &len, "display.flip_region", info->splash_size);
	}
	buf_append_fmt_u64(buf, cap, &len, "adreno.gpu", info->adreno_gpu);
	buf_append_fmt_u64(buf, cap, &len, "adreno.gmu", info->adreno_gmu);
	buf_append_fmt_u64(buf, cap, &len, "adreno.gpucc", info->adreno_gpucc);
	buf_append_fmt_u64(buf, cap, &len, "adreno.cx_misc", info->adreno_cx_misc);
	buf_append_fmt_u64(buf, cap, &len, "adreno.rscc", info->adreno_rscc);
	buf_append_fmt_u64(buf, cap, &len, "adreno.smmu", info->adreno_smmu);
	buf_append_fmt_u64(buf, cap, &len, "adreno.pdc", info->adreno_pdc);
	buf_append_fmt_u64(buf, cap, &len, "adreno.qfprom", info->adreno_qfprom);

	if (info->gpu_auto && have_adreno_blocks) {
		buf_append_fmt_str(buf, cap, &len, "gpu.model", info->gpu_model);
		buf_append_fmt_str(buf, cap, &len, "gpu.firmware", "fw");
		buf_append_fmt_u64(buf, cap, &len, "gpu.chip_id", info->gpu_chip_id);
		buf_append_fmt_u64(buf, cap, &len, "gpu.zap_memory", info->gpu_zap_memory);
		buf_append_fmt_u64(buf, cap, &len, "gpu.gmem_bytes", info->gpu_gmem_bytes);
		buf_append_fmt_u64(buf, cap, &len, "gpu.primitive_fifo", info->gpu_primitive_fifo);
		buf_append_fmt_u64(buf, cap, &len, "gpu.hang_cycles", info->gpu_hang_cycles);
		if (info->gpu_speed_fuse != 0) {
			buf_append_fmt_u64(buf, cap, &len, "gpu.speed_fuse", info->gpu_speed_fuse);
			buf_append_fmt_u64(buf, cap, &len, "gpu.gaming_fuse", info->gpu_gaming_fuse);
		}
		if (info->gpu_gcc_debug_gpucc != 0) {
			buf_append_fmt_u64(buf, cap, &len, "gpu.gcc_debug_gpucc", info->gpu_gcc_debug_gpucc);
		}
		buf_append_fmt_u32(buf, cap, &len, "gpu.highest_bank_bit", info->gpu_highest_bank_bit);
		buf_append_fmt_u32(buf, cap, &len, "gpu.speed_count", info->gpu_speed_count);
		buf_append_fmt_u32(buf, cap, &len, "gpu.default_speed", info->gpu_default_speed);
		for (uint32_t i = 0; i < info->gpu_speed_count && i < 6u; i++) {
			char k1[32], k2[32];
			format_into(k1, sizeof(k1), "gpu.speeds_khz[%u]", i);
			format_into(k2, sizeof(k2), "gpu.speed_levels[%u]", i);
			buf_append_fmt_u32(buf, cap, &len, k1, info->gpu_speeds_khz[i]);
			buf_append_fmt_u32(buf, cap, &len, k2, info->gpu_speed_levels[i]);
		}
	}

	for (uint32_t i = 0; i < info->thermal_tsens_count && i < 8u; i++) {
		char key[32];
		format_into(key, sizeof(key), "thermal.tsens[%u]", i);
		buf_append_fmt_u64(buf, cap, &len, key, info->thermal_tsens[i]);
	}

	/* LPASS, Mic, Speaker & Haptic */
	buf_append_fmt_u64(buf, cap, &len, "lpass.tx_macro", info->lpass_tx_macro);
	buf_append_fmt_u64(buf, cap, &len, "lpass.va_macro", info->lpass_va_macro);
	buf_append_fmt_u64(buf, cap, &len, "lpass.tx_swr", info->lpass_tx_swr);
	buf_append_fmt_u64(buf, cap, &len, "lpass.tx_swr_hctl", info->lpass_tx_swr_hctl);
	buf_append_fmt_u64(buf, cap, &len, "lpass.lpi", info->lpass_lpi);
	buf_append_fmt_u64(buf, cap, &len, "lpass.lpi_slew", info->lpass_lpi_slew);
	if (info->mic_codec_reset >= 0) {
		buf_append_fmt_u32(buf, cap, &len, "mic.wired", 1u);
		buf_append_fmt_u32(buf, cap, &len, "mic.codec_reset", (uint32_t)info->mic_codec_reset);
	}
	if (info->has_speaker_pins) {
		for (unsigned i = 0; i < 4u; i++) {
			char key[32];
			format_into(key, sizeof(key), "speaker.sound_pin[%u]", i);
			buf_append_fmt_u32(buf, cap, &len, key, (uint32_t)info->speaker_pins[i]);
		}
	}
	if (info->has_haptic) {
		buf_append_fmt_u32(buf, cap, &len, "haptic.sda", (uint32_t)info->haptic_sda);
		buf_append_fmt_u32(buf, cap, &len, "haptic.scl", (uint32_t)info->haptic_scl);
		buf_append_fmt_u32(buf, cap, &len, "haptic.reset", (uint32_t)info->haptic_reset);
		buf_append_fmt_u32(buf, cap, &len, "haptic.interrupt", (uint32_t)info->haptic_irq);
	}

	/* Direct I2C IMU */
	if (info->imu_kind != 0 && info->imu_sda >= 0 && info->imu_scl >= 0) {
		buf_append_fmt_u32(buf, cap, &len, "imu.sda", (uint32_t)info->imu_sda);
		buf_append_fmt_u32(buf, cap, &len, "imu.scl", (uint32_t)info->imu_scl);
		buf_append_fmt_u32(buf, cap, &len, "imu.interrupt",
		    info->imu_irq >= 0 ? (uint32_t)info->imu_irq : 0u);
		buf_append_fmt_u64(buf, cap, &len, "imu.address", info->imu_address);
		buf_append_fmt_u32(buf, cap, &len, "imu.full_scale", 4u);
		buf_append(buf, cap, &len,
		    "imu.axis[0] 0\nimu.axis[1] 1\nimu.axis[2] 2\n"
		    "imu.sign[0] 1\nimu.sign[1] 1\nimu.sign[2] 1\n");
	}

	/* Direct I2C Touch */
	if (info->has_touch_i2c) {
		buf_append_fmt_u32(buf, cap, &len, "touch_i2c.sda", (uint32_t)info->touch_i2c_sda);
		buf_append_fmt_u32(buf, cap, &len, "touch_i2c.scl", (uint32_t)info->touch_i2c_scl);
		buf_append_fmt_u32(buf, cap, &len, "touch_i2c.interrupt", (uint32_t)info->touch_i2c_irq);
		buf_append_fmt_u32(buf, cap, &len, "touch_i2c.reset", (uint32_t)info->touch_i2c_reset);
		buf_append_fmt_u64(buf, cap, &len, "touch_i2c.address", info->touch_i2c_address);
		buf_append_fmt_u32(buf, cap, &len, "touch_i2c.contacts", 10u);
		buf_append_fmt_u32(buf, cap, &len, "touch_i2c.max_x", info->touch_i2c_max_x);
		buf_append_fmt_u32(buf, cap, &len, "touch_i2c.max_y", info->touch_i2c_max_y);
		buf_append(buf, cap, &len, "touch_i2c.analog_enable -1\n");
	}

	/* SPI Touch */
	if (info->touch_kind != 0 && info->touch_se != 0) {
		buf_append_fmt_u64(buf, cap, &len, "touch.serial_engine", info->touch_se);
		buf_append_fmt_u32(buf, cap, &len, "touch.data_in", (uint32_t)info->touch_pins[0]);
		buf_append_fmt_u32(buf, cap, &len, "touch.data_out", (uint32_t)info->touch_pins[1]);
		buf_append_fmt_u32(buf, cap, &len, "touch.clock", (uint32_t)info->touch_pins[2]);
		buf_append_fmt_u32(buf, cap, &len, "touch.chip_select", (uint32_t)info->touch_pins[3]);
		buf_append_fmt_u32(buf, cap, &len, "touch.interrupt", (uint32_t)info->touch_irq);
		buf_append_fmt_i16(buf, cap, &len, "touch.reset", info->touch_reset);
		buf_append_fmt_i16(buf, cap, &len, "touch.analog_enable", info->touch_avdd);
		buf_append(buf, cap, &len, "touch.vendor_pin[0] -1\ntouch.vendor_pin[1] -1\n");
		buf_append_fmt_str(buf, cap, &len, "touch.io_supply", info->touch_io_supply);
		buf_append_fmt_str(buf, cap, &len, "touch.analog_supply", info->touch_analog_supply);
		if (info->touch_max_x != 0 && info->touch_max_y != 0) {
			buf_append_fmt_u32(buf, cap, &len, "touch.max_x", info->touch_max_x);
			buf_append_fmt_u32(buf, cap, &len, "touch.max_y", info->touch_max_y);
		}
		if (info->touch_novatek_reg[0] != 0 || info->touch_novatek_reg[1] != 0) {
			buf_append_fmt_u64(buf, cap, &len, "touch.novatek_register[0]", info->touch_novatek_reg[0]);
			buf_append_fmt_u64(buf, cap, &len, "touch.novatek_register[1]", info->touch_novatek_reg[1]);
		}
	}
	return len;
}

static uint32_t
uefi_synthesize_generic_text(char *buf, uint32_t cap, const struct platform *plat, int has_charger)
{
	uint32_t len = 0;

	if (cap < 64 || plat == NULL) {
		return 0;
	}
	format_into(buf, cap,
	    "darwin-board 1\n"
	    "name %s\n"
	    "description UEFI Generic ARM64\n"
	    "soc generic\n"
	    "features %s\n"
	    "loader.name %s\n"
	    "loader.io_base 0x%x\n"
	    "loader.io_size 0x%x\n"
	    "loader.gic_dist 0x%x\n"
	    "loader.gic_redist 0x%x\n"
	    "loader.gic_redist_size 0x%x\n"
	    "loader.psci_hvc %d\n"
	    "loader.uefi_charger %d\n"
	    "loader.cores %d\n"
	    "loader.core_shift %d\n"
	    "loader.fb_base 0x%x\n"
	    "backlight.type 2\n",
	    plat->name,
	    has_charger ? "battery-uefi" : "",
	    plat->name,
	    (uint64_t)plat->io_base, (uint64_t)plat->io_size,
	    (uint64_t)plat->gic_dist, (uint64_t)plat->gic_redist, (uint64_t)plat->gic_redist_size,
	    (uint64_t)plat->psci_hvc, (uint64_t)plat->uefi_charger,
	    (uint64_t)plat->cores, (uint64_t)plat->core_shift,
	    (uint64_t)plat->fb_base);
	while (len < cap && buf[len] != 0) {
		len++;
	}
	return len;
}

#ifndef UEFI_FDT_TEST
static int
guid_eq(const efi_guid *a, const efi_guid *b)
{
	return memcmp(a, b, sizeof(*a)) == 0;
}

static void
uefi_fdt_discover(void)
{
	static const efi_guid dtb_guid = UEFI_DTB_GUID;
	static const efi_guid charger_ex_guid = QCOM_CHARGER_EX_GUID;
	static const efi_guid qcom_charger_guid = QCOM_CHARGER_GUID;
	void *p = NULL;
	efi_status s;

	memset(&uefi_fdt, 0, sizeof(uefi_fdt));
	if (ST == NULL || ST->tables == NULL) {
		return;
	}
	for (uint64_t i = 0; i < ST->nr_tables; i++) {
		if (guid_eq(&ST->tables[i].guid, &dtb_guid) && ST->tables[i].table != NULL) {
			uefi_fdt_parse(ST->tables[i].table, FDT_MAX_SIZE, &uefi_fdt);
			break;
		}
	}
	s = BS->locate_protocol(&charger_ex_guid, NULL, &p);
	if (!EFI_ERROR(s) && p != NULL) {
		uefi_fdt.has_charger = 1;
	} else {
		p = NULL;
		s = BS->locate_protocol(&qcom_charger_guid, NULL, &p);
		if (!EFI_ERROR(s) && p != NULL) {
			uefi_fdt.has_charger = 1;
		}
	}
	if (uefi_fdt.found) {
		print("fdt: model \"%s\" soc \"%s\" cpus %d gic %x ufs %x irq %u spmi %d scmi %d gpu %d touch %d\n",
		    uefi_fdt.model, uefi_fdt.soc, (uint64_t)uefi_fdt.cores,
		    uefi_fdt.gic_dist, uefi_fdt.ufs, (unsigned)uefi_fdt.ufs_irq,
		    (uint64_t)uefi_fdt.has_spmi, (uint64_t)uefi_fdt.has_scmi,
		    (uint64_t)uefi_fdt.gpu_auto, (uint64_t)uefi_fdt.touch_kind);
	}
}
#endif
