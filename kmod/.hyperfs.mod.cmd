savedcmd_hyperfs.mod := printf '%s\n'   super.o inode.o btree.o balloc.o extent.o namei.o file.o xattr.o telemetry.o packed.o snap.o treelay.o | awk '!x[$$0]++ { print("./"$$0) }' > hyperfs.mod
