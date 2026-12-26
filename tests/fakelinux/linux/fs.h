/* As much of Linux's <linux/fs.h> as dsuput asks for, for the build machine; the test answers the ioctls (dsuput_test.c) */
#ifndef FAKE_LINUX_FS_H
#define FAKE_LINUX_FS_H

#include <sys/ioctl.h>

#define FS_IOC_GETFLAGS         _IOR('f', 1, long)
#define FS_NOCOW_FL             0x00800000
#define BLKSSZGET               _IO(0x12, 104)
#define BLKIOMIN                _IO(0x12, 120)
#define BLKALIGNOFF             _IO(0x12, 122)
#define BLKGETSIZE64            _IOR(0x12, 114, unsigned long)

#endif
