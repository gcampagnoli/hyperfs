/*
 * Prove di fallocate, O_DIRECT, reflink, handle NFS e permessi.
 *
 *   fsops run <cartella> <seme> <operazioni>   operazioni casuali verificate contro un modello in memoria. Lo stesso seme
 *                                              sull'host e su HyperFS deve lasciare file identici. Dove il file system
 *                                              non ha il reflink, la copia e' emulata.
 *   fsops handle-save <elenco> <percorso>...   salva gli handle (name_to_handle_at)
 *   fsops handle-open <mnt> <elenco>           li riapre (dopo un rimontaggio) e stampa "percorso-originale -> contenuto"
 *   fsops as <uid> <gid> <comando>...          esegue il comando con quell'identita'
 *
 * Compilazione: gcc -O2 -static -o fsops fsops.c
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/falloc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef FICLONERANGE
struct file_clone_range { int64_t src_fd; uint64_t src_offset, src_length, dest_offset; };
#define FICLONERANGE _IOW(0x94, 13, struct file_clone_range)
#endif
#ifndef FIDEDUPERANGE
struct dedupe_info { int64_t dest_fd; uint64_t dest_offset, bytes_deduped; int32_t status; uint32_t reserved; };
struct dedupe_range { uint64_t src_offset, src_length; uint16_t dest_count, reserved1; uint32_t reserved2; };
#define FIDEDUPERANGE _IOWR(0x94, 54, struct dedupe_range)
#else
#define dedupe_info file_dedupe_range_info
#define dedupe_range file_dedupe_range
#endif
#define NFILES 6
#define MAXSZ  (3u << 20)
#define BS     4096u

#define die(...) do { fprintf(stderr, "FALLITO: " __VA_ARGS__); fprintf(stderr, " (errno %s)\n", strerror(errno)); exit(1); } while (0)

static uint64_t rs;
static uint32_t rnd(uint32_t n)
{
	rs ^= rs << 13;
	rs ^= rs >> 7;
	rs ^= rs << 17;
	return (uint32_t)(rs % n);
}

struct file {
	char path[512], dpath[512];
	unsigned char *m;	/* MAXSZ byte; oltre size tutti zero */
	size_t size;
	int fd, dfd;
};
static struct file f[NFILES];
static unsigned char *abuf;	/* allineato, per O_DIRECT */
static unsigned long opno;
static unsigned long cloned, emulated, unsupported;

static void fill(unsigned char *p, size_t n)
{
	size_t i;
	uint32_t kind = rnd(4), v = rnd(256);

	for (i = 0; i < n; i++)
		p[i] = kind == 0 ? 0 : kind == 1 ? (unsigned char)v : (unsigned char)rnd(256);
}

static void open_file(struct file *x)
{
	x->fd = open(x->path, O_RDWR | O_CREAT, 0644);
	if (x->fd < 0)
		die("open %s", x->path);
	x->dfd = open(x->path, O_RDWR | O_DIRECT);
	if (x->dfd < 0)
		die("open O_DIRECT %s", x->path);
}

static void grow(struct file *x, size_t end)
{
	if (end > x->size)
		x->size = end;
}

static void check_read(struct file *x, int fd, size_t off, size_t len, const char *how)
{
	ssize_t r = pread(fd, abuf, len, off);
	size_t want = off >= x->size ? 0 : x->size - off < len ? x->size - off : len;

	if (r != (ssize_t)want)
		die("op %lu: %s %s: letti %zd invece di %zu a %zu", opno, how, x->path, r, want, off);
	if (memcmp(abuf, x->m + off, want)) {
		size_t i = 0;

		while (abuf[i] == x->m[off + i])
			i++;
		die("op %lu: %s %s: byte diverso a %zu (off %zu len %zu size %zu)", opno, how, x->path, off + i, off, len, x->size);
	}
}

static void do_write(struct file *x, int fd, size_t off, size_t len, const char *how)
{
	fill(abuf, len);
	if (pwrite(fd, abuf, len, off) != (ssize_t)len) {
		/* ext4 rifiuta O_DIRECT non allineato; HyperFS passa dalla page cache */
		if (!(fd == x->dfd && errno == EINVAL && (off % BS || len % BS) && pwrite(x->fd, abuf, len, off) == (ssize_t)len))
			die("op %lu: %s %s a %zu per %zu", opno, how, x->path, off, len);
	}
	memcpy(x->m + off, abuf, len);
	grow(x, off + len);
}

