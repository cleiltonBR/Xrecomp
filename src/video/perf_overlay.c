/* Performance overlay (perf_overlay.h). A dark olive « military plate » in the
 * top-left corner (gold left edge, the FPS figure large, frame time at the
 * right, a MEDIA/MIN/API line under it, the other figures below on the same
 * plate), plate text anti-aliased (plate_font.h), the shader badge in a built-in 3x5 pixel font; the figures
 * come from /proc and /sys where the host has them (Linux, Android) and
 * getrusage elsewhere, refreshed twice a second. The shader badge keeps the
 * plain translucent box. */
#include "perf_overlay.h"
#include "host_perf_line.h"
#include "host_shader_progress.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <strings.h>   /* strcasecmp */
#else
#define strcasecmp _stricmp
#endif
#include <unistd.h>
#ifdef _WIN32
/* The console runtimes on Windows (XBA-278): the process's CPU time from GetProcessTimes, no peak RSS. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#ifndef _SC_PAGESIZE
#define _SC_PAGESIZE 30
#endif
#define RUSAGE_SELF 0
struct rusage {
    struct { long tv_sec, tv_usec; } ru_utime, ru_stime;
    long ru_maxrss;
};
static int getrusage(int who, struct rusage *ru)
{
    FILETIME c, e, k, u;
    (void)who;
    memset(ru, 0, sizeof *ru);
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u))
        return -1;
    unsigned long long uu = ((unsigned long long)u.dwHighDateTime << 32 | u.dwLowDateTime) / 10; /* us */
    unsigned long long kk = ((unsigned long long)k.dwHighDateTime << 32 | k.dwLowDateTime) / 10;
    ru->ru_utime.tv_sec = (long)(uu / 1000000);
    ru->ru_utime.tv_usec = (long)(uu % 1000000);
    ru->ru_stime.tv_sec = (long)(kk / 1000000);
    ru->ru_stime.tv_usec = (long)(kk % 1000000);
    return 0;
}
#else
#include <sys/resource.h>
#endif

/* 3x5 glyphs, one octal digit per row (top first), bit 2 = left column. */
static unsigned glyph(int c)
{
    static const struct { char c; unsigned g; } t[] = {
        {'0', 075557}, {'1', 026227}, {'2', 071747}, {'3', 071717}, {'4', 055711},
        {'5', 074717}, {'6', 074757}, {'7', 071122}, {'8', 075757}, {'9', 075717},
        {'A', 025755}, {'B', 065656}, {'C', 034443}, {'D', 065556}, {'E', 074647},
        {'F', 074644}, {'G', 034553}, {'H', 055755}, {'I', 072227}, {'J', 011152},
        {'K', 055655}, {'L', 044447}, {'M', 057755}, {'N', 065555}, {'O', 025552},
        {'P', 065644}, {'Q', 025563}, {'R', 065655}, {'S', 034216}, {'T', 072222},
        {'U', 055557}, {'V', 055552}, {'W', 055775}, {'X', 055255}, {'Y', 055222},
        {'Z', 071247}, {'.', 000002}, {':', 002020}, {'/', 011244}, {'%', 051245},
        {'-', 000700}, {'+', 002720}, {'(', 012221}, {')', 042224}, {'=', 007070},
        {'|', 022222}, {',', 000024},
    };
    size_t i;
    if (c == 0x100)             /* É (v32: MÉDIA) */
        return 027647;
    if (c == 0x101)             /* Í (v32: MÍN) */
        return 027227;
    c = toupper((unsigned char)c);
    for (i = 0; i < sizeof t / sizeof t[0]; i++)
        if (t[i].c == c)
            return t[i].g;
    return 0;
}

#define MAX_LINES 11
#define LINE_CHARS 48

static char s_lines[MAX_LINES][LINE_CHARS];
static int s_nlines;
static SDL_Texture *s_tex;
static int s_tex_w, s_tex_h, s_dirty_tex = 1;
/* The text drawn (perf_overlay_pixels): rebuilt when the text changes. */
static uint32_t *s_px;
static int s_px_w, s_px_h, s_dirty_px = 1;
static unsigned s_px_serial;

static uint64_t s_last_ms, s_last_flips;
static double s_last_cpu_s;
static double s_fps;
/* The plate's MEDIA/MIN: the tick samples of the last ~10 s (a tick is ~500 ms,
 * so 32 slots are plenty), dropped when a gap says a new run started. */
