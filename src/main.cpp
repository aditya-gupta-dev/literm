// literm (li) — a minimal, CPU-rendered Wayland terminal.
// Wayland window + shm rendering, keyboard/mouse, clipboard, pty, event loop.
#include "li.h"
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "xdg-shell-client-protocol.h"
#include "cursor-shape-v1-client-protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <malloc.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <pty.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#ifdef __SSE2__
#include <emmintrin.h>
#endif

// ---- state --------------------------------------------------------------------------
static wl_display *dpy;
static wl_compositor *comp;
static wl_shm *shm;
static xdg_wm_base *wm;
static wl_seat *seat;
static wl_keyboard *kbd;
static wl_pointer *ptr;
static wl_data_device_manager *ddm;
static wl_data_device *ddev;
static wp_cursor_shape_manager_v1 *csm;
static wp_cursor_shape_device_v1 *csd;
static wl_surface *surf;
static xdg_surface *xsurf;
static xdg_toplevel *toplevel;
static uint32_t comp_ver;

struct Buf {
	wl_buffer *wb; uint32_t *px; size_t size;
	bool busy;         // held by the compositor
	bool stale_all;    // everything / the rows set in `stale` changed in the other buffer since
	uint8_t *stale;    // per screen row
};
static Buf bufs[2];
static int last_buf = -1;
static int width, height, scale = 1, bw, bh, pad;
static float fsize;
static bool configured, frame_pending, need_full = true, focused;
static long long last_draw, sync_since;
static int drawn_view = -1;

static xkb_context *xctx;
static xkb_keymap *keymap;
static xkb_state *xst;
static bool m_ctrl, m_shift, m_alt;
static int rep_rate = 25, rep_delay = 600, rep_fd = -1;
static uint32_t rep_key;
static uint32_t key_serial;

static double mx, my;
static bool selecting;
static int mbuttons, last_mcx = -1, last_mcy = -1;
static long long last_click;
static int click_count, click_x, click_y;
static int axis_px_acc, axis_v120_acc;
static bool axis_v120_frame;

static wl_data_offer *sel_offer, *dnd_offer;
static wl_data_source *src;
static char *copy_buf;
static size_t copy_len;
static int paste_fd = -1;
static char *paste_buf;
static size_t paste_len;

static int pty = -1;
static pid_t child;
static char *wq;
static size_t wq_len, wq_cap;

