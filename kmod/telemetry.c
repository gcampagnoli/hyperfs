// SPDX-License-Identifier: GPL-2.0-or-later
/* HyperFS: telemetria (anello di eventi, contatori per inode) e ioctl per l'orchestratore. */
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/uaccess.h>
#include <linux/capability.h>
#include <linux/highmem.h>
#include <linux/pagemap.h>
#include <linux/sched.h>
#include <linux/timekeeping.h>
#include <linux/mount.h>
#include "hyperfs.h"

/* Aggiorna al piu' ogni 30 s la scrittura su disco dei contatori di un inode che si e' solo letto. */
#define HFS_STATS_PERIOD	(30 * HZ)

static u32 comm_hash(void)
{
	const char *p = current->comm;
	u32 h = 2166136261u;

	for (; *p; p++)
		h = (h ^ (u8)*p) * 16777619u;
	return h;
}

void hfs_free_ring(struct hfs_sb_info *sbi)
{
	kvfree(sbi->ring);
	sbi->ring = NULL;
}

void hfs_tele(struct inode *inode, u16 type, u64 off, u32 len)
{
	struct hfs_sb_info *sbi = HFS_SB(inode->i_sb);
	struct hfs_event ev;
	unsigned long fl;

	if (!READ_ONCE(sbi->tele_on))
		return;
	ev.ns = ktime_get_ns();
	ev.ino = inode->i_ino;
	ev.gen = HFS_I(inode)->gen;
	ev.off = off;
	ev.len = len;
	ev.pid = task_tgid_nr(current);
	ev.comm_hash = comm_hash();
	ev.type = type;
	ev.flags = 0;
	spin_lock_irqsave(&sbi->ev_lock, fl);
	if (sbi->ring) {
		ev.seq = sbi->ev_head;
		sbi->ring[sbi->ev_head % HFS_RING_ENTRIES] = ev;
		sbi->ev_head++;
	}
	spin_unlock_irqrestore(&sbi->ev_lock, fl);
}

void hfs_stat_add(struct inode *inode, int idx, u64 n)
{
	atomic64_add(n, &HFS_I(inode)->st[idx]);
}

/* Registra un accesso (lettura o scrittura) e, ogni tanto, segna l'inode da persistere. */
void hfs_stats_touch(struct inode *inode, bool write)
{
	struct hfs_inode_info *hi = HFS_I(inode);
	u64 now = ktime_get_real_ns();

	atomic64_set(&hi->st[ST_ATIME], now);
	if (write)
		atomic64_set(&hi->st[ST_WTIME], now);
	if (sb_rdonly(inode->i_sb))
		return;
	if (!atomic_xchg(&hi->st_dirty, 1) ||
	    time_after(jiffies, hi->st_persisted + HFS_STATS_PERIOD))
		__mark_inode_dirty(inode, I_DIRTY_SYNC);
}

void hfs_stats_load(struct inode *inode)
{
	struct hfs_key key = hfs_mkkey(inode->i_ino, HFS_STATS_ITEM, 0);
	struct hfs_stats_item d;
	struct hfs_inode_info *hi = HFS_I(inode);
	u32 len;

	if (!hfs_defer_get_stats(inode->i_sb, inode->i_ino, &d) &&
	    (hfs_item_get(inode->i_sb, &key, &d, sizeof(d), &len) || len != sizeof(d)))
		return;
	atomic64_set(&hi->st[ST_READS], le64_to_cpu(d.reads));
	atomic64_set(&hi->st[ST_WRITES], le64_to_cpu(d.writes));
	atomic64_set(&hi->st[ST_OPENS], le64_to_cpu(d.opens));
	atomic64_set(&hi->st[ST_EXECS], le64_to_cpu(d.execs));
	atomic64_set(&hi->st[ST_BYTES_R], le64_to_cpu(d.bytes_read));
	atomic64_set(&hi->st[ST_BYTES_W], le64_to_cpu(d.bytes_written));
	atomic64_set(&hi->st[ST_DISK_READS], le64_to_cpu(d.disk_reads));
	atomic64_set(&hi->st[ST_ATIME], le64_to_cpu(d.last_access_ns));
	atomic64_set(&hi->st[ST_WTIME], le64_to_cpu(d.last_write_ns));
}

