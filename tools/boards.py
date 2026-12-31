#!/usr/bin/env python3
"""The boards this project knows, as data: pexpert/boards/NAME/board.dts and the soc.dtsi beside it.

  tools/boards.py list                 the boards, one a line
  tools/boards.py show BOARD           one board with its SoC's values filled in
  tools/boards.py status BOARD         what the board has on, what it could turn on, what the rest waits for
  tools/boards.py doctor BOARD         a package being started, by the steps of doc/porting/porting.md: what is
                                       there, what is left to fill in, what comes next; non-zero while
                                       tools/boards.py check refuses it
  tools/boards.py check                validate every file; non-zero exit and the reasons if one is wrong
  tools/boards.py gen [--out DIR]      write the tables the code is built with, for the boards that are there:
                                       the kernel's (board_table.h), the loader's (platforms.h) and
                                       user space's (user_boards.h), into DIR (build/boards). The builds
                                       and the tests run this themselves.
  tools/boards.py compare BOARD --dts FILE [--panel NODE]
                                       a board and its SoC file against an Android device tree: each value as
                                       in the tree, different, or not in a tree at all; non-zero if one differs
  tools/boards.py new NAME --soc SOC [--dts FILE [--panel NODE]]
                                       start pexpert/boards/NAME/board.dts and its soc.dtsi (a copy of another
                                       package's when one has that SoC);
                                       with --dts, fill in what an Android device tree source says
  tools/boards.py convert FILE.toml...  a board.toml or SOC.toml of before as board.dts or SOC.dtsi, beside it,
                                       comments kept (the .toml is left for you to remove)

A board file says what a device has; its package's soc.dtsi says where the blocks of its chip are. The kernel is built with one table of the boards that are there and picks its row
at boot by /chosen/darwin-board. doc/porting/porting.md walks through adding a device.

The files are written as a device tree source is, the syntax a porter reads in the phone's Android tree
(tools/boardfile.py says what of it they take).

A board is a device package: a directory NAME with board.dts and soc.dtsi in it. Packages are looked
for in pexpert/boards/ and in the directories of --devices DIR and of DARWIN_DEVICES.
The repository itself has the emulator's board and a template; phones are packages kept apart from it
(tools/device.py brings one in).
"""
import argparse
import os
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import boarddata  # noqa: E402
import boardfile  # noqa: E402
from devicetree import compatibles, from_dts  # noqa: E402  (what a device tree says of a board: tools/devicetree.py)

ROOT = Path(__file__).resolve().parents[1]
DEVICES = ROOT / 'pexpert/boards'
# where packages were before (devices/ at the top): still looked in, after DEVICES, for a checkout that has some there
OLD_DEVICES = 'devices'
BOARD_HEADER = ROOT / 'bsd/dev/board/core/board.h'
# What `gen` writes, into one directory (--out; build/boards unless told otherwise). None of it is kept
# in the repository: it is made from whichever device packages are there when something is built.
OUT = ROOT / 'build/boards'
KERNEL_TABLE = 'board_table.h'   # the kernel's table (bsd/dev/board/core/board.c includes it)
LOADER_TABLE = 'platforms.h'            # the loader's (boot/loader/src/platform.h includes it)
FIELDS_TABLE = 'board_fields.h'  # where each member of a row lies (bsd/dev/board/core/opencore_import.c)
USER_TABLE = 'user_boards.h'          # user space's
# Where else device packages are looked for, besides pexpert/boards/: the directories of --devices and of
# DARWIN_DEVICES (as PATH is written). A package is DIR/NAME/board.dts with DIR/NAME/soc.dtsi.
MORE_DEVICES = []

NAME = re.compile(r'^[a-z0-9][a-z0-9-]*$')



class U64(int):
    """A number of up to 64 bits (an address the loader works with), where int means 32."""


# The streams of the SoC's SMMU that parts' DMA comes in on, each [stream ID, mask] (smmu { } of the SoC file)
SMMU_STREAMS = ('audio_stream', 'wifi_stream', 'camera_stream', 'sensors_stream', 'ipa_stream', 'ipa_uc_stream')
# key: (type, required). Types: str, int (32-bit), U64, bool, [int] and so on; a tuple of strings is a choice.
TSENS_MAX = 8   # DARWIN_TSENS_MAX (bsd/dev/board/core/board.h)
CAMERA_CLOCKS = 8       # DARWIN_CAMERA_CLOCKS (the same)
# where camcc has what the camera's driver switches (offsets in it, and the GCC's camera clocks in the GCC):
# one each, and a list each of the MCLKs and of the CSI receivers' clocks
CAMCC_OFFSETS = ('top_gdsc', 'pll0', 'pll2', 'slow_ahb_rcg', 'camnoc_axi_rcg', 'cphy_rx_rcg', 'ife_csid_rcg', 'ife_rcg',
                 'cpas_ahb_branch', 'camnoc_axi_branch', 'ife_csid_branch', 'ife_cphy_rx_branch', 'ife_branch',
                 'gcc_ahb_branch', 'gcc_xo_branch', 'gcc_hf_axi_branch', 'gcc_sf_axi_branch')
CAMCC_LISTS = ('mclk_rcg', 'mclk_branch', 'csiphy_branch', 'csiphy_timer_rcg', 'csiphy_timer_branch')
# ... and how its PLLs are configured (cam_cc_pllN_config: how many values each), and which RCG source each output is
CAMCC_PLLS = {'pll0_config': 9, 'pll2_config': 5}
CAMCC_SOURCES = ('pll0_even_source', 'pll0_odd_source', 'pll2_source')

# the layouts of the cores' frequency hardware (bsd/dev/board/cpufreq/cpufreq_hw.h): EPSS (the default), the OSM's firmware before it;
# and how far into a group's block each reaches (its last register, the row wanted, and 4)
CPUFREQ_BLOCKS = ('epss', 'osm')
CPUFREQ_EXTENT = {'epss': 0x324, 'osm': 0x924}

SOC_SCHEMA = {
    '': {'name': (str, True), 'description': (str, True)},
    'platform': {'io_base': (U64, False), 'io_size': (U64, False), 'gic_dist': (U64, True), 'gic_redist': (U64, True),
                 'gic_redist_size': (U64, False), 'gic_redist_stride': (U64, False), 'uart': (U64, False),
                 'ufs': (U64, False), 'ufs_irq': (int, False),
                 'cores': (int, True), 'core_shift': (int, True), 'small_cores': (int, False),
                 'psci': (('smc', 'hvc'), True), 'timeout_scale': (int, False)},
    'clocks': {'gcc': (int, True), 'gcc_disp_ahb_cbcr': (int, False), 'dispcc': (int, False),
               'dispcc_mdss_gdscr': (int, False), 'dispcc_mdss_ahb_cbcr': (int, False),
               'dispcc_mdss_pclk0_cbcr': (int, False), 'dispcc_mdss_mdp_cbcr': (int, False)},
    'display': {'dsi0': (int, True), 'intf1': (int, False), 'scanout_pipe': (int, False), 'scanout_flush_bit': (int, False),
                'ctl0': (int, False)},
    'thermal': {'tsens': ([int], True)},
    'spmi': {'core': (int, True), 'cnfg': (int, True), 'observer': (int, True), 'channels': (int, False),
             'ee': (int, False), 'channel_map': (int, False), 'bus': (int, False)},
    'adreno': {'gpu': (int, True), 'gmu': (int, True), 'gpucc': (int, True), 'cx_misc': (int, True), 'rscc': (int, True),
               'smmu': (int, True), 'pdc': (int, True), 'qfprom': (int, True), 'tsens': (int, False)},
    'pins': {'tlmm': (int, True)},
    'smmu': {'apps': (int, True), **{key: ([int], False) for key in SMMU_STREAMS}},
    'camera': {'camcc': (int, True), 'ife': (int, True), 'csid': (int, True), 'csiphy': (int, True),
               **{key: (int, True) for key in CAMCC_OFFSETS + CAMCC_SOURCES},
               **{key: ([int], True) for key in CAMCC_LISTS + tuple(CAMCC_PLLS)}},
    'lpass': {'tx_macro': (int, True), 'va_macro': (int, True), 'tx_swr': (int, True), 'tx_swr_hctl': (int, True),
              'lpi': (int, True), 'lpi_slew': (int, True), 'swr_tx_pins': ([int], True), 'swr_tx_slew': ([int], True)},
    'ipc': {'aoss': (int, True), 'ipcc': (int, True), 'smem': (int, True), 'smem_size': (int, True),
            'smem_lock': (int, True), 'ipcc_interrupt': (int, False)},
    'ipa': {'registers': (int, True), 'shared': (int, True), 'gsi': (int, True), 'imem': (int, True)},
    'rpmh': {'cmd_db': (int, True), 'cmd_db_size': (int, True), 'rsc': (int, True), 'tcs_offset': (int, True)},
    'scmi_perf': {'shmem': (int, True), 'mailbox': (int, True), 'doorbell': (int, True)},
    'virtio': {'mmio': (int, True), 'transports': (int, True)},
    'cpufreq': {'block': (CPUFREQ_BLOCKS, False), 'epss': (int, True), 'epss_domain_size': (int, True),
                'domains': ([int], False), 'domain_cores': ([int], True)},
}
# a camera sensor's supply: a regulator of the sensors' PMIC at a set point (a PM8008's LDO1 to LDO7: it has no more), or one
# that a pin of the SoC switches
SUPPLY = re.compile(r'ldo([1-7]) (\d{3,4})mV|gpio(\d{1,3}) (\d{3,4})mV (\d{1,4})us')
# the supply a lens motor may need switched on: an RPMh regulator by its name in the command database, at a voltage
FOCUS_SUPPLY = re.compile(r'([a-z]{3,4}[a-z]?[0-9]{1,2}) (\d{3,4})mV')
# the sensor chips the camera driver knows (bsd/dev/board/media/camera_power.c, chips[]: their registers, colour order and gains)
CAMERA_CHIPS = ('OV02B10', 'S5KHM2SD', 'OV16A1Q', 'S5K4H7')
CAMERA_SENSOR = {'name': (str, True), 'chip': (CAMERA_CHIPS, True), 'cci': ([int], True), 'pins': ([int], True),
                 'reset': (int, True), 'mclk': (int, True), 'mclk_pin': (int, True), 'csiphy': (int, True),
                 'vana': (SUPPLY, False), 'vdig': (SUPPLY, False), 'vio': (SUPPLY, False),
                 'focus_motor': (('dw9800',), False), 'focus_supply': (FOCUS_SUPPLY, False), 'upside_down': (bool, False)}
CAMERA_SENSORS_MOST = 4         # (struct darwin_board's room)
BOARD_SCHEMA = {
    '': {'name': (str, True), 'description': (str, True), 'soc': (str, True), 'features': ([str], True)},
    'backlight': {'type': (('dcs', 'soft', 'none'), True), 'panel_mode': (('command', 'video'), False),
                  'min': (int, False), 'max': (int, False), 'restore': (int, False), 'bytes': (int, False),
                  'byte_order': (('msb-first', 'lsb-first'), False)},
    'thermal': {'floor_mhz': ([int], False)},
    'torch': {'flash': (int, True), 'alarm': (int, True)},
    'haptic': {'sda': (int, True), 'scl': (int, True), 'reset': (int, True), 'interrupt': (int, True),
               'f0_calibration': (int, True)},
    'imu': {'sda': (int, True), 'scl': (int, True), 'interrupt': (int, True), 'address': (int, True),
            'full_scale': (int, True), 'mount': ([str], True)},
    'touch': {'serial_engine': (int, True), 'clocks': ([int], True), 'vote_register': (int, True), 'votes': ([int], True),
              'bus_pins': ([int], True),
              'interrupt': (int, True), 'reset': (int, False), 'io_supply': (str, False), 'analog_supply': (str, False),
              'analog_enable': (int, False), 'vendor_pins': ([int], False), 'coordinates': ([int], False),
              'novatek_registers': ([int], False)},
    # a touch controller on two of the SoC's pins as I2C (bsd/dev/board/input/ft5x06.c): nothing of a serial engine's
    'touch_i2c': {'sda': (int, True), 'scl': (int, True), 'interrupt': (int, True), 'reset': (int, True),
                  'address': (int, True), 'contacts': (int, True), 'coordinates': ([int], True),
                  'io_supply': (str, False), 'analog_supply': (str, False), 'analog_millivolts': (int, False),
                  'analog_enable': (int, False)},
    'bluetooth': {'serial_engine': (int, True), 'wrapper': (int, True), 'clocks': ([int], True),
                  'clock_source': (int, True), 'vote_register': (int, True), 'votes': ([int], True),
                  'uart_pins': ([int], True), 'uart_function': (int, True), 'enable_ppid': (int, True),
                  'sw_ctrl': (int, True), 'supplies': ([str], True), 'supply_mv': ([int], True), 'rf_clock': (str, True),
                  'firmware': (str, False), 'rampatch': (str, False), 'nvm': (str, False)},
    'bt_wcn6750': {'serial_engine': (int, True), 'wrapper': (int, True), 'supplies': ([str], False)},
    'speaker': {'sda': (int, True), 'scl': (int, True), 'addresses': ([int], True), 'interrupts': ([int], True),
                'sound_pins': ([int], True), 'sound_function': (int, True), 'tdm': (int, False)},
    'buttons': {'pon': (int, True), 'volume_up': (int, True), 'pon_name': (str, False), 'volume_up_name': (str, False)},
    'rtc': {'peripheral': (int, True), 'name': (str, False)},
    'adsp': {'firmware': (str, True), 'memory': (int, True), 'memory_size': (int, True),
             'charge_counter_divisor': (int, False)},
    'modem': {'memory': (int, True), 'memory_size': (int, True), 'buffer': (int, True), 'ipa_firmware': (str, True),
              'ipa_memory': (int, True), 'ipa_memory_size': (int, True)},
    'gpu': {'model': (str, True), 'chip_id': (int, True), 'firmware': (str, True), 'gmem_kb': (int, True),
            'primitive_fifo': (int, True), 'hang_cycles': (int, True), 'uche_cmdq_config': (int, False),
            'speed_fuse': (int, True), 'gaming_fuse': (int, True), 'highest_bank_bit': (int, True),
            'gcc_debug_gpucc': (int, True), 'zap_must_authenticate': (bool, False), 'zap_memory': (int, False),
            'speeds_khz': ([int], True), 'speed_levels': ([int], True), 'default_speed': (int, True), 'speed_bins': ([int], False),
            'alt_model': (str, False), 'alt_bins': ([int], False)},
    'mic': {'codec_reset': (int, True)},
    'camera': {'pmic_pins': ([int], True), 'pmic_reset': (int, True), 'sensors': ([CAMERA_SENSOR], True), 'test_sensor': (str, False),
               'darwin_sensor': (str, False), 'darwin_front': (str, False)},
    'screen': {'statusbar_leading_shift': (int, True), 'flip_region': (int, False)},
    'wifi': {'radio_model': (int, True), 'early_pool_mb': (int, False), 'dsp_memory': (int, False),
             'board_data': (str, False), 'regdb': (str, False),
             'dsp_memory_size': (int, False), 'pins': ([int], False), 'supplies': ([str], False),
             'radio_addresses': (int, False), 'msi_register': (int, False)},
    'storage': {'type_guid': (str, True), 'unique_guid': (str, True), 'first_lba': (U64, True), 'last_lba': (U64, True),
                'write_first': (U64, True)},
    'loader': {'fb_base': (U64, False), 'log_other_cpu': (bool, False), 'uefi_charger': (bool, False)},
    'uefi': {'fd_base': (U64, True), 'fd_size': (int, True), 'header_version': (int, False)},
    'boot': {'fastboot_product': (str, True), 'cpus': (int, True), 'bootargs': ([str], True)},
}
# every key and section name with an underscore, as a word: what as_written() writes with dashes
KEY_WITH_UNDERSCORE = re.compile(r'(?<![\w.])(' + '|'.join(sorted(
    {key for schema in (SOC_SCHEMA, BOARD_SCHEMA) for section, keys in schema.items() for key in list(keys) + [section]
     if '_' in key} | {key for key in CAMERA_SENSOR if '_' in key}, key=len, reverse=True)) + r')(?![\w(=])')
# what a feature needs of the SoC file: a board cannot list a feature its SoC has no addresses for
FEATURE_NEEDS = {'bluetooth-wcn-uart': ('pins', 'clocks', 'rpmh', 'spmi'), 'virtio': ('virtio',), 'cpufreq-scmi': ('scmi_perf',), 'cpufreq-epss': ('cpufreq',), 'display-scan': ('display',), 'buttons-pmic': ('spmi',),
                 'torch-pm8350c': ('spmi',), 'ddr-rpmh': ('rpmh',),
                 'camera-sm7325': ('spmi', 'pins', 'clocks', 'rpmh', 'smmu', 'camera'),
                 'gpu-a660': ('adreno', 'clocks', 'rpmh'),
                 # the part drivers that drive the SoC's pins, switch a bus's clocks on in the GCC, ask RPMh
                 # for a part's supply, and give a device its addresses in the SMMU
                 'touch-goodix': ('pins', 'clocks', 'rpmh'), 'touch-ft3658u': ('pins', 'clocks', 'rpmh'),
                 'touch-spi': ('pins', 'clocks', 'rpmh'),
                 'touch-synaptics': ('pins', 'clocks', 'rpmh'),
                 'touch-ft5x06': ('pins',),      # (and rpmh, if its touch_i2c names a supply: feature_needs())
                 'speaker-aw88261': ('pins', 'clocks', 'rpmh', 'smmu'), 'haptic-aw86927': ('pins',),
                 'imu-lsm6dso': ('pins',), 'imu-bmi160': ('pins',),
                 'adsp': ('rpmh', 'ipc'), 'wifi-wcn6750': ('rpmh', 'pins', 'spmi', 'ipc', 'smmu'), 'mic-wcd938x': ('pins', 'lpass'),
                 'modem-sm7325': ('ipc', 'rpmh', 'smmu', 'ipa'),
                 'bluetooth-wcn6750': ('pins', 'clocks', 'rpmh')}
