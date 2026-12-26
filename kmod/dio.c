// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HyperFS: O_DIRECT. I dati non passano dalla page cache ma da pagine di appoggio: il checksum si calcola e si verifica
 * su una copia che il processo non puo' cambiare durante l'I/O. Le scritture sono copy-on-write come quelle normali
 * (blocco nuovo, o preallocato) e richiedono posizione e lunghezza multiple di 4096: le altre passano dalla page cache
 * e vengono scritte e tolte subito. File INLINE e PACKED si leggono dalla page cache.
 */
#include "hyperfs.h"
#include <linux/bio.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/uio.h>
#include <linux/writeback.h>

#define DIO_BLOCKS	256u		/* 1 MiB per passo: un solo bio */

struct dio_buf {
	struct page *page[DIO_BLOCKS];
	u32 crc[DIO_BLOCKS];
	u64 phys[DIO_BLOCKS];
};

static void dio_free(struct dio_buf *b)
{
	u32 i;

	if (!b)
		return;
	for (i = 0; i < DIO_BLOCKS; i++)
		if (b->page[i])
			__free_page(b->page[i]);
	kvfree(b);
}

/* Prepara almeno n pagine di appoggio. */
static int dio_pages(struct dio_buf *b, u32 n)
{
	u32 i;

	for (i = 0; i < n; i++)
		if (!b->page[i] && !(b->page[i] = alloc_page(GFP_NOFS)))
			return -ENOMEM;
	return 0;
}

static u32 page_crc(struct page *p)
{
	void *a = kmap_local_page(p);
	u32 c = crc32c(~0u, a, HFS_BLOCK_SIZE);

	kunmap_local(a);
	return c;
}

static int dio_bio(struct super_block *sb, struct dio_buf *b, u32 first, u32 n, u64 phys, blk_opf_t op)
{
	struct bio *bio = bio_alloc(sb->s_bdev, n, op, GFP_NOFS);
	u32 i;
	int ret;

	bio->bi_iter.bi_sector = phys << (HFS_BLOCK_SHIFT - SECTOR_SHIFT);
	for (i = 0; i < n; i++)
		__bio_add_page(bio, b->page[first + i], HFS_BLOCK_SIZE, 0);
	ret = submit_bio_wait(bio);
	bio_put(bio);
	return ret;
}

static ssize_t dio_read(struct kiocb *iocb, struct iov_iter *to)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	struct super_block *sb = inode->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	struct dio_buf *b;
	ssize_t done = 0;
	loff_t size = i_size_read(inode);
	u32 retry = 0;
	int ret;

	if (!iov_iter_count(to) || iocb->ki_pos >= size)
		return 0;
	ret = filemap_write_and_wait_range(inode->i_mapping, iocb->ki_pos, iocb->ki_pos + iov_iter_count(to) - 1);
	if (ret)
		return ret;
	b = kvzalloc(sizeof(*b), GFP_KERNEL);
	if (!b)
		return -ENOMEM;
	while (iov_iter_count(to) && iocb->ki_pos < size) {
		u64 idx = iocb->ki_pos >> HFS_BLOCK_SHIFT, phys;
		u32 off = iocb->ki_pos & (HFS_BLOCK_SIZE - 1), n, run = 0, i;
		size_t want = min_t(u64, iov_iter_count(to), size - iocb->ki_pos), got = 0;

		n = min_t(u64, DIO_BLOCKS, DIV_ROUND_UP_ULL((u64)off + want, HFS_BLOCK_SIZE));
		down_read(&sbi->tree_lock);
		ret = hfs_lookup_run(sb, inode->i_ino, idx, n, &phys, b->crc, &run);
		up_read(&sbi->tree_lock);
		if (ret == -ENOENT) {		/* buco o preallocato: zeri */
			size_t z = min_t(size_t, want, HFS_BLOCK_SIZE - off);

			got = iov_iter_zero(z, to);
			ret = got == z ? 0 : -EFAULT;
		} else if (!ret) {
			ret = dio_pages(b, run);
			if (!ret)
				ret = dio_bio(sb, b, 0, run, phys, REQ_OP_READ);
			for (i = 0; !ret && i < run; i++) {
				if (page_crc(b->page[i]) != b->crc[i])
					break;
			}
			if (!ret && i < run) {
				/* il writeback di una pagina mmap puo' aver spostato il blocco: si rilegge la mappa */
				if (++retry < 4)
					continue;
				pr_err_ratelimited("hyperfs: CHECKSUM DATI ERRATO inode %lu pagina %llu (O_DIRECT)\n",
						   inode->i_ino, idx + i);
				ret = -EIO;
			}
			for (i = 0; !ret && i < run && got < want; i++) {
				u32 from = i ? 0 : off;
				size_t c = min_t(size_t, want - got, HFS_BLOCK_SIZE - from);
				size_t r = copy_page_to_iter(b->page[i], from, c, to);

				got += r;
				if (r != c)
					ret = -EFAULT;
			}
		}
		done += got;
		iocb->ki_pos += got;
		if (ret)
			break;
		retry = 0;
		cond_resched();
	}
	dio_free(b);
	if (done)
		hfs_stat_add(inode, ST_DISK_READS, DIV_ROUND_UP_ULL(done, HFS_BLOCK_SIZE));
	return done ?: ret;
}

