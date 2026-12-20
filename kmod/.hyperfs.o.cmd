savedcmd_hyperfs.o := ld -m elf_x86_64 --compress-debug-sections=zlib -z noexecstack --no-warn-rwx-segments   -r -o hyperfs.o @hyperfs.mod  ; /usr/src/linux-6.18.32-p2-gentoo-dist/tools/objtool/objtool --hacks=jump_label --hacks=noinstr --hacks=skylake --ibt --orc --retpoline --rethunk --sls --static-call --uaccess --prefix=16  --link  --module hyperfs.o

hyperfs.o: $(wildcard /usr/src/linux-6.18.32-p2-gentoo-dist/tools/objtool/objtool)
