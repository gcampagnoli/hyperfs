/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * HyperFS - formato su disco (bozza v0, fase F1/F2).
 *
 * Condiviso fra modulo kernel (C) e user space (C++23). Tutti i campi sono
 * little endian. Blocchi da 4 KiB.
 *
 * Checksum: crc32c (poli riflesso 0x82F63B78) con seme 0xFFFFFFFF e SENZA
 * inversione finale, cioe' esattamente il valore restituito da crc32c() del
 * kernel chiamata con seme ~0.
 */
#ifndef HYPERFS_FORMAT_H
#define HYPERFS_FORMAT_H

#ifdef __KERNEL__
#include <linux/types.h>
typedef __le16 hfs_le16;
typedef __le32 hfs_le32;
typedef __le64 hfs_le64;
typedef __u8 hfs_u8;
#else
#include <stdint.h>
typedef uint16_t hfs_le16;
typedef uint32_t hfs_le32;
typedef uint64_t hfs_le64;
typedef uint8_t hfs_u8;
#endif

#define HFS_BLOCK_SIZE		4096u
#define HFS_BLOCK_SHIFT		12
#define HFS_NODE_MAGIC		0x314e4648u	/* "HFN1" */
#define HFS_SB_COPIES		2		/* blocchi 0 e 1 */
#define HFS_FIRST_DATA_BLOCK	2
#define HFS_ROOT_INO		1
#define HFS_MAX_NAME		255
#define HFS_FORMAT_VERSION	1

/* Offset delle voci DIR_ENTRY = FNV-1a 64 bit del nome AND maschera (collisioni: voci impacchettate nello stesso elemento).
 * 62 bit: il cookie di readdir (2 + offset) deve stare in un loff_t positivo. */
#define HFS_NAME_HASH_MASK	0x3fffffffffffffffULL
#define HFS_FNV_OFFSET		0xcbf29ce484222325ULL
#define HFS_FNV_PRIME		0x100000001b3ULL

/* Tipi di elemento (campo type della chiave). */
enum hfs_item_type {
	HFS_INODE_ITEM		= 1,
	HFS_DIR_ENTRY_ITEM	= 2,
	HFS_XATTR_ITEM		= 3,	/* riservato */
	HFS_FILE_EXTENT_ITEM	= 4,
	HFS_CSUM_ITEM		= 5,	/* crc32c per blocco di un'estensione */
	HFS_STATS_ITEM		= 6,	/* contatori d'uso persistenti dell'inode */
	HFS_CHUNK_ITEM		= 7,	/* chunk di contenuto (foglia PACKED): (HFS_CHUNK_OBJ, CHUNK, id) */
	HFS_SEGMENT_ITEM	= 8,	/* segmento di blocchi che ospita i chunk: (HFS_CHUNK_OBJ, SEGMENT, blocco iniziale) */
	HFS_DICT_ITEM		= 9,	/* dizionario zstd: (HFS_CHUNK_OBJ, DICT, dict_id) */
	HFS_BASE_ITEM		= 13,	/* base di un file PACKED scritto in parte: come gli elementi PACKED (HFS_INO_OVERLAY) */
	HFS_QUOTA_ITEM		= 12,	/* limiti di quota: (HFS_CHUNK_OBJ, QUOTA, tipo<<32 | id); tipo 0 = utente, 1 = gruppo */
	HFS_SEQ_ITEM		= 11,	/* sequenza condivisa di riferimenti: (HFS_CHUNK_OBJ, SEQ, seq_id) */
	HFS_STAGE_ITEM		= 10,	/* archiviazione a campate in corso: (ino, STAGE, offset del primo chunk), come un elemento PACKED */
};

/* Tipi di foglia (campo leaf_type dell'inode). */
enum hfs_leaf_type {
	HFS_LEAF_PLAIN		= 0,	/* estensioni semplici (riserva) */
	HFS_LEAF_INLINE		= 1,
	HFS_LEAF_PACKED		= 2,	/* contenuto = sequenza di chunk (compressi, deduplicati) */
};

