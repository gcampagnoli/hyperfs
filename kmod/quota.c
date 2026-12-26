// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Quote per utente e gruppo (F27).
 *
 * L'uso (blocchi logici = dimensione dei file regolari arrotondata al blocco, e numero di inode) NON sta su disco: si
 * ricostruisce al montaggio rw dalla scansione che gia' visita tutti gli elementi, quindi non puo' divergere. Su disco ci
 * sono solo i limiti (item QUOTA). La dimensione logica e non lo spazio fisico: compressione e deduplica non regalano
 * quota, e un file PACKED pesa come il suo contenuto. Il limite hard rifiuta (EDQUOT), il soft e' superabile per un
 * periodo di grazia (parametro quota_grace_s), che riparte al rimontaggio. Chi ha CAP_SYS_RESOURCE non e' limitato.
 */
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/cred.h>
#include <linux/capability.h>
#include <linux/moduleparam.h>
#include <linux/timekeeping.h>
#include <linux/slab.h>
#include "hyperfs.h"

static unsigned int quota_grace_s = 7 * 24 * 3600;
module_param(quota_grace_s, uint, 0644);
MODULE_PARM_DESC(quota_grace_s, "secondi di grazia oltre il limite soft delle quote (predefinito 7 giorni)");

struct hfs_qent {
	u64 blk, ino;
	u64 bsoft, bhard, isoft, ihard;		/* 0 = illimitato; blocchi da 4 KiB */
	time64_t bsince, isince;		/* primo superamento del soft (0 = sotto) */
};

#define QKEY(kind, id) (((unsigned long)(kind) << 32) | (u32)(id))

static struct hfs_qent *qget(struct hfs_sb_info *sbi, u32 kind, u32 id, bool create)
{
	struct hfs_qent *q = xa_load(&sbi->quotas, QKEY(kind, id));

	if (q || !create)
		return q;
	q = kzalloc(sizeof(*q), GFP_NOFS);
	if (!q)
		return NULL;
	if (xa_insert(&sbi->quotas, QKEY(kind, id), q, GFP_NOFS)) {
		kfree(q);
		return xa_load(&sbi->quotas, QKEY(kind, id));
	}
	return q;
}

u64 hfs_quota_blocks(struct inode *inode)
{
	return S_ISREG(inode->i_mode) ? DIV_ROUND_UP_ULL((u64)i_size_read(inode), HFS_BLOCK_SIZE) : 0;
}

/* Aggiunge (o toglie) senza controlli: scansione del montaggio, riconciliazione, rilascio. */
void hfs_quota_account(struct super_block *sb, u32 uid, u32 gid, s64 dblk, s64 dino)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u32 ids[2] = { uid, gid };
	struct hfs_qent *q;
	int k;

	mutex_lock(&sbi->qlock);
	for (k = 0; k < 2; k++) {
		q = qget(sbi, k, ids[k], true);
		if (!q)
			continue;
		q->blk = dblk < 0 && q->blk < (u64)-dblk ? 0 : q->blk + dblk;
		q->ino = dino < 0 && q->ino < (u64)-dino ? 0 : q->ino + dino;
		if (!q->bsoft || q->blk <= q->bsoft)
			q->bsince = 0;
		if (!q->isoft || q->ino <= q->isoft)
			q->isince = 0;
	}
	mutex_unlock(&sbi->qlock);
}

static int qcheck(u64 used, u64 add, u64 soft, u64 hard, time64_t *since)
{
	u64 nu = used + add;

	if (!add)
		return 0;
	if (hard && nu > hard)
		return -EDQUOT;
	if (soft && nu > soft) {
		time64_t now = ktime_get_seconds();

		if (!*since)
			*since = now ?: 1;
		else if (now - *since >= READ_ONCE(quota_grace_s))
			return -EDQUOT;
	}
	return 0;
}

/*
 * Controlla e addebita in un colpo (utente e gruppo): o entrambi o nessuno. 'uid'/'gid' a (u32)-1 = non interessato.
 */
int hfs_quota_charge(struct super_block *sb, u32 uid, u32 gid, u64 dblk, u64 dino)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	bool limited = !capable(CAP_SYS_RESOURCE);
	u32 ids[2] = { uid, gid };
	struct hfs_qent *q[2] = { NULL, NULL };
	int k, ret = 0;

	mutex_lock(&sbi->qlock);
	for (k = 0; k < 2; k++) {
		if (ids[k] == (u32)-1)
			continue;
		q[k] = qget(sbi, k, ids[k], true);
		if (!q[k]) {
			ret = -ENOMEM;
			goto out;
		}
		if (limited) {
			ret = qcheck(q[k]->blk, dblk, q[k]->bsoft, q[k]->bhard, &q[k]->bsince);
			if (!ret)
				ret = qcheck(q[k]->ino, dino, q[k]->isoft, q[k]->ihard, &q[k]->isince);
			if (ret) {
				sbi->st_quota_fail++;
				goto out;
			}
		}
	}
	for (k = 0; k < 2; k++)
		if (q[k]) {
			q[k]->blk += dblk;
			q[k]->ino += dino;
		}