bool hfs_stats_take(struct inode *inode, struct hfs_stats_item *d)
{
	struct hfs_inode_info *hi = HFS_I(inode);

	if (!atomic_xchg(&hi->st_dirty, 0))
		return false;
	hi->st_persisted = jiffies;
	d->reads = cpu_to_le64(atomic64_read(&hi->st[ST_READS]));
	d->writes = cpu_to_le64(atomic64_read(&hi->st[ST_WRITES]));
	d->opens = cpu_to_le64(atomic64_read(&hi->st[ST_OPENS]));
	d->execs = cpu_to_le64(atomic64_read(&hi->st[ST_EXECS]));
	d->bytes_read = cpu_to_le64(atomic64_read(&hi->st[ST_BYTES_R]));
	d->bytes_written = cpu_to_le64(atomic64_read(&hi->st[ST_BYTES_W]));
	d->disk_reads = cpu_to_le64(atomic64_read(&hi->st[ST_DISK_READS]));
	d->last_access_ns = cpu_to_le64(atomic64_read(&hi->st[ST_ATIME]));
	d->last_write_ns = cpu_to_le64(atomic64_read(&hi->st[ST_WTIME]));
	return true;
}

int hfs_stats_store(struct inode *inode)
{
	struct hfs_key key = hfs_mkkey(inode->i_ino, HFS_STATS_ITEM, 0);
	struct hfs_stats_item d;

	if (!hfs_stats_take(inode, &d))
		return 0;
	hfs_defer_forget_stats(inode->i_sb, inode->i_ino);
	return hfs_item_replace(inode->i_sb, &key, &d, sizeof(d));
}

/* ------------------------------------------------------------------ ioctl */