/* Tipo di estensione. */
enum hfs_extent_kind {
	HFS_EXT_INLINE		= 0,	/* dati subito dopo l'intestazione */
	HFS_EXT_PLAIN		= 1,	/* intervallo fisico di blocchi */
	HFS_EXT_PACKED		= 2,	/* sequenza di riferimenti a chunk (vedi hfs_packed_extent) */
	HFS_EXT_PREALLOC	= 3,	/* blocchi riservati da fallocate, senza CSUM: si leggono come zeri; la prima
					 * scrittura va in quegli stessi blocchi (se non sono condivisi) e diventano PLAIN */
};

/* Tipo del file nelle voci di directory (valori DT_*). */
enum hfs_ftype {
	HFS_FT_UNKNOWN = 0, HFS_FT_FIFO = 1, HFS_FT_CHR = 2, HFS_FT_DIR = 4,
	HFS_FT_BLK = 6, HFS_FT_REG = 8, HFS_FT_LNK = 10, HFS_FT_SOCK = 12,
};

/* Un'estensione PLAIN non supera questo numero di blocchi (item CSUM <= 1 KiB). */
#define HFS_MAX_EXTENT_BLOCKS	256u
/* File piu' piccoli o uguali a questo valore finiscono INLINE. */
#define HFS_MAX_INLINE		1024u
/* Lunghezza massima di un symlink (sempre INLINE). */
#define HFS_MAX_SYMLINK		1024u
/* Ogni elemento di foglia deve stare in mezza foglia: dimensione massima dei dati. */
#define HFS_MAX_ITEM_DATA	1100u

struct hfs_key {
	hfs_le64 objectid;
	hfs_le64 offset;
	hfs_u8   type;
	hfs_u8   pad[7];
} __attribute__((packed));			/* 24 byte */

struct hfs_node_header {
	hfs_le32 csum;		/* crc32c dei byte [4, 4096) */
	hfs_le32 magic;
	hfs_le64 blocknr;
	hfs_le64 gen;
	hfs_le32 nritems;
	hfs_u8   level;		/* 0 = foglia */
	hfs_u8   pad[3];
} __attribute__((packed));			/* 32 byte */

/* Foglia: intestazione, poi hfs_leaf_item[], poi i dati, impilati dal fondo. */
struct hfs_leaf_item {
	struct hfs_key key;
	hfs_le32 data_off;	/* dall'inizio del blocco */
	hfs_le32 data_size;
} __attribute__((packed));			/* 32 byte */

/* Nodo interno: intestazione, poi hfs_node_ptr[]. */
struct hfs_node_ptr {
	struct hfs_key key;	/* chiave minima del sottoalbero */
	hfs_le64 blocknr;
	hfs_le64 gen;
} __attribute__((packed));			/* 40 byte */

#define HFS_LEAF_MAX_PAYLOAD	(HFS_BLOCK_SIZE - sizeof(struct hfs_node_header))
#define HFS_NODE_MAX_PTRS	((HFS_BLOCK_SIZE - sizeof(struct hfs_node_header)) / sizeof(struct hfs_node_ptr))

struct hfs_inode_item {
	hfs_le64 gen;
	hfs_le64 size;
	hfs_le64 nbytes;	/* spazio occupato su disco */
	hfs_le64 atime_ns;
	hfs_le64 mtime_ns;
	hfs_le64 ctime_ns;
	hfs_le64 rdev;
	hfs_le32 nlink;
	hfs_le32 mode;
	hfs_le32 uid;
	hfs_le32 gid;
	hfs_le32 flags;
	hfs_u8   leaf_type;
	hfs_u8   class_id;	/* classe di spazio assegnata dall'orchestratore */
	hfs_u8   pad[2];
} __attribute__((packed));

/*
 * Chiave (dir_ino, DIR_ENTRY, hash62(nome)). I dati sono una SEQUENZA di voci
 * (hfs_dir_entry + nome): piu' voci solo se i nomi collidono sullo stesso hash.
 * Il totale dell'elemento non supera HFS_MAX_ITEM_DATA.
 */
struct hfs_dir_entry {
	hfs_le64 ino;
	hfs_u8   ftype;
	hfs_u8   pad;
	hfs_le16 name_len;
	/* nome, name_len byte */
} __attribute__((packed));

