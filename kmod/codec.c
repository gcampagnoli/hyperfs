// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HyperFS: registro dei codec. Ogni volume montato tiene un riferimento al modulo di ogni codec che usa
 * (sbi->codecs[]): la lettura non cerca nulla e un modulo in uso non si puo' scaricare.
 */
#include <linux/kmod.h>
#include <linux/mutex.h>
#include "hyperfs.h"

static DEFINE_MUTEX(codec_lock);
static const struct hfs_codec_ops *codecs[HFS_ENC_SLOTS];

static bool b64_valid(unsigned int width, unsigned int eol)
{
	return hfs_b64_valid(width, eol);
}

static unsigned int b64_len(unsigned int n, unsigned int width, unsigned int eol)
{
	return hfs_b64_len(n, width, eol);
}

static unsigned int b64_encode(const u8 *in, unsigned int n, unsigned int width, unsigned int eol, u8 *out)
{
	return hfs_b64_encode(in, n, width, eol, out);
}

static const struct hfs_codec_ops b64_ops = {
	.id = HFS_ENC_BASE64, .owner = THIS_MODULE, .valid = b64_valid, .len = b64_len, .encode = b64_encode,
};

int hfs_codec_register(const struct hfs_codec_ops *ops)
{
	int ret = 0;

	if (ops->id <= HFS_ENC_BASE64 || ops->id >= HFS_ENC_SLOTS || !ops->valid || (!ops->join && (!ops->len || !ops->encode)))
		return -EINVAL;
	mutex_lock(&codec_lock);
	if (codecs[ops->id])
		ret = -EEXIST;
	else
		codecs[ops->id] = ops;
	mutex_unlock(&codec_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(hfs_codec_register);

void hfs_codec_unregister(const struct hfs_codec_ops *ops)
{
	mutex_lock(&codec_lock);
	if (codecs[ops->id] == ops)
		codecs[ops->id] = NULL;
	mutex_unlock(&codec_lock);
}
EXPORT_SYMBOL_GPL(hfs_codec_unregister);

static const struct hfs_codec_ops *codec_get(u32 id)
{
	const struct hfs_codec_ops *ops;

	mutex_lock(&codec_lock);
	ops = codecs[id];
	if (ops && !try_module_get(ops->owner))
		ops = NULL;
	mutex_unlock(&codec_lock);
	return ops;
}

/* Il codec 'id' per questo volume, caricandone il modulo se serve. NULL se non c'e'. */
const struct hfs_codec_ops *hfs_codec_use(struct super_block *sb, u32 id)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	const struct hfs_codec_ops *ops;

	if (!id || id >= HFS_ENC_SLOTS)
		return NULL;
	ops = READ_ONCE(sbi->codecs[id]);
	if (ops)
		return ops;
	if (id == HFS_ENC_BASE64) {
		ops = &b64_ops;			/* parte di questo modulo: nessun riferimento da tenere */
	} else {
		ops = codec_get(id);
		if (!ops) {
			request_module("hyperfs-codec-%u", id);
			ops = codec_get(id);
		}
	}
	if (ops && cmpxchg(&sbi->codecs[id], NULL, ops) != NULL) {	/* un altro e' arrivato prima */
		if (id != HFS_ENC_BASE64)
			module_put(ops->owner);
		ops = sbi->codecs[id];
	}
	return ops;
}

/* Al montaggio: tutti i codec che il volume usa devono esserci. */
int hfs_codecs_load(struct super_block *sb)
{
	u32 mask = le32_to_cpu(HFS_SB(sb)->disk.codecs), id;

	hfs_codec_use(sb, HFS_ENC_BASE64);
	for (id = HFS_ENC_BASE64 + 1; id < HFS_ENC_SLOTS; id++) {
		if (!(mask & (1u << id)) || hfs_codec_use(sb, id))
			continue;
		pr_err("hyperfs: il volume usa il codec %u ma il modulo hyperfs-codec-%u non e' disponibile\n", id, id);
		return -ENOPKG;
	}
	return 0;
}

void hfs_codecs_put(struct hfs_sb_info *sbi)
{
	u32 id;

	for (id = HFS_ENC_BASE64 + 1; id < HFS_ENC_SLOTS; id++)
		if (sbi->codecs[id])
			module_put(sbi->codecs[id]->owner);
	memset(sbi->codecs, 0, sizeof(sbi->codecs));
}
