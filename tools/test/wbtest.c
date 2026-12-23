// Scritture casuali e a raffica su hyperfs, con una copia di riferimento in memoria (tmpfs).
// uso: wbtest run <dir> <rif> <thread> <giri> | wbtest cmp <dir> <rif> <thread>
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#define FSZ (3 << 20)
#define DIE(m) do { perror(m); exit(1); } while (0)
static const char *dir, *ref;
static int rounds;
static int op(const char *d, int t, int fl)
{
	char p[256];
	snprintf(p, sizeof p, "%s/w%d", d, t);
	int fd = open(p, fl, 0644);
	if (fd < 0) DIE(p);
	return fd;
}
static void both_write(int a, int b, const char *buf, size_t len, off_t off)
{
	if (pwrite(a, buf, len, off) != (ssize_t)len || pwrite(b, buf, len, off) != (ssize_t)len) DIE("pwrite");
}
static void *run(void *x)
{
	int t = (long)x, a = op(dir, t, O_RDWR | O_CREAT), b = op(ref, t, O_RDWR | O_CREAT);
	unsigned seed = 7 + t;
	char *buf = malloc(1 << 20);
	for (int r = 0; r < rounds; r++) {
		for (int i = 0; i < 1 << 20; i += 4) { unsigned v = rand_r(&seed); memcpy(buf + i, &v, 4); }
		for (int k = 0; k < 60; k++) {
			int w = rand_r(&seed) % 100;
			off_t off = rand_r(&seed) % (FSZ - (1 << 20));
			size_t len = 1 + rand_r(&seed) % (w < 10 ? 1 << 20 : 40000);
			if (w < 50) off &= ~4095L;
			if (w < 80) both_write(a, b, buf + rand_r(&seed) % 1000, len > 100000 ? len - 1000 : len, off);
			else if (w < 85) { if (ftruncate(a, off) || ftruncate(b, off)) DIE("ftruncate"); }
			else if (w < 89) { if (fsync(a)) DIE("fsync"); }
			else if (w < 95) { if (sync_file_range(a, off, len, SYNC_FILE_RANGE_WRITE)) DIE("sfr"); }
			else {	/* scrittura via mmap, dentro la dimensione attuale */
				struct stat st;
				if (fstat(a, &st)) DIE("stat");
				if (st.st_size < 8192) continue;
				off_t o = off % (st.st_size - 4096);
				char *m = mmap(0, st.st_size, PROT_WRITE, MAP_SHARED, a, 0);
				if (m == MAP_FAILED) DIE("mmap");
				memcpy(m + o, buf, 4096);
				munmap(m, st.st_size);
				if (pwrite(b, buf, 4096, o) != 4096) DIE("pwrite rif");
			}
		}
		if (rand_r(&seed) % 2) sync_file_range(a, 0, 0, SYNC_FILE_RANGE_WRITE);
	}
	if (fsync(a)) DIE("fsync finale");
	return 0;
}
int main(int c, char **v)
{
	dir = v[2]; ref = v[3];
	int n = atoi(v[4]);
	if (!strcmp(v[1], "run")) {
		pthread_t th[64];
		rounds = atoi(v[5]);
		for (long t = 0; t < n; t++) pthread_create(&th[t], 0, run, (void *)t);
		for (int t = 0; t < n; t++) pthread_join(th[t], 0);
		return 0;
	}
	static char x[FSZ], y[FSZ];
	for (int t = 0; t < n; t++) {
		int a = op(dir, t, O_RDONLY), b = op(ref, t, O_RDONLY);
		ssize_t la = pread(a, x, FSZ, 0), lb = pread(b, y, FSZ, 0);
		if (la != lb || la < 0 || memcmp(x, y, la)) { fprintf(stderr, "DIVERSO w%d (%zd / %zd byte)\n", t, la, lb); return 1; }
		close(a); close(b);
	}
	return 0;
}
