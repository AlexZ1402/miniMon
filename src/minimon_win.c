/*
 * MiniMon 0.7b for Windows - a tiny real-time process & load monitor (htop-like).
 * Copyright (c) 2026 AlexZ1402 - MIT License, see LICENSE.
 *
 * Same look and controls as the Linux version, built on plain Win32/GDI.
 * Single static .exe, no runtime needed. Build (from Linux):
 *   x86_64-w64-mingw32-gcc -O2 -municode ... see Makefile target "windows".
 *
 * Keys:  c/m/p/n sort   k system processes   +/- font   a on-top   b border
 *        h/? /F1/right click help   arrows/PgUp/PgDn/Home/End/wheel scroll   q/Esc quit
 * Mouse: drag to move, drag edges/corners to resize, click a column header to sort.
 * Settings persist in %APPDATA%\minimon.conf
 */
#define WIN32_LEAN_AND_MEAN
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <windowsx.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define MINIMON_VERSION "0.7b"
#define WIDE2(x) L##x
#define WIDE(x) WIDE2(x)
#define MINIMON_VERSION_W WIDE(MINIMON_VERSION)
#define MAXCPU 256
#define TIMER_ID 1
#define INTERVAL_MS 1000

/* ---------- data ---------- */
typedef struct {
    DWORD pid;
    char name[64];       /* UTF-8 */
    double cpu, mem;
    ULONGLONG ticks;     /* kernel+user time, 100 ns */
    int sys;
} Proc;

static Proc *procs;
static int nprocs, capprocs, nvisible;
static DWORD *prev_pid;
static ULONGLONG *prev_ticks;
static int nprev;
static ULONGLONG prev_wall;

static int ncpu;
static double corepct[MAXCPU + 1];
static ULONGLONG ptot[MAXCPU + 1], pidle[MAXCPU + 1];

static ULONGLONG mem_total, mem_avail, swap_total, swap_used;
static DWORD nthreads, nhandles;
static ULONGLONG uptime_ms;

enum { SORT_CPU, SORT_MEM, SORT_PID, SORT_NAME };
static int sortmode = SORT_CPU;
static int show_sys = 0;

/* NtQuerySystemInformation(SystemProcessorPerformanceInformation) */
typedef struct {
    LARGE_INTEGER IdleTime, KernelTime, UserTime, DpcTime, InterruptTime;
    ULONG InterruptCount;
} SPPI;
typedef LONG(WINAPI *NtQSI_t)(ULONG, PVOID, ULONG, PULONG);
static NtQSI_t pNtQSI;

static ULONGLONG ft64(FILETIME f) { return ((ULONGLONG)f.dwHighDateTime << 32) | f.dwLowDateTime; }

static void read_cpu(void)
{
    FILETIME fi, fk, fu;
    if (GetSystemTimes(&fi, &fk, &fu)) {
        ULONGLONG idle = ft64(fi), tot = ft64(fk) + ft64(fu); /* kernel includes idle */
        ULONGLONG dt = tot - ptot[0], di = idle - pidle[0];
        corepct[0] = (ptot[0] && dt) ? 100.0 * (double)(dt - di) / (double)dt : 0;
        ptot[0] = tot;
        pidle[0] = idle;
    }
    if (pNtQSI) {
        static SPPI buf[MAXCPU];
        ULONG ret = 0;
        if (pNtQSI(8, buf, sizeof(SPPI) * (ULONG)ncpu, &ret) == 0) {
            int n = (int)(ret / sizeof(SPPI));
            for (int i = 0; i < n && i < MAXCPU; i++) {
                ULONGLONG idle = (ULONGLONG)buf[i].IdleTime.QuadPart;
                ULONGLONG tot = (ULONGLONG)buf[i].KernelTime.QuadPart + (ULONGLONG)buf[i].UserTime.QuadPart;
                ULONGLONG dt = tot - ptot[i + 1], di = idle - pidle[i + 1];
                corepct[i + 1] = (ptot[i + 1] && dt) ? 100.0 * (double)(dt - di) / (double)dt : 0;
                ptot[i + 1] = tot;
                pidle[i + 1] = idle;
            }
        }
    }
}