#define FPS_WIN_MS 10000
#define FPS_WIN_N 32
static struct { uint64_t at_ms; double fps; } s_win[FPS_WIN_N];
static int s_win_n;

/* Push one sample; the window's mean and minimum (the sample itself when alone). */
static void fps_window(uint64_t now_ms, double fps, double *mean, double *min)
{
    int i, keep = 0;
    double sum = 0;
    if (s_win_n && (now_ms < s_win[s_win_n - 1].at_ms || now_ms - s_win[s_win_n - 1].at_ms > 2000))
        s_win_n = 0;   /* a pause or a new title: the old samples say nothing */
    for (i = 0; i < s_win_n; i++)
        if (now_ms - s_win[i].at_ms <= FPS_WIN_MS)
            s_win[keep++] = s_win[i];
    s_win_n = keep;
    if (s_win_n == FPS_WIN_N) {
        memmove(s_win, s_win + 1, (FPS_WIN_N - 1) * sizeof s_win[0]);
        s_win_n--;
    }
    s_win[s_win_n].at_ms = now_ms;
    s_win[s_win_n].fps = fps;
    s_win_n++;
    *min = fps;
    for (i = 0; i < s_win_n; i++) {
        sum += s_win[i].fps;
        if (s_win[i].fps < *min)
            *min = s_win[i].fps;
    }
    *mean = sum / s_win_n;
}

extern int nv2a_hakux_is_drawing(void) __attribute__((weak));
extern int nv2a_hakux_warning_text(char *, size_t) __attribute__((weak));
/* The graphics API in use, from RECOMP_GPU (fb_present_sdl.c): vulkan, 0 the
 * software rasteriser, anything else (1, unset) OpenGL. */
static const char *gpu_api_name(void)
{
    /* The effective RECOMP_GPU as exported for this launch (per-game over
     * Settings); the Vulkan back end rewrites it to "gles" when its probe
     * falls back, so the plate names the API actually drawing. Spelling
     * is case-insensitive, as the back end's own test is. */
    const char *e = getenv("RECOMP_GPU");
    /* v26: HAKUX only while the transplant is the registered drawer
     * (weak: absent in builds without it). RECOMP_GPU alone is not
     * proof -- it also reads vulkan-hakux while the launch decision
     * is pending, and the plate must never claim a drawer that is
     * not drawing. */
    if (e && !strcasecmp(e, "vulkan-hakux"))
        return nv2a_hakux_is_drawing && nv2a_hakux_is_drawing()
            ? "HAKUX" : "HAKUX?";

    if (e && (!strcasecmp(e, "vulkan") || !strcasecmp(e, "vk")))
        return "VULKAN";
    if (e && !strcmp(e, "0"))
        return "SOFTWARE";
    return "OPENGL";
}
static int s_fg_state;
static uint32_t s_fg_real, s_fg_shown, s_fg_gen_us;

void perf_overlay_set_framegen(int state, uint32_t real_fps_centi, uint32_t shown_fps_centi,
                               uint32_t gen_us)
{
    s_fg_state = state;
    s_fg_real = real_fps_centi;
    s_fg_shown = shown_fps_centi;
    s_fg_gen_us = gen_us;
}

int perf_overlay_enabled(void)
{
    /* v32: read every time -- the in-game menu toggle sets
     * RECOMP_OVERLAY in-process and must take effect at once. */
    const char *e = getenv("RECOMP_OVERLAY");
    return e && *e && strcmp(e, "0") != 0;   /* off unless asked for */
}

static long read_long(const char *path)
{
    FILE *f = fopen(path, "r");
    long v = -1;
    if (f) {
        if (fscanf(f, "%ld", &v) != 1)
            v = -1;
        fclose(f);
    }
    return v;
}

/* Resident set of this process, MB; -1 when unknown. */
static long rss_mb(void)
{
    FILE *f = fopen("/proc/self/statm", "r");
    long pages = -1, res = -1;
    if (f) {
        if (fscanf(f, "%ld %ld", &pages, &res) != 2)
            res = -1;
        fclose(f);
    }
    if (res >= 0)
        return res * (sysconf(_SC_PAGESIZE) / 1024) / 1024;
    {
        struct rusage ru;
        if (getrusage(RUSAGE_SELF, &ru) == 0)
#ifdef __APPLE__
            return (long)(ru.ru_maxrss / (1024 * 1024));   /* bytes, peak */
#else
            return (long)(ru.ru_maxrss / 1024);            /* KB, peak */
#endif
    }
    return -1;
}

