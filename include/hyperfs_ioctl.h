/* SPDX-License-Identifier: GPL-2.0-or-later WITH Linux-syscall-note */
/*
 * HyperFS - interfaccia fra modulo e orchestratore (F4).
 *
 * Gli ioctl si emettono su un descrittore qualsiasi del volume (di solito la radice): gli inode si
 * indicano per numero. Quelli che modificano richiedono CAP_SYS_ADMIN.
 */
#ifndef HYPERFS_IOCTL_H
#define HYPERFS_IOCTL_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/ioctl.h>
#else
#include <linux/types.h>
#include <sys/ioctl.h>
#endif

#define HFS_IOC_MAGIC		'H'

/* ---- eventi (anello per volume, 4096 voci; se l'orchestratore e' lento le voci vecchie si perdono) ---- */
enum hfs_event_type {
	HFS_EV_OPEN = 1,	/* apertura normale */
	HFS_EV_OPEN_EXEC,	/* apertura per esecuzione (FMODE_EXEC) */
	HFS_EV_MMAP_EXEC,	/* mmap con PROT_EXEC */
	HFS_EV_READ,		/* off, len: intervallo letto dall'utente */
	HFS_EV_WRITE,		/* off, len: intervallo scritto */
	HFS_EV_READAHEAD,	/* off, len: pagina letta dal DISCO (non dalla cache) */
	HFS_EV_CLOSE,
};

struct hfs_event {
	__u64 seq;		/* numero progressivo, da 0 */
	__u64 ns;		/* CLOCK_MONOTONIC */
	__u64 ino;
	__u64 gen;		/* generazione dell'inode */
	__u64 off;
	__u32 len;
	__u32 pid;
	__u32 comm_hash;	/* FNV-1a 32 bit del nome del processo */
	__u16 type;
	__u16 flags;
};

#define HFS_RING_ENTRIES	4096

struct hfs_ioc_events {
	__u64 since;		/* in: primo numero richiesto */
	__u64 buf;		/* in: puntatore a hfs_event[max] */
	__u32 max;		/* in */
	__u32 nret;		/* out */
	__u64 next;		/* out: da passare come since la prossima volta */
	__u64 dropped;		/* out: voci perse (sovrascritte prima di essere lette) in totale */
};

/* ---- informazioni sul volume ---- */
struct hfs_ioc_info {
	__u64 gen;		/* generazione committata */
	__u64 total_blocks;
	__u64 free_blocks;	/* subito usabili */
	__u64 pending_blocks;	/* liberati nella transazione corrente, usabili dopo il commit */
	__u64 used_blocks;
	__u64 ev_next;		/* prossimo numero di evento */
	__u64 ev_dropped;
	__u32 block_size;
	__u32 telemetry;	/* 1 se attiva */
	__u32 ring_entries;
	__u32 rotational;	/* dal profilo del supporto */
	__u32 profile_measured;
	__u32 rand_read_ns;
	__u32 seq_read_ns;
	__u8  uuid[16];
	/* foglia PACKED */
	__u64 chunks;		/* chunk distinti */
	__u64 chunk_refs;	/* riferimenti ai chunk */
	__u64 chunk_raw_bytes;	/* byte decompressi dei chunk distinti */
	__u64 chunk_stored_bytes; /* byte memorizzati */
	__u64 packed_files;
	__u32 dicts;		/* dizionari persistiti */
	__u32 pad2;
	__u64 dict_bytes;
	__u64 dcache_bytes;	/* cache dei dizionari: memoria usata */
	__u64 dcache_evict;	/* dizionari espulsi per il tetto cache_kb */
	__u64 dcache_load;	/* dizionari caricati dal disco */
	__u32 zws_alloc;	/* spazi di lavoro zstd allocati */
	__u32 zws_max;		/* tetto di decompressioni concorrenti */
	__u64 zws_waits;	/* decompressioni che hanno dovuto aspettare uno spazio */
	__u64 decomp;		/* decompressioni zstd eseguite */
	__u64 cc_bytes, cc_hits, cc_miss, cc_evict;	/* cache dei chunk decompressi */
	__u64 resv_blocks;	/* blocchi prenotati per pagine sporche */
	__u64 resv_fail;	/* scritture rifiutate per mancanza di spazio prenotabile */
	__u32 media;		/* 1 = disco rotante, 2 = SSD (deciso al montaggio, parametro media) */
	__u32 discard_on;	/* discard dei blocchi liberati attivo */
	__u64 discard_runs, discard_blocks, discard_fail, trim_blocks;	/* discard emessi a ogni commit (runs, blocchi, errori) e blocchi da FITRIM */
	__u64 seqs, seq_refs;	/* nodi di sequenza condivisi e loro riferimenti (dedup gerarchica) */
	__u64 repaired;		/* nodi riparati dalla copia dal montaggio (metadati doppi) */
	__u64 tree_nodes, meta_resv, meta_resv_peak;	/* nodi del B-tree vivo, blocchi di metadati prenotati ora (dinamica) e al massimo */
	__u32 tree_height, pad_meta;	/* livelli del B-tree */
	__u64 rd_chunks, rd_seeks, rd_seek_blocks;	/* letture di chunk dal disco, di cui salti (non di seguito all'ultima) e distanza totale in blocchi */
};