static int do_info(struct super_block *sb, void __user *arg)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_ioc_info i = {};
	unsigned long fl;

	down_read(&sbi->tree_lock);
	i.gen = sbi->gen;
	i.total_blocks = sbi->total_blocks;
	i.free_blocks = sbi->free_blocks;
	i.pending_blocks = sbi->pending_count;
	i.used_blocks = sbi->total_blocks - sbi->free_blocks - sbi->pending_count;
	i.seqs = sbi->st_seqs;
	i.seq_refs = sbi->st_seq_refs;
	i.tree_nodes = sbi->tree_nodes;
	i.repaired = atomic64_read(&sbi->st_repaired);
	i.tree_height = sbi->tree_height;
	i.meta_resv = hfs_meta_resv(sbi, atomic64_read(&sbi->resv_blocks));
	i.meta_resv_peak = sbi->st_meta_peak;
	i.chunks = sbi->st_chunks;
	i.chunk_refs = sbi->st_chunk_refs;
	i.chunk_raw_bytes = sbi->st_chunk_raw;
	i.chunk_stored_bytes = sbi->st_chunk_stored;
	i.packed_files = sbi->st_packed_files;
	i.dicts = sbi->st_dicts;
	i.dict_bytes = sbi->st_dict_bytes;
	mutex_lock(&sbi->dlock);
	i.dcache_bytes = sbi->st_dc_bytes;
	i.dcache_evict = sbi->st_dc_evict;
	i.dcache_load = sbi->st_dc_load;
	mutex_unlock(&sbi->dlock);
	spin_lock(&sbi->zp_lock);
	i.zws_alloc = sbi->zp_alloc;
	i.zws_max = sbi->zp_max;
	i.zws_waits = sbi->zp_waits;
	spin_unlock(&sbi->zp_lock);
	i.decomp = atomic64_read(&sbi->st_decomp);
	i.resv_blocks = atomic64_read(&sbi->resv_blocks);
	i.resv_fail = READ_ONCE(sbi->st_resv_fail);
	i.media = sbi->media;
	i.discard_on = sbi->discard_on;
	i.discard_runs = sbi->st_discard_runs;
	i.discard_blocks = sbi->st_discard_blocks;
	i.discard_fail = sbi->st_discard_fail;
	i.trim_blocks = sbi->st_trim_blocks;
	i.rd_chunks = sbi->st_rd_chunks;
	i.rd_seeks = sbi->st_rd_seeks;
	i.rd_seek_blocks = sbi->st_rd_seek_blocks;
	i.cc_bytes = i.cc_hits = i.cc_miss = i.cc_evict = 0;
	for (unsigned int s = 0; s < HFS_CC_SHARDS; s++) {
		struct hfs_ccshard *cc = &sbi->cc[s];

		mutex_lock(&cc->lock);
		i.cc_bytes += cc->bytes;
		i.cc_hits += cc->hits;
		i.cc_miss += cc->miss;
		i.cc_evict += cc->evict;
		mutex_unlock(&cc->lock);
	}
	up_read(&sbi->tree_lock);
	i.block_size = HFS_BLOCK_SIZE;
	i.telemetry = READ_ONCE(sbi->tele_on);
	i.ring_entries = HFS_RING_ENTRIES;
	i.rotational = le32_to_cpu(sbi->disk.profile.rotational);
	i.profile_measured = le32_to_cpu(sbi->disk.profile.measured);
	i.rand_read_ns = le32_to_cpu(sbi->disk.profile.rand_read_ns);
	i.seq_read_ns = le32_to_cpu(sbi->disk.profile.seq_read_ns);
	memcpy(i.uuid, sbi->disk.uuid, 16);
	spin_lock_irqsave(&sbi->ev_lock, fl);
	i.ev_next = sbi->ev_head;
	i.ev_dropped = sbi->ev_dropped;
	spin_unlock_irqrestore(&sbi->ev_lock, fl);
	return copy_to_user(arg, &i, sizeof(i)) ? -EFAULT : 0;
}

static int do_set_tele(struct super_block *sb, void __user *arg)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_event *ring = NULL;
	unsigned long fl;
	u32 on;

	if (get_user(on, (u32 __user *)arg))
		return -EFAULT;
	if (on && !sbi->ring) {
		ring = kvcalloc(HFS_RING_ENTRIES, sizeof(*ring), GFP_KERNEL);
		if (!ring)
			return -ENOMEM;
	}
	spin_lock_irqsave(&sbi->ev_lock, fl);
	if (ring && !sbi->ring)
		swap(ring, sbi->ring);
	WRITE_ONCE(sbi->tele_on, !!on);
	spin_unlock_irqrestore(&sbi->ev_lock, fl);
	kvfree(ring);
	return 0;
}

static int do_events(struct super_block *sb, void __user *arg)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_ioc_events q;
	struct hfs_event *tmp;
	u64 head, first, n, i;
	unsigned long fl;

	if (copy_from_user(&q, arg, sizeof(q)))
		return -EFAULT;
	if (q.max > HFS_RING_ENTRIES)
		q.max = HFS_RING_ENTRIES;
	tmp = kvmalloc_array(q.max ? q.max : 1, sizeof(*tmp), GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	spin_lock_irqsave(&sbi->ev_lock, fl);
	head = sbi->ev_head;
	first = head > HFS_RING_ENTRIES ? head - HFS_RING_ENTRIES : 0;
	if (q.since < first) {			/* voci perse prima di essere lette */
		sbi->ev_dropped += first - q.since;
		q.since = first;
	}
	if (q.since > head)
		q.since = head;
	n = min_t(u64, head - q.since, q.max);
	for (i = 0; i < n && sbi->ring; i++)
		tmp[i] = sbi->ring[(q.since + i) % HFS_RING_ENTRIES];
	q.dropped = sbi->ev_dropped;
	spin_unlock_irqrestore(&sbi->ev_lock, fl);
	q.nret = n;
	q.next = q.since + n;
	if ((n && copy_to_user(u64_to_user_ptr(q.buf), tmp, n * sizeof(*tmp))) || copy_to_user(arg, &q, sizeof(q))) {
		kvfree(tmp);
		return -EFAULT;
	}
	kvfree(tmp);
	return 0;
}

