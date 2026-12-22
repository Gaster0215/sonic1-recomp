/* Front end: ROM loading, headless mode (PPM dumps) and the SDL2 window */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "m68k.h"
#include "host.h"
#include "audio.h"

#ifdef USE_SDL
#if defined(__has_include)
#  if __has_include(<SDL2/SDL.h>)
#    include <SDL2/SDL.h>
#  else
#    include <SDL.h>
#  endif
#else
#  include <SDL2/SDL.h>
#endif
#endif

#define BASE_H 224
static int max_w = 796;            /* widest picture (--max-aspect, default 32:9): sizes the wide planes */
static float disp_aspect = 320.0f / 224.0f;   /* aspect the picture is stretched to on screen */
static const struct { const char *name; float a; } presets[] = {
    { "auto", 0 }, { "4:3", 4.0f / 3 }, { "5:4", 5.0f / 4 }, { "1:1", 1.0f }, { "3:2", 3.0f / 2 },
    { "16:10", 16.0f / 10 }, { "5:3", 5.0f / 3 }, { "16:9", 16.0f / 9 }, { "18:9", 2.0f }, { "19.5:9", 19.5f / 9 },
    { "20:9", 20.0f / 9 }, { "21:9", 21.0f / 9 }, { "24:10", 2.4f }, { "32:9", 32.0f / 9 } };
#define NPRESET ((int)(sizeof presets / sizeof presets[0]))
static int preset_i;               /* index of the active preset, -1 = custom --aspect */
static float parse_aspect(const char *s) {   /* "16:9", "19.5:9" or "1.78" */
    char *e; double n = strtod(s, &e), d = 1;
    if (e == s) return 0;
    if (*e == ':' || *e == '/' || *e == 'x') d = strtod(e + 1, NULL);
    return d > 0 ? (float)(n / d) : 0;
}

static Snapshot *prev_s, *cur_s;
static int opt_nointerp;
static int headless, max_ticks, opt_fps = 0, opt_vsync = 0, opt_scale = 3, opt_fullscreen = 0;
static float opt_aspect = 0;       /* 0 = follow window */
static int dump_ticks[8192], ndump;
static struct { int tick; int buttons; } script[256];
static int nscript;
static struct { int tick; uint32_t addr; int val; } pokes[32];
static int npoke;
static const char *dump_prefix = "frame";
static int fixed_w = 0, opt_mute = 0;
static float dump_alpha = 1.0f;

