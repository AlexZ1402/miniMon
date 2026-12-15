/*
 * MiniMon 0.7b - a tiny real-time process & load monitor (htop-like) for X11/XWayland.
 * Copyright (c) 2026 AlexZ1402 - MIT License, see LICENSE.
 * Reads /proc directly, draws with Xlib + Xft. No toolkit, no other deps.
 *
 * Keys:  c/m/p/n  sort by CPU / MEM / PID / NAME     k  show/hide kernel threads
 *        + / -    font size (also Ctrl+wheel)       a  toggle always-on-top
 *        b        toggle window border               h / right click  help
 *        Up/Down/PgUp/PgDn/Home/wheel  scroll        q / Esc  quit
 * Mouse: drag to move, drag edges/corners to resize, click a column header to sort.
 * Settings (on-top, border, font, sort, window geometry) persist in
 * $XDG_CONFIG_HOME/minimon.conf (default ~/.config/minimon.conf).
 */
#define _DEFAULT_SOURCE  /* not _GNU_SOURCE: that pulls in C23 __isoc23_* symbols (glibc 2.38+) */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/keysym.h>
#include <X11/cursorfont.h>
#include <X11/Xft/Xft.h>
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>

#define MINIMON_VERSION "0.7b"
#define MAXCPU 1024
#define INTERVAL_MS 1000

/* ---------- data ---------- */
typedef struct {
    int pid;
    char name[32];
    char state;
    double cpu, mem;
    unsigned long long ticks;
    int kthread;
} Proc;

static Proc *procs;
static int nprocs, capprocs;
static int *prev_pid;
static unsigned long long *prev_ticks;
static int nprev;

static int ncpu;
static unsigned long long ptot[MAXCPU + 1], pidle[MAXCPU + 1];
static double corepct[MAXCPU + 1];
static unsigned long long elapsed_all; /* jiffies over all CPUs since last sample */

static unsigned long mem_total, mem_avail, swap_total, swap_free; /* kB */
static double load1, load5, load15, uptime_s;
static int ntasks, nrunning;
static long pagesize_kb;

enum { SORT_CPU, SORT_MEM, SORT_PID, SORT_NAME };
static int sortmode = SORT_CPU;
static int show_kthreads = 0;

/* ---------- X ---------- */
enum { C_BG, C_FG, C_DIM, C_HDRBG, C_HDRFG, C_HDRSEL, C_GREEN, C_YELLOW, C_RED,
       C_BLUE, C_BARBG, C_RUN, NC };
static const char *colnames[NC] = {
    "#101418", "#d8dee9", "#7b8794", "#1f3b2c", "#cfd8dc", "#ffd54f",
    "#4caf50", "#ffc107", "#f44336", "#42a5f5", "#262c33", "#81c784" };

static Display *dpy;
static int scr;
static Window win;
static Pixmap buf;
static GC gc; /* graphics_exposures off: no NoExpose event per frame */
static XftDraw *xd;
static XftFont *font;
static XftColor col[NC];
static Visual *vis;
static Colormap cmap;
static int W, H;
static double fontsize = 7.5, dpi = 96.0;
static int cw = 8; /* advance of one digit (monospace cell) */
static int scroll;
static int list_y0, row_h, hdr_y, hdr_h;
static int ontop = 0, border = 0, show_help = 0;
static int gx = -1, gy = -1, gw = 0, gh = 0; /* saved geometry (pixels) */
static Atom a_delete, a_state, a_above, a_motif, a_moveresize;
static Cursor cursors[9];
static int cur_dir = -2;

/* ---------- sampling ---------- */
static void read_cpu(void)
{
    FILE *f = fopen("/proc/stat", "r");
    if (!f) return;
    char line[512];
    int maxidx = 0;
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "cpu", 3) != 0) break;
        char name[32];
        unsigned long long v[8] = {0};
        if (sscanf(line, "%31s %llu %llu %llu %llu %llu %llu %llu %llu", name,
                   &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) < 5)
            continue;
        int idx = name[3] ? atoi(name + 3) + 1 : 0;
        if (idx > MAXCPU) continue;
        unsigned long long tot = 0;
        for (int i = 0; i < 8; i++) tot += v[i];
        unsigned long long idle = v[3] + v[4];
        unsigned long long dt = tot - ptot[idx], di = idle - pidle[idx];
        corepct[idx] = (ptot[idx] && dt) ? 100.0 * (double)(dt - di) / (double)dt : 0.0;
        if (idx == 0) elapsed_all = ptot[0] ? dt : 0;
        ptot[idx] = tot;
        pidle[idx] = idle;
        if (idx > maxidx) maxidx = idx;
    }
    fclose(f);
    ncpu = maxidx;
    if (ncpu < 1) ncpu = 1;
}

