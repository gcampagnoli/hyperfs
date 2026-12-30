/*
 * Truncate mentre la scrittura della coda e' in volo, poi commit provocato da un ALTRO file (un fsync di f riscriverebbe
 * la pagina prima del commit e nasconderebbe il difetto). uso: wbzero <f, gia' scritto e sporco> <g> <dimensione>
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if ((x) < 0) { perror(#x); return 1; } } while (0)

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
	int f, g;
	double t0, t1;

	if (argc != 4)
		return 2;
	CHECK(f = open(argv[1], O_RDWR));
	CHECK(g = open(argv[2], O_WRONLY | O_CREAT, 0644));
	CHECK(sync_file_range(f, 0, 0, SYNC_FILE_RANGE_WRITE));
	t0 = now();
	CHECK(ftruncate(f, atoll(argv[3])));
	t1 = now();
	/* il truncate aspetta il writeback della pagina: se torna subito, la scrittura non era in volo e la prova non vale */
	printf("TRUNCATE %.2f s\n", t1 - t0);
	if (t1 - t0 < 1) {
		puts("FALLITO: la scrittura non e' rimasta in volo");
		return 1;
	}
	CHECK(write(g, "x", 1));
	CHECK(fsync(g));
	return 0;
}
