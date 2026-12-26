// SPDX-License-Identifier: GPL-2.0-or-later
/* HyperFS: codec esadecimale (cifre minuscole a righe di larghezza costante), come modulo a parte. */
#include <linux/module.h>
#include "hyperfs_codec.h"
#include "hyperfs_format.h"

static bool hex_valid(unsigned int width, unsigned int eol)
{
	return hfs_hex_valid(width, eol);
}

static unsigned int hex_len(unsigned int n, unsigned int width, unsigned int eol)
{
	return hfs_hex_len(n, width, eol);
}

static unsigned int hex_encode(const u8 *in, unsigned int n, unsigned int width, unsigned int eol, u8 *out)
{
	return hfs_hex_encode(in, n, width, eol, out);
}

static const struct hfs_codec_ops hex_ops = {
	.id = HFS_ENC_HEX, .owner = THIS_MODULE, .valid = hex_valid, .len = hex_len, .encode = hex_encode,
};

static int __init hex_init(void)
{
	return hfs_codec_register(&hex_ops);
}

static void __exit hex_exit(void)
{
	hfs_codec_unregister(&hex_ops);
}

module_init(hex_init);
module_exit(hex_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("HyperFS: codec esadecimale");
MODULE_ALIAS("hyperfs-codec-2");
