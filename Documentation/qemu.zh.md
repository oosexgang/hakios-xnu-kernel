# 在 QEMU 中运行内核

> 英文原文：[qemu.md](qemu.md)，译自提交 27d6b3c5。译文如与原文不一致，以原文为准。

QEMU 的 `virt` 机器可以在任何 Linux 计算机上运行本仓库的内核，启动方式与手机相同：一个真正的 UEFI 启动加载器，
加载器从 payload 中取出内核，交给它模拟器的板子（`arch/arm64/boot/dts/qemu-virt`），然后跳转过去。除了内核自己的
源码之外，不需要任何 Apple 的东西：内核可以用 LLVM 的工具链接（[building.zh.md](building.zh.md)），它运行的根文件
系统由本仓库的程序组成。

## 运行

```sh
sudo apt-get install qemu-system-arm qemu-efi-aarch64 clang-20 lld-20 llvm-20
make kernel-check                                   # the kernel, linked by LLVM's tools
tools/qemu-root.sh root.img                         # a root: /sbin/launchd and /dev, nothing of Apple's
tools/qemu-kernel.sh --ramdisk root.img --boot-args rd=md0 --until 'a shell on the console' \
    --type 'help\nps\n' --screen screen.png ../xnu-12377-hakios/BUILD/obj/mach.development.bcm2837
make qemu                                           # all of that, checked (workbench/qemu_boot_test.sh)
tools/qemu-kernel.sh --interactive --cpus 2 --ramdisk root.img --boot-args rd=md0 KERNEL   # its shell, by hand
```

`--interactive` 让当前终端成为机器的控制台，可以在上面输入（Ctrl-C 结束）；`--window` 在 QEMU 的窗口中显示它的
屏幕，窗口的键盘和指针就是机器的键盘和触控板。

`tools/qemu-kernel.sh` 可以保存串口的输出（`--log`），在出现某段文字时停止（`--until`），在控制台上输入
（`--type`，等 shell 的提示符回来后再输入一行），把屏幕截成 PNG（`--screen`），给 virtio 块设备挂一个磁盘镜像
（`--disk`），把 virtio 声音设备播放的内容写进 WAV 文件（`--audio`），把机器的一个 TCP 端口转发到本机
（`--forward H:G`），在一个套接字上打开 QEMU 的 QMP（`--qmp`，供 `tools/qemu/touch.py` 触摸屏幕和按按键），以及在
输入的同时在本机运行一个命令（`--then`）。对于没有带身份信息构建的加载器，`--identity DeviceTree.bin` 告诉 payload
Darwin 应当认为自己是哪一款 iPhone，与 `./bench` 在手机上的做法一样（`BENCH_IDENTITY`）；`--image FILE` 按原样启动
`tools/image.py` 生成的镜像。脚本开头列出了所有选项。

## 这台机器

| 什么 | 内核怎样拥有它 |
| --- | --- |
| 处理器 | `--cpus N`，通过 PSCI 启动：全部加入。 |
| 控制台 | PL011 串口；需要画面时还有屏幕（ramfb，`console_screen=1`）。 |
| 网络 | 一块 virtio 网卡（`en0`），接在 QEMU 自己的网络后面：10.0.2.15，网关 10.0.2.2。 |
| 键盘、触控板 | virtio 输入设备，由内核的输入路径接收。 |
| 声音 | 一个 virtio 声音设备（`--audio`）：`/dev/hakios-audio`，48 kHz，两个 16 位声道。 |
| 磁盘 | 根文件系统来自 payload 的内存盘（`/dev/md0`）；virtio 块设备上的第二个镜像（`/dev/rvblk0`）。 |

## 根文件系统和它的 shell

`tools/qemu-root.sh` 生成一个 APFS 镜像（`tools/apfs/mkapfs.py`），其中有 `/dev`、`/etc/motd`、`/mnt` 和
`/sbin/launchd`，后者就是 `tools/qemu-init/`：一个自己发起系统调用的静态程序。作为内核的第一个进程，它先说出内核
对自己的描述，然后逐行读取控制台。

