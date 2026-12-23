/* Interfaccia dei plugin di formato (C, stabile). Un plugin e' una libreria condivisa che esporta hfs_format_plugin().
 * Riconosce un formato dall'intestazione e, se sa farlo, separa i tratti codificati e li ricostruisce identici.
 * L'host NON si fida: ogni tratto viene ricodificato e confrontato byte per byte, altrimenti si ignora. */
#ifndef HFS_FORMAT_PLUGIN_H
#define HFS_FORMAT_PLUGIN_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define HFS_FMT_ABI 1u

struct hfs_fmt_part {
	uint64_t off, len;		/* tratto del file originale sostituito */
	const uint8_t *data;		/* contenuto decodificato (valido solo durante emit) */
	size_t data_len;
	uint32_t recipe[2];		/* quanto serve a join per ricostruire il tratto */
};

struct hfs_fmt_plugin {
	uint32_t abi;			/* HFS_FMT_ABI */
	const char *name;
	uint32_t codec_id;		/* 0 = solo riconoscimento; altrimenti identifica il codec (lo stesso nel modulo) */
	/* confidenza 0..100 sui primi n byte; *type = nome del formato riconosciuto (stringa statica) */
	int (*probe)(const uint8_t *head, size_t n, const char **type);
	/* puo' essere NULL: chiama emit per ogni tratto codificato, in ordine e senza sovrapposizioni */
	void (*split)(const uint8_t *d, size_t n, void (*emit)(void *ctx, const struct hfs_fmt_part *p), void *ctx);
	/* ricostruisce il tratto in out (cap byte); ritorna la lunghezza, 0 se non riesce */
	size_t (*join)(const uint8_t *data, size_t len, const uint32_t recipe[2], uint8_t *out, size_t cap);
};

/* unico simbolo esportato da un plugin */
const struct hfs_fmt_plugin *hfs_format_plugin(void);

#ifdef __cplusplus
}
#endif
#endif