static void read_mem(void)
{
    MEMORYSTATUSEX ms = {sizeof ms};
    if (GlobalMemoryStatusEx(&ms)) {
        mem_total = ms.ullTotalPhys;
        mem_avail = ms.ullAvailPhys;
        /* page file only: commit limit/usage minus physical RAM */
        ULONGLONG commit_used = ms.ullTotalPageFile - ms.ullAvailPageFile;
        ULONGLONG ram_used = ms.ullTotalPhys - ms.ullAvailPhys;
        swap_total = ms.ullTotalPageFile > ms.ullTotalPhys ? ms.ullTotalPageFile - ms.ullTotalPhys : 0;
        swap_used = commit_used > ram_used ? commit_used - ram_used : 0;
        if (swap_used > swap_total) swap_used = swap_total;
    }
    PERFORMANCE_INFORMATION pi = {sizeof pi};
    if (GetPerformanceInfo(&pi, sizeof pi)) {
        nthreads = pi.ThreadCount;
        nhandles = pi.HandleCount;
    }
    uptime_ms = GetTickCount64();
}

static ULONGLONG prev_lookup(DWORD pid, int *found)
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

static int cmp_pair(const void *a, const void *b)
{
    DWORD x = ((const DWORD *)a)[0], y = ((const DWORD *)b)[0];
    return (x > y) - (x < y);
}

static int is_sys(DWORD pid, const char *name)
{
    return pid == 4 || !strcmp(name, "Registry") || !strcmp(name, "Memory Compression") ||
           !strcmp(name, "Secure System");
}

static void read_procs(void)
{
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    ULONGLONG wall = ft64(now), dwall = prev_wall ? wall - prev_wall : 0;
    prev_wall = wall;

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe = {sizeof pe};
    nprocs = 0;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (pe.th32ProcessID == 0) continue; /* System Idle Process */
        if (nprocs == capprocs) {
            capprocs = capprocs ? capprocs * 2 : 512;
            procs = realloc(procs, sizeof(Proc) * capprocs);
        }
        Proc *p = &procs[nprocs];
        memset(p, 0, sizeof *p);
        p->pid = pe.th32ProcessID;
        WideCharToMultiByte(CP_UTF8, 0, pe.szExeFile, -1, p->name, sizeof p->name, NULL, NULL);
        size_t nl = strlen(p->name);
        if (nl > 4 && !_stricmp(p->name + nl - 4, ".exe")) p->name[nl - 4] = 0;
        p->sys = is_sys(p->pid, p->name);

        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p->pid);
        if (h) {
            FILETIME c, e, k, u;
            if (GetProcessTimes(h, &c, &e, &k, &u)) p->ticks = ft64(k) + ft64(u);
            PROCESS_MEMORY_COUNTERS pmc = {sizeof pmc};
            if (GetProcessMemoryInfo(h, &pmc, sizeof pmc) && mem_total)
                p->mem = 100.0 * (double)pmc.WorkingSetSize / (double)mem_total;
            CloseHandle(h);
        }
        int found;
        ULONGLONG pt = prev_lookup(p->pid, &found);
        if (found && dwall && p->ticks >= pt)
            p->cpu = 100.0 * (double)(p->ticks - pt) / (double)dwall; /* 100% = one full core */
        nprocs++;
    }
    CloseHandle(snap);

    prev_pid = realloc(prev_pid, sizeof(DWORD) * (nprocs ? nprocs : 1));
    prev_ticks = realloc(prev_ticks, sizeof(ULONGLONG) * (nprocs ? nprocs : 1));
    DWORD *order = malloc(sizeof(DWORD) * 2 * (nprocs ? nprocs : 1));
    for (int i = 0; i < nprocs; i++) { order[2 * i] = procs[i].pid; order[2 * i + 1] = (DWORD)i; }
    qsort(order, nprocs, sizeof(DWORD) * 2, cmp_pair);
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
        int c = _stricmp(x->name, y->name);
        if (c) return c;
        break;
    }
    default:
        if (x->cpu != y->cpu) return x->cpu < y->cpu ? 1 : -1;
        if (x->mem != y->mem) return x->mem < y->mem ? 1 : -1;
    }
    return (x->pid > y->pid) - (x->pid < y->pid);
}