/* System memory in use / total, MB (MemTotal - MemAvailable). */
static int sys_mem_mb(long *used, long *total)
{
    FILE *f = fopen("/proc/meminfo", "r");
    char k[64];
    long v, tot = -1, avail = -1;
    if (!f)
        return -1;
    while (fscanf(f, "%63s %ld kB", k, &v) == 2) {
        if (!strcmp(k, "MemTotal:"))
            tot = v;
        else if (!strcmp(k, "MemAvailable:"))
            avail = v;
    }
    fclose(f);
    if (tot <= 0 || avail < 0)
        return -1;
    *used = (tot - avail) / 1024;
    *total = tot / 1024;
    return 0;
}

static double cpu_seconds(void)
{
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0)
        return 0;
    return (double)ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6
         + (double)ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
}

/* Hottest CPU thermal zone, degrees C; -1000 when none is readable (newer
 * Android versions hide most zones from apps). */
static double cpu_temp_c(void)
{
    static int zones[32], nz = -1;
    double best = -1000;
    int i;
    if (nz < 0) {
        nz = 0;
        for (i = 0; i < 128 && nz < 32; i++) {
            char p[96], type[64] = "";
            FILE *f;
            snprintf(p, sizeof p, "/sys/class/thermal/thermal_zone%d/type", i);
            f = fopen(p, "r");
            if (!f)
                continue;
            if (fscanf(f, "%63s", type) == 1 && (strstr(type, "cpu") || strstr(type, "CPU")))
                zones[nz++] = i;
            fclose(f);
        }
    }
    for (i = 0; i < nz; i++) {
        char p[96];
        long v;
        snprintf(p, sizeof p, "/sys/class/thermal/thermal_zone%d/temp", zones[i]);
        v = read_long(p);
        if (v > 0) {
            double c = v > 1000 ? v / 1000.0 : (double)v;
            if (c > best)
                best = c;
        }
    }
    return best;
}

/* One line of the overlay, cut at LINE_CHARS. */
__attribute__((format(printf, 2, 3))) static void put_line(char *line, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, LINE_CHARS, fmt, ap);
    va_end(ap);
}

