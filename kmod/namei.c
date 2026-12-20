// SPDX-License-Identifier: GPL-2.0
/* HyperFS: lookup e readdir. */
#include <linux/slab.h>
#include "hyperfs.h"

u64 hfs_name_hash(const char *name, unsigned int len)
{
	u64 h = HFS_FNV_OFFSET;

	while (len--) {
		h ^= (unsigned char)*name++;
		h *= HFS_FNV_PRIME;
	}
	return h & HFS_NAME_HASH_MASK;
}

/* Valida una voce di directory e ne estrae i campi. */
static int parse_dirent(const void *data, u32 len, const char **name, u32 *nlen, u64 *ino, u8 *ftype)
{
	const struct hfs_dir_entry *de = data;

	if (len < sizeof(*de))
		return -EUCLEAN;
	*nlen = le16_to_cpu(de->name_len);
	if (*nlen == 0 || *nlen > HFS_MAX_NAME || len != sizeof(*de) + *nlen)
		return -EUCLEAN;
	*name = (const char *)data + sizeof(*de);
	*ino = le64_to_cpu(de->ino);
	*ftype = de->ftype;
	return 0;
}

/* Cerca 'name' in 'dir' seguendo il sondaggio lineare delle collisioni. */
int hfs_find_dirent(struct super_block *sb, u64 dir, const unsigned char *name,
		    unsigned int len, u64 *ino)
{
	struct hfs_cursor c;
	u64 off = hfs_name_hash((const char *)name, len);
	int ret = 0;

	hfs_cursor_init(&c, sb);
	for (;;) {
		struct hfs_key key, want = hfs_mkkey(dir, HFS_DIR_ENTRY_ITEM, off);
		const char *n;
		const void *data;
		u32 dlen, nlen;
		u8 ft;
		u64 i;

		ret = hfs_cursor_seek_ge(&c, &want);
		if (ret == -ENOENT) { ret = -ENOENT; break; }
		if (ret)
			break;
		ret = hfs_cursor_item(&c, &key, &data, &dlen);
		if (ret)
			break;
		if (hfs_key_cmp(&key, &want)) { ret = -ENOENT; break; }
		ret = parse_dirent(data, dlen, &n, &nlen, &i, &ft);
		if (ret)
			break;
		if (nlen == len && !memcmp(n, name, len)) {
			*ino = i;
			ret = 0;
			break;
		}
		off++;
	}
	hfs_cursor_release(&c);
	return ret;
}

static struct dentry *hfs_lookup(struct inode *dir, struct dentry *dentry, unsigned int flags)
{
	struct inode *inode = NULL;
	u64 ino;
	int ret;

	if (dentry->d_name.len > HFS_MAX_NAME)
		return ERR_PTR(-ENAMETOOLONG);
	ret = hfs_find_dirent(dir->i_sb, dir->i_ino, dentry->d_name.name, dentry->d_name.len, &ino);
	if (ret == 0) {
		inode = hfs_iget(dir->i_sb, ino);
		if (IS_ERR(inode))
			return ERR_CAST(inode);
	} else if (ret != -ENOENT) {
		return ERR_PTR(ret);
	}
	return d_splice_alias(inode, dentry);
}

/* ctx->pos: 0 ".", 1 "..", altrimenti 2 + offset della chiave della prossima voce. */
static int hfs_readdir(struct file *file, struct dir_context *ctx)
{
	struct inode *dir = file_inode(file);
	struct hfs_cursor c;
	struct hfs_key want;
	int ret;

	if (!dir_emit_dots(file, ctx))
		return 0;
	want = hfs_mkkey(dir->i_ino, HFS_DIR_ENTRY_ITEM, ctx->pos - 2);
	hfs_cursor_init(&c, dir->i_sb);
	ret = hfs_cursor_seek_ge(&c, &want);
	while (!ret) {
		struct hfs_key key;
		const char *n;
		const void *data;
		u32 dlen, nlen;
		u64 ino;
		u8 ft;

		ret = hfs_cursor_item(&c, &key, &data, &dlen);
		if (ret)
			break;
		if (le64_to_cpu(key.objectid) != dir->i_ino || key.type != HFS_DIR_ENTRY_ITEM)
			break;
		ret = parse_dirent(data, dlen, &n, &nlen, &ino, &ft);
		if (ret)
			break;
		ctx->pos = le64_to_cpu(key.offset) + 2;
		if (!dir_emit(ctx, n, nlen, ino, ft))
			goto out;	/* resta su questa voce */
		ctx->pos++;
		ret = hfs_cursor_next(&c);
	}
	if (ret == -ENOENT)
		ret = 0;
	if (!ret)
		ctx->pos = LLONG_MAX;	/* fine */
out:
	hfs_cursor_release(&c);
	return ret;
}

const struct inode_operations hfs_dir_iops = {
	.lookup	= hfs_lookup,
};

const struct file_operations hfs_dir_fops = {
	.llseek		= generic_file_llseek,
	.read		= generic_read_dir,
	.iterate_shared	= hfs_readdir,
};
