// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HyperFS: esportazione NFS (e name_to_handle_at / open_by_handle_at).
 *
 * L'handle e' il numero di inode a 64 bit, che non viene mai riusato (next_ino cresce ed e' salvato a ogni commit;
 * commit_metadata rende durevole una creazione prima che il server risponda). Il formato non conserva il genitore delle
 * cartelle: al primo get_parent si legge l'albero una volta e si costruisce in memoria la tabella cartella -> genitore,
 * poi tenuta aggiornata da mkdir, rmdir e rename.
 */
#include "hyperfs.h"
#include <linux/exportfs.h>
#include <linux/xarray.h>

#define HFS_FILEID_INO		0x81
#define HFS_FILEID_PARENT	0x82

static int hfs_encode_fh(struct inode *inode, __u32 *fh, int *max_len, struct inode *parent)
{
	int need = parent ? 4 : 2;
	u64 ino = inode->i_ino;

	if (*max_len < need) {
		*max_len = need;
		return FILEID_INVALID;
	}
	*max_len = need;
	fh[0] = (u32)ino;
	fh[1] = (u32)(ino >> 32);
	if (parent) {
		ino = parent->i_ino;
		fh[2] = (u32)ino;
		fh[3] = (u32)(ino >> 32);
		return HFS_FILEID_PARENT;
	}
	return HFS_FILEID_INO;
}

static struct dentry *hfs_dentry_of(struct super_block *sb, u64 ino)
{
	if (ino < HFS_ROOT_INO || ino >= READ_ONCE(HFS_SB(sb)->next_ino))
		return ERR_PTR(-ESTALE);
	return d_obtain_alias(hfs_iget(sb, ino));
}

static struct dentry *hfs_fh_to_dentry(struct super_block *sb, struct fid *fid, int fh_len, int fh_type)
{
	const u32 *fh = fid->raw;

	if ((fh_type != HFS_FILEID_INO && fh_type != HFS_FILEID_PARENT) || fh_len < 2)
		return NULL;
	return hfs_dentry_of(sb, fh[0] | (u64)fh[1] << 32);
}

static struct dentry *hfs_fh_to_parent(struct super_block *sb, struct fid *fid, int fh_len, int fh_type)
{
	const u32 *fh = fid->raw;

	if (fh_type != HFS_FILEID_PARENT || fh_len < 4)
		return NULL;
	return hfs_dentry_of(sb, fh[2] | (u64)fh[3] << 32);
}

/* Una lettura di tutto l'albero: ogni voce di tipo cartella da' la coppia figlio -> genitore. tree_lock in scrittura. */
static int build_parents(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_key want = hfs_mkkey(0, 0, 0), key;
	struct hfs_cursor c;
	const void *data;
	u32 len;
	int ret;

	hfs_cursor_init(&c, sb);
	ret = hfs_cursor_seek_ge(&c, &want);
	while (!ret) {
		ret = hfs_cursor_item(&c, &key, &data, &len);
		if (ret)
			break;
		if (key.type == HFS_DIR_ENTRY_ITEM) {
			const u8 *p = data;
			u32 pos = 0;

			while (len - pos >= sizeof(struct hfs_dir_entry)) {
				const struct hfs_dir_entry *d = (const void *)(p + pos);
				u32 sz = sizeof(*d) + le16_to_cpu(d->name_len);

				if (sz > len - pos) {
					ret = -EUCLEAN;
					break;
				}
				if (d->ftype == HFS_FT_DIR) {
					ret = xa_err(xa_store(&sbi->parents, le64_to_cpu(d->ino),
							      xa_mk_value(le64_to_cpu(key.objectid)), GFP_NOFS));
					if (ret)
						break;
				}
				pos += sz;
			}
			if (ret)
				break;
		}
		cond_resched();
		ret = hfs_cursor_next(&c);
	}
	hfs_cursor_release(&c);
	if (ret == -ENOENT)
		ret = 0;
	if (!ret)
		sbi->parents_built = true;
	else
		xa_destroy(&sbi->parents);
	return ret;
}

/* mkdir/rename (parent != 0) e rmdir (parent == 0) di una cartella. tree_lock in scrittura. */
void hfs_note_parent(struct super_block *sb, u64 dir, u64 parent)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);

	if (!sbi->parents_built)
		return;
	if (!parent) {
		xa_erase(&sbi->parents, dir);
	} else if (xa_err(xa_store(&sbi->parents, dir, xa_mk_value(parent), GFP_NOFS))) {
		sbi->parents_built = false;	/* senza memoria: si ricostruisce al prossimo uso */
		xa_destroy(&sbi->parents);
	}
}

static struct dentry *hfs_get_parent(struct dentry *child)
{
	struct super_block *sb = child->d_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u64 ino = d_inode(child)->i_ino;
	void *v = NULL;
	int ret = 0;

	if (ino == HFS_ROOT_INO)
		return dget(sb->s_root);
	down_write(&sbi->tree_lock);
	if (!sbi->parents_built)
		ret = build_parents(sb);
	if (!ret)
		v = xa_load(&sbi->parents, ino);
	up_write(&sbi->tree_lock);
	if (ret)
		return ERR_PTR(ret);
	if (!v)
		return ERR_PTR(-ESTALE);
	return hfs_dentry_of(sb, xa_to_value(v));
}

static int hfs_commit_metadata(struct inode *inode)
{
	int ret = sync_inode_metadata(inode, 1);

	return ret ? ret : hfs_commit_group(inode->i_sb);
}

const struct export_operations hfs_export_ops = {
	.encode_fh	 = hfs_encode_fh,
	.fh_to_dentry	 = hfs_fh_to_dentry,
	.fh_to_parent	 = hfs_fh_to_parent,
	.get_parent	 = hfs_get_parent,
	.commit_metadata = hfs_commit_metadata,
};