ssize_t hfs_dio_read(struct kiocb *iocb, struct iov_iter *to)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	ssize_t ret;

	inode_lock_shared(inode);
	if (HFS_I(inode)->leaf_type != HFS_LEAF_PLAIN || (HFS_I(inode)->hflags & HFS_INO_OVERLAY)) {
		iocb->ki_flags &= ~IOCB_DIRECT;
		ret = generic_file_read_iter(iocb, to);
		iocb->ki_flags |= IOCB_DIRECT;
	} else {
		ret = dio_read(iocb, to);
		file_accessed(iocb->ki_filp);
	}
	inode_unlock_shared(inode);
	return ret;
}

/*
 * Un passo di scrittura: n blocchi gia' copiati in b, a partire dal blocco logico lblk. Restituisce quanti ne ha
 * scritti (almeno uno) o un errore.
 */
static int dio_write_step(struct inode *inode, struct dio_buf *b, u64 lblk, u32 n)
{
	struct super_block *sb = inode->i_sb;
	struct hfs_sb_info *sbi = HFS_SB(sb);
	bool pre = HFS_I(inode)->hflags & HFS_INO_PREALLOC;
	struct hfs_io *io = sbi->io;
	loff_t old, end;
	u32 i, j;
	int ret;

	ret = pre ? hfs_begin_wb(sb) : hfs_begin(sb);
	if (ret)
		return ret;
	/* qui l'albero e' coerente: se serve, un commit libera i blocchi in attesa */
	hfs_make_room(sb, n + HFS_RESERVE_BLOCKS);
	for (i = 0; i < n; i++) {
		b->phys[i] = pre ? hfs_prealloc_phys(sb, inode->i_ino, lblk + i) : 0;
		if (b->phys[i])
			continue;
		if (hfs_avail_blocks(sbi) <= HFS_RESERVE_BLOCKS || !(b->phys[i] = hfs_alloc_block(sb)))
			break;
	}
	n = i;
	if (!n) {
		hfs_end(sb);
		return -ENOSPC;
	}
	old = i_size_read(inode);
	end = (loff_t)(lblk + n) << HFS_BLOCK_SHIFT;
	if (end > old) {
		i_size_write(inode, end);
		pagecache_isize_extended(inode, old, end);
	}
	for (i = 0; i < n; i = j) {
		for (j = i + 1; j < n && b->phys[j] == b->phys[j - 1] + 1; j++)
			;
		ret = hfs_map_blocks(sb, inode, lblk + i, b->phys[i], j - i, &b->crc[i]);
		if (ret)
			goto abort;
	}
	ret = hfs_update_inode(inode);
	if (ret)
		goto abort;
	refcount_inc(&io->ref);
	atomic_inc(&io->inflight);		/* il commit aspettera' questa scrittura */
	hfs_end(sb);
	for (i = 0; i < n; i = j) {
		for (j = i + 1; j < n && b->phys[j] == b->phys[j - 1] + 1; j++)
			;
		ret = dio_bio(sb, b, i, j - i, b->phys[i], REQ_OP_WRITE | REQ_SYNC | REQ_IDLE);
		if (ret) {
			atomic_set(&sbi->io_error, 1);
			break;
		}
	}
	if (atomic_dec_and_test(&io->inflight))
		wake_up_all(&io->wq);
	hfs_io_put(io);
	return ret ? ret : n;
abort:
	hfs_abort(sb, "scrittura diretta", ret);
	hfs_end(sb);
	return ret;
}