/* Chiave (ino, FILE_EXTENT, offset logico in byte, multiplo di 4096). */
struct hfs_file_extent {
	hfs_u8   kind;
	hfs_u8   pad[7];
	hfs_le64 len;		/* INLINE: byte di dati. PLAIN: sempre nblocks * 4096 */
	hfs_le64 phys_block;	/* solo PLAIN */
	hfs_le64 nblocks;	/* solo PLAIN */
	/* INLINE: len byte di dati */
} __attribute__((packed));

/*
 * Chiave (ino, XATTR, hash62(nome completo, p.es. "user.foo")). Dati: sequenza di voci
 * (hfs_xattr_entry + nome + valore); piu' voci solo se i nomi collidono. Totale <= HFS_MAX_ITEM_DATA.
 */
struct hfs_xattr_entry {
	hfs_le16 name_len;
	hfs_le16 value_len;
	/* nome, valore */
} __attribute__((packed));

/* Chiave (ino, STATS, 0). */
struct hfs_stats_item {
	hfs_le64 reads, writes, opens, execs;
	hfs_le64 bytes_read, bytes_written, disk_reads;
	hfs_le64 last_access_ns, last_write_ns;
} __attribute__((packed));

/* Chiave (ino, CSUM, offset logico dell'estensione): hfs_le32[nblocks]. */

/*
 * ---- Foglia PACKED ----
 * Archiviazione a campate: finche' non e' finita il file resta PLAIN e gli elementi PACKED parziali stanno sotto la chiave
 * (ino, HFS_STAGE_ITEM, offset) con lo stesso formato e gli stessi riferimenti ai chunk; l'inode porta HFS_INO_PACKSTAGE. L'ultima
 * campata cancella le estensioni PLAIN e rinomina gli elementi STAGE in FILE_EXTENT nella stessa transazione.
 * Un file PACKED e' tutto PACKED (nessuna estensione PLAIN) e denso: i chunk coprono [0, dimensione) senza buchi.
 * Chiave (ino, FILE_EXTENT, offset in byte del primo chunk dell'elemento; NON allineato): hfs_packed_extent
 * seguito da nrefs hfs_packed_ref. Il primo elemento ha offset 0; ogni elemento inizia dove finisce il precedente.
 * Non esistono elementi CSUM: ogni chunk ha il proprio crc32c sui byte memorizzati.
 *
 * Chunk: (HFS_CHUNK_OBJ, HFS_CHUNK_ITEM, id) con id = primi 8 byte dell'impronta BLAKE3 del contenuto (little endian).
 * Il kernel NON calcola BLAKE3: la usa solo come chiave e, a ogni deduplicazione, confronta i byte decompressi con
 * quelli del file. Un conflitto sull'id con impronta diversa fa rifiutare l'operazione (EEXIST).
 * refs = numero di riferimenti da elementi PACKED (la stessa istanza puo' comparire piu' volte, anche nello stesso file).
 *
 * Segmento: (HFS_CHUNK_OBJ, HFS_SEGMENT_ITEM, blocco iniziale) = run contigua di <= HFS_SEG_MAX_BLOCKS blocchi in cui i
 * chunk sono impilati senza padding (nessun chunk attraversa il confine del segmento). live = chunk vivi; quando
 * arriva a 0 il segmento torna libero. I blocchi di un segmento non hanno checksum propri.
 */
#define HFS_CHUNK_OBJ		(1ULL << 62)
#define HFS_MAX_CHUNK		65536u
#define HFS_SEG_MAX_BLOCKS	16u
#define HFS_PACKED_MAX_REFS	90u
/* Un file PACKED non ha limiti di dimensione. Per CHIAMATA di archiviazione si accettano al piu' questi valori (la memoria
 * del kernel e il tempo con il lock dell'albero restano limitati): i file piu' grandi si archiviano a campate. */
#define HFS_PACK_CALL_MAX_BYTES		(64u << 20)
#define HFS_PACK_CALL_MAX_CHUNKS	262144u
/* hfs_inode_item.flags: archiviazione a campate in corso (esistono elementi STAGE; il file e' ancora PLAIN) */
#define HFS_INO_PACKSTAGE	1u
/* il file ha (o ha avuto) estensioni PREALLOC: la scrittura le cerca prima di prenotare un blocco nuovo */
#define HFS_INO_OVERLAY 4u	/* le estensioni coprono in parte una base di chunk (HFS_BASE_ITEM); il resto si legge da li' */
#define HFS_INO_PREALLOC	2u
enum hfs_codec { HFS_CODEC_RAW = 0, HFS_CODEC_ZSTD = 1 };