static int16_t *wav_buf; static size_t wav_n, wav_cap; static const char *wav_path;
static void wav_sink(const int16_t *lr, int frames) {
    if (wav_n + frames > wav_cap) { wav_cap = (wav_cap + frames) * 2; wav_buf = (int16_t *)realloc(wav_buf, wav_cap * 4); }
    memcpy(wav_buf + wav_n * 2, lr, (size_t)frames * 4);
    wav_n += frames;
}
static void wav_write(void) {
    if (!wav_path || !wav_buf) return;
    FILE *f = fopen(wav_path, "wb");
    if (!f) return;
    uint32_t data = (uint32_t)(wav_n * 4), rate = AUDIO_RATE, br = rate * 4, v;
    uint16_t s;
    fwrite("RIFF", 1, 4, f); v = 36 + data; fwrite(&v, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
    v = 16; fwrite(&v, 4, 1, f); s = 1; fwrite(&s, 2, 1, f); s = 2; fwrite(&s, 2, 1, f);
    fwrite(&rate, 4, 1, f); fwrite(&br, 4, 1, f); s = 4; fwrite(&s, 2, 1, f); s = 16; fwrite(&s, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f); fwrite(wav_buf, 1, data, f);
    fclose(f);
}

static void write_ppm(const char *name, const uint32_t *px, int w, int h) {
    FILE *f = fopen(name, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++) {
        uint8_t c[3] = { (px[i] >> 16) & 255, (px[i] >> 8) & 255, px[i] & 255 };
        fwrite(c, 1, 3, f);
    }
    fclose(f);
}

#ifdef USE_SDL
static SDL_Window *win;
static SDL_Renderer *ren;
static SDL_Texture *tex;
static int tex_w;
static uint32_t *pix;
static double seg_end;
static long presents;
static SDL_GameController *pad;
static uint32_t adev;
#define RING 16384
static int16_t ring[RING * 2];
static volatile int rhead, rtail;
static int dev_ch = 2;
static void audio_cb(void *ud, uint8_t *stream, int len) {
    int16_t *o = (int16_t *)stream;
    int frames = len / (2 * dev_ch);
    for (int i = 0; i < frames; i++) {
        int16_t l = 0, r = 0;
        if (rtail != rhead) { l = ring[2 * rtail]; r = ring[2 * rtail + 1]; rtail = (rtail + 1) & (RING - 1); }
        for (int c = 0; c < dev_ch; c++) o[i * dev_ch + c] = (c == 0) ? l : (c == 1) ? r : 0;
    }
}
static int dev_rate = 48000;
static double rs_pos, rs_step;
static int16_t rs_prev[2];
static void sdl_sink(const int16_t *lr, int frames) {
    /* resample 53267 Hz -> device rate (linear) and queue */
    SDL_LockAudioDevice(adev);
    for (int i = 0; i < frames; i++) {
        int16_t cur[2] = { lr[2 * i], lr[2 * i + 1] };
        while (rs_pos < 1.0) {
            int nh = (rhead + 1) & (RING - 1);
            if (nh == rtail) { rs_pos = 1.0; break; }
            for (int c = 0; c < 2; c++) ring[2 * rhead + c] = (int16_t)(rs_prev[c] + (cur[c] - rs_prev[c]) * rs_pos);
            rhead = nh;
            rs_pos += rs_step;
        }
        rs_pos -= 1.0;
        rs_prev[0] = cur[0]; rs_prev[1] = cur[1];
    }
    SDL_UnlockAudioDevice(adev);
}

static double now_s(void) { return (double)SDL_GetPerformanceCounter() / (double)SDL_GetPerformanceFrequency(); }

/* picture width in pixels (height is always 224) and the aspect it is shown with.
 * Wider than 10:7 shows more of the level; narrower than that cannot show more, so the
 * 320 px picture is stretched (like a Mega Drive on a 4:3 TV) when an aspect was forced. */
static int pick_width(void) {
    if (fixed_w) { disp_aspect = (float)fixed_w / BASE_H; return fixed_w; }
    int ww, wh;
    SDL_GetRendererOutputSize(ren, &ww, &wh);
    float asp = opt_aspect > 0 ? opt_aspect : (float)ww / (float)(wh ? wh : 1);
    int w = (int)(BASE_H * asp + 0.5f);
    if (w < 320) { w = 320; disp_aspect = opt_aspect > 0 ? asp : 320.0f / BASE_H; }
    else {
        if (w > max_w) w = max_w;
        w &= ~1;
        disp_aspect = (float)w / BASE_H;
    }
    return w & ~1;
}
static void set_title(void) {
    char t[96];
    snprintf(t, sizeof t, "Sonic the Hedgehog  [aspect: %s, A = change]", opt_aspect > 0 ? (preset_i >= 0 ? presets[preset_i].name : "custom") : "auto");
    SDL_SetWindowTitle(win, t);
}

static void update_pad(void) {
    const uint8_t *k = SDL_GetKeyboardState(NULL);
    uint8_t b = 0;
    if (k[SDL_SCANCODE_UP]) b |= 1;
    if (k[SDL_SCANCODE_DOWN]) b |= 2;
    if (k[SDL_SCANCODE_LEFT]) b |= 4;
    if (k[SDL_SCANCODE_RIGHT]) b |= 8;
    if (k[SDL_SCANCODE_X]) b |= 0x10;       /* B */
    if (k[SDL_SCANCODE_C]) b |= 0x20;       /* C */
    if (k[SDL_SCANCODE_Z]) b |= 0x40;       /* A */
    if (k[SDL_SCANCODE_RETURN]) b |= 0x80;  /* Start */
    if (pad) {
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_UP)) b |= 1;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_DOWN)) b |= 2;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_LEFT)) b |= 4;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) b |= 8;
        int ax = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX);
        int ay = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY);
        if (ax < -12000) b |= 4;
        if (ax > 12000) b |= 8;
        if (ay < -12000) b |= 1;
        if (ay > 12000) b |= 2;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_X)) b |= 0x10;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_B)) b |= 0x20;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_A)) b |= 0x40;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_START)) b |= 0x80;
    }
    pad_buttons[0] = b;
}

