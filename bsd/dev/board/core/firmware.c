/*
 * A file of firmware, whole, from wherever this phone has it (board/firmware.h).
 *
 * The root's: userland/build.sh puts the phone's fw-modem/, fw-audio/ and so on into /fw when it makes the system image. They are
 * compressed there, which the file system undoes.
 */
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/stat.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <kern/kalloc.h>
#include <libkern/libkern.h>
#include "firmware.h"
#include "log.h"

/* The file's vnode, with a reference for the caller to put back; NULLVP: there is none, or no root yet. */
static vnode_t
firmware_lookup(const char *root, const char *name, char *path, size_t room)
{
	vnode_t vnode = NULLVP;

	/* (a path that does not fit is no file: cut short it could be another one's) */
	if (root == NULL || rootvnode == NULLVP || (size_t)snprintf(path, room, "/%s/%s", root, name) >= room ||
	    vnode_lookup(path, 0, &vnode, vfs_context_kernel()) != 0) {
		return NULLVP;
	}
	return vnode;
}

/* How large it is; 0: that cannot be had. */
static uint64_t
firmware_vnode_size(vnode_t vnode)
{
	struct vnode_attr attributes;

	VATTR_INIT(&attributes);
	VATTR_WANTED(&attributes, va_data_size);
	return vnode_getattr(vnode, &attributes, vfs_context_kernel()) == 0 ? attributes.va_data_size : 0;
}

/* The file of the root, read into memory of the caller's. */
static bool
firmware_read_root(struct darwin_firmware *file, const char *root, const char *name, uint64_t most)
{
	const vfs_context_t context = vfs_context_kernel();
	char path[256];
	int left = 0, error;
	uint8_t *data;
	uint64_t size;
	const vnode_t vnode = firmware_lookup(root, name, path, sizeof(path));

	if (vnode == NULLVP) {
		return false;
	}
	size = firmware_vnode_size(vnode);
	/* (INT_MAX: vn_rdwr() takes no more at once) */
	if (size == 0 || size > MIN(most, (uint64_t)INT_MAX)) {
		vnode_put(vnode);
		darwin_say("firmware: %s: %llu bytes, where 1 to %llu are taken\n", path, size, most);
		return false;
	}
	data = kalloc_data((vm_size_t)size, Z_WAITOK);
	if (data == NULL) {
		vnode_put(vnode);
		darwin_say("firmware: %s: no memory for its %llu bytes\n", path, size);
		return false;
	}
	error = vn_rdwr(UIO_READ, vnode, (caddr_t)data, (int)size, 0, UIO_SYSSPACE, 0, vfs_context_ucred(context), &left,
	    vfs_context_proc(context));
	vnode_put(vnode);
	if (error != 0 || left != 0) {
		darwin_say("firmware: %s: read error %d, %d bytes left\n", path, error, left);
		kfree_data(data, (vm_size_t)size);
		return false;
	}
	*file = (struct darwin_firmware){ .data = data, .size = size, .ours = true };
	return true;
}

bool
darwin_firmware_read(struct darwin_firmware *file, const char *root, const char *name, uint64_t most)
{
	uint64_t size = 0;
	const uint8_t *const data = darwin_image_file("fw", name, &size, NULL);

	*file = (struct darwin_firmware){ 0 };
	if (data != NULL && size != 0 && size <= most) {
		*file = (struct darwin_firmware){ .data = data, .size = size };
		return true;
	}
	return firmware_read_root(file, root, name, most);
}

void
darwin_firmware_release(struct darwin_firmware *file)
{
	if (file->data != NULL && file->ours) {
		uint8_t *data = __DECONST(uint8_t *, file->data);

		kfree_data(data, (vm_size_t)file->size);
	}
	*file = (struct darwin_firmware){ 0 };
}

const char *
darwin_firmware_from(const struct darwin_firmware *file)
{
	return file->data == NULL ? "nowhere" : file->ours ? "from /fw on the root" : "from the small image or the phone's partitions";
}

bool
darwin_firmware_exists(const char *root, const char *name, uint64_t *size)
{
	char path[256];
	uint64_t found = 0;
	vnode_t vnode;

	if (darwin_image_file("fw", name, &found, NULL) == NULL) {
		vnode = firmware_lookup(root, name, path, sizeof(path));
		if (vnode == NULLVP) {
			return false;
		}
		found = firmware_vnode_size(vnode);
		vnode_put(vnode);
	}
	if (size != NULL) {
		*size = found;
	}
	return true;
}