下面按所测试的内核部分列出各个命令（每组对应 `tools/qemu-init/` 中的一个文件）。命令名保持原样，括号中是它用到的
系统调用或内核接口：

| 命令 | 它做什么，用到内核的什么 |
| --- | --- |
| **shell**（`main.c`） | |
| `help`、`echo WORDS...`、`clear` | 按组列出命令；把词语说回来；清空屏幕（VT100 的方式，内核的视频控制台支持）。 |
| `time COMMAND...` | 一个命令用了多长时钟时间，以及处理器在用户空间和内核中各用了多少时间（getrusage）。 |
| `bench [WHAT] [COUNT]` | 内核各项开销，以纳秒计，每项重复多次（`bench.c`）：一次系统调用（getpid）、读时钟（gettimeofday）、通过管道传一个字节、两个进程之间的一次切换（通过两条管道来回传一个字节）、发给自己端口的一条 Mach 消息、一次新页面的缺页、用内核清零页面所用的指令（dc zva）在用户空间清零一页（看缺页中有多少是清零）、一次 fork 及其 exit 和 wait。最后一行汇总全部数值，`bench: syscall=N time=N ...`，用于在同一台机器上比较两个内核。 |
| `as UID:GID COMMAND...` | 在一个已变为该用户和组的子进程中运行命令（setgroups、setgid、setuid）：内核允许非 root 用户做什么，不允许做什么（EACCES、EPERM）。 |
| `nice N COMMAND...` | 在一个该优先级的子进程中运行命令（setpriority、getpriority）：-20 最先运行，20 最后；只有 root 可以提高进程的优先级。 |
| `cd [DIR]`、`pwd` | 相对路径的起点（chdir），以及内核给出的它的路径（F_GETPATH，即 getcwd() 的做法）。 |
| **内核**（`kernel.c`） | |
| `about`、`sysctl NAME[=VALUE]...` | 内核的值，按内核给出的类型显示（sysctl 0.3 和 0.4）；带 `=VALUE` 时先设置（`kern.hostname` 只有平台二进制可以设置）。 |
| `sysctl -a [PREFIX]` | 内核拥有的每一个名字，逐个列出（sysctl 0.2 和 0.1），以及 PREFIX 之下每个名字的值。 |
| `vm` | 虚拟内存的页面（空闲、活跃、固定、在压缩器中）和缺页次数，与 `vm_stat` 的问法相同：通过发往 host 端口的 MIG 消息调用 host_statistics64。 |
| `random [KB]` | 内核的随机字节：两次 getentropy 的结果不同，且一次最多给 256 个字节；KB 千字节（默认 64）的 /dev/random 中每种字节值都出现，没有一种少于应有份额的一半或多于两倍。 |
| `dmesg [LINES]` | 内核最近的消息（proc_info 的消息缓冲区调用）。 |
| `uptime`、`date` | 启动以来的时间；内核从 QEMU 时钟得到的当前时间（UTC）。 |
| **文件**（`files.c`；文件的页面和内存：`memory.c`） | |
| `ls [PATH]`、`cat FILE` | 目录（不给 PATH 时为当前目录）和文件：getdirentries64、lstat64、read。 |
| `hash FILE...` | 读完每个文件或设备并计时，给出其 FNV-1a 哈希，供本机比较。 |
| `mount apfs DEVICE DIR`、`mount ramfs ramfs DIR` | 一个磁盘的 APFS 卷，只读；或者内核在内存中的文件系统，可写。 |
| `df` | 已挂载的文件系统（getfsstat，每个都实时查询）：挂载点、类型、来源、大小和剩余空间，以及哪些是只读的。 |
| `mkdir DIR...`、`write [-a] FILE WORDS...`、`rm PATH...` | 创建目录和文件（或者用 `-a` 追加：O_APPEND）以及删除（在可写的文件系统上：ramfs）。 |
| `xattr FILE [NAME VALUE]`、`xattr -d FILE NAME` | 列出文件的扩展属性及其值，设置一个，删除一个（ramfs 保存它们）。 |
| `umask [MODE]`、`chown UID:GID PATH...` | 新文件创建时去掉哪些权限，以及文件属于谁。 |
| `chflags FLAGS PATH...` | 文件的标志（chflags，十六进制；`stat` 会显示）：UF_IMMUTABLE（2）使它不能被写入、改名或删除，UF_APPEND（4）使它只能追加。 |
| `access PATH...` | 本进程能否读、写、运行每个文件（access()，按实际用户和组：用 `as` 看别人的情况）。 |
| `cp SOURCE TARGET` | 把文件的字节复制到一个权限相同的新文件中（程序也可以：带 set-user-ID 位时，它以其所有者身份运行）。 |
| `truncate FILE BYTES` | 截短或加长文件：加长的部分必须读出为零，而不是截短前文件里的内容。 |
| `touch FILE [SECONDS]` | 文件不存在时创建它，并设置它的时间（utimes），设为现在或给定的秒数；然后显示 lstat 给出的时间。 |
| `stat PATH...`、`ln [-s] TARGET NAME`、`mv OLD NEW`、`chmod MODE PATH...` | lstat 对文件的描述（类型和模式、链接数、inode、大小、所有者，以及符号链接指向哪里）；文件的另一个名字、指向它的符号链接、新名字、其他权限。 |
| `files [LIMIT]` | 降低进程的描述符上限（setrlimit），一直打开文件直到内核拒绝（EMFILE），然后全部恢复。 |
| `appends FILE COUNT` | 本进程和 fork 出的子进程同时各向文件追加 COUNT 条 1000 字节的记录（O_APPEND）：文件最终必须为 2000 * COUNT 字节，每条记录完整，没有互相覆盖。 |
| `fsize FILE BYTES` | 在一个文件大小不得超过 BYTES 的子进程中（RLIMIT_FSIZE，忽略 SIGXFSZ）：两倍大小的写入在限制处被截断，超出限制的写入被拒绝（EFBIG），截断到更大也被拒绝。 |
| `opens FILE` | 新建一个文件和指向它的符号链接，看 open 按 BSD 的规则怎样回答：对已存在的文件用 O_EXCL（EEXIST），对链接用 O_NOFOLLOW（ELOOP），对文件用 O_DIRECTORY（ENOTDIR），以写方式打开目录（EISDIR），以及通过链接打开文件。 |
| `dir-walk DIR COUNT` | 在新目录中创建 COUNT 个文件，每次 512 字节地读取它的条目（每个读一次），然后再读一遍，每读到一批就删除一批，就像清空目录的程序那样：没有遗漏，最后目录为空。 |
| `descriptors FILE` | 新建一个文件，看描述符按 BSD 的规则怎样处理它：lseek、pread 和 pwrite（不移动偏移）、dup 共享偏移、dup2、O_APPEND、unlink 之后直到关闭前仍可读写的文件，以及空的非阻塞管道返回的 EAGAIN。 |
| `vectors FILE` | 用一次 writev 由三段组成一个文件，再用一次 readv 读回到三段不同大小的缓冲区中：字节顺序不变。 |
| `fill FILE BYTES` | 写一个由生成的字节组成的文件（第 i 个字节为 i * 7 mod 251），每次写 16 KB，供 `hash` 与本机的结果核对。 |
| `mmap FILE` | 映射文件，由其文件系统调入页面，并与读取的结果核对。 |
| `mmap-write FILE` | 以共享方式映射文件，通过映射翻转每个字节，然后 msync：读文件必须得到翻转后的字节（文件系统的页面写出）。 |
| `mmap-private FILE` | 以私有方式映射文件，通过映射翻转每个字节：映射中是翻转后的字节（它自己的页面副本），而通过共享映射和 read() 看到的文件仍是原来的内容。 |
| `mmap-coherent FILE` | 以共享方式映射文件，通过映射读取每一页，然后用 pwrite 在一页内和跨两页写入：映射立即看到这些字节（ramfs 就地更新缓存的页面）；通过映射写入的内容，read() 也立即看到，中间不需要 msync。 |
| `memory MB` | 分配这么多自己的内存（匿名 mmap），在每一页写入并读回一个字；显示之前、持有期间和之后内核的空闲内存。 |
| **网络**（`net.c`） | |
| `ifconfig [NAME ADDRESS]` | 网络接口及其地址；给一个接口设置地址并启用。 |
| `ping ADDRESS` | 在数据报套接字上发送 ICMP echo，经由 virtio 网络驱动。 |
| `serve [COUNT]` | 在 80 端口上通过 HTTP 提供一个页面：内核的 TCP 从 listen 到 close。`GET /bytes/N` 得到边生成边发送的 N 个字节（第 i 个字节为 i * 7 mod 251），让 TCP 发送大量数据。 |
| `echo-udp PORT [COUNT]` | 把某个 UDP 端口收到的数据报发回给发送方（一个后台进程，配合 `udp 127.0.0.1 PORT` 走回环接口）。 |
| `get ADDRESS PORT [PATH]`、`udp ADDRESS PORT WORDS...` | 通过 HTTP 请求一个页面（TCP 的 connect，作为客户端）：页面大小、所用时间和 FNV-1a 哈希，页面较短时还显示页面本身；发送一个数据报并读取应答。10.0.2.2 就是本机。 |
| **进程**（`processes.c`；进程之间：`ipc.c`；线程：`threads.c`） | |
| `ps` | 进程列表（proc_info）。 |
| `id` | 本进程的用户和组，实际的和有效的（set-user-ID 程序的有效用户是其文件的所有者）。 |
| `run PROGRAM [ARGUMENTS]` | 启动一个独立的进程（posix_spawn）并等待它（wait4）：`run /sbin/launchd ps` 再次运行本程序，它不是 1 号进程，所以执行这一个命令后就结束。 |
| `spawn PROGRAM [ARGUMENTS]`、`kill PID [SIGNAL]`、`wait`、`sleep SECONDS` | 后台进程，向它发信号（`kill !`：最后启动的那个），以及它是怎样结束的；暂停一段时间。 |
| `fork [PROGRAM [ARGUMENTS]]` | 复制本进程：子进程写入自己内存中的一个值，父进程的副本必须看不到；或者给出程序时，子进程变为该程序（execve）。 |
| `crash null`、`illegal`、`breakpoint`、`readonly` | 在子进程中（`run /sbin/launchd crash null`）：错误地址、未定义指令、断点、写入设为只读（mprotect）的页面；shell 看到内核由此产生的信号。 |
| `mask` | 在子进程中（`run /sbin/launchd mask`：任何人都不能向第一个进程发信号）：屏蔽 SIGUSR1（sigprocmask），由它自己的子进程发送；信号处于挂起状态等待（sigpending），解除屏蔽后处理函数运行一次。 |
| `alarm [COUNT]` | 一个十分之一秒的定时器（setitimer），其 SIGALRM 由自己的处理函数接收，sigreturn 让线程回到原处。 |
| `unix-name PATH` | 一个绑定到文件系统中名字上的套接字（AF_UNIX；ramfs 为它保留一个节点）：fork 出的子进程按名字连接并写入，shell 读取。 |
| `shm [NAME]` | 与 fork 出的子进程按名字共享的内存（shm_open、ftruncate、mmap MAP_SHARED），子进程向其中写入；父进程看到写入的内容，然后删除这个名字（shm_unlink）。 |
| `fds N...` | 每个描述符在本进程中是否打开（fcntl F_GETFD）。 |
| `cloexec FILE` | 一些描述符标记了 FD_CLOEXEC（通过 O_CLOEXEC 和 F_DUPFD_CLOEXEC），一些没有（通过 dup2，它不保留标记）：用 posix_spawn 启动的程序拥有未标记的那些，没有标记了的那些，后者在程序启动时关闭。 |
| `pipe WORDS...` | 通过管道传递这些词：子进程把它们写进去（`/sbin/launchd >N echo ...`，它的描述符 N），shell 读出来。 |
| `unix FILE` | 打开 FILE，通过一对套接字把它的描述符连同一个词一起发送（sendmsg、SCM_RIGHTS），再通过收到的描述符读取文件。 |
| `threads [COUNT]` | 自己的线程（bsdthread_create）分担一些计数，与一个线程独自完成的时间对比：在两个处理器上，两个线程大约用一半时间。 |
| `locks [COUNT]` | 多个线程在一把锁下给同一个计数加一，锁的做法与 `os_unfair_lock` 相同：一个字，加上内核的 `ulock_wait` 和 `ulock_wake` 供需要等待的线程使用。计数一个也不丢。 |
| `mach [COUNT]` | 向自己的 Mach 端口发送消息并接收回来（`mach_msg2`），以及每条所用的时间。 |
| `fifo PATH` | 在 ramfs 中创建一个命名管道（mkfifo）：fork 出的子进程以写方式打开，shell 以读方式打开，双方的 open 都等待对方。 |
| `flock FILE` | 给文件加锁：子进程不等待的尝试被拒绝（EAGAIN）；释放之后，子进程可以拿到锁。 |
| `byte-locks FILE` | 以写方式锁住文件的第 0 到 9 字节（fcntl F_SETLK）：子进程对 5 到 14 的锁被拒绝，读锁也被拒绝，对 10 到 19 的锁成功；F_GETLK 指出挡路的是 shell；释放之后，子进程拿到它们。 |
| `watch FILE` | 新建一个文件，在写入、改变模式、建立链接、改名和删除它的同时，通过 kqueue（EVFILT_VNODE）监视它：每个操作给出什么（NOTE_WRITE 和 NOTE_EXTEND、NOTE_ATTRIB、NOTE_LINK、NOTE_RENAME、NOTE_DELETE）。 |
| `dgram [signal]` | 通过一对套接字（AF_UNIX、SOCK_DGRAM）传送数据报：5、300 和 1 字节的三个数据报读出时仍是这三个大小，先窥视（MSG_PEEK）的那个仍然在，比缓冲区长的那个被截断，shutdown 之后的发送被拒绝（EPIPE）；带 `signal` 时（在子进程中：`run`），SIGPIPE 结束进程。 |
| `pipe-size` | 不等待地一次一个字节填充管道，直到内核返回 EAGAIN：它能容纳多少；满了时 poll 认为它不可写，读出 512 字节（PIPE_BUF）之后就可写了。 |
| `poll` | 对管道使用 poll 和 select：为空时，各自等满 100 ms，什么也没有发现；有一个字节时，各自立即发现它可读。 |
| `kevent [COUNT]` | 通过 kqueue 的 50 ms 定时器，COUNT 次；然后看到一个管道变为可读。 |
| **IOKit**（`iokit.c`） | |
| `ioreg [DEPTH]` | IOKit 的注册表，从根开始的 IOService 平面：通过 MIG 消息查询（host_get_io_main、io_registry_get_root_entry、子节点的迭代器），与 IOKit.framework 的问法相同。 |
| `ioprop PATH KEY` | 注册表某个条目的属性（io_registry_entry_from_path、get_property_bytes）：`ioprop IOService:/ IOPlatformSerialNumber` 是加载器生成的序列号。 |
| `draw` | 像窗口服务器那样在屏幕上画一幅图：打开 IOCoreSurfaceRoot 和帧缓冲的 user client（io_service_open_extended），创建一个 surface 并映射它的内存（io_connect_method），在上面绘制，然后交换到屏幕上（SwapBegin、SwapEnd）。 |
| **设备**（`devices.c`） | |
| `input [COUNT]` | 触摸屏和按键报告的内容（`/dev/hakios-touch`），即内核的输入路径传出的内容。 |
| `tone HZ [SECONDS]` | 向声音设备写入一个正弦波，经由 virtio 声音驱动。 |

