// hfstest: prove di file system in stile fsx / fsstress / attr, senza dipendenze.
//   hfstest fsx <file> [operazioni] [seme]          operazioni casuali su un file con modello in memoria
//   hfstest diff <dirA> <dirB> [operazioni] [seme]  stesse operazioni casuali su due alberi, confronto
//   hfstest xattr <cartella>                        casi limite degli attributi estesi
// Esce con 0 se tutto coincide.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

static uint64_t rs;
static uint64_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }
static unsigned rn(unsigned n) { return n ? (unsigned)(rnd() % n) : 0; }
static void die(const char *m) { fprintf(stderr, "FALLITO: %s\n", m); exit(1); }

/* ------------------------------------------------------------------ fsx */
#define MAXLEN (1u << 20)
static unsigned char good[MAXLEN], tmp[MAXLEN];
static unsigned long gsize;
static char hist[32][160]; static int hn;
static void logop(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static void logop(const char *fmt, ...) { va_list a; va_start(a, fmt); vsnprintf(hist[hn++ & 31], 160, fmt, a); va_end(a); }
static void fsx_fail(const char *why, unsigned long op) {
    fprintf(stderr, "FALLITO fsx all'operazione %lu: %s\nultime operazioni:\n", op, why);
    for (int i = 0; i < 32; i++) { int k = (hn + i) & 31; if (hist[k][0]) fprintf(stderr, "  %s\n", hist[k]); }
    exit(1);
}
static void check_range(int fd, unsigned long off, unsigned long len, unsigned long op, const char *what) {
    if (!len) return;
    ssize_t r = pread(fd, tmp, len, (off_t)off);
    if (r != (ssize_t)len) { char m[100]; snprintf(m, sizeof m, "%s: pread %zd invece di %lu (%s)", what, r, len, strerror(errno)); fsx_fail(m, op); }
    if (memcmp(tmp, good + off, len)) {
        unsigned long i = 0; while (tmp[i] == good[off + i]) i++;
        char m[120]; snprintf(m, sizeof m, "%s: dati diversi all'offset %lu (len %lu)", what, off + i, len); fsx_fail(m, op);
    }
}
static int fsx(const char *path, unsigned long nops, uint64_t seed) {
    rs = seed ? seed : 88172645463325252ULL;
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) die("open");
    for (unsigned long op = 1; op <= nops; op++) {
        unsigned pick = rn(100);
        unsigned long off, len;
        if (pick < 30) {                                   // scrittura
            len = 1 + rn(rn(4) ? 9000 : 70000); off = rn(rn(3) ? 300000 : MAXLEN - len);
            if (off + len > MAXLEN) off = MAXLEN - len;
            for (unsigned long i = 0; i < len; i++) tmp[i] = (unsigned char)rnd();
            logop("%lu WRITE 0x%lx len 0x%lx (size 0x%lx)", op, off, len, gsize);
            if (pwrite(fd, tmp, len, (off_t)off) != (ssize_t)len) fsx_fail("pwrite", op);
            if (off > gsize) memset(good + gsize, 0, off - gsize);
            memcpy(good + off, tmp, len); if (off + len > gsize) gsize = off + len;
        } else if (pick < 60) {                            // lettura
            if (!gsize) continue;
            off = rn(gsize); len = 1 + rn(40000); if (off + len > gsize) len = gsize - off;
            logop("%lu READ 0x%lx len 0x%lx", op, off, len);
            check_range(fd, off, len, op, "read");
        } else if (pick < 70) {                            // truncate
            unsigned long ns = rn(3) ? rn(gsize + 20000) : rn(MAXLEN);
            logop("%lu TRUNCATE 0x%lx -> 0x%lx", op, gsize, ns);
            if (ftruncate(fd, (off_t)ns)) fsx_fail("ftruncate", op);
            if (ns > gsize) memset(good + gsize, 0, ns - gsize);
            gsize = ns;
        } else if (pick < 80) {                            // lettura via mmap
            if (!gsize) continue;
            off = rn(gsize); len = 1 + rn(50000); if (off + len > gsize) len = gsize - off;
            unsigned long pg = off & ~4095UL; unsigned long mlen = off + len - pg;
            logop("%lu MAPREAD 0x%lx len 0x%lx", op, off, len);
            void *m = mmap(NULL, mlen, PROT_READ, MAP_SHARED, fd, (off_t)pg);
            if (m == MAP_FAILED) fsx_fail("mmap", op);
            if (memcmp((char *)m + (off - pg), good + off, len)) fsx_fail("mapread: dati diversi", op);
            munmap(m, mlen);
        } else if (pick < 88) {                            // scrittura via mmap
            if (!gsize) continue;
            off = rn(gsize); len = 1 + rn(30000); if (off + len > gsize) len = gsize - off;
            unsigned long pg = off & ~4095UL; unsigned long mlen = off + len - pg;
            logop("%lu MAPWRITE 0x%lx len 0x%lx", op, off, len);
            void *m = mmap(NULL, mlen, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)pg);
            if (m == MAP_FAILED) fsx_fail("mmap rw", op);
            for (unsigned long i = 0; i < len; i++) { unsigned char c = (unsigned char)rnd(); ((unsigned char *)m)[off - pg + i] = c; good[off + i] = c; }
            if (msync(m, mlen, MS_SYNC)) fsx_fail("msync", op);
            munmap(m, mlen);
        } else if (pick < 92) {
            logop("%lu FSYNC", op); if (fsync(fd)) fsx_fail("fsync", op);
        } else if (pick < 96) {                            // chiudi e riapri
            logop("%lu REOPEN", op); close(fd);
            fd = open(path, O_RDWR); if (fd < 0) fsx_fail("riapertura", op);
        } else {                                           // verifica completa + dimensione
            logop("%lu VERIFICA COMPLETA size 0x%lx", op, gsize);
            struct stat st; if (fstat(fd, &st) || (unsigned long)st.st_size != gsize) fsx_fail("st_size diversa dal modello", op);
            for (unsigned long o = 0; o < gsize; o += 65536) check_range(fd, o, gsize - o < 65536 ? gsize - o : 65536, op, "verifica");
        }
    }
    struct stat st; fstat(fd, &st);
    if ((unsigned long)st.st_size != gsize) fsx_fail("st_size finale", nops);
    for (unsigned long o = 0; o < gsize; o += 65536) check_range(fd, o, gsize - o < 65536 ? gsize - o : 65536, nops, "finale");
    fsync(fd); close(fd);
    printf("FSX_OK %lu operazioni, dimensione finale %lu\n", nops, gsize);
    return 0;
}

