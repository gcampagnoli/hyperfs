/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HYPERFS_KERN_H
#define HYPERFS_KERN_H

#include <linux/rbtree.h>
#include <linux/llist.h>
#include <linux/fs.h>
#include <linux/buffer_head.h>
#include <linux/crc32c.h>
#include <linux/rwsem.h>
#include <linux/workqueue.h>
#include <linux/refcount.h>
#include "hyperfs_codec.h"
#include "hyperfs_format.h"
#include "hyperfs_ioctl.h"

#define HFS_MAGIC		0x48465331	/* "HFS1", s_magic / f_type */
#define HFS_MAX_LEVEL		8
/* Blocchi liberi che ogni operazione di metadati richiede (COW dei percorsi + split). */
#define HFS_RESERVE_BLOCKS	128
/* Minimo assoluto per le operazioni che liberano spazio (cancellazioni, truncate). */
#define HFS_MIN_FREE_BLOCKS	24
#define HFS_COMMIT_DELAY	(5 * HZ)

/* Stato dei bio di dati in volo; ha vita propria cosi' un bio che finisce durante lo smontaggio e' sicuro. */
struct hfs_io {
	atomic_t inflight;
	wait_queue_head_t wq;
	refcount_t ref;
};

static inline void hfs_io_put(struct hfs_io *io)
{
	if (refcount_dec_and_test(&io->ref))
		kfree(io);
}

#define HFS_WIN_MAX_LOG	11		/* finestra massima: 2048 blocchi (8 MiB) */

/* Finestra adattiva di una direzione (window.c). */
#define HFS_WIN_SAMPLES	5		/* misure per gradino: si usa la mediana */
struct hfs_tuner {
	spinlock_t lock;
	u8 cur, prev, state;			/* log2 dei blocchi */
	bool up;
	u32 inflight, epochs, blocks, full_blocks;
	u64 busy_since, busy_ns, ref, activity;
	u64 smp[2][HFS_WIN_SAMPLES];		/* [0] finestra di partenza, [1] quella in prova */
	u8 n;
};

#define HFS_CC_SHARDS 32

struct hfs_ccshard {
	struct mutex lock;
	struct xarray chunks;			/* id -> struct hfs_cchunk */
	struct list_head lru;
	u64 bytes, hits, miss, evict;		/* sotto lock */
} ____cacheline_aligned_in_smp;

/* Transazione chiusa che sta andando su disco (commit in due fasi). Una sola alla volta. */
struct hfs_flight {
	bool active;				/* cambia solo con tree_lock in scrittura */
	struct completion done;			/* la scrittura su disco e' finita (bene o male) */
	int ret;
	const char *why;			/* passo fallito */
	u64 gen;
	u64 released, count;			/* blocchi da rendere liberi; quanti di pending_count le appartengono */
	struct hfs_io *io;			/* i bio di dati di quella transazione */
	struct hfs_super_block sb;		/* il superblocco da scrivere, fotografato alla chiusura */
};

#define HFS_NCACHE_BITS		12	/* 4096 nodi, al massimo 16 MiB tenuti in memoria */
#define HFS_NCACHE_LOCKS	64

struct hfs_sb_info {
	struct hfs_tuner rd_win, wr_win;
	struct delayed_work win_work;		/* salva le finestre quando il volume e' fermo */
	u64 win_seen;
	u32 wr_fit;				/* run contigua massima trovata dopo una riduzione; torna al massimo al commit */
	struct super_block *sb;
	struct hfs_super_block disk;		/* ultimo superblocco scritto/letto */
	u64 total_blocks;
	u64 root_blocknr;
	u64 gen;				/* generazione committata */
	u64 cur_gen;				/* generazione della transazione in corso */
	struct mutex commit_lock;		/* un solo fsync alla volta fa il commit (group_commit) */
	/* commit di gruppo (balloc.c): valori solo orientativi, la correttezza sta nel confronto con gen */
	wait_queue_head_t sync_wq;		/* fsync che aspettano il commit di un altro */
	wait_queue_head_t batch_wq;		/* chi sta per fare il commit e aspetta gli altri */
	atomic_t sync_joined;			/* fsync arrivati per la transazione in corso */
	unsigned int sync_target;		/* quanti se ne aspettano */
	u64 sync_ns;				/* durata dell'ultimo commit: attesa massima */
	u64 next_ino;

