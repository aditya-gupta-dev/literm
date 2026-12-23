// literm — glyph rasterizing with stb_truetype (no FreeType, no fontconfig).
// Glyphs are cached as cell-sized 8-bit alpha maps, rendered on first use.
#include "li.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#define STBTT_STATIC
// keep libm out of the process: stb only needs these few helpers
static inline int li_floor(float x) { int i = (int)x; return i - (x < i); }
static inline int li_ceil(float x) { int i = (int)x; return i + (x > i); }
#define STBTT_ifloor(x) li_floor((float)(x))
#define STBTT_iceil(x) li_ceil((float)(x))
#define STBTT_sqrt(x) __builtin_sqrtf((float)(x))
#define STBTT_fabs(x) __builtin_fabsf((float)(x))
#define STBTT_pow(x, y) __builtin_pow(x, y)
#define STBTT_fmod(x, y) __builtin_fmod(x, y)
#define STBTT_cos(x) __builtin_cos(x)
#define STBTT_acos(x) __builtin_acos(x)
#define STB_TRUETYPE_IMPLEMENTATION
#include "../third_party/stb_truetype.h"
#pragma GCC diagnostic pop

int cw, ch, baseline;
static inline int li_round(float x) { return x < 0 ? -(int)(-x + 0.5f) : (int)(x + 0.5f); }

struct Font {
	stbtt_fontinfo info;
	float scale;
	bool ok, tried;
};
static Font fmain, fbold, ffall[4];
static int nfall = -1;   // -1: fallback list not opened yet
static float cur_px;

