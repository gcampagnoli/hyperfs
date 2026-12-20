// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/init.h>

static int __init hyperfs_init(void)
{
	pr_info("hyperfs: hello (F0)\n");
	return 0;
}

static void __exit hyperfs_exit(void)
{
	pr_info("hyperfs: bye\n");
}

module_init(hyperfs_init);
module_exit(hyperfs_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("HyperFS");