## 测量内核

shell 的 `bench` 给出这个内核的一次系统调用、读时钟、通过管道传一个字节、进程之间的一次切换、一条 Mach 消息、
一次缺页和一次 fork 的开销，以纳秒计。`tools/qemu-bench.sh` 自动完成这件事：它用 `tools/qemu-root.sh` 生成的根
文件系统把内核启动若干轮（`--rounds N`，默认 3 轮），输入 `bench`，保留每个数值的中位数；给出两个内核时，把它们
并排列出，并给出第二个相对第一个的变化百分比（越小越快）：

```sh
tools/qemu-bench.sh KERNEL                     # one kernel's costs
tools/qemu-bench.sh --rounds 5 OLD NEW         # a change measured: the same machine, the same root, both kernels
```

`--cpus N` 和 `--boot-args ARGS` 传给启动过程；`ROOT=FILE` 使用自己的根文件系统。在使用 Apple 处理器的 Mac 上，
它让 QEMU 直接在处理器上运行内核（HVF，`QEMU_ACCEL=hvf QEMU_CPU=host`），此时一次系统调用的开销与手机上大致相同。
在其他机器上使用 TCG（QEMU 的指令翻译）时，每个数值都是那个的许多倍，进程切换的开销则是 QEMU 自己的 TLB 的开销：
在那里只比较两个内核，绝不把数值与手机的比较。

