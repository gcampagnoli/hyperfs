// SPDX-License-Identifier: GPL-2.0-or-later
/* HyperFS: operazioni sui nomi (lookup, readdir, create, mkdir, unlink, rename, ...). */
#include "hyperfs.h"
#include <linux/namei.h>
#include <linux/posix_acl.h>
#include <linux/slab.h>

u64 hfs_name_hash(const char *name, unsigned int len)
{
	u64 h = HFS_FNV_OFFSET;

	while (len--) {
		h ^= (unsigned char)*name++;
		h *= HFS_FNV_PRIME;
	}
	return h & HFS_NAME_HASH_MASK;
}

#define DIRBUF_SZ	(HFS_MAX_ITEM_DATA + HFS_MAX_NAME + sizeof(struct hfs_dir_entry) + 8)

/*
 * Una voce dentro un elemento DIR_ENTRY. Le voci sono impacchettate; restituisce 0 e riempie
 * *esz con la dimensione della voce, -ENOENT a fine dati, -EUCLEAN se malformata.
 */
static int dent_at(const u8 *p, u32 len, u32 pos, const struct hfs_dir_entry **de, const char **name,
		   u32 *nlen, u32 *esz)
{
	const struct hfs_dir_entry *d;

	if (pos >= len)
		return -ENOENT;
	if (len - pos < sizeof(*d))
		return -EUCLEAN;
	d = (const void *)(p + pos);
	*nlen = le16_to_cpu(d->name_len);
	if (*nlen == 0 || *nlen > HFS_MAX_NAME || pos + sizeof(*d) + *nlen > len)
		return -EUCLEAN;
	*de = d;
	*name = (const char *)(p + pos + sizeof(*d));
	*esz = sizeof(*d) + *nlen;
	return 0;
}

/* Cerca name nell'elemento. 0 trovata (*pos, *esz, *de), -ENOENT, -EUCLEAN. */
static int dent_find(const u8 *p, u32 len, const unsigned char *name, unsigned int nlen,
		     u32 *pos, u32 *esz, const struct hfs_dir_entry **de)
{
	u32 at = 0;

	for (;;) {
		const char *n;
		u32 l, sz;
		int ret = dent_at(p, len, at, de, &n, &l, &sz);

		if (ret)
			return ret;
		if (l == nlen && !memcmp(n, name, nlen)) {
			*pos = at;
			*esz = sz;
			return 0;
		}
		at += sz;
	}
}

/* tree_lock (lettura o scrittura) tenuto dal chiamante. */
static int dirent_get(struct super_block *sb, u64 dir, const unsigned char *name, unsigned int len,
		      u64 *ino, u8 *ftype)
{
	struct hfs_key key = hfs_mkkey(dir, HFS_DIR_ENTRY_ITEM, hfs_name_hash((const char *)name, len));
	const struct hfs_dir_entry *de;
	u32 ilen, pos, esz;
	u8 *buf;
	int ret;

	buf = kmalloc(DIRBUF_SZ, GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	ret = hfs_item_get(sb, &key, buf, DIRBUF_SZ, &ilen);
	if (ret == -EOVERFLOW)
		ret = -EUCLEAN;
	if (!ret)
		ret = dent_find(buf, ilen, name, len, &pos, &esz, &de);
	if (!ret) {
		*ino = le64_to_cpu(de->ino);
		if (ftype)
			*ftype = de->ftype;
	}
	kfree(buf);
	return ret;
}

int hfs_find_dirent(struct super_block *sb, u64 dir, const unsigned char *name, unsigned int len, u64 *ino)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	int ret;

	down_read(&sbi->tree_lock);
	if (hfs_lc_find(sb, dir, (const char *)name, len, ino)) {
		ret = 0;
	} else {
		ret = dirent_get(sb, dir, name, len, ino, NULL);
		if (!ret && hfs_dirrm_hidden(sb, dir, (const char *)name, len))
			ret = -ENOENT;
	}
	up_read(&sbi->tree_lock);
	return ret;
}