static void present(float alpha) {
    int w = pick_width();
    view_ex = (w - 320) / 2;
    wide_cull = view_ex + 8;
    if (w != tex_w) {
        if (tex) SDL_DestroyTexture(tex);
        free(pix);
        tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, w, BASE_H);
        pix = (uint32_t *)malloc((size_t)w * BASE_H * 4);
        tex_w = w;
    }
    if (opt_nointerp) alpha = 1.0f;
    render_frame(prev_s, cur_s, alpha, pix, w, BASE_H);
    SDL_UpdateTexture(tex, NULL, pix, w * 4);
    int ow, oh;
    SDL_GetRendererOutputSize(ren, &ow, &oh);
    SDL_Rect dst;
    float pa = disp_aspect, wa = (float)ow / oh;
    if (wa > pa) { dst.h = oh; dst.w = (int)(oh * pa); } else { dst.w = ow; dst.h = (int)(ow / pa); }
    dst.x = (ow - dst.w) / 2; dst.y = (oh - dst.h) / 2;
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
    SDL_RenderClear(ren);
    SDL_RenderCopy(ren, tex, NULL, &dst);
    SDL_RenderPresent(ren);
    presents++;
}

static void sdl_frame(void) {
    const double period = 1.0 / 60.0988;
    double t = now_s();
    double seg_start = seg_end;
    if (seg_start == 0 || t - seg_start > 0.25) seg_start = t;
    seg_end = seg_start + period;
    double last = 0;
    for (;;) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) { cpu_quit(); return; }
            if (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_ESCAPE) { cpu_quit(); return; }
            if (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_a && !e.key.repeat) {
                preset_i = (preset_i + 1) % NPRESET;               /* cycle the aspect ratio presets */
                opt_aspect = presets[preset_i].a;
                set_title();
            }
            if (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_F11) {
                opt_fullscreen = !opt_fullscreen;
                SDL_SetWindowFullscreen(win, opt_fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
            }
            if (e.type == SDL_CONTROLLERDEVICEADDED && !pad) pad = SDL_GameControllerOpen(e.cdevice.which);
        }
        update_pad();
        t = now_s();
        if (t >= seg_end) break;
        float alpha = (float)((t - seg_start) / period);
        if (alpha > 1) alpha = 1;
        if (opt_fps > 0 && t - last < 1.0 / opt_fps) {
            double wait = 1.0 / opt_fps - (t - last);
            if (wait > 0.002) SDL_Delay((uint32_t)(wait * 1000) - 1);
            continue;
        }
        last = t;
        present(alpha);
    }
    present(1.0f);
}
#endif

void host_frame(Snapshot *s) {
    audio_frame();
    prev_s = cur_s ? cur_s : s;
    cur_s = s;
    if (headless) {
        if (getenv("S1_TRACE") && tick_count % 20 == 0) {
            const LineState *L = &s->f.line[100];
            {extern uint32_t dbg_pc; printf("pc=%06X ", dbg_pc);} printf("tick %d mode=%02X reg1=%02X cram0..3=%03X %03X %03X %03X vramnz=", (int)tick_count, ram[0xF600], L->reg[1], L->cram[0], L->cram[1], L->cram[2], L->cram[3]);
            int nz = 0; for (int i = 0; i < 65536; i++) nz += s->f.vram[i] != 0; printf("%d\n", nz);
        }
        for (int i = 0; i < nscript; i++)
            if (script[i].tick <= (int)tick_count) pad_buttons[0] = (uint8_t)script[i].buttons;
        for (int i = 0; i < npoke; i++) if (pokes[i].tick == (int)tick_count) ram[pokes[i].addr & 0xFFFF] = (uint8_t)pokes[i].val;
        for (int i = 0; i < ndump; i++) {
            if (dump_ticks[i] == (int)tick_count) {
                int w = fixed_w ? fixed_w : 320;
                wide_cull = (w - 320) / 2 + 8;
                static uint32_t buf[1024 * 240];
                view_ex = (w - 320) / 2;
                render_frame(prev_s, cur_s, dump_alpha, buf, w, BASE_H);
                char name[256];
                snprintf(name, sizeof name, "%s_%05d.ppm", dump_prefix, (int)tick_count);
                write_ppm(name, buf, w, BASE_H);
            }
        }
        if (max_ticks && (int)tick_count >= max_ticks) cpu_quit();
        return;
    }
#ifdef USE_SDL
    sdl_frame();
    if (max_ticks && (int)tick_count >= max_ticks) cpu_quit();
#endif
}