# ... and the streams of the SMMU that a part's DMA comes in on: each [stream ID, mask], from the device tree's iommus
STREAMS_OF = {'speaker-aw88261': ('audio_stream',), 'wifi-wcn6750': ('wifi_stream',), 'camera-sm7325': ('camera_stream',),
              'modem-sm7325': ('ipa_stream', 'ipa_uc_stream')}
WRITES_TO_PMIC = ('bluetooth-wcn-uart', 'torch-pm8350c', 'camera-sm7325')    # ... these through the arbiter's channels as well
# The boot arguments that start a feature's driver, as a porter is to try them: the level that only looks
# first where there is one. (doc/boot/boot-args.md has every argument; a test holds these names to it.)
FEATURE_BOOTARGS = {
    'bluetooth-wcn-uart': 'bt=-1 looks; bt=1 powers and identifies; bt=2 then hands it to Darwin',
    'cpufreq-scmi': 'scmi_perf=1',
    'cpufreq-epss': 'cpufreq=1',
    'ddr-rpmh': 'ddr=1 looks; ddr=2 with cpufreq=1 votes',
    'battery-uefi': 'battery=1',
    'buttons-pmic': 'buttons=1',
    'adsp': 'adsp=1',
    'display-scan': 'fb_scan=1, the default',
    'gpu-a660': 'gpu=1',
    'virtio': 'virtio_net=1, virtio_input=1',
    'touch-goodix': 'touchscreen=1',
    'touch-ft3658u': 'touchscreen=1',
    'touch-synaptics': 'touchscreen=-1 logs; touchscreen=1',
    'touch-ft5x06': 'touchscreen=-1 looks; touchscreen=1',
    'touch-spi': 'touchscreen=-1 looks; touchscreen=1',
    'speaker-aw88261': 'speaker_probe=N looks; sound=N with adsp=1',
    'haptic-aw86927': 'haptic=N',
    'imu-lsm6dso': 'sensors=1 looks; sensors=2 follows the orientation',
    'imu-bmi160': 'sensors=1 looks; sensors=2 follows the orientation',
    'torch-pm8350c': 'torch=1 looks; torch=3 is the light for Darwin',
    'camera-sm7325': 'cam=N',
    'wifi-wcn6750': 'wifi=1',
    'mic-wcd938x': 'mic=N with adsp=1',
    'modem-sm7325': 'modem=1',
    'bluetooth-wcn6750': 'bt=-1 looks; bt=1 identifies the controller; bt=2 is Bluetooth for Darwin',
}
# features that are a driver of one part as one phone has it wired, by the first word of their names
PART_DRIVERS = ('bluetooth', 'touch', 'speaker', 'haptic', 'imu', 'torch', 'camera', 'wifi', 'mic', 'modem')
# ... and of the board's own file
FEATURE_NEEDS_OF_BOARD = {'bluetooth-wcn-uart': 'bluetooth', 'gpu-a660': 'gpu', 'adsp': 'adsp', 'buttons-pmic': 'buttons', 'torch-pm8350c': 'torch',
                          'haptic-aw86927': 'haptic', 'speaker-aw88261': 'speaker', 'mic-wcd938x': 'mic', 'touch-goodix': 'touch',
                          'touch-ft3658u': 'touch', 'touch-spi': 'touch', 'touch-synaptics': 'touch', 'touch-ft5x06': 'touch_i2c', 'camera-sm7325': 'camera', 'imu-lsm6dso': 'imu',
                          'imu-bmi160': 'imu', 'bluetooth-wcn6750': 'bt_wcn6750',
                          'modem-sm7325': 'modem'}
# the feature to begin with, by the maker the phone's tree names
TOUCH_FEATURE_OF = {'goodix': '"touch-goodix"', 'focaltech': '"touch-ft3658u"', 'novatek': '"touch-spi"', 'synaptics': '"touch-spi"'}
# ... and what a controller's driver uses of [touch] beyond what every one needs
TOUCH_NEEDS = {'touch-goodix': ('reset', 'io_supply', 'analog_enable', 'vendor_pins', 'coordinates'),
               'touch-ft3658u': ('reset', 'io_supply', 'analog_supply'),
               'touch-synaptics': ('reset', 'analog_supply', 'analog_enable')}
# the touch controllers' drivers, each a feature: a board has one controller, and lists the one to begin with (board/
# drivers.c starts it, and goes on to the others on SPI when nobody answers)
TOUCH_CHIPS = ('touch-goodix', 'touch-ft3658u', 'touch-spi', 'touch-synaptics', 'touch-ft5x06')
# what a chip of the FT5x06 family can say (bsd/dev/board/input/ft5x06_report.h): so many fingers, coordinates of 12 bits; and the
# analog supply its data sheets allow, 2.6 to 3.6 V
FT5X06_CONTACTS, FT5X06_COORDINATE_MAX, FT5X06_ANALOG_MV = 10, 0xfff, (2600, 3600)
MODEM_BUFFER_SIZE = 0x280000    # (bsd/dev/board/modem/rmtfs.c: RMTFS_BUFFER_SIZE)
GPU_SPEEDS = 6          # (struct darwin_board: gpu.speeds_khz)
GPU_SPEED_BINS = 8      # (... gpu.speed_bins)
# the accelerometer's ranges an LSM6DSO has (bsd/dev/board/sensors/lsm6dso_core.h), in g; a BMI160 has the same four (bsd/dev/board/sensors/bmi160_core.h)
IMU_FULL_SCALES = (2, 4, 8, 16)
# the motion sensor's chips, each a feature: bsd/dev/board/sensors/imu.c drives the one the board lists, on the one [imu]
IMU_CHIPS = ('imu-lsm6dso', 'imu-bmi160')
# one of Darwin's axes as the chip's: "x", "-y", ... (imu { } mount; bsd/dev/board/sensors/sensor_axes_core.h)
IMU_AXIS = re.compile(r'([+-]?)([xyz])')


def imu_mounting(mount):
    """An imu { } mount (three of "x", "-y", ...: Darwin's x, y and z as the chip's axes) as (axis, sign), the two
    lists of struct darwin_board's imu; None when it is not a turn of the chip (each of the chip's axes once)."""
    found = [IMU_AXIS.fullmatch(text) if isinstance(text, str) else None for text in mount]
    if len(found) != 3 or None in found:
        return None
    axis = ['xyz'.index(m[2]) for m in found]
    if sorted(axis) != [0, 1, 2]:
        return None
    return axis, [-1 if m[1] == '-' else 1 for m in found]


def shown(path):
    """A path as it is said to people: from the repository's top where it is inside it."""
    try:
        return Path(path).resolve().relative_to(ROOT.resolve())
    except ValueError:
        return Path(path)


def environment_devices():
    """Read the package search path for imported users of load() as well as the CLI."""
    return [Path(d) for d in os.environ.get('DARWIN_DEVICES', '').split(os.pathsep) if d]


def board_files():
    """Every device package's board file, pexpert/boards/'s first (the template is not a board)."""
    seen = {}
    old = ROOT / OLD_DEVICES
    for directory in [DEVICES] + ([old] if old.is_dir() and old != DEVICES else []) + MORE_DEVICES + environment_devices():
        for path in sorted(Path(directory).glob('*/board.dts')):
            if not path.parent.name.startswith(('_', '.')):
                seen.setdefault(path.parent.name, path)
    return [seen[name] for name in sorted(seen)]


def as_written(text):
    """What the tool says, in the files' own terms: a section is a node (`speaker { }`), a key is written with
    dashes (`dsp-memory`), a camera's sensors are its sensor@N nodes."""
    text = re.sub(r'\[([a-z][a-z0-9_]*)\](?!\()', lambda m: f'{m[1].replace("_", "-")} {{ }}', text)
    return KEY_WITH_UNDERSCORE.sub(lambda m: m[0].replace('_', '-'), text)


class Problems(list):
    def add(self, where, what):
        self.append(as_written(f'{where}: {what}'))


def perhaps(word, choices):
    """', perhaps "X"' (or "X" or "Y") when WORD looks like a slip of one or two of CHOICES; '' when none is close."""
    import difflib
    choices = list(choices)
    lower = {choice.lower(): choice for choice in choices}
    found = [lower[match] for match in difflib.get_close_matches(word.lower(), list(lower), n=2, cutoff=0.6)]
    if not found:
        found = [choice for choice in choices if choice.lower().startswith(word.lower())][:2] if len(word) > 2 else []
    return ', perhaps ' + ' or '.join(f'"{choice}"' for choice in sorted(found)) if found else ''


def feature_bits():
    """The features the kernel knows, DARWIN_HAS_* of board/board.h: [(bit, name as board.dts spells it)]."""
    found = re.findall(r'^\s*DARWIN_HAS_([A-Z0-9_]+)\s*=\s*1u\s*<<\s*(\d+)', BOARD_HEADER.read_text(), re.M)
    return sorted((int(bit), name.lower().replace('_', '-')) for name, bit in found)


def features_of_header():
    """... as a dictionary from that spelling to the C name."""
    return {name: 'DARWIN_HAS_' + name.upper().replace('-', '_') for _, name in feature_bits()}


# what of [clocks] the display's registers need before they can be touched: asked for by what touches them
DISPLAY_CLOCKS = ('gcc_disp_ahb_cbcr', 'dispcc', 'dispcc_mdss_gdscr', 'dispcc_mdss_ahb_cbcr')


def clocks_missing(soc, keys=DISPLAY_CLOCKS):
    """The keys of the SoC file's [clocks] that are not there, as text; '' when all are (or the section is not)."""
    clocks = soc.get('clocks')
    return ', '.join(key for key in keys if key not in clocks) if isinstance(clocks, dict) else ''


def feature_needs(feature, board, soc):
    """What a board that lists the feature must have and has not, in words; [] when it has everything."""
    soc_file = 'soc.dtsi'
    needs = []
    for section in FEATURE_NEEDS.get(feature, ()):
        if section not in soc:
            needs.append(f'[{section}] in {soc_file}')
    section = FEATURE_NEEDS_OF_BOARD.get(feature)
    if section and section not in board:
        needs.append(f'[{section}] in the board file')
    touch = board.get('touch')
    if isinstance(touch, dict) and any(key not in touch for key in TOUCH_NEEDS.get(feature, ())):
        needs.append(' and '.join(key for key in TOUCH_NEEDS[feature] if key not in touch) + ' in [touch] of the board file')
    wired = board.get('touch_i2c')
    if feature == 'touch-ft5x06' and isinstance(wired, dict) and ('io_supply' in wired or 'analog_supply' in wired) and \
            'rpmh' not in soc:
        needs.append(f'[rpmh] in {soc_file} (its [touch_i2c] names a supply, which is asked of RPMh)')
    spmi, display = soc.get('spmi'), soc.get('display')
    if feature in WRITES_TO_PMIC and isinstance(spmi, dict) and 'channels' not in spmi:
        needs.append(f'channels in [spmi] of {soc_file}')
    smmu = soc.get('smmu')
    for stream in STREAMS_OF.get(feature, ()):
        if isinstance(smmu, dict) and stream not in smmu:
            needs.append(f'{stream} in [smmu] of {soc_file}')
    if feature == 'display-scan' and isinstance(display, dict) and ('intf1' not in display or 'clocks' not in soc):
        needs.append(f'intf1 in [display] and [clocks] in {soc_file}')
    if feature == 'display-scan' and clocks_missing(soc):
        needs.append(f'{clocks_missing(soc)} in [clocks] of {soc_file}')
    if feature == 'gpu-a660' and clocks_missing(soc, ('gcc_disp_ahb_cbcr',)):
        needs.append(f'gcc_disp_ahb_cbcr in [clocks] of {soc_file}')
    radio = board.get('wifi')
    if feature == 'wifi-wcn6750' and not (isinstance(radio, dict) and 'dsp_memory' in radio and 'dsp_memory_size' in radio):
        needs.append('dsp_memory and dsp_memory_size in [wifi] of the board file')
    return needs


def feature_requirements(feature):
    """What feature_needs() asks for, as data: ({section of the SoC file: [keys it names beyond the section]},
    {section of the board file: [its keys]}). A test holds the two to each other."""
    of_soc = {section: [] for section in FEATURE_NEEDS.get(feature, ())}
    if feature in WRITES_TO_PMIC:
        of_soc.setdefault('spmi', []).append('channels')
    if feature in STREAMS_OF:
        of_soc['smmu'] += STREAMS_OF[feature]
    if feature == 'display-scan':
        of_soc['display'].append('intf1')
        of_soc['clocks'] = list(DISPLAY_CLOCKS)
    if feature == 'gpu-a660':
        of_soc['clocks'].append('gcc_disp_ahb_cbcr')
    of_board = {}
    section = FEATURE_NEEDS_OF_BOARD.get(feature)
    if section:
        of_board[section] = [key for key, (_, needed) in BOARD_SCHEMA[section].items() if needed] + list(TOUCH_NEEDS.get(feature, ()))
    if feature == 'wifi-wcn6750':
        of_board['wifi'] = ['radio_model', 'dsp_memory', 'dsp_memory_size']
    return of_soc, of_board


def features_text():
    """doc/features.md: every feature a board can list, with what it needs written down first. Made from
    the tables above, which are the ones `check` holds a board to."""
    out = ['# What each feature needs',
           '',
           'A board lists the drivers it may start in `features` of its `board.dts`. Each needs to be told',
           'where things are first: sections of the SoC file (shared by every phone with that SoC) and, for a',
           'part on the board, a section of the board file. `tools/boards.py check` refuses a board that lists',
           'a feature without them, and `tools/boards.py status NAME` says the same for one phone.',
           '',
           'This page is written by `tools/boards.py features` from the tables the checker uses; a test keeps',
           'the two the same. What each key means is in `pexpert/boards/_template/soc.dtsi` and',
           '`pexpert/boards/_template/board.dts`.',
           '',
           '| Feature | SoC file | Board file | Started with |',
           '|---|---|---|---|']
    for _, feature in feature_bits():
        of_soc, of_board = feature_requirements(feature)
        cells = ['; '.join(f'`[{section}]`' + (': ' + ', '.join(f'`{key}`' for key in keys) if keys else '')
                           for section, keys in part.items()) or 'nothing' for part in (of_soc, of_board)]
        out.append(f'| `{feature}` | {cells[0]} | {cells[1]} | `{FEATURE_BOOTARGS.get(feature, "")}` |')
    out += ['',
            'The brightness (`[backlight]`), the thermal floors (`[thermal]`), the PMIC\'s clock (`[rtc]`, which',
            'needs `[spmi]` in the SoC file) and the partition that may be written (`[storage]`) are not',
            'features: a board has them by giving the section. `display-scan` follows a video panel\'s readout as well.',
            '`touch-ft5x06` needs `[rpmh]` in the SoC file as well when its `[touch_i2c]` names a regulator',
            '(`io_supply`, `analog_supply` with `analog_millivolts`): a supply that is always on is not named.',
            '',
            '"nothing" is what the checker asks for, not what the driver needs of the phone: `battery-uefi` shows',
            'what the loader read from the firmware (with the loader here, `uefi_charger` in `[loader]` of the',
            'board file).',
            '']
    return as_written('\n'.join(out))


def status_text(name, board, soc):
    """One board as a porter wants it: what is on, what could be, what each of the rest waits for."""
    listed = board.get('features', [])
    light = board.get('backlight', {})
    out = [f'{name}: {board["description"]} ({board["soc"]})', '']

    def line(what, state):
        out.append(f'  {what:18} {state}')

    line('loader', 'known by its framebuffer' if 'fb_base' in board.get('loader', {}) else
         "the loader's fallback (the emulator)" if 'loader' in board else
         'no [loader] section: started by another loader, or not yet (doc/porting/porting.md, step 3)')
    line('backlight', {'dcs': 'the panel takes MIPI DCS brightness (backlight=1 looks, backlight=2 writes)',
                       'soft': 'the picture is darkened in software',
                       'none': 'none'}.get(light.get('type'), 'no [backlight] section'))
    line('thermal', 'its floors are set (thermal=1 looks, thermal=2 limits)' if 'thermal' in board else
         'no [thermal] section' + ('' if 'thermal' in soc and ('cpufreq' in soc or 'scmi_perf' in soc) else
                                   ': needs [thermal] and [cpufreq] or [scmi_perf] in soc.dtsi first'))
    line('rtc', "the PMIC's clock is read once at boot (rtc=0 leaves it alone)" if 'rtc' in board else
         'no [rtc] section: the time is not read from the PMIC' + ('' if 'spmi' in soc else '; needs [spmi] in soc.dtsi first'))
    out.append('')
    for _, feature in feature_bits():
        needs = feature_needs(feature, board, soc)
        part = feature.split('-')[0] in PART_DRIVERS
        how = FEATURE_BOOTARGS.get(feature)
        if feature in listed:
            line(feature, 'on' + (': STILL NEEDS ' + ', '.join(needs) if needs else f' ({how})' if how else ''))
        elif feature == 'virtio':
            line(feature, "an emulator's devices: not for a phone")
        elif needs:
            line(feature, 'needs ' + ', '.join(needs))
        elif feature == 'battery-uefi' and not board.get('loader', {}).get('uefi_charger'):
            # (not the checker's to refuse: a phone another loader starts may be given the battery by that one)
            line(feature, 'needs uefi_charger in [loader] of the board file: the loader reads the battery for it')
        elif part:
            line(feature, "one part's driver: only if this phone has that part wired the same way (doc/drivers/drivers.md)")
        else:
            line(feature, 'can be listed: what it needs is there' + (f' (then {how})' if how else ''))
    bt = board.get('bluetooth')
    if bt is not None:
        out.append('')
        line('bluetooth firmware', f'{bt["rampatch"]}' + (f' and {bt["nvm"]}' if 'nvm' in bt else '') +
             f' from the small image\'s {bt.get("firmware", "fw")}/, sent at bt=2 (bt_fw=0: not)' if 'rampatch' in bt else
             'none named: bt=2 hands the controller over on its ROM (rampatch and nvm in bluetooth { }, from the phone\'s '
             '/vendor/bt_firmware/image)')
    out += ['', 'A feature that is on is started only with its boot argument, in brackets (doc/boot/boot-args.md has',
            'them all); doc/porting/porting.md, step 5, has the order to try them in and the log line that says each',
            'one worked.', '']
    return as_written('\n'.join(out))