static long long now_ms() {
	timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static void die(const char *m) { fprintf(stderr, "li: %s\n", m); exit(1); }

// ---- pty output queue ----------------------------------------------------------------
void pty_write(const char *s, size_t n) {
	if (pty < 0 || !n) return;
	if (!wq_len) {
		ssize_t w = write(pty, s, n);
		if (w > 0) { s += w; n -= w; }
		if (!n) return;
	}
	if (wq_len + n > wq_cap) {
		wq_cap = (wq_len + n) * 2;
		wq = (char *)realloc(wq, wq_cap);
	}
	memcpy(wq + wq_len, s, n);
	wq_len += n;
}

static void pty_flush() {
	ssize_t w = write(pty, wq, wq_len);
	if (w <= 0) return;
	memmove(wq, wq + w, wq_len - w);
	wq_len -= w;
	if (!wq_len && wq_cap > 65536) { free(wq); wq = nullptr; wq_cap = 0; }
}

static void pty_send(const char *s, size_t n) {   // user input: snap to bottom
	pty_write(s, n);
	if (T.view) term_scroll_view(-T.view);
	term_sel_clear();
}

// ---- rendering ------------------------------------------------------------------------
static uint32_t rgb_of(uint32_t c) {
	if (c & COL_RGB) return c & 0xFFFFFF;
	if (c == DEF_FG) return cfg.fg;
	if (c == DEF_BG) return cfg.bg;
	if (c < 16) return cfg.palette[c];
	if (c < 232) {
		c -= 16;
		uint32_t r = c / 36, g = (c / 6) % 6, b = c % 6;
		auto v = [](uint32_t n) -> uint32_t { return n ? 55 + 40 * n : 0; };
		return v(r) << 16 | v(g) << 8 | v(b);
	}
	uint32_t g = 8 + (c - 232) * 10;
	return g << 16 | g << 8 | g;
}

static inline uint32_t mix(uint32_t f, uint32_t b, uint32_t a) {
	uint32_t ia = 255 - a;
	uint32_t r = (((f >> 16) & 255) * a + ((b >> 16) & 255) * ia + 127) / 255;
	uint32_t g = (((f >> 8) & 255) * a + ((b >> 8) & 255) * ia + 127) / 255;
	uint32_t bl = ((f & 255) * a + (b & 255) * ia + 127) / 255;
	return r << 16 | g << 8 | bl;
}

static inline void fill(uint32_t *px, int x, int y, int w, int h, uint32_t c) {
	if (x < 0) { w += x; x = 0; }
	if (y < 0) { h += y; y = 0; }
	if (x + w > bw) w = bw - x;
	if (y + h > bh) h = bh - y;
	for (int j = 0; j < h; j++) {
		uint32_t *p = px + (size_t)(y + j) * bw + x;
		for (int i = 0; i < w; i++) p[i] = c;
	}
}

static int cursor_style() {
	switch (T.cursor_shape) {
	case 1: case 2: return 0;
	case 3: case 4: return 2;
	case 5: case 6: return 1;
	default: return cfg.cursor_style;
	}
}

// Blend one glyph over its (already painted) background.
static void blit(uint32_t *p, const uint8_t *g, int w, int h, int stride, uint32_t fg, bool padded) {
#ifdef __SSE2__
	if (padded) {   // 4 pixels at a time, same rounding as mix(); alpha 0 leaves a pixel unchanged
		const __m128i zero = _mm_setzero_si128(), full = _mm_set1_epi16(255), half = _mm_set1_epi16(127);
		const __m128i div = _mm_set1_epi16((short)0x8081);   // x / 255 == x * 0x8081 >> 23 for 16-bit x
		const __m128i f = _mm_unpacklo_epi8(_mm_set1_epi32((int)fg), zero);
		for (int j = 0; j < h; j++, p += bw, g += stride)
			for (int i = 0; i < w; i += 4) {
				int a4;
				memcpy(&a4, g + i, 4);
				if (!a4) continue;
				__m128i a = _mm_cvtsi32_si128(a4);
				a = _mm_unpacklo_epi8(a, a);
				a = _mm_unpacklo_epi16(a, a);   // aaaa bbbb cccc dddd
				__m128i a0 = _mm_unpacklo_epi8(a, zero), a1 = _mm_unpackhi_epi8(a, zero);
				__m128i d = _mm_loadu_si128((__m128i *)(p + i));
				__m128i lo = _mm_add_epi16(_mm_mullo_epi16(f, a0),
					_mm_mullo_epi16(_mm_unpacklo_epi8(d, zero), _mm_sub_epi16(full, a0)));
				__m128i hi = _mm_add_epi16(_mm_mullo_epi16(f, a1),
					_mm_mullo_epi16(_mm_unpackhi_epi8(d, zero), _mm_sub_epi16(full, a1)));
				lo = _mm_srli_epi16(_mm_mulhi_epu16(_mm_add_epi16(lo, half), div), 7);
				hi = _mm_srli_epi16(_mm_mulhi_epu16(_mm_add_epi16(hi, half), div), 7);
				_mm_storeu_si128((__m128i *)(p + i), _mm_packus_epi16(lo, hi));
			}
		return;
	}
#endif
	(void)padded;
	for (int j = 0; j < h; j++, p += bw, g += stride)
		for (int i = 0; i < w; i++)
			if (g[i]) p[i] = g[i] == 255 ? fg : mix(fg, p[i], g[i]);
}

// `clean`: the row's pixels are all cfg.bg already.
static void draw_row(uint32_t *px, int y, int curx, bool clean) {
	struct Colors { uint32_t fg, bg; };
	static Colors *col;
	static int ncol;
	if (ncol < T.cols) { ncol = T.cols; col = (Colors *)realloc(col, sizeof(Colors) * ncol); }

	int len, sel0, sel1;
	const Cell *l = term_view_line(y, &len);
	if (len > T.cols) len = T.cols;
	term_sel_span(T.sb_total - T.view + y, &sel0, &sel1);
	int py = pad + y * ch, h = py + ch > bh ? bh - py : ch;
	if (h <= 0) return;
	int thick = ch / 14 > 0 ? ch / 14 : 1;
	int cs = cursor_style();
	bool block = focused && cs == 0;

	// colors of each cell
	Cell prev{ 0, DEF_FG, DEF_BG };
	Colors pc{ cfg.fg, cfg.bg };
	bool plain = clean;
	for (int x = 0; x < T.cols; x++) {
		if (x < len) {
			const Cell &c = l[x];
			if (((c.cp ^ prev.cp) & A_MASK) || c.fg != prev.fg || c.bg != prev.bg) {
				prev = c;
				pc = Colors{ rgb_of(c.fg), rgb_of(c.bg) };
				if (c.cp & A_REVERSE) { uint32_t t = pc.fg; pc.fg = pc.bg; pc.bg = t; }
				if (c.cp & A_FAINT) pc.fg = mix(pc.fg, pc.bg, 140);
				if (c.cp & A_INVIS) pc.fg = pc.bg;
			}
		} else pc = Colors{ cfg.fg, cfg.bg };
		col[x] = pc;
		if (x >= sel0 && x <= sel1) col[x].bg = cfg.selection;
		if (x == curx && block) col[x] = Colors{ cfg.bg, cfg.cursor };
		if (col[x].bg != cfg.bg) plain = false;
		if (x < len && (l[x].cp & A_WIDE) && x + 1 < T.cols) { col[x + 1] = col[x]; x++; }
	}

	// background: paint the top scanline, then copy it down
	if (!plain) {
		uint32_t *top = px + (size_t)py * bw;
		int x1 = pad + T.cols * cw < bw ? pad + T.cols * cw : bw;
		for (int x = 0, i = pad; x < T.cols; x++)
			for (int e = i + cw < x1 ? i + cw : x1; i < e; i++) top[i] = col[x].bg;
		if (x1 > pad)
			for (int j = 1; j < h; j++) memcpy(top + (size_t)j * bw + pad, top + pad, (size_t)(x1 - pad) * 4);
	}

	for (int x = 0; x < T.cols; x++) {
		if (x >= len && curx < x) break;   // only blanks left
		uint32_t c = x < len ? l[x].cp : ' ';
		if (c & A_WDUMMY) c = (c & A_MASK) | ' ';   // lost its wide half
		uint32_t cp = c & CP_MASK, fg = col[x].fg;
		int cells = (c & A_WIDE) && x + 1 < T.cols ? 2 : 1;
		int px0 = pad + x * cw, W = cw * cells;
		if (cp > ' ' && !(c & A_INVIS)) {
			const uint8_t *g = glyph(cp, c & A_BOLD, cells);
			int stride = glyph_stride(cells);
			bool padded = px0 + stride <= bw;
			if (g) blit(px + (size_t)py * bw + px0, g, px0 + W > bw ? bw - px0 : W, h, stride, fg, padded);
		}
		if (c & A_UNDER) fill(px, px0, py + baseline + thick, W, thick, fg);
		if (c & A_STRIKE) fill(px, px0, py + ch / 2, W, thick, fg);
		if (x == curx && !block) {
			int t = scale > 1 ? 2 * scale : 2;
			if (!focused) {   // hollow box when unfocused
				fill(px, px0, py, W, 1, cfg.cursor);
				fill(px, px0, py + ch - 1, W, 1, cfg.cursor);
				fill(px, px0, py, 1, ch, cfg.cursor);
				fill(px, px0 + W - 1, py, 1, ch, cfg.cursor);
			} else if (cs == 1) fill(px, px0, py, t, ch, cfg.cursor);
			else fill(px, px0, py + ch - t, W, t, cfg.cursor);
		}
		if (cells == 2) x++;
	}
}

static void buf_release(void *data, wl_buffer *) { ((Buf *)data)->busy = false; }
static const wl_buffer_listener buf_lis = { .release = buf_release };

static void buf_destroy(Buf *b) {
	if (b->wb) wl_buffer_destroy(b->wb);
	if (b->px) munmap(b->px, b->size);
	free(b->stale);
	*b = Buf{};
}
static void bufs_destroy() {
	for (Buf &b : bufs) buf_destroy(&b);
	last_buf = -1;
}

// Idle: the compositor has its own copy of every buffer it released, and draw() can rebuild
// the pixels from the grid, so hand the memory back.
static bool bufs_trimmed;
static void bufs_trim() {
	for (int i = 0; i < 2; i++) {
		if (!bufs[i].wb || bufs[i].busy) continue;
		buf_destroy(&bufs[i]);
		if (i == last_buf) last_buf = -1;
	}
	malloc_trim(0);
	bufs_trimmed = true;
}

static bool buf_create(Buf *b) {
	size_t stride = (size_t)bw * 4, size = stride * bh;
	int fd = memfd_create("li", MFD_CLOEXEC);
	if (fd < 0) return false;
	if (ftruncate(fd, size) < 0) { close(fd); return false; }
	void *p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) { close(fd); return false; }
	wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)size);
	b->wb = wl_shm_pool_create_buffer(pool, 0, bw, bh, (int32_t)stride, WL_SHM_FORMAT_XRGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);
	b->px = (uint32_t *)p;
	b->size = size;
	b->busy = false;
	b->stale_all = false;
	b->stale = (uint8_t *)calloc(T.rows, 1);
	wl_buffer_add_listener(b->wb, &buf_lis, b);
	return true;
}