static void read_mem(void)
{
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return;
    char k[64];
    unsigned long v;
    while (fscanf(f, "%63s %lu %*[^\n]", k, &v) == 2) {
        if (!strcmp(k, "MemTotal:")) mem_total = v;
        else if (!strcmp(k, "MemAvailable:")) mem_avail = v;
        else if (!strcmp(k, "SwapTotal:")) swap_total = v;
        else if (!strcmp(k, "SwapFree:")) swap_free = v;
    }
    fclose(f);
}

static void read_misc(void)
{
    FILE *f = fopen("/proc/loadavg", "r");
    if (f) {
        if (fscanf(f, "%lf %lf %lf %d/%d", &load1, &load5, &load15, &nrunning, &ntasks) != 5)
            load1 = load5 = load15 = 0;
        fclose(f);
    }
    f = fopen("/proc/uptime", "r");
    if (f) {
        if (fscanf(f, "%lf", &uptime_s) != 1) uptime_s = 0;
        fclose(f);
    }
}

static int cmp_int(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

static unsigned long long prev_lookup(int pid, int *found)
{
    int lo = 0, hi = nprev - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (prev_pid[mid] == pid) { *found = 1; return prev_ticks[mid]; }
        if (prev_pid[mid] < pid) lo = mid + 1; else hi = mid - 1;
    }
    *found = 0;
    return 0;
}

static void read_procs(void)
{
    DIR *d = opendir("/proc");
    if (!d) return;
    nprocs = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!isdigit((unsigned char)e->d_name[0])) continue;
        char path[300], line[1024];
        snprintf(path, sizeof path, "/proc/%s/stat", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        size_t n = fread(line, 1, sizeof line - 1, f);
        fclose(f);
        line[n] = 0;
        char *lp = strchr(line, '('), *rp = strrchr(line, ')');
        if (!lp || !rp || rp < lp) continue;

        if (nprocs == capprocs) {
            capprocs = capprocs ? capprocs * 2 : 512;
            procs = realloc(procs, sizeof(Proc) * capprocs);
        }
        Proc *p = &procs[nprocs];
        memset(p, 0, sizeof *p);
        p->pid = atoi(line);
        size_t nl = (size_t)(rp - lp - 1);
        if (nl >= sizeof p->name) nl = sizeof p->name - 1;
        memcpy(p->name, lp + 1, nl);
        p->name[nl] = 0;

        /* fields after ") ": 3=state 4=ppid ... 14=utime 15=stime ... 24=rss */
        char *s = rp + 2, *tok, *save = NULL;
        int field = 3, ppid = 0;
        unsigned long long ut = 0, st = 0, rss = 0;
        for (tok = strtok_r(s, " ", &save); tok; tok = strtok_r(NULL, " ", &save), field++) {
            if (field == 3) p->state = tok[0];
            else if (field == 4) ppid = atoi(tok);
            else if (field == 14) ut = strtoull(tok, NULL, 10);
            else if (field == 15) st = strtoull(tok, NULL, 10);
            else if (field == 24) { rss = strtoull(tok, NULL, 10); break; }
        }
        p->kthread = (p->pid == 2 || ppid == 2);
        p->ticks = ut + st;
        int found;
        unsigned long long pt = prev_lookup(p->pid, &found);
        if (found && elapsed_all && p->ticks >= pt)
            p->cpu = 100.0 * (double)(p->ticks - pt) * ncpu / (double)elapsed_all;
        p->mem = mem_total ? 100.0 * (double)(rss * pagesize_kb) / (double)mem_total : 0;
        nprocs++;
    }
    closedir(d);

    /* remember ticks for next round, sorted by pid */
    prev_pid = realloc(prev_pid, sizeof(int) * (nprocs ? nprocs : 1));
    prev_ticks = realloc(prev_ticks, sizeof(unsigned long long) * (nprocs ? nprocs : 1));
    int *order = malloc(sizeof(int) * (nprocs ? nprocs : 1) * 2);
    for (int i = 0; i < nprocs; i++) { order[2 * i] = procs[i].pid; order[2 * i + 1] = i; }
    qsort(order, nprocs, sizeof(int) * 2, cmp_int);
    for (int i = 0; i < nprocs; i++) {
        prev_pid[i] = order[2 * i];
        prev_ticks[i] = procs[order[2 * i + 1]].ticks;
    }
    nprev = nprocs;
    free(order);
}

