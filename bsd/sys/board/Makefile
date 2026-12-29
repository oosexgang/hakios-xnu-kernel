export MakeInc_cmd=${SRCROOT}/makedefs/MakeInc.cmd
export MakeInc_def=${SRCROOT}/makedefs/MakeInc.def
export MakeInc_rule=${SRCROOT}/makedefs/MakeInc.rule
export MakeInc_dir=${SRCROOT}/makedefs/MakeInc.dir

include $(MakeInc_cmd)
include $(MakeInc_def)

# The headers of the board's drivers that another part of the kernel includes as well, as <sys/board/NAME.h>: iokit/Kernel has the
# programs' side of these, osfmk the processors'. Nothing is installed: they are the kernel's own. (What osfmk includes may not include
# <sys/types.h>: Mach has a dev_t and a clock_t of its own.)
EXPINC_SUBDIRS = uapi

EXPORT_MI_LIST = \
	battery.h \
	cpu.h \
	display.h \
	drivers.h \
	gpu.h \
	hid.h \
	irq.h \
	loader.h \
	services.h \
	storage.h \
	trace.h \
	vm.h

EXPORT_MI_DIR = sys/board

include $(MakeInc_rule)
include $(MakeInc_dir)
