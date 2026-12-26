// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Finestra adattiva per i file PLAIN (parametro adaptive_window, spento di default). Una finestra di lettura e una di
 * scrittura per volume, di 2^n blocchi. Si parte da un blocco e si raddoppia: di ogni gradino si prende la mediana di
 * piu' misure (byte per tempo in cui c'e' almeno una finestra in lavorazione), perche' la singola misura oscilla di
 * decine di punti. A parita' (entro il 5%) vince la finestra piu' grande, e si guarda qualche gradino oltre perche' la
 * curva ha degli avvallamenti. Poi ogni tanto si prova il gradino vicino, alternando le due finestre cosi' che un
 * cambio di carico pesi su entrambe. Il valore scelto sta in 4 byte del profilo del superblocco: letto al montaggio,
 * riscritto solo se cambia e a volume fermo.
 */
#include <linux/math64.h>
#include <linux/log2.h>
#include "hyperfs.h"

#define WIN_EPOCH_MIN	8192u		/* blocchi per misura (32 MiB): piu' della coda del disco */
#define WIN_EPOCH_WIN	16u		/* e almeno tante finestre */
#define WIN_AHEAD	4		/* gradini provati oltre il migliore prima di fermarsi */
#define WIN_PROBE	32u		/* misure fra due prove del gradino vicino */
#define WIN_RELAX	(5 * HZ)

bool hfs_adaptive_window;
module_param_named(adaptive_window, hfs_adaptive_window, bool, 0644);
MODULE_PARM_DESC(adaptive_window, "finestra adattiva 2^n per lettura e scrittura dei file PLAIN (predefinito: no)");

static unsigned int window_force;
module_param(window_force, uint, 0644);
MODULE_PARM_DESC(window_force, "con adaptive_window: finestra fissa di tanti blocchi (potenza di 2), 0 = adattiva");

u32 hfs_win_blocks(struct hfs_tuner *t)
{
	u32 f = READ_ONCE(window_force);

	return f ? min_t(u32, rounddown_pow_of_two(f), 1u << HFS_WIN_MAX_LOG) : 1u << READ_ONCE(t->cur);
}

enum { WIN_UP, WIN_SETTLED, WIN_TRY };

/*
 * Byte salvato: (log2 + 1) nei 7 bit bassi, 0 = mai misurata; WIN_EXPLORING = esplorazione non finita, da riprendere
 * al montaggio successivo. Un gradino in prova non conta.
 */
#define WIN_EXPLORING	0x80u

static u8 win_value(struct hfs_tuner *t)
{
	if (t->state == WIN_UP)
		return t->ref ? (t->prev + 1) | WIN_EXPLORING : 0;
	return (t->state == WIN_TRY ? t->prev : t->cur) + 1;
}

static u32 win_saved_blocks(u8 v)
{
	v &= ~WIN_EXPLORING;
	return v ? 1u << (v - 1) : 0;
}

static u64 win_median(u64 *v)
{
	u32 i, j;

	for (i = 1; i < HFS_WIN_SAMPLES; i++)
		for (j = i; j && v[j - 1] > v[j]; j--)
			swap(v[j - 1], v[j]);
	return v[HFS_WIN_SAMPLES / 2];
}

static void win_decide(struct hfs_tuner *t, u64 rate)
{
	u64 m, base;
	u8 other;

	switch (t->state) {
	case WIN_UP:
		t->smp[0][t->n++] = rate;
		if (t->n < HFS_WIN_SAMPLES)
			return;
		t->n = 0;
		m = win_median(t->smp[0]);
		if (m * 100 >= t->ref * 95) {	/* meglio o pari al migliore: la piu' grande */
			t->prev = t->cur;
			t->ref = max(t->ref, m);
		}
		if (t->cur < HFS_WIN_MAX_LOG && t->cur - t->prev < WIN_AHEAD) {
			t->cur++;
		} else {
			t->cur = t->prev;
			t->state = WIN_SETTLED;
		}
		return;
	case WIN_SETTLED:
		if (++t->epochs < WIN_PROBE)
			return;
		t->epochs = 0;
		t->up = !t->up;
		if (t->prev == 0)
			t->up = true;
		if (t->prev == HFS_WIN_MAX_LOG)
			t->up = false;
		t->n = 0;
		t->state = WIN_TRY;	/* la prima misura e' della finestra di partenza */
		return;
	default:	/* misure alternate: partenza, vicina, partenza, vicina... */
		t->smp[t->cur != t->prev][t->n / 2] = rate;
		other = t->up ? t->prev + 1 : t->prev - 1;
		if (++t->n < 2 * HFS_WIN_SAMPLES) {
			t->cur = t->n & 1 ? other : t->prev;
			return;
		}
		base = win_median(t->smp[0]);
		m = win_median(t->smp[1]);
		/* piu' grande: basta non perdere piu' del 5%; piu' piccola: deve guadagnarlo */
		if (m * 100 >= base * (t->up ? 95 : 105))
			t->prev = other;
		t->cur = t->prev;
		t->n = 0;
		t->state = WIN_SETTLED;
	}
}