static int cmp_proc(const void *a, const void *b)
{
    const Proc *x = a, *y = b;
    switch (sortmode) {
    case SORT_MEM:
        if (x->mem != y->mem) return x->mem < y->mem ? 1 : -1;
        break;
    case SORT_PID:
        return (x->pid > y->pid) - (x->pid < y->pid);
    case SORT_NAME: {
        int c = strcasecmp(x->name, y->name);
        if (c) return c;
        break;
    }
    default:
        if (x->cpu != y->cpu) return x->cpu < y->cpu ? 1 : -1;
        if (x->mem != y->mem) return x->mem < y->mem ? 1 : -1;
    }
    return (x->pid > y->pid) - (x->pid < y->pid);
}

static int nvisible; /* processes after kernel-thread filter */

static void sort_filter(void)
{
    if (!show_kthreads) {
        int j = 0;
        for (int i = 0; i < nprocs; i++)
            if (!procs[i].kthread) procs[j++] = procs[i];
        nvisible = j;
    } else {
        nvisible = nprocs;
    }
    qsort(procs, nvisible, sizeof(Proc), cmp_proc);
}

static void sample(void)
{
    read_cpu();
    read_mem();
    read_misc();
    read_procs();
    sort_filter();
}

/* ---------- drawing ---------- */
static int text_w(const char *s)
{
    XGlyphInfo gi;
    XftTextExtentsUtf8(dpy, font, (const FcChar8 *)s, (int)strlen(s), &gi);
    return gi.xOff;
}

static void text(int x, int y, int c, const char *s)
{
    XftDrawStringUtf8(xd, &col[c], font, x, y + font->ascent, (const FcChar8 *)s, (int)strlen(s));
}

static void rect(int x, int y, int w, int h, int c)
{
    if (w > 0 && h > 0) XftDrawRect(xd, &col[c], x, y, (unsigned)w, (unsigned)h);
}

static int level_color(double frac)
{
    return frac < 0.5 ? C_GREEN : frac < 0.8 ? C_YELLOW : C_RED;
}

static void fmt_kb(char *o, size_t n, unsigned long kb)
{
    double g = kb / 1048576.0;
    if (g >= 1.0) snprintf(o, n, "%.1fG", g);
    else snprintf(o, n, "%.0fM", kb / 1024.0);
}

static void bar_line(int y, int fh, int pad, const char *label, double frac,
                     int color, const char *val)
{
    text(pad, y, C_BLUE, label);
    int bx = pad + 4 * cw, bw = W - pad - bx;
    if (frac < 0) frac = 0;
    if (frac > 1) frac = 1;
    rect(bx, y + 1, bw, fh - 2, C_BARBG);
    rect(bx, y + 1, (int)(bw * frac + 0.5), fh - 2, color);
    int vw = text_w(val);
    text(bx + bw - vw - cw / 2, y, C_FG, val);
}

