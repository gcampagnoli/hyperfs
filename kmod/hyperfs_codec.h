/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * HyperFS: interfaccia dei codec dei tratti codificati. Un codec ricostruisce, da contenuto decodificato e ricetta
 * (larghezza della riga, fine riga), esattamente i byte del file. base64 e' dentro hyperfs.ko; gli altri sono moduli a parte
 * (alias "hyperfs-codec-<id>") che il montaggio o la prima archiviazione caricano con request_module.
 */
#ifndef _HYPERFS_CODEC_H
#define _HYPERFS_CODEC_H

#include <linux/module.h>
#include <linux/types.h>

struct hfs_codec_ops {
	u32 id;				/* HFS_ENC_*, 1..HFS_ENC_SLOTS-1 */
	struct module *owner;
	bool (*valid)(unsigned int width, unsigned int eol);
	/* lunghezza codificata di n byte (n <= HFS_ENC_MAX_DECODED); il chiamante la limita a HFS_ENC_MAX */
	unsigned int (*len)(unsigned int n, unsigned int width, unsigned int eol);
	/* scrive esattamente len(n, ...) byte e ritorna quanti ne ha scritti */
	unsigned int (*encode)(const u8 *in, unsigned int n, unsigned int width, unsigned int eol, u8 *out);
	/*
	 * Codec con modello (len ed encode sono NULL): la lunghezza ricostruita non si ricava da quella del contenuto, la da'
	 * il nodo. join ricostruisce esattamente out_len byte oppure ritorna un errore; model puo' essere NULL. Puo' dormire
	 * e non ha lock del file system presi.
	 */
	int (*join)(const u8 *model, const u8 *in, unsigned int n, u8 *out, unsigned int out_len);
};

int hfs_codec_register(const struct hfs_codec_ops *ops);
void hfs_codec_unregister(const struct hfs_codec_ops *ops);

#endif