/* ---- contatori per inode (persistenti: item STATS) ---- */
struct hfs_ioc_stat {
	__u64 ino;		/* in */
	__u64 gen;		/* out: generazione (per SWAP_LEAF) */
	__u64 size;
	__u64 nbytes;
	__u64 reads, writes, opens, execs;
	__u64 bytes_read, bytes_written, disk_reads;
	__u64 last_access_ns;	/* CLOCK_REALTIME */
	__u64 last_write_ns;
	__u32 leaf_type;
	__u32 class_id;
	__u32 open_count;	/* aperture in questo momento */
	__u32 pad;
};

struct hfs_ioc_class { __u64 ino; __u32 class_id; __u32 pad; };

/*
 * Scambio verificato: l'inode `staging` contiene (scritto con scritture normali) la nuova disposizione
 * dello stesso contenuto di `ino`. Il kernel richiede: stessa dimensione, generazione di `ino` uguale a
 * expect_gen, nessuno dei due aperto, contenuto IDENTICO byte per byte (letto con verifica dei checksum);
 * poi scambia le estensioni e il tipo di foglia in UNA transazione. `staging` conserva le vecchie
 * estensioni (l'orchestratore lo cancella). Errori: ESTALE generazione, EBUSY aperto, EINVAL
 * dimensione/tipo, EILSEQ contenuto diverso, ENOSPC, EPERM.
 */
struct hfs_ioc_swap {
	__u64 ino;
	__u64 expect_gen;
	__u64 staging_ino;
	__u32 flags;		/* 0 */
	__u32 pad;
};

struct hfs_ioc_promote { __u64 ino; __u32 leaf_type; __u32 pad; };	/* out: tipo di foglia dopo */
struct hfs_ioc_ino { __u64 ino; };

/*
 * Archiviazione (foglia PACKED). L'orchestratore ha gia' diviso il file in chunk, calcolato BLAKE3 e compresso;
 * il kernel NON si fida: ricostruisce ogni chunk e lo confronta byte per byte con il file (anche quando il chunk
 * esiste gia': la deduplicazione e' verificata, non presunta). Poi, in UNA transazione, crea i chunk nuovi, aumenta i
 * riferimenti di quelli esistenti e sostituisce le estensioni PLAIN con quelle PACKED. Non forza il commit: fino al commit
 * differito (o a un fsync) resta valido lo stato vecchio, e archiviazioni ravvicinate condividono lo stesso segmento.
 * Requisiti: file regolare PLAIN (non inline), dimensione qualsiasi (a campate oltre HFS_PACK_CALL_MAX_BYTES), generazione uguale a expect_gen, nessuno lo ha
 * aperto, la somma dei raw_len e' la dimensione. `data` contiene, in ordine, i comp_len byte di ogni chunk con
 * comp_len > 0 (con comp_len == 0 il chunk deve esistere gia'). Errori: ESTALE, EBUSY, EINVAL, EILSEQ (contenuto
 * diverso), EEXIST (stesso id, impronta diversa), EFBIG, ENOSPC (anche per frammentazione: servono run contigue),
 * EPERM.
 */