static void draw(void)
{
    int fh = font->ascent + font->descent;
    int pad = fh / 4 > 2 ? fh / 4 : 2;
    int y = pad;
    char s[256], a[32], b[32];

    rect(0, 0, W, H, C_BG);

    /* total CPU */
    double cpu = corepct[0] / 100.0;
    snprintf(s, sizeof s, "%.0f%%", corepct[0]);
    bar_line(y, fh, pad, "CPU", cpu, level_color(cpu), s);
    y += fh + pad / 2;

    /* per-core mini bars */
    int ch = fh * 3 / 2;
    int avail = W - 2 * pad, gap = ncpu > 32 ? 0 : 1;
    double bw = (double)(avail - (ncpu - 1) * gap) / ncpu;
    for (int i = 0; i < ncpu; i++) {
        int x = pad + (int)(i * (bw + gap));
        int w = (int)((i + 1) * (bw + gap)) - (int)(i * (bw + gap)) - gap;
        if (w < 1) w = 1;
        double f = corepct[i + 1] / 100.0;
        int hh = (int)(ch * f + 0.5);
        rect(x, y, w, ch, C_BARBG);
        rect(x, y + ch - hh, w, hh, level_color(f));
    }
    y += ch + pad;

    /* memory + swap */
    unsigned long used = mem_total - mem_avail;
    double mf = mem_total ? (double)used / mem_total : 0;
    fmt_kb(a, sizeof a, used);
    fmt_kb(b, sizeof b, mem_total);
    snprintf(s, sizeof s, "%s/%s", a, b);
    bar_line(y, fh, pad, "MEM", mf, level_color(mf), s);
    y += fh + pad / 2;

    unsigned long sused = swap_total - swap_free;
    double sf = swap_total ? (double)sused / swap_total : 0;
    fmt_kb(a, sizeof a, sused);
    fmt_kb(b, sizeof b, swap_total);
    snprintf(s, sizeof s, "%s/%s", a, b);
    bar_line(y, fh, pad, "SWP", sf, C_BLUE, s);
    y += fh + pad / 2;

    /* load / uptime / tasks */
    long up = (long)uptime_s;
    if (up >= 86400) snprintf(a, sizeof a, "%ldd%ldh", up / 86400, up % 86400 / 3600);
    else snprintf(a, sizeof a, "%ldh%02ldm", up / 3600, up % 3600 / 60);
    snprintf(s, sizeof s, "Ld %.2f %.2f %.2f  Up %s  %d proc", load1, load5, load15, a, nvisible);
    text(pad, y, C_DIM, s);
    y += fh + pad / 2;

    /* header */
    hdr_y = y;
    hdr_h = fh;
    rect(0, y, W, fh, C_HDRBG);
    static const char *titles[4] = {"PID", "CPU%", "MEM%", "NAME"};
    static const int cols[4] = {0, 8, 14, 20}, widths[4] = {7, 5, 5, 0};
    static const int modes[4] = {SORT_PID, SORT_CPU, SORT_MEM, SORT_NAME};
    for (int i = 0; i < 4; i++) {
        int tw = widths[i] ? widths[i] * cw - text_w(titles[i]) : 0;
        text(pad + cols[i] * cw + tw, y, modes[i] == sortmode ? C_HDRSEL : C_HDRFG, titles[i]);
    }
    y += fh;

    /* process rows */
    list_y0 = y;
    row_h = fh;
    int rows = (H - y) / fh;
    if (rows < 0) rows = 0;
    int maxscroll = nvisible - rows;
    if (maxscroll < 0) maxscroll = 0;
    if (scroll > maxscroll) scroll = maxscroll;
    if (scroll < 0) scroll = 0;
    for (int r = 0; r < rows && scroll + r < nvisible; r++) {
        Proc *p = &procs[scroll + r];
        int ccol = p->cpu >= 50 ? C_RED : p->cpu >= 10 ? C_YELLOW : p->cpu >= 0.5 ? C_FG : C_DIM;
        snprintf(s, sizeof s, "%7d", p->pid);
        text(pad, y, C_DIM, s);
        snprintf(s, sizeof s, p->cpu >= 99.95 ? "%5.0f" : "%5.1f", p->cpu); /* keep 5 chars */
        text(pad + 8 * cw, y, ccol, s);
        snprintf(s, sizeof s, "%5.1f", p->mem);
        text(pad + 14 * cw, y, p->mem >= 10 ? C_YELLOW : p->mem >= 1 ? C_FG : C_DIM, s);
        text(pad + 20 * cw, y, p->state == 'R' ? C_RUN : C_FG, p->name);
        y += fh;
    }

    if (show_help) {
        static const char *help[] = {
            "Ziehen        verschieben", "Rand/Ecke     Größe ändern",
            "a  Vordergrund", "b  Fensterrahmen", "c m p n  Sortieren",
            "k  Kernel-Threads", "+ -  Schriftgröße", "h  Hilfe schließen", "q  Beenden"};
        int n = (int)(sizeof help / sizeof *help);
        int hy = list_y0;
        rect(0, hy, W, H - hy, C_BG);
        for (int i = 0; i < n && hy + fh <= H; i++, hy += fh) {
            text(pad, hy, i < 2 ? C_DIM : C_FG, help[i]);
            const char *st = i == 2 ? (ontop ? "[an]" : "[aus]") : i == 3 ? (border ? "[an]" : "[aus]") : NULL;
            if (st) text(pad + 20 * cw, hy, C_HDRSEL, st);
        }
    } else if (ontop) {
        /* small pin marker in the top-left corner */
        rect(0, 0, pad, pad, C_HDRSEL);
    }
    if (!border) { /* 1px outline so the window edge stays visible */
        rect(0, 0, W, 1, C_BARBG); rect(0, H - 1, W, 1, C_BARBG);
        rect(0, 0, 1, H, C_BARBG); rect(W - 1, 0, 1, H, C_BARBG);
    }

    XCopyArea(dpy, buf, win, gc, 0, 0, (unsigned)W, (unsigned)H, 0, 0);
    XFlush(dpy);
}