int perf_overlay_tick(uint64_t now_ms, uint64_t flips, uint32_t draws, const char *status)
{
    char old[MAX_LINES][LINE_CHARS];
    int n = 0, i;
    long used, total, rss, bat, bat_t;
    double cpu = cpu_seconds(), temp;

    if (!perf_overlay_enabled())
        return 0;
    memcpy(old, s_lines, sizeof old);
    if (s_last_ms && now_ms > s_last_ms) {
        double dt = (double)(now_ms - s_last_ms) / 1000.0;
        s_fps = (double)(flips - s_last_flips) / dt;
        if (draws == PERF_OVERLAY_NO_DRAWS)
            snprintf(s_lines[n++], LINE_CHARS, "FPS %.1f  %.1f MS", s_fps, s_fps > 0.05 ? 1000.0 / s_fps : 0.0);
        else
            snprintf(s_lines[n++], LINE_CHARS, "FPS %.1f  %.1f MS  DESENHOS %u", s_fps,
                     s_fps > 0.05 ? 1000.0 / s_fps : 0.0, (unsigned)draws);
        /* The plate's lower line: mean/minimum over ~10 s, and the API on the
         * Xbox (a draw count says so; the consoles have no RECOMP_GPU choice). */
        {
            double mean, min;
            fps_window(now_ms, s_fps, &mean, &min);
            if (draws == PERF_OVERLAY_NO_DRAWS)
                snprintf(s_lines[n++], LINE_CHARS, "MÉDIA %.0f  MÍN %.0f", mean, min);
            else
                snprintf(s_lines[n++], LINE_CHARS, "MÉDIA %.0f  MÍN %.0f  %s", mean, min,
                         gpu_api_name());
        }
        snprintf(s_lines[n++], LINE_CHARS, "CPU %.0f %%", (cpu - s_last_cpu_s) / dt * 100.0);
    } else {
        snprintf(s_lines[n++], LINE_CHARS, "FPS --");
    }
    s_last_ms = now_ms;
    s_last_flips = flips;
    s_last_cpu_s = cpu;

    /* The performance line's fields, the same on every console (host_perf_line.h): the game's rate against its full
     * one, the work of a frame and its emulation / drawing split, the worst frame and the slow ones, pictures shown;
     * over the last half second. */
    {
        host_perf_figures f;
        if (host_perf_live_get(now_ms * 1000000ull, &f)) {
            const char *unit = f.cfg.unit ? f.cfg.unit : "fps";
            if (f.full_hz > 0)
                put_line(s_lines[n++], "SPEED %.0f %%  %.1f/%.1f %s", f.speed_pct, f.guest_fps,
                         f.full_hz, unit);
            else
                put_line(s_lines[n++], "GAME %.1f %s", f.guest_fps, unit);
            put_line(s_lines[n++], "FRAME %.1f  EMU %.1f  DRAW %.1f MS", f.busy_ms, f.emu_ms,
                     f.render_ms);
            put_line(s_lines[n++], "WORST %.0f MS  SLOW %llu/%llu  SHOWN %.0f", f.worst_ms,
                     (unsigned long long)f.over_1, (unsigned long long)f.host_frames, f.shown_fps);
        }
    }

    if (s_fg_state == 1)
        snprintf(s_lines[n++], LINE_CHARS, "LSFG %u.%u / %u.%u FPS  GEN %u.%u MS",
                 s_fg_real / 100, s_fg_real % 100 / 10, s_fg_shown / 100, s_fg_shown % 100 / 10,
                 s_fg_gen_us / 1000, s_fg_gen_us % 1000 / 100);
    else if (s_fg_state == 2)
        snprintf(s_lines[n++], LINE_CHARS, "LSFG DESLIGADO");
    else if (s_fg_state == 3)
        snprintf(s_lines[n++], LINE_CHARS, "LSFG AGUARDANDO");

    rss = rss_mb();
    if (sys_mem_mb(&used, &total) == 0)
        snprintf(s_lines[n++], LINE_CHARS, "RAM %ld MB  SYS %.1f/%.1f GB", rss,
                 used / 1024.0, total / 1024.0);
    else if (rss >= 0)
        snprintf(s_lines[n++], LINE_CHARS, "RAM %ld MB", rss);

    temp = cpu_temp_c();
    bat = read_long("/sys/class/power_supply/battery/capacity");
    bat_t = read_long("/sys/class/power_supply/battery/temp");
    if (bat >= 0 && temp > -999)
        snprintf(s_lines[n++], LINE_CHARS, "BAT %ld %%  %.1f C  CPU %.0f C", bat,
                 bat_t > 0 ? bat_t / 10.0 : 0.0, temp);
    else if (bat >= 0)
        snprintf(s_lines[n++], LINE_CHARS, "BAT %ld %%  %.1f C", bat, bat_t > 0 ? bat_t / 10.0 : 0.0);
    else if (temp > -999)
        snprintf(s_lines[n++], LINE_CHARS, "CPU %.0f C", temp);

    if (status && *status)
        snprintf(s_lines[n++], LINE_CHARS, "%s", status);
    for (i = n; i < MAX_LINES; i++)
        s_lines[i][0] = 0;
    s_nlines = n;
    if (memcmp(old, s_lines, sizeof old) != 0) {
        s_dirty_tex = 1;
        s_dirty_px = 1;
        return 1;
    }
    return 0;
}

void perf_overlay_text(char *out, size_t n)
{
    size_t o = 0;
    int i;
    if (!n)
        return;
    out[0] = 0;
    for (i = 0; i < s_nlines && o < n; i++) {
        int k = snprintf(out + o, n - o, "%s%s", i ? "\n" : "", s_lines[i]);
        if (k < 0)
            break;
        o += (size_t)k;
    }
}

static SDL_Texture *s_badge_tex;  /* the shader badge's texture (the Xbox window) */

void perf_overlay_reset(void)
{
    if (s_tex)
        SDL_DestroyTexture(s_tex);
    s_tex = NULL;
    s_dirty_tex = 1;
    if (s_badge_tex)
        SDL_DestroyTexture(s_badge_tex);
    s_badge_tex = NULL;
}

/* Lines of text at 1 pixel per font pixel on a translucent black box (0xAARRGGBB words, row 0 at the top) into
 * *buf (grown as needed): the first line in first_color, the others white. 0 when there is nothing to draw. */