## `make qemu` 检查什么

`workbench/qemu_boot_test.sh` 用两个处理器、带上机器的所有设备启动内核，在它的 shell 中输入命令，检查返回的内容：

- **启动。** 加载器跳转到内核；内核找到模拟器的板子，两个处理器都运行，第一个进程在内核自己启动后 20 秒内启动
  （在 QEMU 的模拟中大约 7 秒）。内核日志中没有任何时间戳的微秒部分超过一秒。
- **网络。** `en0` 接上且链路为 up，并取得地址；QEMU 的网关回应它的 ping；它的 TCP 向本机提供一个页面和 4 MB 数据，
  也向本机请求一个页面和 4 MB 数据，每个字节都核对（`workbench/qemu_host.py` 是本机一侧）；一个数据报得到回应；
  通过回环接口，它的一个进程向另一个进程提供一百万字节，每个都核对，并回发一个数据报。
- **设备。** virtio 块设备上的第二个磁盘被完整读取，也通过其 APFS 卷读取，用哈希核对；virtio 声音设备发出所要求
  频率的声音（`workbench/tone_in_wav.py`）；在 QEMU 键盘上按下的按键和在触控板上的触摸到达输入设备，触摸的位置
  与实际相符。
- **进程。** shell 启动的进程作为其子进程运行并被等待；fork 出的子进程的内存是它自己的，并且它可以变为另一个程序；
  信号可以结束后台进程，进程的错误以 SIGSEGV、SIGILL 和 SIGBUS 结束它；定时器的信号准时到达处理函数，被屏蔽的信号
  一直等到解除屏蔽；管道传递子进程写入的内容，按名字共享的内存也是如此；通过一对套接字发送的描述符读到的是它原来
  的文件，ramfs 中的套接字可以按名字找到；两个线程同时在两个处理器上运行，四个线程在一把锁下轮流执行而不丢失计数；
  Mach 消息经过一个端口原样返回；kqueue 的定时器准时，并能看到管道变为可读，poll 和 select 也是如此；ramfs 中的
  命名管道传递子进程写入的内容，对文件或其部分字节的锁在释放之前挡住其他进程；脚本通过其 `#!` 行指定的程序运行；
  非 root 用户能读自己的东西而不能读别人的，可以降低进程的优先级而不能提高；set-user-ID 程序以其文件所有者的身份
  运行，直到非 root 用户写入该文件；在设置了 sticky 位的目录中，文件只能由其所有者删除；非 root 用户不能向 root
  的进程发信号，父进程结束的进程归第一个进程所有；标记了 close-on-exec 的描述符在启动的程序中被关闭，且只有它们；
  数据报保持各自的大小，shutdown 之后的发送得到 EPIPE 或 SIGPIPE；管道能容纳 64 KB；不是程序的文件不会被运行。
