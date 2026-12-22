/* Sonic 1 Recomp launcher (Windows).
 *
 * A single-file Win32 program with an animated menu. It
 *   - downloads the tools it needs into <project>\deps (Python, a portable clang/mingw compiler, SDL2),
 *   - translates YOUR ROM to C and compiles the game into <project>\game\sonic1.exe,
 *   - keeps your options and starts the game.
 * Nothing from the ROM is ever uploaded or shipped; everything happens on this PC.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wininet.h>
#include <commdlg.h>
#include <mmsystem.h>
#include <xinput.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#ifdef _MSC_VER
#pragma comment(lib, "wininet.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "winmm.lib")
#endif

#define W 1024
#define H 576

/* ------------------------------------------------------------------ settings */
static const char *aspects[]    = { "Auto", "4:3", "5:4", "1:1", "3:2", "16:10", "5:3", "16:9", "18:9", "19.5:9", "20:9", "21:9", "24:10", "32:9" };
static const char *maxaspects[] = { "32:9", "21:9", "16:9", "16:10", "4:3" };
static const char *scales[]     = { "2x", "3x", "4x", "5x", "6x" };
static const char *fpss[]       = { "Unlimited", "60", "120", "144", "240" };
static const char *fpsvals[]    = { "0", "60", "120", "144", "240" };
#define N_ASPECT 14
#define N_MAX 5
#define N_SCALE 5
#define N_FPS 5

typedef struct { int aspect, maxaspect, scale, fps, full, vsync, smooth; char rom[MAX_PATH]; } Cfg;
static Cfg cfg;

/* ------------------------------------------------------------------ paths */
static char root[MAX_PATH], ini[MAX_PATH], logpath[MAX_PATH];

static int exists(const char *p) { return GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES; }
static void mk(const char *fmt, ...) {
    char p[MAX_PATH]; va_list a; va_start(a, fmt); vsnprintf(p, sizeof p, fmt, a); va_end(a);
    CreateDirectoryA(p, NULL);
}
static unsigned long long mtime(const char *p) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExA(p, GetFileExInfoStandard, &d)) return 0;
    return ((unsigned long long)d.ftLastWriteTime.dwHighDateTime << 32) | d.ftLastWriteTime.dwLowDateTime;
}
static unsigned long long fsize(const char *p) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExA(p, GetFileExInfoStandard, &d)) return 0;
    return ((unsigned long long)d.nFileSizeHigh << 32) | d.nFileSizeLow;
}
static void logf_(const char *fmt, ...) {
    FILE *f = fopen(logpath, "ab"); if (!f) return;
    va_list a; va_start(a, fmt); vfprintf(f, fmt, a); va_end(a); fputc('\n', f); fclose(f);
}
static void pth(char *out, size_t n, const char *rel) { snprintf(out, n, "%s\\%s", root, rel); }

static int find_root(void) {
    char d[MAX_PATH], t[MAX_PATH];
    GetModuleFileNameA(NULL, d, sizeof d);
    char *s = strrchr(d, '\\'); if (s) *s = 0;
    for (int i = 0; i < 6; i++) {
        snprintf(t, sizeof t, "%s\\tools\\recomp.py", d);
        if (exists(t)) { strcpy(root, d); return 1; }
        s = strrchr(d, '\\'); if (!s) break; *s = 0;
    }
    return 0;
}

static void load_cfg(void) {
    cfg.aspect = GetPrivateProfileIntA("launcher", "aspect", 0, ini);
    cfg.maxaspect = GetPrivateProfileIntA("launcher", "maxaspect", 0, ini);
    cfg.scale = GetPrivateProfileIntA("launcher", "scale", 1, ini);
    cfg.fps = GetPrivateProfileIntA("launcher", "fps", 0, ini);
    cfg.full = GetPrivateProfileIntA("launcher", "fullscreen", 0, ini);
    cfg.vsync = GetPrivateProfileIntA("launcher", "vsync", 0, ini);
    cfg.smooth = GetPrivateProfileIntA("launcher", "smooth", 1, ini);
    GetPrivateProfileStringA("launcher", "rom", "", cfg.rom, sizeof cfg.rom, ini);
    if (cfg.aspect < 0 || cfg.aspect >= N_ASPECT) cfg.aspect = 0;
    if (cfg.maxaspect < 0 || cfg.maxaspect >= N_MAX) cfg.maxaspect = 0;
    if (cfg.scale < 0 || cfg.scale >= N_SCALE) cfg.scale = 1;
    if (cfg.fps < 0 || cfg.fps >= N_FPS) cfg.fps = 0;
}
static void puti(const char *k, int v) { char b[16]; snprintf(b, sizeof b, "%d", v); WritePrivateProfileStringA("launcher", k, b, ini); }
static void save_cfg(void) {
    puti("aspect", cfg.aspect); puti("maxaspect", cfg.maxaspect); puti("scale", cfg.scale); puti("fps", cfg.fps);
    puti("fullscreen", cfg.full); puti("vsync", cfg.vsync); puti("smooth", cfg.smooth);
    WritePrivateProfileStringA("launcher", "rom", cfg.rom, ini);
}

static int rom_ok(void) { return cfg.rom[0] && fsize(cfg.rom) == 524288ULL; }