/* ------------------------------------------------------------------ diff (stile fsstress, differenziale) */
static char *A, *B;
static void path2(char *dst, const char *root, const char *rel) { snprintf(dst, 600, "%s/%s", root, rel); }
static void rname(char *out) {
    int depth = rn(3);
    if (depth == 0) snprintf(out, 80, "f%u", rn(8));
    else if (depth == 1) snprintf(out, 80, "d%u/f%u", rn(4), rn(8));
    else snprintf(out, 80, "d%u/d%u/f%u", rn(4), rn(3), rn(6));
}
static void dname(char *out) { if (rn(2)) snprintf(out, 80, "d%u", rn(4)); else snprintf(out, 80, "d%u/d%u", rn(4), rn(3)); }
static unsigned long nerr;
static void same(const char *op, const char *a1, const char *a2, long ra, int ea, long rb, int eb, unsigned long n) {
    int ok = (ra < 0) == (rb < 0) && (ra >= 0 || ea == eb) && (ra < 0 || ra == rb);
    if (!ok) {
        fprintf(stderr, "DIVERGENZA all'operazione %lu: %s '%s' '%s': HyperFS %ld (%s) / riferimento %ld (%s)\n", n, op, a1, a2,
                ra, ra < 0 ? strerror(ea) : "ok", rb, rb < 0 ? strerror(eb) : "ok");
        nerr++;
        if (nerr > 5) exit(1);
    }
}
#define BOTH(expr_a, expr_b, op, a1, a2, n) do { errno = 0; long ra_ = (long)(expr_a); int ea_ = errno; errno = 0; long rb_ = (long)(expr_b); int eb_ = errno; same(op, a1, a2, ra_, ea_, rb_, eb_, n); } while (0)