/* ---------- settings ---------- */
static void conf_path(char *o, size_t n)
{
    const char *x = getenv("XDG_CONFIG_HOME");
    if (x && *x) snprintf(o, n, "%s/minimon.conf", x);
    else snprintf(o, n, "%s/.config/minimon.conf", getenv("HOME") ? getenv("HOME") : ".");
}

static void load_conf(void)
{
    char path[512], k[32], v[64];
    conf_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    while (fscanf(f, " %31[^=]=%63s", k, v) == 2) {
        if (!strcmp(k, "ontop")) ontop = atoi(v) != 0;
        else if (!strcmp(k, "border")) border = atoi(v) != 0;
        else if (!strcmp(k, "font")) fontsize = atof(v);
        else if (!strcmp(k, "sort")) sortmode = atoi(v) & 3;
        else if (!strcmp(k, "kthreads")) show_kthreads = atoi(v) != 0;
        else if (!strcmp(k, "geometry")) sscanf(v, "%dx%d%d%d", &gw, &gh, &gx, &gy);
    }
    fclose(f);
}

static void save_conf(void)
{
    char path[512];
    conf_path(path, sizeof path);
    FILE *f = fopen(path, "w");
    if (!f) return;
    int x = gx, y = gy;
    if (dpy && win) {
        Window child;
        XTranslateCoordinates(dpy, win, RootWindow(dpy, scr), 0, 0, &x, &y, &child);
    }
    fprintf(f, "ontop=%d\nborder=%d\nfont=%.1f\nsort=%d\nkthreads=%d\ngeometry=%dx%d%+d%+d\n",
            ontop, border, fontsize, sortmode, show_kthreads, W, H, x, y);
    fclose(f);
}

/* ---------- X setup ---------- */
static void open_font(void)
{
    char name[128];
    snprintf(name, sizeof name, "monospace:size=%.1f:antialias=true", fontsize);
    XftFont *f = XftFontOpenName(dpy, scr, name);
    if (!f) f = XftFontOpenName(dpy, scr, "fixed");
    if (!f) { fprintf(stderr, "minimon: no usable font\n"); exit(1); }
    if (font) XftFontClose(dpy, font);
    font = f;
    XGlyphInfo gi;
    XftTextExtentsUtf8(dpy, font, (const FcChar8 *)"0", 1, &gi);
    cw = gi.xOff > 0 ? gi.xOff : 8;
}

static void make_buffer(void)
{
    if (buf) XFreePixmap(dpy, buf);
    buf = XCreatePixmap(dpy, win, (unsigned)W, (unsigned)H, (unsigned)DefaultDepth(dpy, scr));
    if (xd) XftDrawChange(xd, buf);
    else xd = XftDrawCreate(dpy, buf, vis, cmap);
}