static void find_rom(void) {
    static const char *pats[] = { "*.bin", "*.md", "*.gen", "*.smd" };
    for (int p = 0; p < 4; p++) {
        char pat[MAX_PATH]; WIN32_FIND_DATAA fd;
        snprintf(pat, sizeof pat, "%s\\%s", root, pats[p]);
        HANDLE h = FindFirstFileA(pat, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.nFileSizeLow == 524288 && !fd.nFileSizeHigh) { snprintf(cfg.rom, sizeof cfg.rom, "%s\\%s", root, fd.cFileName); FindClose(h); return; }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
}

static int pick_rom(HWND w) {
    char f[MAX_PATH] = "";
    OPENFILENAMEA o; memset(&o, 0, sizeof o);
    o.lStructSize = sizeof o; o.hwndOwner = w; o.lpstrFile = f; o.nMaxFile = sizeof f;
    o.lpstrFilter = "Mega Drive ROMs\0*.bin;*.md;*.gen;*.smd\0All files\0*.*\0";
    o.lpstrTitle = "Select your Sonic the Hedgehog (1991, REV00) ROM"; o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameA(&o)) return 0;
    if (fsize(f) != 524288ULL) { MessageBoxA(w, "That file is not a 512 KiB Sonic the Hedgehog (REV00) ROM.", "Sonic 1 Recomp", MB_ICONWARNING); return 0; }
    strcpy(cfg.rom, f); save_cfg();
    return 1;
}

/* ------------------------------------------------------------------ setup worker */
#define URL_PY   "https://www.python.org/ftp/python/3.12.7/python-3.12.7-embed-amd64.zip"
#define URL_LLVM "https://github.com/mstorsjo/llvm-mingw/releases/download/20241030/llvm-mingw-20241030-ucrt-x86_64.zip"
#define URL_SDL  "https://github.com/libsdl-org/SDL/releases/download/release-2.30.9/SDL2-devel-2.30.9-mingw.zip"
#define LLVM_DIR "llvm-mingw-20241030-ucrt-x86_64"
#define SDL_DIR  "SDL2-2.30.9\\x86_64-w64-mingw32"

enum { ST_IDLE, ST_WORKING, ST_DONE, ST_FAILED };
static volatile LONG g_state = ST_IDLE;
static volatile float g_progress;
static char g_phase[160] = "";
static char g_err[400] = "";
static int g_autolaunch;
static volatile unsigned long long g_dl_done, g_dl_total;

static void set_phase(const char *s) { snprintf(g_phase, sizeof g_phase, "%s", s); logf_("== %s", s); }

static int download(const char *url, const char *dest) {
    HINTERNET in = InternetOpenA("Sonic1Recomp-Launcher", INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0);
    if (!in) return 1;
    HINTERNET u = InternetOpenUrlA(in, url, NULL, 0, INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_KEEP_CONNECTION, 0);
    if (!u) { InternetCloseHandle(in); return 2; }
    DWORD code = 0, cl = sizeof code, idx = 0;
    HttpQueryInfoA(u, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &code, &cl, &idx);
    if (code != 200) { InternetCloseHandle(u); InternetCloseHandle(in); logf_("HTTP %lu for %s", (unsigned long)code, url); return 3; }
    char lenbuf[32]; DWORD ll = sizeof lenbuf; idx = 0;
    g_dl_done = 0; g_dl_total = 0;
    if (HttpQueryInfoA(u, HTTP_QUERY_CONTENT_LENGTH, lenbuf, &ll, &idx)) g_dl_total = _strtoui64(lenbuf, NULL, 10);
    char tmp[MAX_PATH]; snprintf(tmp, sizeof tmp, "%s.part", dest);
    FILE *f = fopen(tmp, "wb");
    if (!f) { InternetCloseHandle(u); InternetCloseHandle(in); return 4; }
    static char buf[65536];
    int rc = 0;
    for (;;) {
        DWORD got = 0;
        if (!InternetReadFile(u, buf, sizeof buf, &got)) { rc = 5; break; }
        if (!got) break;
        if (fwrite(buf, 1, got, f) != got) { rc = 6; break; }
        g_dl_done += got;
    }
    fclose(f);
    InternetCloseHandle(u); InternetCloseHandle(in);
    if (!rc && g_dl_total && g_dl_done != g_dl_total) rc = 7;
    if (rc) { DeleteFileA(tmp); return rc; }
    DeleteFileA(dest);
    return MoveFileA(tmp, dest) ? 0 : 8;
}

