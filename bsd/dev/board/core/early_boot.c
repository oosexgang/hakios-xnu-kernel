/*
 * In-kernel early Darwin bootstrap so Apple's stock /sbin/launchd runs directly as PID 1.
 *
 * Replaces userspace stage0/init hacks: right after devfs and platform drivers come up (before
 * PID 1 spawns), this configures desiredvnodes, initializes the wall clock floor, optionally pivots
 * root onto an APFS block device, mounts Cryptexes, the port's own volume (/darwin) and a persistent RW
 * /private/var volume, fills a new /private/var from its template (var_template.c), and feeds
 * /etc/darwin-inject.conf into XNU's exec_inject before /sbin/launchd starts.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/mount_internal.h>
#include <sys/namei.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <sys/board/drivers.h>
#include <sys/board/var_template.h>

#define DARWIN_VOLUME           "/darwin"
#define TEMPLATE_MAX            (64 * 1024)     /* bytes of a template: a line for each entry */
#define COPY_CHUNK              (64 * 1024)
#define CONSOLE_MODE            0666

extern int desiredvnodes;
void darwin_set_exec_inject(const char *conf);

static struct {
	bool     ran;
	uint32_t enabled;
	int      vnodes;
	uint32_t clock_epoch;
	bool     root_ok;
	bool     root_rw;
	bool     cryptex_os_ok;
	bool     cryptex_app_ok;
	bool     darwin_ok;
	bool     var_ok;
	uint32_t var_made;
	uint32_t var_failed;
	size_t   inject_bytes;
	char     root_dev[64];
	char     var_dev[64];
	char     inject_path[128];
} eb_diag;

SYSCTL_DECL(_kern_darwin);

static int
eb_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char buf[512];
	int n;

	n = snprintf(buf, sizeof(buf),
	    "ran=%d enabled=%u vnodes=%d epoch=%u root=%s(%s) cryptex_os=%d cryptex_app=%d darwin=%d var=%s(%d) made=%u failed=%u inject=%s(%zu)",
	    eb_diag.ran ? 1 : 0, eb_diag.enabled, eb_diag.vnodes, eb_diag.clock_epoch,
	    eb_diag.root_ok ? eb_diag.root_dev : "ramdisk", eb_diag.root_rw ? "rw" : "ro",
	    eb_diag.cryptex_os_ok ? 1 : 0, eb_diag.cryptex_app_ok ? 1 : 0,
	    eb_diag.darwin_ok ? 1 : 0, eb_diag.var_ok ? eb_diag.var_dev : "none", eb_diag.var_ok ? 1 : 0,
	    eb_diag.var_made, eb_diag.var_failed,
	    eb_diag.inject_path[0] ? eb_diag.inject_path : "none", eb_diag.inject_bytes);
	if (n < 0) {
		return EINVAL;
	}
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}

SYSCTL_PROC(_kern_darwin, OID_AUTO, early_boot, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, eb_sysctl, "A",
    "in-kernel early boot state for stock /sbin/launchd");

/* Wait up to 3 s for /dev/NAME (stripping any ",c=N,v=M,rw" mount suffix) to appear in devfs. */
static bool
eb_wait_dev(const char *spec, char *devpath, size_t room)
{
	vfs_context_t ctx = vfs_context_kernel();
	char base[64];
	const char *comma;
	size_t n;

	if (spec == NULL || *spec == 0) {
		return false;
	}
	if (strncmp(spec, "/dev/", 5) == 0) {
		spec += 5;
	}
	comma = strchr(spec, ',');
	n = comma != NULL ? (size_t)(comma - spec) : strlen(spec);
	if (n == 0 || n >= sizeof(base)) {
		return false;
	}
	memcpy(base, spec, n);
	base[n] = 0;
	if ((size_t)snprintf(devpath, room, "/dev/%s", base) >= room) {
		return false;
	}
	for (int tries = 0; tries < 150; tries++) {
		vnode_t vp = NULLVP;

		if (vnode_lookup(devpath, 0, &vp, ctx) == 0) {
			vnode_put(vp);
			snprintf(devpath, room, "/dev/%s", spec);
			return true;
		}
		delay_for_interval(20, NSEC_PER_MSEC);
	}
	return false;
}