def check_table(where, table, schema, problems):
    for key, value in table.items():
        if isinstance(value, dict):
            continue
        if key not in schema:
            problems.add(where, f'unknown key "{key}"{perhaps(key, schema)} (known: {", ".join(sorted(schema))})')
            continue
        kind = schema[key][0]
        if isinstance(kind, list) and isinstance(kind[0], dict):
            if not isinstance(value, list) or not value or any(not isinstance(item, dict) for item in value):
                problems.add(where, f'{key}: one node {key[:-1]}@0 {{ ... }} or more, not a value')
            else:
                for i, item in enumerate(value):
                    check_table(f'{where} {key}[{i}]', item, kind[0], problems)
        elif isinstance(kind, re.Pattern):
            if type(value) is not str or not kind.fullmatch(value):
                problems.add(where, f'{key} = {value!r}: not in the form {kind.pattern!r}')
        elif isinstance(kind, tuple):
            if value not in kind:
                problems.add(where, f'{key} = {value!r}: one of {", ".join(kind)}')
        elif isinstance(kind, list):
            if not isinstance(value, list) or any(type(v) is not kind[0] for v in value):
                problems.add(where, f'{key}: a list of {kind[0].__name__}')
            elif kind[0] is int and any(not 0 <= v <= 0xffffffff for v in value):
                problems.add(where, f'{key}: values of 32 bits')
        elif kind is U64:
            if type(value) is not int or not 0 <= value <= 0xffffffffffffffff:
                problems.add(where, f'{key} = {value!r}: an address expected')
        elif type(value) is not kind:
            problems.add(where, f'{key} = {value!r}: {kind.__name__} expected')
        elif kind is int and not 0 <= value <= 0xffffffff:
            problems.add(where, f'{key} = {value}: a value of 32 bits')
    for key, (kind, required) in schema.items():
        if required and key not in table:
            tables = isinstance(kind, list) and isinstance(kind[0], dict)
            problems.add(where, f'"{key}" is missing' + (f': a node {key[:-1]}@0 {{ ... }} at least' if tables else ''))


def check_file(path, data, schema, problems):
    rel = shown(path)
    check_table(rel, data, schema[''], problems)
    for section, value in data.items():
        if not isinstance(value, dict):
            continue
        if section not in schema:
            problems.add(rel, f'unknown section [{section}]{perhaps(section, (s for s in schema if s))} '
                              f'(known: {", ".join(s for s in schema if s)})')
        else:
            check_table(f'{rel} [{section}]', value, schema[section], problems)


def supply_of(text):
    """A sensor's supply as the board says it: (kind, ldo, mV, gpio, ramp in us); kind 0 none, 1 an LDO, 2 a pin."""
    if text is None:
        return (0, 0, 0, 0, 0)
    found = SUPPLY.fullmatch(text)
    if found[1]:
        return (1, int(found[1]), int(found[2]), 0, 0)
    return (2, 0, int(found[4]), int(found[3]), int(found[5]))


def camera_problems(where, cameras, problems):
    """What a board's [camera] says that cannot be: the values are of the right kinds already."""
    sensors = cameras['sensors']
    pmic = cameras['pmic_pins']
    if len(pmic) != 2 or pmic[0] == pmic[1] or any(not 0 <= pin <= 255 for pin in pmic):
        problems.add(where, 'pmic_pins are the PMIC\'s bus: SDA then SCL, two different pins of the SoC, 0 to 255')
    if not 0x100 <= cameras['pmic_reset'] <= 0xfff or (cameras['pmic_reset'] & 0xff) < 0x88:
        problems.add(where, 'pmic_reset is a PMIC\'s GPIO as SPMI slave << 8 | its peripheral\'s high byte: GPIO n is 0x88 + n - 1')
    if len(sensors) > CAMERA_SENSORS_MOST:
        problems.add(where, f'{len(sensors)} sensors: the driver has room for {CAMERA_SENSORS_MOST}')
    names = [sensor['name'] for sensor in sensors]
    for i, sensor in enumerate(sensors):
        at = f'{where} sensors[{i}]'
        if not NAME.match(sensor['name']) or names.count(sensor['name']) > 1:
            problems.add(at, f'name = {sensor["name"]!r}: lower-case letters, digits and dashes, and no other sensor\'s')
        if len(sensor['cci']) != 2 or any(not 0 <= n <= 1 for n in sensor['cci']):
            problems.add(at, 'cci is the CCI and its master: [0 or 1, 0 or 1]')
        if len(sensor['pins']) != 2:
            problems.add(at, 'pins are the CCI master\'s SDA and SCL: two')
        if not 0 <= sensor['mclk'] < CAMERA_CLOCKS or not 0 <= sensor['csiphy'] < CAMERA_CLOCKS:
            problems.add(at, f'mclk and csiphy are numbers of camcc\'s clocks and of the CSI receivers: 0 to {CAMERA_CLOCKS - 1}')
        switches = [supply_of(sensor.get(key))[3] for key in ('vana', 'vdig', 'vio') if supply_of(sensor.get(key))[0] == 2]
        wires = list(sensor['pins']) + [sensor['reset'], sensor['mclk_pin']] + switches
        if any(not 0 <= pin <= 255 for pin in wires) or len(set(wires)) != len(wires):
            problems.add(at, 'its pins (the bus\'s two, reset, mclk_pin, a supply\'s switch) are different pins of the SoC, 0 to 255')
    for key in ('test_sensor', 'darwin_sensor', 'darwin_front'):
        if key in cameras and cameras[key] not in names:
            problems.add(where, f'{key} = {cameras[key]!r}: the name of one of its sensors ({", ".join(names)})')


def bluetooth_problems(where, bt, problems):
    for key in ('serial_engine', 'wrapper'):
        if not 0 < bt[key] <= 0xffffffff or bt[key] & 0xfff:
            problems.add(where, f'{key} is a nonzero page address')
    offsets = bt['clocks'] + [bt['clock_source'], bt['vote_register']]
    if len(bt['clocks']) != 3 or len(set(offsets)) != 5 or any(not 0 < n < 0x60000 or n & 3 for n in offsets) or bt['clock_source'] > 0x5ffec:
        problems.add(where, 'clocks, clock_source and vote_register are distinct aligned GCC offsets below 0x60000')
    if len(bt['votes']) != 5 or len(set(bt['votes'])) != 5 or any(not 0 <= n < 32 for n in bt['votes']):
        problems.add(where, 'votes are five distinct bit numbers, 0 to 31')
    pins = bt['uart_pins'] + [bt['sw_ctrl']]
    if len(bt['uart_pins']) != 4 or len(set(pins)) != 5 or any(not 0 <= n <= 255 for n in pins):
        problems.add(where, 'uart_pins (CTS RTS TX RX) and sw_ctrl are five distinct TLMM pins, 0 to 255')
    if not 1 <= bt['uart_function'] <= 15:
        problems.add(where, 'uart_function is a TLMM alternate function, 1 to 15')
    if not 0 < bt['enable_ppid'] <= 0xfff or bt['enable_ppid'] & 0xff < 0x88:
        problems.add(where, 'enable_ppid is a PMIC GPIO PPID (sid << 8 | base >> 8)')
    names = bt['supplies'] + [bt['rf_clock']]
    if not 1 <= len(bt['supplies']) <= 8 or len(names) != len(set(names)) or any(not re.fullmatch(r'[A-Za-z0-9_]{1,8}', n) for n in names):
        problems.add(where, 'supplies and rf_clock are distinct command database names, 1 to 8 characters; at most eight supplies')
    if len(bt['supplies']) != len(bt['supply_mv']) or any(not 1 <= n <= 5000 for n in bt['supply_mv']):
        problems.add(where, 'supply_mv matches supplies in order, each 1 to 5000 millivolts')
    for key in ('firmware', 'rampatch', 'nvm'):
        if key in bt and not re.fullmatch(r'[A-Za-z0-9._-]{1,63}', bt[key]):
            problems.add(where, f'{key} is a file or directory name of the small image: letters, digits, dot, dash, underscore')
    if ('nvm' in bt or 'firmware' in bt) and 'rampatch' not in bt:
        problems.add(where, 'nvm and firmware go with rampatch: the configuration is sent after the patch')


def load_soc(path, problems):
    """A package's soc.dtsi, checked; None when it cannot be read."""
    if not path.exists():
        problems.add(shown(path.parent / 'board.dts'), 'there is no soc.dtsi beside it (pexpert/boards/_template/soc.dtsi is one to start from)')
        return None
    try:
        data = boardfile.parse(path.read_text(), SOC_SCHEMA)
    except boardfile.FileError as error:
        problems.add(shown(path), str(error))
        return None
    check_file(path, data, SOC_SCHEMA, problems)
    lpass = data.get('lpass')
    if isinstance(lpass, dict) and isinstance(lpass.get('swr_tx_pins'), list) and isinstance(lpass.get('swr_tx_slew'), list):
        pins, slew = lpass['swr_tx_pins'], lpass['swr_tx_slew']
        if not 2 <= len(pins) <= 4 or len(slew) != len(pins) or len(set(pins)) != len(pins) or \
                any(not 0 <= pin < 16 for pin in pins) or any(bit > 30 or bit & 1 for bit in slew):
            problems.add(f'{shown(path)} [lpass]', 'swr_tx_pins are the TX SoundWire\'s clock and data pins of the LPASS '
                         '(two to four, 0 to 15), swr_tx_slew each one\'s field in the slew register (an even bit, 0 to 30)')
    if isinstance(lpass, dict) and isinstance(lpass.get('tx_swr_hctl'), int) and lpass['tx_swr_hctl'] & 3:
        problems.add(f'{shown(path)} [lpass]', 'tx_swr_hctl is a register: its address is a multiple of 4')
    camera = data.get('camera')
    if isinstance(camera, dict) and all(isinstance(camera.get(key), list) for key in CAMCC_LISTS):
        mclks, phys = [len(camera[key]) for key in CAMCC_LISTS[:2]], [len(camera[key]) for key in CAMCC_LISTS[2:]]
        if len(set(mclks)) != 1 or len(set(phys)) != 1 or not 1 <= mclks[0] <= CAMERA_CLOCKS or not 1 <= phys[0] <= CAMERA_CLOCKS:
            problems.add(f'{shown(path)} [camera]', f'mclk_rcg and mclk_branch are one each of the MCLKs, csiphy_branch, '
                         f'csiphy_timer_rcg and csiphy_timer_branch one each of the CSI receivers: 1 to {CAMERA_CLOCKS} of each')
        offsets = [camera[key] for key in CAMCC_OFFSETS if isinstance(camera.get(key), int)] + \
            [v for key in CAMCC_LISTS for v in camera[key]]
        if any(isinstance(camera.get(key), list) and len(camera[key]) != count for key, count in CAMCC_PLLS.items()):
            problems.add(f'{shown(path)} [camera]', 'pll0_config is PLL0\'s L, CAL_L, alpha, three config words and three user words; '
                         'pll2_config PLL2\'s L, three config words and its user word (camcc-CODENAME.c\'s cam_cc_pllN_config)')
        if any(isinstance(camera.get(key), int) and not 0 <= camera[key] <= 7 for key in CAMCC_SOURCES):
            problems.add(f'{shown(path)} [camera]', 'pll0_even_source, pll0_odd_source and pll2_source are an RCG\'s sources, 0 to 7')
        if any(not 0 <= v < 0x100000 or v & 3 for v in offsets):
            problems.add(f'{shown(path)} [camera]', 'the clocks\' places are registers\' offsets in their clock controller: '
                         'multiples of 4, below 0x100000')
    smmu = data.get('smmu')
    if isinstance(smmu, dict):
        for key in SMMU_STREAMS:
            if key in smmu and (len(smmu[key]) != 2 or any(not 0 <= v <= 0x7fff for v in smmu[key])):
                problems.add(f'{shown(path)} [smmu]', f'{key} is a stream ID and its mask (the device tree\'s iommus), '
                             'two numbers of 15 bits')
    return data


