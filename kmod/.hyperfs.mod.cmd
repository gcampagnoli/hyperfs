savedcmd_hyperfs.mod := printf '%s\n'   hello.o | awk '!x[$$0]++ { print("./"$$0) }' > hyperfs.mod