static struct inode *get_reg(struct super_block *sb, u64 ino)
{
	struct inode *inode;

	if (ino < HFS_ROOT_INO || ino >= HFS_SB(sb)->next_ino)
		return ERR_PTR(-ENOENT);
	inode = hfs_iget(sb, ino);
	if (IS_ERR(inode))
		return ERR_PTR(PTR_ERR(inode) == -ESTALE ? -ENOENT : PTR_ERR(inode));
	return inode;
}

struct inode *hfs_get_reg(struct super_block *sb, u64 ino)
{
	return get_reg(sb, ino);
}

static int do_stats(struct super_block *sb, void __user *arg)
{
	struct hfs_ioc_stat s;
	struct inode *inode;
	struct hfs_inode_info *hi;

	if (copy_from_user(&s, arg, sizeof(s)))
		return -EFAULT;
	inode = get_reg(sb, s.ino);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	hi = HFS_I(inode);
	s.gen = hi->gen;
	s.size = i_size_read(inode);
	s.nbytes = (u64)inode->i_blocks << 9;
	s.reads = atomic64_read(&hi->st[ST_READS]);
	s.writes = atomic64_read(&hi->st[ST_WRITES]);
	s.opens = atomic64_read(&hi->st[ST_OPENS]);
	s.execs = atomic64_read(&hi->st[ST_EXECS]);
	s.bytes_read = atomic64_read(&hi->st[ST_BYTES_R]);
	s.bytes_written = atomic64_read(&hi->st[ST_BYTES_W]);
	s.disk_reads = atomic64_read(&hi->st[ST_DISK_READS]);
	s.last_access_ns = atomic64_read(&hi->st[ST_ATIME]);
	s.last_write_ns = atomic64_read(&hi->st[ST_WTIME]);
	s.leaf_type = hi->leaf_type;
	s.class_id = hi->class_id;
	s.open_count = atomic_read(&hi->opens);
	iput(inode);
	return copy_to_user(arg, &s, sizeof(s)) ? -EFAULT : 0;
}

static int do_set_class(struct super_block *sb, void __user *arg)
{
	struct hfs_ioc_class c;
	struct inode *inode;

	if (copy_from_user(&c, arg, sizeof(c)))
		return -EFAULT;
	if (c.class_id > 255)
		return -EINVAL;
	inode = get_reg(sb, c.ino);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	HFS_I(inode)->class_id = c.class_id;
	mark_inode_dirty_sync(inode);
	iput(inode);
	return 0;
}

static int do_drop(struct super_block *sb, void __user *arg)
{
	struct hfs_ioc_ino c;
	struct inode *inode;

	if (copy_from_user(&c, arg, sizeof(c)))
		return -EFAULT;
	inode = get_reg(sb, c.ino);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	filemap_write_and_wait(inode->i_mapping);
	invalidate_mapping_pages(inode->i_mapping, 0, -1);
	iput(inode);
	return 0;
}