struct hfs_pack_chunk {
	__u8  hash[32];
	__u32 raw_len;
	__u32 comp_len;
	__u8  codec;		/* enum hfs_codec (stesso valore del formato su disco) */
	__u8  enc;		/* HFS_ENC_*: il chunk e' contenuto decodificato di un gruppo; 0 = byte del file */
	__u16 dict_id;		/* 0 = nessun dizionario; richiede codec ZSTD e un dizionario esistente (ENOENT altrimenti) */
	__u8  enc_first;	/* 1 sul primo chunk di ogni gruppo */
	__u8  enc_eol;
	__u16 enc_width;	/* uguali in tutti i chunk del gruppo */
};
/*
 * Un gruppo (chunk consecutivi con enc != 0 a partire da enc_first) e' un tratto codificato del file: i raw_len sono del
 * contenuto decodificato (in tutto al piu' HFS_ENC_MAX_DECODED, al piu' HFS_SEQ_MAX_REFS chunk). Il kernel li decodifica,
 * ricodifica e confronta con il file; poi crea un nodo di sequenza con codec. La somma delle lunghezze della campata
 * conta per ogni gruppo la lunghezza CODIFICATA.
 */

struct hfs_ioc_pack {
	__u64 ino;
	__u64 expect_gen;
	__u64 chunks;		/* puntatore a hfs_pack_chunk[nchunks] */
	__u64 data;		/* puntatore ai byte compressi */
	__u64 data_len;
	__u32 nchunks;
	__u32 flags;		/* 0, HFS_PACK_PART, HFS_PACK_ABORT */
	__u32 new_chunks;	/* out */
	__u32 dedup_chunks;	/* out: chunk gia' presenti (anche piu' occorrenze nello stesso file) */
	__u64 stored_bytes;	/* out: byte scritti per i chunk nuovi */
	__u64 offset;		/* offset logico della campata (0 = inizio); deve coincidere con la fine di quanto gia' archiviato */
	__u64 pad;
};

/*
 * File di qualsiasi dimensione: l'archiviazione si fa a campate (al piu' HFS_PACK_CALL_MAX_BYTES e HFS_PACK_CALL_MAX_CHUNKS
 * per chiamata). Ogni chiamata ha `offset` = fine della campata precedente (0 per la prima) e i chunk della campata; con
 * HFS_PACK_PART la campata e' parziale: il kernel verifica e memorizza i chunk e li tiene da parte, il file resta PLAIN e
 * leggibile. La chiamata senza PART e' l'ultima: deve arrivare esattamente alla dimensione del file e rende il file PACKED
 * in modo atomico. Con offset 0 e senza PART e' l'archiviazione in una chiamata sola. Una scrittura, un troncamento, la
 * cancellazione del file o una nuova chiamata con offset 0 scartano la parte archiviata (ESTALE alla chiamata successiva);
 * HFS_PACK_ABORT la scarta esplicitamente (nchunks = 0). La campata iniziale controlla expect_gen.
 */
#define HFS_PACK_PART	1u
#define HFS_PACK_ABORT	2u

/* Ripristino: il file torna PLAIN (il kernel decomprime, verifica i crc32c e ricostruisce i checksum dei blocchi). */
struct hfs_ioc_unpack {
	__u64 ino;
	__u64 expect_gen;
	__u32 flags;		/* 0 */
	__u32 pad;
};

/* ---- dizionari persistiti e operazioni sui chunk (tutte richiedono CAP_SYS_ADMIN) ---- */
struct hfs_dict_info {
	__u32 id, size, refs, zdict_id, crc, nblocks;
	__u64 created_ns;
	__u8  label[24];
	__u32 node;		/* nodo NUMA d'origine, -1 = nessuno */
	__u32 pad;
};
/* Aggiunge un dizionario zstd formattato (<= 32 KiB). Se esiste gia' uno con gli stessi byte restituisce quello (existed = 1). */
#define HFS_DICT_F_NODE		1u	/* flags: bit 0 = c'e' un nodo d'origine, in flags >> 8 */
struct hfs_ioc_dict_add { __u64 data; __u32 size; __u32 flags; __u8 label[24]; __u32 id; __u32 existed; };
struct hfs_ioc_dict_list { __u64 buf; __u32 max; __u32 nret; };	/* hfs_dict_info[max], in ordine di id */
struct hfs_ioc_dict_read { __u64 buf; __u32 id; __u32 buflen; __u32 size; __u32 pad; };
struct hfs_ioc_dict_del { __u32 id; __u32 pad; };			/* EBUSY se refs > 0 */