static int render_text(const char (*lines)[LINE_CHARS], int nlines, uint32_t first_color, uint32_t **buf,
                       int *out_w, int *out_h)
{
    int cols = 0, i, w, h, pad = 2;
    uint32_t *px;

    for (i = 0; i < nlines; i++) {
        int l = (int)strlen(lines[i]);
        if (l > cols)
            cols = l;
    }
    w = cols * 4 - 1 + 2 * pad;
    h = nlines * 7 - 2 + 2 * pad;
    if (w <= 2 * pad || h <= 2 * pad)
        return 0;
    px = (uint32_t *)realloc(*buf, (size_t)w * (size_t)h * sizeof *px);
    if (!px)
        return 0;
    *buf = px;
    *out_w = w;
    *out_h = h;
    for (i = 0; i < w * h; i++)
        px[i] = 0xA0000000u;
    for (i = 0; i < nlines; i++) {
        const char *s = lines[i];
        int c, x0 = pad, y0 = pad + i * 7;
        uint32_t color = i == 0 ? first_color : 0xFFFFFFFFu;
        for (c = 0; s[c]; c++, x0 += 4) {
            unsigned g = glyph(s[c]);
            int r, b;
            for (r = 0; r < 5; r++)
                for (b = 0; b < 3; b++)
                    if (g >> ((4 - r) * 3 + (2 - b)) & 1)
                        px[(y0 + r) * w + x0 + b] = color;
        }
    }
    return 1;
}

/* ---- the FPS plate ------------------------------------------------------------------ */
/* Dark olive-black, a gold left edge, the FPS figure large, « FPS » spaced,
 * the frame time at the right, a divider, then the MEDIA/MIN/API line, all
 * on the plate. v32 (Cleilton, 2026-12-16): EVERY text on the plate is the
 * same yellow as « FPS » -- figure, ms, MEDIA/MIN/API; no white text; half-
 * rounded corners with the gold edge following the curve, exactly the
 * approved preview. v33 (Cleilton, 2026-12-17): the letters are SMOOTH, as
 * in that preview -- anti-aliased glyphs (plate_font.h, Liberation Sans
 * Bold rasterised at the exact sizes drawn) instead of the 3x5 pixel font
 * scaled up, which he rejected as pixelated. The plate is rendered at
 * final size (about 460x140 px) and drawn scaled by height with linear
 * filtering (perf_overlay_scale_for_height), so the anti-aliasing survives
 * to the screen. The media line is measured and drawn with the same
 * advances (v32 positioned its words by byte index, so the two-byte É/Í
 * pushed HAKUX off the plate's right edge). */
#include "plate_font.h"

#define PLATE_BG    0xE6121710u
#define PLATE_EDGE  0xFF3E4A2Eu
#define PLATE_GOLD  0xFFD8B45Au
#define PLATE_GOLD_DIM 0xFF8A7434u

enum { PLATE_BIG, PLATE_MID, PLATE_SMALL };

static const PlateGlyph *plate_glyph_for(int size, int code, int *space_adv)
{
    const PlateGlyph *t;
    size_t i, n;
    switch (size) {
    case PLATE_BIG:   t = plate_glyphs_big;   n = PLATE_GLYPHS_BIG_N;   *space_adv = PLATE_SPACE_BIG;   break;
    case PLATE_MID:   t = plate_glyphs_mid;   n = PLATE_GLYPHS_MID_N;   *space_adv = PLATE_SPACE_MID;   break;
    default:          t = plate_glyphs_small; n = PLATE_GLYPHS_SMALL_N; *space_adv = PLATE_SPACE_SMALL; break;
    }
    for (i = 0; i < n; i++)
        if (t[i].code == code)
            return &t[i];
    return NULL;
}

/* Next UTF-8 code point (the plate's texts are ASCII + É/Í); advances *pp. */
static int plate_next_code(const char **pp)
{
    const unsigned char *s = (const unsigned char *)*pp;
    int c = *s++;
    if (c >= 0xC2 && c < 0xE0 && (*s & 0xC0) == 0x80) {
        c = ((c & 0x1F) << 6) | (*s++ & 0x3F);
    } else if (c >= 0x80) {
        while ((*s & 0xC0) == 0x80)
            s++;
        c = '?';
    }
    *pp = (const char *)s;
    return c;
}