static void wm_state(int on, Atom what)
{
    XEvent ev = {0};
    ev.xclient.type = ClientMessage;
    ev.xclient.window = win;
    ev.xclient.message_type = a_state;
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = on ? 1 : 0; /* _NET_WM_STATE_ADD / REMOVE */
    ev.xclient.data.l[1] = (long)what;
    ev.xclient.data.l[3] = 1;
    XSendEvent(dpy, RootWindow(dpy, scr), False,
               SubstructureRedirectMask | SubstructureNotifyMask, &ev);
    XFlush(dpy);
}

static void set_ontop(int on) { wm_state(on, a_above); }

static void set_border(int on)
{
    /* _MOTIF_WM_HINTS: flags=MWM_HINTS_DECORATIONS, decorations=0 -> no frame/titlebar */
    long hints[5] = {2, 0, on ? 1 : 0, 0, 0};
    XChangeProperty(dpy, win, a_motif, a_motif, 32, PropModeReplace, (unsigned char *)hints, 5);
    XFlush(dpy);
}

/* which resize edge is under (x,y)? 0..7 = _NET_WM_MOVERESIZE directions, 8 = move */
static int hit_dir(int x, int y)
{
    int m = (font->ascent + font->descent) / 2;
    if (m < 6) m = 6;
    int l = x < m, r = x >= W - m, t = y < m, b = y >= H - m;
    if (t && l) return 0;
    if (t && r) return 2;
    if (b && r) return 4;
    if (b && l) return 6;
    if (t) return 1;
    if (r) return 3;
    if (b) return 5;
    if (l) return 7;
    return 8;
}

static void start_moveresize(XButtonEvent *e, int dir)
{
    XUngrabPointer(dpy, CurrentTime);
    XEvent ev = {0};
    ev.xclient.type = ClientMessage;
    ev.xclient.window = win;
    ev.xclient.message_type = a_moveresize;
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = e->x_root;
    ev.xclient.data.l[1] = e->y_root;
    ev.xclient.data.l[2] = dir;
    ev.xclient.data.l[3] = (long)e->button;
    ev.xclient.data.l[4] = 1;
    XSendEvent(dpy, RootWindow(dpy, scr), False,
               SubstructureRedirectMask | SubstructureNotifyMask, &ev);
    XFlush(dpy);
}

static void update_cursor(int x, int y)
{
    int d = border ? 8 : hit_dir(x, y);
    if (d == cur_dir) return;
    cur_dir = d;
    XDefineCursor(dpy, win, d == 8 ? None : cursors[d]);
}