struct hfs_chunk_info { __u64 id; __u32 raw_len, comp_len, refs; __u16 dict_id; __u8 codec; __u8 pad; __u64 seg_start; __u32 seg_off; __u32 pad2; };
/* Elenca i chunk con id >= since, in ordine di id; finito quando nret < max. next = id da cui riprendere. */
struct hfs_ioc_chunk_list { __u64 since; __u64 buf; __u32 max; __u32 nret; __u64 next; };
/* Contenuto decompresso di un chunk (verificato: crc32c e lunghezza). */
struct hfs_ioc_chunk_read { __u64 id; __u64 buf; __u32 buflen; __u32 len; };
/*
 * Ricomprime un chunk esistente (stesso contenuto, altro dizionario/codec). Il kernel decomprime i byte ricevuti e li
 * confronta con il contenuto attuale del chunk (EILSEQ se diverso); poi, in una transazione, li scrive in un
 * segmento, aggiorna l'elemento CHUNK e i contatori dei dizionari. Nessun file cambia.
 */
struct hfs_ioc_chunk_recomp { __u64 id; __u64 data; __u32 comp_len; __u16 dict_id; __u8 codec; __u8 pad; __u32 old_comp_len; __u32 pad2; };

/*
 * Compattamento dei segmenti. SEG_LIST elenca i segmenti (start >= since). CHUNK_MOVE sposta i chunk indicati
 * nel segmento aperto copiando i byte memorizzati (crc32c verificato, nessuna modifica al contenuto): un segmento
 * che resta senza chunk vivi viene liberato. Un chunk che sta nel segmento aperto della transazione corrente o che
 * non si riesce a spostare (ENOSPC, EIO) e' saltato: il resto del gruppo prosegue.
 */
struct hfs_seg_info { __u64 start; __u32 nblocks, live, used, pad; };
struct hfs_ioc_seg_list { __u64 since; __u64 buf; __u32 max; __u32 nret; __u64 next; };
struct hfs_ioc_chunk_move { __u64 ids; __u32 n; __u32 moved; __u64 bytes_moved; __u32 skipped; __u32 pad; };

/*
 * Chunk di un file PACKED, nell'ordine del file (con la posizione fisica): serve alla politica di riordino fisico.
 * skip = primo riferimento da restituire; total = riferimenti del file (con ripetizioni, se un chunk compare piu' volte).
 * Un file non PACKED ha total = 0.
 */
struct hfs_ioc_file_chunks { __u64 ino; __u64 skip; __u64 buf; __u32 max; __u32 nret; __u64 total; };

/*
 * Dedup gerarchica. FILE_REFS elenca i riferimenti di primo livello di un file PACKED (stessa struttura di FILE_CHUNKS in
 * ingresso); SEQ_APPLY applica in sequenza operazioni di fattorizzazione sul vettore dei riferimenti di primo livello del
 * file e riscrive gli elementi una volta sola. Ogni operazione sostituisce refs[start, start+count) con un solo
 * riferimento a una sequenza: seq_id = 0 crea una sequenza nuova con quei riferimenti (id restituito in out_id); altrimenti
 * il kernel verifica che la sequenza esistente abbia ESATTAMENTE la stessa successione di chunk e la riusa.
 */
struct hfs_ref_info { __u64 id; __u32 len; __u8 kind; __u8 depth; __u16 pad; __u32 refs; __u32 pad2; };
#define HFS_REF_CHUNK	0
#define HFS_REF_SEQ	1
#define HFS_REF_ENC	2	/* nodo con codec: opaco per la deduplicazione */
struct hfs_seq_op { __u32 start, count, seq_id, out_id; };
struct hfs_ioc_seq_apply { __u64 ino; __u64 expect_gen; __u64 ops; __u32 nops; __u32 done; __u64 nrefs_after; };
#define HFS_SEQ_OPS_MAX	4096u
#define HFS_SEQ_READ_MAX	89u	/* = HFS_SEQ_MAX_REFS */
/* SEQ_READ: figli di una sequenza (hfs_ref_info; per un figlio sequenza anche profondita' e conteggio). */
struct hfs_ioc_seq_read { __u64 id; __u64 buf; __u32 max, nret; __u64 len; __u32 depth, refs; __u32 nrefs, pad; };