/* Blend color over px[yy*w+xx] with coverage a (0..255). */
static void plate_blend(uint32_t *px, int w, int h, int xx, int yy, uint32_t color, int a)
{
    uint32_t dst;
    int dr, dg, db, da;
    if (a <= 0 || xx < 0 || xx >= w || yy < 0 || yy >= h)
        return;
    dst = px[yy * w + xx];
    da = (int)(dst >> 24);
    dr = (int)(dst >> 16) & 0xFF;
    dg = (int)(dst >> 8) & 0xFF;
    db = (int)dst & 0xFF;
    dr += (((int)(color >> 16) & 0xFF) - dr) * a / 255;
    dg += (((int)(color >> 8) & 0xFF) - dg) * a / 255;
    db += (((int)color & 0xFF) - db) * a / 255;
    da += ((int)(color >> 24) - da) * a / 255;
    px[yy * w + xx] = ((uint32_t)da << 24) | ((uint32_t)dr << 16) | ((uint32_t)dg << 8) | (uint32_t)db;
}

/* s at size with extra px of letter-spacing, baseline at y; returns its
 * width. px NULL: measure only. */
static int plate_text(uint32_t *px, int w, int h, int x, int y, const char *s, int size,
                      int extra, uint32_t color)
{
    int pen = x;
    const char *p = s;
    while (*p) {
        int space_adv, code = plate_next_code(&p);
        const PlateGlyph *g;
        if (code == ' ') {
            (void)plate_glyph_for(size, '0', &space_adv);
            pen += space_adv + extra;
            continue;
        }
        g = plate_glyph_for(size, code, &space_adv);
        if (!g) {               /* not in the atlas: a blank advance, never a crash */
            pen += space_adv + extra;
            continue;
        }
        if (px && g->alpha) {
            int r, c;
            for (r = 0; r < g->h; r++)
                for (c = 0; c < g->w; c++)
                    plate_blend(px, w, h, pen + g->x0 + c, y + g->y0 + r, color,
                                g->alpha[r * g->w + c]);
        }
        pen += g->adv + extra;
    }
    return pen > x ? pen - x - extra : 0;
}

static int render_plate(uint32_t **buf, int *out_w, int *out_h)
{
    /* v32: exactly the approved plate -- header + MÉDIA/MÍN/API line,
     * nothing else (the tick's debug lines stay in the log text). */
    char big[16] = "--", ms[24] = "-- ms";
    double fps = 0, frame_ms = 0;
    int have = sscanf(s_lines[0], "FPS %lf %lf MS", &fps, &frame_ms) >= 2;
    int i, content_w, header_w, ms_w, w, h;
    const int pad_l = 34, pad_r = 26, pad_t = 14, pad_b = 14;
    const int header_base = pad_t + 46;          /* big cap height ~45 */
    const int divider_y = header_base + 16;
    const int media_base = divider_y + 34;       /* small cap height ~23 */
    uint32_t *px;

    if (have) {
        char *dot;
        snprintf(big, sizeof big, "%.0f", fps);
        snprintf(ms, sizeof ms, "%.1f ms", frame_ms);
        if ((dot = strchr(ms, '.')) != NULL)
            *dot = ',';         /* PT-BR decimal, as in the preview */
    }
    content_w = s_nlines > 1 ? plate_text(NULL, 0, 0, 0, 0, s_lines[1], PLATE_SMALL, 1, 0) : 0;
    ms_w = plate_text(NULL, 0, 0, 0, 0, ms, PLATE_MID, 0, 0);
    header_w = plate_text(NULL, 0, 0, 0, 0, big, PLATE_BIG, 0, 0) + 20
             + plate_text(NULL, 0, 0, 0, 0, "FPS", PLATE_MID, 10, 0) + 44 + ms_w;
    w = pad_l + (header_w > content_w ? header_w : content_w) + pad_r;
    h = s_nlines > 1 ? media_base + pad_b : divider_y + pad_b - 8;
    px = (uint32_t *)realloc(*buf, (size_t)w * (size_t)h * sizeof *px);
    if (!px)
        return 0;
    *buf = px;
    *out_w = w;
    *out_h = h;
    /* Half-rounded plate: rounded corners with anti-aliased coverage, the
     * gold left edge following the curve, transparent outside the radius. */
    {
        const int r = 28;
        int x, y;
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                int cx = x < r ? r : (x >= w - r ? w - 1 - r : x);
                int cy = y < r ? r : (y >= h - r ? h - 1 - r : y);
                int dx = x - cx, dy = y - cy;
                /* signed distance to the rounded-rect edge, in px */
                double d = sqrt((double)(dx * dx + dy * dy)) - r;
                int cov = d <= -0.5 ? 255 : d >= 0.5 ? 0 : (int)((0.5 - d) * 255);
                uint32_t c = PLATE_BG;
                px[y * w + x] = 0;
                if (!cov)
                    continue;
                if (x < 6)
                    c = PLATE_GOLD;     /* left edge, following the curve */
                else if (x >= w - 2 || y < 2 || y >= h - 2 || d > -2.0)
                    c = PLATE_EDGE;
                plate_blend(px, w, h, x, y, c, cov);
            }
    }
    /* The header: figure, spaced FPS, frame time at the right -- all yellow,
     * one shared baseline as in the preview. */
    {
        int big_w = plate_text(px, w, h, pad_l, header_base, big, PLATE_BIG, 0, PLATE_GOLD);
        plate_text(px, w, h, pad_l + big_w + 20, header_base, "FPS", PLATE_MID, 10, PLATE_GOLD);
        plate_text(px, w, h, w - pad_r - ms_w, header_base, ms, PLATE_MID, 0, PLATE_GOLD);
    }
    if (s_nlines > 1) {
        for (i = pad_l; i < w - pad_r; i++)
            plate_blend(px, w, h, i, divider_y, PLATE_GOLD_DIM, 255);
        plate_text(px, w, h, pad_l, media_base, s_lines[1], PLATE_SMALL, 1, PLATE_GOLD);
    }
    return 1;
}

