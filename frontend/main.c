/* Minimal SDL2 frontend for clownmdemu-core.
   Usage: megadrive [rom.bin|md|gen]  (no argument: welcome screen / ROM browser) */

#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <spawn.h>
#include <SDL_image.h>

#include "../source/clownmdemu.h"

extern char **environ;

#define MAX_ROM_BYTES (8u * 1024u * 1024u)
#define OUT_RATE 48000
#define MAX_W 320
#define MAX_H 480

static ClownMDEmu emu;       /* Large; keep off the stack. */
static ClownMDEmu_Callbacks callbacks;

static Uint32 palette[3 * 64];
static Uint32 framebuffer[MAX_W * MAX_H];
static unsigned screen_w = 320, screen_h = 224;

static cc_bool keys_down[CLOWNMDEMU_BUTTON_MAX];

/* ---- Audio: collect native-rate samples per frame, resample to OUT_RATE ---- */
#define FM_BUF_FRAMES 4096
#define PSG_BUF_FRAMES 16384
static cc_s16l fm_buf[FM_BUF_FRAMES * 2];
static cc_s16l psg_buf[PSG_BUF_FRAMES];
static size_t fm_count, psg_count;
static double fm_phase, psg_phase;
static SDL_AudioDeviceID audio_dev;

static void cb_colour(void *ud, cc_u16f index, cc_u16f c)
{
	Uint32 r = (c & 0xF) * 17, g = ((c >> 4) & 0xF) * 17, b = ((c >> 8) & 0xF) * 17;
	(void)ud;
	if (index < sizeof(palette) / sizeof(palette[0]))
		palette[index] = 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void cb_scanline(void *ud, cc_u16f line, const cc_u8l *px, cc_u16f left, cc_u16f right, cc_u16f w, cc_u16f h)
{
	cc_u16f x;
	(void)ud;
	if (w > MAX_W || h > MAX_H || line >= MAX_H) return;
	if (right > w) right = w;
	screen_w = w; screen_h = h;
	for (x = left; x < right; ++x)
		framebuffer[line * MAX_W + x] = palette[px[x] % (3 * 64)];
}

static cc_bool cb_input(void *ud, cc_u8f player, ClownMDEmu_Button b)
{
	(void)ud;
	return player == 0 && keys_down[b];
}

static void cb_fm(void *ud, ClownMDEmu *e, size_t n, void (*gen)(ClownMDEmu *, cc_s16l *, size_t))
{
	(void)ud;
	if (n > FM_BUF_FRAMES - fm_count) n = FM_BUF_FRAMES - fm_count; /* Drop overflow rather than corrupt memory. */
	if (n) { gen(e, &fm_buf[fm_count * 2], n); fm_count += n; }
}

static void cb_psg(void *ud, ClownMDEmu *e, size_t n, void (*gen)(ClownMDEmu *, cc_s16l *, size_t))
{
	(void)ud;
	if (n > PSG_BUF_FRAMES - psg_count) n = PSG_BUF_FRAMES - psg_count;
	if (n) { gen(e, &psg_buf[psg_count], n); psg_count += n; }
}

static void cb_noaudio(void *ud, ClownMDEmu *e, size_t n, void (*gen)(ClownMDEmu *, cc_s16l *, size_t))
{ (void)ud; (void)e; (void)n; (void)gen; }

static void cb_cd_seeked(void *ud, cc_u32f s) { (void)ud; (void)s; }
static void cb_cd_read(void *ud, cc_u16l *b) { (void)ud; (void)b; }
static cc_bool cb_cd_track(void *ud, cc_u16f t, ClownMDEmu_CDDAMode m) { (void)ud; (void)t; (void)m; return cc_false; }
static size_t cb_cd_audio(void *ud, cc_s16l *b, size_t n) { (void)ud; (void)b; (void)n; return 0; }
static cc_bool cb_sf_r(void *ud, const char *f) { (void)ud; (void)f; return cc_false; }
static cc_s16f cb_sf_read(void *ud) { (void)ud; return -1; }
static void cb_sf_written(void *ud, cc_u8f b) { (void)ud; (void)b; }
static void cb_sf_closed(void *ud) { (void)ud; }
static cc_bool cb_sf_size(void *ud, const char *f, size_t *s) { (void)ud; (void)f; (void)s; return cc_false; }

static int clamp16(int v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : v; }

/* Box-free linear resample of this frame's FM+PSG into OUT_RATE stereo, then queue it. */
static void flush_audio(void)
{
	const double fm_step = (double)CLOWNMDEMU_FM_SAMPLE_RATE_NTSC / OUT_RATE;
	const double psg_step = (double)CLOWNMDEMU_PSG_SAMPLE_RATE_NTSC / OUT_RATE;
	static Sint16 out[OUT_RATE / 30 * 2];
	size_t n = 0;

	while (n < sizeof(out) / sizeof(out[0]) / 2)
	{
		size_t fi = (size_t)fm_phase, pi = (size_t)psg_phase;
		int l, r, p;
		if (fi + 1 >= fm_count || pi + 1 >= psg_count) break;
		{
			double ff = fm_phase - (double)fi, pf = psg_phase - (double)pi;
			l = (int)(fm_buf[fi * 2] * (1 - ff) + fm_buf[(fi + 1) * 2] * ff) / CLOWNMDEMU_FM_VOLUME_DIVISOR;
			r = (int)(fm_buf[fi * 2 + 1] * (1 - ff) + fm_buf[(fi + 1) * 2 + 1] * ff) / CLOWNMDEMU_FM_VOLUME_DIVISOR;
			p = (int)(psg_buf[pi] * (1 - pf) + psg_buf[pi + 1] * pf) / CLOWNMDEMU_PSG_VOLUME_DIVISOR;
		}
		out[n * 2] = (Sint16)clamp16(l + p);
		out[n * 2 + 1] = (Sint16)clamp16(r + p);
		++n;
		fm_phase += fm_step; psg_phase += psg_step;
	}

	/* Keep unconsumed tail samples for the next frame. */
	{
		size_t fk = (size_t)fm_phase, pk = (size_t)psg_phase;
		if (fk > fm_count) fk = fm_count;
		if (pk > psg_count) pk = psg_count;
		memmove(fm_buf, &fm_buf[fk * 2], (fm_count - fk) * 2 * sizeof(cc_s16l));
		memmove(psg_buf, &psg_buf[pk], (psg_count - pk) * sizeof(cc_s16l));
		fm_count -= fk; psg_count -= pk;
		fm_phase -= (double)fk; psg_phase -= (double)pk;
	}

	if (n) SDL_QueueAudio(audio_dev, out, (Uint32)(n * 2 * sizeof(Sint16)));
}

static void set_key(SDL_Keycode k, cc_bool down)
{
	switch (k)
	{
		case SDLK_UP: keys_down[CLOWNMDEMU_BUTTON_UP] = down; break;
		case SDLK_DOWN: keys_down[CLOWNMDEMU_BUTTON_DOWN] = down; break;
		case SDLK_LEFT: keys_down[CLOWNMDEMU_BUTTON_LEFT] = down; break;
		case SDLK_RIGHT: keys_down[CLOWNMDEMU_BUTTON_RIGHT] = down; break;
		case SDLK_z: keys_down[CLOWNMDEMU_BUTTON_A] = down; break;
		case SDLK_x: keys_down[CLOWNMDEMU_BUTTON_B] = down; break;
		case SDLK_c: keys_down[CLOWNMDEMU_BUTTON_C] = down; break;
		case SDLK_a: keys_down[CLOWNMDEMU_BUTTON_X] = down; break;
		case SDLK_s: keys_down[CLOWNMDEMU_BUTTON_Y] = down; break;
		case SDLK_d: keys_down[CLOWNMDEMU_BUTTON_Z] = down; break;
		case SDLK_RETURN: keys_down[CLOWNMDEMU_BUTTON_START] = down; break;
		case SDLK_RSHIFT: keys_down[CLOWNMDEMU_BUTTON_MODE] = down; break;
		default: break;
	}
}

static cc_u16l *load_rom(const char *path, cc_u32f *words)
{
	FILE *f = fopen(path, "rb");
	long len;
	unsigned char *raw;
	cc_u16l *rom;
	size_t i, nwords;

	if (!f) { fprintf(stderr, "Cannot open %s\n", path); return NULL; }
	if (fseek(f, 0, SEEK_END) != 0 || (len = ftell(f)) <= 0 || (unsigned long)len > MAX_ROM_BYTES || fseek(f, 0, SEEK_SET) != 0)
	{ fprintf(stderr, "Bad ROM size (max %u bytes)\n", MAX_ROM_BYTES); fclose(f); return NULL; }
	nwords = ((size_t)len + 1) / 2;
	raw = calloc(nwords * 2, 1);
	rom = malloc(nwords * sizeof(*rom));
	if (!raw || !rom || fread(raw, 1, (size_t)len, f) != (size_t)len)
	{ fprintf(stderr, "Failed to read ROM\n"); free(raw); free(rom); fclose(f); return NULL; }
	fclose(f);
	for (i = 0; i < nwords; ++i) rom[i] = (cc_u16l)(raw[i * 2] << 8 | raw[i * 2 + 1]);
	free(raw);
	*words = (cc_u32f)nwords;
	return rom;
}

/* ---- Session state ---- */
static ClownMDEmu_InitialConfiguration cfg;
static cc_u16l *cur_rom;
static char cur_path[1024];
static cc_bool in_game;
static char message[64];
static cc_bool message_good;
static char roms_dir[1024];

static void save_sram(void)
{
	if (cur_rom && emu.state.external_ram.non_volatile && emu.state.external_ram.size)
	{
		char sav[1100];
		FILE *f;
		snprintf(sav, sizeof(sav), "%s.sav", cur_path);
		f = fopen(sav, "wb");
		if (f) { fwrite(emu.state.external_ram.buffer, 1, emu.state.external_ram.size, f); fclose(f); }
	}
}

static void reset_audio(void)
{
	fm_count = psg_count = 0;
	fm_phase = psg_phase = 0;
	if (audio_dev) SDL_ClearQueuedAudio(audio_dev);
}

static cc_bool start_rom(const char *path)
{
	cc_u32f words;
	cc_u16l *rom = load_rom(path, &words);
	char sav[1100];
	FILE *f;

	if (!rom) { snprintf(message, sizeof(message), "COULD NOT LOAD THAT ROM"); message_good = cc_false; return cc_false; }

	save_sram();
	free(cur_rom);
	cur_rom = rom;
	snprintf(cur_path, sizeof(cur_path), "%s", path);

	ClownMDEmu_Initialise(&emu, &cfg, &callbacks);
	ClownMDEmu_SetCartridge(&emu, cur_rom, words);
	ClownMDEmu_HardReset(&emu, cc_true, cc_false);

	snprintf(sav, sizeof(sav), "%s.sav", cur_path);
	if (emu.state.external_ram.non_volatile && emu.state.external_ram.size && (f = fopen(sav, "rb")) != NULL)
	{ size_t n = fread(emu.state.external_ram.buffer, 1, emu.state.external_ram.size, f); (void)n; fclose(f); }

	memset(keys_down, 0, sizeof(keys_down));
	reset_audio();
	message[0] = '\0';
	in_game = cc_true;
	return cc_true;
}

/* ---- Tiny 5x7 font and drawing helpers (for the welcome screen) ---- */
static const char font_chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_/:()>!',+[] ?";
static const unsigned char font_rows[][7] = {
	{0x0E,0x11,0x11,0x1F,0x11,0x11,0x11},{0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E},{0x0E,0x11,0x10,0x10,0x10,0x11,0x0E},
	{0x1E,0x11,0x11,0x11,0x11,0x11,0x1E},{0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F},{0x1F,0x10,0x10,0x1E,0x10,0x10,0x10},
	{0x0E,0x11,0x10,0x17,0x11,0x11,0x0F},{0x11,0x11,0x11,0x1F,0x11,0x11,0x11},{0x0E,0x04,0x04,0x04,0x04,0x04,0x0E},
	{0x07,0x02,0x02,0x02,0x02,0x12,0x0C},{0x11,0x12,0x14,0x18,0x14,0x12,0x11},{0x10,0x10,0x10,0x10,0x10,0x10,0x1F},
	{0x11,0x1B,0x15,0x15,0x11,0x11,0x11},{0x11,0x11,0x19,0x15,0x13,0x11,0x11},{0x0E,0x11,0x11,0x11,0x11,0x11,0x0E},
	{0x1E,0x11,0x11,0x1E,0x10,0x10,0x10},{0x0E,0x11,0x11,0x11,0x15,0x12,0x0D},{0x1E,0x11,0x11,0x1E,0x14,0x12,0x11},
	{0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E},{0x1F,0x04,0x04,0x04,0x04,0x04,0x04},{0x11,0x11,0x11,0x11,0x11,0x11,0x0E},
	{0x11,0x11,0x11,0x11,0x11,0x0A,0x04},{0x11,0x11,0x11,0x15,0x15,0x15,0x0A},{0x11,0x11,0x0A,0x04,0x0A,0x11,0x11},
	{0x11,0x11,0x0A,0x04,0x04,0x04,0x04},{0x1F,0x01,0x02,0x04,0x08,0x10,0x1F},
	{0x0E,0x11,0x13,0x15,0x19,0x11,0x0E},{0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},{0x0E,0x11,0x01,0x02,0x04,0x08,0x1F},
	{0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},{0x02,0x06,0x0A,0x12,0x1F,0x02,0x02},{0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
	{0x06,0x08,0x10,0x1E,0x11,0x11,0x0E},{0x1F,0x01,0x02,0x04,0x08,0x08,0x08},{0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E},
	{0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},
	{0x00,0x00,0x00,0x00,0x00,0x0C,0x0C},{0x00,0x00,0x00,0x1F,0x00,0x00,0x00},{0x00,0x00,0x00,0x00,0x00,0x00,0x1F},
	{0x01,0x01,0x02,0x04,0x08,0x10,0x10},{0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00},{0x02,0x04,0x08,0x08,0x08,0x04,0x02},
	{0x08,0x04,0x02,0x02,0x02,0x04,0x08},{0x10,0x08,0x04,0x02,0x04,0x08,0x10},{0x04,0x04,0x04,0x04,0x04,0x00,0x04},
	{0x04,0x04,0x08,0x00,0x00,0x00,0x00},{0x00,0x00,0x00,0x00,0x0C,0x04,0x08},{0x00,0x04,0x04,0x1F,0x04,0x04,0x00},
	{0x0E,0x08,0x08,0x08,0x08,0x08,0x0E},{0x0E,0x02,0x02,0x02,0x02,0x02,0x0E},{0,0,0,0,0,0,0},
	{0x0E,0x11,0x01,0x02,0x04,0x00,0x04}
};

#define SCR_W 320
#define SCR_H 224
#define RGB(r, g, b) (0xFF000000u | ((Uint32)(r) << 16) | ((Uint32)(g) << 8) | (Uint32)(b))

static void fill_rect(int x, int y, int w, int h, Uint32 c)
{
	int i, j;
	for (j = y < 0 ? 0 : y; j < y + h && j < SCR_H; ++j)
		for (i = x < 0 ? 0 : x; i < x + w && i < SCR_W; ++i)
			framebuffer[j * MAX_W + i] = c;
}

static int text_width(const char *s, int scale) { return (int)strlen(s) * 6 * scale; }

static void draw_text(int x, int y, int scale, Uint32 c, const char *s)
{
	for (; *s; ++s, x += 6 * scale)
	{
		const char *p = strchr(font_chars, toupper((unsigned char)*s));
		const unsigned char *g = font_rows[p && *s ? (size_t)(p - font_chars) : sizeof(font_chars) - 2];
		int row, col;
		for (row = 0; row < 7; ++row)
			for (col = 0; col < 5; ++col)
				if (g[row] & (0x10 >> col)) fill_rect(x + col * scale, y + row * scale, scale, scale, c);
	}
}

static void draw_centred(int y, int scale, Uint32 c, const char *s)
{
	draw_text((SCR_W - text_width(s, scale)) / 2, y, scale, c, s);
}

/* Edit these to change the credit lines on the welcome screen. */
#define OWNER_NAME "DARRAGH O'CONNOR"

/* ---- Game library (the ROMS folder) ---- */
#define MAX_ENTRIES 256
#define VISIBLE_ROWS 5

typedef struct
{
	char name[256];      /* File name inside ROMS/. */
	char stem[256];      /* File name without its extension. */
	char title[64];      /* Title from the ROM header (if any). */
	char publisher[16];
	char year[8];
	char region[32];
	char serial[16];
	long size;
	cc_bool has_header;
} Entry;

static Entry entries[MAX_ENTRIES];
static int n_entries, sel, scroll_top;


static int cmp_names(const void *a, const void *b) { return strcasecmp(((const Entry *)a)->name, ((const Entry *)b)->name); }

static cc_bool has_rom_ext(const char *name)
{
	static const char *const exts[] = {".bin", ".md", ".gen"};
	const char *dot = strrchr(name, '.');
	size_t i;
	if (!dot) return cc_false;
	for (i = 0; i < sizeof(exts) / sizeof(exts[0]); ++i) if (strcasecmp(dot, exts[i]) == 0) return cc_true;
	return cc_false;
}

/* ---- Game info, read offline from the ROM header ---- */
static void copy_field(char *dst, size_t dstn, const unsigned char *src, size_t n)
{
	size_t i, o = 0;
	cc_bool space = cc_true; /* Swallows leading spaces and collapses runs of them. */
	for (i = 0; i < n && o + 1 < dstn; ++i)
	{
		const unsigned char c = src[i];
		if (c <= 0x20 || c > 0x7E) { if (!space) { dst[o++] = ' '; space = cc_true; } }
		else { dst[o++] = (char)c; space = cc_false; }
	}
	while (o && dst[o - 1] == ' ') --o;
	dst[o] = '\0';
}

static void append_part(char *dst, size_t n, const char *s)
{
	size_t len = strlen(dst);
	if (!s[0]) return;
	snprintf(dst + len, n - len, "%s%s", len ? " - " : "", s);
}

static void read_info(const char *path, Entry *e)
{
	unsigned char h[0x200];
	FILE *f = fopen(path, "rb");
	size_t n;

	e->title[0] = e->publisher[0] = e->year[0] = e->region[0] = e->serial[0] = '\0';
	e->has_header = cc_false;
	e->size = 0;
	if (!f) return;
	n = fread(h, 1, sizeof(h), f);
	if (fseek(f, 0, SEEK_END) == 0) e->size = ftell(f);
	fclose(f);
	if (n < sizeof(h) || memcmp(&h[0x100], "SEGA", 4) != 0) return;
	e->has_header = cc_true;

	copy_field(e->title, sizeof(e->title), &h[0x150], 48);          /* Overseas title... */
	if (!e->title[0]) copy_field(e->title, sizeof(e->title), &h[0x120], 48); /* ...else domestic. */
	copy_field(e->serial, sizeof(e->serial), &h[0x180], 14);

	{
		/* Copyright field, e.g. "(C)SEGA 1991.APR". */
		char c[20];
		const char *p;
		size_t i, o = 0;
		copy_field(c, sizeof(c), &h[0x110], 16);
		p = strstr(c, "(C)");
		p = p ? p + 3 : c;
		while (*p == ' ') ++p;
		for (i = 0; p[i] && p[i] != ' ' && p[i] != '.' && o + 1 < sizeof(e->publisher); ++i)
		{
			if (isdigit((unsigned char)p[i]) && isdigit((unsigned char)p[i + 1]) && isdigit((unsigned char)p[i + 2]) && isdigit((unsigned char)p[i + 3])) break;
			e->publisher[o++] = p[i];
		}
		e->publisher[o] = '\0';
		for (; p[i]; ++i)
			if (isdigit((unsigned char)p[i]) && isdigit((unsigned char)p[i + 1]) && isdigit((unsigned char)p[i + 2]) && isdigit((unsigned char)p[i + 3]))
			{ memcpy(e->year, &p[i], 4); e->year[4] = '\0'; break; }
	}

	{
		/* Region: either letters (J/U/E) or a single hex digit bitmask. */
		char r[8];
		cc_bool japan = cc_false, usa = cc_false, europe = cc_false;
		copy_field(r, sizeof(r), &h[0x1F0], 3);
		if (r[0] && strspn(r, "JUE ") == strlen(r))
		{
			japan = strchr(r, 'J') != NULL; usa = strchr(r, 'U') != NULL; europe = strchr(r, 'E') != NULL;
		}
		else if (isxdigit((unsigned char)r[0]))
		{
			const int v = (r[0] <= '9') ? r[0] - '0' : (toupper((unsigned char)r[0]) - 'A' + 10);
			japan = (v & 3) != 0; usa = (v & 4) != 0; europe = (v & 8) != 0;
		}
		if (japan) append_part(e->region, sizeof(e->region), "JAPAN");
		if (usa) append_part(e->region, sizeof(e->region), "USA");
		if (europe) append_part(e->region, sizeof(e->region), "EUROPE");
		{ char *sep; while ((sep = strstr(e->region, " - ")) != NULL) { sep[0] = ','; sep[1] = ' '; memmove(sep + 2, sep + 3, strlen(sep + 3) + 1); } }
	}
}

/* ---- Box art: cached in ROMS/art/, downloaded once per game in the background ----
   Only the game's file name is sent (to raw.githubusercontent.com, the public libretro-thumbnails repo). Set the environment
   variable MD_EMU_OFFLINE=1 to disable all network access. */
#define ART_W 86
#define ART_H 108
enum { ART_NONE, ART_LOADING, ART_READY, ART_MISSING };

typedef struct { char stem[256]; int state; /* 0 queued, 1 running, 2 done, 3 failed */ } ArtJob;
static ArtJob jobs[MAX_ENTRIES * 2];
static int n_jobs;
static SDL_mutex *job_mutex;
static SDL_cond *job_cond;
static SDL_Thread *worker;
static cc_bool worker_quit, net_enabled;

static Uint32 art_pixels[ART_W * ART_H];
static int art_w, art_h;
static char art_cached_stem[256];

static void art_path(char *dst, size_t n, const char *stem, const char *ext) { snprintf(dst, n, "%s/art/%s%s", roms_dir, stem, ext); }

static void url_encode(char *dst, size_t n, const char *s)
{
	static const char hex[] = "0123456789ABCDEF";
	size_t o = 0;
	for (; *s && o + 4 < n; ++s)
	{
		const unsigned char c = (unsigned char)*s;
		if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') dst[o++] = (char)c;
		else { dst[o++] = '%'; dst[o++] = hex[c >> 4]; dst[o++] = hex[c & 15]; }
	}
	dst[o] = '\0';
}

/* Runs curl without a shell, so odd file names can't inject anything. */
static int run_curl(const char *url, const char *out)
{
	char *argv[] = {"curl", "-fs", "--max-time", "20", "-o", (char *)out, (char *)url, NULL};
	pid_t pid;
	int status;
	if (posix_spawnp(&pid, "curl", NULL, NULL, argv, environ) != 0) return -1;
	if (waitpid(pid, &status, 0) < 0) return -1;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static cc_bool looks_like_png(const char *path)
{
	unsigned char m[4] = {0};
	FILE *f = fopen(path, "rb");
	if (!f) return cc_false;
	if (fread(m, 1, 4, f) != 4) m[0] = 0;
	fclose(f);
	return m[0] == 0x89 && m[1] == 'P' && m[2] == 'N' && m[3] == 'G';
}

/* Returns 1 on success, 0 if the server has no such art, -1 on a network/other error. */
static int fetch_art(const char *stem)
{
	static const char *const kinds[] = {"Named_Boxarts", "Named_Titles"};
	char clean[256], enc[800], url[1000], tmp[1200], dst[1200];
	size_t i;
	int k;

	snprintf(clean, sizeof(clean), "%s", stem);
	for (i = 0; clean[i]; ++i) if (strchr("&*/:`<>?\\|\"", clean[i])) clean[i] = '_'; /* libretro's naming rule */
	url_encode(enc, sizeof(enc), clean);
	art_path(tmp, sizeof(tmp), stem, ".part");
	art_path(dst, sizeof(dst), stem, ".png");

	for (k = 0; k < 2; ++k)
	{
		int rc;
		snprintf(url, sizeof(url), "https://raw.githubusercontent.com/libretro-thumbnails/Sega_-_Mega_Drive_-_Genesis/master/%s/%s.png", kinds[k], enc);
		rc = run_curl(url, tmp);
		if (rc == 0 && looks_like_png(tmp)) { rename(tmp, dst); return 1; }
		remove(tmp);
		if (rc != 22) return -1; /* 22 = HTTP 404 (not found); anything else is a network problem. */
	}
	return 0;
}

static int art_worker(void *unused)
{
	(void)unused;
	for (;;)
	{
		int i, found = -1, r;
		char stem[256];

		SDL_LockMutex(job_mutex);
		while (!worker_quit)
		{
			for (i = 0; i < n_jobs; ++i) if (jobs[i].state == 0) { found = i; break; }
			if (found >= 0) break;
			SDL_CondWait(job_cond, job_mutex);
		}
		if (worker_quit) { SDL_UnlockMutex(job_mutex); return 0; }
		jobs[found].state = 1;
		snprintf(stem, sizeof(stem), "%s", jobs[found].stem);
		SDL_UnlockMutex(job_mutex);

		r = fetch_art(stem);
		if (r == 0)
		{
			char marker[1200];
			FILE *f;
			art_path(marker, sizeof(marker), stem, ".none"); /* Remember "no art exists" so we don't ask again. */
			f = fopen(marker, "wb");
			if (f) fclose(f);
		}

		SDL_LockMutex(job_mutex);
		jobs[found].state = r > 0 ? 2 : 3;
		SDL_UnlockMutex(job_mutex);
	}
}

/* Where is this game's art? Optionally queues a download if we've never looked. */
static int art_state(const char *stem, cc_bool enqueue)
{
	char p[1200];
	struct stat st;
	int i, res = ART_NONE;

	art_path(p, sizeof(p), stem, ".png");
	if (stat(p, &st) == 0) return ART_READY;
	art_path(p, sizeof(p), stem, ".none");
	if (stat(p, &st) == 0) return ART_MISSING;
	if (!net_enabled) return ART_MISSING;

	SDL_LockMutex(job_mutex);
	for (i = 0; i < n_jobs; ++i)
		if (strcmp(jobs[i].stem, stem) == 0)
			res = jobs[i].state <= 1 ? ART_LOADING : jobs[i].state == 2 ? ART_READY : ART_MISSING;
	if (res == ART_NONE && enqueue && n_jobs < (int)(sizeof(jobs) / sizeof(jobs[0])))
	{
		snprintf(jobs[n_jobs].stem, sizeof(jobs[n_jobs].stem), "%s", stem);
		jobs[n_jobs++].state = 0;
		res = ART_LOADING;
		SDL_CondSignal(job_cond);
	}
	SDL_UnlockMutex(job_mutex);
	return res;
}

/* Load the cached image and shrink it (area-averaged) to fit the art panel. */
static void load_art(const char *stem)
{
	char p[1200];
	SDL_Surface *raw, *s;
	int dw, dh, x, y;

	snprintf(art_cached_stem, sizeof(art_cached_stem), "%s", stem);
	art_w = art_h = 0;
	art_path(p, sizeof(p), stem, ".png");
	raw = IMG_Load(p);
	if (!raw) return;
	s = SDL_ConvertSurfaceFormat(raw, SDL_PIXELFORMAT_ARGB8888, 0);
	SDL_FreeSurface(raw);
	if (!s || s->w < 1 || s->h < 1) { if (s) SDL_FreeSurface(s); return; }

	if (s->w * ART_H > s->h * ART_W) { dw = ART_W; dh = s->h * ART_W / s->w; }
	else { dh = ART_H; dw = s->w * ART_H / s->h; }
	if (dw < 1) dw = 1;
	if (dh < 1) dh = 1;

	for (y = 0; y < dh; ++y)
		for (x = 0; x < dw; ++x)
		{
			int sx0 = x * s->w / dw, sx1 = (x + 1) * s->w / dw, sy0 = y * s->h / dh, sy1 = (y + 1) * s->h / dh, sx, sy;
			unsigned long r = 0, g = 0, b = 0, count = 0;
			if (sx1 <= sx0) sx1 = sx0 + 1;
			if (sy1 <= sy0) sy1 = sy0 + 1;
			for (sy = sy0; sy < sy1; ++sy)
			{
				const Uint32 *row = (const Uint32 *)((const Uint8 *)s->pixels + (size_t)sy * (size_t)s->pitch);
				for (sx = sx0; sx < sx1; ++sx) { const Uint32 c = row[sx]; r += (c >> 16) & 255; g += (c >> 8) & 255; b += c & 255; ++count; }
			}
			art_pixels[y * ART_W + x] = RGB(r / count, g / count, b / count);
		}
	art_w = dw; art_h = dh;
	SDL_FreeSurface(s);
}

static void blit_art(int x0, int y0)
{
	int x, y;
	for (y = 0; y < art_h; ++y)
		for (x = 0; x < art_w; ++x)
		{
			const int px = x0 + x, py = y0 + y;
			if (px >= 0 && px < SCR_W && py >= 0 && py < SCR_H) framebuffer[py * MAX_W + px] = art_pixels[y * ART_W + x];
		}
}

/* ---- Library scanning ---- */
static void scan_roms(void)
{
	DIR *d = opendir(roms_dir);
	struct dirent *de;
	char keep[256];
	int i;

	snprintf(keep, sizeof(keep), "%s", n_entries ? entries[sel].name : "");
	n_entries = 0;
	if (d)
	{
		while ((de = readdir(d)) != NULL && n_entries < MAX_ENTRIES)
			if (de->d_name[0] != '.' && has_rom_ext(de->d_name))
			{
				Entry *e = &entries[n_entries++];
				char *dot;
				memset(e, 0, sizeof(*e));
				snprintf(e->name, sizeof(e->name), "%s", de->d_name);
				snprintf(e->stem, sizeof(e->stem), "%s", de->d_name);
				if ((dot = strrchr(e->stem, '.')) != NULL) *dot = '\0';
			}
		closedir(d);
	}
	qsort(entries, (size_t)n_entries, sizeof(entries[0]), cmp_names);

	sel = 0;
	for (i = 0; i < n_entries; ++i)
	{
		char path[1400];
		snprintf(path, sizeof(path), "%s/%s", roms_dir, entries[i].name);
		read_info(path, &entries[i]);
		if (strcmp(entries[i].name, keep) == 0) sel = i;
		art_state(entries[i].stem, cc_true); /* Queue a download for anything we don't have yet. */
	}
	if (scroll_top > sel) scroll_top = sel;
	if (scroll_top > n_entries) scroll_top = 0;
}

static void move_selection(int d)
{
	if (!n_entries) return;
	sel += d;
	if (sel < 0) sel = 0;
	if (sel >= n_entries) sel = n_entries - 1;
	if (sel < scroll_top) scroll_top = sel;
	if (sel >= scroll_top + VISIBLE_ROWS) scroll_top = sel - VISIBLE_ROWS + 1;
}

static cc_bool copy_file(const char *src, const char *dst)
{
	FILE *in = fopen(src, "rb"), *out;
	char buf[8192];
	size_t n;
	cc_bool ok = cc_true;
	if (!in) return cc_false;
	if (!(out = fopen(dst, "wb"))) { fclose(in); return cc_false; }
	while ((n = fread(buf, 1, sizeof(buf), in)) > 0) if (fwrite(buf, 1, n, out) != n) { ok = cc_false; break; }
	fclose(in);
	if (fclose(out) != 0) ok = cc_false;
	if (!ok) remove(dst);
	return ok;
}

/* Add a ROM from anywhere: copy it into ROMS/ (if it isn't there already) and select it.
   `out` receives the path to load. Returns false if the file isn't a ROM. */
static cc_bool add_rom(const char *src, char *out, size_t outn)
{
	char dst[1400];
	const char *base = strrchr(src, '/');
	int i;

	base = base ? base + 1 : src;
	if (!has_rom_ext(base)) return cc_false;
	snprintf(dst, sizeof(dst), "%s/%s", roms_dir, base);
	snprintf(out, outn, "%s", src);
	if (access(dst, F_OK) != 0 && copy_file(src, dst)) snprintf(out, outn, "%s", dst);
	scan_roms();
	for (i = 0; i < n_entries; ++i) if (strcmp(entries[i].name, base) == 0) { sel = i; move_selection(0); break; }
	return cc_true;
}

static void add_and_start(const char *src)
{
	char path[1400];
	if (add_rom(src, path, sizeof(path))) start_rom(path);
	else { snprintf(message, sizeof(message), "NOT A ROM (.BIN .MD .GEN)"); message_good = cc_false; }
}

#ifdef __APPLE__
static cc_bool pick_file(char *out, size_t n)
{
	FILE *p = popen("osascript -e 'POSIX path of (choose file with prompt \"Select a Mega Drive ROM\")' 2>/dev/null", "r");
	cc_bool ok;
	if (!p) return cc_false;
	ok = fgets(out, (int)n, p) != NULL;
	pclose(p);
	if (ok) out[strcspn(out, "\r\n")] = '\0';
	return ok && out[0] != '\0';
}
#endif

/* ---- Drawing the library screen ---- */
static void fit_text(char *dst, size_t n, const char *src, size_t maxc)
{
	snprintf(dst, n, "%s", src);
	if (strlen(dst) > maxc && maxc >= 3) { dst[maxc - 2] = '.'; dst[maxc - 1] = '.'; dst[maxc] = '\0'; }
}

static int wrap_text(const char *s, int width, char lines[][16], int max)
{
	int n = 0;
	while (*s && n < max)
	{
		int i;
		while (*s == ' ') ++s;
		if (!*s) break;
		if ((int)strlen(s) <= width) { snprintf(lines[n++], 16, "%s", s); break; }
		for (i = width; i > 0 && s[i] != ' '; --i) {}
		if (i == 0) i = width;
		memcpy(lines[n], s, (size_t)i);
		lines[n++][i] = '\0';
		s += i;
	}
	return n;
}

/* Placeholder cartridge, coloured by region, shown when there is no downloaded art. */
static void draw_cart(int cx, int cy, const Entry *e)
{
	char title[64], lines[4][16];
	Uint32 label = RGB(0x55,0x55,0x66);
	int x = cx - 35, y = cy - 42, n, i;
	char *paren;

	if (strstr(e->region, "USA")) label = RGB(0x20,0x50,0xC0);
	else if (strstr(e->region, "EUROPE")) label = RGB(0x20,0x90,0x50);
	else if (strstr(e->region, "JAPAN")) label = RGB(0xC0,0x30,0x30);

	fill_rect(x, y, 70, 84, RGB(0x3C,0x3C,0x48));
	fill_rect(x, y, 70, 6, RGB(0x2A,0x2A,0x34));
	fill_rect(x + 66, y, 4, 84, RGB(0x2E,0x2E,0x3A));
	fill_rect(x + 6, y + 12, 58, 50, label);
	fill_rect(x + 6, y + 12, 58, 3, RGB(0xFF,0xFF,0xFF));
	for (i = 0; i < 4; ++i) fill_rect(x + 10, y + 68 + i * 4, 50, 2, RGB(0x22,0x22,0x2C));

	snprintf(title, sizeof(title), "%s", e->has_header && e->title[0] ? e->title : e->stem);
	if ((paren = strstr(title, " (")) != NULL) *paren = '\0';
	n = wrap_text(title, 9, lines, 4);
	for (i = 0; i < n; ++i) draw_text(x + 35 - (int)strlen(lines[i]) * 3, y + 19 + i * 9, 1, RGB(0xFF,0xFF,0xFF), lines[i]);
}

static void draw_menu(unsigned frame)
{
	const Uint32 bg = RGB(0x00,0x00,0x0C), panel = RGB(0x00,0x08,0x24), edge = RGB(0x00,0x6C,0xC8);
	const Uint32 sega_blue = RGB(0x00,0x5C,0xB8), ice = RGB(0xA8,0xD0,0xF8), white = RGB(0xFF,0xFF,0xFF);
	const Uint32 muted = RGB(0x68,0x88,0xB0), faint = RGB(0x48,0x60,0x80);
	const Entry *cur = n_entries ? &entries[sel] : NULL;
	int i, y;
	(void)frame;

	fill_rect(0, 0, SCR_W, SCR_H, bg);

	/* Header: blue gradient band, shadowed title. */
	for (y = 0; y < 46; ++y) fill_rect(0, y, SCR_W, 1, RGB(0, 16 + y * 68 / 46, 48 + y * 120 / 46));
	fill_rect(0, 46, SCR_W, 1, white);
	{
		const int tx = (SCR_W - text_width("MD_EMU", 3)) / 2;
		draw_text(tx + 2, 12, 3, RGB(0x00,0x10,0x38), "MD_EMU");
		draw_text(tx, 10, 3, white, "MD_EMU");
	}
	if (cur_rom) draw_centred(36, 1, RGB(0x90,0xFF,0x90), "GAME PAUSED - ESC TO RESUME");
	else draw_centred(36, 1, ice, "16-BIT EMULATOR");

	/* Game list panel (left). */
	fill_rect(14, 52, 196, 114, edge);
	fill_rect(15, 53, 194, 112, panel);
	draw_text(22, 57, 1, ice, "SELECT A GAME");
	{
		char count[16];
		snprintf(count, sizeof(count), "%d/%d", n_entries ? sel + 1 : 0, n_entries);
		draw_text(14 + 196 - 8 - text_width(count, 1), 57, 1, muted, count);
	}
	fill_rect(15, 67, 194, 1, edge);

	if (!cur)
	{
		draw_text(112 - text_width("NO CARTRIDGE INSERTED", 1) / 2, 92, 1, white, "NO CARTRIDGE INSERTED");
#ifdef __APPLE__
		draw_text(112 - text_width("PRESS O OR DROP ROMS HERE", 1) / 2, 106, 1, muted, "PRESS O OR DROP ROMS HERE");
#else
		draw_text(112 - text_width("DROP ROMS HERE", 1) / 2, 106, 1, muted, "DROP ROMS HERE");
#endif
	}
	for (i = 0; i < VISIBLE_ROWS && scroll_top + i < n_entries; ++i)
	{
		const int idx = scroll_top + i;
		char line[40];
		y = 71 + i * 11;
		fit_text(line, sizeof(line), entries[idx].stem, 27);
		if (idx == sel)
		{
			fill_rect(17, y - 2, 190, 11, sega_blue);
			draw_text(21, y, 1, white, ">");
		}
		draw_text(33, y, 1, idx == sel ? white : muted, line);
	}
	if (scroll_top > 0) draw_text(199, 71, 1, ice, "+");
	if (scroll_top + VISIBLE_ROWS < n_entries) draw_text(199, 71 + (VISIBLE_ROWS - 1) * 11, 1, ice, "+");

	/* Info for the selected game (read from its header). */
	if (cur)
	{
		char l1[48], l2[64] = "", l3[64] = "", size[24];
		fill_rect(15, 127, 194, 1, edge);
		fit_text(l1, sizeof(l1), cur->has_header && cur->title[0] ? cur->title : cur->stem, 30);
		if (cur->has_header)
		{
			append_part(l2, sizeof(l2), cur->year);
			append_part(l2, sizeof(l2), cur->publisher);
			append_part(l2, sizeof(l2), cur->serial);
			append_part(l3, sizeof(l3), cur->region);
		}
		else snprintf(l2, sizeof(l2), "NO HEADER INFO");
		snprintf(size, sizeof(size), "%ld KB", (cur->size + 1023) / 1024);
		append_part(l3, sizeof(l3), size);
		draw_text(22, 131, 1, white, l1);
		{ char t[48]; fit_text(t, sizeof(t), l2, 30); draw_text(22, 141, 1, ice, t); }
		{ char t[48]; fit_text(t, sizeof(t), l3, 30); draw_text(22, 151, 1, muted, t); }
	}

	/* Art panel (right): downloaded box art, else a generated cartridge. */
	fill_rect(216, 52, 90, 114, edge);
	fill_rect(217, 53, 88, 112, RGB(0x00,0x00,0x10));
	if (cur)
	{
		const int state = art_state(cur->stem, cc_true);
		if (state == ART_READY && strcmp(art_cached_stem, cur->stem) != 0) load_art(cur->stem);
		if (state == ART_READY && art_w > 0 && strcmp(art_cached_stem, cur->stem) == 0)
			blit_art(217 + (88 - art_w) / 2, 53 + (112 - art_h) / 2);
		else
		{
			draw_cart(261, 104, cur);
			if (state == ART_LOADING) draw_text(261 - text_width("LOADING ART", 1) / 2, 153, 1, ice, "LOADING ART");
		}
	}

	/* Messages and key hints. */
	if (message[0]) draw_centred(170, 1, message_good ? RGB(0x90,0xFF,0x90) : RGB(0xFF,0x60,0x60), message);
	draw_centred(180, 1, ice, "UP/DOWN: SELECT    ENTER: LOAD");
#ifdef __APPLE__
	draw_centred(189, 1, muted, cur_rom ? "O: OPEN FILE   ESC: RESUME   Q: QUIT" : "O: OPEN FILE   OR DROP ROMS   Q: QUIT");
#else
	draw_centred(189, 1, muted, cur_rom ? "DROP ROMS   ESC: RESUME   Q: QUIT" : "DROP ROMS   Q: QUIT");
#endif

	/* Credits. */
	fill_rect(24, 200, SCR_W - 48, 1, edge);
	draw_centred(205, 1, faint, "BASED ON CLOWNMDEMU BY CLOWNACY");
	draw_centred(214, 1, faint, "FRONTEND, UPDATES + OPTIMISATION: " OWNER_NAME);
	screen_w = SCR_W; screen_h = SCR_H;
}

static void go_to_menu(void)
{
	save_sram();
	in_game = cc_false;
	if (audio_dev) SDL_ClearQueuedAudio(audio_dev);
	memset(keys_down, 0, sizeof(keys_down));
	scan_roms();
}

int main(int argc, char **argv)
{
	SDL_Window *win;
	SDL_Renderer *ren;
	SDL_Texture *tex;
	SDL_AudioSpec want, have;
	cc_bool running = cc_true;
	unsigned i, frame = 0, drop_count = 0;
	Uint32 drop_deadline = 0;
	char drop_last[1400] = "";
	char *base;

	if (argc > 2) { fprintf(stderr, "Usage: %s [rom]\n", argv[0]); return 1; }

	if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) != 0) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); return 1; }
	win = SDL_CreateWindow("MD_EMU", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 960, 720, SDL_WINDOW_RESIZABLE);
	ren = win ? SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED) : NULL;
	if (win && !ren) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
	tex = ren ? SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, MAX_W, MAX_H) : NULL;
	if (!tex) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); return 1; }
	SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "nearest");

	SDL_zero(want);
	want.freq = OUT_RATE; want.format = AUDIO_S16SYS; want.channels = 2; want.samples = 1024;
	audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
	if (!audio_dev || have.freq != OUT_RATE) { fprintf(stderr, "Audio unavailable (%s)\n", SDL_GetError()); if (audio_dev) SDL_CloseAudioDevice(audio_dev); audio_dev = 0; }
	else SDL_PauseAudioDevice(audio_dev, 0);

	memset(&cfg, 0, sizeof(cfg));
	cfg.general.region = CLOWNMDEMU_REGION_OVERSEAS;
	cfg.general.tv_standard = CLOWNMDEMU_TV_STANDARD_NTSC;

	callbacks.colour_updated = cb_colour;
	callbacks.scanline_rendered = cb_scanline;
	callbacks.input_requested = cb_input;
	callbacks.fm_audio_to_be_generated = audio_dev ? cb_fm : cb_noaudio;
	callbacks.psg_audio_to_be_generated = audio_dev ? cb_psg : cb_noaudio;
	callbacks.pcm_audio_to_be_generated = cb_noaudio;
	callbacks.cdda_audio_to_be_generated = cb_noaudio;
	callbacks.cd_seeked = cb_cd_seeked;
	callbacks.cd_sector_read = cb_cd_read;
	callbacks.cd_track_seeked = cb_cd_track;
	callbacks.cd_audio_read = cb_cd_audio;
	callbacks.save_file_opened_for_reading = cb_sf_r;
	callbacks.save_file_read = cb_sf_read;
	callbacks.save_file_opened_for_writing = cb_sf_r;
	callbacks.save_file_written = cb_sf_written;
	callbacks.save_file_closed = cb_sf_closed;
	callbacks.save_file_removed = cb_sf_r;
	callbacks.save_file_size_obtained = cb_sf_size;

	ClownMDEmu_Constant_Initialise();

	/* ROMS folder lives next to the executable (falls back to ./ROMS). */
	if (getenv("MD_EMU_ROMS") && getenv("MD_EMU_ROMS")[0]) snprintf(roms_dir, sizeof(roms_dir), "%s", getenv("MD_EMU_ROMS"));
	else
	{
		base = SDL_GetBasePath();
		snprintf(roms_dir, sizeof(roms_dir), "%sROMS", base ? base : "./");
		SDL_free(base);
	}
	mkdir(roms_dir, 0755);
	{
		char art_dir[1100];
		snprintf(art_dir, sizeof(art_dir), "%s/art", roms_dir);
		mkdir(art_dir, 0755);
	}
	IMG_Init(IMG_INIT_PNG);
	net_enabled = getenv("MD_EMU_OFFLINE") == NULL;
	job_mutex = SDL_CreateMutex();
	job_cond = SDL_CreateCond();
	if (net_enabled) worker = SDL_CreateThread(art_worker, "art", NULL);
	if (!worker) net_enabled = cc_false;
	scan_roms();

	for (i = 0; i < MAX_W * MAX_H; ++i) framebuffer[i] = 0xFF000000u;

	if (argc == 2) add_and_start(argv[1]);

	while (running)
	{
		SDL_Event ev;
		while (SDL_PollEvent(&ev))
		{
			if (ev.type == SDL_QUIT) running = cc_false;
			else if (ev.type == SDL_DROPFILE)
			{
				char path[1400];
				if (add_rom(ev.drop.file, path, sizeof(path)))
				{
					++drop_count;
					snprintf(drop_last, sizeof(drop_last), "%s", path);
					drop_deadline = SDL_GetTicks() + 200; /* Wait briefly in case more files arrive. */
				}
				else { snprintf(message, sizeof(message), "NOT A ROM (.BIN .MD .GEN)"); message_good = cc_false; }
				SDL_free(ev.drop.file);
			}
			else if (ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP)
			{
				SDL_Keycode k = ev.key.keysym.sym;
				cc_bool down = ev.type == SDL_KEYDOWN;
				if (in_game)
				{
					if (down && k == SDLK_ESCAPE) go_to_menu();
					else if (down && !ev.key.repeat && k == SDLK_r) ClownMDEmu_SoftReset(&emu, cc_true, cc_false);
					else set_key(k, down);
				}
				else if (down)
				{
					if (k == SDLK_UP) move_selection(-1);
					else if (k == SDLK_DOWN) move_selection(1);
					else if (k == SDLK_PAGEUP) move_selection(-VISIBLE_ROWS);
					else if (k == SDLK_PAGEDOWN) move_selection(VISIBLE_ROWS);
					else if ((k == SDLK_RETURN || k == SDLK_KP_ENTER) && n_entries)
					{
						char path[1400];
						snprintf(path, sizeof(path), "%s/%s", roms_dir, entries[sel].name);
						start_rom(path);
					}
#ifdef __APPLE__
					else if (k == SDLK_o)
					{
						char path[1024];
						if (pick_file(path, sizeof(path))) add_and_start(path);
					}
#endif
					else if (k == SDLK_q) running = cc_false;
					else if (k == SDLK_ESCAPE)
					{
						if (cur_rom) { message[0] = '\0'; reset_audio(); in_game = cc_true; }
						else running = cc_false;
					}
				}
			}
		}

		if (drop_count && SDL_TICKS_PASSED(SDL_GetTicks(), drop_deadline))
		{
			if (drop_count == 1) start_rom(drop_last);
			else
			{
				if (in_game) go_to_menu();
				snprintf(message, sizeof(message), "ADDED %u GAMES", drop_count);
				message_good = cc_true;
			}
			drop_count = 0;
		}

		if (!in_game)
		{
			draw_menu(frame++);
			SDL_UpdateTexture(tex, NULL, framebuffer, MAX_W * (int)sizeof(Uint32));
			{
				SDL_Rect src = {0, 0, SCR_W, SCR_H};
				SDL_RenderClear(ren);
				SDL_RenderCopy(ren, tex, &src, NULL);
				SDL_RenderPresent(ren);
			}
			SDL_Delay(16);
			continue;
		}

		/* Pace on audio: only emulate when less than ~3 frames are queued. */
		if (audio_dev && SDL_GetQueuedAudioSize(audio_dev) > (OUT_RATE / 60) * 4 * 3) { SDL_Delay(1); continue; }

		ClownMDEmu_Iterate(&emu);
		if (audio_dev) flush_audio();

		SDL_UpdateTexture(tex, NULL, framebuffer, MAX_W * (int)sizeof(Uint32));
		{
			SDL_Rect src = {0, 0, (int)screen_w, (int)screen_h};
			SDL_RenderClear(ren);
			SDL_RenderCopy(ren, tex, &src, NULL);
			SDL_RenderPresent(ren);
		}
		if (!audio_dev) SDL_Delay(16);
	}

	save_sram();
	free(cur_rom);
	if (worker) SDL_DetachThread(worker); /* Don't wait for a download in progress. */
	IMG_Quit();
	if (audio_dev) SDL_CloseAudioDevice(audio_dev);
	SDL_DestroyTexture(tex); SDL_DestroyRenderer(ren); SDL_DestroyWindow(win); SDL_Quit();
	return 0;
}