static void setup(void)
{
    dpy = XOpenDisplay(NULL);
    if (!dpy) { fprintf(stderr, "minimon: cannot open display (needs X11 or XWayland)\n"); exit(1); }
    scr = DefaultScreen(dpy);
    vis = DefaultVisual(dpy, scr);
    cmap = DefaultColormap(dpy, scr);

    const char *d = XGetDefault(dpy, "Xft", "dpi");
    if (d && atof(d) > 0) dpi = atof(d);
    double scale = dpi / 96.0;
    W = gw > 0 ? gw : (int)(320 * scale);
    H = gh > 0 ? gh : (int)(240 * scale);
    int x = gx >= 0 ? gx : 0, y = gy >= 0 ? gy : 0;

    for (int i = 0; i < NC; i++)
        XftColorAllocName(dpy, vis, cmap, colnames[i], &col[i]);
    open_font();

    static const unsigned shapes[8] = {XC_top_left_corner, XC_top_side, XC_top_right_corner,
        XC_right_side, XC_bottom_right_corner, XC_bottom_side, XC_bottom_left_corner, XC_left_side};
    for (int i = 0; i < 8; i++) cursors[i] = XCreateFontCursor(dpy, shapes[i]);
    cursors[8] = None;

    XSetWindowAttributes wa;
    wa.background_pixel = col[C_BG].pixel;
    wa.event_mask = ExposureMask | KeyPressMask | ButtonPressMask | StructureNotifyMask |
                    PointerMotionMask;
    win = XCreateWindow(dpy, RootWindow(dpy, scr), x, y, (unsigned)W, (unsigned)H, 0,
                        CopyFromParent, InputOutput, CopyFromParent, CWBackPixel | CWEventMask, &wa);

    XSizeHints *sh = XAllocSizeHints();
    sh->flags = PMinSize | PSize | PWinGravity;
    if (gx >= 0 && gy >= 0) sh->flags |= USPosition;
    sh->min_width = (int)(160 * scale);
    sh->min_height = (int)(100 * scale);
    sh->width = W;
    sh->height = H;
    sh->x = x;
    sh->y = y;
    sh->win_gravity = StaticGravity; /* saved position = client position, no drift */
    XClassHint ch = {"minimon", "MiniMon"};
    XTextProperty tp;
    char *title = "MiniMon";
    XStringListToTextProperty(&title, 1, &tp);
    XSetWMProperties(dpy, win, &tp, &tp, NULL, 0, sh, NULL, &ch);
    XFree(tp.value);
    XFree(sh);
    Atom utf8 = XInternAtom(dpy, "UTF8_STRING", False);
    XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_NAME", False), utf8, 8, PropModeReplace,
                    (unsigned char *)title, (int)strlen(title));
    long pid = getpid();
    XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_PID", False), XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)&pid, 1);

    a_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    a_state = XInternAtom(dpy, "_NET_WM_STATE", False);
    a_above = XInternAtom(dpy, "_NET_WM_STATE_ABOVE", False);
    a_motif = XInternAtom(dpy, "_MOTIF_WM_HINTS", False);
    a_moveresize = XInternAtom(dpy, "_NET_WM_MOVERESIZE", False);
    XSetWMProtocols(dpy, win, &a_delete, 1);

    set_border(border);
    if (ontop) /* initial state: set the property before mapping */
        XChangeProperty(dpy, win, a_state, XA_ATOM, 32, PropModeReplace,
                        (unsigned char *)&a_above, 1);

    XGCValues gv;
    gv.graphics_exposures = False;
    gc = XCreateGC(dpy, win, GCGraphicsExposures, &gv);

    make_buffer();
    XMapWindow(dpy, win);
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static void set_sort(int m)
{
    sortmode = m;
    scroll = 0;
    qsort(procs, nvisible, sizeof(Proc), cmp_proc);
}

