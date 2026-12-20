// packtest: operazioni di prova su file PACKED. Uso: packtest mmapw <file> | readall <file>
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    if (!strcmp(argv[1], "mmapw")) {
        int fd = open(argv[2], O_RDWR);
        struct stat st;
        if (fd < 0 || fstat(fd, &st)) { perror("open"); return 1; }
        char *p = mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) { perror("mmap"); return 1; }
        for (off_t o = 5000; o < st.st_size && o < 5100; o++) p[o] = (char)(o * 7);
        if (st.st_size > 40000) memset(p + 39000, 'Z', 1500);
        if (msync(p, st.st_size, MS_SYNC)) { perror("msync"); return 1; }
        munmap(p, st.st_size);
        close(fd);
        return 0;
    }
    if (!strcmp(argv[1], "readall")) {
        int fd = open(argv[2], O_RDONLY);
        char buf[65536];
        ssize_t n;
        if (fd < 0) { perror("open"); return 1; }
        while ((n = read(fd, buf, sizeof buf)) > 0) {}
        if (n < 0) { printf("read: %s\n", strerror(errno)); return 1; }
        return 0;
    }
    return 2;
}