/* The plate's draw scale for a drawable height: the plate is rendered at
 * final size for a ~1270 px tall picture (about 11% of the height, as the
 * v32 plate occupied) and scaled linearly from there. */
float perf_overlay_scale_for_height(int drawable_h)
{
    float s = drawable_h > 0 ? (float)drawable_h / 1270.0f : 1.0f;
    if (s < 0.3f)
        s = 0.3f;
    if (s > 2.5f)
        s = 2.5f;
    return s;
}

/* The overlay's text as pixels, kept in s_px until the text changes. */
static int build_pixels(void)
{
    if (!s_dirty_px && s_px)
        return 1;
    if (!render_plate(&s_px, &s_px_w, &s_px_h))
        return 0;
    s_dirty_px = 0;
    s_px_serial++;
    return 1;
}

const uint32_t *perf_overlay_pixels(int *w, int *h, unsigned *serial)
{
    if (!perf_overlay_enabled() || !s_nlines || !build_pixels())
        return NULL;
    *w = s_px_w;
    *h = s_px_h;
    *serial = s_px_serial;
    return s_px;
}

/* The pixels into an SDL texture (the Xbox window). */
static void build_texture(SDL_Renderer *ren)
{
    if (!build_pixels())
        return;
    if (!s_tex || s_px_w != s_tex_w || s_px_h != s_tex_h) {
        if (s_tex)
            SDL_DestroyTexture(s_tex);
        s_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, s_px_w, s_px_h);
        if (!s_tex)
            return;
        SDL_SetTextureBlendMode(s_tex, SDL_BLENDMODE_BLEND);
        SDL_SetTextureScaleMode(s_tex, SDL_ScaleModeLinear);   /* v33: smooth letters */
        s_tex_w = s_px_w;
        s_tex_h = s_px_h;
    }
    SDL_UpdateTexture(s_tex, NULL, s_px, s_px_w * 4);
    s_dirty_tex = 0;
}

void perf_overlay_draw(SDL_Renderer *ren)
{
    int ow = 0, oh = 0, lw = 0, lh = 0;
    float k;
    SDL_FRect dst;

    if (!perf_overlay_enabled() || !s_nlines)
        return;
    if (s_dirty_tex || !s_tex)
        build_texture(ren);
    if (!s_tex)
        return;
    /* v33: the plate is rendered at final size with anti-aliased letters;
     * draw it scaled by the picture height (linear filtering keeps the
     * letters smooth), with a real margin from the corner -- v32 sat 3 px
     * from the top edge and read as clipped. Never wider than the picture. */
    SDL_GetRendererOutputSize(ren, &ow, &oh);
    SDL_RenderGetLogicalSize(ren, &lw, &lh);
    {
        int ph = lh > 0 ? lh : oh, pw = lw > 0 ? lw : ow;
        float margin = ph / 80.0f;
        if (margin < 4.0f)
            margin = 4.0f;
        k = perf_overlay_scale_for_height(ph);
        if (pw > 0 && (float)s_tex_w * k > pw - 2 * margin)
            k = (pw - 2 * margin) / (float)s_tex_w;
        dst.x = margin;
        dst.y = margin;
    }
    dst.w = (float)s_tex_w * k;
    dst.h = (float)s_tex_h * k;
    SDL_RenderCopyF(ren, s_tex, NULL, &dst);
}

