// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HyperFS: codec MP3, come modulo a parte. Ricostruisce un blocco di al piu' 88 KiB dal flusso aritmetico, con il
 * modello indicato dal nodo (include/hfs_mp3.h, lo stesso codice usato dal demone per comprimere).
 */
#include <linux/module.h>
#include <linux/mm.h>
#include "hyperfs_codec.h"
#include "hyperfs_format.h"
#include "hfs_mp3.h"

static_assert(HFS_MODEL_SIZE == HM3_MODEL_SIZE && HFS_MODEL_MAGIC == HM3_MODEL_MAGIC);
static_assert(HM3_BLOCK == HFS_ENC_MAX_DECODED);

static bool mp3_valid(unsigned int width, unsigned int eol)
{
	return !eol;
}

static int mp3_join(const u8 *model, const u8 *in, unsigned int n, u8 *out, unsigned int out_len)
{
	struct hm3_ws *ws = kvmalloc(sizeof(*ws), GFP_NOFS);
	int ret;

	if (!ws)
		return -ENOMEM;
	ret = hm3_decode(ws, model, in, n, out, out_len) ? -EIO : 0;
	kvfree(ws);
	return ret;
}

static const struct hfs_codec_ops mp3_ops = {
	.id = HFS_ENC_MP3, .owner = THIS_MODULE, .valid = mp3_valid, .join = mp3_join,
};

static int __init mp3_init(void)
{
	return hfs_codec_register(&mp3_ops);
}

static void __exit mp3_exit(void)
{
	hfs_codec_unregister(&mp3_ops);
}

module_init(mp3_init);
module_exit(mp3_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("HyperFS: codec MP3");
MODULE_ALIAS("hyperfs-codec-3");