struct hfs_chunk_item {
	hfs_u8   hash[32];	/* BLAKE3 del contenuto decompresso */
	hfs_le32 raw_len;
	hfs_le32 comp_len;	/* byte memorizzati (== raw_len se RAW) */
	hfs_u8   codec;
	hfs_u8   pad;
	hfs_le16 dict_id;	/* 0 = nessun dizionario (i dizionari non sono ancora persistiti) */
	hfs_le32 refs;
	hfs_le64 seg_start;
	hfs_le32 seg_off;	/* byte dall'inizio del segmento */
	hfs_le32 crc;		/* crc32c(~0) dei comp_len byte memorizzati */
} __attribute__((packed));			/* 64 byte */

/*
 * Dizionario zstd (immutabile). Chiave (HFS_CHUNK_OBJ, HFS_DICT_ITEM, dict_id), dict_id 1..65535; un chunk con
 * dict_id != 0 e codec ZSTD si decomprime con quel dizionario. I byte stanno in una run contigua di blocchi
 * (start, nblocks) fuori dall'albero; crc32c sui `size` byte. `refs` = chunk che lo usano: un dizionario con
 * refs > 0 non si cancella. Il kernel non decide quando creare o cancellare dizionari: lo fa l'orchestratore.
 */
#define HFS_MAX_DICT		32768u
#define HFS_DICT_MAGIC		0xEC30A437u	/* magic dei dizionari zstd formattati (ZDICT) */
struct hfs_dict_item {
	hfs_le32 size;
	hfs_le32 crc;
	hfs_le32 refs;
	hfs_le32 zdict_id;	/* DictID scritto nell'intestazione zstd (informativo) */
	hfs_le64 created_ns;
	hfs_le64 start;
	hfs_le32 nblocks;
	hfs_le32 home;		/* nodo NUMA d'origine + 1 (0 = nessuno); solo un suggerimento di piazzamento, mai verificato */
	hfs_u8   label[24];
} __attribute__((packed));			/* 64 byte */

struct hfs_segment_item {
	hfs_le32 nblocks;
	hfs_le32 live;
	hfs_le32 used;		/* byte occupati (per i segmenti chiusi: <= nblocks * 4096) */
	hfs_le32 pad;
} __attribute__((packed));

struct hfs_packed_ref {
	hfs_le64 id;
	hfs_le32 len;		/* lunghezza decompressa del chunk */
} __attribute__((packed));			/* 12 byte */

/*
 * Dedup gerarchica: una sequenza condivisa di riferimenti. Un riferimento di un elemento PACKED (o di un'altra sequenza) con
 * il bit HFS_SEQ_FLAG in `len` non indica un chunk ma una sequenza: `id` e' il seq_id, la lunghezza (senza il bit) e' la
 * somma delle lunghezze decompresse dei suoi figli. Elemento (HFS_CHUNK_OBJ, HFS_SEQ_ITEM, seq_id): intestazione + nrefs
 * riferimenti (2..HFS_PACKED_MAX_REFS). `refs` = riferimenti alla sequenza (da file e da altre sequenze); a zero la
 * sequenza si elimina e rilascia i figli. Ogni chunk figlio conta un riferimento per ciascuna sequenza che lo contiene.
 * `depth` = 1 + profondita' massima dei figli sequenza (un figlio chunk vale 0), al massimo HFS_SEQ_MAX_DEPTH: la
 * discesa in lettura e la ricorsione del rilascio sono limitate. Gli elementi STAGE non contengono sequenze.
 */
#define HFS_SEQ_FLAG		0x80000000u
#define HFS_SEQ_MAX_DEPTH	4u
#define HFS_SEQ_MAX_REFS	89u	/* 24 + 89 x 12 <= HFS_MAX_ITEM_DATA */
/*
 * Nodo con codec (enc != 0): i figli (solo chunk, 1..HFS_SEQ_MAX_REFS, depth 1) sono il contenuto DECODIFICATO; `len` e'
 * la lunghezza codificata, cioe' i byte che il nodo occupa nel file, ed e' calcolabile dai figli. Base64: righe di `width`
 * caratteri (l'ultima anche piu' corta, con '='), ciascuna chiusa da LF (eol 1) o CRLF (eol 2). Richiede HFS_INCOMPAT_CODEC.
 */