static void frame_done(void *, wl_callback *cb, uint32_t) {
	wl_callback_destroy(cb);
	frame_pending = false;
}
static const wl_callback_listener frame_lis = { .done = frame_done };

static int drawn_cy = -1;

static bool draw() {
	// pick a free buffer, preferring the last one (its content is current)
	int bi = -1;
	if (last_buf >= 0 && !bufs[last_buf].busy) bi = last_buf;
	else {
		for (int i = 0; i < 2; i++)
			if (i != last_buf && (!bufs[i].wb || !bufs[i].busy)) { bi = i; break; }
	}
	if (bi < 0) return false;
	Buf *b = &bufs[bi], *o = last_buf >= 0 ? &bufs[last_buf] : nullptr;
	bool full = need_full || T.view != drawn_view || T.view > 0;   // the whole window changed
	bool fresh = !b->wb;
	if (fresh && !buf_create(b)) return false;
	bool redraw = full || !o;           // paint every row
	bool zeroed = fresh && !cfg.bg;     // a new buffer is black already
	uint32_t *px = b->px;

	int cy = T.c.y + T.view;
	bool show = T.cursor_visible && cy < T.rows;
	if (drawn_cy >= 0 && drawn_cy < T.rows) T.dirty[drawn_cy] = 1;
	if (show) T.dirty[cy] = 1;

	if (redraw) {
		if (!zeroed) fill(px, 0, 0, bw, bh, cfg.bg);
	} else if (o != b) {   // catch up with what was drawn into the other buffer
		if (fresh || b->stale_all) memcpy(px, o->px, b->size);
		else
			for (int y = 0; y < T.rows; y++) {
				if (!b->stale[y] || T.dirty[y]) continue;
				int py = pad + y * ch, h = py + ch > bh ? bh - py : ch;
				if (h > 0) memcpy(px + (size_t)py * bw, o->px + (size_t)py * bw, (size_t)h * bw * 4);
			}
	}
	Buf *other = &bufs[!bi];
	if (redraw) other->stale_all = true;
	b->stale_all = false;
	memset(b->stale, 0, T.rows);

	bool any = false;
	int run = -1;   // first row of the current run of changed rows
	for (int y = 0; y <= T.rows; y++) {
		bool d = y < T.rows && T.dirty[y];
		if (y < T.rows && (d || redraw)) draw_row(px, y, show && y == cy ? T.c.x : -1, redraw);
		if (d) {
			T.dirty[y] = 0;
			if (other->stale) other->stale[y] = 1;
			any = true;
			if (run < 0) run = y;
		} else if (run >= 0) {
			if (!full) wl_surface_damage_buffer(surf, 0, pad + run * ch, bw, (y - run) * ch);
			run = -1;
		}
	}
	drawn_cy = show ? cy : -1;
	if (T.view > 0 && T.sb_count) {   // slim scroll indicator on the right edge
		int track = bh - 2 * pad, total = T.sb_count + T.rows;
		int th = track * T.rows / total;
		if (th < ch) th = ch;
		int top = pad + (track - th) * (T.sb_count - T.view) / (T.sb_count ? T.sb_count : 1);
		fill(px, bw - 3 * scale, 0, 3 * scale, bh, cfg.bg);
		fill(px, bw - 3 * scale, top, 2 * scale, th, cfg.palette[8]);
	}
	T.changed = false;
	need_full = false;
	drawn_view = T.view;
	last_buf = bi;
	bufs_trimmed = false;
	last_draw = now_ms();
	if (!full && !any) return true;   // nothing visible changed

	wl_surface_attach(surf, b->wb, 0, 0);
	if (full) wl_surface_damage_buffer(surf, 0, 0, bw, bh);
	wl_callback *cb = wl_surface_frame(surf);
	wl_callback_add_listener(cb, &frame_lis, nullptr);
	frame_pending = true;
	wl_surface_commit(surf);
	b->busy = true;
	return true;
}

enum { IDLE_MS = 3000 };   // buffers are released after this long without drawing

// Returns a poll timeout (ms) if a draw is due later, -1 otherwise.
static int maybe_draw() {
	if (!configured) return -1;
	long long t = now_ms();
	if (!(need_full || T.changed)) {
		if (bufs_trimmed) return -1;
		if (t - last_draw < IDLE_MS) return (int)(IDLE_MS - (t - last_draw));
		bufs_trim();   // once per idle period, then sleep until something happens
		return -1;
	}
	if (T.sync) {
		if (!sync_since) sync_since = t;
		if (t - sync_since < 150) return (int)(150 - (t - sync_since));
	} else sync_since = 0;
	if (frame_pending) return -1;
	int minint = 1000 / cfg.fps;
	if (t - last_draw < minint) return (int)(minint - (t - last_draw));
	draw();
	return -1;
}

// ---- layout ------------------------------------------------------------------------
static void relayout() {
	bw = width * scale;
	bh = height * scale;
	pad = cfg.padding * scale;
	int cols = (bw - 2 * pad) / cw, rows = (bh - 2 * pad) / ch;
	if (cols < 2) cols = 2;
	if (rows < 1) rows = 1;
	if (!T.rows) term_init(cols, rows, cfg.scrollback);
	else term_resize(cols, rows);
	if (pty >= 0) {
		winsize ws = { (unsigned short)rows, (unsigned short)cols, (unsigned short)bw, (unsigned short)bh };
		ioctl(pty, TIOCSWINSZ, &ws);
	}
	bufs_destroy();
	need_full = true;
	drawn_cy = -1;
}

static void set_font_size(float s) {
	if (s < 6) s = 6;
	if (s > 96) s = 96;
	fsize = s;
	font_init(fsize * scale);
	if (configured) relayout();
}

// ---- shell --------------------------------------------------------------------------
static const char *login_shell() {
	if (cfg.shell[0]) return cfg.shell;
	passwd *pw = getpwuid(getuid());
	if (pw && pw->pw_shell && *pw->pw_shell) return pw->pw_shell;
	const char *s = getenv("SHELL");
	return s && *s ? s : "/bin/sh";
}