static void sort_filter(void)
{
    if (!show_sys) {
        int j = 0;
        for (int i = 0; i < nprocs; i++)
            if (!procs[i].sys) procs[j++] = procs[i];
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
    read_procs();
    sort_filter();
}

/* ---------- window / drawing ---------- */
enum { C_BG, C_FG, C_DIM, C_HDRBG, C_HDRFG, C_HDRSEL, C_GREEN, C_YELLOW, C_RED,
       C_BLUE, C_BARBG, NC };
static const COLORREF colors[NC] = {
    RGB(0x10, 0x14, 0x18), RGB(0xd8, 0xde, 0xe9), RGB(0x7b, 0x87, 0x94), RGB(0x1f, 0x3b, 0x2c),
    RGB(0xcf, 0xd8, 0xdc), RGB(0xff, 0xd5, 0x4f), RGB(0x4c, 0xaf, 0x50), RGB(0xff, 0xc1, 0x07),
    RGB(0xf4, 0x43, 0x36), RGB(0x42, 0xa5, 0xf5), RGB(0x26, 0x2c, 0x33) };
static HBRUSH brushes[NC];

static HWND hwnd;
static HFONT font;
static HDC mdc;          /* back buffer */
static HBITMAP mbmp;
static int W, H, bw_, bh_;
static int fh = 12, cw = 7, ascent = 10;
static double fontsize = 7.5;
static UINT dpi = 96;
static int scroll, list_y0, row_h = 12, hdr_y, hdr_h;
static int ontop = 0, border = 0, show_help = 0;
static int gx = -1, gy = -1, gw = 0, gh = 0;

static void text(int x, int y, int c, const char *s)
{
    wchar_t w[256];
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, w, 256);
    if (n <= 1) return;
    SetTextColor(mdc, colors[c]);
    TextOutW(mdc, x, y, w, n - 1);
}

static int text_w(const char *s)
{
    wchar_t w[256];
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, w, 256);
    SIZE sz = {0};
    if (n > 1) GetTextExtentPoint32W(mdc, w, n - 1, &sz);
    return sz.cx;
}

static void rect(int x, int y, int w, int h, int c)
{
    if (w <= 0 || h <= 0) return;
    RECT r = {x, y, x + w, y + h};
    FillRect(mdc, &r, brushes[c]);
}

static int level_color(double f) { return f < 0.5 ? C_GREEN : f < 0.8 ? C_YELLOW : C_RED; }

static void fmt_bytes(char *o, size_t n, ULONGLONG b)
{
    double g = b / 1073741824.0;
    if (g >= 1.0) snprintf(o, n, "%.1fG", g);
    else snprintf(o, n, "%.0fM", b / 1048576.0);
}

static void bar_line(int y, int pad, const char *label, double frac, int color, const char *val)
{
    text(pad, y, C_BLUE, label);
    int bx = pad + 4 * cw, bw = W - pad - bx;
    if (frac < 0) frac = 0;
    if (frac > 1) frac = 1;
    rect(bx, y + 1, bw, fh - 2, C_BARBG);
    rect(bx, y + 1, (int)(bw * frac + 0.5), fh - 2, color);
    text(bx + bw - text_w(val) - cw / 2, y, C_FG, val);
}