#define HFS_ENC_NONE		0u
#define HFS_ENC_BASE64		1u
#define HFS_ENC_HEX		2u	/* codec in un modulo a parte (hyperfs-codec-2) */
#define HFS_ENC_MP3		3u	/* MP3 ricompressi (modulo hyperfs-codec-3, include/hfs_mp3.h) */
/*
 * Codec 3: il contenuto decodificato del nodo e' un blocco compresso (lunghezza originale + flusso aritmetico); `width`
 * e' l'id del modello usato (0 = nessuno), eol = 0 e `len` e' la lunghezza del blocco originale. Il modello e' un
 * elemento DICT (stesso spazio di id, stessi riferimenti) la cui sigla non e' quella di zstd: `zdict_id` = HFS_MODEL_MAGIC.
 */
#define HFS_MODEL_MAGIC		0x4D334D48u	/* = HM3_MODEL_MAGIC */
#define HFS_MODEL_SIZE		(512u + (8u << 19))	/* = HM3_MODEL_SIZE */
#define HFS_ENC_SLOTS		32u	/* id dei codec: 1..31 (bit di hfs_super_block.codecs) */
#define HFS_ENC_MAX_DECODED	(88u * 1024)	/* per nodo: con chunk di almeno 1 KiB i figli stanno in HFS_SEQ_MAX_REFS */
#define HFS_ENC_MAX		(128u * 1024)	/* lunghezza codificata massima di un nodo */
#define HFS_B64_MIN_WIDTH	60u
#define HFS_B64_MAX_WIDTH	4096u

static inline int hfs_b64_valid(unsigned int width, unsigned int eol)
{
	return width >= HFS_B64_MIN_WIDTH && width <= HFS_B64_MAX_WIDTH && !(width % 4) && (eol == 1 || eol == 2);
}

/* Esadecimale minuscolo a righe di `width` cifre (l'ultima anche piu' corta), ciascuna chiusa da LF o CRLF. */
static inline int hfs_hex_valid(unsigned int width, unsigned int eol)
{
	return width >= 32 && width <= HFS_B64_MAX_WIDTH && !(width % 2) && (eol == 1 || eol == 2);
}

static inline unsigned int hfs_hex_len(unsigned int n, unsigned int width, unsigned int eol)
{
	unsigned int e = n * 2;

	return e + (e + width - 1) / width * eol;
}

static inline unsigned int hfs_hex_encode(const unsigned char *d, unsigned int n, unsigned int width, unsigned int eol,
					  unsigned char *out)
{
	static const char abc[] = "0123456789abcdef";
	unsigned int i, o = 0, col = 0;

	for (i = 0; i < n; i++) {
		out[o++] = abc[d[i] >> 4];
		out[o++] = abc[d[i] & 15];
		col += 2;
		if (col == width || i + 1 == n) {
			if (eol == 2)
				out[o++] = '\r';
			out[o++] = '\n';
			col = 0;
		}
	}
	return o;
}

/* Lunghezza codificata di n byte (n <= HFS_ENC_MAX_DECODED). */
static inline unsigned int hfs_b64_len(unsigned int n, unsigned int width, unsigned int eol)
{
	unsigned int e = (n + 2) / 3 * 4;

	return e + (e + width - 1) / width * eol;
}