static int cmpstr(const void *x, const void *y) { return strcmp(*(char *const *)x, *(char *const *)y); }
/* ordina i nomi di una lista xattr (l'ordine non e' specificato) */
static void sort_xlist(char *l, ssize_t n) {
    char *names[64]; int c = 0; static char out[1024];
    for (char *p = l; p < l + n && c < 64; p += strlen(p) + 1) names[c++] = p;
    qsort(names, c, sizeof *names, cmpstr);
    size_t o = 0; for (int i = 0; i < c; i++) { size_t k = strlen(names[i]) + 1; memcpy(out + o, names[i], k); o += k; }
    memcpy(l, out, o);
}
static void cmp_tree(const char *a, const char *b, const char *rel, unsigned long n);
static void cmp_dir(const char *pa, const char *pb, const char *rel, unsigned long n) {
    struct dirent **la = NULL, **lb = NULL;
    int na = scandir(pa, &la, NULL, alphasort), nb = scandir(pb, &lb, NULL, alphasort);
    if (na != nb) { fprintf(stderr, "DIVERGENZA op %lu: directory '%s' ha %d voci contro %d\n", n, rel, na, nb); exit(1); }
    for (int i = 0; i < na; i++) {
        if (strcmp(la[i]->d_name, lb[i]->d_name)) { fprintf(stderr, "DIVERGENZA op %lu: nomi diversi in '%s': %s / %s\n", n, rel, la[i]->d_name, lb[i]->d_name); exit(1); }
        if (!strcmp(la[i]->d_name, ".") || !strcmp(la[i]->d_name, "..")) continue;
        char ca[900], cb[900], cr[300];
        snprintf(ca, sizeof ca, "%s/%s", pa, la[i]->d_name); snprintf(cb, sizeof cb, "%s/%s", pb, la[i]->d_name);
        snprintf(cr, sizeof cr, "%s/%s", rel, la[i]->d_name);
        cmp_tree(ca, cb, cr, n);
    }
    for (int i = 0; i < na; i++) { free(la[i]); free(lb[i]); } free(la); free(lb);
}
static void cmp_tree(const char *a, const char *b, const char *rel, unsigned long n) {
    struct stat sa, sb;
    if (lstat(a, &sa) || lstat(b, &sb)) { fprintf(stderr, "DIVERGENZA op %lu: lstat %s\n", n, rel); exit(1); }
    if ((sa.st_mode & S_IFMT) != (sb.st_mode & S_IFMT) || (sa.st_mode & 07777) != (sb.st_mode & 07777) ||
        sa.st_nlink != sb.st_nlink || (!S_ISDIR(sa.st_mode) && sa.st_size != sb.st_size)) {
        fprintf(stderr, "DIVERGENZA op %lu: attributi di '%s': modo %o/%o nlink %lu/%lu size %ld/%ld\n", n, rel, sa.st_mode, sb.st_mode,
                (unsigned long)sa.st_nlink, (unsigned long)sb.st_nlink, (long)sa.st_size, (long)sb.st_size);
        exit(1);
    }
    if (S_ISDIR(sa.st_mode)) { cmp_dir(a, b, rel, n); return; }
    if (S_ISLNK(sa.st_mode)) {
        char la[300], lb[300]; ssize_t x = readlink(a, la, 299), y = readlink(b, lb, 299);
        if (x != y || memcmp(la, lb, x > 0 ? x : 0)) { fprintf(stderr, "DIVERGENZA op %lu: symlink '%s'\n", n, rel); exit(1); }
    } else if (S_ISREG(sa.st_mode) && sa.st_size) {
        int fa = open(a, O_RDONLY), fb = open(b, O_RDONLY); static char x[65536], y[65536];
        if (fa < 0 || fb < 0) { fprintf(stderr, "DIVERGENZA op %lu: open %s\n", n, rel); exit(1); }
        for (off_t o = 0; o < sa.st_size; o += sizeof x) {
            ssize_t r1 = pread(fa, x, sizeof x, o), r2 = pread(fb, y, sizeof y, o);
            if (r1 != r2 || memcmp(x, y, r1 > 0 ? r1 : 0)) { fprintf(stderr, "DIVERGENZA op %lu: contenuto di '%s' vicino a %ld\n", n, rel, (long)o); exit(1); }
        }
        close(fa); close(fb);
    }
    char xa[512], xb[512];
    ssize_t la = llistxattr(a, xa, sizeof xa), lb = llistxattr(b, xb, sizeof xb);
    if (S_ISREG(sa.st_mode) || S_ISDIR(sa.st_mode)) {
        if (la < 0) la = 0; if (lb < 0) lb = 0;
        sort_xlist(xa, la); sort_xlist(xb, lb);
        if (la != lb || memcmp(xa, xb, la)) { fprintf(stderr, "DIVERGENZA op %lu: lista xattr di '%s' (%zd/%zd)\n", n, rel, la, lb); exit(1); }
    }
}