static void do_falloc(struct file *x, int mode, size_t off, size_t len)
{
	if (fallocate(x->fd, mode, off, len)) {
		if (errno != EOPNOTSUPP)
			die("op %lu: fallocate %#x %s a %zu per %zu", opno, mode, x->path, off, len);
		/* il protocollo NFS non ha tutti i modi: stesso effetto sul contenuto con scritture */
		unsupported++;
		if (mode & (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_ZERO_RANGE)) {
			size_t end = (mode & FALLOC_FL_KEEP_SIZE) && off + len > x->size ? x->size : off + len;

			if (end > off) {
				memset(abuf, 0, end - off);
				if (pwrite(x->fd, abuf, end - off, off) != (ssize_t)(end - off))
					die("zeri emulati");
			}
		} else if (!(mode & FALLOC_FL_KEEP_SIZE) && off + len > x->size && ftruncate(x->fd, off + len)) {
			die("estensione emulata");
		}
	}
	if (mode & (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_ZERO_RANGE))
		memset(x->m + off, 0, len);
	if (!(mode & (FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE)))
		grow(x, off + len);
	else if (mode & (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_ZERO_RANGE))
		/* oltre la fine del file il modello resta zero */
		if (off + len > x->size && off < x->size)
			memset(x->m + x->size, 0, MAXSZ - x->size);
}

static void do_clone(struct file *src, struct file *dst)
{
	struct file_clone_range r;
	size_t soff, doff, len;

	if (!src->size)
		return;
	soff = rnd((src->size + BS - 1) / BS) * (size_t)BS;
	doff = rnd(256) * (size_t)BS;
	if (rnd(3) == 0 || src->size - soff < BS) {
		len = src->size - soff;			/* fino alla fine del sorgente: puo' non essere allineata */
		/* la coda parziale si puo' clonare solo in fondo alla destinazione */
		if (len % BS && doff + len < dst->size)
			doff = (dst->size + BS - 1) / BS * BS;
	} else {
		len = (1 + rnd((src->size - soff) / BS > 64 ? 64 : (src->size - soff) / BS)) * (size_t)BS;
	}
	if (doff + len > MAXSZ)
		return;
	if (src == dst && soff < doff + len && doff < soff + len)
		return;
	if (fsync(src->fd))
		die("fsync");
	r.src_fd = src->fd;
	r.src_offset = soff;
	r.src_length = len;
	r.dest_offset = doff;
	if (!ioctl(dst->fd, FICLONERANGE, &r)) {
		cloned++;
	} else if (errno == EOPNOTSUPP || errno == EXDEV || errno == ENOTTY) {
		emulated++;
		if (pwrite(dst->fd, src->m + soff, len, doff) != (ssize_t)len)
			die("copia emulata");
	} else {
		die("op %lu: clone %s:%zu -> %s:%zu per %zu", opno, src->path, soff, dst->path, doff, len);
	}
	memmove(dst->m + doff, src->m + soff, len);
	grow(dst, doff + len);
}