/* Codifica in out (almeno hfs_b64_len byte); ritorna la lunghezza. */
static inline unsigned int hfs_b64_encode(const unsigned char *d, unsigned int n, unsigned int width, unsigned int eol,
					  unsigned char *out)
{
	static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	unsigned int i, k, o = 0, col = 0;

	for (i = 0; i < n; i += 3) {
		unsigned int v = (unsigned int)d[i] << 16;
		char q[4];

		if (i + 1 < n)
			v |= (unsigned int)d[i + 1] << 8;
		if (i + 2 < n)
			v |= d[i + 2];
		q[0] = abc[v >> 18];
		q[1] = abc[(v >> 12) & 63];
		q[2] = i + 1 < n ? abc[(v >> 6) & 63] : '=';
		q[3] = i + 2 < n ? abc[v & 63] : '=';
		for (k = 0; k < 4; k++)
			out[o++] = q[k];
		col += 4;		/* width e' multiplo di 4 */
		if (col == width) {
			if (eol == 2)
				out[o++] = '\r';
			out[o++] = '\n';
			col = 0;
		}
	}
	if (col) {
		if (eol == 2)
			out[o++] = '\r';
		out[o++] = '\n';
	}
	return o;
}
struct hfs_seq_item {
	hfs_le32 refs;
	hfs_le32 nrefs;
	hfs_le64 len;		/* byte decompressi coperti (< 2 GiB) */
	hfs_u8   depth;
	hfs_u8   enc;		/* HFS_ENC_* */
	hfs_u8   eol;
	hfs_u8   pad0;
	hfs_le16 width;
	hfs_u8   pad[2];
	/* nrefs x hfs_packed_ref */
} __attribute__((packed));			/* 24 byte */

struct hfs_packed_extent {
	hfs_u8   kind;		/* HFS_EXT_PACKED */
	hfs_u8   pad[3];
	hfs_le32 nrefs;
	hfs_le64 len;		/* somma delle lunghezze dei chunk dell'elemento */
	/* nrefs x hfs_packed_ref */
} __attribute__((packed));			/* 16 byte */

/* Profilo del supporto, misurato alla creazione (0 = non misurato). */
struct hfs_device_profile {
	hfs_le32 measured;
	hfs_le32 rotational;
	hfs_le32 physical_block_size;
	hfs_le32 optimal_io_size;
	hfs_le32 discard_granularity;
	hfs_le32 rand_read_ns;
	hfs_le32 seq_read_ns;
	hfs_le32 min_io_size;		/* byte; 0 = non noto */
	hfs_le32 io_window;		/* finestre apprese: byte 0 lettura, byte 1 scrittura, (log2 blocchi)+1; 0 = mai */
	hfs_le32 reserved[7];
} __attribute__((packed));

struct hfs_super_block {
	hfs_le32 csum;		/* crc32c dei byte [4, 4096) */
	hfs_le32 pad0;
	hfs_le64 magic;
	hfs_le32 version;
	hfs_le32 block_size;
	hfs_le32 feat_compat;
	hfs_le32 feat_incompat;
	hfs_le32 feat_ro_compat;
	hfs_le32 pad1;
	hfs_le64 total_blocks;
	hfs_le64 used_blocks;
	hfs_le64 gen;
	hfs_le64 root_blocknr;
	hfs_le64 root_gen;
	hfs_le64 next_ino;
	hfs_le64 ctime_ns;
	hfs_u8   uuid[16];
	hfs_u8   label[32];
	struct hfs_device_profile profile;
	hfs_le64 snap_table;	/* blocco della tabella degli snapshot (0 = nessuno); compare solo con HFS_INCOMPAT_SNAPSHOT */
	hfs_le32 snap_count;
	hfs_le32 codecs;	/* bit N: il volume usa il codec N (oltre al base64); richiede HFS_INCOMPAT_CODEC_EXT */
} __attribute__((packed));

/* Magic: i byte "HYPERFS\1" letti come u64 little endian. */
#define HFS_SB_MAGIC		0x0153465245505948ULL