static bool
eb_dir_exists(const char *path, bool must_be_unmounted)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	bool ok;

	if (vnode_lookup(path, 0, &vp, ctx) != 0) {
		return false;
	}
	ok = vnode_isdir(vp) && (!must_be_unmounted || vnode_mountedhere(vp) == NULL);
	vnode_put(vp);
	return ok;
}

static int
eb_mount_apfs(const char *mnt, const char *devspec, bool rw)
{
	vfs_context_t ctx = vfs_context_kernel();
	char devpath[128], arg[144];
	int flags = KERNEL_MOUNT_NOAUTH;
	int mntflags = rw ? MNT_LOCAL : (MNT_RDONLY | MNT_DONTBROWSE);

	if (!eb_wait_dev(devspec, devpath, sizeof(devpath))) {
		return ENOENT;
	}
	if (rw && strnstr(devpath, ",rw", sizeof(devpath)) == NULL) {
		snprintf(arg, sizeof(arg), "%s,rw", devpath);
	} else {
		strlcpy(arg, devpath, sizeof(arg));
	}
	return kernel_mount("apfs", NULLVP, NULLVP, mnt, arg, 0, mntflags, flags, ctx);
}

static void
eb_tune_vnodes(void)
{
	uint64_t want64 = max_mem / 65536ULL + 1024ULL;
	int want;

	if (want64 < 4096) {
		want = 4096;
	} else if (want64 > 65536) {
		want = 65536;
	} else {
		want = (int)want64;
	}
	if (want > desiredvnodes) {
		int old = desiredvnodes;

		desiredvnodes = want;
		resize_namecache(desiredvnodes);
		printf("early-boot: desiredvnodes %d -> %d (%llu MB RAM)\n", old, desiredvnodes,
		    (unsigned long long)(max_mem >> 20));
	}
}

static void
eb_init_clock(void)
{
	clock_sec_t sec = 0;
	clock_usec_t usec = 0;
	uint64_t epoch = 0;

	/* boot-arg epoch=SECONDS: set initial kernel calendar timestamp before launchd starts */
	if (PE_parse_boot_argn("epoch", &epoch, sizeof(epoch)) && epoch >= 1700000000ULL) {
		clock_set_calendar_microtime((clock_sec_t)epoch, 0);
		printf("early-boot: wall clock set to epoch=%llu\n", (unsigned long long)epoch);
		return;
	}
	clock_get_calendar_microtime(&sec, &usec);
	if (sec < 1767225600LL) {
		clock_set_calendar_microtime(1767225600, 0);
		printf("early-boot: wall clock raised from %ld to baseline 2026-01-01\n", (long)sec);
	}
}

static int
eb_set_owner(vnode_t vp, uint32_t mode, uint32_t uid, uint32_t gid)
{
	struct vnode_attr va;

	VATTR_INIT(&va);
	VATTR_SET(&va, va_mode, (mode_t)mode);
	VATTR_SET(&va, va_uid, (uid_t)uid);
	VATTR_SET(&va, va_gid, (gid_t)gid);
	return vnode_setattr(vp, &va, vfs_context_kernel());
}

/*
 * PATH looked up to be made there: 0 with ND's directory held and its ni_vp NULL, or what is there already. The caller
 * gives it all back with eb_create_done().
 */
static int
eb_create_lookup(const char *path, enum path_operation op, struct nameidata *nd)
{
	NDINIT(nd, CREATE, op, LOCKPARENT, UIO_SYSSPACE, CAST_USER_ADDR_T(path), vfs_context_kernel());
	if (op == OP_MKDIR) {
		nd->ni_cnd.cn_flags |= WILLBEDIR;
	}
	return namei(nd);
}

static void
eb_create_done(struct nameidata *nd, vnode_t vp)
{
	vnode_t dvp = nd->ni_dvp;

	/* (nameidone() looks at ni_dvp: it goes first) */
	nameidone(nd);
	if (vp != NULLVP) {
		vnode_put(vp);
	}
	vnode_put(dvp);
}

