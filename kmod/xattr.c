// SPDX-License-Identifier: GPL-2.0-or-later
/* HyperFS: attributi estesi (user.*, trusted.*, security.*). */
#include <linux/slab.h>
#include <linux/xattr.h>
#include "hyperfs.h"

#define XBUF_SZ	(HFS_MAX_ITEM_DATA + 16)

static int xent_at(const u8 *p, u32 len, u32 pos, const char **name, u32 *nlen, const u8 **val, u32 *vlen, u32 *esz)
{
	const struct hfs_xattr_entry *e;

	if (pos >= len)
		return -ENOENT;
	if (len - pos < sizeof(*e))
		return -EUCLEAN;
	e = (const void *)(p + pos);
	*nlen = le16_to_cpu(e->name_len);
	*vlen = le16_to_cpu(e->value_len);
	if (*nlen == 0 || *nlen > XATTR_NAME_MAX || pos + sizeof(*e) + *nlen + *vlen > len)
		return -EUCLEAN;
	*name = (const char *)(p + pos + sizeof(*e));
	*val = p + pos + sizeof(*e) + *nlen;
	*esz = sizeof(*e) + *nlen + *vlen;
	return 0;
}

static int xent_find(const u8 *p, u32 len, const char *name, u32 nlen, u32 *pos, const u8 **val, u32 *vlen, u32 *esz)
{
	u32 at = 0;

	for (;;) {
		const char *n;
		u32 l;
		int ret = xent_at(p, len, at, &n, &l, val, vlen, esz);

		if (ret)
			return ret;
		if (l == nlen && !memcmp(n, name, nlen)) {
			*pos = at;
			return 0;
		}
		at += *esz;
	}
}

static struct hfs_key xkey(u64 ino, const char *name, u32 nlen)
{
	return hfs_mkkey(ino, HFS_XATTR_ITEM, hfs_name_hash(name, nlen));
}