def load(problems=None):
    """Every board and its SoC, checked. Returns (socs, boards), both by the board's name; problems are collected
    or raised."""
    own = problems is None
    problems = Problems() if own else problems
    socs, boards = {}, {}
    known = features_of_header()
    for path in board_files():
        rel = shown(path)
        try:
            data = boardfile.parse(path.read_text(), BOARD_SCHEMA)
        except boardfile.FileError as error:
            problems.add(rel, str(error))
            continue
        name = path.parent.name
        before = len(problems)
        check_file(path, data, BOARD_SCHEMA, problems)
        well_formed = len(problems) == before   # (what follows compares values: only if they are of the right kind)
        if data.get('name') == 'NAME':
            problems.add(rel, 'name = \'NAME\': the template, copied as it is; tools/boards.py new NAME --soc SOC --dts phone.dts '
                              'writes a board file with what the phone\'s device tree says (doc/porting/porting.md, step 1)')
        elif data.get('name') != name:
            problems.add(rel, f'name = {data.get("name")!r}: the directory is {shown(path.parent.parent)}/{name}')
        if not NAME.match(name):
            problems.add(rel, 'a board is named in lower-case letters, digits and dashes')
        soc = load_soc(path.parent / 'soc.dtsi', problems) or {}
        if soc and soc.get('name') != data.get('soc'):
            problems.add(rel, f'soc = {data.get("soc")!r}: its soc.dtsi is {soc.get("name")!r}')
        socs[name] = soc
        for feature in data.get('features', []):
            if feature not in known:
                problems.add(rel, f'feature "{feature}" is not one the kernel knows{perhaps(feature, known)} '
                                  f'({", ".join(sorted(known))})')
            for need in feature_needs(feature, data, soc):
                problems.add(rel, f'feature "{feature}" needs {need}')
        boards[name] = data
        if not well_formed:
            continue
        light = data.get('backlight', {})
        if light.get('type') == 'dcs':
            for key in ('panel_mode', 'min', 'max', 'bytes'):
                if key not in light:
                    problems.add(f'{rel} [backlight]', f'type "dcs" needs "{key}"')
            if 'min' in light and 'max' in light and not light['min'] < light['max']:
                problems.add(f'{rel} [backlight]', 'min must be below max')
            if light.get('bytes') not in (None, 1, 2):
                problems.add(f'{rel} [backlight]', 'bytes is 1 or 2')
            if light.get('bytes') == 2 and 'byte_order' not in light:
                problems.add(f'{rel} [backlight]', 'two bytes need "byte_order"')
            if 'max' in light and light.get('bytes') in (1, 2) and light['max'] >= 1 << (8 * light['bytes']):
                problems.add(f'{rel} [backlight]', f'max does not fit in {light["bytes"]} byte(s)')
            soft = '; until they are found, type "soft" works without them (doc/porting/porting.md, step 1)'
            for section in ('clocks', 'display'):
                if section not in soc:
                    problems.add(rel, f'backlight type "dcs" needs [{section}] in soc.dtsi{soft}')
            if clocks_missing(soc):
                problems.add(rel, f'backlight type "dcs" needs {clocks_missing(soc)} in [clocks] of soc.dtsi{soft}')
        motor = data.get('haptic')
        if motor is not None:
            wires = [motor[key] for key in ('sda', 'scl', 'reset', 'interrupt')]
            if any(not 0 <= pin <= 255 for pin in wires) or len(set(wires)) != len(wires):
                problems.add(f'{rel} [haptic]', 'sda, scl, reset and interrupt are four different pins of the SoC, 0 to 255')
            if not 0 <= motor['f0_calibration'] <= 0x3f:
                problems.add(f'{rel} [haptic]', 'f0_calibration is the six bits of the chip\'s trim register')
        imu = data.get('imu')
        if imu is not None:
            wires = [imu[key] for key in ('sda', 'scl', 'interrupt')]
            if any(not 0 <= pin <= 255 for pin in wires) or len(set(wires)) != len(wires):
                problems.add(f'{rel} [imu]', 'sda, scl and interrupt are three different pins of the SoC, 0 to 255')
            if not 0x08 <= imu['address'] <= 0x77:
                problems.add(f'{rel} [imu]', 'address is the chip\'s 7-bit I2C address, 0x08 to 0x77 (an LSM6DSO: 0x6a or 0x6b; '
                             'a BMI160: 0x68 or 0x69)')
            if imu['full_scale'] not in IMU_FULL_SCALES:
                problems.add(f'{rel} [imu]', f'full_scale is the accelerometer\'s range in g: one of {", ".join(map(str, IMU_FULL_SCALES))}')
            if imu_mounting(imu['mount']) is None:
                problems.add(f'{rel} [imu]', 'mount is Darwin\'s x, y and z as the chip\'s axes, each "x", "y" or "z" with "-" '
                             'where it points the other way, each of the chip\'s axes once: "x", "y", "z" when it is not turned')
        written = data.get('storage')
        if written is not None:
            for key in ('type_guid', 'unique_guid'):
                if not GUID.fullmatch(written[key]):
                    problems.add(f'{rel} [storage]', f'{key} is a GUID as a partition table prints it: 8-4-4-4-12 hexadecimal digits')
            # (LBAs are the unit's blocks and so are the partition's: 4096 bytes on the storage this is for)
            if not 0 < written['first_lba'] < written['last_lba']:
                problems.add(f'{rel} [storage]', 'first_lba and last_lba are where the partition begins and ends: the first is not 0 and before the last')
            elif not 0 < written['write_first'] <= written['last_lba'] - written['first_lba']:
                problems.add(f'{rel} [storage]', 'write_first is a block of the partition, past what the build puts at its start: not 0, and inside it')
            if 'loader' not in data:
                problems.add(f'{rel} [storage]', 'the loader serves the writes: the board needs [loader] as well')
        cameras = data.get('camera')
        if cameras is not None:
            camera_problems(f'{rel} [camera]', cameras, problems)
            blocks = soc.get('camera')
            if isinstance(blocks, dict) and well_formed:
                for i, sensor in enumerate(cameras.get('sensors', [])):
                    if sensor['mclk'] >= len(blocks.get('mclk_rcg', [])) or sensor['csiphy'] >= len(blocks.get('csiphy_branch', [])):
                        problems.add(f'{rel} [camera] sensors[{i}]', f'mclk {sensor["mclk"]} or csiphy {sensor["csiphy"]}: '
                                     'soc.dtsi [camera] has not that many')
        bt = data.get('bluetooth')
        if bt is not None:
            bluetooth_problems(f'{rel} [bluetooth]', bt, problems)
        rails = data.get('bt_wcn6750', {}).get('supplies')
        if rails is not None and (len(rails) != 6 or len(set(rails)) != 6 or any(not re.fullmatch(r'[a-z0-9]{1,7}', n) for n in rails)):
            problems.add(f'{rel} [bt_wcn6750]', 'supplies: six different names of RPMh\'s, each of 1 to 7 letters and digits')
        touch = data.get('touch')
        if touch is not None:
            wires = list(touch['bus_pins']) + [touch['interrupt']] + list(touch.get('vendor_pins', [])) + \
                [touch[key] for key in ('reset', 'analog_enable') if key in touch]
            if len(touch['bus_pins']) != 4 or len(touch.get('vendor_pins', [0, 0])) != 2 or \
                    any(not 0 <= pin <= 255 for pin in wires) or len(set(wires)) != len(wires):
                problems.add(f'{rel} [touch]', 'bus_pins are four, vendor_pins two; every pin is a different pin of the SoC, 0 to 255')
            if 'coordinates' in touch and (len(touch['coordinates']) != 2 or 0 in touch['coordinates']):
                problems.add(f'{rel} [touch]', 'coordinates are the largest x and y the controller reports: two numbers, not 0')
            if 'novatek_registers' in touch and (len(touch['novatek_registers']) != 2 or
                                                 any(not 0 < at < 1 << 23 for at in touch['novatek_registers'])):
                problems.add(f'{rel} [touch]', 'novatek_registers are two addresses in the controller, under 0x800000: the tree\'s '
                             'novatek,swrst-n8-addr and novatek,spi-rd-fast-addr')
            if not 0 < touch['vote_register'] < 0x100000 or touch['vote_register'] & 3:
                problems.add(f'{rel} [touch]', 'vote_register is an offset in the clock controller: a register\'s, not 0')
            # (the drivers map 0x100000 of the clock controller; the engine's clock has its rate registers up to 0xbc after it)
            if len(touch['clocks']) != 3 or any(not 0 < offset < 0x100000 for offset in touch['clocks']) or \
                    len(set(touch['clocks'])) != 3 or touch['clocks'][2] > 0x100000 - 0xc0:
                problems.add(f'{rel} [touch]', 'clocks are three different offsets in the clock controller: the two bus clocks, the engine\'s own')
            if len(touch['votes']) != 5 or any(not 0 <= bit <= 31 for bit in touch['votes']) or len(set(touch['votes'])) != 5:
                problems.add(f'{rel} [touch]', 'votes are five different bits of the vote register, 0 to 31')
            if touch['serial_engine'] == 0 or touch['serial_engine'] & 0xfff:
                problems.add(f'{rel} [touch]', 'serial_engine is where the engine\'s registers are: a page\'s address, not 0')
        wired = data.get('touch_i2c')
        if wired is not None:
            wires = [wired[key] for key in ('sda', 'scl', 'interrupt', 'reset')] + \
                ([wired['analog_enable']] if 'analog_enable' in wired else [])
            if any(not 0 <= pin <= 255 for pin in wires) or len(set(wires)) != len(wires):
                problems.add(f'{rel} [touch_i2c]', 'sda, scl, interrupt, reset and analog_enable are different pins of the SoC, 0 to 255')
            if not 0x08 <= wired['address'] <= 0x77:
                problems.add(f'{rel} [touch_i2c]', 'address is the chip\'s 7-bit I2C address, 0x08 to 0x77 (the FT5x06 family\'s: 0x38)')
            if not 1 <= wired['contacts'] <= FT5X06_CONTACTS:
                problems.add(f'{rel} [touch_i2c]', f'contacts is how many fingers the chip reports at most: 1 to {FT5X06_CONTACTS}')
            if len(wired['coordinates']) != 2 or any(not 0 < most <= FT5X06_COORDINATE_MAX for most in wired['coordinates']):
                problems.add(f'{rel} [touch_i2c]', 'coordinates are the largest x and y the controller reports: two numbers, '
                             f'1 to {FT5X06_COORDINATE_MAX} (a report has 12 bits for each)')
            if ('analog_supply' in wired) != ('analog_millivolts' in wired) or \
                    not FT5X06_ANALOG_MV[0] <= wired.get('analog_millivolts', FT5X06_ANALOG_MV[0]) <= FT5X06_ANALOG_MV[1]:
                problems.add(f'{rel} [touch_i2c]', 'analog_supply and analog_millivolts go together: the regulator\'s name in RPMh and '
                             f'what it is asked for, {FT5X06_ANALOG_MV[0]} to {FT5X06_ANALOG_MV[1]} (the phone\'s device tree says which)')
            names = [wired[key] for key in ('io_supply', 'analog_supply') if key in wired]
            if len(set(names)) != len(names) or any(not re.fullmatch(r'[a-z0-9.]{1,7}', name) for name in names):
                problems.add(f'{rel} [touch_i2c]', 'io_supply and analog_supply are two different names of RPMh regulators, as the '
                             'command database has them ("ldoc2": up to 7 lower-case letters, digits and dots)')
        amps = data.get('speaker')
        if amps is not None:
            wires = [amps['sda'], amps['scl']] + list(amps['interrupts']) + list(amps['sound_pins'])
            if len(amps['interrupts']) != 2 or len(amps['sound_pins']) != 4 or any(not 0 <= pin <= 255 for pin in wires) or \
                    len(set(wires)) != len(wires):
                problems.add(f'{rel} [speaker]', 'sda, scl, the two interrupts and the four sound_pins are eight different pins of the SoC, 0 to 255')
            if not 0 <= amps.get('tdm', 0) <= 4:
                problems.add(f'{rel} [speaker]', 'tdm is the TDM interface: 0 the primary, 1 the secondary, 2 the tertiary, 3 the quaternary, '
                             '4 the quinary')
            if not 1 <= amps['sound_function'] <= 15:
                problems.add(f'{rel} [speaker]', 'sound_function is one of a pin\'s functions, 1 to 15 (0 is the plain pin)')
            if len(amps['addresses']) != 2 or len(set(amps['addresses'])) != 2 or any(not 0x08 <= a <= 0x77 for a in amps['addresses']):
                problems.add(f'{rel} [speaker]', 'addresses are the two amplifiers\' different I2C addresses, 0x08 to 0x77')
        torch = data.get('torch')
        if torch is not None:
            for key in ('flash', 'alarm'):
                if not 0 < torch[key] <= 0xfff or torch[key] & 0xff == 0:
                    problems.add(f'{rel} [torch]', f'{key} = {torch[key]:#x}: SPMI slave << 8 | the high byte of the '
                                 "peripheral's registers (0x2ee: slave 2, registers 0xee00)")
        keys = data.get('buttons')
        if keys is not None:
            for key in ('pon', 'volume_up'):
                # slave << 8 | peripheral: sixteen slaves on the bus, and no peripheral 0 for a key
                if not 0 < keys[key] <= 0xfff or keys[key] & 0xff == 0:
                    problems.add(f'{rel} [buttons]', f'{key} = {keys[key]:#x}: SPMI slave << 8 | the high byte of the '
                                                     "peripheral's registers (0x18d: slave 1, registers 0x8d00)")
            if keys['pon'] == keys['volume_up']:
                problems.add(f'{rel} [buttons]', 'pon and volume_up are two peripherals')
        clock = data.get('rtc')
        if clock is not None and (not 0 < clock['peripheral'] <= 0xfff or clock['peripheral'] & 0xff == 0):
            problems.add(f'{rel} [rtc]', f'peripheral = {clock["peripheral"]:#x}: SPMI slave << 8 | the high byte of the '
                                         "RTC's registers (0x061: slave 0, registers 0x6100)")
        adsp = data.get('adsp')
        if adsp is not None:
            if adsp['memory_size'] == 0 or adsp['memory_size'] & 0xfff:
                problems.add(f'{rel} [adsp]', 'memory_size: whole pages, and not 0')
            if adsp['memory'] == 0 or adsp['memory'] & 0xfff:
                problems.add(f'{rel} [adsp]', 'memory: the address of the DSP\'s reserved memory, on a page, and not 0')
            if adsp.get('charge_counter_divisor', 1) == 0:
                problems.add(f'{rel} [adsp]', 'charge_counter_divisor must not be 0')
            if not re.fullmatch(r'[A-Za-z0-9._-]+', adsp['firmware']):
                problems.add(f'{rel} [adsp]', 'firmware: the name of a directory of the root, without slashes')
        modem = data.get('modem')
        if modem is not None:
            for key in ('memory', 'memory_size', 'buffer', 'ipa_memory', 'ipa_memory_size'):
                if modem[key] == 0 or modem[key] & 0xfff:
                    problems.add(f'{rel} [modem]', f'{key}: whole pages of reserved memory, and not 0')
            pieces = sorted((modem[key], modem[key] + size) for key, size in (
                ('memory', modem['memory_size']), ('ipa_memory', modem['ipa_memory_size']), ('buffer', MODEM_BUFFER_SIZE)))
            if any(end > start for (_, end), (start, _) in zip(pieces, pieces[1:])):
                problems.add(f'{rel} [modem]', 'the modem\'s memory, its buffer and the IPA\'s are three places apart')
            if pieces[-1][1] > 1 << 32:
                problems.add(f'{rel} [modem]', 'the modem\'s memory is below 4 GB: its addresses have 32 bits')
            if not re.fullmatch(r'[A-Za-z0-9._-]+', modem['ipa_firmware']):
                problems.add(f'{rel} [modem]', 'ipa_firmware: the name of a file of the modem\'s firmware, without its .mdt and slashes')
        gpu = data.get('gpu')
        if gpu is not None:
            speeds, levels = gpu['speeds_khz'], gpu['speed_levels']
            if not 1 <= len(speeds) <= GPU_SPEEDS:
                problems.add(f'{rel} [gpu]', f'speeds_khz: one to {GPU_SPEEDS} speeds')
            elif len(levels) != len(speeds):
                problems.add(f'{rel} [gpu]', 'speed_levels: one supply level for each of speeds_khz')
            elif speeds != sorted(set(speeds)) or 0 in speeds:
                problems.add(f'{rel} [gpu]', 'speeds_khz: from the slowest up, none of them 0')
            elif not 1 <= gpu['default_speed'] <= len(speeds):
                problems.add(f'{rel} [gpu]', f'default_speed: which of speeds_khz, 1 to {len(speeds)}')
            pairs = list(zip(gpu.get('speed_bins', [])[::2], gpu.get('speed_bins', [])[1::2]))
            if 'speed_bins' in gpu and (len(gpu['speed_bins']) % 2 or not 1 <= len(pairs) <= GPU_SPEED_BINS):
                problems.add(f'{rel} [gpu]', f'speed_bins: one to {GPU_SPEED_BINS} pairs, a speed bin and how many of speeds_khz it may have')
            elif len({b for b, _ in pairs}) != len(pairs) or any(b > 0xff or not 1 <= n <= len(speeds) for b, n in pairs):
                problems.add(f'{rel} [gpu]', f'speed_bins: each bin (0 to 255) once, with 1 to {len(speeds)} of speeds_khz')
            if not re.fullmatch(r'[A-Za-z0-9._-]+', gpu['firmware']):
                problems.add(f'{rel} [gpu]', 'firmware: the name of a directory of the small image, without slashes')
            if gpu.get('zap_memory', 0x1000) & 0xfff or gpu.get('zap_memory', 1) == 0:
                problems.add(f'{rel} [gpu]', 'zap_memory: the address of a reserved region, in whole pages')
            if gpu['chip_id'] == 0:
                problems.add(f'{rel} [gpu]', 'chip_id must not be 0')
            if ('alt_model' in gpu) != ('alt_bins' in gpu) or not 1 <= len(gpu.get('alt_bins', [0])) <= 2:
                problems.add(f'{rel} [gpu]', 'alt_model goes with alt_bins, one or two speed bins')
        if 'mic' in data and not 0 <= data['mic']['codec_reset'] <= 255:
            problems.add(f'{rel} [mic]', 'codec_reset is a pin of the SoC, 0 to 255')
        radio = data.get('wifi')
        if radio is not None:
            if radio['radio_model'] not in (0, 1):
                problems.add(f'{rel} [wifi]', 'radio_model: 0 (a WCN6750 on the SoC\'s own bus) or 1 (a WCN6855 on PCIe)')
            if radio.get('early_pool_mb', 0) > 512:
                problems.add(f'{rel} [wifi]', 'early_pool_mb is in megabytes: some tens')
            if ('dsp_memory' in radio) != ('dsp_memory_size' in radio) or radio.get('dsp_memory', 0x1000) & 0xfff or \
                    radio.get('dsp_memory_size', 0x1000) & 0xfff or 0 in (radio.get('dsp_memory', 1), radio.get('dsp_memory_size', 1)):
                problems.add(f'{rel} [wifi]', 'dsp_memory and dsp_memory_size go together: an address and a size in whole pages')
            pins = radio.get('pins', [0, 1, 2])
            if len(pins) != 3 or len(set(pins)) != 3 or any(not 0 <= pin <= 255 for pin in pins):
                problems.add(f'{rel} [wifi]', 'pins are three different pins of the SoC, 0 to 255: the radio\'s enable, Bluetooth\'s reset, '
                             'Bluetooth\'s sw-ctrl')
            supplies = radio.get('supplies', ['a', 'b', 'c'])
            if len(supplies) != 3 or len(set(supplies)) != 3 or any(not re.fullmatch(r'[a-z0-9.]{1,7}', name) for name in supplies):
                problems.add(f'{rel} [wifi]', 'supplies are three different names of RPMh resources, as the command database has them '
                             '("smpb7": up to 7 lower-case letters, digits and dots): the radio\'s vdd-cx-mx, 1.8 V and 1.3 V')
        if all(chip in data.get('features', []) for chip in IMU_CHIPS):
            problems.add(rel, 'features "' + '" and "'.join(IMU_CHIPS) + '" are two chips for the one [imu]: a board has one motion '
                         'sensor, list the one it has')
        if sum(chip in data.get('features', []) for chip in TOUCH_CHIPS) > 1:
            problems.add(rel, 'features "' + '", "'.join(chip for chip in TOUCH_CHIPS if chip in data['features']) +
                         '" are drivers of different touch controllers: a board has one, list the one it has')
        if 'virtio' in data.get('features', []) and len(data['features']) > 1:
            problems.add(rel, 'feature "virtio" is an emulator\'s: not beside the features of a phone')
        if data.get('screen', {}).get('statusbar_leading_shift', 0) > 200:
            problems.add(f'{rel} [screen]', 'statusbar_leading_shift is in points: some tens, not hundreds')
        for argument in data.get('boot', {}).get('bootargs', []):
            if not re.fullmatch(r'[A-Za-z0-9_-]+(=\S*)?', argument):
                problems.add(f'{rel} [boot]', f'bootargs: "{argument}" is not NAME or NAME=VALUE')
        named = [argument.split('=')[0] for argument in data.get('boot', {}).get('bootargs', [])]
        for argument in sorted({name for name in named if named.count(name) > 1}):
            problems.add(f'{rel} [boot]', f'bootargs: "{argument}" is there twice')
        if 'loader' in data:
            if 'platform' not in soc:
                problems.add(rel, '[loader] needs [platform] in soc.dtsi')
            elif 'io_base' not in soc['platform'] or 'io_size' not in soc['platform']:
                # (no device tree has them, so they are asked for when the loader is to know the board)
                problems.add(rel, '[loader] needs io_base and io_size in [platform] of soc.dtsi')
            elif soc['platform'].get('io_base') == 0:
                problems.add(rel, 'soc.dtsi [platform]: io_base must not be 0 (XNU then takes the '
                                  'machine for one without a SoC)')
        cores = soc.get('platform', {}).get('cores')
        if isinstance(cores, int) and not 1 <= cores <= 8:
            # (the loader keeps a table of eight cores' MPIDRs, boot/loader/src/run.c, and DARWIN_TREE's boards have eight)
            problems.add(rel, f'soc.dtsi [platform]: cores is {cores}: one to eight')
        groups = soc.get('cpufreq', {}).get('domain_cores', [])
        if groups and (not 1 <= len(groups) <= 4 or any(not 1 <= n <= 255 for n in groups)):
            problems.add(rel, 'soc.dtsi [cpufreq]: domain_cores is one to four groups of at least one core')
        elif groups and 'platform' in soc and sum(groups) != soc['platform'].get('cores'):
            problems.add(rel, f'soc.dtsi: domain_cores adds up to {sum(groups)} cores, [platform] has '
                              f'{soc["platform"].get("cores")}')
        cpufreq = soc.get('cpufreq', {})
        if cpufreq:
            # (what the schema has refused already -- a key missing, a value of another type -- is not looked at again)
            block, size = cpufreq.get('block', 'epss'), cpufreq.get('epss_domain_size')
            if block in CPUFREQ_EXTENT and isinstance(size, int) and size < CPUFREQ_EXTENT[block]:
                problems.add(rel, f'soc.dtsi [cpufreq]: epss_domain_size {size:#x} is smaller than '
                                  f'a group\'s registers of the {block.upper()} layout reach ({CPUFREQ_EXTENT[block]:#x})')
            domains = cpufreq.get('domains')
            if not isinstance(domains, list) or not all(isinstance(a, int) for a in domains) or \
                    not isinstance(cpufreq.get('epss'), int):
                domains = None
            if domains is not None and (len(domains) != len(groups) or 0 in domains):
                problems.add(rel, f'soc.dtsi [cpufreq]: domains gives each group\'s block: {len(groups)} addresses, none 0 '
                                  f'(it has {len(domains)})')
            elif domains is not None and domains[0] != cpufreq.get('epss'):
                problems.add(rel, f'soc.dtsi [cpufreq]: domains begins at {domains[0]:#x}, epss is {cpufreq["epss"]:#x}: '
                                  f'the same, the first group\'s block')
        thermal = data.get('thermal')
        if thermal is not None:
            if 'cpufreq' in soc and 'floor_mhz' not in thermal:
                problems.add(f'{rel} [thermal]', 'floor_mhz: needed with the cores\' frequency block (the SoC\'s [cpufreq])')
            if groups and len(thermal.get('floor_mhz', [])) != len(groups):
                problems.add(f'{rel} [thermal]', f'floor_mhz: one value for each of the {len(groups)} groups of cores '
                                                 f'(soc.dtsi [cpufreq] domain_cores)')
            if 'thermal' not in soc:
                problems.add(rel, '[thermal] needs [thermal] in soc.dtsi')
            if 'cpufreq' not in soc and 'scmi_perf' not in soc:
                problems.add(rel, '[thermal] needs [cpufreq] or [scmi_perf] in soc.dtsi')
            if len(soc.get('thermal', {}).get('tsens', [])) > TSENS_MAX:
                problems.add(rel, f'soc.dtsi: at most {TSENS_MAX} TSENS controllers')
        bus = soc.get('spmi', {}).get('bus', 0) if isinstance(soc.get('spmi'), dict) else 0
        if isinstance(bus, int) and bus not in (0, 1):
            problems.add(rel, f'soc.dtsi [spmi]: bus is {bus}: a version 7 arbiter has the buses 0 and 1 (qcom,bus-id)')
        elif bus == 1 and soc['spmi'].get('channel_map'):
            # (bsd/dev/board/soc/spmi.h takes neither: a version 8 arbiter's second bus has tables of its own, which nothing here reads)
            problems.add(rel, 'soc.dtsi [spmi]: bus = 1 is for a version 7 arbiter, channel_map for a version 8 one: '
                              'the second bus of a version 8 arbiter is not known to the drivers')
        if 'rtc' in data and 'spmi' not in soc:
            # (no feature to list: the section is the board's word that the clock is there, and the arbiter the way to it)
            problems.add(rel, '[rtc] needs [spmi] in soc.dtsi')
    between(boards, problems)
    if own and problems:
        raise SystemExit('\n'.join(problems))
    return socs, boards