static ssize_t dio_write_locked(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	struct address_space *mapping = inode->i_mapping;
	struct dio_buf *b;
	loff_t pos = iocb->ki_pos;
	size_t count = iov_iter_count(from);
	ssize_t done = 0;
	int ret;

	if (inode->i_sb->s_flags & SB_RDONLY)
		return -EROFS;
	ret = hfs_pack_discard_stage(inode);
	if (!ret && HFS_I(inode)->leaf_type == HFS_LEAF_PACKED)
		ret = hfs_packed_to_overlay(inode);
	if (!ret)
		ret = hfs_inline_to_plain(inode);
	if (!ret)
		ret = hfs_quota_grow(inode, pos + count);
	if (ret)
		return ret;
	b = kvzalloc(sizeof(*b), GFP_KERNEL);
	if (!b)
		return -ENOMEM;
	/*
	 * I dati dell'utente si copiano SENZA invalidate_lock: il buffer puo' essere un mmap di questo stesso file, e il
	 * page fault prende quel lock. Il lock serve dopo: scrive e scarta la page cache del tratto e, finche' il disco non
	 * ha i dati nuovi, impedisce di ricaricarla dalla mappa appena aggiornata.
	 */
	ret = 0;
	while (!ret && iov_iter_count(from)) {
		u32 n = min_t(u64, DIO_BLOCKS, iov_iter_count(from) >> HFS_BLOCK_SHIFT), i;
		loff_t at = iocb->ki_pos, last;
		int w = 0;

		ret = dio_pages(b, n);
		for (i = 0; !ret && i < n; i++) {
			if (copy_page_from_iter(b->page[i], 0, HFS_BLOCK_SIZE, from) != HFS_BLOCK_SIZE)
				ret = -EFAULT;
			else
				b->crc[i] = page_crc(b->page[i]);
		}
		if (ret)
			break;
		last = at + ((loff_t)n << HFS_BLOCK_SHIFT) - 1;
		filemap_invalidate_lock(mapping);
		ret = filemap_write_and_wait_range(mapping, at, last);
		if (!ret)
			ret = invalidate_inode_pages2_range(mapping, at >> HFS_BLOCK_SHIFT, last >> HFS_BLOCK_SHIFT);
		if (!ret) {
			w = dio_write_step(inode, b, at >> HFS_BLOCK_SHIFT, n);
			if (w < 0)
				ret = w;
		}
		filemap_invalidate_unlock(mapping);
		if (ret)
			break;
		if ((u32)w < n)
			iov_iter_revert(from, (size_t)(n - w) << HFS_BLOCK_SHIFT);
		iocb->ki_pos += (loff_t)w << HFS_BLOCK_SHIFT;
		done += (ssize_t)w << HFS_BLOCK_SHIFT;
		if (fatal_signal_pending(current))
			break;
		cond_resched();
	}
	dio_free(b);
	hfs_quota_sync(inode);
	return done ?: ret;
}

ssize_t hfs_dio_write(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	ssize_t ret;

	inode_lock(inode);
	ret = generic_write_checks(iocb, from);
	if (ret <= 0)
		goto out;
	ret = file_modified(iocb->ki_filp);
	if (ret)
		goto out;
	if ((iocb->ki_pos | iov_iter_count(from)) & (HFS_BLOCK_SIZE - 1)) {
		loff_t pos = iocb->ki_pos;

		/* non allineata: page cache, poi su disco e fuori dalla cache */
		iocb->ki_flags &= ~IOCB_DIRECT;
		ret = generic_perform_write(iocb, from);
		iocb->ki_flags |= IOCB_DIRECT;
		if (ret > 0) {
			int err = filemap_write_and_wait_range(inode->i_mapping, pos, pos + ret - 1);

			if (err)
				ret = err;
			else
				invalidate_mapping_pages(inode->i_mapping, pos >> HFS_BLOCK_SHIFT, (pos + ret - 1) >> HFS_BLOCK_SHIFT);
		}
	} else {
		ret = dio_write_locked(iocb, from);
	}
out:
	inode_unlock(inode);
	if (ret > 0)
		ret = generic_write_sync(iocb, ret);
	return ret;
}