static int run_cmd(const char *cmd, const char *cwd) {
    SECURITY_ATTRIBUTES sa; sa.nLength = sizeof sa; sa.lpSecurityDescriptor = NULL; sa.bInheritHandle = TRUE;
    HANDLE lg = CreateFileA(logpath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    HANDLE nul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    STARTUPINFOA si; PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si); si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    si.hStdOutput = lg; si.hStdError = lg; si.hStdInput = nul;
    char c[4096]; snprintf(c, sizeof c, "%s", cmd);
    logf_("> %s", cmd);
    DWORD ec = 9999;
    if (CreateProcessA(NULL, c, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, cwd, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        GetExitCodeProcess(pi.hProcess, &ec);
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    } else logf_("CreateProcess failed (%lu)", (unsigned long)GetLastError());
    if (lg != INVALID_HANDLE_VALUE) CloseHandle(lg);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    return (int)ec;
}

static int fail(const char *msg) { snprintf(g_err, sizeof g_err, "%s", msg); return 1; }

/* fetch + unpack one dependency unless its marker file already exists */
static int fetch(const char *label, const char *url, const char *zipname, const char *destrel, const char *marker, float p0, float p1) {
    char mk_[MAX_PATH], zip[MAX_PATH], dest[MAX_PATH], cmd[2048], msg[200];
    pth(mk_, sizeof mk_, marker);
    if (exists(mk_)) { g_progress = p1; return 0; }
    pth(zip, sizeof zip, "deps\\dl"); CreateDirectoryA(zip, NULL);
    snprintf(zip, sizeof zip, "%s\\deps\\dl\\%s", root, zipname);
    pth(dest, sizeof dest, destrel); CreateDirectoryA(dest, NULL);
    snprintf(msg, sizeof msg, "Downloading %s", label); set_phase(msg);
    int tries = 0, rc;
    while ((rc = download(url, zip)) != 0 && ++tries < 3) Sleep(1500);
    if (rc) { snprintf(msg, sizeof msg, "Could not download %s (error %d). Check your internet connection.", label, rc); return fail(msg); }
    g_progress = p0 + (p1 - p0) * 0.8f;
    snprintf(msg, sizeof msg, "Unpacking %s", label); set_phase(msg);
    snprintf(cmd, sizeof cmd, "tar.exe -xf \"%s\" -C \"%s\"", zip, dest);
    rc = run_cmd(cmd, root);
    if (rc || !exists(mk_)) { snprintf(msg, sizeof msg, "Could not unpack %s (needs tar.exe from Windows 10 or newer).", label); return fail(msg); }
    DeleteFileA(zip);
    g_progress = p1;
    return 0;
}

static int newer_than_stamp(const char *stamp) {
    static const char *src[] = { "runtime\\core.c", "runtime\\vdp.c", "runtime\\audio.c", "runtime\\main.c", "runtime\\m68k.h",
                                 "runtime\\vdp.h", "tools\\recomp.py", "tools\\patches_rev00.txt", "tools\\seeds_rev00.txt" };
    unsigned long long st = mtime(stamp);
    for (int i = 0; i < 9; i++) { char p[MAX_PATH]; pth(p, sizeof p, src[i]); if (mtime(p) > st) return 1; }
    return 0;
}

static int need_build(void) {
    char stamp[MAX_PATH], exe[MAX_PATH], want[MAX_PATH + 32], have[MAX_PATH + 32] = "";
    pth(stamp, sizeof stamp, "game\\built.stamp"); pth(exe, sizeof exe, "game\\sonic1.exe");
    if (!exists(stamp) || !exists(exe)) return 1;
    snprintf(want, sizeof want, "%s|%llu", cfg.rom, fsize(cfg.rom));
    FILE *f = fopen(stamp, "rb");
    if (f) { size_t n = fread(have, 1, sizeof have - 1, f); have[n] = 0; fclose(f); }
    if (strcmp(want, have)) return 1;
    return newer_than_stamp(stamp);
}

static DWORD WINAPI worker(LPVOID arg) {
    char a[MAX_PATH], b[MAX_PATH], c[MAX_PATH], cmd[8192], msg[300];
    (void)arg;
    FILE *lf = fopen(logpath, "wb"); if (lf) fclose(lf);
    g_err[0] = 0; g_progress = 0;
    mk("%s\\deps", root); mk("%s\\build", root); mk("%s\\game", root);

    if (fetch("Python", URL_PY, "python.zip", "deps\\python", "deps\\python\\python.exe", 0.00f, 0.08f)) goto bad;
    if (fetch("compiler (clang/mingw)", URL_LLVM, "llvm.zip", "deps", "deps\\" LLVM_DIR "\\bin\\x86_64-w64-mingw32-clang.exe", 0.08f, 0.55f)) goto bad;
    if (fetch("SDL2", URL_SDL, "sdl2.zip", "deps", "deps\\" SDL_DIR "\\lib\\libSDL2.a", 0.55f, 0.60f)) goto bad;

    /* ROM -> C */
    set_phase("Translating your ROM to C"); g_progress = 0.62f;
    pth(a, sizeof a, "deps\\python\\python.exe"); pth(b, sizeof b, "tools"); pth(c, sizeof c, "build\\generated_game.c");
    snprintf(cmd, sizeof cmd, "\"%s\" -I \"%s\\recomp.py\" \"%s\" -o \"%s\" --seeds \"%s\\seeds_rev00.txt\" --patches \"%s\\patches_rev00.txt\"",
             a, b, cfg.rom, c, b, b);
    DeleteFileA(c);
    if (run_cmd(cmd, root) || !exists(c)) { fail("Translating the ROM failed. Is it the 1991 REV00 version? See launcher.log."); goto bad; }

    /* C -> sonic1.exe */
    set_phase("Compiling the game (this takes a minute)"); g_progress = 0.70f;
    char cc[MAX_PATH], sd[MAX_PATH], rt[MAX_PATH], out[MAX_PATH];
    pth(cc, sizeof cc, "deps\\" LLVM_DIR "\\bin\\x86_64-w64-mingw32-clang.exe");
    pth(sd, sizeof sd, "deps\\" SDL_DIR); pth(rt, sizeof rt, "runtime"); pth(out, sizeof out, "game\\sonic1.exe");
    snprintf(cmd, sizeof cmd,
        "\"%s\" -O2 -w -DUSE_SDL -I\"%s\" -I\"%s\\include\" -I\"%s\\include\\SDL2\" -o \"%s\" \"%s\" \"%s\\core.c\" \"%s\\vdp.c\" \"%s\\audio.c\" \"%s\\main.c\" "
        "-L\"%s\\lib\" -lmingw32 -lSDL2main -lSDL2 -lm -mwindows",
        cc, rt, sd, sd, out, c, rt, rt, rt, rt, sd);
    DeleteFileA(out);
    if (run_cmd(cmd, root) || !exists(out)) { fail("Compiling the game failed. See launcher.log for details."); goto bad; }
    snprintf(a, sizeof a, "%s\\bin\\SDL2.dll", sd); pth(b, sizeof b, "game\\SDL2.dll");
    CopyFileA(a, b, FALSE);

    /* remember what this build was made from */
    {
        char stamp[MAX_PATH]; pth(stamp, sizeof stamp, "game\\built.stamp");
        FILE *f = fopen(stamp, "wb");
        if (f) { fprintf(f, "%s|%llu", cfg.rom, fsize(cfg.rom)); fclose(f); }
    }
    g_progress = 1.0f; set_phase("All done");
    InterlockedExchange(&g_state, ST_DONE);
    return 0;
bad:
    snprintf(msg, sizeof msg, "FAILED: %s", g_err); logf_("%s", msg);
    InterlockedExchange(&g_state, ST_FAILED);
    return 1;
}

/* ------------------------------------------------------------------ UI state */
enum { S_MAIN, S_SET, S_SETUP };
static int g_screen = S_MAIN, g_hover = -1;
static ULONGLONG g_t0, g_screen_t0;
static HFONT f_big, f_mid, f_small;
static HDC g_dc; static HBITMAP g_bmp; static unsigned *g_pix;
static char g_note[200] = "";
static HWND g_wnd;

static const char *menu_items[] = { "Start", "Settings", "Rebuild", "Exit" };
static const char *menu_desc[]  = { "Play Sonic the Hedgehog", "Picture shape, window, frame rate and more", "Start setup process again", "Close the launcher" };
#define N_SET 9

static double now_s(void) { return (double)(GetTickCount64() - g_t0) / 1000.0; }
static double screen_s(void) { return (double)(GetTickCount64() - g_screen_t0) / 1000.0; }
static void set_screen(int s) { g_screen = s; g_hover = -1; g_screen_t0 = GetTickCount64(); }

static double ease_out(double t) { if (t < 0) t = 0; if (t > 1) t = 1; t = 1 - t; return 1 - t * t * t; }

static void launch_game(void) {
    char exe[MAX_PATH], dir[MAX_PATH], cmd[2048];
    pth(exe, sizeof exe, "game\\sonic1.exe"); pth(dir, sizeof dir, "game");
    int n = snprintf(cmd, sizeof cmd, "\"%s\"", exe);
    if (cfg.aspect > 0) n += snprintf(cmd + n, sizeof cmd - n, " --aspect %s", aspects[cfg.aspect]);
    if (cfg.maxaspect > 0) n += snprintf(cmd + n, sizeof cmd - n, " --max-aspect %s", maxaspects[cfg.maxaspect]);
    n += snprintf(cmd + n, sizeof cmd - n, " --scale %d --fps %s", cfg.scale + 2, fpsvals[cfg.fps]);
    if (cfg.full) n += snprintf(cmd + n, sizeof cmd - n, " --fullscreen");
    if (cfg.vsync) n += snprintf(cmd + n, sizeof cmd - n, " --vsync");
    if (!cfg.smooth) n += snprintf(cmd + n, sizeof cmd - n, " --no-interp");
    n += snprintf(cmd + n, sizeof cmd - n, " \"%s\"", cfg.rom);
    STARTUPINFOA si; PROCESS_INFORMATION pi; memset(&si, 0, sizeof si); si.cb = sizeof si;
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, dir, &si, &pi)) {
        snprintf(g_note, sizeof g_note, "Could not start the game. Try Rebuild."); set_screen(S_MAIN); return;
    }
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    save_cfg();
    PostQuitMessage(0);
}