// The directory last worked in, shared by all windows: $XDG_STATE_HOME/literm/last_dir.
// Written when the focused window's shell changes directory and when a window gets focus,
// so a new window follows whichever one was used last.
static bool dir_state_path(char *out, size_t cap, bool create) {
	const char *xdg = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
	int n;
	if (xdg && *xdg == '/') n = snprintf(out, cap, "%s", xdg);
	else if (home && *home) n = snprintf(out, cap, "%s/.local/state", home);
	else return false;
	if (n < 0 || (size_t)n + sizeof "/literm/last_dir" > cap) return false;
	strcpy(out + n, "/literm");
	if (create && mkdir(out, 0700) < 0 && errno == ENOENT) {   // no state directory yet
		for (char *p = out + 1; (p = strchr(p, '/')); p++) { *p = 0; mkdir(out, 0700); *p = '/'; }
		mkdir(out, 0700);
	}
	strcat(out, "/last_dir");
	return true;
}

static void dir_save(bool force) {
	static char last[PATH_MAX];
	if (!cfg.restore_dir || child <= 0) return;
	char link[32], cwd[PATH_MAX], path[PATH_MAX], tmp[PATH_MAX + 16];
	snprintf(link, sizeof link, "/proc/%d/cwd", (int)child);
	ssize_t n = readlink(link, cwd, sizeof cwd - 1);
	if (n <= 0) return;
	cwd[n] = 0;
	if (!force && !strcmp(cwd, last)) return;
	strcpy(last, cwd);
	if (access(cwd, X_OK) || !dir_state_path(path, sizeof path, true)) return;   // e.g. deleted
	snprintf(tmp, sizeof tmp, "%s.%d", path, (int)getpid());
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) return;
	bool ok = write(fd, cwd, n) == n;
	close(fd);
	if (!ok || rename(tmp, path) < 0) unlink(tmp);
}

// Where the shell should start; false: right here. Launchers start li in $HOME or /; anywhere
// else was chosen on purpose (`cd project; li`) and is kept.
static bool dir_load(char *path, size_t cap) {
	char cwd[PATH_MAX], real[PATH_MAX];
	const char *home = getenv("HOME");
	if (!cfg.restore_dir || !dir_state_path(path, cap, false)) return false;
	if (getcwd(cwd, sizeof cwd) && strcmp(cwd, "/") && !(home && realpath(home, real) && !strcmp(cwd, real))) return false;
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return false;
	ssize_t n = read(fd, path, cap - 1);
	close(fd);
	if (n <= 0) return false;
	path[n] = 0;
	return true;
}

static void fish_quote(char *out, size_t cap, const char *s) {   // 'single quoted'
	size_t n = 0;
	out[n++] = '\'';
	for (; *s && n + 3 < cap; s++) {
		if (*s == '\'' || *s == '\\') out[n++] = '\\';
		out[n++] = *s;
	}
	out[n++] = '\'';
	out[n] = 0;
}

static void spawn() {
	winsize ws = { (unsigned short)T.rows, (unsigned short)T.cols, (unsigned short)bw, (unsigned short)bh };
	char dir[PATH_MAX];
	bool moved = dir_load(dir, sizeof dir);   // before the fork: a focus event may rewrite it
	child = forkpty(&pty, nullptr, nullptr, &ws);
	if (child < 0) die("forkpty failed");
	if (child == 0) {
		setenv("TERM", "xterm-256color", 1);
		setenv("COLORTERM", "truecolor", 1);
		setenv("TERM_PROGRAM", "literm", 1);
		unsetenv("COLUMNS");
		unsetenv("LINES");
		signal(SIGCHLD, SIG_DFL);
		signal(SIGPIPE, SIG_DFL);
		if (moved && chdir(dir) == 0) setenv("PWD", dir, 1);
		const char *sh = login_shell();
		const char *base = strrchr(sh, '/');
		base = base ? base + 1 : sh;
		static char script[2048], sym[96];
		if (!strcmp(base, "fish")) {
			fish_quote(sym, sizeof sym, cfg.prompt_symbol);
			int n = snprintf(script, sizeof script,
				"set -g fish_autosuggestion_enabled %d\n"
				"set -g fish_color_autosuggestion brblack\n",
				cfg.autocomplete ? 1 : 0);
			if (cfg.prompt)
				snprintf(script + n, sizeof script - n,
					"function fish_prompt\n"
					"  set -l s $status\n"
					"  set -l d (string replace -r '.*/' '' -- $PWD)\n"
					"  test \"$PWD\" = \"$HOME\"; and set d '~'\n"
					"  test \"$PWD\" = /; and set d /\n"
					"  printf '%%s%%s%%s\\n' (set_color --bold) $d (set_color normal)\n"
					"  test $s -ne 0; and set_color red\n"
					"  printf '%%s ' %s\n"
					"  set_color normal\n"
					"end\n"
					"function fish_right_prompt; end\n"
					"function fish_mode_prompt; end\n",
					sym);
			execl(sh, sh, "-C", script, (char *)nullptr);
		} else if (!strcmp(base, "bash")) {
			const char *rt = getenv("XDG_RUNTIME_DIR");
			char path[512];
			snprintf(path, sizeof path, "%s/literm-%d.bashrc", rt && *rt ? rt : "/tmp", (int)getuid());
			FILE *f = fopen(path, "w");
			if (f) {
				fprintf(f, "[ -f ~/.bashrc ] && . ~/.bashrc\n");
				if (cfg.prompt) fprintf(f, "PS1='\\[\\e[1m\\]\\W\\[\\e[0m\\]\\n%s '\n", cfg.prompt_symbol);
				fprintf(f, cfg.autocomplete ? "bind 'set show-all-if-ambiguous on'\n"
				                            : "bind 'set disable-completion on'\n");
				fclose(f);
				execl(sh, sh, "--rcfile", path, "-i", (char *)nullptr);
			}
		}
		execl(sh, sh, (char *)nullptr);
		execl("/bin/sh", "sh", (char *)nullptr);
		_exit(127);
	}
	fcntl(pty, F_SETFL, fcntl(pty, F_GETFL) | O_NONBLOCK);
	fcntl(pty, F_SETFD, FD_CLOEXEC);
}

// ---- clipboard ----------------------------------------------------------------------
enum { MIME_UTF8 = 1, MIME_UTF8_STRING = 2, MIME_TEXT = 4 };