/* Valore dell'attributo con nome completo 'full'. Con size 0 restituisce solo la lunghezza. Prende tree_lock in lettura. */
int hfs_xattr_read(struct inode *inode, const char *full, void *buffer, size_t size)
{
	struct super_block *sb = inode->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	const u8 *val;
	u32 len, pos, vlen, esz, nlen = strlen(full);
	struct hfs_key key = xkey(inode->i_ino, full, nlen);
	u8 *buf;
	int ret;

	buf = kmalloc(XBUF_SZ, GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	down_read(&sbi->tree_lock);
	ret = hfs_item_get(sb, &key, buf, XBUF_SZ, &len);
	up_read(&sbi->tree_lock);
	if (ret == -ENOENT)
		ret = -ENODATA;
	else if (ret == -EOVERFLOW)
		ret = -EUCLEAN;
	if (!ret) {
		ret = xent_find(buf, len, full, nlen, &pos, &val, &vlen, &esz);
		if (ret == -ENOENT)
			ret = -ENODATA;
	}
	if (!ret) {
		if (!size)
			ret = vlen;
		else if (size < vlen)
			ret = -ERANGE;
		else {
			memcpy(buffer, val, vlen);
			ret = vlen;
		}
	}
	kfree(buf);
	return ret;
}

/*
 * Scrive (value != NULL) o elimina un attributo dentro la transazione aperta dal chiamante (tree_lock in scrittura).
 * L'inode non viene salvato. -EEXIST, -ENODATA e -ENOSPC lasciano l'albero com'era.
 */
int hfs_xattr_write_locked(struct inode *inode, const char *full, const void *value, size_t size, int flags)
{
	struct super_block *sb = inode->i_sb;
	u32 len = 0, pos, vlen, esz, nlen = strlen(full);
	struct hfs_key key = xkey(inode->i_ino, full, nlen);
	const u8 *val;
	u8 *buf;
	int ret;

	if (sizeof(struct hfs_xattr_entry) + nlen + size > HFS_MAX_ITEM_DATA)
		return -ENOSPC;		/* limite v0: ~1 KiB per nome+valore */
	buf = kmalloc(XBUF_SZ + HFS_MAX_ITEM_DATA, GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	ret = hfs_item_get(sb, &key, buf, XBUF_SZ, &len);
	if (ret == -ENOENT) {
		len = 0;
		ret = 0;
	} else if (ret == -EOVERFLOW) {
		ret = -EUCLEAN;
	}
	if (ret)
		goto out;
	ret = len ? xent_find(buf, len, full, nlen, &pos, &val, &vlen, &esz) : -ENOENT;
	if (ret && ret != -ENOENT)
		goto out;
	if (!ret) {			/* esiste: toglila (verra' riaggiunta se c'e' un valore) */
		if (flags & XATTR_CREATE) {
			ret = -EEXIST;
			goto out;
		}
		memmove(buf + pos, buf + pos + esz, len - pos - esz);
		len -= esz;
	} else {
		if (flags & XATTR_REPLACE || !value) {
			ret = -ENODATA;
			goto out;
		}
		ret = 0;
	}
	if (value) {
		struct hfs_xattr_entry e = { .name_len = cpu_to_le16(nlen), .value_len = cpu_to_le16(size) };

		if (len + sizeof(e) + nlen + size > HFS_MAX_ITEM_DATA) {
			ret = -ENOSPC;
			goto out;
		}
		memcpy(buf + len, &e, sizeof(e));
		memcpy(buf + len + sizeof(e), full, nlen);
		memcpy(buf + len + sizeof(e) + nlen, value, size);
		len += sizeof(e) + nlen + size;
	}
	ret = len ? hfs_item_replace(sb, &key, buf, len) : hfs_item_delete(sb, &key);
out:
	kfree(buf);
	return ret;
}

static int hfs_xattr_get(const struct xattr_handler *h, struct dentry *dentry, struct inode *inode,
			 const char *name, void *buffer, size_t size)
{
	char *full;
	int ret;

	if (strlen(h->prefix) + strlen(name) > XATTR_NAME_MAX)
		return -ERANGE;
	full = kasprintf(GFP_NOFS, "%s%s", h->prefix, name);
	if (!full)
		return -ENOMEM;
	ret = hfs_xattr_read(inode, full, buffer, size);
	kfree(full);
	return ret;
}

static int hfs_xattr_set(const struct xattr_handler *h, struct mnt_idmap *idmap, struct dentry *dentry,
			 struct inode *inode, const char *name, const void *value, size_t size, int flags)
{
	struct super_block *sb = inode->i_sb;
	char *full;
	int ret;

	if (strlen(h->prefix) + strlen(name) > XATTR_NAME_MAX)
		return -ERANGE;
	full = kasprintf(GFP_NOFS, "%s%s", h->prefix, name);
	if (!full)
		return -ENOMEM;
	ret = value ? hfs_begin(sb) : hfs_begin_free(sb);
	if (ret)
		goto out;
	ret = hfs_xattr_write_locked(inode, full, value, size, flags);
	if (!ret) {
		inode_set_ctime_current(inode);
		ret = hfs_update_inode(inode);
	}
	if (ret && ret != -ENOSPC && ret != -EEXIST && ret != -ENODATA)
		hfs_abort(sb, "xattr", ret);
	hfs_end(sb);
out:
	kfree(full);
	return ret;
}

static bool hfs_trusted_list(struct dentry *dentry)
{
	return capable(CAP_SYS_ADMIN);
}

static const struct xattr_handler hfs_xattr_user = {
	.prefix = XATTR_USER_PREFIX, .get = hfs_xattr_get, .set = hfs_xattr_set,
};
static const struct xattr_handler hfs_xattr_trusted = {
	.prefix = XATTR_TRUSTED_PREFIX, .get = hfs_xattr_get, .set = hfs_xattr_set, .list = hfs_trusted_list,
};
static const struct xattr_handler hfs_xattr_security = {
	.prefix = XATTR_SECURITY_PREFIX, .get = hfs_xattr_get, .set = hfs_xattr_set,
};

const struct xattr_handler * const hfs_xattr_handlers[] = {
	&hfs_xattr_user, &hfs_xattr_trusted, &hfs_xattr_security, NULL,
};

ssize_t hfs_listxattr(struct dentry *dentry, char *buffer, size_t size)
{
	struct inode *inode = d_inode(dentry);
	struct super_block *sb = inode->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_key want = hfs_mkkey(inode->i_ino, HFS_XATTR_ITEM, 0), key;
	struct hfs_cursor c;
	u8 *buf;
	size_t total = 0;
	int ret;

	buf = kmalloc(XBUF_SZ, GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	for (;;) {
		const void *data;
		u32 len, pos = 0;

		down_read(&sbi->tree_lock);
		hfs_cursor_init(&c, sb);
		ret = hfs_cursor_seek_ge(&c, &want);
		if (!ret)
			ret = hfs_cursor_item(&c, &key, &data, &len);
		if (!ret) {
			if (le64_to_cpu(key.objectid) != inode->i_ino || key.type != HFS_XATTR_ITEM)
				ret = -ENOENT;
			else if (len > XBUF_SZ)
				ret = -EUCLEAN;
			else
				memcpy(buf, data, len);
		}
		hfs_cursor_release(&c);
		up_read(&sbi->tree_lock);
		if (ret == -ENOENT) {
			ret = 0;
			break;
		}
		if (ret)
			break;
		for (;;) {
			const char *n;
			const u8 *val;
			u32 nlen, vlen, esz;

			ret = xent_at(buf, len, pos, &n, &nlen, &val, &vlen, &esz);
			if (ret == -ENOENT) {
				ret = 0;
				break;
			}
			if (ret)
				goto out;
			pos += esz;
			if (!strncmp(n, XATTR_TRUSTED_PREFIX, XATTR_TRUSTED_PREFIX_LEN) && !capable(CAP_SYS_ADMIN))
				continue;
			if (buffer) {
				if (total + nlen + 1 > size) {
					ret = -ERANGE;
					goto out;
				}
				memcpy(buffer + total, n, nlen);
				buffer[total + nlen] = 0;
			}
			total += nlen + 1;
		}
		want = hfs_mkkey(inode->i_ino, HFS_XATTR_ITEM, le64_to_cpu(key.offset) + 1);
	}
out:
	kfree(buf);
	return ret ? ret : total;
}

/* Elimina xattr e contatori (STATS) di un inode (tree_lock in scrittura). */
int hfs_drop_aux_items(struct super_block *sb, u64 ino)
{
	struct hfs_key want = hfs_mkkey(ino, HFS_XATTR_ITEM, 0), key;
	struct hfs_cursor c;
	int ret;

	for (;;) {
		hfs_cursor_init(&c, sb);
		ret = hfs_cursor_seek_ge(&c, &want);
		if (!ret)
			ret = hfs_cursor_item(&c, &key, NULL, NULL);
		hfs_cursor_release(&c);
		if (ret == -ENOENT)
			break;
		if (ret)
			return ret;
		if (le64_to_cpu(key.objectid) != ino || key.type != HFS_XATTR_ITEM)
			break;
		ret = hfs_item_delete(sb, &key);
		if (ret)
			return ret;
	}
	want = hfs_mkkey(ino, HFS_STATS_ITEM, 0);
	ret = hfs_item_delete(sb, &want);
	return ret == -ENOENT ? 0 : ret;
}