- **文件和内存。** 根文件系统从内存盘挂载；在 ramfs 中写入、读回并删除文件；文件的第二个名字（硬链接）是同一个
  inode，改名后依然存在，指向它的符号链接可以穿过读取；文件可以从一个目录移到另一个目录，ramfs 拒绝 BSD 拒绝的
  操作（已存在的目录、非空的目录、指向目录的硬链接），并按 POSIX 的规则改名（同一文件的两个名字互相覆盖、目录覆盖
  文件或非空目录）；路径的失败方式与 BSD 相同（互相指向的符号链接、把文件当作目录、删除挂载点）；文件的标志使它
  不能被修改，或者只能追加；扩展属性可以设置、替换、列出和删除；相对路径从 shell 自己的目录开始；在掩码下创建的
  文件不带被屏蔽的权限，并可以交给另一个所有者；描述符的行为与 BSD 的相同；进程得到的描述符不超过其上限；截短后再
  加长的文件，在截断处之后读出为零，它的时间被设为给定的秒数；进程的文件受其上限限制（RLIMIT_FSIZE）；ramfs 满了
  之后拒绝更多写入，删除一个文件后空间回来；含有数百个文件的目录可以一次读一部分，并在读的同时清空；文件的变化
  通过 kqueue 被看到；文件不能移到另一个文件系统，挂载在某个目录上的文件系统的 .. 指向该目录的父目录；写入 ramfs
  的三兆字节原样读回，通过它的共享映射写入的字节也是如此，而私有映射的写入只属于它自己；映射期间写入的文件，通过
  映射立即可见，通过映射写入的内容立即可读；映射的文件与读取它得到的内容相同；自己的内存保存写入的内容，并全部
  归还，其中每一页都是 Mach 计数器能看到的一次缺页；内核记录进程的时间，睡眠时不计，新页面的填充计入内核时间；
  可以通过 sysctl 设置值；内核的随机字节像随机字节那样均匀；可以读取内核的消息；日期是今年的。
