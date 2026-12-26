// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HyperFS: ACL POSIX. Si salvano come attributi "system.posix_acl_access" e "system.posix_acl_default", nel formato
 * di getxattr(2). La prima ACL scritta accende HFS_INCOMPAT_ACL: un modulo che non le applica non deve montare il volume.
 */
#include "hyperfs.h"
#include <linux/posix_acl.h>
#include <linux/posix_acl_xattr.h>
#include <linux/slab.h>
#include <linux/xattr.h>

struct posix_acl *hfs_get_inode_acl(struct inode *inode, int type, bool rcu)
{
	struct posix_acl *acl;
	void *buf;
	int len;

	if (rcu)
		return ERR_PTR(-ECHILD);
	buf = kmalloc(HFS_MAX_ITEM_DATA, GFP_NOFS);
	if (!buf)
		return ERR_PTR(-ENOMEM);
	len = hfs_xattr_read(inode, posix_acl_xattr_name(type), buf, HFS_MAX_ITEM_DATA);
	if (len == -ENODATA)
		acl = NULL;
	else if (len < 0)
		acl = ERR_PTR(len);
	else
		acl = posix_acl_from_xattr(&init_user_ns, buf, len);
	kfree(buf);
	return acl;
}

int hfs_acl_write_locked(struct inode *inode, struct posix_acl *acl, int type)
{
	struct hfs_sb_info *sbi = HFS_SB(inode->i_sb);
	void *buf = NULL;
	int len = 0, ret;

	if (acl) {
		buf = kmalloc(HFS_MAX_ITEM_DATA, GFP_NOFS);
		if (!buf)
			return -ENOMEM;
		len = posix_acl_to_xattr(&init_user_ns, acl, buf, HFS_MAX_ITEM_DATA);
		if (len < 0) {
			kfree(buf);
			return len == -ERANGE ? -ENOSPC : len;
		}
	}
	ret = hfs_xattr_write_locked(inode, posix_acl_xattr_name(type), buf, len, 0);
	if (!acl && ret == -ENODATA)
		ret = 0;
	if (!ret && acl)
		sbi->disk.feat_incompat |= cpu_to_le32(HFS_INCOMPAT_ACL);
	kfree(buf);
	return ret;
}

int hfs_set_acl(struct mnt_idmap *idmap, struct dentry *dentry, struct posix_acl *acl, int type)
{
	struct inode *inode = d_inode(dentry);
	struct super_block *sb = inode->i_sb;
	umode_t mode = inode->i_mode;
	int ret;

	if (type == ACL_TYPE_ACCESS && acl) {
		ret = posix_acl_update_mode(idmap, inode, &mode, &acl);
		if (ret)
			return ret;
	}
	ret = acl ? hfs_begin(sb) : hfs_begin_free(sb);
	if (ret)
		return ret;
	ret = hfs_acl_write_locked(inode, acl, type);
	if (!ret) {
		inode->i_mode = mode;
		inode_set_ctime_current(inode);
		ret = hfs_update_inode(inode);
		if (!ret)
			set_cached_acl(inode, type, acl);
	}
	if (ret && ret != -ENOSPC && ret != -ENOMEM)
		hfs_abort(sb, "acl", ret);
	hfs_end(sb);
	return ret;
}
