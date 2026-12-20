// mailload: traffico di posta sintetico su una Maildir (consegna con fsync, lettura, spostamento new->cur, cancellazione),
// con la latenza di ogni operazione. Uso: mailload <cartella> <secondi> <etichetta> [pausa_us]
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ULL + t.tv_nsec; }
#define MAXS 200000
struct Lat { uint64_t *v; size_t n; };
static void add(struct Lat *l, uint64_t d) { if (l->n < MAXS) l->v[l->n++] = d; }
static int cmp(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
static void report(const char *label, const char *op, struct Lat *l, double secs) {
    if (!l->n) { printf("RESULT %s %s 0 0 0 0 0\n", label, op); return; }
    qsort(l->v, l->n, sizeof(uint64_t), cmp);
    printf("RESULT %s %s %zu %.1f %llu %llu %llu\n", label, op, l->n, l->n / secs, (unsigned long long)(l->v[l->n / 2] / 1000),
           (unsigned long long)(l->v[(size_t)(l->n * 0.99)] / 1000), (unsigned long long)(l->v[l->n - 1] / 1000));
}
int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "uso: mailload <cartella> <secondi> <etichetta> [pausa_us]\n"); return 2; }
    const char *base = argv[1]; double secs = atof(argv[2]); const char *label = argv[3];
    useconds_t pause_us = argc > 4 ? (useconds_t)atoi(argv[4]) : 3000;
    char p[512], q[512];
    snprintf(p, sizeof p, "%s/tmp", base); mkdir(base, 0755); mkdir(p, 0755);
    snprintf(p, sizeof p, "%s/new", base); mkdir(p, 0755);
    snprintf(p, sizeof p, "%s/cur", base); mkdir(p, 0755);
    struct Lat dl = {malloc(MAXS * 8), 0}, rd = {malloc(MAXS * 8), 0}, mv = {malloc(MAXS * 8), 0}, rm = {malloc(MAXS * 8), 0};
    static char names[4096][64]; int have = 0, head = 0;      // anello dei file in cur/
    char *buf = malloc(1 << 20);
    for (size_t i = 0; i < (1 << 20); i++) buf[i] = (char)(rand() >> 7);
    srand(12345);
    uint64_t t0 = now_ns(), seq = 0;
    printf("BURST_START %s t=%llu\n", label, (unsigned long long)t0); fflush(stdout);
    while ((now_ns() - t0) < (uint64_t)(secs * 1e9)) {
        char nm[64]; snprintf(nm, sizeof nm, "%s.%llu.mail", label, (unsigned long long)seq++);
        size_t sz = 2048 + (size_t)rand() % (48 * 1024);
        uint64_t a = now_ns();
        snprintf(p, sizeof p, "%s/tmp/%s", base, nm);
        int fd = open(p, O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (fd < 0) { perror("open"); return 1; }
        if (write(fd, buf + rand() % 1000, sz) != (ssize_t)sz) { perror("write"); return 1; }
        fsync(fd); close(fd);
        snprintf(q, sizeof q, "%s/new/%s", base, nm);
        if (rename(p, q)) { perror("rename"); return 1; }
        add(&dl, now_ns() - a);
        // la posta consegnata viene "letta" e spostata in cur/
        a = now_ns();
        snprintf(p, sizeof p, "%s/cur/%s", base, nm);
        if (rename(q, p)) { perror("rename2"); return 1; }
        add(&mv, now_ns() - a);
        if (have) {
            int k = rand() % have;
            snprintf(q, sizeof q, "%s/cur/%s", base, names[k]);
            a = now_ns();
            int f2 = open(q, O_RDONLY);
            if (f2 >= 0) { while (read(f2, buf, 1 << 16) > 0) {} close(f2); }
            add(&rd, now_ns() - a);
        }
        if (have == 4096) {                                   // cancella il piu' vecchio
            snprintf(q, sizeof q, "%s/cur/%s", base, names[head]);
            a = now_ns(); unlink(q); add(&rm, now_ns() - a);
            strcpy(names[head], nm); head = (head + 1) % 4096;
        } else { strcpy(names[have++], nm); }
        usleep(pause_us);
    }
    uint64_t t1 = now_ns();
    printf("BURST_END %s t=%llu\n", label, (unsigned long long)t1);
    double s = (t1 - t0) / 1e9;
    report(label, "consegna", &dl, s); report(label, "sposta", &mv, s); report(label, "leggi", &rd, s); report(label, "cancella", &rm, s);
    return 0;
}