def between(boards, problems):
    """What is wrong of boards together rather than of one: the loader tells them apart by their framebuffer."""
    fallbacks = [name for name, data in boards.items() if 'loader' in data and 'fb_base' not in data['loader']]
    if len(fallbacks) > 1:
        problems.add('devices', 'more than one board with [loader] and no fb_base (' + ', '.join(fallbacks) +
                     '): the loader tells boards apart by it, and only the emulator goes without')
    seen = {}
    for name, data in boards.items():
        base = data.get('loader', {}).get('fb_base')
        if base is not None and seen.setdefault(base, name) != name:
            problems.add(f'{shown(DEVICES / name / "board.dts")} [loader]', f'fb_base {base:#x} is also that of {seen[base]}')


GUID = re.compile(r'[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}')


def c_guid(text):
    """A GUID as a partition table prints it, as the initialiser of the loader's efi_guid: three numbers, then eight bytes."""
    a, b, c, d, e = text.lower().split('-')
    rest = ', '.join(f'0x{byte}' for byte in re.findall('..', d + e))
    return f'{{ 0x{a}, 0x{b}, 0x{c}, {{ {rest} }} }}'


def c_string(text):
    return '"' + text.replace('\\', '\\\\').replace('"', '\\"') + '"'


def table_text(socs, boards):
    known = features_of_header()
    out = ['/*',
           ' * GENERATED by tools/boards.py gen from pexpert/boards/NAME/board.dts and soc.dtsi: do not edit.',
           ' * It has a row for every device package that was there when it was made (the build makes it',
           ' * anew each time); to change a board, change its file.',
           ' */',
           '#ifndef _DARWIN_BOARD_TABLE_H',
           '#define _DARWIN_BOARD_TABLE_H',
           '',
           '/* (struct darwin_board and the features are board/board.h, which bsd/dev/board/core/board.c includes first) */',
           '',
           'const struct darwin_board darwin_boards[] = {']
    for name in sorted(boards):
        board, soc = boards[name], socs[name]
        features = ' | '.join(known[f] for f in board['features']) or '0'
        clocks = soc.get('clocks', {})
        light = board.get('backlight', {})
        thermal = board.get('thermal', {})
        has_thermal = 'thermal' in board         # (a section may be empty: SCMI needs no floors)
        tsens = (soc.get('thermal', {}).get('tsens', []) + [0] * TSENS_MAX)[:TSENS_MAX] if has_thermal else [0] * TSENS_MAX
        cpufreq = soc.get('cpufreq', {})
        dcs = light.get('type') == 'dcs'
        out += [
            '\t{',
            f'\t\t.name = {c_string(name)},',
            f'\t\t.description = {c_string(board["description"])},',
            f'\t\t.soc = {c_string(board["soc"])},',
            f'\t\t.features = {features},',
        ]
        if clocks:
            out += [
                '\t\t.clocks = {',
                f'\t\t\t.gcc = {clocks["gcc"]:#010x}, .gcc_disp_ahb_cbcr = {clocks.get("gcc_disp_ahb_cbcr", 0):#x},',
                f'\t\t\t.dispcc = {clocks.get("dispcc", 0):#010x}, .dispcc_mdss_gdscr = {clocks.get("dispcc_mdss_gdscr", 0):#x},',
                f'\t\t\t.dispcc_mdss_ahb_cbcr = {clocks.get("dispcc_mdss_ahb_cbcr", 0):#x},',
            ]
            if 'dispcc_mdss_pclk0_cbcr' in clocks or 'dispcc_mdss_mdp_cbcr' in clocks:
                out.append(f'\t\t\t.dispcc_mdss_pclk0_cbcr = {clocks.get("dispcc_mdss_pclk0_cbcr", 0):#x}, '
                           f'.dispcc_mdss_mdp_cbcr = {clocks.get("dispcc_mdss_mdp_cbcr", 0):#x},')
            out.append('\t\t},')
        if 'intf1' in soc.get('display', {}):
            d = soc['display']
            flip = board.get('screen', {}).get('flip_region', 0) if 'scanout_pipe' in d and 'ctl0' in d else 0
            out.append(f'\t\t.display = {{ .intf = {d["intf1"]:#010x}, .scanout_pipe = {d.get("scanout_pipe", 0):#010x}, '
                       f'.ctl0 = {d.get("ctl0", 0):#010x}, .scanout_flush_bit = {d.get("scanout_flush_bit", 0)}, .flip_region = {flip:#x} }},')
        kind = {'dcs': 'DARWIN_BACKLIGHT_DCS', 'soft': 'DARWIN_BACKLIGHT_SOFT'}.get(light.get('type'), 'DARWIN_BACKLIGHT_NONE')
        if dcs:
            out += [
                '\t\t.backlight = {',
                f'\t\t\t.type = {kind}, .video_mode = {int(light["panel_mode"] == "video")}, .bytes = {light["bytes"]},',
                f'\t\t\t.lsb_first = {int(light.get("byte_order") == "lsb-first")}, .dsi = {soc["display"]["dsi0"]:#010x},',
                f'\t\t\t.raw_min = {light["min"]}, .raw_max = {light["max"]}, .raw_restore = {light.get("restore", 0)},',
                '\t\t},',
            ]
        else:
            out.append(f'\t\t.backlight = {{ .type = {kind} }},')
        virtio = soc.get('virtio')
        if virtio:
            out.append(f'\t\t.virtio = {{ .mmio = {virtio["mmio"]:#010x}, .transports = {virtio["transports"]} }},')
        scmi = soc.get('scmi_perf')
        if scmi:
            out.append(f'\t\t.scmi_perf = {{ .shmem = {scmi["shmem"]:#010x}, .mailbox = {scmi["mailbox"]:#010x}, '
                       f'.doorbell = {scmi["doorbell"]:#x} }},')
        if cpufreq:
            groups = ', '.join(str(n) for n in cpufreq['domain_cores'])
            out += ['\t\t.cpufreq = {',
                    f'\t\t\t.epss = {cpufreq["epss"]:#010x}, .epss_domain_size = {cpufreq["epss_domain_size"]:#x},',
                    f'\t\t\t.domain_cores = {{ {groups} }},']
            if cpufreq.get('domains'):
                out.append('\t\t\t.domains = { ' + ', '.join(f'{a:#010x}' for a in cpufreq['domains']) + ' },')
            if cpufreq.get('block', 'epss') != 'epss':
                out.append(f'\t\t\t.block = DARWIN_CPUFREQ_{cpufreq["block"].upper()},')
            out.append('\t\t},')
        spmi = soc.get('spmi')
        if spmi:
            out.append(f'\t\t.spmi = {{ .core = {spmi["core"]:#010x}, .cnfg = {spmi["cnfg"]:#010x}, '
                       f'.observer = {spmi["observer"]:#010x}, .channels = {spmi.get("channels", 0):#010x}, '
                       f'.ee = {spmi.get("ee", 0)}'
                       + (f', .channel_map = {spmi["channel_map"]:#010x}' if spmi.get('channel_map') else '')
                       + (f', .bus = {spmi["bus"]}' if spmi.get('bus') else '') + ' },')
        adreno = soc.get('adreno')
        if adreno:
            out += ['\t\t.adreno = {',
                    f'\t\t\t.gpu = {adreno["gpu"]:#010x}, .gmu = {adreno["gmu"]:#010x}, .gpucc = {adreno["gpucc"]:#010x},',
                    f'\t\t\t.cx_misc = {adreno["cx_misc"]:#010x}, .rscc = {adreno["rscc"]:#010x}, .smmu = {adreno["smmu"]:#010x},',
                    f'\t\t\t.pdc = {adreno["pdc"]:#010x}, .qfprom = {adreno["qfprom"]:#010x}, .tsens = {adreno.get("tsens", 0):#010x},',
                    '\t\t},']
        pins = soc.get('pins')
        if pins:
            out.append(f'\t\t.pins = {{ .tlmm = {pins["tlmm"]:#010x} }},')
        camera = soc.get('camera')
        if camera:
            out += ['\t\t.camera = {',
                    f'\t\t\t.camcc = {camera["camcc"]:#010x}, .ife = {camera["ife"]:#010x}, '
                    f'.csid = {camera["csid"]:#010x}, .csiphy = {camera["csiphy"]:#010x},',
                    '\t\t\t' + ', '.join(f'.{key} = {camera[key]:#x}' for key in CAMCC_OFFSETS) + ',',
                    f'\t\t\t.mclk_count = {len(camera["mclk_rcg"])}, .csiphy_count = {len(camera["csiphy_branch"])},',
                    *(f'\t\t\t.{key} = {{ {", ".join(f"{v:#x}" for v in camera[key])} }},' for key in CAMCC_LISTS + tuple(CAMCC_PLLS)),
                    '\t\t\t' + ', '.join(f'.{key} = {camera[key]}' for key in CAMCC_SOURCES) + ',',
                    '\t\t},']
        lpass = soc.get('lpass')
        if lpass:
            out += ['\t\t.lpass = {',
                    f'\t\t\t.tx_macro = {lpass["tx_macro"]:#010x}, .va_macro = {lpass["va_macro"]:#010x},',
                    f'\t\t\t.tx_swr = {lpass["tx_swr"]:#010x}, .tx_swr_hctl = {lpass["tx_swr_hctl"]:#010x},',
                    f'\t\t\t.lpi = {lpass["lpi"]:#010x}, .lpi_slew = {lpass["lpi_slew"]:#010x},',
                    f'\t\t\t.swr_tx_pin_count = {len(lpass["swr_tx_pins"])}, '
                    f'.swr_tx_pins = {{ {", ".join(str(v) for v in lpass["swr_tx_pins"])} }}, '
                    f'.swr_tx_slew = {{ {", ".join(str(v) for v in lpass["swr_tx_slew"])} }},',
                    '\t\t},']
        if 'smmu' in soc:
            streams = ''.join(f', .{key} = {{ {soc["smmu"][key][0]:#x}, {soc["smmu"][key][1]:#x} }}'
                              for key in SMMU_STREAMS if key in soc['smmu'])
            out.append(f'\t\t.smmu = {{ .apps = {soc["smmu"]["apps"]:#010x}{streams} }},')
        ipc = soc.get('ipc')
        if ipc:
            out.append(f'\t\t.ipc = {{ .aoss = {ipc["aoss"]:#010x}, .ipcc = {ipc["ipcc"]:#010x}, .smem = {ipc["smem"]:#010x}, '
                       f'.smem_size = {ipc["smem_size"]:#x}, .smem_lock = {ipc["smem_lock"]:#010x}' +
                       (f', .ipcc_interrupt = {ipc["ipcc_interrupt"]}' if 'ipcc_interrupt' in ipc else '') + ' },')
        if 'ipa' in soc:
            out.append('\t\t.ipa = { ' + ', '.join(f'.{key} = {soc["ipa"][key]:#010x}' for key in SOC_SCHEMA['ipa']) + ' },')
        rpmh = soc.get('rpmh')
        if rpmh:
            out.append(f'\t\t.rpmh = {{ .cmd_db = {rpmh["cmd_db"]:#010x}, .cmd_db_size = {rpmh["cmd_db_size"]:#x}, '
                       f'.rsc = {rpmh["rsc"]:#010x}, .tcs_offset = {rpmh["tcs_offset"]:#x} }},')
        keys = board.get('buttons')
        if keys:
            names = ''.join(f', .{key} = {c_string(keys[key])}' for key in ('pon_name', 'volume_up_name') if key in keys)
            out.append(f'\t\t.buttons = {{ .pon = {keys["pon"]:#05x}, .volume_up = {keys["volume_up"]:#05x}{names} }},')
        clock = board.get('rtc')
        if clock:
            name = f', .name = {c_string(clock["name"])}' if 'name' in clock else ''
            out.append(f'\t\t.rtc = {{ .peripheral = {clock["peripheral"]:#05x}{name} }},')
        motor = board.get('haptic')
        if motor:
            out.append(f'\t\t.haptic = {{ .sda = {motor["sda"]}, .scl = {motor["scl"]}, .reset = {motor["reset"]}, '
                       f'.interrupt = {motor["interrupt"]}, .f0_calibration = {motor["f0_calibration"]:#04x} }},')
        imu = board.get('imu')
        if imu:
            axis, sign = imu_mounting(imu['mount'])
            out.append(f'\t\t.imu = {{ .sda = {imu["sda"]}, .scl = {imu["scl"]}, .interrupt = {imu["interrupt"]}, '
                       f'.address = {imu["address"]:#04x}, .full_scale = {imu["full_scale"]}, '
                       f'.axis = {{ {", ".join(map(str, axis))} }}, .sign = {{ {", ".join(map(str, sign))} }} }},')
        if board.get('mic'):
            out.append(f'\t\t.mic = {{ .wired = 1, .codec_reset = {board["mic"]["codec_reset"]} }},')
        own = board.get('storage')
        if own:
            out.append(f'\t\t.storage = {{ .first_lba = {own["first_lba"]}ULL, .blocks = {own["last_lba"] - own["first_lba"] + 1}ULL, '
                       f'.write_first = {own["write_first"]}ULL }},')
        plat = soc.get('platform', {})
        if plat.get('ufs') or plat.get('ufs_irq'):
            fields = []
            if plat.get('ufs'):
                fields.append(f'.ufs = {plat["ufs"]:#010x}')
            if plat.get('ufs_irq'):
                fields.append(f'.ufs_irq = {plat["ufs_irq"]}')
            out.append(f'\t\t.platform = {{ {", ".join(fields)} }},')
        bt = board.get('bluetooth')
        if bt:
            out.append('\t\t.bluetooth = {')
            for key in ('serial_engine', 'wrapper', 'clock_source', 'vote_register', 'uart_function', 'enable_ppid', 'sw_ctrl'):
                out.append(f'\t\t\t.{key} = {bt[key]:#x},')
            for key in ('clocks', 'votes', 'uart_pins', 'supply_mv'):
                out.append(f'\t\t\t.{key} = {{ {", ".join(str(n) for n in bt[key])} }},')
            out.append(f'\t\t\t.supply_count = {len(bt["supplies"])}, .supplies = {{ {", ".join(c_string(n) for n in bt["supplies"])} }},')
            out.append(f'\t\t\t.rf_clock = {c_string(bt["rf_clock"])},')
            files = ', '.join(f'.{key} = {c_string(bt[key])}' for key in ('firmware', 'rampatch', 'nvm') if key in bt)
            out.append((f'\t\t\t{files},\n' if files else '') + '\t\t},')
        wcn = board.get('bt_wcn6750')
        if wcn:
            rails = f', .supply = {{ {", ".join(c_string(n) for n in wcn["supplies"])} }}' if 'supplies' in wcn else ''
            out.append(f'\t\t.bt_wcn6750 = {{ .serial_engine = {wcn["serial_engine"]:#x}, .wrapper = {wcn["wrapper"]:#x}{rails} }},')
        touch = board.get('touch')
        if touch:
            pins, clocks = touch['bus_pins'], touch['clocks']
            straps = touch.get('vendor_pins', [-1, -1])
            supplies = ', '.join(f'.{key} = {c_string(touch[key])}' for key in ('io_supply', 'analog_supply') if key in touch)
            novatek = touch.get('novatek_registers')
            out += [
                '\t\t.touch = {',
                f'\t\t\t.serial_engine = {touch["serial_engine"]:#010x},',
                f'\t\t\t.m_ahb_clock = {clocks[0]:#x}, .s_ahb_clock = {clocks[1]:#x}, .se_clock = {clocks[2]:#x},',
                f'\t\t\t.vote_register = {touch["vote_register"]:#x}, .vote = {{ {", ".join(str(bit) for bit in touch["votes"])} }},',
                f'\t\t\t.data_in = {pins[0]}, .data_out = {pins[1]}, .clock = {pins[2]}, .chip_select = {pins[3]},',
                f'\t\t\t.interrupt = {touch["interrupt"]}, .reset = {touch.get("reset", -1)},',
                f'\t\t\t.analog_enable = {touch.get("analog_enable", -1)}, .vendor_pin = {{ {straps[0]}, {straps[1]} }},',
            ] + ([f'\t\t\t{supplies},'] if supplies else []) + [
                f'\t\t\t.max_x = {touch.get("coordinates", [0, 0])[0]}, .max_y = {touch.get("coordinates", [0, 0])[1]},',
            ] + ([f'\t\t\t.novatek_register = {{ {novatek[0]:#x}, {novatek[1]:#x} }},'] if novatek else []) + [
                '\t\t},',
            ]
        wired = board.get('touch_i2c')
        if wired:
            supplies = ''.join(f' .{key} = {c_string(wired[key])},' for key in ('io_supply', 'analog_supply') if key in wired)
            out += [
                '\t\t.touch_i2c = {',
                f'\t\t\t.sda = {wired["sda"]}, .scl = {wired["scl"]}, .interrupt = {wired["interrupt"]}, .reset = {wired["reset"]},',
                f'\t\t\t.address = {wired["address"]:#04x}, .contacts = {wired["contacts"]}, '
                f'.analog_enable = {wired.get("analog_enable", -1)},',
                f'\t\t\t{supplies.strip() + " " if supplies else ""}.analog_mv = {wired.get("analog_millivolts", 0)},',
                f'\t\t\t.max_x = {wired["coordinates"][0]}, .max_y = {wired["coordinates"][1]},',
                '\t\t},',
            ]
        amps = board.get('speaker')
        if amps:
            out.append(f'\t\t.speaker = {{ .sda = {amps["sda"]}, .scl = {amps["scl"]}, '
                       f'.address = {{ {amps["addresses"][0]:#04x}, {amps["addresses"][1]:#04x} }}, '
                       f'.interrupt = {{ {amps["interrupts"][0]}, {amps["interrupts"][1]} }},\n\t\t\t'
                       f'.sound_pin = {{ {", ".join(str(pin) for pin in amps["sound_pins"])} }}, '
                       f'.sound_function = {amps["sound_function"]}, .tdm = {amps.get("tdm", 0)} }},')
        torch = board.get('torch')
        if torch:
            out.append(f'\t\t.torch = {{ .flash = {torch["flash"]:#05x}, .temp_alarm = {torch["alarm"]:#05x} }},')
        adsp = board.get('adsp')
        if adsp:
            out.append(f'\t\t.adsp = {{ .firmware = {c_string(adsp["firmware"])}, .memory = {adsp["memory"]:#010x}, '
                       f'.memory_size = {adsp["memory_size"]:#010x}, '
                       f'.charge_counter_divisor = {adsp.get("charge_counter_divisor", 1)} }},')
        modem = board.get('modem')
        if modem:
            out.append('\t\t.modem = { ' + ', '.join(f'.{key} = {modem[key]:#010x}' for key in (
                'memory', 'memory_size', 'buffer', 'ipa_memory', 'ipa_memory_size')) + f',\n\t\t\t.ipa_firmware = {c_string(modem["ipa_firmware"])} }},')
        radio = board.get('wifi')
        if radio:
            supplies = ", ".join(c_string(name) for name in radio.get("supplies", ["", "", ""]))
            out.append(f'\t\t.wifi = {{ .radio_model = {radio["radio_model"]}, .early_pool_mb = {radio.get("early_pool_mb", 0)}, '
                       f'.dsp_memory = {radio.get("dsp_memory", 0):#010x}, .dsp_memory_size = {radio.get("dsp_memory_size", 0):#010x},\n\t\t\t'
                       f'.pin = {{ {", ".join(str(pin) for pin in radio.get("pins", [-1, -1, -1]))} }}, '
                       f'.supply = {{ {supplies} }},\n\t\t\t'
                       + ''.join(f'.{key} = {radio[key]:#010x},\n\t\t\t' for key in ('radio_addresses', 'msi_register') if key in radio) +
                       f'.board_data = {c_string(radio.get("board_data", "board.bin"))}, .regdb = {c_string(radio.get("regdb", "regdb.bin"))} }},')
        cameras = board.get('camera')
        if cameras:
            names = [sensor['name'] for sensor in cameras['sensors']]
            out += ['\t\t.cameras = {',
                    f'\t\t\t.pmic_sda = {cameras["pmic_pins"][0]}, .pmic_scl = {cameras["pmic_pins"][1]}, '
                    f'.pmic_reset = {cameras["pmic_reset"]:#05x}, '
                    f'.sensor_count = {len(names)},',
                    f'\t\t\t.test_sensor = {names.index(cameras.get("test_sensor", names[0]))}, '
                    f'.darwin_sensor = {names.index(cameras.get("darwin_sensor", names[0]))}, '
                    f'.darwin_front = {names.index(cameras["darwin_front"]) if "darwin_front" in cameras else "0xff"},',
                    '\t\t\t.sensors = {']
            for sensor in cameras['sensors']:
                supplies = ', '.join(f'.{key} = {{ {", ".join(str(v) for v in supply_of(sensor.get(key)))} }}'
                                     for key in ('vana', 'vdig', 'vio'))
                out += [f'\t\t\t\t{{ .name = {c_string(sensor["name"])}, .chip = {c_string(sensor["chip"])}, '
                        f'.cci = {sensor["cci"][0]}, .cci_master = {sensor["cci"][1]}, '
                        f'.sda = {sensor["pins"][0]}, .scl = {sensor["pins"][1]}, .reset = {sensor["reset"]},',
                        f'\t\t\t\t  .mclk = {sensor["mclk"]}, .mclk_pin = {sensor["mclk_pin"]}, .csiphy = {sensor["csiphy"]}, '
                        f'.focus_motor = {int("focus_motor" in sensor)}, .upside_down = {int(sensor.get("upside_down", False))}, '
                        f'.focus_supply = {c_string(FOCUS_SUPPLY.fullmatch(sensor["focus_supply"])[1] if "focus_supply" in sensor else "")}, '
                        f'.focus_mv = {FOCUS_SUPPLY.fullmatch(sensor["focus_supply"])[2] if "focus_supply" in sensor else 0},',
                        f'\t\t\t\t  {supplies} }},']
            out += ['\t\t\t},', '\t\t},']
        gpu = board.get('gpu')
        if gpu:
            out += [
                '\t\t.gpu = {',
                f'\t\t\t.model = {c_string(gpu["model"])}, .firmware = {c_string(gpu["firmware"])},',
            ]
            if 'alt_model' in gpu:
                bins = (gpu['alt_bins'] * 2)[:2]        # (one bin: twice, an empty place would be bin 0)
                out.append(f'\t\t\t.alt_model = {c_string(gpu["alt_model"])}, '
                           f'.alt_bins = {{ {bins[0]:#x}, {bins[1]:#x} }},')
            if 'zap_memory' in gpu:
                out.append(f'\t\t\t.zap_memory = {gpu["zap_memory"]:#010x},')
            out += [
                f'\t\t\t.chip_id = {gpu["chip_id"]:#010x}, .gmem_bytes = {gpu["gmem_kb"]} * 1024,',
                f'\t\t\t.primitive_fifo = {gpu["primitive_fifo"]:#010x}, .hang_cycles = {gpu["hang_cycles"]:#x}, '
                f'.uche_cmdq_config = {gpu.get("uche_cmdq_config", 0):#x},',
                f'\t\t\t.speed_fuse = {gpu["speed_fuse"]:#x}, .gaming_fuse = {gpu["gaming_fuse"]:#x}, '
                f'.highest_bank_bit = {gpu["highest_bank_bit"]},',
                f'\t\t\t.gcc_debug_gpucc = {gpu["gcc_debug_gpucc"]:#x}, '
                f'.zap_must_authenticate = {int(gpu.get("zap_must_authenticate", False))},',
                f'\t\t\t.speed_count = {len(gpu["speeds_khz"])}, .default_speed = {gpu["default_speed"]},',
                f'\t\t\t.speeds_khz = {{ {", ".join(str(v) for v in gpu["speeds_khz"])} }},',
                f'\t\t\t.speed_levels = {{ {", ".join(str(v) for v in gpu["speed_levels"])} }},',
            ]
            if 'speed_bins' in gpu:
                pairs = list(zip(gpu['speed_bins'][::2], gpu['speed_bins'][1::2]))
                out.append(f'\t\t\t.speed_bin_count = {len(pairs)}, '
                           f'.speed_bins = {{ {", ".join(f"{{ {b}, {n} }}" for b, n in pairs)} }},')
            out.append('\t\t},')
        if has_thermal:
            floors = ', '.join(str(v) for v in thermal.get('floor_mhz', [])) or '0'
            out += [
                '\t\t.thermal = {',
                f'\t\t\t.tsens = {{ {", ".join(f"{v:#010x}" for v in tsens)} }},',
                f'\t\t\t.floor_mhz = {{ {floors} }},',
                '\t\t},',
            ]
        out.append('\t},')
    bits = dict(feature_bits())
    names = ', '.join(c_string(bits.get(bit, '?')) for bit in range(max(bits) + 1))
    out += ['};',
            '',
            'const unsigned darwin_board_count = sizeof(darwin_boards) / sizeof(darwin_boards[0]);',
            '',
            '/* the features by their bit, as board.dts spells them */',
            f'const char *const darwin_feature_names[] = {{ {names} }};',
            'const unsigned darwin_feature_count = sizeof(darwin_feature_names) / sizeof(darwin_feature_names[0]);',
            '/* ... and room for all of them in one line, a space between two and the end */',
            f'#define DARWIN_FEATURES_TEXT {sum(len(bits.get(bit, "?")) + 1 for bit in range(max(bits) + 1))}',
            '',
            '#endif /* _DARWIN_BOARD_TABLE_H */',
            '']
    return '\n'.join(out)


