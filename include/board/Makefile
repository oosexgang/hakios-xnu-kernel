export MakeInc_cmd=${SRCROOT}/makedefs/MakeInc.cmd
export MakeInc_def=${SRCROOT}/makedefs/MakeInc.def
export MakeInc_rule=${SRCROOT}/makedefs/MakeInc.rule
export MakeInc_dir=${SRCROOT}/makedefs/MakeInc.dir

include $(MakeInc_cmd)
include $(MakeInc_def)

# The headers of the board's drivers that another part of the kernel includes as well, as <sys/board/NAME.h>: iokit/Kernel has the
# programs' side of these. Nothing is installed: they are the kernel's own.
EXPORT_MI_LIST = \
	battery.h \
	drivers.h \
	gpu.h \
	loader.h

EXPORT_MI_DIR = sys/board

include $(MakeInc_rule)
include $(MakeInc_dir)