static void start_setup(int autolaunch) {
    g_autolaunch = autolaunch;
    g_progress = 0; g_phase[0] = 0; g_err[0] = 0;
    InterlockedExchange(&g_state, ST_WORKING);
    HANDLE h = CreateThread(NULL, 0, worker, NULL, 0, NULL);
    if (h) CloseHandle(h);
    set_screen(S_SETUP);
}

static void do_start(void) {
    if (!rom_ok() && !pick_rom(g_wnd)) { snprintf(g_note, sizeof g_note, "Choose your ROM to continue"); return; }
    if (need_build()) start_setup(1); else launch_game();
}
static void do_rebuild(void) {
    if (!rom_ok() && !pick_rom(g_wnd)) return;
    char stamp[MAX_PATH]; pth(stamp, sizeof stamp, "game\\built.stamp"); DeleteFileA(stamp);
    start_setup(0);
}

static void cyc(int *v, int n, int dir) { *v = ((*v + dir) % n + n) % n; }

static void activate(int i, int dir) {
    if (g_screen == S_MAIN) {
        g_note[0] = 0;
        switch (i) {
        case 0: do_start(); break;
        case 1: set_screen(S_SET); break;
        case 2: do_rebuild(); break;
        case 3: PostQuitMessage(0); break;
        }
    } else if (g_screen == S_SET) {
        switch (i) {
        case 0: pick_rom(g_wnd); break;
        case 1: cyc(&cfg.aspect, N_ASPECT, dir); break;
        case 2: cyc(&cfg.maxaspect, N_MAX, dir); break;
        case 3: cyc(&cfg.scale, N_SCALE, dir); break;
        case 4: cyc(&cfg.fps, N_FPS, dir); break;
        case 5: cfg.full = !cfg.full; break;
        case 6: cfg.vsync = !cfg.vsync; break;
        case 7: cfg.smooth = !cfg.smooth; break;
        case 8: save_cfg(); set_screen(S_MAIN); return;
        }
        save_cfg();
    } else if (g_screen == S_SETUP) {
        if (g_state == ST_FAILED || g_state == ST_DONE) { InterlockedExchange(&g_state, ST_IDLE); set_screen(S_MAIN); }
    }
}