static void one_op(void)
{
	struct file *x = &f[rnd(NFILES)];
	uint32_t op = rnd(100);
	size_t off = rnd(MAXSZ - (256u << 10)), len = 1 + rnd(rnd(8) ? 32u << 10 : 256u << 10);
	size_t aoff = off / BS * BS, alen = (len + BS - 1) / BS * BS;

	if (rnd(3) == 0 && x->size)		/* vicino a cio' che gia' c'e' */
		off = rnd(x->size), aoff = off / BS * BS;
	if (op < 14) {
		do_write(x, x->fd, off, len, "write");
	} else if (op < 24) {
		do_write(x, x->dfd, aoff, alen, "write O_DIRECT");
	} else if (op < 27) {
		do_write(x, x->dfd, off, len, "write O_DIRECT non allineata");
	} else if (op < 35) {
		check_read(x, x->fd, off, len, "read");
	} else if (op < 43) {
		check_read(x, x->dfd, aoff, alen, "read O_DIRECT");
	} else if (op < 51) {
		do_falloc(x, rnd(2) ? FALLOC_FL_KEEP_SIZE : 0, off, len);
	} else if (op < 59) {
		do_falloc(x, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off, len);
	} else if (op < 64) {
		do_falloc(x, FALLOC_FL_ZERO_RANGE | (rnd(2) ? FALLOC_FL_KEEP_SIZE : 0), off, len);
	} else if (op < 69) {
		size_t n = rnd(4) == 0 ? 0 : rnd(MAXSZ / 2);

		if (ftruncate(x->fd, n))
			die("op %lu: truncate %s", opno, x->path);
		if (n < MAXSZ)
			memset(x->m + n, 0, MAXSZ - n);
		x->size = n;
	} else if (op < 76) {
		unsigned char *map;

		if (!x->size)
			return;
		off = rnd(x->size);
		if (off + len > x->size)
			len = x->size - off;
		map = mmap(NULL, x->size, PROT_READ | PROT_WRITE, MAP_SHARED, x->fd, 0);
		if (map == MAP_FAILED)
			die("mmap");
		fill(map + off, len);
		memcpy(x->m + off, map + off, len);
		if (rnd(2) && msync(map, x->size, MS_SYNC))
			die("msync");
		munmap(map, x->size);
	} else if (op < 83) {
		do_clone(x, &f[rnd(NFILES)]);
	} else if (op < 86) {
		/* O_DIRECT con il buffer mappato dallo stesso file (in scrittura e in lettura) */
		unsigned char *map;
		size_t n = (1 + rnd(16)) * (size_t)BS, from, to;

		if (x->size < 2 * n + 2 * BS)
			return;
		from = rnd((x->size - n) / BS) * (size_t)BS;
		to = rnd((x->size - n) / BS) * (size_t)BS;
		if (from < to + n && to < from + n)
			return;
		map = mmap(NULL, x->size, PROT_READ | PROT_WRITE, MAP_SHARED, x->fd, 0);
		if (map == MAP_FAILED)
			die("mmap");
		if (rnd(2)) {
			if (pwrite(x->dfd, map + from, n, to) != (ssize_t)n)
				die("op %lu: O_DIRECT da mmap", opno);
		} else {
			if (pread(x->dfd, map + to, n, from) != (ssize_t)n)
				die("op %lu: O_DIRECT verso mmap", opno);
		}
		memmove(x->m + to, x->m + from, n);
		munmap(map, x->size);
	} else if (op < 90) {
		if (rnd(2) ? fsync(x->fd) : fdatasync(x->fd))
			die("fsync");
	} else if (op < 93) {
		close(x->fd);
		close(x->dfd);
		if (rnd(3) == 0) {	/* cancellato e ricreato */
			if (unlink(x->path))
				die("unlink");
			memset(x->m, 0, MAXSZ);
			x->size = 0;
		}
		open_file(x);
	} else if (op < 95) {
		sync();
		posix_fadvise(x->fd, 0, 0, POSIX_FADV_DONTNEED);
	} else {
		check_read(x, x->fd, 0, MAXSZ, "rilettura intera");
	}
}

static int cmd_run(const char *dir, uint64_t seed, unsigned long ops)
{
	int i;

	rs = seed * 2654435761u + 1;
	if (posix_memalign((void **)&abuf, BS, MAXSZ))
		die("memoria");
	for (i = 0; i < NFILES; i++) {
		snprintf(f[i].path, sizeof(f[i].path), "%s/f%d", dir, i);
		f[i].m = calloc(1, MAXSZ);
		open_file(&f[i]);
	}
	for (opno = 0; opno < ops; opno++)
		one_op();
	sync();
	for (i = 0; i < NFILES; i++) {
		struct stat st;

		posix_fadvise(f[i].fd, 0, 0, POSIX_FADV_DONTNEED);
		if (fstat(f[i].fd, &st) || (size_t)st.st_size != f[i].size)
			die("%s: dimensione %lld invece di %zu", f[i].path, (long long)st.st_size, f[i].size);
		check_read(&f[i], f[i].fd, 0, MAXSZ, "finale");
		check_read(&f[i], f[i].dfd, 0, MAXSZ, "finale O_DIRECT");
		close(f[i].fd);
		close(f[i].dfd);
	}
	printf("FSOPS OK: %lu operazioni, %lu cloni, %lu cloni emulati, %lu fallocate emulate\n", ops, cloned, emulated, unsupported);
	return 0;
}

union handle {
	struct file_handle h;
	unsigned char raw[sizeof(struct file_handle) + MAX_HANDLE_SZ];
};