/* Snapshot: creazione (nome in, id/radice/generazione out), eliminazione per id, elenco. */
struct hfs_ioc_snap { __u32 id, flags; __u64 root_blocknr, root_gen, created_ns; __u8 name[40]; };
struct hfs_ioc_snap_list { __u64 buf; __u32 max, nret, total, pad; };

/*
 * TREE_LAYOUT: disposizione fisica dei nodi foglia del B-tree. Il B-tree e' COW: ogni modifica porta una foglia in un
 * blocco nuovo, e con il tempo l'ordine delle chiavi non segue piu' l'ordine dei blocchi (ogni scansione e' una sequenza di
 * salti). Con HFS_TREE_MEASURE si misura soltanto (tutto l'albero); altrimenti si riportano in ordine di chiave, in una
 * zona libera contigua, fino a max_moves foglie a partire da from, saltando quelle gia' di seguito alla precedente.
 * Si ripete con from = next finche' done. prev_blk passa da una chiamata alla successiva (0 la prima volta).
 */
#define HFS_TREE_MEASURE	1u
struct hfs_ioc_tree_layout {
	__u64 from_obj, from_off; __u8 from_type, pad[7];	/* chiave da cui partire (tutto zero = dall'inizio) */
	__u32 max_moves, flags;
	__u64 prev_blk;						/* in/out: blocco dell'ultima foglia vista */
	__u64 next_obj, next_off; __u8 next_type, done, pad2[6];	/* out: da dove riprendere */
	__u64 leaves, runs, seek_blocks;			/* out: foglie viste, sequenze contigue, somma delle distanze fra foglie consecutive */
	__u64 moved, kept, region_start, region_len;		/* out: spostate, lasciate dov'erano, zona di destinazione */
	__u64 nodes;						/* out: nodi dell'albero */
};

/* Quote: kind 0 = utente, 1 = gruppo. Limiti 0 = illimitato; blocchi da 4 KiB (dimensione logica). */
struct hfs_ioc_quota {
	__u32 kind, id;
	__u64 blk_used, ino_used, blk_soft, blk_hard, ino_soft, ino_hard;
	__u64 grace_left_s;		/* se over_soft: secondi di grazia rimasti (0 = scaduta: si rifiuta) */
	__u32 over_soft, pad;
};
struct hfs_ioc_quota_list { __u64 buf; __u32 max, nret, total, pad; };

/*
 * SCRUB: un passo di verifica (vedi kmod/scrub.c). Si parte con la chiave a zero e si ripete con from = next finche' done.
 * snap_id != 0 verifica l'albero di uno snapshot. max_blocks = budget di letture per il passo (almeno un elemento avanza).
 */
#define HFS_SCRUB_NODE		1
#define HFS_SCRUB_DATA		2
#define HFS_SCRUB_CHUNK		3
#define HFS_SCRUB_DICT		4
#define HFS_SCRUB_SUPER		5
#define HFS_SCRUB_SNAPTABLE	6
#define HFS_SCRUB_IO		7
struct hfs_scrub_err { __u32 type, pad; __u64 block, obj, off; };	/* obj = inode, id del chunk/dizionario */
struct hfs_ioc_scrub {
	__u64 from_obj, from_off; __u8 from_type, pad[7];
	__u32 max_blocks, snap_id, nerr_max, nerr;
	__u64 errbuf;						/* struct hfs_scrub_err[nerr_max] */
	__u64 next_obj, next_off; __u8 next_type, done, pad2[6];
	__u64 blocks, nodes, data_blocks, chunks, dicts, items, errors, skipped, repaired;
};

