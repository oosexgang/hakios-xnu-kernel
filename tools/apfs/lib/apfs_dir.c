/*
 * Directories and extended attributes: a name looked up (by its hash and length where the volume normalises names, by the bytes
 * where it does not), a directory listed, a path walked, an attribute found and read wherever it lives (in its record or in a stream
 * of its own).
 */
#include "apfs_read.h"

/* ------------------------------------------------------------------ directories */

#if defined(KERNEL) || defined(APFS_HOST_UNICODE)
#define APFS_HAVE_UNICODE 1
#include <sys/unicode.h>                /* utf8_normalizeOptCaseFoldAndHash, ...AndCompare (bsd/vfs/vfs_unicode.c) */
#else
#define APFS_HAVE_UNICODE 0
#endif

/*
 * Whether a directory record's name, as stored (its length counts the zero byte at its end), can
 * be a name at all.  A zero byte before the end or a '/' cannot: handed on, the first cuts the
 * name short wherever a path is made of it, and the second makes it a path of several names --
 * either way it can come to name the directory it is in, which a walk then goes into forever.
 * Nothing that writes APFS writes such a name, nor an empty one, so a record that has one is
 * damage, however well its block sums.
 */
static bool
drec_name_ok(const uint8_t *name, uint32_t stored_len)
{
	return stored_len >= 2 && memchr(name, '\0', stored_len - 1) == NULL &&
	    memchr(name, '/', stored_len - 1) == NULL;
}

int
apfs_readdir(struct apfs_vol *vol, uint64_t dir_id, apfs_dir_cb cb, void *ctx)
{
	struct apfs_cursor cur;
	struct apfs_rec rec;
	int error;

	error = apfs_seek(&vol->tree, dir_id, APFS_TYPE_DIR_REC, &cur);
	if (error) {
		return error;
	}
	for (;;) {
		char name[256];
		uint32_t name_len;
		uint64_t file_id;
		uint8_t d_type;

		error = apfs_cursor_next(&cur, &rec);
		if (error == ENOENT) {
			return 0;
		}
		if (error) {
			return error;
		}
		if (rec.obj_id != dir_id || rec.type != APFS_TYPE_DIR_REC) {
			return 0;
		}
		/*
		 * Darwin uses the hashed key: a word holding the name's length and a hash of it,
		 * then the name.  The plain key has a 16-bit length instead; both are handled
		 * so that a volume made elsewhere still reads.
		 */
		if (vol->hashed_names) {
			if (rec.key_len < 12) {
				return EIO;
			}
			name_len = le32(rec.key + 8) & APFS_J_DREC_LEN_MASK;
			if (name_len == 0 || 12 + name_len > rec.key_len) {
				return EIO;
			}
			if (name_len > sizeof(name)) {
				return EIO;
			}
			if (!drec_name_ok(rec.key + 12, name_len)) {
				goto bad_name;
			}
			memcpy(name, rec.key + 12, name_len);
		} else {
			if (rec.key_len < 10) {
				return EIO;
			}
			name_len = le16(rec.key + 8);
			if (name_len == 0 || 10 + name_len > rec.key_len) {
				return EIO;
			}
			if (name_len > sizeof(name)) {
				return EIO;
			}
			if (!drec_name_ok(rec.key + 10, name_len)) {
				goto bad_name;
			}
			memcpy(name, rec.key + 10, name_len);
		}
		name_len--;                     /* the stored length counts the zero byte */
		name[name_len] = '\0';
		if (rec.val == NULL || rec.val_len < 18) {
			return EIO;
		}
		file_id = le64(rec.val);
		d_type = (uint8_t)(le16(rec.val + 16) & APFS_DREC_TYPE_MASK);
		error = cb(ctx, name, name_len, file_id, d_type);
		if (error) {
			return error;
		}
	}
bad_name:
	apfs_log("directory %llu: a record whose name is empty or has a zero byte or a '/' in it\n",
	    (unsigned long long)dir_id);
	return EIO;
}