	struct rw_semaphore tree_lock;		/* scrittura: modifiche e commit; lettura: ricerche */
	unsigned long *used_map;		/* blocchi in uso (anche quelli in attesa di liberazione) */
	unsigned long *pending_map;		/* liberati in questa transazione, riusabili dopo il commit */
	unsigned long *flight_map;		/* liberati nella transazione in scrittura su disco */
	struct hfs_flight flight;
	u64 free_blocks;
	u64 pending_count;
	u64 alloc_hint;
	bool rw_ready;				/* mappe costruite, scrittura abilitata */
	bool txn_dirty;
	bool aborted;
	bool drop_steps;			/* cancellazione a passi (inode orfani): commit fra un passo e l'altro; con tree_lock */
	/* cancellazione differita, vedi reclaim.c */
	struct llist_head reclaim_list;
	struct delayed_work reclaim_work;
	atomic_t reclaim_pending;
	atomic_t reclaim_urgent;	/* qualcuno aspetta la coda */
	unsigned long reclaim_first, reclaim_last;	/* jiffies */
	/* inode differiti, vedi defer.c */
	struct xarray deferred;			/* ino -> struct hfs_deferred */
	atomic_t defer_count;
	/* nomi cancellati ancora nell'albero, vedi dirrm.c */
	struct rb_root rm_tree;
	spinlock_t rm_lock;
	atomic_t rm_count;
	/* file creati ancora senza voce nell'albero, vedi lazycreate.c */
	struct rb_root lc_tree;
	spinlock_t lc_lock;
	atomic_t lc_count;
	u64 *orphans;
	u32 nr_orphans, cap_orphans;

	struct hfs_io *io;			/* bio della transazione in corso */
	struct hfs_io *io_spare;		/* e quella che la sostituisce alla chiusura */
	atomic_t io_error;
	struct delayed_work commit_work;

	/* foglia PACKED */
	/* pool di spazi di lavoro zstd: decompressioni concorrenti, allocati man mano fino a zp_max */
	spinlock_t zp_lock;
	struct list_head zp_free;		/* struct hfs_zws liberi */
	wait_queue_head_t zp_wq;
	u32 zp_alloc, zp_max, zp_nfree;		/* esistenti (o in allocazione), tetto, liberi */
	u64 zp_waits;				/* volte che una decompressione ha dovuto aspettare */
	size_t zws_size;
	atomic64_t st_decomp;			/* decompressioni zstd eseguite */
	/* cache dei chunk decompressi, divisa per id: un lock solo per tutto il volume si contendeva fra i lettori */
	struct hfs_ccshard cc[HFS_CC_SHARDS];
	unsigned int cc_bits;			/* parti in uso = 1 << cc_bits, fissate al montaggio */
	u32 *cc_seen;				/* chunk chiesti di recente e non ancora ammessi; allocato al primo uso */
	struct hfs_oseg {			/* segmento aperto: esiste solo dentro una transazione */
		bool open;
		u64 start;
		u32 nblocks, used;
		u8 *buf;			/* HFS_SEG_MAX_BLOCKS * 4096 */
	} oseg;
	u64 st_seqs, st_seq_refs, st_chunks, st_chunk_refs, st_chunk_raw, st_chunk_stored, st_packed_files;
	struct mutex dlock;			/* cache dei dizionari di decompressione */
	struct xarray ddicts;			/* dict_id -> struct hfs_ddict */
	u32 st_dicts;
	u64 st_dict_bytes;
	atomic64_t resv_blocks;			/* blocchi prenotati per pagine sporche non ancora scritte */
	u64 tree_nodes;				/* nodi del B-tree vivo (stima per la riserva dei metadati; modificato con tree_lock) */
	u32 tree_height;			/* livelli del B-tree vivo */
	u64 st_meta_peak;			/* massimo della riserva dinamica dei metadati */
	struct xarray quotas;			/* (tipo<<32|id) -> struct hfs_qent */
	struct mutex qlock;
	bool dup;				/* metadati doppi (F29) */
	struct xarray mirrors;			/* blocco primario -> copia */
	struct xarray dup_new;			/* nodi nuovi della transazione: copie da scrivere al commit */
	struct xarray unsealed;			/* lazy_seal: nodi col checksum da calcolare al commit */
	struct buffer_head **nodes_cache;	/* nodi dell'albero gia' letti (parametro node_cache), o NULL */
	spinlock_t nodes_lock[HFS_NCACHE_LOCKS];
	u32 nunsealed;
	u64 snap_table_m;			/* copia della tabella snapshot (0 = nessuna) */
	atomic64_t st_repaired;			/* nodi riparati dalla copia */
	u64 st_scrub_errors;			/* errori trovati dallo scrub dal montaggio */
	u64 st_quota_fail;			/* operazioni rifiutate per quota */
	u64 st_resv_fail;			/* prenotazioni rifiutate (ENOSPC al write) */
	u32 media;				/* HFS_MEDIA_HDD / HFS_MEDIA_SSD (deciso al montaggio) */
	bool discard_on;			/* discard dei blocchi liberati a ogni commit */
	u32 discard_min;			/* blocchi: runs piu' corte non si scartano (granularita' del supporto) */
	/* snapshot */
	u64 commit_released;			/* blocchi liberati dall'ultimo commit (esclusi quelli trattenuti da uno snapshot) */
	u64 commit_used;			/* se non 0: used_blocks che il prossimo commit deve scrivere (eliminazione di uno snapshot) */
	u64 snap_table;				/* blocco della tabella (0 = nessuno) */
	u32 snap_count, snap_next_id;
	struct hfs_snap_entry snaps[HFS_SNAP_MAX];
	unsigned long *snap_map;		/* blocchi raggiungibili da almeno uno snapshot (non si liberano) */
	bool is_snap;				/* questo montaggio e' uno snapshot in sola lettura */
	u32 snap_id;
	dev_t snap_dev;
	char *snap_arg;				/* argomento di snapshot=: chiave di condivisione del montaggio */
	struct list_head snap_node;
	u64 rd_end;				/* blocco dopo l'ultimo chunk letto: misura dei salti fra letture */
	u64 st_rd_chunks, st_rd_seeks, st_rd_seek_blocks;
	u64 st_discard_runs, st_discard_blocks, st_discard_fail, st_trim_blocks;
	u64 dclock, st_dc_bytes, st_dc_evict, st_dc_load;	/* cache dizionari: orologio LRU, byte, espulsioni, caricamenti */