static int
eb_make_directory(const char *path, uint32_t mode, uint32_t uid, uint32_t gid)
{
	struct nameidata nd;
	struct vnode_attr va;
	vnode_t vp;
	int error = eb_create_lookup(path, OP_MKDIR, &nd);

	if (error != 0) {
		return error;
	}
	vp = nd.ni_vp;
	if (vp == NULLVP) {
		VATTR_INIT(&va);
		VATTR_SET(&va, va_type, VDIR);
		VATTR_SET(&va, va_mode, (mode_t)mode);
		error = vn_create(nd.ni_dvp, &vp, &nd, &va, VN_CREATE_NOAUTH, 0, NULL, vfs_context_kernel());
	} else if (!vnode_isdir(vp)) {
		error = ENOTDIR;
	}
	if (error == 0) {
		error = eb_set_owner(vp, mode, uid, gid);
	}
	eb_create_done(&nd, vp);
	return error;
}

static int
eb_make_link(const char *target, const char *path)
{
	vfs_context_t ctx = vfs_context_kernel();
	struct nameidata nd;
	struct vnode_attr va;
	vnode_t vp;
	int error = eb_create_lookup(path, OP_SYMLINK, &nd);

	if (error != 0) {
		return error;
	}
	vp = nd.ni_vp;
	if (vp == NULLVP) {             /* (one that is there is what the system made of it since) */
		VATTR_INIT(&va);
		VATTR_SET(&va, va_type, VLNK);
		VATTR_SET(&va, va_mode, 0755);
		VATTR_SET(&va, va_uid, 0);
		VATTR_SET(&va, va_gid, 0);
		error = VNOP_SYMLINK(nd.ni_dvp, &vp, &nd.ni_cnd, &va, __DECONST(char *, target), ctx);
	}
	eb_create_done(&nd, vp);
	return error;
}

/* the bytes of FROM into TO, which is empty */
static int
eb_copy(vnode_t from, vnode_t to)
{
	vfs_context_t ctx = vfs_context_kernel();
	char *buf = kalloc_data(COPY_CHUNK, Z_WAITOK);
	off_t at = 0;
	int error = 0, left = 0;

	if (buf == NULL) {
		return ENOMEM;
	}
	for (;;) {
		int got;

		error = vn_rdwr(UIO_READ, from, buf, COPY_CHUNK, at, UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &left,
		    vfs_context_proc(ctx));
		got = COPY_CHUNK - left;
		if (error != 0 || got <= 0) {
			break;
		}
		error = vn_rdwr(UIO_WRITE, to, buf, got, at, UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &left,
		    vfs_context_proc(ctx));
		if (error == 0 && left != 0) {
			error = ENOSPC;
		}
		if (error != 0) {
			break;
		}
		at += got;
	}
	kfree_data(buf, COPY_CHUNK);
	return error;
}

/* SOURCE is a path in the port's own volume. A file that is there already stays: it is the system's by now. */
static int
eb_make_file(const char *path, const char *source, uint32_t mode, uint32_t uid, uint32_t gid)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t from = NULLVP, to = NULLVP;
	char full[MAXPATHLEN / 4];
	int error;

	if (vnode_lookup(path, 0, &to, ctx) == 0) {
		vnode_put(to);
		return 0;
	}
	if ((size_t)snprintf(full, sizeof(full), DARWIN_VOLUME "%s", source) >= sizeof(full)) {
		return ENAMETOOLONG;
	}
	error = vnode_open(full, FREAD, 0, 0, &from, ctx);
	if (error != 0) {
		return error;
	}
	error = vnode_open(path, O_CREAT | O_EXCL | FWRITE, (int)mode, 0, &to, ctx);
	if (error == 0) {
		int closed;

		error = eb_copy(from, to);
		if (error == 0) {
			error = eb_set_owner(to, mode, uid, gid);
		}
		closed = vnode_close(to, FWRITE, ctx);
		if (error == 0) {
			error = closed;
		}
	}
	vnode_close(from, FREAD, ctx);
	return error;
}