static int cmd_handle_save(const char *list, int n, char **paths)
{
	FILE *o = fopen(list, "w");
	int i, mid;

	if (!o)
		die("%s", list);
	for (i = 0; i < n; i++) {
		union handle h;
		unsigned int k;

		h.h.handle_bytes = MAX_HANDLE_SZ;
		if (name_to_handle_at(AT_FDCWD, paths[i], &h.h, &mid, 0))
			die("name_to_handle_at %s", paths[i]);
		fprintf(o, "%s %d %u ", paths[i], h.h.handle_type, h.h.handle_bytes);
		for (k = 0; k < h.h.handle_bytes; k++)
			fprintf(o, "%02x", h.raw[sizeof(struct file_handle) + k]);
		fputc('\n', o);
	}
	return fclose(o);
}

static int cmd_handle_open(const char *mnt, const char *list)
{
	FILE *in = fopen(list, "r");
	char path[512], hex[2 * MAX_HANDLE_SZ + 1];
	int type, mfd = open(mnt, O_RDONLY | O_DIRECTORY), bad = 0;
	unsigned int bytes, k;

	if (!in || mfd < 0)
		die("handle-open");
	while (fscanf(in, "%511s %d %u %256s", path, &type, &bytes, hex) == 4) {
		union handle h;
		char link[64], real[1024], buf[128] = "";
		struct stat st;
		ssize_t r;
		int fd;

		h.h.handle_bytes = bytes;
		h.h.handle_type = type;
		for (k = 0; k < bytes; k++) {
			unsigned int v;

			sscanf(hex + 2 * k, "%2x", &v);
			h.raw[sizeof(struct file_handle) + k] = v;
		}
		fd = open_by_handle_at(mfd, &h.h, O_RDONLY);
		if (fd < 0) {
			printf("HANDLE %s: %s\n", path, errno == ESTALE ? "ESTALE" : strerror(errno));
			bad++;
			continue;
		}
		if (fstat(fd, &st))
			die("fstat");
		snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
		r = readlink(link, real, sizeof(real) - 1);
		real[r > 0 ? r : 0] = 0;
		if (S_ISREG(st.st_mode)) {
			r = read(fd, buf, sizeof(buf) - 1);
			buf[r > 0 ? r : 0] = 0;
			buf[strcspn(buf, "\n")] = 0;
			printf("HANDLE %s: file %s\n", path, buf);
		} else {
			printf("HANDLE %s: cartella %s\n", path, real);	/* il percorso viene da get_parent/get_name */
		}
		close(fd);
	}
	return bad ? 2 : 0;
}

/*
 * Le stesse scritture casuali su due file uguali: quello in prova (anche O_DIRECT e mmap) e la copia di riferimento.
 * Non accorcia mai. Ogni tanto rilegge e confronta.
 */