- **IOKit。** 它的注册表通过 MIG 消息应答，加载器生成的序列号就是它交给用户空间的序列号；在 surface 上画并交换到
  屏幕上的图，就是 QEMU 屏幕上显示的内容（`workbench/screen_shows_draw.py`）。
- 没有任何 panic。

## 内核自己的测试

`workbench/qemu_post_test.sh`（也是 `make qemu` 的一部分）用 `kernPOST=1` 启动：在第一个进程之前，内核运行 XNU
自己的测试（`osfmk/tests`：zone 分配器、`os_log`、控制台、线程调用、turnstile 和 gate、VM、arm64 平台的 PAN、
推测执行防护和系统调用参数转换……），大约三十个，一千多项检查，每项在串口上报告 PASS 或 FAIL。一项也不能失败。

## 四个处理器，以及一个

`workbench/qemu_smp_test.sh`（也是 `make qemu` 的一部分）用四个处理器启动：全部启动并运行，程序被告知有四个，
一个程序的四个线程并行运行，八个线程在一把锁下轮流执行而不丢失计数；进程之间和通过 ramfs 进行的操作，在进程
分布于四个处理器中任意一个的情况下也都试一遍：对文件字节的锁、命名管道、被屏蔽时挂起的信号、边读边清空的目录、
通过 kqueue 监视的文件、私有和共享映射的文件、数据报、文件大小上限。然后用一个处理器启动，此时没有任何东西发往
另一个处理器：线程和锁照样工作。

## 它不是什么

它不是 Darwin 的用户空间：launchd、dyld 以及其余部分属于 Apple，不在这里。借助 IPSW 和团队的工具，Darwin 16.5
那一代曾在 QEMU 中运行过；当前的 Darwin 26 和 27 镜像是为手机制作的（[darwin27-ubuntu.ru.md](darwin27-ubuntu.ru.md)）。