def platforms_text(socs, boards):
    """platforms.h: the loader's description of every board with a [loader] section."""
    out = ['/*',
           ' * GENERATED by tools/boards.py gen from pexpert/boards/NAME/board.dts ([loader]) and soc.dtsi',
           ' * ([platform]): do not edit. Included by src/platform.h of the loader, which has struct platform',
           ' * and says what each field is for.',
           ' */',
           '']
    listed = []
    for name in sorted(boards):
        board = boards[name]
        if 'loader' not in board:
            continue
        loader, platform = board['loader'], socs[name]['platform']
        symbol = 'platform_' + name.replace('-', '_')
        fields = [f'.name = {c_string(name)}',
                  f'.io_base = {platform["io_base"]:#010x}', f'.io_size = {platform["io_size"]:#010x}',
                  f'.gic_dist = {platform["gic_dist"]:#010x}', f'.gic_redist = {platform["gic_redist"]:#010x}']
        for key in ('gic_redist_size', 'gic_redist_stride', 'uart', 'ufs', 'ufs_irq'):
            if key in platform:
                fields.append(f'.{key} = {platform[key]:#010x}')
        fields += [f'.psci_hvc = {int(platform["psci"] == "hvc")}',
                   f'.log_other_cpu = {int(loader.get("log_other_cpu", False))}',
                   f'.uefi_charger = {int(loader.get("uefi_charger", False))}',
                   f'.cores = {platform["cores"]}', f'.core_shift = {platform["core_shift"]}',
                   f'.timeout_scale = {platform.get("timeout_scale", 0)}',
                   f'.small_cores = {platform.get("small_cores", 0):#x}',
                   f'.fb_base = {loader.get("fb_base", 0):#010x}']
        own = board.get('storage')
        if own:
            fields.append(f'.own = {{ .type = {c_guid(own["type_guid"])}, .unique = {c_guid(own["unique_guid"])},\n'
                          f'\t\t.first_lba = {own["first_lba"]}ULL, .last_lba = {own["last_lba"]}ULL, '
                          f'.write_first = {own["write_first"]}ULL }}')
        out += [f'/* {board["description"]} ({board["soc"]}) */',
                f'static const struct platform {symbol} = {{']
        out += [f'\t{field},' for field in fields]
        out += ['};', '']
        if 'fb_base' in loader:
            listed.append(symbol)
    out += ['/* the boards told apart by the framebuffer their firmware reports; one that matches none is the emulator */',
            'static const struct platform *const platforms[] = {']
    out += [f'\t&{symbol},' for symbol in listed]
    out += ['};', '']
    return '\n'.join(out)


def user_boards_text(socs, boards):
    """user_boards.h: what the libraries injected into Darwin's processes know of each board."""
    out = ['/*',
           ' * GENERATED by tools/boards.py gen from pexpert/boards/NAME/board.dts ([screen]): do not edit.',
           ' * What user space is told of a board. The libraries put into programs read the board\'s name from',
           ' * IODeviceTree:/chosen/darwin-board, as the loader set it, and look it up here.',
           ' */',
           '#ifndef _DARWIN_BOARDS_H',
           '#define _DARWIN_BOARDS_H',
           '',
           'struct darwin_user_board {',
           '\tconst char *name;',
           '\tint statusbar_leading_shift;    /* points the status bar\'s leading items move right, past a camera there */',
           '};',
           '',
           'static const struct darwin_user_board darwin_user_boards[] = {']
    for name in sorted(boards):
        screen = boards[name].get('screen', {})
        out.append(f'\t{{ {c_string(name)}, {screen.get("statusbar_leading_shift", 0)} }},')
    out += ['};',
            '',
            '#endif /* _DARWIN_BOARDS_H */',
            '']
    return '\n'.join(out)


def generated(socs, boards):
    """What gen writes: {file name: text}."""
    return {KERNEL_TABLE: table_text(socs, boards), LOADER_TABLE: platforms_text(socs, boards),
            USER_TABLE: user_boards_text(socs, boards),
            FIELDS_TABLE: boarddata.fields_header(BOARD_HEADER.read_text())}


def board_data_text(name, board, soc):
    """Serialize one board package into the darwin-board 1 text passed via /chosen/opencore-board."""
    missing = boarddata.platform_missing(soc)
    if missing:
        raise SystemExit(f'{name}: soc.dtsi platform {{ }} is missing: {", ".join(missing)}')
    rendered = table_text({name: soc}, {name: board})
    start = rendered.index('\n\t{') + 1
    end = rendered.index('\n\t},') + 4
    row = rendered[start:end].rstrip(',')
    lines = [boarddata.MAGIC] + boarddata.loader_lines(name, board, soc)
    lines += boarddata.kernel_lines(BOARD_HEADER.read_text(), row, [f for _, f in feature_bits()])
    return '\n'.join(lines) + '\n'


def write_generated(out, socs, boards):
    """Write the tables into the directory `out`; a file that is what it would be is left alone, so that
    nothing is recompiled for it. Returns the names of the files that were written."""
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    written = []
    for name, text in generated(socs, boards).items():
        path = out / name
        if not path.exists() or path.read_text() != text:
            path.write_text(text)
            written.append(name)
    return written


def board_to_boot(boards, name=None):
    """The board a boot tool is to start, as (name, board): the one named, or the only package here that has
    a boot { } section. A SystemExit that says what there is otherwise."""
    bootable = {n: board for n, board in boards.items() if 'boot' in board}
    if name is None:
        if len(bootable) != 1:
            raise SystemExit('which phone? --board NAME (here: ' + (', '.join(sorted(bootable)) or 'no package with a '
                             'boot { } section; a phone is brought in with tools/device.py add NAME') + ')')
        name = next(iter(bootable))
    if name not in bootable:
        raise SystemExit(f'no board "{name}" with a boot {{ }} section here (tools/boards.py list); a phone is brought in '
                         f'with tools/device.py add {name}')
    return name, bootable[name]


def boot_arguments(board, more=()):
    """The board's boot arguments of a plain run with `more` (NAME or NAME=VALUE each) added: one that
    names an argument the board has takes its place, the others follow in the order given."""
    arguments = {argument.split('=', 1)[0]: argument for argument in board['boot']['bootargs']}
    for argument in more:
        if not re.fullmatch(r'[A-Za-z0-9_-]+(=\S*)?', argument):
            raise SystemExit(f'"{argument}" is not NAME or NAME=VALUE')
        arguments[argument.split('=', 1)[0]] = argument
    return list(arguments.values())


def dts_value(key, value, number=None):
    """A value as a board file writes it; a SoC file's numbers as soc_value() writes them."""
    if number is not None and isinstance(value, (int, list)) and not isinstance(value, bool) and \
            not (isinstance(value, list) and value and isinstance(value[0], str)):
        return boardfile.value_text(value, lambda v: number(key, v))
    return boardfile.value_text(value) if value is not True else '(set)'


def show_text(data, depth=0):
    """A board or SoC as it was read, in the files' syntax (show)."""
    out, pad = [], '\t' * depth
    for key, value in data.items():
        if isinstance(value, dict):
            out += [f'{pad}{boardfile.name_of(key)} {{', show_text(value, depth + 1).rstrip('\n'), f'{pad}}};']
        elif isinstance(value, list) and value and isinstance(value[0], dict):
            singular = key[:-1] if key.endswith('s') else key
            for i, item in enumerate(value):
                out += [f'{pad}{boardfile.name_of(singular)}@{i} {{', show_text(item, depth + 1).rstrip('\n'), f'{pad}}};']
        elif value is not False:
            out.append(pad + boardfile.property_line(key, value))
    return '\n'.join(line for line in out if line) + '\n'


COUNTS = ('cores', 'core_shift', 'ee', 'bus', 'timeout_scale', 'domain_cores')     # numbers a person counts in


def soc_number(key, value):
    """A number of a SoC file as a person writes it: addresses in eight hex digits, offsets and masks in
    hex, counts in decimal."""
    if key in COUNTS:
        return str(value)
    return f'{value:#010x}' if value >= 0x10000 else f'{value:#x}'


def soc_value(key, value):
    return boardfile.value_text(value, lambda v: soc_number(key, v))


class Writer:
    """A board or SoC file being written: comments, nodes and properties, indented with tabs, a value's
    comment at the files' column."""

    def __init__(self):
        self.lines, self.open_nodes = [], []

    def comment(self, *texts):
        depth = len(self.open_nodes)
        self.lines += ['\t' * depth + ('// ' + text if text else '//') for text in texts]

    def blank(self):
        self.lines.append('')

    def node(self, name, commented=False):
        self.lines.append('\t' * len(self.open_nodes) + ('// ' if commented else '') + name + ' {')
        self.open_nodes.append(commented)

    def end(self):
        while self.lines and self.lines[-1] == '':
            self.lines.pop()
        commented = self.open_nodes.pop()
        self.lines.append('\t' * len(self.open_nodes) + ('// ' if commented else '') + '};')

    def prop(self, text, said=(), commented=None):
        """A property, as `name = <...>;` text; said: the lines of the comment after it."""
        commented = self.open_nodes[-1] if commented is None and self.open_nodes else bool(commented)
        indent = '\t' * len(self.open_nodes)
        line = indent + ('// ' if commented else '') + text
        for i, more in enumerate(said):
            if i:
                line = indent + ('//' if commented else '')
            width = len(line.expandtabs(8))
            self.lines.append(line + ' ' * max(1, boardfile.COMMENT_COLUMN - width) + '// ' + more)
        if not said:
            self.lines.append(line)

    def text(self):
        return '/dts-v1/;\n\n' + '\n'.join(self.lines).rstrip() + '\n'