	/* esportazione NFS: cartella -> genitore, costruita al primo bisogno (con tree_lock) */
	struct xarray parents;
	bool parents_built;
	const struct hfs_codec_ops *codecs[HFS_ENC_SLOTS];	/* codec in uso da questo volume */
	struct mutex mlock;			/* modelli in memoria e nodi decodificati (codec con join) */
	struct hfs_model *models[4];
	struct hfs_ncache *ncache[16];
	u64 mstamp;
	struct xarray shared;		/* reflink: riferimenti in piu' dei blocchi condivisi */

	/* telemetria: anello di eventi (allocato alla prima attivazione) */
	spinlock_t ev_lock;
	struct hfs_event *ring;
	u64 ev_head;				/* numero del prossimo evento */
	u64 ev_dropped;
	bool tele_on;
};

/* Contatori d'uso di un inode; persistiti nell'item STATS. */
enum { ST_READS, ST_WRITES, ST_OPENS, ST_EXECS, ST_BYTES_R, ST_BYTES_W, ST_DISK_READS, ST_ATIME, ST_WTIME, ST_N };

struct hfs_dirindex;

struct hfs_inode_info {
	u8 leaf_type;
	u32 hflags;				/* HFS_INO_*: copia di hfs_inode_item.flags */
	u64 gen;
	u8 class_id;
	atomic_t opens;				/* descrittori aperti ora */
	struct hfs_dirindex *didx;		/* solo cartelle: nomi presenti (dirindex.c), NULL = non caricato */
	u64 q_blk;				/* blocchi addebitati alle quote (F27) */
	u32 q_uid, q_gid;			/* a chi */
	bool q_counted;
	struct mutex pack_lock;			/* serializza il ripristino PACKED -> PLAIN */
	atomic64_t st[ST_N];
	atomic_t st_dirty;
	unsigned long st_persisted;		/* jiffies dell'ultima scrittura su disco */
	struct inode vfs_inode;
	u64 trunc_keep;				/* truncate in corso: dimensione da tenere su disco, 0 = nessuno */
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

/* ---- btree.c: lettura (tree_lock in lettura o scrittura) ---- */
void hfs_cc_init(struct hfs_sb_info *sbi);
int hfs_leaf_at(struct hfs_cursor *c, const struct hfs_key *from, u64 *blk, struct hfs_key *last, bool *cur);
int hfs_leaf_touch(struct hfs_cursor *c, const struct hfs_key *key);
long hfs_tree_ioctl(struct super_block *sb, void __user *arg);
/* dup.c */
u64 hfs_node_ref(struct hfs_sb_info *sbi, u64 blk);
void hfs_dup_note(struct hfs_sb_info *sbi, u64 bref);
u64 hfs_alloc_node(struct super_block *sb);
void hfs_free_node_block(struct super_block *sb, u64 blk);
int hfs_dup_flush(struct super_block *sb);
int hfs_dup_rewrite(struct super_block *sb, u64 blk, const void *data);
u64 hfs_alloc_block_far(struct super_block *sb, u64 from);
long hfs_scrub_ioctl(struct super_block *sb, void __user *arg);
/* quota.c */
u64 hfs_quota_blocks(struct inode *inode);
void hfs_quota_account(struct super_block *sb, u32 uid, u32 gid, s64 dblk, s64 dino);
int hfs_quota_charge(struct super_block *sb, u32 uid, u32 gid, u64 dblk, u64 dino);
void hfs_quota_sync(struct inode *inode);
int hfs_quota_grow(struct inode *inode, u64 newsize);
int hfs_quota_chown(struct inode *inode, u32 uid, u32 gid);
void hfs_quota_release(struct inode *inode);
int hfs_quota_load(struct super_block *sb, u32 kind, u32 id, const struct hfs_quota_item *it);
void hfs_quota_free(struct hfs_sb_info *sbi);
long hfs_quota_ioctl(struct super_block *sb, unsigned int cmd, void __user *arg);
void hfs_cursor_init(struct hfs_cursor *c, struct super_block *sb);
void hfs_cursor_release(struct hfs_cursor *c);
int hfs_cursor_seek_ge(struct hfs_cursor *c, const struct hfs_key *key);
int hfs_cursor_seek_le(struct hfs_cursor *c, const struct hfs_key *key);
int hfs_cursor_next(struct hfs_cursor *c);
int hfs_cursor_item(struct hfs_cursor *c, struct hfs_key *key, const void **data, u32 *len);
/* Copia i dati dell'elemento con chiave esatta. -ENOENT se manca, -EOVERFLOW se > bufsz. */
int hfs_item_get(struct super_block *sb, const struct hfs_key *key, void *buf, u32 bufsz, u32 *len);
void hfs_seal_flush(struct super_block *sb, bool csum);
struct buffer_head *hfs_read_node(struct super_block *sb, u64 blocknr, int want_level);

/* ---- btree.c: modifica (tree_lock in scrittura) ---- */
int hfs_item_insert(struct super_block *sb, const struct hfs_key *key, const void *data, u32 len);
int hfs_item_delete(struct super_block *sb, const struct hfs_key *key);
/* Inserisce o sostituisce (anche con dimensione diversa). */
int hfs_item_replace(struct super_block *sb, const struct hfs_key *key, const void *data, u32 len);
/* Sostituisce solo se esiste: -ENOENT altrimenti. */
int hfs_item_update(struct super_block *sb, const struct hfs_key *key, const void *data, u32 len);

/* ---- balloc.c ---- */
u64 hfs_alloc_block(struct super_block *sb);		/* 0 = spazio esaurito */
/* Run contigua di almeno min e al piu' max blocchi (first fit). 0 = nessuna; *got = lunghezza. */
u64 hfs_alloc_run(struct super_block *sb, u32 min, u32 max, u32 *got);
/* Restituisce una run appena presa e MAI usata (annulla l'allocazione senza passare dal commit). */
void hfs_unalloc_run(struct super_block *sb, u64 start, u32 n);
void hfs_free_block(struct super_block *sb, u64 blocknr);
int hfs_prepare_rw(struct super_block *sb);
int hfs_commit(struct super_block *sb);
int hfs_resize(struct super_block *sb, u64 *blocks);	/* ridimensionamento a caldo */
int hfs_commit_group(struct super_block *sb);
void hfs_abort(struct super_block *sb, const char *why, int err);
/* Blocchi liberi non prenotati dalle pagine sporche. */
/*
 * Riserva dinamica dei metadati. Ogni pagina sporca prenotata (r) costera' al writeback, oltre al suo blocco, nodi del
 * B-tree: la copia (COW) dei nodi esistenti che tocca, al piu' h per pagina e mai piu' dei nodi dell'albero, piu' i
 * nodi nuovi delle divisioni (qui 6,4% dei blocchi prenotati: un nodo ogni ~16 item inseriti in un nodo pieno a meta')
 * e il percorso dell'operazione in corso. Cresce con le pagine sporche e con l'altezza dell'albero, non e' piu' una costante.
 */
static inline u64 hfs_meta_resv(struct hfs_sb_info *sbi, u64 r)
{
	u64 h = READ_ONCE(sbi->tree_height) ?: 4, nodes = READ_ONCE(sbi->tree_nodes);

	{
		u64 m = min(r * h, nodes) + r * 64 / 1000 + 2 * h;

		/* con i metadati doppi ogni nodo costa due blocchi, anche quelli dell'operazione in corso */
		return sbi->dup ? 2 * m + HFS_RESERVE_BLOCKS : m;
	}
}
/* Blocchi liberi non prenotati dalle pagine sporche ne' dai loro metadati. */
static inline u64 hfs_avail_blocks(struct hfs_sb_info *sbi)
{
	u64 f = sbi->free_blocks, r = atomic64_read(&sbi->resv_blocks);
	u64 need = r + hfs_meta_resv(sbi, r);

	return f > need ? f - need : 0;
}
int hfs_make_room(struct super_block *sb, u64 blocks);	/* a un punto coerente: commit se serve; -ENOSPC se non basta (tree_lock tenuto) */
int hfs_begin_free(struct super_block *sb);
int hfs_trybegin_free(struct super_block *sb);		/* come hfs_begin, ma per operazioni che liberano spazio */
int hfs_begin_meta(struct super_block *sb);		/* aggiorna un inode esistente anche a volume quasi pieno */
int hfs_begin_wb(struct super_block *sb);		/* per la scrittura di pagine prenotate: puo' usare i blocchi riservati */
int hfs_resv_folio(struct folio *folio, bool force);	/* prenota il blocco per una pagina che sta per diventare sporca */
void hfs_resv_release(struct folio *folio);		/* rilascia la prenotazione della pagina (se c'e') */
int hfs_begin(struct super_block *sb);			/* prende tree_lock in scrittura, verifica stato e spazio */
void hfs_end(struct super_block *sb);			/* rilascia e programma il commit differito */
void hfs_commit_work(struct work_struct *w);
int hfs_recover_orphans(struct super_block *sb);

/* ---- defer.c ---- */
int hfs_update_inode_later(struct inode *inode);	/* tree_lock in scrittura; solo per un elemento che esiste gia' */
bool hfs_defer_write_inode(struct inode *inode);
bool hfs_defer_forget(struct super_block *sb, u64 ino);	/* true: l'elemento INODE non e' mai entrato nell'albero */
bool hfs_defer_forget_item(struct super_block *sb, u64 ino);	/* true: l'elemento INODE non e' ancora nell'albero */
void hfs_defer_forget_stats(struct super_block *sb, u64 ino);
bool hfs_defer_get_item(struct super_block *sb, u64 ino, struct hfs_inode_item *it);
bool hfs_defer_get_stats(struct super_block *sb, u64 ino, struct hfs_stats_item *st);
int hfs_defer_flush(struct super_block *sb);		/* tree_lock in scrittura */
int hfs_defer_check_room(struct super_block *sb);	/* tree_lock in scrittura */
struct hfs_deferred;
struct hfs_deferred *hfs_defer_reserve(struct super_block *sb, u64 ino);
void hfs_defer_set_item(struct inode *inode, struct hfs_deferred *d);
void hfs_defer_set_new(struct inode *inode, struct hfs_deferred *d);
bool hfs_defer_is_fresh(struct super_block *sb, u64 ino);
int hfs_defer_flush_fresh(struct super_block *sb, unsigned long *from, unsigned long end, u32 max);	/* tree_lock in scrittura */
void hfs_defer_init(struct hfs_sb_info *sbi);
void hfs_defer_exit(struct hfs_sb_info *sbi);

/* ---- xattr.c ---- */
extern const struct xattr_handler * const hfs_xattr_handlers[];
ssize_t hfs_listxattr(struct dentry *dentry, char *buffer, size_t size);
int hfs_xattr_read(struct inode *inode, const char *full, void *buffer, size_t size);
int hfs_xattr_write_locked(struct inode *inode, const char *full, const void *value, size_t size, int flags);	/* tree_lock in scrittura */

/* ---- acl.c ---- */
struct posix_acl *hfs_get_inode_acl(struct inode *inode, int type, bool rcu);
int hfs_set_acl(struct mnt_idmap *idmap, struct dentry *dentry, struct posix_acl *acl, int type);
int hfs_acl_write_locked(struct inode *inode, struct posix_acl *acl, int type);		/* tree_lock in scrittura */
int hfs_drop_aux_items(struct super_block *sb, u64 ino);

/* ---- export.c ---- */
extern const struct export_operations hfs_export_ops;
void hfs_note_parent(struct super_block *sb, u64 dir, u64 parent);	/* tree_lock in scrittura */

/* ---- telemetry.c ---- */
void hfs_tele(struct inode *inode, u16 type, u64 off, u32 len);
void hfs_stat_add(struct inode *inode, int idx, u64 n);
void hfs_stats_touch(struct inode *inode, bool write);
void hfs_stats_load(struct inode *inode);
bool hfs_stats_take(struct inode *inode, struct hfs_stats_item *d);	/* falso: nulla di nuovo */
void hfs_inode_to_item(struct inode *inode, struct hfs_inode_item *d);
int hfs_stats_store(struct inode *inode);		/* tree_lock in scrittura */
void hfs_free_ring(struct hfs_sb_info *sbi);
long hfs_ioctl(struct file *file, unsigned int cmd, unsigned long arg);
int hfs_convert_inline(struct inode *inode);

/* ---- packed.c ---- */
int hfs_packed_read_folio(struct inode *inode, struct folio *folio);	/* folio bloccata; la sblocca */
#define HFS_HDD_RA_PAGES 256			/* finestra di lettura anticipata su HDD: 1 MiB */
#define HFS_HDD_RA_TAIL 32			/* blocchi letti oltre un chunk PACKED su HDD */
#define HFS_SSD_RA_TAIL 8
#define HFS_SEEK_NEAR 32			/* blocchi: entro questa distanza in avanti una lettura non e' un salto */
#define HFS_MEDIA_HDD 1
#define HFS_MEDIA_SSD 2
/* snapshot (snap.c) */
int hfs_snap_load(struct super_block *sb);			/* legge la tabella dal superblocco */
void hfs_ncache_init(struct super_block *sb);
void hfs_ncache_release(struct super_block *sb);			/* prima che il dispositivo si chiuda */
int hfs_snap_prepare(struct super_block *sb);			/* al montaggio rw: snap_map e blocchi degli snapshot */
long hfs_snap_ioctl(struct super_block *sb, unsigned int cmd, void __user *arg);
int hfs_snap_select(struct super_block *sb, const char *arg);	/* montaggio di uno snapshot: sceglie la radice */
void hfs_snap_mount_add(struct hfs_sb_info *sbi);
void hfs_snap_mount_del(struct hfs_sb_info *sbi);
int hfs_commit_locked(struct super_block *sb);			/* commit con tree_lock gia' preso in scrittura */
int hfs_trim_fs(struct super_block *sb, void __user *arg);	/* FITRIM */
void hfs_leaf_readahead(struct super_block *sb, const struct hfs_key *key);
void hfs_breadahead_range(struct super_block *sb, u64 start, u32 n);	/* legge in anticipo n blocchi contigui (una sola richiesta) */
void hfs_packed_readahead(struct inode *inode, struct readahead_control *rac);
/* codec.c */
const struct hfs_codec_ops *hfs_codec_use(struct super_block *sb, u32 id);
int hfs_codecs_load(struct super_block *sb);
void hfs_codecs_put(struct hfs_sb_info *sbi);
int hfs_packed_clone(struct inode *src, struct inode *dst);
int hfs_share_block(struct super_block *sb, u64 b);
int hfs_clone_step(struct super_block *sb, u64 src, struct inode *dst, u64 slb, u64 dlb, u64 max, u64 *done);
loff_t hfs_remap_file_range(struct file *file_in, loff_t pos_in, struct file *file_out, loff_t pos_out, loff_t len,
			    unsigned int remap_flags);
int hfs_packed_to_overlay(struct inode *inode);	/* PACKED -> base + estensioni: ripristino solo di cio' che si scrive */
int hfs_unpack_inode(struct inode *inode);		/* PACKED -> PLAIN; nessun lock tenuto dal chiamante tranne inode_lock */
int hfs_packed_drop(struct super_block *sb, u64 ino, bool *had);	/* tree_lock in scrittura */
int hfs_seg_close(struct super_block *sb);		/* tree_lock in scrittura; prima del commit */
long hfs_pack_ioctl(struct super_block *sb, unsigned int cmd, void __user *arg);
void hfs_packed_free(struct hfs_sb_info *sbi);
int hfs_stage_drop(struct super_block *sb, u64 ino);	/* elimina gli elementi STAGE e i loro riferimenti ai chunk (tree_lock in scrittura) */
int hfs_pack_discard_stage(struct inode *inode);	/* scarta l'archiviazione a campate in corso (se c'e'): da chiamare prima di modificare il file */
struct inode *hfs_get_reg(struct super_block *sb, u64 ino);

/* ---- extent.c (tree_lock in scrittura) ---- */
/* Mappa di un blocco logico (tree_lock in lettura): -ENOENT se e' un buco. */
/* ---- window.c ---- */
extern bool hfs_adaptive_window;
u32 hfs_win_blocks(struct hfs_tuner *t);
void hfs_win_new(struct hfs_sb_info *sbi);
void hfs_win_mount(struct hfs_sb_info *sbi);
void hfs_win_save(struct super_block *sb);
void hfs_win_start(struct hfs_tuner *t);
void hfs_win_done(struct hfs_tuner *t, u32 blocks, bool full);
int hfs_lookup_run(struct super_block *sb, u64 ino, u64 lblk, u32 max, u64 *phys, u32 *crc, u32 *n);
int hfs_map_blocks(struct super_block *sb, struct inode *inode, u64 lblk, u64 phys, u32 n, u32 *crc);
int hfs_map_block(struct super_block *sb, struct inode *inode, u64 lblk, u64 phys, u32 crc);
/* Elimina i blocchi con indice logico >= first (e l'eventuale estensione inline). Restituisce i blocchi liberati in *freed. */
/* Scambia tutte le estensioni (e i checksum) dei due inode. tree_lock in scrittura. */
int hfs_swap_extents(struct super_block *sb, u64 a, u64 b);
int hfs_truncate_extents(struct super_block *sb, u64 ino, u64 first, u64 *freed);
u64 hfs_prealloc_phys(struct super_block *sb, u64 ino, u64 lblk);
int hfs_extent_span(struct super_block *sb, u64 ino, u64 lblk, u64 end, bool *mapped, u64 *n);
int hfs_insert_prealloc(struct super_block *sb, u64 ino, u64 lblk, u64 phys, u32 n);
int hfs_punch_extents(struct super_block *sb, u64 ino, u64 first, u64 end, u64 *freed);

/* ---- dio.c ---- */
ssize_t hfs_dio_read(struct kiocb *iocb, struct iov_iter *to);
ssize_t hfs_dio_write(struct kiocb *iocb, struct iov_iter *from);

/* ---- falloc.c ---- */
long hfs_fallocate(struct file *file, int mode, loff_t offset, loff_t len);

/* ---- inode.c ---- */
struct inode *hfs_iget(struct super_block *sb, u64 ino);
struct inode *hfs_alloc_vfs_inode(struct inode *dir, umode_t mode, dev_t rdev);
struct inode *hfs_new_inode(struct inode *inode);
int hfs_update_inode(struct inode *inode);		/* tree_lock in scrittura */
void hfs_evict_inode(struct inode *inode);
int hfs_destroy_inode_items(struct super_block *sb, u64 ino);
bool hfs_reclaim_queue(struct super_block *sb, u64 ino);
int hfs_drop_objects_leaf(struct super_block *sb, const u64 *inos, u32 nr);	/* quanti eliminati; tree_lock in scrittura */
bool hfs_reclaim_drain(struct hfs_sb_info *sbi);
void hfs_reclaim_init(struct hfs_sb_info *sbi);
void hfs_reclaim_exit(struct hfs_sb_info *sbi);
int hfs_write_inode(struct inode *inode, struct writeback_control *wbc);
int hfs_inline_to_plain(struct inode *inode);
int hfs_setattr(struct mnt_idmap *idmap, struct dentry *dentry, struct iattr *attr);
int hfs_fsync(struct file *file, loff_t start, loff_t end, int datasync);

/* ---- namei.c ---- */
u64 hfs_name_hash(const char *name, unsigned int len);
int hfs_find_dirent(struct super_block *sb, u64 dir, const unsigned char *name,
		    unsigned int len, u64 *ino);
/* ---- lazycreate.c: file creati ma ancora senza voce nell'albero ---- */
struct hfs_lc;
bool hfs_lc_on(void);				/* parametro lazy_create */
bool hfs_lc_full(struct super_block *sb);
bool hfs_lc_any(struct super_block *sb);
struct hfs_lc *hfs_lc_new(u64 dir, const char *name, unsigned int len);
void hfs_lc_add(struct super_block *sb, struct hfs_lc *e, u64 ino, u8 ftype);
bool hfs_lc_find(struct super_block *sb, u64 dir, const char *name, unsigned int len, u64 *ino);
bool hfs_lc_remove(struct super_block *sb, u64 dir, const char *name, unsigned int len, bool *hash_left);
void hfs_lc_hashes(struct super_block *sb, u64 dir, void (*add)(void *arg, u64 hash), void *arg);
bool hfs_lc_has_dir(struct super_block *sb, u64 dir);
int hfs_lc_flush(struct super_block *sb);		/* queste tre: tree_lock in scrittura */
int hfs_lc_flush_dir(struct super_block *sb, u64 dir);
int hfs_lc_flush_section(struct super_block *sb);
void hfs_lc_before_writeback(struct super_block *sb, u64 ino);
void hfs_lc_init(struct hfs_sb_info *sbi);
void hfs_lc_exit(struct hfs_sb_info *sbi);
int hfs_dirent_add(struct super_block *sb, u64 dir, const unsigned char *name, unsigned int len, u64 ino, u8 ftype);

/* ---- dirrm.c: nomi cancellati ma ancora nell'albero ---- */
struct hfs_dirrm;
uint hfs_dirrm_mode(void);
bool hfs_dirrm_short(struct super_block *sb);	/* parametro lazy_unlink */
bool hfs_dirrm_hidden(struct super_block *sb, u64 dir, const char *name, unsigned int len);
struct hfs_dirrm *hfs_dirrm_new(u64 dir, const char *name, unsigned int len);
bool hfs_dirrm_add(struct super_block *sb, struct hfs_dirrm *e);
int hfs_dirrm_flush(struct super_block *sb);		/* tree_lock in scrittura */
void hfs_dirrm_init(struct hfs_sb_info *sbi);
void hfs_dirrm_exit(struct hfs_sb_info *sbi);
int hfs_dirent_del(struct super_block *sb, u64 dir, const unsigned char *name, unsigned int len, bool *gone);

/* ---- dirindex.c: nomi di una cartella in memoria (i_rwsem della cartella) ---- */
struct hfs_dirindex;
struct hfs_dirindex *hfs_didx_new(void);
void hfs_didx_free(struct hfs_dirindex *x);
void hfs_didx_attach(struct inode *dir, struct hfs_dirindex *x);
bool hfs_didx_absent(struct inode *dir, u64 hash, bool load);
bool hfs_didx_checking(void);
void hfs_didx_add(struct inode *dir, u64 hash);
void hfs_didx_del(struct inode *dir, u64 hash);

/* ---- file.c ---- */
int hfs_lookup_block(struct super_block *sb, u64 ino, u64 lblk, u64 *phys, u32 *crc);
int hfs_convert_inline_folio(struct inode *inode, struct folio *folio);
bool hfs_has_prealloc(struct inode *inode, u64 lblk);
int hfs_get_block(struct inode *inode, sector_t iblock, struct buffer_head *bh, int create);

extern const struct inode_operations hfs_dir_iops;
extern const struct file_operations hfs_dir_fops;
extern const struct inode_operations hfs_file_iops;
extern const struct file_operations hfs_file_fops;
extern const struct address_space_operations hfs_aops;
int hfs_gap_init(void);
void hfs_gap_exit(void);
extern const struct inode_operations hfs_symlink_iops;
extern const struct inode_operations hfs_special_iops;

#endif