out:
	mutex_unlock(&sbi->qlock);
	return ret;
}

/* Riporta il contabilizzato allo stato vero dell'inode (dimensione e proprietario). Senza controlli. */
void hfs_quota_sync(struct inode *inode)
{
	struct hfs_inode_info *hi = HFS_I(inode);
	u64 nb = hfs_quota_blocks(inode);
	u32 uid = i_uid_read(inode), gid = i_gid_read(inode);

	if (!hi->q_counted || !HFS_SB(inode->i_sb)->rw_ready)
		return;
	if (hi->q_uid != uid || hi->q_gid != gid) {
		hfs_quota_account(inode->i_sb, hi->q_uid, hi->q_gid, -(s64)hi->q_blk, -1);
		hfs_quota_account(inode->i_sb, uid, gid, nb, 1);
		hi->q_uid = uid;
		hi->q_gid = gid;
	} else if (nb != hi->q_blk) {
		hfs_quota_account(inode->i_sb, uid, gid, (s64)nb - (s64)hi->q_blk, 0);
	}
	hi->q_blk = nb;
}

/* Il file sta per crescere fino a 'newsize': controlla e addebita (con i_rwsem tenuto). */
int hfs_quota_grow(struct inode *inode, u64 newsize)
{
	struct hfs_inode_info *hi = HFS_I(inode);
	u64 nb = DIV_ROUND_UP_ULL(newsize, HFS_BLOCK_SIZE);
	int ret;

	if (!hi->q_counted || !S_ISREG(inode->i_mode) || nb <= hi->q_blk)
		return 0;
	ret = hfs_quota_charge(inode->i_sb, hi->q_uid, hi->q_gid, nb - hi->q_blk, 0);
	if (!ret)
		hi->q_blk = nb;
	return ret;
}

/* Cambio di proprietario: il nuovo deve poter ricevere blocchi e inode, il vecchio li restituisce. */
int hfs_quota_chown(struct inode *inode, u32 uid, u32 gid)
{
	struct hfs_inode_info *hi = HFS_I(inode);
	u32 nu = uid == hi->q_uid ? (u32)-1 : uid;
	u32 ng = gid == hi->q_gid ? (u32)-1 : gid;
	int ret;

	if (!hi->q_counted || (nu == (u32)-1 && ng == (u32)-1))
		return 0;
	ret = hfs_quota_charge(inode->i_sb, nu, ng, hi->q_blk, 1);
	if (ret)
		return ret;
	/* solo il lato che cambia restituisce */
	hfs_quota_account(inode->i_sb, nu == (u32)-1 ? (u32)-1 : hi->q_uid, ng == (u32)-1 ? (u32)-1 : hi->q_gid,
			  -(s64)hi->q_blk, -1);
	hi->q_uid = uid;
	hi->q_gid = gid;
	return 0;
}

/* L'inode sta per essere eliminato (nlink 0). */
void hfs_quota_release(struct inode *inode)
{
	struct hfs_inode_info *hi = HFS_I(inode);

	if (!hi->q_counted || !HFS_SB(inode->i_sb)->rw_ready)
		return;
	hfs_quota_account(inode->i_sb, hi->q_uid, hi->q_gid, -(s64)hi->q_blk, -1);
	hi->q_counted = false;
}

/* Limiti letti dalla scansione del montaggio. */
int hfs_quota_load(struct super_block *sb, u32 kind, u32 id, const struct hfs_quota_item *it)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_qent *q;

	if (kind > 1)
		return -EUCLEAN;
	mutex_lock(&sbi->qlock);
	q = qget(sbi, kind, id, true);
	if (q) {
		q->bsoft = le64_to_cpu(it->blk_soft);
		q->bhard = le64_to_cpu(it->blk_hard);
		q->isoft = le64_to_cpu(it->ino_soft);
		q->ihard = le64_to_cpu(it->ino_hard);
	}
	mutex_unlock(&sbi->qlock);
	return q ? 0 : -ENOMEM;
}

void hfs_quota_free(struct hfs_sb_info *sbi)
{
	struct hfs_qent *q;
	unsigned long i;

	xa_for_each(&sbi->quotas, i, q)
		kfree(q);
	xa_destroy(&sbi->quotas);
}

static void qfill(const struct hfs_qent *q, u32 kind, u32 id, struct hfs_ioc_quota *o)
{
	time64_t now = ktime_get_seconds(), grace = READ_ONCE(quota_grace_s), since;

	memset(o, 0, sizeof(*o));
	o->kind = kind;
	o->id = id;
	if (!q)
		return;
	o->blk_used = q->blk;
	o->ino_used = q->ino;
	o->blk_soft = q->bsoft;
	o->blk_hard = q->bhard;
	o->ino_soft = q->isoft;
	o->ino_hard = q->ihard;
	since = q->bsince && (!q->isince || q->bsince < q->isince) ? q->bsince : q->isince;
	if (since)
		o->grace_left_s = now - since < grace ? grace - (now - since) : 0;
	o->over_soft = since != 0;
}