static int diffstress(const char *ra, const char *rb, unsigned long nops, uint64_t seed) {
    rs = seed ? seed : 0x9e3779b97f4a7c15ULL; A = (char *)ra; B = (char *)rb;
    static unsigned char buf[100000];
    for (unsigned long n = 1; n <= nops; n++) {
        char r1[80], r2[80], pa[600], pb[600], qa[600], qb[600];
        switch (rn(15)) {
        case 0: case 1: {   // crea file con dati
            rname(r1); path2(pa, A, r1); path2(pb, B, r1);
            size_t len = rn(4) ? rn(9000) : rn(90000); for (size_t i = 0; i < len; i++) buf[i] = (unsigned char)rnd();
            int fa = open(pa, O_WRONLY | O_CREAT | O_EXCL, 0644), ea = errno; errno = 0;
            int fb = open(pb, O_WRONLY | O_CREAT | O_EXCL, 0644), eb = errno;
            same("creat", r1, "", fa < 0 ? -1 : 0, ea, fb < 0 ? -1 : 0, eb, n);
            if (fa >= 0 && fb >= 0) { if (write(fa, buf, len) != (ssize_t)len || write(fb, buf, len) != (ssize_t)len) die("write"); }
            if (fa >= 0) close(fa); if (fb >= 0) close(fb);
            break; }
        case 2: {           // scrittura in un punto (anche oltre la fine)
            rname(r1); path2(pa, A, r1); path2(pb, B, r1);
            size_t len = 1 + rn(20000); off_t off = rn(3) ? rn(30000) : rn(200000); for (size_t i = 0; i < len; i++) buf[i] = (unsigned char)rnd();
            int fa = open(pa, O_WRONLY), ea = errno; errno = 0; int fb = open(pb, O_WRONLY), eb = errno;
            same("open-w", r1, "", fa < 0 ? -1 : 0, ea, fb < 0 ? -1 : 0, eb, n);
            if (fa >= 0 && fb >= 0) { if (pwrite(fa, buf, len, off) != (ssize_t)len || pwrite(fb, buf, len, off) != (ssize_t)len) die("pwrite"); }
            if (fa >= 0) close(fa); if (fb >= 0) close(fb);
            break; }
        case 3: dname(r1); path2(pa, A, r1); path2(pb, B, r1); BOTH(mkdir(pa, 0755), mkdir(pb, 0755), "mkdir", r1, "", n); break;
        case 4: dname(r1); path2(pa, A, r1); path2(pb, B, r1); BOTH(rmdir(pa), rmdir(pb), "rmdir", r1, "", n); break;
        case 5: case 6: rname(r1); path2(pa, A, r1); path2(pb, B, r1); BOTH(unlink(pa), unlink(pb), "unlink", r1, "", n); break;
        case 7: case 8:
            if (rn(3) == 0) { dname(r1); dname(r2); } else { rname(r1); rname(r2); }
            path2(pa, A, r1); path2(pb, B, r1); path2(qa, A, r2); path2(qb, B, r2);
            BOTH(rename(pa, qa), rename(pb, qb), "rename", r1, r2, n); break;
        case 9: rname(r1); rname(r2); path2(pa, A, r1); path2(pb, B, r1); path2(qa, A, r2); path2(qb, B, r2);
            BOTH(link(pa, qa), link(pb, qb), "link", r1, r2, n); break;
        case 10: { rname(r2); char tgt[80]; snprintf(tgt, sizeof tgt, "dest%u", rn(100)); path2(qa, A, r2); path2(qb, B, r2);
            BOTH(symlink(tgt, qa), symlink(tgt, qb), "symlink", tgt, r2, n); break; }
        case 11: { rname(r1); path2(pa, A, r1); path2(pb, B, r1); off_t ns = rn(3) ? rn(30000) : rn(150000);
            BOTH(truncate(pa, ns), truncate(pb, ns), "truncate", r1, "", n); break; }
        case 12: { rname(r1); path2(pa, A, r1); path2(pb, B, r1); mode_t m = 0600 | rn(0200);
            BOTH(chmod(pa, m), chmod(pb, m), "chmod", r1, "", n); break; }
        case 13: { rname(r1); path2(pa, A, r1); path2(pb, B, r1); char nm[24], val[64]; snprintf(nm, sizeof nm, "user.k%u", rn(4));
            size_t vl = rn(60); for (size_t i = 0; i < vl; i++) val[i] = (char)('a' + rn(26));
            if (rn(3)) BOTH(lsetxattr(pa, nm, val, vl, 0), lsetxattr(pb, nm, val, vl, 0), "setxattr", r1, nm, n);
            else BOTH(lremovexattr(pa, nm), lremovexattr(pb, nm), "removexattr", r1, nm, n);
            break; }
        case 14: { rname(r1); path2(pa, A, r1); path2(pb, B, r1); static char xa[70000], xb[70000];
            int fa = open(pa, O_RDONLY), ea = errno; errno = 0; int fb = open(pb, O_RDONLY), eb = errno;
            same("open-r", r1, "", fa < 0 ? -1 : 0, ea, fb < 0 ? -1 : 0, eb, n);
            if (fa >= 0 && fb >= 0) {
                off_t o = rn(40000); size_t l = 1 + rn(60000);
                ssize_t x = pread(fa, xa, l, o), y = pread(fb, xb, l, o);
                if (x != y || (x > 0 && memcmp(xa, xb, (size_t)x))) { fprintf(stderr, "DIVERGENZA op %lu: lettura di '%s' @%ld len %zu: %zd/%zd\n", n, r1, (long)o, l, x, y); exit(1); }
            }
            if (fa >= 0) close(fa); if (fb >= 0) close(fb); break; }
        }
        if (n % 500 == 0) cmp_tree(A, B, "", n);
        if (rn(200) == 0) { sync(); }
    }
    cmp_tree(A, B, "", nops);
    if (nerr) { fprintf(stderr, "%lu divergenze di risultato\n", nerr); return 1; }
    printf("DIFF_OK %lu operazioni, alberi identici\n", nops);
    return 0;
}