void hfs_win_start(struct hfs_tuner *t)
{
	unsigned long fl;

	spin_lock_irqsave(&t->lock, fl);
	if (!t->inflight++)
		t->busy_since = ktime_get_ns();
	spin_unlock_irqrestore(&t->lock, fl);
}

/* Una finestra e' finita (anche da interrupt). 'full' = era grande quanto la finestra corrente. */
void hfs_win_done(struct hfs_tuner *t, u32 blocks, bool full)
{
	u64 now = ktime_get_ns();
	unsigned long fl;
	u32 target;

	spin_lock_irqsave(&t->lock, fl);
	t->activity++;
	t->blocks += blocks;
	if (full)
		t->full_blocks += blocks;
	if (!--t->inflight)
		t->busy_ns += now - t->busy_since;
	if (READ_ONCE(window_force)) {		/* finestra fissa: il regolatore non impara da misure non sue */
		t->blocks = t->full_blocks = 0;
		t->busy_ns = 0;
		spin_unlock_irqrestore(&t->lock, fl);
		return;
	}
	target = max(WIN_EPOCH_MIN, WIN_EPOCH_WIN << t->cur);
	if (t->blocks >= target) {
		if (t->inflight) {
			t->busy_ns += now - t->busy_since;
			t->busy_since = now;
		}
		/* se la finestra quasi non e' stata usata (file piccoli, accessi sparsi) la misura non dice niente */
		if (t->full_blocks * 2 >= t->blocks && t->busy_ns >= 1000)
			win_decide(t, div64_u64((u64)t->blocks * 1000000, t->busy_ns / 1000));
		t->blocks = t->full_blocks = 0;
		t->busy_ns = 0;
	}
	spin_unlock_irqrestore(&t->lock, fl);
}

static void win_init_one(struct hfs_tuner *t, u8 saved)
{
	u8 v = saved & ~WIN_EXPLORING;

	spin_lock_init(&t->lock);
	t->state = WIN_UP;
	if (!v || v > HFS_WIN_MAX_LOG + 1)
		return;
	t->cur = t->prev = v - 1;
	if (saved & WIN_EXPLORING)
		t->ref = 1;		/* si riparte dal gradino raggiunto: la prima misura lo ridiventa il migliore */
	else
		t->state = WIN_SETTLED;
}

/* Porta nel superblocco le finestre scelte. Al piu' una transazione, e solo se sono cambiate. */
void hfs_win_save(struct super_block *sb)
{
	struct hfs_sb_info *sbi = HFS_SB(sb);
	u32 v = win_value(&sbi->rd_win) | (u32)win_value(&sbi->wr_win) << 8;

	if (!v || sb_rdonly(sb) || v == le32_to_cpu(sbi->disk.profile.io_window))
		return;
	down_write(&sbi->tree_lock);
	if (!sbi->aborted && sbi->rw_ready) {
		sbi->disk.profile.io_window = cpu_to_le32(v);
		sbi->txn_dirty = true;
		hfs_commit_locked(sb);
		pr_info("hyperfs: finestre salvate: lettura %u blocchi, scrittura %u blocchi (0 = mai misurata)\n",
			win_saved_blocks(v), win_saved_blocks(v >> 8));
	}
	up_write(&sbi->tree_lock);
}

static void win_work(struct work_struct *w)
{
	struct hfs_sb_info *sbi = container_of(to_delayed_work(w), struct hfs_sb_info, win_work);
	struct super_block *sb = sbi->sb;
	u64 act = READ_ONCE(sbi->rd_win.activity) + READ_ONCE(sbi->wr_win.activity);

	if (act == sbi->win_seen && down_read_trylock(&sb->s_umount)) {	/* fermo dall'ultimo giro */
		if (sb->s_root)
			hfs_win_save(sb);
		up_read(&sb->s_umount);
	}
	sbi->win_seen = act;
	schedule_delayed_work(&sbi->win_work, WIN_RELAX);
}

void hfs_win_mount(struct hfs_sb_info *sbi)
{
	u32 v = le32_to_cpu(sbi->disk.profile.io_window);

	win_init_one(&sbi->rd_win, v & 0xff);
	win_init_one(&sbi->wr_win, (v >> 8) & 0xff);
	if (v)
		pr_info("hyperfs: finestre caricate: lettura %u blocchi, scrittura %u blocchi (0 = mai misurata)\n",
			win_saved_blocks(v), win_saved_blocks(v >> 8));
	sbi->wr_fit = 1u << HFS_WIN_MAX_LOG;
	if (!sb_rdonly(sbi->sb))
		schedule_delayed_work(&sbi->win_work, WIN_RELAX);
}

void hfs_win_new(struct hfs_sb_info *sbi)
{
	INIT_DELAYED_WORK(&sbi->win_work, win_work);
}