/* ------------------------------------------------------------------ geometry */
static int menu_y(int i) { return 235 + i * 80; }
static int hit(int x, int y) {
    if (g_screen == S_MAIN) {
        for (int i = 0; i < 4; i++) if (x > W - 420 && y >= menu_y(i) - 8 && y < menu_y(i) + 56) return i;
    } else if (g_screen == S_SET) {
        for (int i = 0; i < N_SET; i++) {
            int ry = 118 + i * 44 + (i == 8 ? 10 : 0);
            if (x > 50 && x < W - 50 && y >= ry && y < ry + 40) return i;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------ drawing */
static void paint_bg(double t) {
    int shift = (int)(t * 26.0);
    double sway = 0.05 * sin(t * 0.7);
    const double span = W * 0.55 + H;
    for (int y = 0; y < H; y++) {
        unsigned *row = g_pix + (size_t)y * W;
        for (int x = 0; x < W; x++) {
            double k = (x * 0.55 + y) / span + sway;
            if (k < 0) k = 0; if (k > 1) k = 1;
            int r = (int)(0 + 0 * k), g = (int)(92 + 118 * k), b = 255;
            if ((((x - y + shift) >> 6) & 1) && k > 0.0) { g += 9; r += 4; }   /* slow sliding diagonal bands */
            if (g > 255) g = 255;
            row[x] = ((unsigned)r << 16) | ((unsigned)g << 8) | (unsigned)b;
        }
    }
}
static void brighten(int x0, int y0, int w, int h, int amt) {
    for (int y = y0; y < y0 + h && y < H; y++) {
        if (y < 0) continue;
        for (int x = x0; x < x0 + w && x < W; x++) {
            if (x < 0) continue;
            unsigned p = g_pix[y * W + x];
            int r = ((p >> 16) & 255) + amt, g = ((p >> 8) & 255) + amt, b = (p & 255) + amt;
            if (r > 255) r = 255; if (g > 255) g = 255; if (b > 255) b = 255;
            g_pix[y * W + x] = ((unsigned)r << 16) | ((unsigned)g << 8) | (unsigned)b;
        }
    }
}
static void fillr(int x0, int y0, int w, int h, unsigned col) {
    for (int y = y0; y < y0 + h && y < H; y++) { if (y < 0) continue; for (int x = x0; x < x0 + w && x < W; x++) if (x >= 0) g_pix[y * W + x] = col; }
}

static void text(HFONT f, const char *s, int x, int y, int align, COLORREF c) {
    SelectObject(g_dc, f); SetBkMode(g_dc, TRANSPARENT);
    SIZE sz; GetTextExtentPoint32A(g_dc, s, (int)strlen(s), &sz);
    if (align == 1) x -= sz.cx / 2; else if (align == 2) x -= sz.cx;
    SetTextColor(g_dc, RGB(8, 40, 130)); TextOutA(g_dc, x + 3, y + 3, s, (int)strlen(s));
    SetTextColor(g_dc, c);              TextOutA(g_dc, x, y, s, (int)strlen(s));
}

/* a spinning gold ring, drawn from the sprite frames in ringframes.h (centre cx,cy, radius r in pixels) */
#include "ringframes.h"
static void ring(int cx, int cy, int r, double phase) {
    int fr = ((int)(phase * 1.6)) & 3, mirror = 0, S, sc;
    const unsigned char *src;
    if (r < 20) {                                  /* small ring: full, narrow, edge, narrow (mirrored) */
        static const int seq[4] = { 0, 1, 2, 1 };
        S = 16; sc = (2 * r) / 16; if (sc < 1) sc = 1;
        mirror = (fr == 3); src = ring_small[seq[fr]];
    } else {
        S = 64; sc = (2 * r) / 64; if (sc < 1) sc = 1;
        src = ring_big[fr];
    }
    int x0 = cx - S * sc / 2, y0 = cy - S * sc / 2;
    for (int y = 0; y < S; y++) for (int x = 0; x < S; x++) {
        unsigned char c = src[y * S + (mirror ? S - 1 - x : x)];
        if (!c) continue;
        unsigned col = ring_pal[c];
        for (int dy = 0; dy < sc; dy++) for (int dx = 0; dx < sc; dx++) {
            int px = x0 + x * sc + dx, py = y0 + y * sc + dy;
            if (px >= 0 && px < W && py >= 0 && py < H) g_pix[py * W + px] = col;
        }
    }
}

static void short_path(const char *p, char *out, size_t n) {
    size_t l = strlen(p);
    if (!l) { snprintf(out, n, "Not selected"); return; }
    if (l <= 34) snprintf(out, n, "%s", p); else snprintf(out, n, "...%s", p + l - 31);
}

static void draw_title(double t) {
    ring(78, 74 + (int)(4 * sin(t * 2.4)), 32, t * 3.0);
    text(f_big, "Sonic 1 Recomp", 150, 40, 0, RGB(255, 255, 255));
}

static void draw_main(double t) {
    double st = screen_s();
    draw_title(t);
    for (int i = 0; i < 4; i++) {
        double e = ease_out((st - 0.12 * i) / 0.55);
        int off = (int)((1.0 - e) * 420.0);
        int hov = (g_hover == i);
        int x = W - 150 + off - (hov ? 22 : 0) + (int)(hov ? 4 * sin(t * 9) : 0);
        COLORREF c = hov ? RGB(255, 255, 255) : RGB(205, 232, 255);
        if (hov) {
            SIZE sz; SelectObject(g_dc, f_mid); GetTextExtentPoint32A(g_dc, menu_items[i], (int)strlen(menu_items[i]), &sz);
            ring(x - sz.cx / 2 - 34, menu_y(i) + 22 + (int)(3 * sin(t * 6)), 18, t * 5);
        }
        text(f_mid, menu_items[i], x, menu_y(i), 1, c);
    }
    const char *d = g_note[0] ? g_note : (g_hover >= 0 ? menu_desc[g_hover] : "");
    if (!d[0] && !rom_ok()) d = "Welcome! Press Start and choose your ROM";
    text(f_small, d, 36, H - 62, 0, RGB(255, 255, 255));
    if (!root[0]) text(f_small, "Put this program inside the project folder (the one with tools and runtime).", 36, 190, 0, RGB(255, 220, 160));
}

static void draw_settings(double t) {
    double st = screen_s();
    ring(60, 54, 32, t * 3.0);
    text(f_big, "Settings", 110, 26, 0, RGB(255, 255, 255));
    char rv[80];
    for (int i = 0; i < N_SET; i++) {
        double e = ease_out((st - 0.04 * i) / 0.4);
        int off = (int)((1.0 - e) * 300.0);
        int ry = 118 + i * 44 + (i == 8 ? 10 : 0);
        const char *label = "", *val = "";
        switch (i) {
        case 0: label = "Your ROM"; short_path(cfg.rom, rv, sizeof rv); val = rv; break;
        case 1: label = "Picture shape"; val = aspects[cfg.aspect]; break;
        case 2: label = "Widest shape"; val = maxaspects[cfg.maxaspect]; break;
        case 3: label = "Window size"; val = scales[cfg.scale]; break;
        case 4: label = "Frame limit"; val = fpss[cfg.fps]; break;
        case 5: label = "Fullscreen"; val = cfg.full ? "On" : "Off"; break;
        case 6: label = "V-Sync"; val = cfg.vsync ? "On" : "Off"; break;
        case 7: label = "Smooth motion"; val = cfg.smooth ? "On" : "Off"; break;
        case 8: label = "Back"; val = ""; break;
        }
        if (g_hover == i) brighten(50 + off, ry, W - 100, 40, 22);
        COLORREF c = g_hover == i ? RGB(255, 255, 255) : RGB(205, 232, 255);
        text(f_small, label, 80 + off, ry + 6, 0, c);
        if (val[0]) text(f_small, val, W - 80 + off, ry + 6, 2, c);
    }
    text(f_small, "Click to change, right-click to go back a value", 36, H - 40, 0, RGB(220, 240, 255));
}

static void draw_setup(double t) {
    draw_title(t);
    int cx = W / 2;
    ring(cx, 176, 64, t * 4.0);
    int st = (int)g_state;
    if (st == ST_FAILED) {
        text(f_mid, "Something went wrong", cx, 260, 1, RGB(255, 235, 200));
        char line[400]; snprintf(line, sizeof line, "%s", g_err);
        /* wrap crudely in two lines */
        size_t l = strlen(line);
        if (l > 70) { size_t k = 70; while (k > 0 && line[k] != ' ') k--; if (!k) k = 70; char a[400], b[400]; snprintf(a, sizeof a, "%.*s", (int)k, line); snprintf(b, sizeof b, "%s", line + k + (line[k] == ' ')); text(f_small, a, cx, 330, 1, RGB(255, 255, 255)); text(f_small, b, cx, 366, 1, RGB(255, 255, 255)); }
        else text(f_small, line, cx, 330, 1, RGB(255, 255, 255));
        text(f_small, "Details are in launcher.log - click to go back", cx, 450, 1, RGB(220, 240, 255));
        return;
    }
    if (st == ST_DONE) {
        text(f_mid, "All set!", cx, 260, 1, RGB(255, 255, 255));
        text(f_small, "Click to go back", cx, 450, 1, RGB(220, 240, 255));
        return;
    }
    char ph[200]; snprintf(ph, sizeof ph, "%s", g_phase[0] ? g_phase : "Starting");
    int dots = (int)(t * 3) % 4; size_t l = strlen(ph);
    for (int i = 0; i < dots && l + 1 < sizeof ph; i++) { ph[l++] = '.'; ph[l] = 0; }
    text(f_mid, ph, cx, 255, 1, RGB(255, 255, 255));

    float p = g_progress;
    if (g_dl_total && g_dl_done < g_dl_total && strncmp(g_phase, "Downloading", 11) == 0) {
        char mb[80]; snprintf(mb, sizeof mb, "%.1f / %.1f MB", g_dl_done / 1048576.0, g_dl_total / 1048576.0);
        text(f_small, mb, cx, 385, 1, RGB(220, 240, 255));
    }
    int bx = 192, bw = 640, by = 320, bh = 34;
    fillr(bx - 4, by - 4, bw + 8, bh + 8, 0x00FFFFFF);
    fillr(bx, by, bw, bh, 0x00004CC0);
    int fw = (int)(bw * (p < 0 ? 0 : p > 1 ? 1 : p));
    int shift = (int)(t * 60);
    for (int y = by; y < by + bh; y++) for (int x = bx; x < bx + fw; x++) {
        int band = ((x - (y - by) + shift) >> 4) & 1;
        g_pix[y * W + x] = band ? 0x00FFE060 : 0x00FFC800;
    }
    char pc[16]; snprintf(pc, sizeof pc, "%d%%", (int)(p * 100));
    text(f_small, pc, cx, by + bh + 14, 1, RGB(255, 255, 255));
}

static void render(void) {
    double t = now_s();
    paint_bg(t);
    GdiFlush();
    /* the GDI text and rings go on top of the pixel buffer */
    switch (g_screen) {
    case S_MAIN: draw_main(t); break;
    case S_SET: draw_settings(t); break;
    default: draw_setup(t); break;
    }
}

/* ------------------------------------------------------------------ window */
static HFONT mkfont(int px) {
    return CreateFontA(-px, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                       NONANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, "Sonic Genesis/Mega Drive Font");
}

static void poll_worker(void) {
    if (g_screen != S_SETUP) return;
    if (g_state == ST_DONE && g_autolaunch) { InterlockedExchange(&g_state, ST_IDLE); launch_game(); }
}

/* the picture is W x H and is scaled (letterboxed) into whatever size the window has */
static int view_x, view_y, view_w = W, view_h = H;
static void calc_view(HWND w) {
    RECT rc; GetClientRect(w, &rc);
    int cw = rc.right, ch = rc.bottom;
    if (cw < 1 || ch < 1) { view_x = view_y = 0; view_w = W; view_h = H; return; }
    if ((long long)cw * H >= (long long)ch * W) { view_h = ch; view_w = (int)((long long)ch * W / H); }
    else { view_w = cw; view_h = (int)((long long)cw * H / W); }
    view_x = (cw - view_w) / 2; view_y = (ch - view_h) / 2;
}
static int map_x(int mx) { return view_w ? (int)((long long)(mx - view_x) * W / view_w) : -1; }
static int map_y(int my) { return view_h ? (int)((long long)(my - view_y) * H / view_h) : -1; }

static int g_full;
static WINDOWPLACEMENT g_wp;
static DWORD g_winstyle;
static void toggle_fullscreen(HWND w) {
    if (!g_full) {
        MONITORINFO mi; mi.cbSize = sizeof mi;
        g_wp.length = sizeof g_wp; GetWindowPlacement(w, &g_wp);
        g_winstyle = (DWORD)GetWindowLongA(w, GWL_STYLE);
        if (GetMonitorInfoA(MonitorFromWindow(w, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            SetWindowLongA(w, GWL_STYLE, (LONG)(g_winstyle & ~(WS_CAPTION | WS_THICKFRAME)));
            SetWindowPos(w, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            g_full = 1;
        }
    } else {
        SetWindowLongA(w, GWL_STYLE, (LONG)g_winstyle);
        SetWindowPlacement(w, &g_wp);
        SetWindowPos(w, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        g_full = 0;
    }
    calc_view(w);
}

/* ---- controllers: XInput pads (Xbox & compatible) plus any other game controller through the classic joystick API */
enum { B_UP = 1, B_DOWN = 2, B_LEFT = 4, B_RIGHT = 8, B_OK = 16, B_BACK = 32 };
typedef DWORD (WINAPI *XGetState_t)(DWORD, XINPUT_STATE *);
static XGetState_t xget; static int xtried;
static unsigned pad_prev; static ULONGLONG pad_next[6]; static int joy_present[4]; static int joy_scan; static int joy_ok_bit[4] = { 1, 1, 1, 1 };

static unsigned read_pads(void) {
    unsigned b = 0;
    if (!xtried) {
        xtried = 1;
        HMODULE m = LoadLibraryA("xinput1_4.dll"); if (!m) m = LoadLibraryA("xinput9_1_0.dll"); if (!m) m = LoadLibraryA("xinput1_3.dll");
        if (m) xget = (XGetState_t)GetProcAddress(m, "XInputGetState");
    }
    if (xget) for (DWORD i = 0; i < 4; i++) {
        XINPUT_STATE s; memset(&s, 0, sizeof s);
        if (xget(i, &s) != ERROR_SUCCESS) continue;
        WORD wb = s.Gamepad.wButtons; SHORT lx = s.Gamepad.sThumbLX, ly = s.Gamepad.sThumbLY;
        if ((wb & 0x0001) || ly > 16000) b |= B_UP;
        if ((wb & 0x0002) || ly < -16000) b |= B_DOWN;
        if ((wb & 0x0004) || lx < -16000) b |= B_LEFT;
        if ((wb & 0x0008) || lx > 16000) b |= B_RIGHT;
        if (wb & (0x1000 | 0x0010)) b |= B_OK;     /* A, Start */
        if (wb & (0x2000 | 0x0020)) b |= B_BACK;   /* B, Back */
    }
    if (++joy_scan >= 120 || joy_scan == 1) {      /* look for plugged-in controllers now and then */
        joy_scan = 1;
        for (int i = 0; i < 4; i++) { JOYINFOEX ji; ji.dwSize = sizeof ji; ji.dwFlags = JOY_RETURNALL; joy_present[i] = joyGetPosEx(i, &ji) == JOYERR_NOERROR;
            if (joy_present[i]) {   /* Sony and Nintendo pads put the confirm button (Cross / A) second */
                JOYCAPSA cp; memset(&cp, 0, sizeof cp);
                int sony = joyGetDevCapsA(i, &cp, sizeof cp) == JOYERR_NOERROR && (cp.wMid == 0x054C || cp.wMid == 0x057E);
                joy_ok_bit[i] = sony ? 2 : 1;
            }
        }
    }
    for (int i = 0; i < 4; i++) {
        if (!joy_present[i]) continue;
        JOYINFOEX ji; memset(&ji, 0, sizeof ji); ji.dwSize = sizeof ji; ji.dwFlags = JOY_RETURNALL;
        if (joyGetPosEx(i, &ji) != JOYERR_NOERROR) { joy_present[i] = 0; continue; }
        if (ji.dwXpos < 16384) b |= B_LEFT;  if (ji.dwXpos > 49152) b |= B_RIGHT;
        if (ji.dwYpos < 16384) b |= B_UP;    if (ji.dwYpos > 49152) b |= B_DOWN;
        if ((ji.dwPOV & 0xFFFF) != 0xFFFF) {
            DWORD p = ji.dwPOV & 0xFFFF;
            if (p >= 31500 || p <= 4500) b |= B_UP;
            if (p >= 4500 && p <= 13500) b |= B_RIGHT;
            if (p >= 13500 && p <= 22500) b |= B_DOWN;
            if (p >= 22500 && p <= 31500) b |= B_LEFT;
        }
        { DWORD okb = (DWORD)joy_ok_bit[i], bkb = okb == 1 ? 2u : (okb == 2 ? 4u : 2u);   /* Xbox-style: A, B; Sony/Nintendo: Cross/A, Circle/B */
          if (ji.dwButtons & okb) b |= B_OK;
          if (ji.dwButtons & bkb) b |= B_BACK; }
        if (ji.dwButtons & 0x200) b |= B_OK;     /* a common Start position */
    }
    return b;
}

static void poll_pads(HWND w) {
    unsigned b = read_pads(); ULONGLONG now = GetTickCount64();
    static const WPARAM keys[6] = { VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, VK_RETURN, VK_ESCAPE };
    for (int i = 0; i < 6; i++) {
        unsigned bit = 1u << i;
        if (i == 5 && g_screen == S_MAIN) continue;   /* a controller's back button never closes the launcher */
        if (!(b & bit)) { pad_next[i] = 0; continue; }
        int repeat = i < 4;                         /* directions repeat while held */
        if (!(pad_prev & bit)) { PostMessageA(w, WM_KEYDOWN, keys[i], 0); pad_next[i] = now + 380; }
        else if (repeat && now >= pad_next[i]) { PostMessageA(w, WM_KEYDOWN, keys[i], 0); pad_next[i] = now + 110; }
    }
    pad_prev = b;
}

static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_CREATE: {
        g_wnd = w;
        char fp[MAX_PATH]; pth(fp, sizeof fp, "launcher\\assets\\font.ttf");
        if (root[0]) AddFontResourceExA(fp, FR_PRIVATE, 0);
        f_big = mkfont(48); f_mid = mkfont(40); f_small = mkfont(26);
        BITMAPINFO bi; memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        HDC sd = GetDC(w);
        g_dc = CreateCompatibleDC(sd);
        g_bmp = CreateDIBSection(sd, &bi, DIB_RGB_COLORS, (void **)&g_pix, NULL, 0);
        ReleaseDC(w, sd);
        SelectObject(g_dc, g_bmp);
        SetTimer(w, 1, 16, NULL);
        return 0; }
    case WM_TIMER: poll_worker(); poll_pads(w); InvalidateRect(w, NULL, FALSE); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(w, &ps);
        if (g_pix) {
            render();
            calc_view(w);
            RECT rc; GetClientRect(w, &rc);
            if (view_x > 0 || view_y > 0) {       /* letterbox bars */
                HBRUSH br = CreateSolidBrush(RGB(0, 70, 190));
                RECT a = { 0, 0, view_x, rc.bottom }, b = { view_x + view_w, 0, rc.right, rc.bottom };
                RECT c = { 0, 0, rc.right, view_y }, d = { 0, view_y + view_h, rc.right, rc.bottom };
                FillRect(dc, &a, br); FillRect(dc, &b, br); FillRect(dc, &c, br); FillRect(dc, &d, br);
                DeleteObject(br);
            }
            if (view_w == W && view_h == H) BitBlt(dc, view_x, view_y, W, H, g_dc, 0, 0, SRCCOPY);
            else { SetStretchBltMode(dc, COLORONCOLOR); StretchBlt(dc, view_x, view_y, view_w, view_h, g_dc, 0, 0, W, H, SRCCOPY); }
        }
        EndPaint(w, &ps); return 0; }
    case WM_MOUSEMOVE: g_hover = hit(map_x((short)LOWORD(lp)), map_y((short)HIWORD(lp))); return 0;
    case WM_SIZE: calc_view(w); return 0;
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: {
        int i = hit(map_x((short)LOWORD(lp)), map_y((short)HIWORD(lp)));
        if (g_screen == S_SETUP) activate(0, 1); else if (i >= 0) activate(i, m == WM_LBUTTONDOWN ? 1 : -1);
        return 0; }
    case WM_SYSKEYDOWN:
        if (wp == VK_RETURN) { toggle_fullscreen(w); return 0; }
        break;
    case WM_KEYDOWN: {
        if (wp == VK_F11) { toggle_fullscreen(w); return 0; }
        if (wp == VK_ESCAPE && g_full && g_screen != S_SET) { toggle_fullscreen(w); return 0; }
        int n = g_screen == S_MAIN ? 4 : g_screen == S_SET ? N_SET : 0;
        if (wp == VK_DOWN && n) g_hover = (g_hover + 1 + n) % n;
        else if (wp == VK_UP && n) g_hover = g_hover <= 0 ? n - 1 : g_hover - 1;
        else if (wp == VK_RETURN || wp == VK_SPACE || wp == VK_RIGHT) { if (g_screen == S_SETUP) activate(0, 1); else if (g_hover >= 0) activate(g_hover, 1); }
        else if (wp == VK_LEFT && g_screen == S_SET && g_hover >= 0) activate(g_hover, -1);
        else if (wp == VK_ESCAPE) { if (g_screen == S_SET) { save_cfg(); set_screen(S_MAIN); } else if (g_screen == S_MAIN) PostQuitMessage(0); else if (g_state != ST_WORKING) activate(0, 1); }
        return 0; }
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcA(w, m, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmdline, int show) {
    (void)prev; (void)cmdline; (void)show;
    SetProcessDPIAware();
    if (find_root()) {
        snprintf(ini, sizeof ini, "%s\\launcher.ini", root);
        snprintf(logpath, sizeof logpath, "%s\\launcher.log", root);
        load_cfg();
        if (!rom_ok()) find_rom();
    } else {
        root[0] = 0; snprintf(ini, sizeof ini, "launcher.ini"); snprintf(logpath, sizeof logpath, "launcher.log");
    }
    g_t0 = g_screen_t0 = GetTickCount64();
    WNDCLASSA wc; memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = proc; wc.hInstance = inst; wc.lpszClassName = "S1RecompLauncher";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.style = CS_HREDRAW | CS_VREDRAW; wc.hIcon = LoadIcon(inst, MAKEINTRESOURCE(1)); if (!wc.hIcon) wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    RegisterClassA(&wc);
    DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    RECT r = { 0, 0, W, H }; AdjustWindowRect(&r, style, FALSE);
    HWND w = CreateWindowA("S1RecompLauncher", "Sonic 1 Recomp", style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, inst, NULL);
    if (!w) return 1;
    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageA(&msg); }
    return 0;
}