/* Feature incompat: il kernel rifiuta bit sconosciuti. */
#define HFS_INCOMPAT_PACKED	(1u << 0)	/* il volume contiene (o ha contenuto) foglie PACKED */
#define HFS_INCOMPAT_SNAPSHOT	(1u << 1)	/* il volume ha (o ha avuto) snapshot: i blocchi raggiungibili da uno snapshot non si liberano */
#define HFS_INCOMPAT_SEQ	(1u << 2)	/* il volume ha (o ha avuto) nodi di sequenza condivisi nei riferimenti PACKED */
#define HFS_INCOMPAT_QUOTA	(1u << 3)	/* il volume ha (o ha avuto) limiti di quota */
#define HFS_INCOMPAT_DUPMETA	(1u << 4)	/* ogni nodo del B-tree (e la tabella snapshot) ha una copia: puntatori "bref" */
#define HFS_INCOMPAT_CODEC	(1u << 5)	/* il volume ha (o ha avuto) nodi di sequenza con codec */
#define HFS_INCOMPAT_ACL	(1u << 6)	/* il volume ha (o ha avuto) ACL POSIX: chi non le applica non deve montarlo */
#define HFS_INCOMPAT_PREALLOC	(1u << 7)	/* il volume ha (o ha avuto) estensioni PREALLOC (fallocate) */
#define HFS_INCOMPAT_REFLINK	(1u << 8)	/* blocchi dati PLAIN condivisi fra piu' estensioni (conteggio solo in memoria) */
#define HFS_INCOMPAT_OVERLAY	(1u << 9)	/* file PACKED scritti in parte */
#define HFS_INCOMPAT_CODEC_EXT	(1u << 10)	/* il volume usa codec diversi dal base64 (hfs_super_block.codecs) */
#define HFS_INCOMPAT_SUPP	(HFS_INCOMPAT_CODEC_EXT | HFS_INCOMPAT_OVERLAY | HFS_INCOMPAT_REFLINK | HFS_INCOMPAT_PREALLOC | HFS_INCOMPAT_ACL | HFS_INCOMPAT_CODEC | HFS_INCOMPAT_PACKED | HFS_INCOMPAT_SNAPSHOT | HFS_INCOMPAT_SEQ | HFS_INCOMPAT_QUOTA | HFS_INCOMPAT_DUPMETA)

/* bref: blocco del nodo (bit 0-31) e della sua copia (bit 32-63, 0 = nessuna). Senza DUPMETA e' il blocco e basta. */
#define HFS_BREF(blk, mirror)	((uint64_t)(blk) | ((uint64_t)(mirror) << 32))
#define HFS_BREF_BLK(r)		((uint64_t)(r) & 0xffffffffu)
#define HFS_BREF_MIRROR(r)	((uint64_t)(r) >> 32)

/* Limiti di un utente o gruppo (0 = illimitato); i blocchi sono logici (4 KiB). L'uso non si salva: si ricalcola al montaggio. */
struct hfs_quota_item {
	hfs_le64 blk_soft, blk_hard, ino_soft, ino_hard;
} __attribute__((packed));
#define HFS_ROCOMPAT_SUPP	0u

/*
 * Snapshot. Ogni snapshot e' la radice del B-tree di un commit, tenuta in vita: i blocchi raggiungibili da essa non
 * vengono mai liberati (il B-tree e' COW, quindi lo stato di allora resta intatto). La tabella sta in un blocco proprio,
 * fuori dall'albero, riscritto per intero (COW) a ogni creazione/eliminazione e puntato dal superblocco.
 */
#define HFS_SNAP_MAX		48
#define HFS_SNAP_NAME		40
#define HFS_SNAP_MAGIC		0x50414e53u		/* "SNAP" */
struct hfs_snap_entry {
	hfs_le32 id;
	hfs_le32 flags;
	hfs_le64 root_blocknr;
	hfs_le64 root_gen;
	hfs_le64 created_ns;
	hfs_u8   name[HFS_SNAP_NAME];			/* terminato da NUL */
} __attribute__((packed));				/* 72 byte */
struct hfs_snap_table {
	hfs_le32 csum;					/* crc32c dei byte [4, 4096) */
	hfs_le32 magic;
	hfs_le64 gen;
	hfs_le32 count;
	hfs_le32 next_id;
	struct hfs_snap_entry e[HFS_SNAP_MAX];
} __attribute__((packed));

static inline int hfs_key_cmp(const struct hfs_key *a, const struct hfs_key *b)
{
#ifdef __KERNEL__
	u64 ao = le64_to_cpu(a->objectid), bo = le64_to_cpu(b->objectid);
	u64 af = le64_to_cpu(a->offset), bf = le64_to_cpu(b->offset);
#else
	uint64_t ao = a->objectid, bo = b->objectid, af = a->offset, bf = b->offset;
#endif
	if (ao != bo) return ao < bo ? -1 : 1;
	if (a->type != b->type) return a->type < b->type ? -1 : 1;
	if (af != bf) return af < bf ? -1 : 1;
	return 0;
}

#endif /* HYPERFS_FORMAT_H */
