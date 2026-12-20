savedcmd_hyperfs.mod := printf '%s\n'   super.o btree.o namei.o file.o | awk '!x[$$0]++ { print("./"$$0) }' > hyperfs.mod