static void offer_offer(void *, wl_data_offer *o, const char *mime) {
	intptr_t f = (intptr_t)wl_data_offer_get_user_data(o);
	if (!strcmp(mime, "text/plain;charset=utf-8")) f |= MIME_UTF8;
	else if (!strcmp(mime, "UTF8_STRING")) f |= MIME_UTF8_STRING;
	else if (!strcmp(mime, "text/plain")) f |= MIME_TEXT;
	wl_data_offer_set_user_data(o, (void *)f);
}
static void offer_source_actions(void *, wl_data_offer *, uint32_t) {}
static void offer_action(void *, wl_data_offer *, uint32_t) {}
static const wl_data_offer_listener offer_lis = {
	.offer = offer_offer, .source_actions = offer_source_actions, .action = offer_action,
};

static void dd_data_offer(void *, wl_data_device *, wl_data_offer *o) {
	wl_data_offer_add_listener(o, &offer_lis, nullptr);
}
static void dd_enter(void *, wl_data_device *, uint32_t, wl_surface *, wl_fixed_t, wl_fixed_t, wl_data_offer *o) {
	if (dnd_offer) wl_data_offer_destroy(dnd_offer);
	dnd_offer = o;
}
static void dd_leave(void *, wl_data_device *) {
	if (dnd_offer) wl_data_offer_destroy(dnd_offer);
	dnd_offer = nullptr;
}
static void dd_motion(void *, wl_data_device *, uint32_t, wl_fixed_t, wl_fixed_t) {}
static void dd_drop(void *, wl_data_device *) {}
static void dd_selection(void *, wl_data_device *, wl_data_offer *o) {
	if (sel_offer && sel_offer != o) wl_data_offer_destroy(sel_offer);
	sel_offer = o;
}
static const wl_data_device_listener dd_lis = {
	.data_offer = dd_data_offer, .enter = dd_enter, .leave = dd_leave,
	.motion = dd_motion, .drop = dd_drop, .selection = dd_selection,
};

static void src_target(void *, wl_data_source *, const char *) {}
static void src_send(void *, wl_data_source *, const char *, int32_t fd) {
	size_t off = 0;
	while (off < copy_len) {
		ssize_t w = write(fd, copy_buf + off, copy_len - off);
		if (w <= 0) { if (w < 0 && errno == EINTR) continue; break; }
		off += w;
	}
	close(fd);
}
static void src_cancelled(void *, wl_data_source *s) {
	wl_data_source_destroy(s);
	if (s == src) { src = nullptr; free(copy_buf); copy_buf = nullptr; copy_len = 0; }
}
static void src_dnd_drop(void *, wl_data_source *) {}
static void src_dnd_finished(void *, wl_data_source *) {}
static void src_action(void *, wl_data_source *, uint32_t) {}
static const wl_data_source_listener src_lis = {
	.target = src_target, .send = src_send, .cancelled = src_cancelled,
	.dnd_drop_performed = src_dnd_drop, .dnd_finished = src_dnd_finished, .action = src_action,
};

static void copy_selection() {
	size_t n;
	char *t = term_sel_text(&n);
	if (!t || !ddm || !ddev) { free(t); return; }
	if (src) { wl_data_source_destroy(src); src = nullptr; }
	free(copy_buf);
	copy_buf = t;
	copy_len = n;
	src = wl_data_device_manager_create_data_source(ddm);
	wl_data_source_add_listener(src, &src_lis, nullptr);
	wl_data_source_offer(src, "text/plain;charset=utf-8");
	wl_data_source_offer(src, "UTF8_STRING");
	wl_data_source_offer(src, "text/plain");
	wl_data_device_set_selection(ddev, src, key_serial);
}

static void paste_text(const char *s, size_t n) {
	if (T.bracketed) pty_write("\033[200~", 6);
	// newlines become carriage returns, as typed
	char tmp[4096];
	size_t k = 0;
	for (size_t i = 0; i < n; i++) {
		char c = s[i];
		if (c == '\r' && i + 1 < n && s[i + 1] == '\n') continue;
		if (c == '\n') c = '\r';
		if (T.bracketed && c == 0x1b) continue;   // no escaping the paste bracket
		tmp[k++] = c;
		if (k == sizeof tmp) { pty_write(tmp, k); k = 0; }
	}
	pty_write(tmp, k);
	if (T.bracketed) pty_write("\033[201~", 6);
	if (T.view) term_scroll_view(-T.view);
}

static void paste() {
	if (src && copy_buf) { paste_text(copy_buf, copy_len); return; }   // our own selection
	if (!sel_offer || paste_fd >= 0) return;
	intptr_t f = (intptr_t)wl_data_offer_get_user_data(sel_offer);
	const char *mime = (f & MIME_UTF8) ? "text/plain;charset=utf-8"
	                 : (f & MIME_UTF8_STRING) ? "UTF8_STRING" : (f & MIME_TEXT) ? "text/plain" : nullptr;
	if (!mime) return;
	int p[2];
	if (pipe2(p, O_CLOEXEC | O_NONBLOCK) < 0) return;
	wl_data_offer_receive(sel_offer, mime, p[1]);
	close(p[1]);
	wl_display_flush(dpy);
	paste_fd = p[0];
	paste_len = 0;
}

static void paste_read() {
	char b[4096];
	for (;;) {
		ssize_t r = read(paste_fd, b, sizeof b);
		if (r > 0) {
			paste_buf = (char *)realloc(paste_buf, paste_len + r);
			memcpy(paste_buf + paste_len, b, r);
			paste_len += r;
			continue;
		}
		if (r < 0 && errno == EAGAIN) return;
		if (r < 0 && errno == EINTR) continue;
		break;
	}
	close(paste_fd);
	paste_fd = -1;
	paste_text(paste_buf, paste_len);
	free(paste_buf);
	paste_buf = nullptr;
	paste_len = 0;
}

// ---- keyboard -----------------------------------------------------------------------
static void send_key(const char *s, size_t n) { pty_send(s, n); }

static void key_seq(char final, int num, bool ss3_ok) {
	int m = 1 + (m_shift ? 1 : 0) + (m_alt ? 2 : 0) + (m_ctrl ? 4 : 0);
	char b[32];
	int n;
	if (num) n = m > 1 ? snprintf(b, sizeof b, "\033[%d;%d~", num, m) : snprintf(b, sizeof b, "\033[%d~", num);
	else if (m > 1) n = snprintf(b, sizeof b, "\033[1;%d%c", m, final);
	else if (ss3_ok) n = snprintf(b, sizeof b, "\033O%c", final);
	else n = snprintf(b, sizeof b, "\033[%c", final);
	send_key(b, n);
}