/* ---- the shader badge (XBA-314) ---- */

/* Its text (host_shader_progress_text), pixels and serial: rebuilt only when the text changes. */
static char s_badge[2][LINE_CHARS];
static uint32_t *s_badge_px;
static int s_badge_w, s_badge_h, s_badge_shown, s_badge_tex_w, s_badge_tex_h;
static unsigned s_badge_serial, s_badge_tex_serial;

int perf_overlay_badge_update(uint64_t now_ms)
{
    char t[LINE_CHARS], warn[LINE_CHARS];
    int shown = host_shader_progress_text_at(now_ms, t, sizeof t);
    /* v26: the Vulkan (HakuX) warning (fallback reason / drawing
     * without image) rides the always-on badge, above the shader
     * line: a fallback is visible on screen in PT-BR, never silent,
     * whether or not the FPS overlay is enabled. */
    int warned = nv2a_hakux_warning_text
        && nv2a_hakux_warning_text(warn, sizeof warn);
    int nlines = (warned ? 1 : 0) + (shown ? 1 : 0);

    if (!shown)
        t[0] = 0;
    if (!warned)
        warn[0] = 0;
    /* Compacted: warning first, shader line under it, no blank row. */
    if (nlines == s_badge_shown
            && !strcmp(warned ? warn : t, s_badge[0])
            && !strcmp(warned && shown ? t : "", s_badge[1]))
        return 0;
    snprintf(s_badge[0], LINE_CHARS, "%s", warned ? warn : t);
    snprintf(s_badge[1], LINE_CHARS, "%s", warned && shown ? t : "");
    s_badge_shown = nlines && render_text((const char (*)[LINE_CHARS])s_badge, nlines, 0xFFFFE070u /* amber */,
                                         &s_badge_px, &s_badge_w, &s_badge_h)
        ? nlines : 0;
    if (s_badge_shown)
        s_badge_serial++;
    return 1;
}

const uint32_t *perf_overlay_badge_pixels(int *w, int *h, unsigned *serial)
{
    if (!s_badge_shown || !s_badge_px)
        return NULL;
    *w = s_badge_w;
    *h = s_badge_h;
    *serial = s_badge_serial;
    return s_badge_px;
}

void perf_overlay_badge_text(char *out, size_t n)
{
    if (n)
        snprintf(out, n, "%s", s_badge_shown ? s_badge[0] : "");
}

void perf_overlay_badge_draw(SDL_Renderer *ren)
{
    int ow = 0, oh = 0, lw = 0, lh = 0;
    float k, y;
    SDL_FRect dst;

    if (!s_badge_shown || !s_badge_px)
        return;
    if (!s_badge_tex || s_badge_tex_w != s_badge_w || s_badge_tex_h != s_badge_h) {
        if (s_badge_tex)
            SDL_DestroyTexture(s_badge_tex);
        s_badge_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, s_badge_w,
                                        s_badge_h);
        if (!s_badge_tex)
            return;
        SDL_SetTextureBlendMode(s_badge_tex, SDL_BLENDMODE_BLEND);
        s_badge_tex_w = s_badge_w;
        s_badge_tex_h = s_badge_h;
        s_badge_tex_serial = s_badge_serial - 1;
    }
    if (s_badge_tex_serial != s_badge_serial) {
        SDL_UpdateTexture(s_badge_tex, NULL, s_badge_px, s_badge_w * 4);
        s_badge_tex_serial = s_badge_serial;
    }
    /* The overlay's text size, at the picture's top left (the renderer's logical size is the picture), below the
     * overlay when it is on. */
    SDL_GetRendererOutputSize(ren, &ow, &oh);
    SDL_RenderGetLogicalSize(ren, &lw, &lh);
    k = lh > 0 ? (float)lh / 320.0f : (float)oh / 320.0f;
    if (k < 1.0f)
        k = 1.0f;
    y = k;
    if (perf_overlay_enabled() && s_nlines && s_tex) {
        /* below the plate (v33: its own height scale + margin) */
        int ph = lh > 0 ? lh : oh;
        float margin = ph / 80.0f;
        if (margin < 4.0f)
            margin = 4.0f;
        y = margin + (float)s_tex_h * perf_overlay_scale_for_height(ph) + k;
    }
    dst.x = k;
    dst.y = y;
    dst.w = (float)s_badge_w * k;
    dst.h = (float)s_badge_h * k;
    SDL_RenderCopyF(ren, s_badge_tex, NULL, &dst);
}