static int do_promote(struct super_block *sb, void __user *arg)
{
	struct hfs_ioc_promote p;
	struct inode *inode;
	int ret;

	if (copy_from_user(&p, arg, sizeof(p)))
		return -EFAULT;
	inode = get_reg(sb, p.ino);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	ret = -EINVAL;
	if (S_ISREG(inode->i_mode)) {
		inode_lock(inode);
		ret = hfs_convert_inline(inode);	/* INLINE -> PLAIN (foglia di riserva); gia' PLAIN: nulla */
		if (!ret) {
			p.leaf_type = HFS_I(inode)->leaf_type;
			ret = sync_inode_metadata(inode, 1);
		}
		inode_unlock(inode);
	}
	iput(inode);
	if (!ret && copy_to_user(arg, &p, sizeof(p)))
		ret = -EFAULT;
	return ret;
}

/* Confronta il contenuto di due file (letto dalla page cache, quindi con checksum verificati). */
static int same_content(struct inode *a, struct inode *b)
{
	loff_t size = i_size_read(a), pos;

	for (pos = 0; pos < size; pos += PAGE_SIZE) {
		struct folio *fa, *fb;
		size_t n = min_t(loff_t, PAGE_SIZE, size - pos);
		void *pa, *pb;
		int diff;

		if (fatal_signal_pending(current))
			return -EINTR;
		fa = read_mapping_folio(a->i_mapping, pos >> PAGE_SHIFT, NULL);
		if (IS_ERR(fa))
			return PTR_ERR(fa);
		fb = read_mapping_folio(b->i_mapping, pos >> PAGE_SHIFT, NULL);
		if (IS_ERR(fb)) {
			folio_put(fa);
			return PTR_ERR(fb);
		}
		pa = kmap_local_folio(fa, 0);
		pb = kmap_local_folio(fb, 0);
		diff = memcmp(pa, pb, n);
		kunmap_local(pb);
		kunmap_local(pa);
		folio_put(fa);
		folio_put(fb);
		if (diff)
			return -EILSEQ;
		cond_resched();
	}
	return 0;
}

static int do_swap(struct super_block *sb, void __user *arg)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct hfs_ioc_swap s;
	struct inode *a, *b, *first, *second;
	bool ilocked = false;
	int ret;

	if (copy_from_user(&s, arg, sizeof(s)))
		return -EFAULT;
	if (s.flags || s.ino == s.staging_ino || sb_rdonly(sb))
		return sb_rdonly(sb) ? -EROFS : -EINVAL;
	a = get_reg(sb, s.ino);
	if (IS_ERR(a))
		return PTR_ERR(a);
	b = get_reg(sb, s.staging_ino);
	if (IS_ERR(b)) {
		iput(a);
		return PTR_ERR(b);
	}
	first = a->i_ino < b->i_ino ? a : b;
	second = first == a ? b : a;
	inode_lock(first);
	inode_lock_nested(second, I_MUTEX_NONDIR2);

	ret = -EINVAL;
	if (!S_ISREG(a->i_mode) || !S_ISREG(b->i_mode) || i_size_read(a) != i_size_read(b))
		goto out;
	ret = -ESTALE;
	if (HFS_I(a)->gen != s.expect_gen)
		goto out;
	ret = -EBUSY;
	if (atomic_read(&HFS_I(a)->opens) || atomic_read(&HFS_I(b)->opens))
		goto out;
	/* come in do_pack: fino allo scambio nessuna scrittura via mmap su nessuno dei due */
	filemap_invalidate_lock_two(a->i_mapping, b->i_mapping);
	ilocked = true;
	ret = filemap_write_and_wait(a->i_mapping);
	if (!ret)
		ret = filemap_write_and_wait(b->i_mapping);
	if (ret)
		goto out;
	ret = -EBUSY;		/* la base di un file scritto in parte non si scambia */
	if ((HFS_I(a)->hflags | HFS_I(b)->hflags) & HFS_INO_OVERLAY)
		goto out;
	ret = same_content(a, b);
	if (ret)
		goto out;

	ret = hfs_begin(sb);
	if (ret)
		goto out;
	ret = hfs_swap_extents(sb, a->i_ino, b->i_ino);
	if (!ret) {
		swap(HFS_I(a)->leaf_type, HFS_I(b)->leaf_type);
		swap(a->i_blocks, b->i_blocks);
		ret = hfs_update_inode(a);
		if (!ret)
			ret = hfs_update_inode(b);
	}
	if (ret && ret != -ENOSPC)
		hfs_abort(sb, "scambio foglie", ret);
	hfs_end(sb);
	if (!ret)
		ret = hfs_commit(sb);		/* l'orchestratore si aspetta che lo scambio sia durevole */
