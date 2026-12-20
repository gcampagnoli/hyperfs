/* SPDX-License-Identifier: GPL-2.0 */
#ifndef HYPERFS_KERN_H
#define HYPERFS_KERN_H

#include <linux/fs.h>
#include <linux/buffer_head.h>
#include <linux/crc32c.h>
#include "hyperfs_format.h"

#define HFS_MAGIC		0x48465331	/* "HFS1", s_magic / f_type */
#define HFS_MAX_LEVEL		8

struct hfs_sb_info {
	u64 total_blocks;
	u64 used_blocks;
	u64 root_blocknr;
	u64 gen;
	u64 next_ino;
};

struct hfs_inode_info {
	u8 leaf_type;
	struct inode vfs_inode;
};

static inline struct hfs_sb_info *HFS_SB(struct super_block *sb) { return sb->s_fs_info; }
static inline struct hfs_inode_info *HFS_I(struct inode *i)
{
	return container_of(i, struct hfs_inode_info, vfs_inode);
}

static inline struct hfs_key hfs_mkkey(u64 obj, u8 type, u64 off)
{
	struct hfs_key k = { .objectid = cpu_to_le64(obj), .offset = cpu_to_le64(off), .type = type };
	return k;
}

/* Cursore sull'albero: bh[0] e' la foglia, bh[nlevels-1] la radice. */
struct hfs_cursor {
	struct super_block *sb;
	struct buffer_head *bh[HFS_MAX_LEVEL];
	u32 idx[HFS_MAX_LEVEL];
	int nlevels;
};

void hfs_cursor_init(struct hfs_cursor *c, struct super_block *sb);
void hfs_cursor_release(struct hfs_cursor *c);
/* Posiziona sul primo elemento con chiave >= key. 0 ok, -ENOENT oltre la fine. */
int hfs_cursor_seek_ge(struct hfs_cursor *c, const struct hfs_key *key);
/* Posiziona sull'ultimo elemento con chiave <= key. 0 ok, -ENOENT se non esiste. */
int hfs_cursor_seek_le(struct hfs_cursor *c, const struct hfs_key *key);
int hfs_cursor_next(struct hfs_cursor *c);
/* Chiave e dati dell'elemento corrente. I dati valgono finche' il cursore non si muove. */
int hfs_cursor_item(struct hfs_cursor *c, struct hfs_key *key, const void **data, u32 *len);

int hfs_get_block(struct inode *inode, sector_t iblock, struct buffer_head *bh, int create);

u64 hfs_name_hash(const char *name, unsigned int len);
struct inode *hfs_iget(struct super_block *sb, u64 ino);
int hfs_find_dirent(struct super_block *sb, u64 dir, const unsigned char *name,
		    unsigned int len, u64 *ino);

extern const struct inode_operations hfs_dir_iops;
extern const struct file_operations hfs_dir_fops;
extern const struct inode_operations hfs_file_iops;
extern const struct file_operations hfs_file_fops;
extern const struct address_space_operations hfs_aops;

#endif