static void usage(void) {
    printf("usage: sonic1 [options] rom.bin\n"
           "  --fps N        render frame-rate cap (0 = unlimited, default)\n"
           "  --vsync        sync presentation to the display\n"
           "  --no-interp    draw only real 60 Hz game frames (no in-between frames)\n"
           "  --aspect W:H   force a picture aspect ratio, e.g. 16:9, 21:9, 19.5:9, 32:9 (default: follow window;\n"
           "                 press A in the game to cycle 4:3 5:4 1:1 3:2 16:10 5:3 16:9 18:9 19.5:9 20:9 21:9 24:10 32:9)\n"
           "  --max-aspect W:H  widest aspect the game prepares level graphics for (default 32:9)\n"
           "  --scale N      initial window scale (default 3)\n"
           "  --fullscreen\n"
           "  --headless --ticks N --dump T[,T..] --width W --input 'tick:mask,...' --prefix P\n");
}

int main(int argc, char **argv) {
    const char *rom_path = NULL;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--headless")) headless = 1;
        else if (!strcmp(a, "--ticks") && i + 1 < argc) max_ticks = atoi(argv[++i]);
        else if (!strcmp(a, "--fps") && i + 1 < argc) opt_fps = atoi(argv[++i]);
        else if (!strcmp(a, "--vsync")) opt_vsync = 1;
        else if (!strcmp(a, "--no-interp")) opt_nointerp = 1;
        else if (!strcmp(a, "--scale") && i + 1 < argc) opt_scale = atoi(argv[++i]);
        else if (!strcmp(a, "--fullscreen")) opt_fullscreen = 1;
        else if (!strcmp(a, "--width") && i + 1 < argc) fixed_w = atoi(argv[++i]) & ~1;
        else if (!strcmp(a, "--poke") && i + 1 < argc) {          /* tick:addr:val (test aid) */
            int t, v; unsigned ad;
            if (sscanf(argv[++i], "%d:%x:%x", &t, &ad, &v) == 3 && npoke < 32) { pokes[npoke].tick = t; pokes[npoke].addr = ad; pokes[npoke].val = v; npoke++; }
        }
        else if (!strcmp(a, "--wav") && i + 1 < argc) wav_path = argv[++i];
        else if (!strcmp(a, "--mute")) opt_mute = 1;
        else if (!strcmp(a, "--alpha") && i + 1 < argc) dump_alpha = (float)atof(argv[++i]);
        else if (!strcmp(a, "--prefix") && i + 1 < argc) dump_prefix = argv[++i];
        else if (!strcmp(a, "--aspect") && i + 1 < argc) {
            const char *v = argv[++i];
            opt_aspect = strcmp(v, "auto") ? parse_aspect(v) : 0;
            preset_i = -1;
            for (int k = 0; k < NPRESET; k++) if (!strcmp(v, presets[k].name)) preset_i = k;
        } else if (!strcmp(a, "--max-aspect") && i + 1 < argc) {
            float m = parse_aspect(argv[++i]);
            if (m >= 320.0f / 224) max_w = (int)(BASE_H * m + 0.5f) & ~1;
        } else if (!strcmp(a, "--dump") && i + 1 < argc) {
            char *s = argv[++i], *tok = strtok(s, ",");
            while (tok && ndump < 8192) { dump_ticks[ndump++] = atoi(tok); tok = strtok(NULL, ","); }
        } else if (!strcmp(a, "--input") && i + 1 < argc) {
            char *s = argv[++i], *tok = strtok(s, ",");
            while (tok && nscript < 256) {
                int t, m;
                if (sscanf(tok, "%d:%x", &t, &m) == 2) { script[nscript].tick = t; script[nscript].buttons = m; nscript++; }
                tok = strtok(NULL, ",");
            }
        } else if (a[0] == '-') { usage(); return 1; }
        else rom_path = a;
    }
    if (!rom_path) { usage(); return 1; }
    if (fixed_w > max_w) max_w = fixed_w;
    {   /* wide level planes / object window sized for the widest picture */
        int ex_max = (max_w - 320) / 2;
        wide_ext = ((ex_max + 15) / 16) * 16 + 16;
        if (wide_ext > 336) wide_ext = 336;               /* 62 blocks must fit the 1024 px plane */
        opl_ext = ex_max > 112 ? 128 : 0;
        ss_xext = ex_max + 16;
        if (max_w > 320) {                                  /* more sprites, bigger special stage grid */
            sprites_max = 120;
            ss_m = (int)ceil(2.0 * hypot(max_w / 2.0, 112.0) / 24.0) + 2;
            if (ss_m & 1) ss_m++;                           /* even, so the grid stays centred */
            if (ss_m < 16) ss_m = 16;
            if (ss_m > 46) ss_m = 46;                       /* 46*46*4 bytes fit the free RAM behind the matrix */
        }
        wide_cull = (fixed_w ? (fixed_w - 320) / 2 : 0) + 8;
    }
    FILE *f = fopen(rom_path, "rb");
    if (!f) { perror(rom_path); return 1; }
    rom = (uint8_t *)calloc(1, 0x400000 + 16);
    rom_size = (uint32_t)fread(rom, 1, 0x400000, f);
    fclose(f);
    if (rom_size < 0x200 || memcmp(rom + 0x100, "SEGA", 4)) { fprintf(stderr, "not a Mega Drive ROM\n"); return 1; }
    vdp_init();
    audio_init();
    if (wav_path) audio_sink = wav_sink;