def soc_template():
    """The template of a SoC file: the one beside the packages, or this checkout's."""
    template = DEVICES / '_template' / 'soc.dtsi'
    return template if template.exists() else Path(__file__).resolve().parent.parent / 'pexpert/boards/_template/soc.dtsi'


def template_says(template):
    """What the template of a SoC file says of each section and key: {section: the comment lines above
    its node}, {(section, key): the comment after the value, with the lines that continue it}."""
    return template_read(template)[:2]


def template_read(template):
    """template_says(), and {(section, key): the value the template gives as its example, a number}."""
    above, after, examples, section, pending, last = {}, {}, {}, '', [], None
    for line in template.read_text().splitlines() if template.exists() else []:
        text = line.strip()
        header = re.fullmatch(r'([\w-]+) \{', text)
        value = re.match(r'([\w-]+) = [^;]*;\s*//\s?(.*)', text)
        if header:
            section, last = boardfile.key_of(header[1]), None
            above[section], pending = pending, []
        elif value:
            last = (section, boardfile.key_of(value[1]))
            after[last], pending = [value[2]], []
            number = re.match(r'[\w-]+ = <(0x[0-9a-fA-F]+)>;', text)
            if number:
                examples[last] = int(number[1], 16)
        elif text.startswith('//') and last and len(line.expandtabs(8)) - len(line.expandtabs(8).lstrip()) >= 24:
            after[last].append(text[2:].strip())                  # a comment that goes on under the value's
        elif text.startswith('//'):
            pending, last = pending + [text[2:].strip()], None
        else:
            pending, last = [], None
    return above, after, examples


def with_this_node(said, example, value):
    """A template's comment of a value with its example node's address (clock-controller@100000) made the value's."""
    if example is None or not isinstance(value, int) or example == value:
        return said
    return [re.sub(rf'@{example:x}\b', f'@{value:x}', line) for line in said]


def the_chip_s_words(text, found):
    """A new SoC file's comments in the chip's words where the tree has them: the template's qcom,CODENAME-gcc and the
    like the tree's own compatible strings, CODENAME the chip's code name. What is left, doctor says."""
    for kind, compatible in found.items():
        if kind != 'codename':
            text = re.sub(rf'qcom,CODENAME-{kind}\b', compatible, text)
    return text.replace('CODENAME', found['codename']) if 'codename' in found else text


def soc_section(out, section, values, above, after, keys=None, more=(), commented=False, examples=None):
    """A section of a new SoC file: each value with what the template says of its key; a key it has no
    value for is left commented out, to be filled in. more: (key, value, comment) to offer commented out.
    commented: the whole section, for one that cannot be complete from a tree and is needed by one feature only."""
    out.comment(*above.get(section, []))
    out.node(boardfile.name_of(section), commented=commented)
    for key, value, why in more:
        out.prop(f'{boardfile.name_of(key)} = {soc_value(key, value)};', [why], commented=True)
    for key in keys or values:
        name = boardfile.name_of(key)
        if key in values:
            out.prop(f'{name} = {soc_value(key, values[key])};',
                     with_this_node(after.get((section, key), []), (examples or {}).get((section, key)), values[key]))
        else:
            said = after.get((section, key), [''])
            out.prop(f'{name} = <0x...>;', [('TO FILL IN: ' + said[0]).rstrip(': ')], commented=True)
    out.end()
    out.blank()


def sibling_socs():
    """The soc.dtsi of every device package there is."""
    return [path.parent / 'soc.dtsi' for path in board_files() if (path.parent / 'soc.dtsi').exists()]


def soc_name_of(path):
    """The name a soc.dtsi gives its SoC; None when it cannot be read."""
    try:
        return boardfile.parse(path.read_text(), SOC_SCHEMA).get('name')
    except boardfile.FileError:
        return None


def tree_source(dts):
    """The text of a device tree's source, FILE of --dts; a SystemExit that says what to do when it is none: a file
    that is not there, or the compiled tree as the phone gives it (/sys/firmware/fdt), which dtc turns into source."""
    try:
        data = Path(dts).read_bytes()
    except OSError as error:
        raise SystemExit(f'--dts {dts}: {error.strerror or error}: it is the phone\'s device tree as source '
                         '(doc/porting/porting.md, "What you need from the phone")')
    if data[:4] == b'\xd0\x0d\xfe\xed':
        raise SystemExit(f'--dts {dts} is a compiled device tree, and its source is what is read: '
                         f'dtc -I dtb -O dts {dts} > phone.dts, then --dts phone.dts')
    return data.decode(errors='replace')


def new_board(name, soc_name, dts=None, panel=None, description=None, moved=False):
    """moved: the package is taken elsewhere by the caller (tools/device.py init), who says where it is and what is
    next; nothing is said here of where it was made."""
    for what, given in (('the board', name), ('the SoC (--soc)', soc_name)):
        if not NAME.match(given):
            like = re.sub(r'[^a-z0-9-]+', '-', given.lower()).strip('-')
            raise SystemExit(f'"{given}": {what} is named in lower-case letters, digits and dashes' +
                             (f' ("{like}")' if like else ''))
    board_path = DEVICES / name / 'board.dts'
    soc_path = board_path.parent / 'soc.dtsi'
    if board_path.exists():
        raise SystemExit(f'{shown(board_path)} is there already')
    soc, board, notes = from_dts(tree_source(dts), panel) if dts else ({}, {}, [])
    said = (lambda text: None) if moved else print
    started = 'Started by tools/boards.py new' + (f' from {dts.name}' if dts else '') + '.'
    out = Writer()
    out.comment(f'{description or name}. {started}',
                'Every value here is to be checked against the device before it is relied on (doc/porting/porting.md).')
    out.node('/')
    out.prop(f'name = "{name}";', ['what the loader puts in /chosen/darwin-board'])
    out.prop(f'description = {boardfile.value_text(description or name)};')
    out.prop(f'soc = "{soc_name}";')
    out.blank()
    out.comment('Nothing yet: a feature is listed once its driver has been seen to work on this board',
                '(doc/porting/porting.md goes through them in the order to try).')
    out.prop('features = <>;')
    out.blank()
    light = board.get('backlight', {'type': 'soft'})
    if light.get('panel'):
        out.comment(f'The panel: {light["panel"]}' + (f' ("{light["panel_name"]}")' if light.get('panel_name') else ''))
    out.node('backlight')
    for key in ('type', 'panel_mode', 'min', 'max', 'restore', 'bytes', 'byte_order'):
        if key in light:
            out.prop(boardfile.property_line(key, light[key]))
    out.end()

    def section(title, node, values, commented=False):
        out.blank()
        out.comment(*title)
        out.node(node, commented)
        for key, value in values:
            out.prop(boardfile.property_line(key, value, lambda v: f'{v:#05x}' if node in ('buttons', 'torch', 'rtc') else
                                                     f'{v:#010x}' if v >= 0x10000 else str(v)))
        out.end()

    keys = board.get('buttons', {})
    if 'pon' in keys and 'volume_up' in keys:
        section(('The keys on the PMICs, for the feature "buttons-pmic": SPMI slave << 8 | the high byte of the',
                 "peripheral's registers."), 'buttons',
                [(key, keys[key]) for key in ('pon', 'pon_name', 'volume_up', 'volume_up_name') if key in keys])
    clock = board.get('rtc', {})
    if 'peripheral' in clock:
        section(("The PMIC's real-time clock, read once at boot (rtc=0 leaves it alone): SPMI slave << 8 | the high byte",
                 "of its RTC_RW block's registers."), 'rtc', [(key, clock[key]) for key in ('peripheral', 'name') if key in clock])
    torch = board.get('torch', {})
    if 'flash' in torch and 'alarm' in torch:
        section(('The flashlight\'s part on the PMIC, for the feature "torch-pm8350c": the flash LED module and that',
                 "PMIC's temperature alarm, each as SPMI slave << 8 | the high byte of its registers."), 'torch',
                [('flash', torch['flash']), ('alarm', torch['alarm'])])
    bt = board.get('bluetooth', {})
    if bt:
        section(('Bluetooth H4, feature "bluetooth-wcn-uart": only values the tree associates explicitly.',
                 'Fill the remaining bluetooth keys from pexpert/boards/_template/board.dts; clock votes and',
                 'VRM resource names need the clock/power drivers. Inspect with bt=-1 first.'),
                'bluetooth', list(bt.items()), commented=True)
    wired = board.get('touch', {})
    if 'interrupt' in wired:
        keys = [key for key in ('serial_engine', 'bus_pins', 'interrupt', 'reset', 'io_supply', 'analog_supply', 'analog_enable',
                                'coordinates', 'novatek_registers') if key in wired]
        makers, engine = wired.get('makers', []), wired.get('serial_engine')
        # a wrapper's engines are 0x4000 apart, from a multiple of 0x40000 on
        ask = f'tools/qupclocks.py gcc-SOC.c WRAPPER {engine % 0x40000 // 0x4000}' if engine else 'tools/qupclocks.py'
        section(('The touch controller\'s wiring as the phone\'s tree has it, to be checked against the phone. Its node is for '
                 + ' and '.join(maker.capitalize() for maker in makers) + ':',
                 'the feature ' + TOUCH_FEATURE_OF.get(makers[0] if makers else '', '"touch-..."') + '; when no such controller '
                 'answers, the others on SPI are tried.',
                 'Not in any tree: the engine\'s clocks and votes'
                 + (', and the two straps (vendor-pins) touch-goodix asks for' if 'goodix' in makers else '') + '.',
                 f'{ask} prints the first from Linux\'s clock driver.'), 'touch',
                [(key, wired[key]) for key in keys], commented=True)
    dsp = board.get('adsp', {})
    if 'memory' in dsp:
        section(('The audio DSP, for the feature "adsp": its reserved memory is from the tree; the directory with',
                 "this phone's adsp.mdt and its parts is yours to name (pexpert/boards/_template/board.dts)."), 'adsp',
                [('firmware', f'fw-audio-{name}'), ('memory', dsp['memory']), ('memory_size', dsp['memory_size'])], commented=True)
    modem = board.get('modem', {})
    if modem:
        section(('The modem, for the feature "modem-sm7325", all of it from the tree: the memory kept for its image, for the',
                 "IPA's and (the compute DSP's, which is not started here) for its file systems."), 'modem',
                [(key, modem[key]) for key in BOARD_SCHEMA['modem']], commented=True)
    amplifiers = board.get('speaker', {})
    if 'sound_pins' in amplifiers:
        section(('The speaker\'s amplifiers, for the feature "speaker-aw88261": the sound\'s four pins are from the tree',
                 '(bit clock, frame sync, data in, data out); the bus, the addresses, the interrupts and the pins\'',
                 'function are yours to fill in (pexpert/boards/_template/board.dts says where each is).'), 'speaker',
                [('sound_pins', amplifiers['sound_pins'])], commented=True)
    codec = board.get('mic', {})
    if 'codec_reset' in codec:
        section(('The microphones\' codec, for the feature "mic-wcd938x": its reset pin is from the tree.',), 'mic',
                [('codec_reset', codec['codec_reset'])])
    radio = board.get('wifi', {})
    if 'dsp_memory' in radio:
        section(('The Wi-Fi radio on the SoC\'s own DSP, for the feature "wifi-wcn6750": the DSP\'s reserved memory is',
                 'from the tree,', 'with the radio\'s pins where the Bluetooth node names them (pexpert/boards/_template/board.dts has the rest).'),
                'wifi', [('radio_model', 0), ('dsp_memory', radio['dsp_memory']), ('dsp_memory_size', radio['dsp_memory_size'])] +
                ([('pins', radio['pins'])] if 'pins' in radio else []), commented=True)
    out.end()
    board_path.parent.mkdir(parents=True)
    board_path.write_text(out.text())
    said(f'wrote {shown(board_path)}')
    # the package's README, from the template: what works is for the porter to say
    template = DEVICES / '_template' / 'README.md'
    if template.exists():
        readme = board_path.parent / 'README.md'
        readme.write_text(template.read_text().replace('MAKER MODEL', description or name).replace('NAME', name)
                          .replace('(SOC)', f'({soc_name})'))
        said(f'wrote {shown(readme)}: say there what works, and how it was verified')
    same = next((path for path in sibling_socs() if soc_name_of(path) == soc_name), None)
    if same:
        soc_path.write_text(same.read_text())
        said(f'wrote {shown(soc_path)}: a copy of {shown(same)}')
    else:
        out = Writer()
        out.comment(f'{soc_name}. {started}', 'What every board with this SoC shares: where its blocks are (doc/porting/porting.md).')
        out.node('/')
        out.prop(f'name = "{soc_name}";')
        out.prop(f'description = "{soc_name}";')
        out.blank()
        # each value with what the template says of its key: the file explains itself
        above, after, examples = template_read(soc_template())
        clocks = soc.get('clocks', {})
        if light.get('type') == 'dcs' or clocks:
            soc_section(out, 'clocks', clocks, above, after, examples=examples,
                        keys=('gcc', 'gcc_disp_ahb_cbcr', 'dispcc', 'dispcc_mdss_gdscr', 'dispcc_mdss_ahb_cbcr'))
        for part in ('display', 'pins', 'spmi', 'rpmh', 'ipc', 'smmu', 'ipa', 'adreno', 'thermal', 'cpufreq'):
            if part in soc:
                soc_section(out, part, soc[part], above, after, examples=examples)
        if 'lpass' in soc:
            # the microphones' SoundWire pins are in no tree's words the tool reads: the section waits, commented out,
            # until they are filled in for the feature that needs it
            soc_section(out, 'lpass', soc['lpass'], above, after, examples=examples, commented=True,
                        keys=('tx_macro', 'va_macro', 'tx_swr', 'tx_swr_hctl', 'lpi', 'lpi_slew', 'swr_tx_pins', 'swr_tx_slew'))
        if 'platform' in soc:
            soc_section(out, 'platform', soc['platform'], above, after, examples=examples, more=(
                ('io_base', 0x00400000, 'TO FILL IN for loader { }: one window over the SoC\'s peripherals, never 0'),
                ('io_size', 0x3FC00000, '(these two are what the Snapdragon 7-series ports use)')))
        out.end()
        soc_path.write_text(the_chip_s_words(out.text(), compatibles(tree_source(dts)) if dts else {}))
        said(f'wrote {shown(soc_path)}')
    for note in notes:
        print(as_written(f'note: {note}'))
    said('next: tools/boards.py check, then doc/porting/porting.md')


def tree_to_compare(text, panel=None):
    """What a device tree says, for comparing: as from_dts() has it, without what the reader assumed where
    the tree said nothing. Returns (soc_values, board_values, notes to show)."""
    tree_soc, tree_board, notes = from_dts(text, panel)
    # (and which of an arbiter's two buses the tree's spmi { } is, with what was left out for being on the other)
    said = [note for note in notes if 'several panels' in note or 'PMIC arbiter' in note]
    if any('"not named"' in note for note in notes):
        # a panel node that does not say how its light is controlled (a fragment whose other half is
        # elsewhere): "soft" was the reader's choice for a new board, not the tree's word
        tree_board.pop('backlight', None)
        said.append("the panel's node does not say how its light is controlled (qcom,mdss-dsi-bl-pmic-control-type): "
                    '[backlight] is not compared')
    return tree_soc, tree_board, said


def compare_text(name, board, soc, tree_soc, tree_board, tree_name):
    """A board and its SoC file against what a device tree says: (the text, how many values differ)."""
    counts = {'same': 0, 'differ': 0, 'unsaid': 0}
    out = [f'{name} against {tree_name}', '']

    def side(title, mine, tree, schema, key_value):
        lines = []
        for section, values in mine.items():
            if not isinstance(values, dict) or section not in schema:
                continue
            if not any(key in tree.get(section, {}) for key in values):
                # nothing of the section is in the tree: one line, not one for each value
                counts['unsaid'] += len(values)
                lines.append(f'    {"[" + section + "]":34} {len(values)} value{"s" if len(values) != 1 else ""}, '
                             'none of which the tree says')
                continue
            for key, value in values.items():
                said = tree.get(section, {}).get(key)
                where = f'[{section}] {key}'
                if isinstance(value, list) and value and isinstance(value[0], dict):
                    counts['unsaid'] += 1
                    lines.append(f'    {where:34} {len(value)} table{"s" if len(value) != 1 else ""}, not looked for in the tree')
                elif said is None:
                    counts['unsaid'] += 1
                    lines.append(f'    {where:34} {key_value(key, value):28} not in the tree')
                elif said == value:
                    counts['same'] += 1
                    lines.append(f'    {where:34} {key_value(key, value):28} as in the tree')
                else:
                    counts['differ'] += 1
                    lines.append(f'    {where:34} {key_value(key, value):28} THE TREE SAYS {key_value(key, said)}')
        # what the tree has and the file does not: a section to add, or a key
        for section, values in tree.items():
            if section not in schema:
                continue
            missing = [key for key in values if key in schema[section] and key not in mine.get(section, {})]
            if missing:
                lines.append(f'    the tree also has, of [{section}]: ' +
                             ', '.join(f'{key} = {key_value(key, values[key])}' for key in missing))
        return [f'  {title}'] + (lines or ['    nothing a device tree says']) + ['']

    out += side(f'pexpert/boards/{name}/soc.dtsi', soc, tree_soc, SOC_SCHEMA, lambda key, value: dts_value(key, value, soc_number))
    out += side(f'{name}/board.dts', board, tree_board, BOARD_SCHEMA,
                lambda key, value: f'<{value:#05x}>' if key in ('pon', 'volume_up', 'flash', 'alarm', 'peripheral') else dts_value(key, value))
    out.append(f'{counts["same"]} values as in the tree, {counts["differ"]} differ, {counts["unsaid"]} the tree does not say' +
               (' (clock offsets, the I/O window, firmware names and what was measured on the phone are never in one)'
                if counts['unsaid'] else ''))
    return as_written('\n'.join(out)) + '\n', counts['differ']