static int do_quota_set(struct super_block *sb, void __user *arg)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_ioc_quota a;
	struct hfs_quota_item it = {};
	struct hfs_key key;
	struct hfs_qent *q;
	bool none;
	int ret;

	if (copy_from_user(&a, arg, sizeof(a)))
		return -EFAULT;
	if (a.kind > 1 || a.id == (u32)-1 || (a.blk_hard && a.blk_soft > a.blk_hard) || (a.ino_hard && a.ino_soft > a.ino_hard))
		return -EINVAL;
	if (sb_rdonly(sb) || !sbi->rw_ready)
		return -EROFS;
	it.blk_soft = cpu_to_le64(a.blk_soft);
	it.blk_hard = cpu_to_le64(a.blk_hard);
	it.ino_soft = cpu_to_le64(a.ino_soft);
	it.ino_hard = cpu_to_le64(a.ino_hard);
	none = !a.blk_soft && !a.blk_hard && !a.ino_soft && !a.ino_hard;
	key = hfs_mkkey(HFS_CHUNK_OBJ, HFS_QUOTA_ITEM, QKEY(a.kind, a.id));
	ret = none ? hfs_begin_free(sb) : hfs_begin(sb);
	if (ret)
		return ret;
	if (none) {
		ret = hfs_item_delete(sb, &key);
		if (ret == -ENOENT)
			ret = 0;
	} else {
		ret = hfs_item_update(sb, &key, &it, sizeof(it));
		if (ret == -ENOENT)
			ret = hfs_item_insert(sb, &key, &it, sizeof(it));
		sbi->disk.feat_incompat |= cpu_to_le32(HFS_INCOMPAT_QUOTA);
	}
	if (ret)
		hfs_abort(sb, "limite di quota", ret);
	hfs_end(sb);
	if (ret)
		return ret;
	ret = hfs_commit(sb);
	if (ret)
		return ret;
	mutex_lock(&sbi->qlock);
	q = qget(sbi, a.kind, a.id, true);
	if (q) {
		q->bsoft = a.blk_soft;
		q->bhard = a.blk_hard;
		q->isoft = a.ino_soft;
		q->ihard = a.ino_hard;
		q->bsince = q->isince = 0;
	}
	mutex_unlock(&sbi->qlock);
	return q ? 0 : -ENOMEM;
}

/* GET: chiunque per se stesso (uid o gruppi propri); il resto e l'elenco solo all'amministratore. */
static int do_quota_get(struct super_block *sb, void __user *arg)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_ioc_quota a, o;

	if (copy_from_user(&a, arg, sizeof(a)))
		return -EFAULT;
	if (a.kind > 1)
		return -EINVAL;
	if (!capable(CAP_SYS_ADMIN) &&
	    (a.kind == 0 ? !uid_eq(current_fsuid(), make_kuid(current_user_ns(), a.id))
			 : !in_group_p(make_kgid(current_user_ns(), a.id))))
		return -EPERM;
	if (!sbi->rw_ready)
		return -EROFS;
	mutex_lock(&sbi->qlock);
	qfill(qget(sbi, a.kind, a.id, false), a.kind, a.id, &o);
	mutex_unlock(&sbi->qlock);
	return copy_to_user(arg, &o, sizeof(o)) ? -EFAULT : 0;
}

static int do_quota_list(struct super_block *sb, void __user *arg)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_ioc_quota_list l;
	struct hfs_ioc_quota *out;
	struct hfs_qent *q;
	unsigned long i;
	u32 n = 0, total = 0;
	int ret = 0;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (copy_from_user(&l, arg, sizeof(l)))
		return -EFAULT;
	if (l.max > 65536)
		return -EINVAL;
	if (!sbi->rw_ready)
		return -EROFS;
	out = kvcalloc(l.max ?: 1, sizeof(*out), GFP_KERNEL);
	if (!out)
		return -ENOMEM;
	mutex_lock(&sbi->qlock);
	xa_for_each(&sbi->quotas, i, q) {
		if (!q->blk && !q->ino && !q->bsoft && !q->bhard && !q->isoft && !q->ihard)
			continue;
		if (n < l.max)
			qfill(q, (u32)(i >> 32), (u32)i, &out[n++]);
		total++;
	}
	mutex_unlock(&sbi->qlock);
	l.nret = n;
	l.total = total;
	if (copy_to_user(u64_to_user_ptr(l.buf), out, n * sizeof(*out)) || copy_to_user(arg, &l, sizeof(l)))
		ret = -EFAULT;
	kvfree(out);
	return ret;
}

long hfs_quota_ioctl(struct super_block *sb, unsigned int cmd, void __user *arg)
{
	switch (cmd) {
	case HYPERFS_IOC_QUOTA_SET:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		return do_quota_set(sb, arg);
	case HYPERFS_IOC_QUOTA_GET:
		return do_quota_get(sb, arg);
	case HYPERFS_IOC_QUOTA_LIST:
		return do_quota_list(sb, arg);
	}
	return -ENOTTY;
}