static void handle_key(uint32_t kc) {
	xkb_keysym_t sym = xkb_state_key_get_one_sym(xst, kc);
	if (m_ctrl && m_shift) {
		switch (sym) {
		case XKB_KEY_C: case XKB_KEY_c: copy_selection(); return;
		case XKB_KEY_V: case XKB_KEY_v: paste(); return;
		case XKB_KEY_plus: case XKB_KEY_equal: set_font_size(fsize + 1); return;
		case XKB_KEY_underscore: case XKB_KEY_minus: set_font_size(fsize - 1); return;
		case XKB_KEY_parenright: case XKB_KEY_0: set_font_size(cfg.font_size); return;
		}
	}
	if (m_shift && !m_ctrl && !m_alt && !T.altscreen) {
		switch (sym) {
		case XKB_KEY_Prior: term_scroll_view(T.rows - 1); return;
		case XKB_KEY_Next: term_scroll_view(-(T.rows - 1)); return;
		case XKB_KEY_Home: term_scroll_view(T.sb_count); return;
		case XKB_KEY_End: term_scroll_view(-T.view); return;
		}
	}
	switch (sym) {
	case XKB_KEY_Up: case XKB_KEY_KP_Up: key_seq('A', 0, T.appcursor); return;
	case XKB_KEY_Down: case XKB_KEY_KP_Down: key_seq('B', 0, T.appcursor); return;
	case XKB_KEY_Right: case XKB_KEY_KP_Right: key_seq('C', 0, T.appcursor); return;
	case XKB_KEY_Left: case XKB_KEY_KP_Left: key_seq('D', 0, T.appcursor); return;
	case XKB_KEY_Home: case XKB_KEY_KP_Home: key_seq('H', 0, T.appcursor); return;
	case XKB_KEY_End: case XKB_KEY_KP_End: key_seq('F', 0, T.appcursor); return;
	case XKB_KEY_Insert: case XKB_KEY_KP_Insert: key_seq(0, 2, false); return;
	case XKB_KEY_Delete: case XKB_KEY_KP_Delete: key_seq(0, 3, false); return;
	case XKB_KEY_Prior: case XKB_KEY_KP_Prior: key_seq(0, 5, false); return;
	case XKB_KEY_Next: case XKB_KEY_KP_Next: key_seq(0, 6, false); return;
	case XKB_KEY_F1: key_seq('P', 0, true); return;
	case XKB_KEY_F2: key_seq('Q', 0, true); return;
	case XKB_KEY_F3: key_seq('R', 0, true); return;
	case XKB_KEY_F4: key_seq('S', 0, true); return;
	case XKB_KEY_F5: key_seq(0, 15, false); return;
	case XKB_KEY_F6: key_seq(0, 17, false); return;
	case XKB_KEY_F7: key_seq(0, 18, false); return;
	case XKB_KEY_F8: key_seq(0, 19, false); return;
	case XKB_KEY_F9: key_seq(0, 20, false); return;
	case XKB_KEY_F10: key_seq(0, 21, false); return;
	case XKB_KEY_F11: key_seq(0, 23, false); return;
	case XKB_KEY_F12: key_seq(0, 24, false); return;
	case XKB_KEY_ISO_Left_Tab: send_key("\033[Z", 3); return;
	case XKB_KEY_BackSpace:
		if (m_ctrl) send_key(m_alt ? "\033\x08" : "\x08", m_alt ? 2 : 1);
		else send_key(m_alt ? "\033\x7f" : "\x7f", m_alt ? 2 : 1);
		return;
	case XKB_KEY_Return: case XKB_KEY_KP_Enter:
		send_key(m_alt ? "\033\r" : "\r", m_alt ? 2 : 1);
		return;
	}
	char b[64];   // b[0] reserved for the Alt (ESC) prefix
	int n;
	if (m_ctrl && (sym == XKB_KEY_space || sym == XKB_KEY_at)) { b[1] = 0; n = 1; }
	else n = xkb_state_key_get_utf8(xst, kc, b + 1, sizeof b - 1);
	if (n <= 0) return;
	b[0] = 0x1b;
	if (m_alt) send_key(b, n + 1);
	else send_key(b + 1, n);
}

static void rep_arm(uint32_t kc) {
	rep_key = kc;
	itimerspec its{};
	if (kc && rep_rate > 0) {
		its.it_value.tv_sec = rep_delay / 1000;
		its.it_value.tv_nsec = (rep_delay % 1000) * 1000000L;
		its.it_interval.tv_nsec = 1000000000L / rep_rate;
	}
	timerfd_settime(rep_fd, 0, &its, nullptr);
}