# what the firmware/NAME/uefi/ of step 2 holds: the port's build, which mkboot.py, tools/bench and tools/image.py pack
UEFI_FILES = ('SILICIUM_UEFI.fd', 'BootShim.bin', 'device-tree.dtb')
# a line of pexpert/boards/_template/README.md that a README somebody has written no longer has (tools/device.py's too)
README_FORM = 'One sentence: how far it boots'
TO_FILL_IN = re.compile(r'^\s*//\s*([\w-]+) = .*?//\s*TO FILL IN( for [\w ]+\{ \})?:?\s*(.*)$')


def misplaced(name):
    """What lies where NAME's package was looked for when it is no package there, in words; '' when nothing does."""
    for directory in [DEVICES] + MORE_DEVICES + environment_devices():
        place = Path(directory) / name
        if not place.is_dir():
            continue
        if (place / 'board.toml').exists():
            return f'; {shown(place)} has a board.toml of before: tools/boards.py convert {shown(place / "board.toml")}'
        deeper = sorted(place.glob('*/board.dts'))
        if deeper:
            return f'; {shown(deeper[0])} is one directory too deep: a package is {shown(place)}/board.dts'
        return f'; {shown(place)} is there, without a board.dts'
    return ''


def one_board(name):
    """Every package loaded, for what is said of one: (socs, boards, what is wrong with NAME's package). A board that is
    not there is a SystemExit that says what is near."""
    problems = Problems()
    socs, found = load(problems)
    mine = [problem for problem in problems if f'/{name}/' in problem]
    if name not in found and not mine:
        raise SystemExit(f'no board "{name}"{perhaps(name, found)} (tools/boards.py list){misplaced(name)}')
    return socs, found, mine


def usable(name=None, prog='boards.py'):
    """The packages a tool that works on one phone may take: (socs, boards) as load() gives them, without the packages
    whose files are not right, each left out with a note on stderr, so that one package's slip does not stop a tool
    working on another. NAME, the phone the tool was asked for: its own problems are a SystemExit. What concerns no
    one package (two boards with one fb-base, say) is a note too. The builds keep to load(): a table is all or nothing."""
    problems, together = Problems(), Problems()
    socs, found = load(problems)
    between(found, together)
    names = sorted({path.parent.name for path in board_files()} | set(found))
    mine = {other: [p for p in problems if f'/{other}/' in p and p not in together] for other in names}
    if name is not None and mine.get(name):
        raise SystemExit(f'{prog}: {name}: its files are not right yet (tools/boards.py check):\n' + '\n'.join(mine[name]))
    for other in names:
        if mine[other]:
            print(f'{prog}: note: {other} is left out, its files are not right yet ({len(mine[other])} problem{"s" if len(mine[other]) > 1 else ""}, '
                  f'tools/boards.py check): {mine[other][0]}', file=sys.stderr)
            socs.pop(other, None)
            found.pop(other, None)
    together = Problems()
    between(found, together)       # (of those that are left: one left out may have been the other half)
    for problem in together:
        print(f'{prog}: note: {problem}', file=sys.stderr)
    return socs, found


def left_to_fill_in(path):
    """The values a file still has to be given: [(line, key, what the template says of it, the section's name
    when the value is asked for by that section only)], from the TO FILL IN that tools/boards.py new left. Those of a
    section that is commented out as a whole wait for the feature that needs it, and are not counted."""
    found, waiting = [], 0
    for number, line in enumerate(path.read_text().splitlines() if path.exists() else [], 1):
        text = line.strip()
        if re.fullmatch(r'//\s*[\w-]+ \{', text):
            waiting += 1
        elif waiting and re.fullmatch(r'//\s*\};', text):
            waiting -= 1
        elif not waiting:
            said = TO_FILL_IN.match(line)
            if said:
                found.append((number, said[1], said[3].strip(), (said[2] or '').replace(' for ', '').strip()))
    return found


def template_words_left(path):
    """The template's words that a file still has where its own belong: [(line, what)]. CODENAME, the template's word
    for the chip's code name, and in a SoC file a value's comment that names the template's example node
    (clock-controller@100000) beside another address. tools/boards.py new puts the tree's in their place."""
    examples = template_read(soc_template())[2] if path.name == 'soc.dtsi' else {}
    found, section = [], ''
    for number, line in enumerate(path.read_text().splitlines() if path.exists() else [], 1):
        text = line.strip()
        header = re.fullmatch(r'(?://\s*)?([\w-]+) \{', text)
        if header:
            section = boardfile.key_of(header[1])
        if 'CODENAME' in line:
            found.append((number, 'CODENAME is the template\'s word for the chip\'s code name (the X of its GCC\'s '
                                  'compatible, qcom,X-gcc; Linux\'s gcc-X.c)'))
        value = re.match(r'([\w-]+) = <(0x[0-9a-fA-F]+)>;\s*//(.*)', text)
        example = examples.get((section, boardfile.key_of(value[1]))) if value else None
        if example is not None and int(value[2], 16) != example and re.search(rf'@{example:x}\b', value[3]):
            found.append((number, f'the comment names the template\'s node, @{example:x}: this one is at '
                                  f'@{int(value[2], 16):x}'))
    return found


def listable(feature, board, soc):
    """Whether tools/boards.py status would say the feature can be listed: what it needs is there, and it is no one
    part's driver nor the emulator's."""
    return feature not in board.get('features', []) and feature != 'virtio' and not feature_needs(feature, board, soc) and \
        feature.split('-')[0] not in PART_DRIVERS and \
        (feature != 'battery-uefi' or bool(board.get('loader', {}).get('uefi_charger')))


def doctor_text(name, board, soc, mine, directory):
    """A package as a porter going through doc/porting/porting.md wants it: step by step, what is there and what is
    left. Returns (the text, how many things are left before the first boot)."""
    out, left = [], [0]

    def step(title):
        out.extend(['', title])

    def ok(text):
        out.append(f'  ok     {text}')

    def todo(text, before_boot=True):
        out.append(f'  to do  {text}')
        left[0] += before_boot

    def note(text):
        out.append(f'  -      {text}')

    rel = shown(directory)
    out.append(f'{name}: ' + (f'{board["description"]} ({board["soc"]}), ' if board else '') + f'{rel}/')
    step('Step 1. The board and SoC files')
    for problem in mine:
        todo(problem.replace(f'{rel}/', ''))
    if not board:
        out += ['', f'{name}: the board file is not read, so nothing more is said: tools/boards.py check, then this again', '']
        return as_written('\n'.join(out)), left[0]
    if not mine:
        ok('board.dts and soc.dtsi pass tools/boards.py check')
    for file in ('soc.dtsi', 'board.dts'):
        for number, key, what, only_for in left_to_fill_in(directory / file):
            if only_for:
                continue                                    # (asked for by a later step, which says so)
            todo(f'{file}, line {number}: {key} is left to fill in' + (f' ({what})' if what else ''), before_boot=False)
    for file in ('soc.dtsi', 'board.dts'):
        for number, what in template_words_left(directory / file):
            todo(f'{file}, line {number}: {what}', before_boot=False)
    if board.get('description') == name:
        todo(f'description = "{name}": the package\'s name; "Maker Model" is what logs, lists and the README show',
             before_boot=False)
    readme = directory / 'README.md'
    if not readme.exists():
        todo('no README.md: pexpert/boards/_template/README.md is its form (what works, and how that was seen)',
             before_boot=False)
    elif README_FORM in readme.read_text():
        note('README.md is the template\'s form still: say in it what works once something does')

    step('Step 2. The UEFI')
    uefi = board.get('uefi')
    if uefi:
        ok(f'uefi {{ }}: fd-base {uefi["fd_base"]:#x}, fd-size {uefi["fd_size"]:#x}')
    else:
        todo('no uefi { } section: fd-base and fd-size of the phone\'s Mu-Silicium port (tools/bench, mkboot.py and '
             'tools/image.py pack the boot image with them)')
    built = ROOT / 'firmware' / name / 'uefi'
    missing = [file for file in UEFI_FILES if not (built / file).exists()]
    if missing:
        todo(f'{shown(built)}/ has not {", ".join(missing)}: the port\'s build (firmware/README.md says where '
             'Mu-Silicium leaves each)')
    else:
        ok(f'{shown(built)}/ has the port\'s build')

    step('Step 3. The loader')
    loader, platform = board.get('loader'), soc.get('platform')
    if loader and 'fb_base' in loader:
        ok(f'loader {{ }}: fb-base {loader["fb_base"]:#x}; the loader knows the phone by it and passes darwin-board = "{name}"')
    elif loader is not None:
        todo('loader { } has no fb-base: the loader tells phones apart by it (only the emulator goes without)')
    else:
        todo('no loader { } section: fb-base is the address the loader prints at its start, "display W x H at ADDRESS" '
             f'(BENCH_BOARD={name} tools/bench log)')
    if platform is None:
        todo('no platform { } in soc.dtsi: the interrupt controller, the cores and PSCI (tools/boards.py new --dts reads '
             'them from the device tree; pexpert/boards/_template/soc.dtsi has each key)')
    elif 'io_base' not in platform or 'io_size' not in platform:
        todo('io-base and io-size in platform { } of soc.dtsi: one window over the SoC\'s peripherals, not starting at 0; '
             'no device tree has it (the 7-series ports use 0x00400000 and 0x3fc00000)')
    else:
        ok(f'platform {{ }}: {platform.get("cores", "?")} cores, io-base {platform["io_base"]:#x}')

    step('Step 4. The first boot')
    listed = board.get('features', [])
    if not listed:
        ok('no feature listed: the first boot touches nothing of the phone (BENCH_DEFCONFIG=phone_first tools/bench run)')
    else:
        ok(f'{len(listed)} feature{"s" if len(listed) != 1 else ""} listed: {", ".join(listed)}')
    if isinstance(platform, dict) and isinstance(platform.get('cores'), int) and platform['cores'] > 1:
        note(f'start with one core (cpus=1), then all {platform["cores"]}; a hang at the second is psci or core-shift '
             'in soc.dtsi')
    boot = board.get('boot')
    if boot:
        ok(f'boot {{ }}: tools/bench starts nothing on a phone whose fastboot is not "{boot["fastboot_product"]}"')
    else:
        note('no boot { } section, which is optional: fastboot-product in it makes tools/bench refuse another phone, '
             'cpus and bootargs are a plain run\'s')

    step('Step 5. One piece at a time')
    ready = [feature for _, feature in feature_bits() if listable(feature, board, soc)]
    if ready:
        note('can be listed next: ' + ', '.join(f'{feature} ({FEATURE_BOOTARGS[feature]})' if feature in FEATURE_BOOTARGS
                                                 else feature for feature in ready))
    else:
        note('nothing more can be listed with what the files have now')
    note(f'tools/boards.py status {name} has every feature and what each still needs')
    out.append('')
    out.append(f'{name}: ' + (f'{left[0]} thing{"s" if left[0] != 1 else ""} to do before the first boot'
                              if left[0] else 'nothing left to do before the first boot') +
               ' (doc/porting/porting.md)')
    return as_written('\n'.join(out)) + '\n', left[0]


def main(arguments=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--devices', action='append', default=[], type=Path, metavar='DIR',
                        help='a directory of device packages (DIR/NAME/board.dts) to take as well as pexpert/boards/')
    commands = parser.add_subparsers(dest='command', required=True)
    tree = 'the phone\'s Android device tree as source: dtc -I dtb -O dts fdt.dtb > phone.dts (doc/porting/porting.md)'
    which_panel = 'the panel\'s node, when the tree has several (msm_drm.dsi_display0= in Android\'s /proc/cmdline names it)'
    commands.add_parser('list', help='the boards, one a line')
    commands.add_parser('show', help='one board with its SoC\'s values').add_argument('board', metavar='BOARD')
    commands.add_parser('status', help='what a board has on, and what it can turn on next').add_argument('board', metavar='BOARD')
    commands.add_parser('doctor', help='a new package, step by step: what is there and what is left').add_argument(
        'board', metavar='BOARD')
    commands.add_parser('check', help='validate every board and SoC file')
    commands.add_parser('features', help='doc/features.md: what each feature needs written down')
    commands.add_parser('gen', help='write the tables the code is built with').add_argument(
        '--out', type=Path, default=OUT, metavar='DIR', help='where (build/boards)')
    data_cmd = commands.add_parser('data', help='write one board as darwin-board 1 payload data')
    data_cmd.add_argument('board', metavar='BOARD')
    data_cmd.add_argument('--out', type=Path, metavar='FILE', help='write to FILE instead of stdout')
    compare = commands.add_parser('compare', help='a board and its SoC file against a device tree')
    compare.add_argument('board', metavar='BOARD')
    compare.add_argument('--dts', type=Path, required=True, metavar='FILE', help=tree)
    compare.add_argument('--panel', metavar='NODE', help=which_panel)
    new = commands.add_parser('new', help='start a board file and its SoC file')
    new.add_argument('name', metavar='NAME', help='the package\'s name, lower-case letters, digits and dashes: the phone\'s '
                     'codename (pexpert/boards/NAME/, and what the loader tells the kernel)')
    new.add_argument('--soc', required=True, help='the chip\'s name, in lower case (sm7325): soc.dtsi is copied from a '
                     'package here that has it, else started new')
    new.add_argument('--dts', type=Path, metavar='FILE', help=tree + '; without it the files are started empty')
    new.add_argument('--panel', metavar='NODE', help=which_panel)
    new.add_argument('--description', metavar='TEXT', help='"Maker Model", for people: logs, lists, the README')
    commands.add_parser('convert', help='a board.toml of before as board.dts').add_argument(
        'files', nargs='+', type=Path, metavar='FILE.toml')
    options = parser.parse_args(arguments)
    for directory in options.devices:
        if not directory.is_dir():
            raise SystemExit(f'--devices {directory}: no such directory (it names a directory of packages, DIR/NAME/board.dts)')
    for directory in options.devices + environment_devices():
        if (directory / 'board.dts').exists():
            # (a phone's own repository has its package at its top: tools/device.py takes it so, boards.py does not)
            print(f'note: {directory} is one package, board.dts at its top; --devices and DARWIN_DEVICES name the directory '
                  f'that holds packages (DIR/NAME/board.dts). tools/device.py add --from {directory} brings it in',
                  file=sys.stderr)
    MORE_DEVICES.extend(options.devices)

    if options.command == 'new':
        new_board(options.name, options.soc, options.dts, options.panel, options.description)
        return 0
    if options.command == 'convert':
        for path in options.files:
            out = path.with_suffix('.dts' if path.name == 'board.toml' else '.dtsi')
            if out.exists():
                raise SystemExit(f'{out} is there already')
            out.write_text(boardfile.from_toml(path.read_text()))
            print(f'wrote {out}: check it (tools/boards.py check), then remove {path.name}')
        return 0
    if options.command == 'features':
        print(features_text(), end='')
        return 0
    if options.command == 'check':
        problems = Problems()
        socs, boards = load(problems)
        for problem in problems:
            print(problem, file=sys.stderr)
        if not problems:
            print(f'{len(boards)} boards, {len({board["soc"] for board in boards.values()})} SoCs: ok')
        return 1 if problems else 0
    if options.command == 'doctor':
        socs, boards, mine = one_board(options.board)
        found = next(path.parent for path in board_files() if path.parent.name == options.board)
        text, left = doctor_text(options.board, boards.get(options.board), socs.get(options.board, {}), mine, found)
        print(text, end='')
        return 1 if mine else 0
    if options.command in ('compare', 'show'):
        # (one phone's, as status: and a package that is not right yet is compared and shown all the same, its problems
        # said first, for comparing is how a porter finds what is wrong)
        socs, boards, mine = one_board(options.board)
        if options.board not in boards:
            raise SystemExit('\n'.join(mine))
        for problem in mine:
            print(f'note: {problem}', file=sys.stderr)
        if mine:
            print(f'note: {options.board}: its files are not right yet (tools/boards.py check); taken as they are',
                  file=sys.stderr)
    if options.command == 'status':
        # (one phone's: what is wrong with another package here is that package's, and `check` says it)
        socs, boards, mine = one_board(options.board)
        if mine:
            raise SystemExit('\n'.join(mine) + f'\n{options.board}: its files are not right yet: status says what a board '
                             'that passes tools/boards.py check can turn on')
        print(status_text(options.board, boards[options.board], socs[options.board]), end='')
        return 0
    if options.command in ('list', 'gen', 'data'):
        socs, boards = load()
    if options.command == 'data':
        if options.board not in boards:
            raise SystemExit(f'no board "{options.board}" (tools/boards.py list)')
        text = board_data_text(options.board, boards[options.board], socs[options.board])
        if options.out:
            options.out.write_text(text)
        else:
            print(text, end='')
        return 0
    if options.command == 'list':
        for name, board in sorted(boards.items()):
            print(f'{name:12} {board["soc"]:10} {board["description"]}')
    elif options.command == 'compare':
        board = boards[options.board]
        tree_soc, tree_board, notes = tree_to_compare(tree_source(options.dts), options.panel)
        text, differ = compare_text(options.board, board, socs[options.board], tree_soc, tree_board, options.dts.name)
        print(text, end='')
        for note in notes:
            print(as_written(f'note: {note}'))
        return 1 if differ else 0
    elif options.command == 'show':
        board = boards[options.board]
        for title, data in ((f'pexpert/boards/{options.board}/board.dts', board), (f'pexpert/boards/{options.board}/soc.dtsi', socs[options.board])):
            print(f'// {title}')
            print(show_text(data), end='')
    elif options.command == 'gen':
        written = write_generated(options.out, socs, boards)
        names = ', '.join(sorted(boards))
        print(f'{shown(options.out)}: {len(boards)} boards ({names}); ' +
              (f'wrote {", ".join(written)}' if written else 'nothing changed'))
    return 0


if __name__ == '__main__':
    sys.exit(main())