/* tree_lock in scrittura */
int hfs_dirent_add(struct super_block *sb, u64 dir, const unsigned char *name, unsigned int len,
		      u64 ino, u8 ftype)
{
	struct hfs_key key = hfs_mkkey(dir, HFS_DIR_ENTRY_ITEM, hfs_name_hash((const char *)name, len));
	struct hfs_dir_entry de = { .ino = cpu_to_le64(ino), .ftype = ftype, .name_len = cpu_to_le16(len) };
	const struct hfs_dir_entry *x;
	u32 ilen = 0, pos, esz;
	u8 *buf;
	int ret;

	buf = kmalloc(DIRBUF_SZ, GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	ret = hfs_item_get(sb, &key, buf, DIRBUF_SZ, &ilen);
	if (ret == -ENOENT) {
		ilen = 0;
		ret = 0;
	} else if (ret == -EOVERFLOW) {
		ret = -EUCLEAN;
	}
	if (ret)
		goto out;
	if (ilen && !dent_find(buf, ilen, name, len, &pos, &esz, &x)) {
		ret = -EEXIST;
		goto out;
	}
	if (ilen + sizeof(de) + len > HFS_MAX_ITEM_DATA) {
		ret = -EMLINK;
		goto out;
	}
	memcpy(buf + ilen, &de, sizeof(de));
	memcpy(buf + ilen + sizeof(de), name, len);
	ilen += sizeof(de) + len;
	ret = hfs_item_replace(sb, &key, buf, ilen);
out:
	kfree(buf);
	return ret;
}

/*
 * La voce c'e'? *only: e' l'unico nome del suo elemento, cioe' tolto quello non ne restano con lo stesso hash.
 * tree_lock in lettura basta.
 */
static int dirent_peek(struct super_block *sb, u64 dir, const unsigned char *name, unsigned int len, bool *only)
{
	struct hfs_key key = hfs_mkkey(dir, HFS_DIR_ENTRY_ITEM, hfs_name_hash((const char *)name, len));
	const struct hfs_dir_entry *x;
	u32 ilen, pos, esz;
	u8 *buf;
	int ret;

	buf = kmalloc(DIRBUF_SZ, GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	ret = hfs_item_get(sb, &key, buf, DIRBUF_SZ, &ilen);
	if (!ret)
		ret = dent_find(buf, ilen, name, len, &pos, &esz, &x);
	if (!ret)
		*only = esz == ilen;
	kfree(buf);
	return ret;
}

/* *gone: e' sparito l'intero elemento, cioe' nella cartella non resta nessun nome con quell'hash. */
int hfs_dirent_del(struct super_block *sb, u64 dir, const unsigned char *name, unsigned int len, bool *gone)
{
	struct hfs_key key = hfs_mkkey(dir, HFS_DIR_ENTRY_ITEM, hfs_name_hash((const char *)name, len));
	const struct hfs_dir_entry *x;
	u32 ilen, pos, esz;
	u8 *buf;
	int ret;

	buf = kmalloc(DIRBUF_SZ, GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	ret = hfs_item_get(sb, &key, buf, DIRBUF_SZ, &ilen);
	if (ret == -EOVERFLOW)
		ret = -EUCLEAN;
	if (!ret)
		ret = dent_find(buf, ilen, name, len, &pos, &esz, &x);
	if (ret)
		goto out;
	*gone = esz == ilen;
	if (*gone) {
		ret = hfs_item_delete(sb, &key);
	} else {
		memmove(buf + pos, buf + pos + esz, ilen - pos - esz);
		ret = hfs_item_replace(sb, &key, buf, ilen - esz);
	}
out:
	kfree(buf);
	return ret;
}

/* ------------------------------------------------------------------ lookup / readdir */
static u64 name_hash(const struct qstr *q)
{
	return hfs_name_hash((const char *)q->name, q->len);
}

static struct dentry *hfs_lookup(struct inode *dir, struct dentry *dentry, unsigned int flags)
{
	struct inode *inode = NULL;
	u64 ino;
	int ret;

	if (dentry->d_name.len > HFS_MAX_NAME)
		return ERR_PTR(-ENAMETOOLONG);
	/* prima le creazioni in attesa: l'indice puo' essere stato caricato dall'albero che ancora non le ha */
	if (hfs_lc_any(dir->i_sb)) {
		struct hfs_sb_info *sbi = HFS_SB(dir->i_sb);
		bool pending;

		down_read(&sbi->tree_lock);
		pending = hfs_lc_find(dir->i_sb, dir->i_ino, (const char *)dentry->d_name.name, dentry->d_name.len, &ino);
		up_read(&sbi->tree_lock);
		if (pending) {
			inode = hfs_iget(dir->i_sb, ino);
			return IS_ERR(inode) ? ERR_CAST(inode) : d_splice_alias(inode, dentry);
		}
	}
	/* nome sicuramente assente per l'indice in memoria: senza tree_lock (dirindex.c) */
	if (hfs_didx_absent(dir, name_hash(&dentry->d_name), flags & LOOKUP_CREATE)) {
		if (hfs_didx_checking())
			WARN_ONCE(hfs_find_dirent(dir->i_sb, dir->i_ino, dentry->d_name.name, dentry->d_name.len, &ino) != -ENOENT,
				  "hyperfs: l'indice della cartella %lu ha perso un nome\n", dir->i_ino);
		return d_splice_alias(NULL, dentry);
	}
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

/* Toglie dalla copia di un elemento i nomi cancellati ma ancora nell'albero. Con lo stesso tree_lock della copia. */
static int drop_removed(struct super_block *sb, u64 dir, u8 *buf, u32 *len)
{
	u32 pos = 0;

	if (!atomic_read(&HFS_SB(sb)->rm_count))
		return 0;
	while (pos < *len) {
		const struct hfs_dir_entry *de;
		const char *n;
		u32 nlen, esz;
		int ret = dent_at(buf, *len, pos, &de, &n, &nlen, &esz);

		if (ret)
			return ret;
		if (hfs_dirrm_hidden(sb, dir, n, nlen)) {
			memmove(buf + pos, buf + pos + esz, *len - pos - esz);
			*len -= esz;
		} else {
			pos += esz;
		}
	}
	return 0;
}

/*
 * ctx->pos: 0 ".", 1 "..", altrimenti 2 + offset della chiave dell'elemento. Se piu' nomi
 * collidono nello stesso elemento (rarissimo), li emette tutti insieme; se il buffer finisce a
 * meta' alcuni nomi possono ripetersi.
 */
static int hfs_readdir(struct file *file, struct dir_context *ctx)
{
	struct inode *dir = file_inode(file);
	struct super_block *sb = dir->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u8 *buf;
	int ret = 0;

	if (!dir_emit_dots(file, ctx))
		return 0;
	if (hfs_lc_has_dir(sb, dir->i_ino)) {	/* create in attesa: nell'albero, poi si legge come sempre */
		ret = hfs_begin_meta(sb);
		if (ret)
			return ret;
		ret = hfs_lc_flush_dir(sb, dir->i_ino);
		if (ret)
			hfs_abort(sb, "file creati", ret);
		hfs_end(sb);
		if (ret)
			return ret;
	}
	buf = kmalloc(DIRBUF_SZ, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	for (;;) {
		struct hfs_cursor c;
		struct hfs_key want = hfs_mkkey(dir->i_ino, HFS_DIR_ENTRY_ITEM, ctx->pos - 2), key;
		const void *data;
		u32 len, pos = 0;

		/* un elemento alla volta con il lock, poi emissione senza lock */
		down_read(&sbi->tree_lock);
		hfs_cursor_init(&c, sb);
		ret = hfs_cursor_seek_ge(&c, &want);
		if (!ret)
			ret = hfs_cursor_item(&c, &key, &data, &len);
		if (!ret) {
			if (le64_to_cpu(key.objectid) != dir->i_ino || key.type != HFS_DIR_ENTRY_ITEM ||
			    len > DIRBUF_SZ)
				ret = len > DIRBUF_SZ ? -EUCLEAN : -ENOENT;
			else
				memcpy(buf, data, len);
		}
		hfs_cursor_release(&c);
		if (!ret)
			ret = drop_removed(sb, dir->i_ino, buf, &len);
		up_read(&sbi->tree_lock);
		if (ret == -ENOENT) {
			ctx->pos = LLONG_MAX;
			ret = 0;
			break;
		}
		if (ret)
			break;
		ctx->pos = le64_to_cpu(key.offset) + 2;
		for (;;) {
			const struct hfs_dir_entry *de;
			const char *n;
			u32 nlen, esz;

			ret = dent_at(buf, len, pos, &de, &n, &nlen, &esz);
			if (ret == -ENOENT) {
				ret = 0;
				break;
			}
			if (ret)
				goto out;
			if (!dir_emit(ctx, n, nlen, le64_to_cpu(de->ino), de->ftype))
				goto out;
			pos += esz;
		}
		ctx->pos = le64_to_cpu(key.offset) + 3;
	}
out:
	kfree(buf);
	return ret;
}

/* ------------------------------------------------------------------ creazione */
static void touch_dir(struct inode *dir)
{
	inode_set_mtime_to_ts(dir, inode_set_ctime_current(dir));
}

/*
 * Crea inode + voce di directory in una sola sezione sotto lock. Su errore l'albero in memoria
 * e' gia' modificato: si abbandona la transazione (il disco resta all'ultimo commit).
 */
/* Scarica le creazioni in attesa di una cartella, dentro una sezione di scrittura gia' aperta. */
static int flush_pending(struct super_block *sb, u64 dir)
{
	int ret = hfs_lc_flush_dir(sb, dir);

	if (ret)
		hfs_abort(sb, "file creati", ret);
	return ret;
}

/*
 * Creazione con la voce scritta dopo (lazycreate.c): tree_lock in lettura. -EAGAIN: si passa per la via diretta, con
 * *pinode com'era o gia' numerato (*numbered). Il nome e' assente per certo: l'indice non ne ha l'hash.
 */
static int create_later(struct inode *dir, struct dentry *dentry, struct inode **pinode, bool *numbered)
{
	struct super_block *sb = dir->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct inode *inode = *pinode;
	struct hfs_deferred *di, *dd;
	struct hfs_lc *e;
	int ret = -EAGAIN;

	if (!hfs_didx_absent(dir, name_hash(&dentry->d_name), true))
		return -EAGAIN;
	e = hfs_lc_new(dir->i_ino, (const char *)dentry->d_name.name, dentry->d_name.len);
	if (!e)
		return -EAGAIN;
	if (hfs_lc_full(sb) && !hfs_begin_meta(sb)) {	/* contropressione */
		int err = hfs_lc_flush_section(sb);

		if (err)
			hfs_abort(sb, "file creati", err);
		hfs_end(sb);
	}
	down_read(&sbi->tree_lock);
	if (sbi->aborted || !sbi->rw_ready || sb_rdonly(sb))
		goto out;
	dd = hfs_defer_reserve(sb, dir->i_ino);
	if (!dd)
		goto out;
	inode = hfs_new_inode(inode);
	if (IS_ERR(inode)) {
		*pinode = NULL;
		ret = PTR_ERR(inode);
		goto out;
	}
	*numbered = true;
	di = hfs_defer_reserve(sb, inode->i_ino);
	if (!di)
		goto out;
	hfs_lc_add(sb, e, inode->i_ino, HFS_FT_REG);
	e = NULL;
	touch_dir(dir);
	hfs_defer_set_new(inode, di);
	hfs_defer_set_item(dir, dd);
	insert_inode_hash(inode);
	ret = 0;
out:
	up_read(&sbi->tree_lock);
	kfree(e);
	return ret;
}

static int hfs_create_node(struct inode *dir, struct dentry *dentry, umode_t mode, dev_t rdev,
			   const char *symname, struct inode **out)
{
	struct super_block *sb = dir->i_sb;
	struct inode *inode;
	struct posix_acl *def_acl, *acl;
	struct hfs_dirindex *didx = NULL;
	size_t slen = symname ? strlen(symname) : 0;
	bool numbered = false;
	int ret;

	if (dentry->d_name.len > HFS_MAX_NAME)
		return -ENAMETOOLONG;
	if (symname && slen >= HFS_MAX_SYMLINK + 1)
		return -ENAMETOOLONG;
	/* fuori dalla transazione (legge l'ACL della cartella); applica anche la umask */
	ret = posix_acl_create(dir, &mode, &def_acl, &acl);
	if (ret)
		return ret;
	if (S_ISDIR(mode))
		didx = hfs_didx_new();	/* cartella nuova: indice vuoto e completo (fuori dalla transazione) */
	inode = hfs_alloc_vfs_inode(dir, mode, rdev);
	if (!inode) {
		ret = -ENOMEM;
		goto out_acl;
	}
	if (hfs_lc_on() && S_ISREG(mode) && !def_acl && !acl) {
		ret = create_later(dir, dentry, &inode, &numbered);
		if (!ret) {
			set_cached_acl(inode, ACL_TYPE_DEFAULT, NULL);
			set_cached_acl(inode, ACL_TYPE_ACCESS, NULL);
			goto done;
		}
		if (ret != -EAGAIN)
			goto out_acl;
	}
	ret = hfs_begin(sb);
	if (ret) {
		if (numbered)
			clear_nlink(inode);	/* la quota e' gia' addebitata: l'eliminazione la rende */
		iput(inode);
		goto out_acl;
	}
	if (!numbered)
		inode = hfs_new_inode(inode);
	if (IS_ERR(inode)) {
		hfs_end(sb);
		ret = PTR_ERR(inode);
		goto out_acl;
	}
	if (symname) {
		struct hfs_file_extent *fe;
		struct hfs_key k = hfs_mkkey(inode->i_ino, HFS_FILE_EXTENT_ITEM, 0);
		u8 *buf = kzalloc(sizeof(*fe) + slen, GFP_NOFS);
		char *tgt = kmemdup_nul(symname, slen, GFP_NOFS);

		if (!buf || !tgt) {
			kfree(buf);
			kfree(tgt);
			ret = -ENOMEM;
			goto fail_inode;
		}
		fe = (void *)buf;
		fe->kind = HFS_EXT_INLINE;
		fe->len = cpu_to_le64(slen);
		memcpy(buf + sizeof(*fe), symname, slen);
		ret = hfs_item_insert(sb, &k, buf, sizeof(*fe) + slen);
		kfree(buf);
		if (ret) {
			kfree(tgt);
			goto fail_abort;
		}
		inode->i_link = tgt;
		i_size_write(inode, slen);
		HFS_I(inode)->leaf_type = HFS_LEAF_INLINE;
	}
	ret = hfs_update_inode(inode);
	if (!ret)
		ret = hfs_dirent_add(sb, dir->i_ino, dentry->d_name.name, dentry->d_name.len, inode->i_ino,
				 S_ISDIR(mode) ? HFS_FT_DIR : S_ISLNK(mode) ? HFS_FT_LNK : S_ISREG(mode) ? HFS_FT_REG :
				 S_ISCHR(mode) ? HFS_FT_CHR : S_ISBLK(mode) ? HFS_FT_BLK : S_ISFIFO(mode) ? HFS_FT_FIFO :
				 HFS_FT_SOCK);
	if (ret == -EEXIST || ret == -EMLINK) {
		/* nulla di valido e' stato scritto per la voce: togli l'inode appena inserito */
		struct hfs_key k = hfs_mkkey(inode->i_ino, HFS_INODE_ITEM, 0);

		if (hfs_item_delete(sb, &k))
			goto fail_abort;
		if (symname) {
			u64 freed;

			if (hfs_truncate_extents(sb, inode->i_ino, 0, &freed))
				goto fail_abort;
		}
		goto fail_inode;
	}
	if (ret)
		goto fail_abort;
	if (S_ISDIR(mode)) {
		inc_nlink(dir);
		hfs_note_parent(sb, inode->i_ino, dir->i_ino);
	}
	touch_dir(dir);
	ret = hfs_update_inode_later(dir);
	if (ret)
		goto fail_abort;
	if (def_acl) {
		ret = hfs_acl_write_locked(inode, def_acl, ACL_TYPE_DEFAULT);
		if (ret)
			goto fail_abort;
	}
	if (acl) {
		ret = hfs_acl_write_locked(inode, acl, ACL_TYPE_ACCESS);
		if (ret)
			goto fail_abort;
	}
	if (!S_ISLNK(mode)) {
		set_cached_acl(inode, ACL_TYPE_DEFAULT, def_acl);
		set_cached_acl(inode, ACL_TYPE_ACCESS, acl);
	}
	insert_inode_hash(inode);
	hfs_end(sb);
done:
	hfs_didx_add(dir, name_hash(&dentry->d_name));
	hfs_didx_attach(inode, didx);
	didx = NULL;
	d_instantiate(dentry, inode);
	*out = inode;
	ret = 0;
	goto out_acl;
fail_abort:
	hfs_abort(sb, "creazione", ret);
fail_inode:
	clear_nlink(inode);
	hfs_end(sb);
	iput(inode);
out_acl:
	hfs_didx_free(didx);
	posix_acl_release(def_acl);
	posix_acl_release(acl);
	return ret;
}

static int hfs_create(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, umode_t mode, bool excl)
{
	struct inode *inode;

	return hfs_create_node(dir, dentry, S_IFREG | mode, 0, NULL, &inode);
}

static struct dentry *hfs_mkdir(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, umode_t mode)
{
	struct inode *inode;

	return ERR_PTR(hfs_create_node(dir, dentry, S_IFDIR | mode, 0, NULL, &inode));
}

static int hfs_mknod(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, umode_t mode, dev_t rdev)
{
	struct inode *inode;

	if (!S_ISCHR(mode) && !S_ISBLK(mode) && !S_ISFIFO(mode) && !S_ISSOCK(mode))
		return -EINVAL;
	return hfs_create_node(dir, dentry, mode, rdev, NULL, &inode);
}

static int hfs_symlink(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, const char *target)
{
	struct inode *inode;

	return hfs_create_node(dir, dentry, S_IFLNK | 0777, 0, target, &inode);
}

/* ------------------------------------------------------------------ link / unlink / rmdir */
static int hfs_link(struct dentry *old, struct inode *dir, struct dentry *new)
{
	struct inode *inode = d_inode(old);
	struct super_block *sb = dir->i_sb;
	int ret;

	if (new->d_name.len > HFS_MAX_NAME)
		return -ENAMETOOLONG;
	ret = hfs_begin(sb);
	if (ret)
		return ret;
	ret = hfs_dirent_add(sb, dir->i_ino, new->d_name.name, new->d_name.len, inode->i_ino,
			 S_ISLNK(inode->i_mode) ? HFS_FT_LNK : S_ISREG(inode->i_mode) ? HFS_FT_REG :
			 S_ISCHR(inode->i_mode) ? HFS_FT_CHR : S_ISBLK(inode->i_mode) ? HFS_FT_BLK :
			 S_ISFIFO(inode->i_mode) ? HFS_FT_FIFO : HFS_FT_SOCK);
	if (ret) {
		if (ret != -EEXIST && ret != -EMLINK)
			hfs_abort(sb, "link", ret);
		hfs_end(sb);
		return ret;
	}
	inc_nlink(inode);
	inode_set_ctime_current(inode);
	touch_dir(dir);
	ret = hfs_update_inode(inode);
	if (!ret)
		ret = hfs_update_inode_later(dir);
	if (ret)
		hfs_abort(sb, "link", ret);
	hfs_end(sb);
	if (!ret) {
		hfs_didx_add(dir, name_hash(&new->d_name));
		ihold(inode);
		d_instantiate(new, inode);
	}
	return ret;
}

/*
 * unlink senza modificare l'albero (dirrm.c): tree_lock in lettura, la voce si toglie dopo. -EAGAIN: non si puo' rinviare,
 * si passa per la via diretta.
 */
static int unlink_later(struct inode *dir, struct dentry *dentry)
{
	struct inode *inode = d_inode(dentry);
	struct super_block *sb = dir->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_deferred *di, *dd;
	struct hfs_dirrm *e;
	bool only = false;
	int ret = -EAGAIN;

	e = hfs_dirrm_new(dir->i_ino, (const char *)dentry->d_name.name, dentry->d_name.len);
	if (!e)
		return -EAGAIN;
	down_read(&sbi->tree_lock);
	if (sbi->aborted || !sbi->rw_ready || sb_rdonly(sb))
		goto out;
	di = hfs_defer_reserve(sb, inode->i_ino);
	dd = di ? hfs_defer_reserve(sb, dir->i_ino) : NULL;
	if (!dd || dirent_peek(sb, dir->i_ino, dentry->d_name.name, dentry->d_name.len, &only) || !hfs_dirrm_add(sb, e))
		goto out;
	e = NULL;
	inode_set_ctime_current(inode);
	drop_nlink(inode);
	touch_dir(dir);
	hfs_defer_set_item(inode, di);
	hfs_defer_set_item(dir, dd);
	ret = 0;
out:
	up_read(&sbi->tree_lock);
	kfree(e);
	if (!ret && only)
		hfs_didx_del(dir, name_hash(&dentry->d_name));
	return ret;
}

/*
 * unlink di un file la cui voce non e' ancora nell'albero: si toglie dalla coda, tree_lock in lettura. -EAGAIN: non era in
 * attesa, o non si puo' differire (la via diretta scarica la cartella e poi toglie).
 */
static int unlink_pending(struct inode *dir, struct dentry *dentry)
{
	struct inode *inode = d_inode(dentry);
	struct super_block *sb = dir->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	const char *name = (const char *)dentry->d_name.name;
	struct hfs_deferred *di, *dd;
	bool hash_left = true, only = false;
	int ret = -EAGAIN;
	u64 ino;

	down_read(&sbi->tree_lock);
	if (sbi->aborted || !sbi->rw_ready || sb_rdonly(sb) || !hfs_lc_find(sb, dir->i_ino, name, dentry->d_name.len, &ino))
		goto out;
	di = hfs_defer_reserve(sb, inode->i_ino);
	dd = di ? hfs_defer_reserve(sb, dir->i_ino) : NULL;
	if (!dd || !hfs_lc_remove(sb, dir->i_ino, name, dentry->d_name.len, &hash_left))
		goto out;
	inode_set_ctime_current(inode);
	drop_nlink(inode);
	touch_dir(dir);
	hfs_defer_set_item(inode, di);
	hfs_defer_set_item(dir, dd);
	/* l'hash esce dall'indice solo se non lo ha nessun altro nome, in coda o nell'albero */
	if (!hash_left) {
		struct hfs_key k = hfs_mkkey(dir->i_ino, HFS_DIR_ENTRY_ITEM, name_hash(&dentry->d_name));
		u32 ilen;
		u8 first;

		only = hfs_item_get(sb, &k, &first, sizeof(first), &ilen) == -ENOENT;
	}
	ret = 0;
out:
	up_read(&sbi->tree_lock);
	if (!ret && only)
		hfs_didx_del(dir, name_hash(&dentry->d_name));
	return ret;
}

static int hfs_unlink(struct inode *dir, struct dentry *dentry)
{
	struct inode *inode = d_inode(dentry);
	struct super_block *sb = dir->i_sb;
	bool gone = false;
	uint mode;
	int ret;

	if (hfs_lc_any(sb)) {
		ret = unlink_pending(dir, dentry);
		if (ret != -EAGAIN)
			return ret;
	}
	/* lock libero: si toglie subito (costa meno). Occupato: si rinvia, insieme agli altri lettori (dirrm.c). */
	mode = hfs_dirrm_mode();
	ret = mode == 0 ? hfs_begin_free(sb) : mode == 1 && hfs_dirrm_short(sb) ? hfs_trybegin_free(sb) : -EBUSY;
	if (ret == -EBUSY) {
		ret = unlink_later(dir, dentry);
		if (ret != -EAGAIN)
			return ret;
		ret = hfs_begin_free(sb);
	}
	if (ret)
		return ret;
	ret = flush_pending(sb, dir->i_ino);
	if (!ret)
		ret = hfs_dirent_del(sb, dir->i_ino, dentry->d_name.name, dentry->d_name.len, &gone);
	if (!ret) {
		inode_set_ctime_current(inode);
		drop_nlink(inode);
		touch_dir(dir);
		/* anche l'inode tolto si scrive al commit: una discesa in meno sotto lock (l'eliminazione pigra lo dimentica) */
		ret = hfs_update_inode_later(inode);
		if (!ret)
			ret = hfs_update_inode_later(dir);
	}
	if (ret)
		hfs_abort(sb, "unlink", ret);
	hfs_end(sb);
	if (!ret && gone)
		hfs_didx_del(dir, name_hash(&dentry->d_name));
	return ret;
}

static bool dir_is_empty(struct inode *dir)
{
	struct hfs_sb_info *sbi = HFS_SB(dir->i_sb);
	struct hfs_cursor c;
	struct hfs_key key, want = hfs_mkkey(dir->i_ino, HFS_DIR_ENTRY_ITEM, 0);
	bool empty;
	int ret;

	hfs_cursor_init(&c, dir->i_sb);
	ret = hfs_cursor_seek_ge(&c, &want);
	if (!ret)
		ret = hfs_cursor_item(&c, &key, NULL, NULL);
	empty = ret == -ENOENT ||
		(!ret && (le64_to_cpu(key.objectid) != dir->i_ino || key.type != HFS_DIR_ENTRY_ITEM));
	hfs_cursor_release(&c);
	(void)sbi;
	return empty;
}

static int hfs_rmdir(struct inode *dir, struct dentry *dentry)
{
	struct inode *inode = d_inode(dentry);
	struct super_block *sb = dir->i_sb;
	bool gone = false;
	int ret;

	ret = hfs_begin_free(sb);
	if (ret)
		return ret;
	ret = flush_pending(sb, inode->i_ino);
	if (ret) {
		hfs_end(sb);
		return ret;
	}
	if (!dir_is_empty(inode)) {
		hfs_end(sb);
		return -ENOTEMPTY;
	}
	ret = hfs_dirent_del(sb, dir->i_ino, dentry->d_name.name, dentry->d_name.len, &gone);
	if (!ret) {
		clear_nlink(inode);
		inode_set_ctime_current(inode);
		drop_nlink(dir);
		touch_dir(dir);
		hfs_note_parent(sb, inode->i_ino, 0);
		ret = hfs_update_inode(inode);
		if (!ret)
			ret = hfs_update_inode_later(dir);
	}
	if (ret)
		hfs_abort(sb, "rmdir", ret);
	hfs_end(sb);
	if (!ret && gone)
		hfs_didx_del(dir, name_hash(&dentry->d_name));
	return ret;
}

static u8 ftype_of(struct inode *inode)
{
	umode_t m = inode->i_mode;

	return S_ISDIR(m) ? HFS_FT_DIR : S_ISREG(m) ? HFS_FT_REG : S_ISLNK(m) ? HFS_FT_LNK :
	       S_ISCHR(m) ? HFS_FT_CHR : S_ISBLK(m) ? HFS_FT_BLK : S_ISFIFO(m) ? HFS_FT_FIFO : HFS_FT_SOCK;
}

static int hfs_rename(struct mnt_idmap *idmap, struct inode *old_dir, struct dentry *old_dentry,
		      struct inode *new_dir, struct dentry *new_dentry, unsigned int flags)
{
	struct inode *inode = d_inode(old_dentry);
	struct inode *target = d_inode(new_dentry);
	struct super_block *sb = old_dir->i_sb;
	bool dir_move = S_ISDIR(inode->i_mode);
	bool target_gone, old_gone = false;
	int ret;

	if (flags & ~RENAME_NOREPLACE)
		return -EINVAL;
	if (new_dentry->d_name.len > HFS_MAX_NAME)
		return -ENAMETOOLONG;
	ret = hfs_begin(sb);
	if (ret)
		return ret;
	ret = flush_pending(sb, old_dir->i_ino);
	if (!ret)
		ret = flush_pending(sb, new_dir->i_ino);
	if (!ret && target && S_ISDIR(target->i_mode))
		ret = flush_pending(sb, target->i_ino);
	if (ret) {
		hfs_end(sb);
		return ret;
	}
	if (target) {
		if (S_ISDIR(target->i_mode) && !dir_is_empty(target)) {
			hfs_end(sb);
			return -ENOTEMPTY;
		}
		ret = hfs_dirent_del(sb, new_dir->i_ino, new_dentry->d_name.name, new_dentry->d_name.len, &target_gone);
		if (ret)
			goto fail;
		if (S_ISDIR(target->i_mode)) {
			clear_nlink(target);
			drop_nlink(new_dir);
			hfs_note_parent(sb, target->i_ino, 0);
		} else {
			drop_nlink(target);
		}
		inode_set_ctime_current(target);
		ret = hfs_update_inode(target);
		if (ret)
			goto fail;
	}
	ret = hfs_dirent_del(sb, old_dir->i_ino, old_dentry->d_name.name, old_dentry->d_name.len, &old_gone);
	if (ret)
		goto fail;
	ret = hfs_dirent_add(sb, new_dir->i_ino, new_dentry->d_name.name, new_dentry->d_name.len,
			 inode->i_ino, ftype_of(inode));
	if (ret)
		goto fail;
	if (dir_move && old_dir != new_dir) {
		drop_nlink(old_dir);
		inc_nlink(new_dir);
		hfs_note_parent(sb, inode->i_ino, new_dir->i_ino);
	}
	inode_set_ctime_current(inode);
	touch_dir(old_dir);
	if (new_dir != old_dir)
		touch_dir(new_dir);
	ret = hfs_update_inode(inode);
	if (!ret)
		ret = hfs_update_inode_later(old_dir);
	if (!ret && new_dir != old_dir)
		ret = hfs_update_inode_later(new_dir);
	if (!ret && target && S_ISDIR(target->i_mode) && new_dir == old_dir)
		ret = hfs_update_inode_later(new_dir);
	if (!ret && target && S_ISDIR(target->i_mode) && new_dir != old_dir)
		ret = hfs_update_inode_later(new_dir);
fail:
	if (ret)
		hfs_abort(sb, "rename", ret);
	hfs_end(sb);
	if (!ret) {
		/* prima si toglie, poi si aggiunge: vecchio e nuovo nome possono avere lo stesso hash */
		if (old_gone)
			hfs_didx_del(old_dir, name_hash(&old_dentry->d_name));
		hfs_didx_add(new_dir, name_hash(&new_dentry->d_name));
	}
	return ret;
}

const struct inode_operations hfs_dir_iops = {
	.lookup		= hfs_lookup,
	.create		= hfs_create,
	.mkdir		= hfs_mkdir,
	.mknod		= hfs_mknod,
	.symlink	= hfs_symlink,
	.link		= hfs_link,
	.unlink		= hfs_unlink,
	.rmdir		= hfs_rmdir,
	.rename		= hfs_rename,
	.setattr	= hfs_setattr,
	.listxattr	= hfs_listxattr,
	.get_inode_acl	= hfs_get_inode_acl,
	.set_acl	= hfs_set_acl,
};

const struct file_operations hfs_dir_fops = {
	.llseek		= generic_file_llseek,
	.read		= generic_read_dir,
	.iterate_shared	= hfs_readdir,
	.fsync		= hfs_fsync,
	.unlocked_ioctl	= hfs_ioctl,
	.compat_ioctl	= hfs_ioctl,
};

const struct inode_operations hfs_symlink_iops = {
	.get_link	= simple_get_link,
	.setattr	= hfs_setattr,
	.listxattr	= hfs_listxattr,
};

const struct inode_operations hfs_special_iops = {
	.setattr	= hfs_setattr,
	.listxattr	= hfs_listxattr,
	.get_inode_acl	= hfs_get_inode_acl,
	.set_acl	= hfs_set_acl,
};