static void kb_keymap(void *, wl_keyboard *, uint32_t fmt, int32_t fd, uint32_t size) {
	if (fmt != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) { close(fd); return; }
	char *map = (char *)mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (map == MAP_FAILED) return;
	xkb_keymap *km = xkb_keymap_new_from_string(xctx, map, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
	munmap(map, size);
	if (!km) return;
	if (xst) xkb_state_unref(xst);
	if (keymap) xkb_keymap_unref(keymap);
	keymap = km;
	xst = xkb_state_new(km);
	malloc_trim(0);   // hand the keymap compiler's scratch memory back to the OS
}
static void kb_enter(void *, wl_keyboard *, uint32_t serial, wl_surface *, wl_array *) {
	key_serial = serial;
	focused = true;
	T.changed = true;
	dir_save(true);
	if (T.focus_events) pty_write("\033[I", 3);
}
static void kb_leave(void *, wl_keyboard *, uint32_t, wl_surface *) {
	focused = false;
	T.changed = true;
	rep_arm(0);
	if (T.focus_events) pty_write("\033[O", 3);
}
static void kb_key(void *, wl_keyboard *, uint32_t serial, uint32_t, uint32_t key, uint32_t st) {
	if (!xst) return;
	key_serial = serial;
	uint32_t kc = key + 8;
	if (st == WL_KEYBOARD_KEY_STATE_PRESSED) {
		handle_key(kc);
		rep_arm(xkb_keymap_key_repeats(keymap, kc) ? kc : 0);
	} else if (kc == rep_key) rep_arm(0);
}
static void kb_mods(void *, wl_keyboard *, uint32_t, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t grp) {
	if (!xst) return;
	xkb_state_update_mask(xst, dep, lat, lock, 0, 0, grp);
	m_ctrl = xkb_state_mod_name_is_active(xst, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
	m_shift = xkb_state_mod_name_is_active(xst, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0;
	m_alt = xkb_state_mod_name_is_active(xst, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0;
}
static void kb_repeat(void *, wl_keyboard *, int32_t rate, int32_t delay) {
	rep_rate = rate;
	rep_delay = delay;
}
static const wl_keyboard_listener kb_lis = {
	.keymap = kb_keymap, .enter = kb_enter, .leave = kb_leave,
	.key = kb_key, .modifiers = kb_mods, .repeat_info = kb_repeat,
};

// ---- pointer --------------------------------------------------------------------------
static void cell_at(int *cx, int *cy) {
	int x = ((int)(mx * scale) - pad) / cw, y = ((int)(my * scale) - pad) / ch;
	*cx = x < 0 ? 0 : x >= T.cols ? T.cols - 1 : x;
	*cy = y < 0 ? 0 : y >= T.rows ? T.rows - 1 : y;
}

static bool mouse_reporting() { return T.mouse && !m_shift; }

static void mouse_report(int b, bool press, bool motion) {
	int cx, cy;
	cell_at(&cx, &cy);
	if (m_shift) b += 4;
	if (m_alt) b += 8;
	if (m_ctrl) b += 16;
	if (motion) b += 32;
	char s[48];
	int n;
	if (T.mouse_sgr) n = snprintf(s, sizeof s, "\033[<%d;%d;%d%c", b, cx + 1, cy + 1, press ? 'M' : 'm');
	else {
		if (cx > 222 || cy > 222) return;
		if (!press) b = (b & ~3) | 3;
		n = snprintf(s, sizeof s, "\033[M%c%c%c", 32 + b, 33 + cx, 33 + cy);
	}
	pty_write(s, n);
}

static void ptr_enter(void *, wl_pointer *, uint32_t serial, wl_surface *, wl_fixed_t x, wl_fixed_t y) {
	mx = wl_fixed_to_double(x);
	my = wl_fixed_to_double(y);
	if (csd) wp_cursor_shape_device_v1_set_shape(csd, serial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT);
}
static void ptr_leave(void *, wl_pointer *, uint32_t, wl_surface *) {}
static void ptr_motion(void *, wl_pointer *, uint32_t, wl_fixed_t x, wl_fixed_t y) {
	mx = wl_fixed_to_double(x);
	my = wl_fixed_to_double(y);
	int cx, cy;
	cell_at(&cx, &cy);
	if (mouse_reporting()) {
		if (cx == last_mcx && cy == last_mcy) return;
		last_mcx = cx; last_mcy = cy;
		if (T.mouse == 1003 || (T.mouse == 1002 && mbuttons)) {
			int b = (mbuttons & 1) ? 0 : (mbuttons & 2) ? 1 : (mbuttons & 4) ? 2 : 3;
			mouse_report(b, true, true);
		}
		return;
	}
	if (selecting) term_sel_extend(cx, cy);
}
static void ptr_button(void *, wl_pointer *, uint32_t, uint32_t, uint32_t button, uint32_t st) {
	bool press = st == WL_POINTER_BUTTON_STATE_PRESSED;
	int b = button == BTN_LEFT ? 0 : button == BTN_MIDDLE ? 1 : button == BTN_RIGHT ? 2 : -1;
	if (b < 0) return;
	if (press) mbuttons |= 1 << b; else mbuttons &= ~(1 << b);
	if (mouse_reporting()) {
		if (T.mouse == 9 && !press) return;
		mouse_report(b, press, false);
		return;
	}
	if (b != 0) return;
	if (!press) { selecting = false; return; }
	int cx, cy;
	cell_at(&cx, &cy);
	long long t = now_ms();
	if (t - last_click < 400 && cx == click_x && cy == click_y) click_count = click_count % 3 + 1;
	else click_count = 1;
	last_click = t; click_x = cx; click_y = cy;
	term_sel_start(cx, cy, click_count - 1);
	selecting = true;
}
static void ptr_axis(void *, wl_pointer *, uint32_t, uint32_t axis, wl_fixed_t v) {
	if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) axis_px_acc += (int)(wl_fixed_to_double(v) * scale);
}
static void scroll_lines(int n) {   // n > 0: down (towards newer)
	if (!n) return;
	if (mouse_reporting()) {
		for (int i = 0; i < (n < 0 ? -n : n) && i < 10; i++) mouse_report(n < 0 ? 64 : 65, true, false);
	} else if (T.altscreen) {
		for (int i = 0; i < (n < 0 ? -n : n) && i < 10; i++) key_seq(n < 0 ? 'A' : 'B', 0, T.appcursor);
	} else term_scroll_view(-n);
}
static void ptr_frame(void *, wl_pointer *) {
	int n = 0;
	if (axis_v120_frame) {
		n = axis_v120_acc * 3 / 120;
		axis_v120_acc -= n * 120 / 3;
		axis_px_acc = 0;
	} else {
		n = axis_px_acc / ch;
		axis_px_acc -= n * ch;
	}
	axis_v120_frame = false;
	scroll_lines(n);
}
static void ptr_axis_source(void *, wl_pointer *, uint32_t) {}
static void ptr_axis_stop(void *, wl_pointer *, uint32_t, uint32_t axis) {
	if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) axis_px_acc = 0;
}
static void ptr_axis_discrete(void *, wl_pointer *, uint32_t, int32_t) {}
static void ptr_axis_v120(void *, wl_pointer *, uint32_t axis, int32_t v) {
	if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
	axis_v120_acc += v;
	axis_v120_frame = true;
}
static void ptr_axis_dir(void *, wl_pointer *, uint32_t, uint32_t) {}
static const wl_pointer_listener ptr_lis = {
	.enter = ptr_enter, .leave = ptr_leave, .motion = ptr_motion, .button = ptr_button,
	.axis = ptr_axis, .frame = ptr_frame, .axis_source = ptr_axis_source, .axis_stop = ptr_axis_stop,
	.axis_discrete = ptr_axis_discrete, .axis_value120 = ptr_axis_v120, .axis_relative_direction = ptr_axis_dir,
};

// ---- seat / shell / registry ------------------------------------------------------------
static void seat_caps(void *, wl_seat *s, uint32_t caps) {
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !kbd) {
		kbd = wl_seat_get_keyboard(s);
		wl_keyboard_add_listener(kbd, &kb_lis, nullptr);
	}
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !ptr) {
		ptr = wl_seat_get_pointer(s);
		wl_pointer_add_listener(ptr, &ptr_lis, nullptr);
		if (csm) csd = wp_cursor_shape_manager_v1_get_pointer(csm, ptr);
	}
}
static void seat_name(void *, wl_seat *, const char *) {}
static const wl_seat_listener seat_lis = { .capabilities = seat_caps, .name = seat_name };

static void wm_ping(void *, xdg_wm_base *w, uint32_t serial) { xdg_wm_base_pong(w, serial); }
static const xdg_wm_base_listener wm_lis = { .ping = wm_ping };

static int pend_w, pend_h;
static void top_configure(void *, xdg_toplevel *, int32_t w, int32_t h, wl_array *) {
	pend_w = w;
	pend_h = h;
}
static void top_close(void *, xdg_toplevel *) {
	if (child > 0) kill(child, SIGHUP);
	exit(0);
}
static const xdg_toplevel_listener top_lis = { .configure = top_configure, .close = top_close };