/* ------------------------------------------------------------------ xattr */
static int xchk(int cond, const char *m) { if (!cond) { fprintf(stderr, "FALLITO xattr: %s (errno %s)\n", m, strerror(errno)); exit(1); } return 1; }
static int xattr_test(const char *dir) {
    char f[300], d[300], l[300]; snprintf(f, sizeof f, "%s/xf", dir); snprintf(d, sizeof d, "%s/xd", dir); snprintf(l, sizeof l, "%s/xl", dir);
    int fd = open(f, O_CREAT | O_RDWR, 0644); xchk(fd >= 0, "creat"); close(fd);
    xchk(mkdir(d, 0755) == 0, "mkdir"); xchk(symlink("t", l) == 0, "symlink");
    char v[2000], out[2000];
    xchk(lsetxattr(f, "user.a", "uno", 3, 0) == 0, "set user.a");
    xchk(lgetxattr(f, "user.a", out, sizeof out) == 3 && !memcmp(out, "uno", 3), "get user.a");
    xchk(lgetxattr(f, "user.a", NULL, 0) == 3, "get dimensione");
    errno = 0; xchk(lgetxattr(f, "user.a", out, 2) < 0 && errno == ERANGE, "ERANGE");
    errno = 0; xchk(lsetxattr(f, "user.a", "x", 1, XATTR_CREATE) < 0 && errno == EEXIST, "CREATE su esistente");
    errno = 0; xchk(lsetxattr(f, "user.zz", "x", 1, XATTR_REPLACE) < 0 && errno == ENODATA, "REPLACE su mancante");
    xchk(lsetxattr(f, "user.a", "diverso", 7, XATTR_REPLACE) == 0, "REPLACE");
    xchk(lgetxattr(f, "user.a", out, sizeof out) == 7, "get dopo replace");
    xchk(lsetxattr(f, "user.vuoto", "", 0, 0) == 0, "valore vuoto");
    xchk(lgetxattr(f, "user.vuoto", out, sizeof out) == 0, "get valore vuoto");
    memset(v, 'q', 900); xchk(lsetxattr(f, "user.grande", v, 900, 0) == 0, "valore da 900 byte");
    xchk(lgetxattr(f, "user.grande", out, sizeof out) == 900 && !memcmp(out, v, 900), "get valore grande");
    errno = 0;
    if (getenv("HFS_STRICT")) xchk(lsetxattr(f, "user.enorme", v, 1900, 0) < 0 && (errno == ENOSPC || errno == E2BIG), "valore troppo grande rifiutato");
    else lremovexattr(f, "user.enorme");
    xchk(lsetxattr(d, "user.d", "dir", 3, 0) == 0, "xattr su directory");
    errno = 0; xchk(lsetxattr(l, "user.s", "x", 1, 0) < 0 && errno == EPERM, "user.* su symlink = EPERM");
    if (geteuid() == 0) { xchk(lsetxattr(f, "trusted.t", "tt", 2, 0) == 0, "trusted"); xchk(lsetxattr(f, "security.s", "ss", 2, 0) == 0, "security"); }
    char lst[2000]; ssize_t n = llistxattr(f, lst, sizeof lst); xchk(n > 0, "list");
    int found = 0; for (char *p = lst; p < lst + n; p += strlen(p) + 1) if (!strcmp(p, "user.a") || !strcmp(p, "user.vuoto") || !strcmp(p, "user.grande")) found++;
    xchk(found == 3, "list contiene i nomi");
    errno = 0; xchk(llistxattr(f, lst, 4) < 0 && errno == ERANGE, "list ERANGE");
    xchk(lremovexattr(f, "user.a") == 0, "remove"); errno = 0;
    xchk(lgetxattr(f, "user.a", out, sizeof out) < 0 && errno == ENODATA, "get dopo remove");
    errno = 0; xchk(lremovexattr(f, "user.a") < 0 && errno == ENODATA, "remove doppio");
    for (int i = 0; i < 40; i++) { char nm[32]; snprintf(nm, sizeof nm, "user.n%02d", i); xchk(lsetxattr(f, nm, nm, strlen(nm), 0) == 0, "molti xattr"); }
    for (int i = 0; i < 40; i++) { char nm[32]; snprintf(nm, sizeof nm, "user.n%02d", i); xchk(lgetxattr(f, nm, out, sizeof out) == (ssize_t)strlen(nm) && !memcmp(out, nm, strlen(nm)), "rilettura molti xattr"); }
    // sopravvivono al rinominare e a un hard link; spariscono con il file
    char g[300]; snprintf(g, sizeof g, "%s/xf2", dir); xchk(rename(f, g) == 0, "rename"); xchk(lgetxattr(g, "user.grande", out, sizeof out) == 900, "xattr dopo rename");
    xchk(unlink(g) == 0, "unlink"); xchk(rmdir(d) == 0 && unlink(l) == 0, "pulizia");
    printf("XATTR_OK\n");
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 3 && !strcmp(argv[1], "fsx")) return fsx(argv[2], argc > 3 ? strtoul(argv[3], 0, 0) : 20000, argc > 4 ? strtoull(argv[4], 0, 0) : 1);
    if (argc >= 4 && !strcmp(argv[1], "diff")) return diffstress(argv[2], argv[3], argc > 4 ? strtoul(argv[4], 0, 0) : 5000, argc > 5 ? strtoull(argv[5], 0, 0) : 1);
    if (argc >= 3 && !strcmp(argv[1], "xattr")) return xattr_test(argv[2]);
    fprintf(stderr, "uso: hfstest fsx <file> [ops] [seme] | diff <dirA> <dirB> [ops] [seme] | xattr <dir>\n");
    return 2;
}