static void open_font(void)
{
    if (font) DeleteObject(font);
    int px = -MulDiv((int)(fontsize * 10 + 0.5), (int)dpi, 720);
    font = CreateFontW(px, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
}

static void ensure_buffer(HDC wdc)
{
    if (!mdc) mdc = CreateCompatibleDC(wdc);
    if (!mbmp || bw_ != W || bh_ != H) {
        if (mbmp) DeleteObject(mbmp);
        mbmp = CreateCompatibleBitmap(wdc, W > 0 ? W : 1, H > 0 ? H : 1);
        SelectObject(mdc, mbmp);
        bw_ = W;
        bh_ = H;
    }
    SelectObject(mdc, font);
    SetBkMode(mdc, TRANSPARENT);
    TEXTMETRICW tm;
    GetTextMetricsW(mdc, &tm);
    fh = tm.tmHeight;
    ascent = tm.tmAscent;
    SIZE sz;
    GetTextExtentPoint32W(mdc, L"0", 1, &sz);
    cw = sz.cx > 0 ? sz.cx : 7;
}

static void draw(HDC wdc)
{
    ensure_buffer(wdc);
    int pad = fh / 4 > 2 ? fh / 4 : 2;
    int y = pad;
    char s[256], a[32], b[32];

    rect(0, 0, W, H, C_BG);

    double cpu = corepct[0] / 100.0;
    snprintf(s, sizeof s, "%.0f%%", corepct[0]);
    bar_line(y, pad, "CPU", cpu, level_color(cpu), s);
    y += fh + pad / 2;

    int ch = fh * 3 / 2, avail = W - 2 * pad, gap = ncpu > 32 ? 0 : 1;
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

    ULONGLONG used = mem_total - mem_avail;
    double mf = mem_total ? (double)used / mem_total : 0;
    fmt_bytes(a, sizeof a, used);
    fmt_bytes(b, sizeof b, mem_total);
    snprintf(s, sizeof s, "%s/%s", a, b);
    bar_line(y, pad, "MEM", mf, level_color(mf), s);
    y += fh + pad / 2;

    double sf = swap_total ? (double)swap_used / swap_total : 0;
    fmt_bytes(a, sizeof a, swap_used);
    fmt_bytes(b, sizeof b, swap_total);
    snprintf(s, sizeof s, "%s/%s", a, b);
    bar_line(y, pad, "SWP", sf, C_BLUE, s);
    y += fh + pad / 2;

    ULONGLONG up = uptime_ms / 1000;
    if (up >= 86400) snprintf(a, sizeof a, "%llud%lluh", up / 86400, up % 86400 / 3600);
    else snprintf(a, sizeof a, "%lluh%02llum", up / 3600, up % 3600 / 60);
    snprintf(s, sizeof s, "Up %s  %d proc  %lu thr", a, nvisible, (unsigned long)nthreads);
    text(pad, y, C_DIM, s);
    y += fh + pad / 2;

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

    list_y0 = y;
    row_h = fh;
    int rows = (H - y) / fh;
    if (rows < 0) rows = 0;
    int maxscroll = nvisible - rows;
    if (maxscroll < 0) maxscroll = 0;
    if (scroll > maxscroll) scroll = maxscroll;
    if (scroll < 0) scroll = 0;
    if (!show_help) {
        for (int r = 0; r < rows && scroll + r < nvisible; r++) {
            Proc *p = &procs[scroll + r];
            int ccol = p->cpu >= 50 ? C_RED : p->cpu >= 10 ? C_YELLOW : p->cpu >= 0.5 ? C_FG : C_DIM;
            snprintf(s, sizeof s, "%7lu", (unsigned long)p->pid);
            text(pad, y, C_DIM, s);
            snprintf(s, sizeof s, p->cpu >= 99.95 ? "%5.0f" : "%5.1f", p->cpu);
            text(pad + 8 * cw, y, ccol, s);
            snprintf(s, sizeof s, "%5.1f", p->mem);
            text(pad + 14 * cw, y, p->mem >= 10 ? C_YELLOW : p->mem >= 1 ? C_FG : C_DIM, s);
            text(pad + 20 * cw, y, C_FG, p->name);
            y += fh;
        }
        if (ontop) rect(0, 0, pad, pad, C_HDRSEL);
    } else {
        static const char *help[] = {
            "Ziehen        verschieben", "Rand/Ecke     Größe ändern",
            "a  Vordergrund", "b  Fensterrahmen", "c m p n  Sortieren",
            "k  Systemprozesse", "+ -  Schriftgröße", "h  Hilfe schließen", "q  Beenden"};
        int n = (int)(sizeof help / sizeof *help);
        for (int i = 0; i < n && y + fh <= H; i++, y += fh) {
            text(pad, y, i < 2 ? C_DIM : C_FG, help[i]);
            const char *st = i == 2 ? (ontop ? "[an]" : "[aus]") : i == 3 ? (border ? "[an]" : "[aus]") : NULL;
            if (st) text(pad + 20 * cw, y, C_HDRSEL, st);
        }
    }
    if (!border) {
        rect(0, 0, W, 1, C_BARBG); rect(0, H - 1, W, 1, C_BARBG);
        rect(0, 0, 1, H, C_BARBG); rect(W - 1, 0, 1, H, C_BARBG);
    }
    BitBlt(wdc, 0, 0, W, H, mdc, 0, 0, SRCCOPY);
}

/* ---------- settings ---------- */
static void conf_path(wchar_t *o, size_t n)
{
    const wchar_t *ad = _wgetenv(L"APPDATA");
    _snwprintf(o, n, L"%ls\\minimon.conf", ad ? ad : L".");
    o[n - 1] = 0;
}

static void load_conf(void)
{
    wchar_t path[MAX_PATH + 32];
    conf_path(path, sizeof path / sizeof *path);
    FILE *f = _wfopen(path, L"r");
    if (!f) return;
    char k[32], v[64];
    while (fscanf(f, " %31[^=]=%63s", k, v) == 2) {
        if (!strcmp(k, "ontop")) ontop = atoi(v) != 0;
        else if (!strcmp(k, "border")) border = atoi(v) != 0;
        else if (!strcmp(k, "font")) fontsize = atof(v);
        else if (!strcmp(k, "sort")) sortmode = atoi(v) & 3;
        else if (!strcmp(k, "kthreads")) show_sys = atoi(v) != 0;
        else if (!strcmp(k, "geometry")) sscanf(v, "%dx%d%d%d", &gw, &gh, &gx, &gy);
    }
    fclose(f);
}

static void save_conf(void)
{
    wchar_t path[MAX_PATH + 32];
    conf_path(path, sizeof path / sizeof *path);
    FILE *f = _wfopen(path, L"w");
    if (!f) return;
    RECT r = {0};
    if (hwnd) GetWindowRect(hwnd, &r);
    fprintf(f, "ontop=%d\nborder=%d\nfont=%.1f\nsort=%d\nkthreads=%d\ngeometry=%ldx%ld%+ld%+ld\n",
            ontop, border, fontsize, sortmode, show_sys,
            r.right - r.left, r.bottom - r.top, r.left, r.top);
    fclose(f);
}

/* ---------- window behaviour ---------- */
static void apply_ontop(void)
{
    SetWindowPos(hwnd, ontop ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

static void apply_border(void)
{
    LONG_PTR st = GetWindowLongPtrW(hwnd, GWL_STYLE);
    st &= ~(WS_OVERLAPPEDWINDOW | WS_POPUP);
    st |= border ? WS_OVERLAPPEDWINDOW : (WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX);
    SetWindowLongPtrW(hwnd, GWL_STYLE, st);
    SetWindowPos(hwnd, NULL, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED | SWP_NOACTIVATE);
    InvalidateRect(hwnd, NULL, FALSE);
}

static void set_sort(int m)
{
    sortmode = m;
    scroll = 0;
    qsort(procs, nvisible, sizeof(Proc), cmp_proc);
    save_conf();
}

static void change_font(double d)
{
    fontsize += d;
    if (fontsize < 4) fontsize = 4;
    if (fontsize > 48) fontsize = 48;
    open_font();
    save_conf();
}

static UINT get_dpi(HWND w)
{
    typedef UINT(WINAPI * GetDpiForWindow_t)(HWND);
    static GetDpiForWindow_t f;
    static int tried;
    if (!tried) {
        tried = 1;
        f = (GetDpiForWindow_t)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    }
    if (f && w) return f(w);
    HDC dc = GetDC(NULL);
    UINT d = (UINT)GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(NULL, dc);
    return d ? d : 96;
}

static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_NCCALCSIZE:
        if (!border && wp) return 0; /* client area = whole window: no frame */
        break;
    case WM_NCHITTEST: {
        if (border) break;
        POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(h, &pt);
        int m = fh / 2 > 6 ? fh / 2 : 6;
        int l = pt.x < m, r = pt.x >= W - m, t = pt.y < m, b = pt.y >= H - m;
        if (t && l) return HTTOPLEFT;
        if (t && r) return HTTOPRIGHT;
        if (b && l) return HTBOTTOMLEFT;
        if (b && r) return HTBOTTOMRIGHT;
        if (t) return HTTOP;
        if (b) return HTBOTTOM;
        if (l) return HTLEFT;
        if (r) return HTRIGHT;
        if (pt.y >= hdr_y && pt.y < hdr_y + hdr_h) return HTCLIENT; /* header: sort clicks */
        return HTCAPTION;                                           /* everywhere else: drag */
    }
    case WM_NCRBUTTONUP: /* right click on the drag area */
        if (wp == HTCAPTION) { show_help = !show_help; InvalidateRect(h, NULL, FALSE); return 0; }
        break;
    case WM_RBUTTONUP:
        show_help = !show_help;
        InvalidateRect(h, NULL, FALSE);
        return 0;
    case WM_LBUTTONDOWN: {
        int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        if (y >= hdr_y && y < hdr_y + hdr_h) {
            int pad = fh / 4 > 2 ? fh / 4 : 2;
            int c = (x - pad) / cw;
            set_sort(c < 8 ? SORT_PID : c < 14 ? SORT_CPU : c < 20 ? SORT_MEM : SORT_NAME);
            InvalidateRect(h, NULL, FALSE);
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        int d = GET_WHEEL_DELTA_WPARAM(wp);
        if (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) change_font(d > 0 ? 0.5 : -0.5);
        else scroll += d > 0 ? -3 : 3;
        InvalidateRect(h, NULL, FALSE);
        return 0;
    }
    case WM_CHAR:
        switch (wp) {
        case 'q': case 'Q': DestroyWindow(h); return 0;
        case 'c': set_sort(SORT_CPU); break;
        case 'm': set_sort(SORT_MEM); break;
        case 'p': set_sort(SORT_PID); break;
        case 'n': set_sort(SORT_NAME); break;
        case 'k': show_sys = !show_sys; scroll = 0; sample(); save_conf(); break;
        case 'a': ontop = !ontop; apply_ontop(); save_conf(); break;
        case 'b': border = !border; apply_border(); save_conf(); break;
        case 'h': case '?': show_help = !show_help; break;
        case '+': case '=': change_font(0.5); break;
        case '-': change_font(-0.5); break;
        default: return 0;
        }
        InvalidateRect(h, NULL, FALSE);
        return 0;
    case WM_KEYDOWN: {
        int page = row_h ? (H - list_y0) / row_h : 10;
        switch (wp) {
        case VK_ESCAPE: DestroyWindow(h); return 0;
        case VK_F1: show_help = !show_help; break;
        case VK_UP: scroll--; break;
        case VK_DOWN: scroll++; break;
        case VK_PRIOR: scroll -= page; break;
        case VK_NEXT: scroll += page; break;
        case VK_HOME: scroll = 0; break;
        case VK_END: scroll = nvisible; break;
        case VK_ADD: change_font(0.5); break;
        case VK_SUBTRACT: change_font(-0.5); break;
        default: return 0;
        }
        InvalidateRect(h, NULL, FALSE);
        return 0;
    }
    case WM_TIMER:
        sample();
        InvalidateRect(h, NULL, FALSE);
        return 0;
    case WM_SIZE:
        W = LOWORD(lp);
        H = HIWORD(lp);
        InvalidateRect(h, NULL, FALSE);
        return 0;
    case WM_GETMINMAXINFO: {
        MINMAXINFO *mm = (MINMAXINFO *)lp;
        mm->ptMinTrackSize.x = MulDiv(160, (int)dpi, 96);
        mm->ptMinTrackSize.y = MulDiv(100, (int)dpi, 96);
        return 0;
    }
    case WM_DPICHANGED: {
        dpi = HIWORD(wp);
        open_font();
        RECT *r = (RECT *)lp;
        SetWindowPos(h, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        draw(dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_DESTROY:
        save_conf();
        KillTimer(h, TIMER_ID);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void enable_dpi_awareness(void)
{
    typedef BOOL(WINAPI * SetCtx_t)(HANDLE);
    HMODULE u = GetModuleHandleW(L"user32.dll");
    SetCtx_t f = (SetCtx_t)(void *)GetProcAddress(u, "SetProcessDpiAwarenessContext");
    if (f && f((HANDLE)-4)) return; /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */
    SetProcessDPIAware();
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdline, int show)
{
    (void)prev; (void)cmdline;
    load_conf();

    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; argv && i < argc; i++) {
        const wchar_t *a = argv[i];
        if (!wcscmp(a, L"-h") || !wcscmp(a, L"--help") || !wcscmp(a, L"/?")) {
            MessageBoxW(NULL,
                L"MiniMon " MINIMON_VERSION_W L" - winziger Echtzeit-Systemmonitor\n\n"
                L"Tasten: c/m/p/n sortieren, k Systemprozesse, +/- Schrift,\n"
                L"a Vordergrund, b Rahmen, h Hilfe, q Beenden\n"
                L"Ziehen = verschieben, Rand ziehen = Größe ändern\n\n"
                L"Optionen:\n  -t / -T   Vordergrund an / aus\n  -b / -B   Rahmen an / aus\n"
                L"  -f <pt>   Schriftgröße\n  -v        Version\n\n"
                L"Einstellungen: %APPDATA%\\minimon.conf",
                L"MiniMon", MB_OK | MB_ICONINFORMATION);
            return 0;
        }
        if (!wcscmp(a, L"-v") || !wcscmp(a, L"--version")) {
            MessageBoxW(NULL, L"MiniMon " MINIMON_VERSION_W, L"MiniMon", MB_OK);
            return 0;
        }
        if (!wcscmp(a, L"-f") && i + 1 < argc) fontsize = _wtof(argv[++i]);
        else if (!wcscmp(a, L"-t") || !wcscmp(a, L"--on-top")) ontop = 1;
        else if (!wcscmp(a, L"-T") || !wcscmp(a, L"--no-on-top")) ontop = 0;
        else if (!wcscmp(a, L"-b") || !wcscmp(a, L"--border")) border = 1;
        else if (!wcscmp(a, L"-B") || !wcscmp(a, L"--no-border")) border = 0;
    }
    if (argv) LocalFree(argv);
    if (fontsize < 4 || fontsize > 48) fontsize = 7.5;

    enable_dpi_awareness();
    pNtQSI = (NtQSI_t)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation");
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    ncpu = (int)si.dwNumberOfProcessors;
    if (ncpu < 1) ncpu = 1;
    if (ncpu > MAXCPU) ncpu = MAXCPU;
    for (int i = 0; i < NC; i++) brushes[i] = CreateSolidBrush(colors[i]);

    sample();

    WNDCLASSEXW wc = {sizeof wc};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    wc.lpszClassName = L"MiniMon";
    RegisterClassExW(&wc);

    dpi = get_dpi(NULL);
    int w = gw > 0 ? gw : MulDiv(320, (int)dpi, 96);
    int h = gh > 0 ? gh : MulDiv(240, (int)dpi, 96);
    int x = gw > 0 ? gx : CW_USEDEFAULT, y = gw > 0 ? gy : CW_USEDEFAULT;
    DWORD style = border ? WS_OVERLAPPEDWINDOW : (WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX);
    hwnd = CreateWindowExW(ontop ? WS_EX_TOPMOST : 0, L"MiniMon", L"MiniMon", style,
                           x, y, w, h, NULL, NULL, inst, NULL);
    if (!hwnd) return 1;
    dpi = get_dpi(hwnd);
    open_font();
    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);
    SetTimer(hwnd, TIMER_ID, INTERVAL_MS, NULL);

    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return 0;
}