int main(int argc, char **argv)
{
    load_conf();
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            puts("MiniMon " MINIMON_VERSION " - tiny real-time process monitor\n"
                 "Keys:  c/m/p/n sort  k kernel threads  +/- font  a on-top  b border\n"
                 "       h help  q quit;  drag = move, drag edge = resize\n"
                 "Options (override saved settings):\n"
                 "  -t, --on-top      always on top        -T, --no-on-top\n"
                 "  -b, --border      show window border   -B, --no-border\n"
                 "  -f <size>         font size in points (default 7.5)\n"
                 "  -v, --version     show version\n"
                 "Settings are saved to ~/.config/minimon.conf");
            return 0;
        }
        if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--version")) {
            puts("MiniMon " MINIMON_VERSION);
            return 0;
        }
        if (!strcmp(argv[i], "-f") && i + 1 < argc) fontsize = atof(argv[++i]);
        else if (!strcmp(argv[i], "-t") || !strcmp(argv[i], "--on-top")) ontop = 1;
        else if (!strcmp(argv[i], "-T") || !strcmp(argv[i], "--no-on-top")) ontop = 0;
        else if (!strcmp(argv[i], "-b") || !strcmp(argv[i], "--border")) border = 1;
        else if (!strcmp(argv[i], "-B") || !strcmp(argv[i], "--no-border")) border = 0;
    }
    if (fontsize < 4 || fontsize > 48) fontsize = 7.5;
    pagesize_kb = sysconf(_SC_PAGESIZE) / 1024;

    sample(); /* prime counters */
    setup();
    usleep(250000);
    sample();

    int running = 1, dirty = 1;
    double next = now_ms() + INTERVAL_MS;
    int fd = ConnectionNumber(dpy);

    while (running) {
        while (XPending(dpy)) {
            XEvent ev;
            XNextEvent(dpy, &ev);
            switch (ev.type) {
            case Expose:
                if (ev.xexpose.count == 0) dirty = 1;
                break;
            case ConfigureNotify:
                if (ev.xconfigure.width != W || ev.xconfigure.height != H) {
                    W = ev.xconfigure.width;
                    H = ev.xconfigure.height;
                    make_buffer();
                    dirty = 1;
                }
                break;
            case MotionNotify:
                while (XCheckTypedWindowEvent(dpy, win, MotionNotify, &ev)) {}
                update_cursor(ev.xmotion.x, ev.xmotion.y);
                break;
            case ClientMessage:
                if ((Atom)ev.xclient.data.l[0] == a_delete) running = 0;
                break;
            case ButtonPress: {
                unsigned b = ev.xbutton.button;
                int ctrl = ev.xbutton.state & ControlMask;
                if (b == Button4 || b == Button5) {
                    if (ctrl) {
                        fontsize += (b == Button4) ? 0.5 : -0.5;
                        if (fontsize < 4) fontsize = 4;
                        open_font();
                    } else {
                        scroll += (b == Button4) ? -3 : 3;
                    }
                    dirty = 1;
                } else if (b == Button3) {
                    show_help = !show_help;
                    dirty = 1;
                } else if (b == Button1) {
                    int dir = border ? 8 : hit_dir(ev.xbutton.x, ev.xbutton.y);
                    if (dir == 8 && ev.xbutton.y >= hdr_y && ev.xbutton.y < hdr_y + hdr_h) {
                        int fh = font->ascent + font->descent, pad = fh / 4 > 2 ? fh / 4 : 2;
                        int c = (ev.xbutton.x - pad) / cw;
                        set_sort(c < 8 ? SORT_PID : c < 14 ? SORT_CPU : c < 20 ? SORT_MEM : SORT_NAME);
                        save_conf();
                        dirty = 1;
                    } else if (dir != 8 || !border) {
                        start_moveresize(&ev.xbutton, dir);
                    }
                }
                break;
            }
            case KeyPress: {
                KeySym ks = XLookupKeysym(&ev.xkey, 0);
                int page = row_h ? (H - list_y0) / row_h : 10;
                switch (ks) {
                case XK_q: case XK_Escape: running = 0; break;
                case XK_c: set_sort(SORT_CPU); save_conf(); break;
                case XK_m: set_sort(SORT_MEM); save_conf(); break;
                case XK_p: set_sort(SORT_PID); save_conf(); break;
                case XK_n: set_sort(SORT_NAME); save_conf(); break;
                case XK_k: show_kthreads = !show_kthreads; scroll = 0; sample(); save_conf(); break;
                case XK_a: ontop = !ontop; set_ontop(ontop); save_conf(); break;
                case XK_b: border = !border; set_border(border); cur_dir = -2; save_conf(); break;
                case XK_h: case XK_question: case XK_F1: show_help = !show_help; break;
                case XK_plus: case XK_equal: case XK_KP_Add:
                    fontsize += 0.5; open_font(); save_conf(); break;
                case XK_minus: case XK_KP_Subtract:
                    if (fontsize > 4) fontsize -= 0.5;
                    open_font(); save_conf(); break;
                case XK_Up: scroll--; break;
                case XK_Down: scroll++; break;
                case XK_Prior: scroll -= page; break;
                case XK_Next: scroll += page; break;
                case XK_Home: scroll = 0; break;
                case XK_End: scroll = nvisible; break;
                }
                dirty = 1;
                break;
            }
            }
        }
        if (!running) break;

        double t = now_ms();
        if (t >= next) {
            sample();
            dirty = 1;
            next += INTERVAL_MS;
            if (next < t) next = t + INTERVAL_MS;
        }
        if (dirty) { draw(); dirty = 0; }

        double wait = next - now_ms();
        if (wait < 0) wait = 0;
        struct timeval tv = {(time_t)(wait / 1000), (suseconds_t)((long)wait % 1000 * 1000)};
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        select(fd + 1, &fds, NULL, NULL, &tv);
    }

    save_conf();
    XftDrawDestroy(xd);
    XftFontClose(dpy, font);
    XFreePixmap(dpy, buf);
    XFreeGC(dpy, gc);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 0;
}