struct lookup_ctx {
	const char *name;
	size_t      name_len;
	bool        fold;
	uint64_t    file_id;
	uint8_t     d_type;
	bool        found;
};

static int
ascii_lower(int c)
{
	return (c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c;
}

static bool names_equal(const char *a, size_t a_len, const char *b, size_t b_len, bool fold);

static int
lookup_cb(void *ctx, const char *name, size_t name_len, uint64_t file_id, uint8_t d_type)
{
	struct lookup_ctx *lc = ctx;

	if (!names_equal(name, name_len, lc->name, lc->name_len, lc->fold)) {
		return 0;
	}
	lc->file_id = file_id;
	lc->d_type = d_type;
	lc->found = true;
	return EEXIST;                          /* stop the walk; not an error */
}

/*
 * The hash in a directory record's key: CRC-32C over the name as little-endian 32-bit code
 * points, started at all ones and not inverted at the end, low 22 bits -- the name taken after
 * Unicode canonical decomposition (NFD), and on a case-insensitive volume in its canonical
 * caseless form (case-folded NFD), Unicode 9.0 as APFS has it. For the decomposition and folding
 * the kernel's own (bsd/vfs/vfs_unicode.c, utf8_normalizeOptCaseFoldAndHash, which is APFS's);
 * a name of plain ASCII needs neither and is hashed directly. Checked against the hash stored
 * with every name of the Darwin 16.5 root volume, ASCII and not (tools/apfs/test_namehash.py,
 * apfs-tool namehash).
 */
static const uint32_t crc32c_nibble[16] = {
	0x00000000, 0x105ec76f, 0x20bd8ede, 0x30e349b1,
	0x417b1dbc, 0x5125dad3, 0x61c69362, 0x7198540d,
	0x82f63b78, 0x92a8fc17, 0xa24bb5a6, 0xb21572c9,
	0xc38d26c4, 0xd3d3e1ab, 0xe330a81a, 0xf36e6f75,
};

static inline uint32_t
crc32c_code_point(uint32_t crc, uint32_t cp)
{
	uint8_t b[4] = { (uint8_t)cp, (uint8_t)(cp >> 8), (uint8_t)(cp >> 16), (uint8_t)(cp >> 24) };
	int j;

	for (j = 0; j < 4; j++) {
		crc ^= b[j];
		crc = (crc >> 4) ^ crc32c_nibble[crc & 15];
		crc = (crc >> 4) ^ crc32c_nibble[crc & 15];
	}
	return crc;
}

static bool
name_is_ascii(const char *name, size_t name_len)
{
	size_t i;

	for (i = 0; i < name_len; i++) {
		if ((uint8_t)name[i] == 0 || (uint8_t)name[i] >= 0x80) {
			return false;
		}
	}
	return true;
}

#if APFS_HAVE_UNICODE
static void
name_hash_feed(void *buf, size_t buf_len, void *ctx)
{
	const int32_t *u = buf;
	uint32_t *crc = ctx;
	size_t i;

	for (i = 0; i < buf_len / sizeof(int32_t); i++) {
		*crc = crc32c_code_point(*crc, (uint32_t)u[i]);
	}
}
#endif

bool
apfs_name_hash(const char *name, size_t name_len, bool fold, uint32_t *hash)
{
	uint32_t crc = 0xffffffffu;
	size_t i;

	if (name_len == 0) {
		return false;
	}
	if (name_is_ascii(name, name_len)) {
		for (i = 0; i < name_len; i++) {
			uint32_t c = (uint8_t)name[i];

			if (fold && c >= 'A' && c <= 'Z') {
				c += 'a' - 'A';         /* the caseless form of an ASCII letter */
			}
			crc = crc32c_code_point(crc, c);
		}
		*hash = crc & 0x3fffff;
		return true;
	}
#if APFS_HAVE_UNICODE
	if (utf8_normalizeOptCaseFoldAndHash(name, name_len, !fold, name_hash_feed, &crc) != 0) {
		return false;                   /* not well-formed UTF-8 (or not stream safe) */
	}
	*hash = crc & 0x3fffff;
	return true;
#else
	return false;
#endif
}

/*
 * Two names the same, as the volume sees names: byte for byte when both are plain ASCII (folding
 * the letters on a case-insensitive volume), else the same after decomposition (and folding).
 */
static bool
names_equal(const char *a, size_t a_len, const char *b, size_t b_len, bool fold)
{
	if (name_is_ascii(a, a_len) && name_is_ascii(b, b_len)) {
		size_t i;

		if (a_len != b_len) {
			return false;
		}
		if (!fold) {
			return memcmp(a, b, a_len) == 0;
		}
		for (i = 0; i < a_len; i++) {
			if (ascii_lower((unsigned char)a[i]) != ascii_lower((unsigned char)b[i])) {
				return false;
			}
		}
		return true;
	}
#if APFS_HAVE_UNICODE
	{
		bool equal = false;

		if (utf8_normalizeOptCaseFoldAndCompare(a, a_len, b, b_len, !fold, &equal) == 0) {
			return equal;
		}
	}
#endif
	return a_len == b_len && memcmp(a, b, a_len) == 0;
}

/*
 * A name in a directory by its hash: straight to the records with that hash and compare
 * only those, instead of reading the directory from its start. Gives ENOENT for a name that
 * is not there, EAGAIN when this way does not apply (not hashed keys, a name that cannot be
 * hashed) and the caller goes through the directory instead.
 */
static int
lookup_hashed(struct apfs_vol *vol, uint64_t dir_id, const char *name, size_t name_len,
    uint64_t *file_id, uint8_t *d_type)
{
	struct apfs_seek_target t = { .obj_id = dir_id, .type = APFS_TYPE_DIR_REC,
		                 .with_nlh = true };
	bool fold = (vol->incompat & APFS_INCOMPAT_CASE_INSENSITIVE) != 0;
	struct apfs_cursor cur;
	struct apfs_rec rec;
	uint32_t hash;
	int error;

	if (!vol->hashed_names || name_len == 0 || name_len >= APFS_J_DREC_LEN_MASK ||
	    !apfs_name_hash(name, name_len, fold, &hash)) {
		return EAGAIN;
	}
	t.nlh = hash << APFS_J_DREC_HASH_SHIFT;
	error = apfs_seek_to(&vol->tree, &t, &cur);
	if (error) {
		return error;
	}
	for (;;) {
		uint32_t nlh, len;

		error = apfs_cursor_next(&cur, &rec);
		if (error) {
			return error;   /* ENOENT at the end of the tree */
		}
		if (rec.obj_id != dir_id || rec.type != APFS_TYPE_DIR_REC || rec.key_len < 12) {
			return ENOENT;
		}
		nlh = le32(rec.key + 8);
		if ((nlh >> APFS_J_DREC_HASH_SHIFT) != hash) {
			return ENOENT;  /* past the records with this hash */
		}
		len = nlh & APFS_J_DREC_LEN_MASK;
		if (len >= 1 && 12 + len <= rec.key_len && !drec_name_ok(rec.key + 12, len)) {
			/* (as apfs_readdir() takes it: the lookup that reads the directory instead fails the same) */
			apfs_log("directory %llu: a record whose name is empty or has a zero byte or a '/' in "
			    "it\n", (unsigned long long)dir_id);
			return EIO;
		}
		if (len >= 1 && 12 + len <= rec.key_len &&
		    names_equal((const char *)rec.key + 12, len - 1, name, name_len, fold)) {
			if (rec.val == NULL || rec.val_len < 18) {
				return EIO;
			}
			if (file_id != NULL) {
				*file_id = le64(rec.val);
			}
			if (d_type != NULL) {
				*d_type = (uint8_t)(le16(rec.val + 16) & APFS_DREC_TYPE_MASK);
			}
			return 0;
		}
	}
}

#ifndef KERNEL
int
apfs_dirrec_walk(struct apfs_vol *vol, int (*cb)(void *ctx, uint64_t dir_id, const char *name,
    size_t name_len, uint32_t stored_hash, uint64_t file_id), void *ctx)
{
	struct apfs_cursor cur;
	struct apfs_rec rec;
	int error;

	if (!vol->hashed_names) {
		return ENOTSUP;
	}
	error = apfs_seek(&vol->tree, 0, 0, &cur);
	if (error) {
		return error;
	}
	while ((error = apfs_cursor_next(&cur, &rec)) == 0) {
		uint32_t nlh, len;

		if (rec.type != APFS_TYPE_DIR_REC || rec.key_len < 12) {
			continue;
		}
		nlh = le32(rec.key + 8);
		len = nlh & APFS_J_DREC_LEN_MASK;
		if (len < 1 || 12 + len > rec.key_len) {
			return EIO;
		}
		if (rec.val == NULL || rec.val_len < 18) {
			return EIO;
		}
		error = cb(ctx, rec.obj_id, (const char *)rec.key + 12, len - 1, nlh >> APFS_J_DREC_HASH_SHIFT,
		    le64(rec.val));
		if (error) {
			return error;
		}
	}
	return error == ENOENT ? 0 : error;
}
#endif

int
apfs_lookup(struct apfs_vol *vol, uint64_t dir_id, const char *name, size_t name_len,
    uint64_t *file_id, uint8_t *d_type)
{
	struct lookup_ctx lc;
	int error;

	error = lookup_hashed(vol, dir_id, name, name_len, file_id, d_type);
	if (error != EAGAIN) {
		vol->nx->lookups_hashed++;
		return error;
	}
	vol->nx->lookups_scanned++;
	memset(&lc, 0, sizeof(lc));
	lc.name = name;
	lc.name_len = name_len;
	lc.fold = (vol->incompat & APFS_INCOMPAT_CASE_INSENSITIVE) != 0;
	error = apfs_readdir(vol, dir_id, lookup_cb, &lc);
	if (error && error != EEXIST) {
		return error;
	}
	if (!lc.found) {
		return ENOENT;
	}
	if (file_id != NULL) {
		*file_id = lc.file_id;
	}
	if (d_type != NULL) {
		*d_type = lc.d_type;
	}
	return 0;
}

int
apfs_path_lookup(struct apfs_vol *vol, const char *path, uint64_t *file_id,
    uint8_t *d_type)
{
	uint64_t id = APFS_ROOT_DIR_INO_NUM;
	uint8_t dt = APFS_DT_DIR;
	const char *p = path;

	while (*p != '\0') {
		const char *s;
		size_t n;
		int error;

		while (*p == '/') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		s = p;
		while (*p != '\0' && *p != '/') {
			p++;
		}
		n = (size_t)(p - s);
		if (n == 1 && s[0] == '.') {
			continue;
		}
		if (dt != APFS_DT_DIR) {
			return ENOTDIR;
		}
		error = apfs_lookup(vol, id, s, n, &id, &dt);
		if (error) {
			return error;
		}
	}
	if (file_id != NULL) {
		*file_id = id;
	}
	if (d_type != NULL) {
		*d_type = dt;
	}
	return 0;
}

/* ------------------------------------------------------------------ attributes */

static int
xattr_parse(const struct apfs_rec *rec, struct apfs_xattr *xa)
{
	uint16_t xdata_len;

	if (rec->val == NULL || rec->val_len < 4) {
		return EIO;
	}
	memset(xa, 0, sizeof(*xa));
	xa->flags = le16(rec->val);
	xdata_len = le16(rec->val + 2);
	if ((uint32_t)4 + xdata_len > rec->val_len) {
		return EIO;
	}
	xa->data = rec->val + 4;
	xa->data_len = xdata_len;
	if (xa->flags & APFS_XATTR_DATA_STREAM) {
		if (xdata_len < 16) {
			return EIO;
		}
		xa->stream_id = le64(xa->data);
		xa->stream_size = le64(xa->data + 8);
	}
	return 0;
}

int
apfs_xattr_list(struct apfs_vol *vol, uint64_t obj_id, apfs_xattr_cb cb, void *ctx)
{
	struct apfs_cursor cur;
	struct apfs_rec rec;
	int error;

	error = apfs_seek(&vol->tree, obj_id, APFS_TYPE_XATTR, &cur);
	if (error) {
		return error;
	}
	for (;;) {
		char name[256];
		uint32_t name_len;
		struct apfs_xattr xa;

		error = apfs_cursor_next(&cur, &rec);
		if (error == ENOENT) {
			return 0;
		}
		if (error) {
			return error;
		}
		if (rec.obj_id != obj_id || rec.type != APFS_TYPE_XATTR) {
			return 0;
		}
		if (rec.key_len < 10) {
			return EIO;
		}
		name_len = le16(rec.key + 8);
		if (name_len == 0 || name_len > sizeof(name) || 10 + name_len > rec.key_len) {
			return EIO;
		}
		memcpy(name, rec.key + 10, name_len);
		name_len--;
		name[name_len] = '\0';
		error = xattr_parse(&rec, &xa);
		if (error) {
			return error;
		}
		error = cb(ctx, name, name_len, &xa);
		if (error) {
			return error;
		}
	}
}

struct xattr_find_ctx {
	const char *want;
	size_t      want_len;
	uint8_t    *buf;                /* NULL when only the metadata is wanted */
	size_t      len;
	size_t      copied;
	uint16_t    flags;
	uint16_t    data_len;
	uint64_t    stream_id;
	uint64_t    stream_size;
	bool        found;
};

static int
xattr_find_cb(void *ctx, const char *name, size_t name_len, const struct apfs_xattr *xa)
{
	struct xattr_find_ctx *fc = ctx;

	if (name_len != fc->want_len || memcmp(name, fc->want, name_len) != 0) {
		return 0;
	}
	fc->found = true;
	fc->flags = xa->flags;
	fc->data_len = xa->data_len;
	fc->stream_id = xa->stream_id;
	fc->stream_size = xa->stream_size;
	/* an embedded value is copied now, while the record is still in a cached block */
	if ((xa->flags & APFS_XATTR_DATA_EMBEDDED) && fc->buf != NULL) {
		size_t n = xa->data_len < fc->len ? xa->data_len : fc->len;

		memcpy(fc->buf, xa->data, n);
		fc->copied = n;
	}
	return EEXIST;                  /* stop the walk; not a failure */
}

static int
xattr_find(struct apfs_vol *vol, uint64_t obj_id, const char *name,
    struct xattr_find_ctx *fc)
{
	int error;

	fc->want = name;
	fc->want_len = strlen(name);
	error = apfs_xattr_list(vol, obj_id, xattr_find_cb, fc);
	if (error == EEXIST) {
		error = 0;
	}
	if (error == 0 && !fc->found) {
		error = ENOENT;
	}
	return error;
}

int
apfs_xattr_lookup(struct apfs_vol *vol, uint64_t obj_id, const char *name,
    struct apfs_xattr *xa)
{
	struct xattr_find_ctx fc;
	int error;

	memset(&fc, 0, sizeof(fc));
	error = xattr_find(vol, obj_id, name, &fc);
	if (error) {
		return error;
	}
	memset(xa, 0, sizeof(*xa));
	xa->flags = fc.flags;
	xa->data = NULL;
	xa->data_len = fc.data_len;
	xa->stream_id = fc.stream_id;
	xa->stream_size = fc.stream_size;
	return 0;
}

int
apfs_xattr_read(struct apfs_vol *vol, uint64_t obj_id, const char *name, void *buf,
    size_t len, size_t *out)
{
	struct xattr_find_ctx fc;
	int error;

	*out = 0;
	memset(&fc, 0, sizeof(fc));
	fc.buf = buf;
	fc.len = len;
	error = xattr_find(vol, obj_id, name, &fc);
	if (error) {
		return error;
	}
	if (fc.flags & APFS_XATTR_DATA_EMBEDDED) {
		*out = fc.copied;
		return 0;
	}
	if (fc.flags & APFS_XATTR_DATA_STREAM) {
		return apfs_read_stream(vol, fc.stream_id, fc.stream_size, 0, buf, len, out);
	}
	return EIO;
}