#ifdef USE_SDL
    if (!headless) {
        SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
        if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) < 0) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); return 1; }
        win = SDL_CreateWindow("Sonic the Hedgehog (recompiled)", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                               320 * opt_scale, BASE_H * opt_scale, SDL_WINDOW_RESIZABLE | (opt_fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0));
        ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | (opt_vsync ? SDL_RENDERER_PRESENTVSYNC : 0));
        if (!ren) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
        if (!ren) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); return 1; }
        set_title();
        if (!opt_mute) {
            SDL_AudioSpec want, have;
            memset(&want, 0, sizeof want);
            want.freq = 48000; want.format = AUDIO_S16SYS; want.channels = 2; want.samples = 512; want.callback = audio_cb;
            adev = SDL_OpenAudioDevice(NULL, 0, &want, &have, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
            if (adev && have.channels >= 1 && have.channels <= 8 && have.format == AUDIO_S16SYS) {
                dev_rate = have.freq; dev_ch = have.channels; rs_step = (double)AUDIO_RATE / dev_rate;
                printf("audio: device opened, %d Hz, %d ch\n", dev_rate, dev_ch);
                audio_sink = sdl_sink; SDL_PauseAudioDevice(adev, 0);
            }
            else if (adev) fprintf(stderr, "audio: unsupported device format (%d ch, fmt %x)\n", have.channels, have.format);
            else fprintf(stderr, "SDL audio: %s (continuing without sound)\n", SDL_GetError());
        }
    }
#else
    if (!headless) { fprintf(stderr, "built without SDL2: use --headless\n"); return 1; }
#endif
    double t0 = 0;
#ifdef USE_SDL
    t0 = headless ? 0 : now_s();
#endif
    cpu_run();
    wav_write();
#ifdef USE_SDL
    if (!headless && max_ticks) printf("%ld frames presented in %.2f s (%.0f fps) for %d logic ticks\n", presents, now_s() - t0, presents / (now_s() - t0), max_ticks);
#endif
    return 0;
}