static int cmd_mutate(const char *path, const char *ref, uint64_t seed, unsigned ops)
{
	uint64_t x = seed * 0x9e3779b97f4a7c15ull + 1;
	int fd = open(path, O_RDWR), rd = open(ref, O_RDWR), dfd = open(path, O_RDWR | O_DIRECT);
	unsigned char *buf, *got;
	struct stat st;
	uint64_t size;

#define RND(n) ((x ^= x << 13, x ^= x >> 7, x ^= x << 17, x) % (n))
	if (fd < 0 || rd < 0 || dfd < 0 || fstat(fd, &st))
		die("open");
	size = st.st_size;
	if (posix_memalign((void **)&buf, 4096, 1 << 17) || posix_memalign((void **)&got, 4096, 1 << 17))
		die("memoria");
	for (unsigned i = 0; i < ops; i++) {
		unsigned kind = RND(8);
		uint64_t len = 1 + RND(kind == 0 ? 100 : 20000), off = RND(size);

		for (uint64_t j = 0; j < len; j += 8)
			*(uint64_t *)(buf + j) = x ^ (j * 0x2545f4914f6cdd1dull);
		if (kind == 1) {			/* in coda */
			off = size + (RND(4) ? 0 : RND(9000));
		} else if (kind == 2) {			/* O_DIRECT allineata */
			off &= ~4095ull;
			len = (len + 4095) & ~4095ull;
		}
		if (kind == 3) {			/* attraverso mmap, senza allungare */
			uint64_t base = off & ~4095ull;
			unsigned char *m;

			if (off + len > size)
				len = size - off;
			m = mmap(NULL, off + len - base, PROT_READ | PROT_WRITE, MAP_SHARED, fd, base);
			if (m == MAP_FAILED)
				die("mmap");
			memcpy(m + (off - base), buf, len);
			munmap(m, off + len - base);
		} else if (kind == 4) {			/* allunga */
			size += RND(6000);
			if (ftruncate(fd, size) || ftruncate(rd, size))
				die("ftruncate");
			continue;
		} else if (kind == 5) {			/* lettura */
			ssize_t a, b;

			if (RND(2))
				posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
			a = pread(fd, got, len, off);
			b = pread(rd, buf, len, off);
			if (a != b || (a > 0 && memcmp(got, buf, a)))
				die("lettura diversa all'operazione %u (off %llu len %llu)", i, (unsigned long long)off,
				    (unsigned long long)len);
			continue;
		} else if (pwrite(kind == 2 ? dfd : fd, buf, len, off) != (ssize_t)len) {
			die("pwrite");
		}
		if (pwrite(rd, buf, len, off) != (ssize_t)len)
			die("pwrite di riferimento");
		if (off + len > size)
			size = off + len;
		if (!RND(40) && fsync(fd))
			die("fsync");
	}
	printf("MUTATE OK: %u operazioni, %llu byte\n", ops, (unsigned long long)size);
	return 0;
#undef RND
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	umask(0);
	if (argc == 5 && !strcmp(argv[1], "run"))
		return cmd_run(argv[2], strtoull(argv[3], 0, 0), strtoul(argv[4], 0, 0));
	if (argc >= 4 && !strcmp(argv[1], "handle-save"))
		return cmd_handle_save(argv[2], argc - 3, argv + 3);
	if (argc == 4 && !strcmp(argv[1], "handle-open"))
		return cmd_handle_open(argv[2], argv[3]);
	if (argc == 6 && !strcmp(argv[1], "mount")) {	/* mount(2) con le opzioni cosi' come sono (NFS senza mount.nfs) */
		if (mount(argv[3], argv[4], argv[2], 0, argv[5]))
			die("mount %s", argv[3]);
		return 0;
	}
	if ((argc == 4 || argc == 7) && !strcmp(argv[1], "clone")) {	/* clone src dst [off len dstoff] */
		int in = open(argv[2], O_RDONLY), out = open(argv[3], O_RDWR | O_CREAT, 0644);
		struct file_clone_range r = { .src_fd = in };

		if (argc == 7) {
			r.src_offset = strtoull(argv[4], 0, 0);
			r.src_length = strtoull(argv[5], 0, 0);
			r.dest_offset = strtoull(argv[6], 0, 0);
		}
		if (in < 0 || out < 0)
			die("open");
		if (ioctl(out, FICLONERANGE, &r))
			die("FICLONERANGE");
		return 0;
	}
	if (argc == 7 && !strcmp(argv[1], "dedupe")) {		/* dedupe src off len dst off */
		struct { struct dedupe_range h; struct dedupe_info i; } d = {};
		int in = open(argv[2], O_RDONLY), out = open(argv[5], O_RDWR);

		if (in < 0 || out < 0)
			die("open");
		d.h.src_offset = strtoull(argv[3], 0, 0);
		d.h.src_length = strtoull(argv[4], 0, 0);
		d.h.dest_count = 1;
		d.i.dest_fd = out;
		d.i.dest_offset = strtoull(argv[6], 0, 0);
		if (ioctl(in, FIDEDUPERANGE, &d.h))
			die("FIDEDUPERANGE");
		if (d.i.status < 0) {
			errno = -d.i.status;
			die("dedupe");
		}
		printf("%s %llu\n", d.i.status == 1 ? "diversi" : "uguali", (unsigned long long)d.i.bytes_deduped);
		return 0;
	}
	if (argc == 6 && !strcmp(argv[1], "mutate"))
		return cmd_mutate(argv[2], argv[3], strtoull(argv[4], 0, 0), strtoul(argv[5], 0, 0));
	if (argc >= 5 && !strcmp(argv[1], "as")) {
		if (setgroups(0, NULL) || setgid(atoi(argv[3])) || setuid(atoi(argv[2])))
			die("cambio di identita'");
		execvp(argv[4], argv + 4);
		die("exec %s", argv[4]);
	}
	fprintf(stderr, "uso: fsops run|handle-save|handle-open|as ...\n");
	return 2;
}