/* What a new data volume starts with, from the template in the port's own volume; what is there stays as it is. */
static void
eb_fill_var(void)
{
	static const char template[] = DARWIN_VOLUME "/etc/var.skel";
	static const struct var_maker maker = {
		.directory = eb_make_directory,
		.link = eb_make_link,
		.file = eb_make_file,
	};
	vfs_context_t ctx = vfs_context_kernel();
	struct var_made made;
	struct vnode_attr va;
	vnode_t vp = NULLVP;
	char *text = NULL;
	int left = 0;
	int size = 0;

	if (vnode_lookup(template, 0, &vp, ctx) != 0) {
		return;
	}
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	if (vnode_getattr(vp, &va, ctx) != 0 || va.va_data_size == 0 || va.va_data_size >= TEMPLATE_MAX) {
		printf("early-boot: %s: not a template of 1 to %d bytes\n", template, TEMPLATE_MAX - 1);
		goto out;
	}
	size = (int)va.va_data_size;
	text = kalloc_data((vm_size_t)size + 1, Z_WAITOK | Z_ZERO);
	if (text == NULL || vn_rdwr(UIO_READ, vp, text, size, 0, UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &left,
	    vfs_context_proc(ctx)) != 0 || left != 0) {
		printf("early-boot: %s: not read\n", template);
		goto out;
	}
	darwin_var_make(text, &maker, &made);
	eb_diag.var_made = made.directories + made.links + made.files;
	eb_diag.var_failed = made.failed;
	printf("early-boot: /private/var from its template: %u directories, %u links, %u files\n", made.directories,
	    made.links, made.files);
	if (made.failed != 0) {
		printf("early-boot: %u lines of the template failed, the first %s (%d)\n", made.failed, made.first, made.error);
	}
out:
	if (text != NULL) {
		kfree_data(text, (vm_size_t)size + 1);
	}
	vnode_put(vp);
}

/*
 * The port's own volume, read only on /darwin: its libraries, its firmware, the template of /private/var. There already when
 * the root was switched from it to a system on the phone's storage.
 */
static void
eb_mount_darwin(void)
{
	char dev[64];
	vnode_t vp = NULLVP;
	int error;

	/* boot-arg darwin_vol=DEV: the port's own APFS volume (md1), mounted on /darwin before launchd; the stock one is PID 1 */
	if (!eb_diag.darwin_ok && PE_parse_boot_arg_str("darwin_vol", dev, sizeof(dev)) && eb_dir_exists(DARWIN_VOLUME, true)) {
		error = eb_mount_apfs(DARWIN_VOLUME, dev, false);
		eb_diag.darwin_ok = error == 0;
		printf("early-boot: " DARWIN_VOLUME " (%s): %s (%d)\n", dev, error == 0 ? "mounted" : "failed", error);
	}
	if (!eb_diag.darwin_ok) {
		return;
	}

	/* a daemon that is not root's opens the console as its standard error too, where a job says so */
	if (vnode_lookup("/dev/console", 0, &vp, vfs_context_kernel()) == 0) {
		eb_set_owner(vp, CONSOLE_MODE, 0, 0);
		vnode_put(vp);
	}
}