static bool font_open(Font *f, const char *path) {
	f->tried = true;
	if (!path || !*path) return false;
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return false;
	struct stat st;
	if (fstat(fd, &st) < 0 || st.st_size < 12) { close(fd); return false; }
	// mmap: pages are shared with the page cache and only touched ones count.
	void *p = mmap(nullptr, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (p == MAP_FAILED) return false;
	const unsigned char *d = (const unsigned char *)p;
	if (!stbtt_InitFont(&f->info, d, stbtt_GetFontOffsetForIndex(d, 0))) {
		munmap(p, st.st_size);
		return false;
	}
	f->ok = true;
	return true;
}

// Glyphs are stored gamma-corrected, so drawing can use the alpha as is.
static uint8_t gamma_lut[256];
static void gamma_init() {   // light-on-dark text needs a slight coverage boost: y = x^0.8
	for (int i = 0; i < 256; i++) {
		float x = i / 255.0f, y = x;
		float x4 = x * x * x * x;   // solve y^5 = x^4 with Newton (no libm needed)
		for (int k = 0; k < 12 && x > 0; k++) {
			float y4 = y * y * y * y;
			y -= (y4 * y - x4) / (5 * y4);
		}
		int v = (int)(y * 255 + 0.5f);
		gamma_lut[i] = (uint8_t)(v > 255 ? 255 : v < 0 ? 0 : v);
	}
}

// ---- cache: open addressing, key = cp | bold<<31 --------------------------
struct Ent { uint32_t key; uint8_t *bmp; };
static Ent *tab;
static uint32_t tcap, tcount;
static uint8_t *ascii[2][128];   // fast path
static const uint8_t blank_marker = 0;

static void cache_flush() {
	for (uint32_t i = 0; i < tcap; i++)
		if (tab[i].key && tab[i].bmp != &blank_marker) free(tab[i].bmp);
	free(tab);
	tab = nullptr;
	tcap = tcount = 0;
	for (int b = 0; b < 2; b++)
		for (int i = 0; i < 128; i++) {
			if (ascii[b][i] && ascii[b][i] != &blank_marker) free(ascii[b][i]);
			ascii[b][i] = nullptr;
		}
}

static void cache_put(uint32_t key, uint8_t *bmp);
static void cache_grow() {
	Ent *old = tab;
	uint32_t ocap = tcap;
	tcap = tcap ? tcap * 2 : 64;
	tab = (Ent *)calloc(tcap, sizeof(Ent));
	tcount = 0;
	for (uint32_t i = 0; i < ocap; i++)
		if (old[i].key) cache_put(old[i].key, old[i].bmp);
	free(old);
}

static void cache_put(uint32_t key, uint8_t *bmp) {
	if ((tcount + 1) * 4 > tcap * 3) cache_grow();
	uint32_t i = (key * 2654435761u) & (tcap - 1);
	while (tab[i].key) i = (i + 1) & (tcap - 1);
	tab[i].key = key;
	tab[i].bmp = bmp;
	tcount++;
}

static uint8_t **cache_find(uint32_t key) {
	if (!tcap) return nullptr;
	uint32_t i = (key * 2654435761u) & (tcap - 1);
	while (tab[i].key) {
		if (tab[i].key == key) return &tab[i].bmp;
		i = (i + 1) & (tcap - 1);
	}
	return nullptr;
}

bool font_init(float px) {
	if (!fmain.tried) {
		if (!font_open(&fmain, cfg.font)) return false;
		font_open(&fbold, cfg.font_bold);
		gamma_init();
	}
	cache_flush();
	cur_px = px;
	if (fmain.ok) fmain.scale = stbtt_ScaleForMappingEmToPixels(&fmain.info, px);
	if (fbold.ok) fbold.scale = stbtt_ScaleForMappingEmToPixels(&fbold.info, px);
	for (int i = 0; i < nfall; i++) ffall[i].scale = stbtt_ScaleForMappingEmToPixels(&ffall[i].info, px);

	int asc, desc, gap, adv, lsb;
	stbtt_GetFontVMetrics(&fmain.info, &asc, &desc, &gap);
	stbtt_GetCodepointHMetrics(&fmain.info, 'M', &adv, &lsb);
	float s = fmain.scale;
	cw = (int)li_round(adv * s);
	ch = (int)li_round((asc - desc + gap) * s);
	baseline = (int)li_round(asc * s + gap * s * 0.5f);
	if (cw < 1) cw = 1;
	if (ch < 1) ch = 1;
	return true;
}

// font_fallback is a comma-separated list, opened lazily on the first missing glyph
static void open_fallbacks() {
	nfall = 0;
	char list[sizeof cfg.font_fallback];
	memcpy(list, cfg.font_fallback, sizeof list);
	for (char *save, *p = strtok_r(list, ",", &save); p && nfall < 4; p = strtok_r(nullptr, ",", &save)) {
		while (*p == ' ') p++;
		char *e = p + strlen(p);
		while (e > p && e[-1] == ' ') *--e = 0;
		if (font_open(&ffall[nfall], p)) {
			ffall[nfall].scale = stbtt_ScaleForMappingEmToPixels(&ffall[nfall].info, cur_px);
			nfall++;
		}
	}
}

static uint8_t *render(uint32_t cp, bool bold, int cells) {
	Font *f = (bold && fbold.ok) ? &fbold : &fmain;
	int gi = stbtt_FindGlyphIndex(&f->info, cp);
	if (!gi) {
		if (nfall < 0) open_fallbacks();
		for (int i = 0; i < nfall; i++) {
			int g2 = stbtt_FindGlyphIndex(&ffall[i].info, cp);
			if (g2) { f = &ffall[i]; gi = g2; break; }
		}
	}
	int W = cw * cells, stride = glyph_stride(cells);
	float s = f->scale;
	int x0, y0, x1, y1, adv, lsb;
	stbtt_GetGlyphBitmapBox(&f->info, gi, s, s, &x0, &y0, &x1, &y1);
	int gw = x1 - x0, gh = y1 - y0;
	if (gw <= 0 || gh <= 0) return (uint8_t *)&blank_marker;

	uint8_t *tmp = (uint8_t *)malloc((size_t)gw * gh);
	stbtt_MakeGlyphBitmap(&f->info, tmp, gw, gh, gw, s, s, gi);
	stbtt_GetGlyphHMetrics(&f->info, gi, &adv, &lsb);
	// center glyphs whose advance differs from the cell (fallback fonts, wide chars)
	int ox = x0 + (int)li_round((W - adv * s) * 0.5f);
	int oy = baseline + y0;

	uint8_t *out = (uint8_t *)calloc((size_t)stride * ch, 1);
	for (int y = 0; y < gh; y++) {
		int ty = oy + y;
		if (ty < 0 || ty >= ch) continue;
		for (int x = 0; x < gw; x++) {
			int tx = ox + x;
			if (tx < 0 || tx >= W) continue;
			out[ty * stride + tx] = tmp[y * gw + x];
		}
	}
	free(tmp);
	if (bold && !fbold.ok) {   // synthetic bold: 1px horizontal dilation
		for (int y = 0; y < ch; y++) {
			uint8_t *r = out + y * stride;
			for (int x = W - 1; x > 0; x--)
				if (r[x - 1] > r[x]) r[x] = r[x - 1];
		}
	}
	for (int i = 0; i < stride * ch; i++) out[i] = gamma_lut[out[i]];
	return out;
}

const uint8_t *glyph(uint32_t cp, bool bold, int cells) {
	if (cp <= ' ') return nullptr;
	uint8_t *b;
	if (cp < 128) {
		uint8_t **slot = &ascii[bold][cp];
		if (!*slot) *slot = render(cp, bold, 1);
		b = *slot;
	} else {
		uint32_t key = cp | (bold ? 0x80000000u : 0) | (cells == 2 ? 0x40000000u : 0);
		uint8_t **slot = cache_find(key);
		if (slot) b = *slot;
		else { b = render(cp, bold, cells); cache_put(key, b); }
	}
	return b == &blank_marker ? nullptr : b;
}