out:
	if (ilocked)
		filemap_invalidate_unlock_two(a->i_mapping, b->i_mapping);
	inode_unlock(second);
	inode_unlock(first);
	iput(a);
	iput(b);
	(void)sbi;
	return ret;
}

long hfs_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct super_block *sb = file_inode(file)->i_sb;
	void __user *uarg = (void __user *)arg;

	switch (cmd) {
	case HYPERFS_IOC_INFO:
		return do_info(sb, uarg);
	case HYPERFS_IOC_GET_STATS:
		return do_stats(sb, uarg);
	case HYPERFS_IOC_EVENTS:
		return do_events(sb, uarg);
	case HYPERFS_IOC_SNAP_LIST:
		return hfs_snap_ioctl(sb, cmd, uarg);
	case HYPERFS_IOC_QUOTA_GET:
	case HYPERFS_IOC_QUOTA_LIST:
	case HYPERFS_IOC_QUOTA_SET:
		return hfs_quota_ioctl(sb, cmd, uarg);
	}
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	switch (cmd) {
	case FITRIM:
		return hfs_trim_fs(sb, uarg);
	case HYPERFS_IOC_SNAP_CREATE:
	case HYPERFS_IOC_SNAP_DELETE:
		return hfs_snap_ioctl(sb, cmd, uarg);
	case HYPERFS_IOC_TREE_LAYOUT:
		return hfs_tree_ioctl(sb, uarg);
	case HYPERFS_IOC_SCRUB:
		return hfs_scrub_ioctl(sb, uarg);
	case HYPERFS_IOC_RESIZE: {
		struct hfs_ioc_resize r;
		int ret;

		if (copy_from_user(&r, uarg, sizeof(r)))
			return -EFAULT;
		ret = mnt_want_write_file(file);
		if (ret)
			return ret;
		ret = hfs_resize(sb, &r.blocks);
		mnt_drop_write_file(file);
		if (!ret && copy_to_user(uarg, &r, sizeof(r)))
			ret = -EFAULT;
		return ret;
	}
	case HYPERFS_IOC_SET_TELEMETRY:
		return do_set_tele(sb, uarg);
	case HYPERFS_IOC_SET_CLASS:
		return do_set_class(sb, uarg);
	case HYPERFS_IOC_SWAP_LEAF:
		return do_swap(sb, uarg);
	case HYPERFS_IOC_PROMOTE:
		return do_promote(sb, uarg);
	case HYPERFS_IOC_DROP_CACHED:
		return do_drop(sb, uarg);
	case HYPERFS_IOC_PACK:
	case HYPERFS_IOC_UNPACK:
	case HYPERFS_IOC_DICT_ADD:
	case HYPERFS_IOC_DICT_LIST:
	case HYPERFS_IOC_DICT_READ:
	case HYPERFS_IOC_DICT_DEL:
	case HYPERFS_IOC_CHUNK_LIST:
	case HYPERFS_IOC_CHUNK_READ:
	case HYPERFS_IOC_SEG_LIST:
	case HYPERFS_IOC_FILE_CHUNKS:
	case HYPERFS_IOC_FILE_REFS:
	case HYPERFS_IOC_SEQ_APPLY:
	case HYPERFS_IOC_SEQ_READ:
	case HYPERFS_IOC_CHUNK_MOVE:
	case HYPERFS_IOC_CHUNK_RECOMP:
		return hfs_pack_ioctl(sb, cmd, uarg);
	}
	return -ENOTTY;
}