/* Parse an inject.conf file into semicolon-separated rules for XNU's exec_inject_env(). */
static void
eb_load_inject_conf(void)
{
	vfs_context_t ctx = vfs_context_kernel();
	char custom[128];
	static const char *const defaults[] = {
		"/etc/darwin-inject.conf",
		"/etc/inject.conf",
		"/darwin/etc/inject.conf",
	};
	const char *chosen = NULL;
	vnode_t vp = NULLVP;
	struct vnode_attr va;
	char *raw = NULL, *flat = NULL;
	uint64_t sz;
	int left = 0, err;

	/* boot-arg inject_conf=PATH: override path of DYLD injection table loaded before PID 1 */
	if (PE_parse_boot_arg_str("inject_conf", custom, sizeof(custom))) {
		if (vnode_lookup(custom, 0, &vp, ctx) == 0) {
			chosen = custom;
		}
	}
	for (unsigned i = 0; vp == NULLVP && i < sizeof(defaults) / sizeof(defaults[0]); i++) {
		if (vnode_lookup(defaults[i], 0, &vp, ctx) == 0) {
			chosen = defaults[i];
		}
	}
	if (vp == NULLVP) {
		return;
	}
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	if (vnode_getattr(vp, &va, ctx) != 0 || va.va_data_size == 0 || va.va_data_size >= 4096) {
		if (va.va_data_size >= 4096) {
			printf("early-boot: %s too large (%llu >= 4096 bytes), skipped\n",
			    chosen, (unsigned long long)va.va_data_size);
		}
		vnode_put(vp);
		return;
	}
	sz = va.va_data_size;
	raw = kalloc_data((vm_size_t)(sz + 1), Z_WAITOK);
	flat = kalloc_data(4096, Z_WAITOK | Z_ZERO);
	if (raw == NULL || flat == NULL) {
		goto out;
	}
	err = vn_rdwr(UIO_READ, vp, (caddr_t)raw, (int)sz, 0, UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &left,
	    vfs_context_proc(ctx));
	if (err != 0 || left != 0) {
		goto out;
	}
	raw[sz] = 0;

	/* Collapse each non-comment line into "lib proc1 proc2; ...". */
	size_t out = 0, i = 0;
	while (i < (size_t)sz && out + 3 < 4096) {
		while (i < (size_t)sz && (raw[i] == ' ' || raw[i] == '\t' || raw[i] == '\r' || raw[i] == '\n')) {
			i++;
		}
		if (i >= (size_t)sz) {
			break;
		}
		if (raw[i] == '#') {
			while (i < (size_t)sz && raw[i] != '\n') {
				i++;
			}
			continue;
		}
		if (out > 0) {
			flat[out++] = ';';
			flat[out++] = ' ';
		}
		bool prev_space = true;
		while (i < (size_t)sz && raw[i] != '\n' && raw[i] != '\r' && raw[i] != '#' && out + 2 < 4096) {
			if (raw[i] == ' ' || raw[i] == '\t') {
				if (!prev_space) {
					flat[out++] = ' ';
					prev_space = true;
				}
			} else {
				flat[out++] = raw[i];
				prev_space = false;
			}
			i++;
		}
		if (raw[i] == '#') {
			while (i < (size_t)sz && raw[i] != '\n') {
				i++;
			}
		}
		while (out > 0 && flat[out - 1] == ' ') {
			out--;
		}
	}
	flat[out] = 0;
	if (i < (size_t)sz) {
		printf("early-boot: %s rules truncated at %zu bytes\n", chosen, out);
	}
	if (out > 0) {
		darwin_set_exec_inject(flat);
		eb_diag.inject_bytes = out;
		strlcpy(eb_diag.inject_path, chosen, sizeof(eb_diag.inject_path));
		printf("early-boot: loaded %zu bytes of exec_inject rules from %s\n", out, chosen);
	}
out:
	if (flat != NULL) {
		kfree_data(flat, 4096);
	}
	if (raw != NULL) {
		kfree_data(raw, (vm_size_t)(sz + 1));
	}
	vnode_put(vp);
}