#define HYPERFS_IOC_INFO		_IOR(HFS_IOC_MAGIC, 1, struct hfs_ioc_info)
#define HYPERFS_IOC_SET_TELEMETRY	_IOW(HFS_IOC_MAGIC, 2, __u32)
#define HYPERFS_IOC_EVENTS		_IOWR(HFS_IOC_MAGIC, 3, struct hfs_ioc_events)
#define HYPERFS_IOC_GET_STATS		_IOWR(HFS_IOC_MAGIC, 4, struct hfs_ioc_stat)
#define HYPERFS_IOC_SET_CLASS		_IOW(HFS_IOC_MAGIC, 5, struct hfs_ioc_class)
#define HYPERFS_IOC_SWAP_LEAF		_IOW(HFS_IOC_MAGIC, 6, struct hfs_ioc_swap)
#define HYPERFS_IOC_PROMOTE		_IOWR(HFS_IOC_MAGIC, 7, struct hfs_ioc_promote)
#define HYPERFS_IOC_DROP_CACHED		_IOW(HFS_IOC_MAGIC, 8, struct hfs_ioc_ino)
#define HYPERFS_IOC_PACK		_IOWR(HFS_IOC_MAGIC, 9, struct hfs_ioc_pack)
#define HYPERFS_IOC_UNPACK		_IOW(HFS_IOC_MAGIC, 10, struct hfs_ioc_unpack)
#define HYPERFS_IOC_DICT_ADD		_IOWR(HFS_IOC_MAGIC, 11, struct hfs_ioc_dict_add)
#define HYPERFS_IOC_DICT_LIST		_IOWR(HFS_IOC_MAGIC, 12, struct hfs_ioc_dict_list)
#define HYPERFS_IOC_DICT_READ		_IOWR(HFS_IOC_MAGIC, 13, struct hfs_ioc_dict_read)
#define HYPERFS_IOC_DICT_DEL		_IOW(HFS_IOC_MAGIC, 14, struct hfs_ioc_dict_del)
#define HYPERFS_IOC_CHUNK_LIST		_IOWR(HFS_IOC_MAGIC, 15, struct hfs_ioc_chunk_list)
#define HYPERFS_IOC_CHUNK_READ		_IOWR(HFS_IOC_MAGIC, 16, struct hfs_ioc_chunk_read)
#define HYPERFS_IOC_SEG_LIST		_IOWR(HFS_IOC_MAGIC, 18, struct hfs_ioc_seg_list)
#define HYPERFS_IOC_CHUNK_MOVE		_IOWR(HFS_IOC_MAGIC, 19, struct hfs_ioc_chunk_move)
#define HYPERFS_IOC_FILE_CHUNKS	_IOWR(HFS_IOC_MAGIC, 20, struct hfs_ioc_file_chunks)
#define HYPERFS_IOC_SNAP_CREATE		_IOWR(HFS_IOC_MAGIC, 21, struct hfs_ioc_snap)
#define HYPERFS_IOC_SNAP_DELETE		_IOW(HFS_IOC_MAGIC, 22, __u32)
#define HYPERFS_IOC_SNAP_LIST		_IOWR(HFS_IOC_MAGIC, 23, struct hfs_ioc_snap_list)
#define HYPERFS_IOC_FILE_REFS		_IOWR(HFS_IOC_MAGIC, 24, struct hfs_ioc_file_chunks)
#define HYPERFS_IOC_SEQ_APPLY		_IOWR(HFS_IOC_MAGIC, 25, struct hfs_ioc_seq_apply)
#define HYPERFS_IOC_TREE_LAYOUT	_IOWR(HFS_IOC_MAGIC, 27, struct hfs_ioc_tree_layout)
#define HYPERFS_IOC_QUOTA_SET		_IOW(HFS_IOC_MAGIC, 28, struct hfs_ioc_quota)
#define HYPERFS_IOC_QUOTA_GET		_IOWR(HFS_IOC_MAGIC, 29, struct hfs_ioc_quota)
#define HYPERFS_IOC_QUOTA_LIST		_IOWR(HFS_IOC_MAGIC, 30, struct hfs_ioc_quota_list)
#define HYPERFS_IOC_SCRUB		_IOWR(HFS_IOC_MAGIC, 31, struct hfs_ioc_scrub)
/*
 * Ridimensiona il volume montato. blocks = nuova dimensione in blocchi da 4 KiB (0 = tutto il dispositivo). La riduzione
 * riesce solo se nessun blocco in uso (ne' di uno snapshot) sta oltre la nuova fine: -ENOSPC altrimenti. In uscita
 * blocks e' la dimensione ottenuta.
 */
struct hfs_ioc_resize { __u64 blocks; };
#define HYPERFS_IOC_RESIZE		_IOWR(HFS_IOC_MAGIC, 32, struct hfs_ioc_resize)
#define HYPERFS_IOC_SEQ_READ		_IOWR(HFS_IOC_MAGIC, 26, struct hfs_ioc_seq_read)
#define HYPERFS_IOC_CHUNK_RECOMP	_IOWR(HFS_IOC_MAGIC, 17, struct hfs_ioc_chunk_recomp)

#endif