static void xs_configure(void *, xdg_surface *s, uint32_t serial) {
	xdg_surface_ack_configure(s, serial);
	int w = pend_w, h = pend_h;
	if (w <= 0) w = (80 * cw + 2 * cfg.padding * scale) / scale;
	if (h <= 0) h = (24 * ch + 2 * cfg.padding * scale) / scale;
	if (!configured || w != width || h != height) {
		width = w;
		height = h;
		relayout();
	}
	if (configured && !need_full) wl_surface_commit(surf);   // same size (focus change etc.): just apply the ack
	configured = true;
}
static const xdg_surface_listener xs_lis = { .configure = xs_configure };

static void surf_enter(void *, wl_surface *, wl_output *) {}
static void surf_leave(void *, wl_surface *, wl_output *) {}
static void surf_scale(void *, wl_surface *s, int32_t f) {
	if (f < 1 || f == scale) return;
	scale = f;
	wl_surface_set_buffer_scale(s, f);
	set_font_size(fsize);
}
static void surf_transform(void *, wl_surface *, uint32_t) {}
static const wl_surface_listener surf_lis = {
	.enter = surf_enter, .leave = surf_leave,
	.preferred_buffer_scale = surf_scale, .preferred_buffer_transform = surf_transform,
};

static uint32_t min_u(uint32_t a, uint32_t b) { return a < b ? a : b; }
static void reg_global(void *, wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
	if (!strcmp(iface, wl_compositor_interface.name)) {
		comp_ver = min_u(ver, 6);
		comp = (wl_compositor *)wl_registry_bind(r, name, &wl_compositor_interface, comp_ver);
	} else if (!strcmp(iface, wl_shm_interface.name))
		shm = (wl_shm *)wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (!strcmp(iface, xdg_wm_base_interface.name)) {
		wm = (xdg_wm_base *)wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(wm, &wm_lis, nullptr);
	} else if (!strcmp(iface, wl_seat_interface.name) && !seat) {
		seat = (wl_seat *)wl_registry_bind(r, name, &wl_seat_interface, min_u(ver, 9));
	} else if (!strcmp(iface, wl_data_device_manager_interface.name))
		ddm = (wl_data_device_manager *)wl_registry_bind(r, name, &wl_data_device_manager_interface, min_u(ver, 3));
	else if (!strcmp(iface, wp_cursor_shape_manager_v1_interface.name))
		csm = (wp_cursor_shape_manager_v1 *)wl_registry_bind(r, name, &wp_cursor_shape_manager_v1_interface, 1);
}
static void reg_remove(void *, wl_registry *, uint32_t) {}
static const wl_registry_listener reg_lis = { .global = reg_global, .global_remove = reg_remove };

// ---- main ---------------------------------------------------------------------------------
int main(int argc, char **argv) {
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--version")) { puts("li (literm) 0.1"); return 0; }
		fprintf(stderr, "usage: li [-v]\n");
		return 1;
	}
	signal(SIGPIPE, SIG_IGN);

	config_load();
	fsize = cfg.font_size;
	if (!font_init(fsize)) die("cannot load font (set 'font = /path/to/font.ttf' in ~/.config/literm/config)");

	dpy = wl_display_connect(nullptr);
	if (!dpy) die("cannot connect to a Wayland display");
	wl_registry *reg = wl_display_get_registry(dpy);
	wl_registry_add_listener(reg, &reg_lis, nullptr);
	wl_display_roundtrip(dpy);
	if (!comp || !shm || !wm) die("compositor lacks wl_compositor / wl_shm / xdg_wm_base");
	if (seat) wl_seat_add_listener(seat, &seat_lis, nullptr);
	if (ddm && seat) {
		ddev = wl_data_device_manager_get_data_device(ddm, seat);
		wl_data_device_add_listener(ddev, &dd_lis, nullptr);
	}
	xctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	rep_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);

	surf = wl_compositor_create_surface(comp);
	if (comp_ver >= 6) wl_surface_add_listener(surf, &surf_lis, nullptr);
	xsurf = xdg_wm_base_get_xdg_surface(wm, surf);
	xdg_surface_add_listener(xsurf, &xs_lis, nullptr);
	toplevel = xdg_surface_get_toplevel(xsurf);
	xdg_toplevel_add_listener(toplevel, &top_lis, nullptr);
	xdg_toplevel_set_title(toplevel, "li");
	xdg_toplevel_set_app_id(toplevel, "li");
	wl_surface_commit(surf);
	while (!configured && wl_display_dispatch(dpy) >= 0) {}
	spawn();

	pollfd fds[4];
	for (;;) {
		int timeout = maybe_draw();
		while (wl_display_prepare_read(dpy) != 0) wl_display_dispatch_pending(dpy);
		wl_display_flush(dpy);
		fds[0] = { wl_display_get_fd(dpy), POLLIN, 0 };
		fds[1] = { pty, (short)(POLLIN | (wq_len ? POLLOUT : 0)), 0 };
		fds[2] = { rep_fd, POLLIN, 0 };
		fds[3] = { paste_fd, POLLIN, 0 };
		int n = poll(fds, paste_fd >= 0 ? 4 : 3, timeout);
		if (n < 0 && errno != EINTR) die("poll failed");
		if (n > 0 && (fds[0].revents & POLLIN)) wl_display_read_events(dpy);
		else wl_display_cancel_read(dpy);
		if (wl_display_dispatch_pending(dpy) < 0) die("lost Wayland connection");
		if (n <= 0) continue;

		if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
			static uint8_t rb[65536];
			size_t total = 0;
			for (;;) {
				ssize_t r = read(pty, rb, sizeof rb);
				if (r > 0) {
					term_feed(rb, r);
					total += r;
					if (total >= (1u << 20)) break;   // stay responsive under floods
					continue;
				}
				if (r < 0 && errno == EINTR) continue;
				if (r < 0 && errno == EAGAIN) break;
				exit(0);   // shell exited
			}
			if (focused) dir_save(false);
			if (T.title_changed) {
				T.title_changed = false;
				xdg_toplevel_set_title(toplevel, T.title[0] ? T.title : "li");
			}
		}
		if (fds[1].revents & POLLOUT) pty_flush();
		if (fds[2].revents & POLLIN) {
			uint64_t exp;
			if (read(rep_fd, &exp, sizeof exp) > 0 && rep_key && xst) handle_key(rep_key);
		}
		if (paste_fd >= 0 && (fds[3].revents & (POLLIN | POLLHUP))) paste_read();
	}
}