void
darwin_early_boot(void)
{
	uint32_t enabled = 1, root_rw = 0;
	char root_dev[128], cryptex_os[128], cryptex_app[128], var_dev[128];

	/* boot-arg early_boot=0: skip in-kernel root/var/cryptex/vnode/inject early setup */
	PE_parse_boot_argn("early_boot", &enabled, sizeof(enabled));
	eb_diag.ran = true;
	eb_diag.enabled = enabled;
	if (enabled == 0) {
		return;
	}
	eb_tune_vnodes();
	eb_diag.vnodes = desiredvnodes;
	eb_init_clock();
	{
		clock_sec_t secs = 0;
		clock_usec_t usecs = 0;

		clock_get_calendar_microtime(&secs, &usecs);
		eb_diag.clock_epoch = (uint32_t)secs;
	}

	PE_parse_boot_argn("root_rw", &root_rw, sizeof(root_rw));
	/* boot-arg root_apfs=DEV: wait for /dev/DEV and switch root onto that APFS volume before launchd */
	if (PE_parse_boot_arg_str("root_apfs", root_dev, sizeof(root_dev)) && eb_dir_exists("/mnt", true)) {
		int err = eb_mount_apfs("/mnt", root_dev, root_rw != 0);

		if (err != 0 && root_rw != 0) {
			err = eb_mount_apfs("/mnt", root_dev, false);
			if (err == 0) {
				root_rw = 0;
			}
		}
		if (err == 0) {
			/* (the RAM disk that was the root is the port's own volume: it goes on being there, where the system
			 * has a place for it) */
			const bool ours = eb_dir_exists("/mnt" DARWIN_VOLUME, false);
			const char *outgoing = ours ? &DARWIN_VOLUME[1] :
			    eb_dir_exists("/mnt/private/preboot", false) ? "private/preboot" : NULL;

			if (outgoing != NULL) {
				err = vfs_switch_root("/mnt", outgoing, 0);
				if (err == 0) {
					eb_diag.root_ok = true;
					eb_diag.root_rw = (root_rw != 0);
					eb_diag.darwin_ok = ours;
					strlcpy(eb_diag.root_dev, root_dev, sizeof(eb_diag.root_dev));
					printf("early-boot: pivoted root onto /dev/%s (%s)\n", root_dev,
					    root_rw ? "rw" : "ro");
				} else {
					printf("early-boot: vfs_switch_root failed: %d\n", err);
				}
			}
		} else {
			printf("early-boot: mount root_apfs=%s on /mnt failed: %d\n", root_dev, err);
		}
	}

	/* boot-arg cryptex_os=DEV: APFS device[,c=N] mounted at /private/preboot/Cryptexes/OS */
	if (PE_parse_boot_arg_str("cryptex_os", cryptex_os, sizeof(cryptex_os)) &&
	    eb_dir_exists("/private/preboot/Cryptexes/OS", true)) {
		int err = eb_mount_apfs("/private/preboot/Cryptexes/OS", cryptex_os, false);

		eb_diag.cryptex_os_ok = (err == 0);
		printf("early-boot: Cryptexes/OS (%s): %s (%d)\n", cryptex_os, err == 0 ? "mounted" : "failed", err);
	}
	/* boot-arg cryptex_app=DEV: APFS device[,c=N] mounted at /private/preboot/Cryptexes/App */
	if (PE_parse_boot_arg_str("cryptex_app", cryptex_app, sizeof(cryptex_app)) &&
	    eb_dir_exists("/private/preboot/Cryptexes/App", true)) {
		int err = eb_mount_apfs("/private/preboot/Cryptexes/App", cryptex_app, false);

		eb_diag.cryptex_app_ok = (err == 0);
		printf("early-boot: Cryptexes/App (%s): %s (%d)\n", cryptex_app, err == 0 ? "mounted" : "failed", err);
	}

	eb_mount_darwin();

	/* boot-arg var_apfs=DEV: APFS device mounted RW on /private/var (defaults to ufs_darwin_var if present) */
	if (eb_dir_exists("/private/var", true)) {
		bool have_var = PE_parse_boot_arg_str("var_apfs", var_dev, sizeof(var_dev));

		if (have_var && strcmp(var_dev, "ramfs") == 0) {
			int err = kernel_mount("ramfs", NULLVP, NULLVP, "/private/var", NULL, 0, MNT_LOCAL, KERNEL_MOUNT_NOAUTH,
			    vfs_context_kernel());

			eb_diag.var_ok = (err == 0);
			strlcpy(eb_diag.var_dev, "ramfs", sizeof(eb_diag.var_dev));
			printf("early-boot: /private/var (ramfs): %s (%d)\n", err == 0 ? "mounted" : "failed", err);
		} else if (!have_var || (strcmp(var_dev, "none") != 0 && strcmp(var_dev, "0") != 0)) {
			const char *target_dev = have_var ? var_dev : "ufs_darwin_var";
			vnode_t dv = NULLVP;

			if (have_var || vnode_lookup("/dev/ufs_darwin_var", 0, &dv, vfs_context_kernel()) == 0) {
				if (dv != NULLVP) {
					vnode_put(dv);
				}
				int err = eb_mount_apfs("/private/var", target_dev, true);

				eb_diag.var_ok = (err == 0);
				strlcpy(eb_diag.var_dev, target_dev, sizeof(eb_diag.var_dev));
				printf("early-boot: /private/var (/dev/%s,rw): %s (%d)\n", target_dev,
				    err == 0 ? "mounted" : "failed", err);
			}
		}
		if (eb_diag.var_ok && eb_diag.darwin_ok) {
			eb_fill_var();
		}
	}

	eb_load_inject_conf();
}
