// literm — VT/xterm emulation subset, screen grid, scrollback ring, selection.
#include "li.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wcwidth.h"

Term T;

enum { S_GROUND, S_ESC, S_CSI, S_OSC, S_STR, S_STR_ESC, S_CHARSET, S_HASH, S_IGNORE_CSI };

static int state, strkind;        // strkind: 1 = OSC, 0 = DCS/APC/PM/SOS
static uint32_t ucp; static int uneed;
static int par[16], npar;
static char priv, inter;
static char osc[2048]; static int osclen;
static uint32_t lastc;
static bool charset_g0_pending;

static inline int P(int i, int def) { return (i < npar && par[i]) ? par[i] : def; }
static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static inline Cell blank() { return Cell{ ' ', DEF_FG, T.c.bg }; }

static void dirty(int y0, int y1) {
	for (int y = clampi(y0, 0, T.rows - 1); y <= y1 && y < T.rows; y++) T.dirty[y] = 1;
	T.changed = true;
}
void term_mark_all() { dirty(0, T.rows - 1); }

static void clear_cells(Cell *row, int x0, int x1) {
	Cell b = blank();
	for (int x = x0; x < x1; x++) row[x] = b;
}

static Cell *new_row(int cols) {
	Cell *r = (Cell *)malloc(sizeof(Cell) * cols);
	Cell b{ ' ', DEF_FG, DEF_BG };
	for (int x = 0; x < cols; x++) r[x] = b;
	return r;
}

// ---- scrollback --------------------------------------------------------------
static void sb_push(const Cell *row) {
	if (!T.sb_cap) { T.sb_total++; return; }
	int n = T.cols;
	while (n > 0 && (row[n - 1].cp & CP_MASK) == ' ' && row[n - 1].bg == DEF_BG &&
	       !(row[n - 1].cp & (A_UNDER | A_REVERSE | A_STRIKE))) n--;
	int idx;
	if (T.sb_count < T.sb_cap) idx = (T.sb_head + T.sb_count++) % T.sb_cap;
	else { idx = T.sb_head; T.sb_head = (T.sb_head + 1) % T.sb_cap; }
	SbLine *l = &T.sb[idx];
	if (n == 0) { free(l->c); l->c = nullptr; }
	else {
		l->c = (Cell *)realloc(l->c, sizeof(Cell) * n);
		memcpy(l->c, row, sizeof(Cell) * n);
	}
	l->n = (uint16_t)n;
	T.sb_total++;
	if (T.view) T.view = clampi(T.view + 1, 0, T.sb_count);
}

static SbLine *sb_line(int i) { return &T.sb[(T.sb_head + i) % T.sb_cap]; }

static void sb_clear() {
	for (int i = 0; i < T.sb_cap; i++) { free(T.sb[i].c); T.sb[i].c = nullptr; T.sb[i].n = 0; }
	T.sb_count = T.sb_head = 0;
	T.view = 0;
}

// ---- scrolling ----------------------------------------------------------------
static void scroll_up(int orig, int n, bool to_sb) {
	n = clampi(n, 0, T.bot - orig + 1);
	if (!n) return;
	if (to_sb && orig == 0 && !T.altscreen)
		for (int i = 0; i < n; i++) sb_push(T.lines[i]);
	Cell *tmp[n];
	memcpy(tmp, T.lines + orig, sizeof(Cell *) * n);
	memmove(T.lines + orig, T.lines + orig + n, sizeof(Cell *) * (T.bot - orig + 1 - n));
	memcpy(T.lines + T.bot + 1 - n, tmp, sizeof(Cell *) * n);
	for (int i = T.bot + 1 - n; i <= T.bot; i++) clear_cells(T.lines[i], 0, T.cols);
	dirty(orig, T.bot);
	if (T.view) dirty(0, T.rows - 1);
}

static void scroll_down(int orig, int n) {
	n = clampi(n, 0, T.bot - orig + 1);
	if (!n) return;
	Cell *tmp[n];
	memcpy(tmp, T.lines + T.bot + 1 - n, sizeof(Cell *) * n);
	memmove(T.lines + orig + n, T.lines + orig, sizeof(Cell *) * (T.bot - orig + 1 - n));
	memcpy(T.lines + orig, tmp, sizeof(Cell *) * n);
	for (int i = orig; i < orig + n; i++) clear_cells(T.lines[i], 0, T.cols);
	dirty(orig, T.bot);
}

static void moveto(int x, int y) {
	int miny = 0, maxy = T.rows - 1;
	if (T.c.origin) { miny = T.top; maxy = T.bot; }
	T.c.x = clampi(x, 0, T.cols - 1);
	T.c.y = clampi(y, miny, maxy);
	T.c.wrapnext = false;
	T.changed = true;
}

static void linefeed() {
	if (T.c.y == T.bot) scroll_up(T.top, 1, true);
	else if (T.c.y < T.rows - 1) T.c.y++;
	T.changed = true;
}

static void reverse_index() {
	if (T.c.y == T.top) scroll_down(T.top, 1);
	else if (T.c.y > 0) T.c.y--;
	T.changed = true;
}

// ---- erase ----------------------------------------------------------------------
static void erase(int x0, int y0, int x1, int y1) {   // inclusive rectangle, row-wise
	for (int y = y0; y <= y1; y++) {
		int a = (y == y0) ? x0 : 0, b = (y == y1) ? x1 : T.cols - 1;
		clear_cells(T.lines[y], clampi(a, 0, T.cols), clampi(b + 1, 0, T.cols));
	}
	dirty(y0, y1);
}

// ---- printing -----------------------------------------------------------------
static const uint16_t dec_gfx[32] = {   // 0x5f..0x7e
	0x00a0, 0x25c6, 0x2592, 0x2409, 0x240c, 0x240d, 0x240a, 0x00b0, 0x00b1, 0x2424, 0x240b,
	0x2518, 0x2510, 0x250c, 0x2514, 0x253c, 0x23ba, 0x23bb, 0x2500, 0x23bc, 0x23bd, 0x251c,
	0x2524, 0x2534, 0x252c, 0x2502, 0x2264, 0x2265, 0x03c0, 0x2260, 0x00a3, 0x00b7,
};

static void put(uint32_t cp) {
	if (T.c.gfx && cp >= 0x5f && cp <= 0x7e) cp = dec_gfx[cp - 0x5f];
	int w = wc_width(cp);
	if (w == 0) return;              // combining marks: dropped (minimal)
	if (w > T.cols) return;
	if (T.c.wrapnext && T.autowrap) {
		T.c.x = 0;
		linefeed();
	}
	T.c.wrapnext = false;
	if (T.c.x + w > T.cols) {
		if (T.autowrap) { T.c.x = 0; linefeed(); }
		else T.c.x = T.cols - w;
	}
	Cell *row = T.lines[T.c.y];
	int x = T.c.x;
	if (T.insert && x + w < T.cols)
		memmove(row + x + w, row + x, sizeof(Cell) * (T.cols - x - w));
	// don't leave half of a wide character behind
	if (row[x].cp & A_WDUMMY && x > 0) row[x - 1] = blank();
	if (row[x + w - 1].cp & A_WIDE && x + w < T.cols) row[x + w] = blank();

	row[x] = Cell{ cp | T.c.attr | (w == 2 ? (uint32_t)A_WIDE : 0u), T.c.fg, T.c.bg };
	if (w == 2) row[x + 1] = Cell{ ' ' | A_WDUMMY, T.c.fg, T.c.bg };
	lastc = cp;
	T.dirty[T.c.y] = 1;
	T.changed = true;
	if (x + w < T.cols) T.c.x = x + w;
	else { T.c.x = T.cols - 1; T.c.wrapnext = true; }
}

// ---- SGR --------------------------------------------------------------------------
static int ext_color(int i, uint32_t *out) {   // returns params consumed after 38/48
	if (i + 1 < npar && par[i + 1] == 5 && i + 2 < npar) {
		*out = (uint32_t)clampi(par[i + 2], 0, 255);
		return 2;
	}
	if (i + 1 < npar && par[i + 1] == 2 && i + 4 < npar) {
		*out = COL_RGB | (clampi(par[i + 2], 0, 255) << 16) | (clampi(par[i + 3], 0, 255) << 8) |
		       clampi(par[i + 4], 0, 255);
		return 4;
	}
	return npar;   // malformed: stop
}

static void sgr() {
	if (!npar) npar = 1, par[0] = 0;
	for (int i = 0; i < npar; i++) {
		int p = par[i];
		uint32_t col;
		switch (p) {
		case 0: T.c.attr = 0; T.c.fg = DEF_FG; T.c.bg = DEF_BG; break;
		case 1: T.c.attr |= A_BOLD; break;
		case 2: T.c.attr |= A_FAINT; break;
		case 3: T.c.attr |= A_ITALIC; break;
		case 4: case 21: T.c.attr |= A_UNDER; break;
		case 7: T.c.attr |= A_REVERSE; break;
		case 8: T.c.attr |= A_INVIS; break;
		case 9: T.c.attr |= A_STRIKE; break;
		case 22: T.c.attr &= ~(A_BOLD | A_FAINT); break;
		case 23: T.c.attr &= ~A_ITALIC; break;
		case 24: T.c.attr &= ~A_UNDER; break;
		case 27: T.c.attr &= ~A_REVERSE; break;
		case 28: T.c.attr &= ~A_INVIS; break;
		case 29: T.c.attr &= ~A_STRIKE; break;
		case 38: col = DEF_FG; i += ext_color(i, &col); T.c.fg = col; break;
		case 39: T.c.fg = DEF_FG; break;
		case 48: col = DEF_BG; i += ext_color(i, &col); T.c.bg = col; break;
		case 49: T.c.bg = DEF_BG; break;
		case 58: col = 0; i += ext_color(i, &col); break;   // underline color: ignored
		default:
			if (p >= 30 && p <= 37) T.c.fg = p - 30;
			else if (p >= 40 && p <= 47) T.c.bg = p - 40;
			else if (p >= 90 && p <= 97) T.c.fg = p - 90 + 8;
			else if (p >= 100 && p <= 107) T.c.bg = p - 100 + 8;
		}
	}
}

// ---- modes --------------------------------------------------------------------------
static void swap_screen(bool to_alt) {
	if (T.altscreen == to_alt) return;
	T.altscreen = to_alt;
	T.lines = to_alt ? T.alt : T.pri;
	T.view = 0;
	term_mark_all();
}

static void cursor_save() { T.saved[T.altscreen] = T.c; }
static void cursor_restore() {
	T.c = T.saved[T.altscreen];
	T.c.x = clampi(T.c.x, 0, T.cols - 1);
	T.c.y = clampi(T.c.y, 0, T.rows - 1);
	T.changed = true;
}

static void set_mode(bool on) {
	for (int i = 0; i < (npar ? npar : 1); i++) {
		int m = npar ? par[i] : 0;
		if (priv == '?') {
			switch (m) {
			case 1: T.appcursor = on; break;
			case 6: T.c.origin = on; moveto(0, on ? T.top : 0); break;
			case 7: T.autowrap = on; break;
			case 25: T.cursor_visible = on; T.changed = true; break;
			case 1049:
				if (on) { cursor_save(); swap_screen(true); erase(0, 0, T.cols - 1, T.rows - 1); }
				else { swap_screen(false); cursor_restore(); }
				break;
			case 47: case 1047:
				if (on) { swap_screen(true); erase(0, 0, T.cols - 1, T.rows - 1); }
				else swap_screen(false);
				break;
			case 1048: on ? cursor_save() : cursor_restore(); break;
			case 9: case 1000: case 1002: case 1003: T.mouse = on ? m : 0; break;
			case 1006: T.mouse_sgr = on; break;
			case 1004: T.focus_events = on; break;
			case 2004: T.bracketed = on; break;
			case 2026: T.sync = on; if (!on) T.changed = true; break;
			}
		} else if (!priv && m == 4) T.insert = on;
	}
}

static void reply(const char *s) { pty_write(s, strlen(s)); }

static void reset() {
	Cell **pri = T.pri, **alt = T.alt;
	T.lines = pri;
	T.altscreen = false;
	memset(&T.c, 0, sizeof T.c);
	T.c.fg = DEF_FG; T.c.bg = DEF_BG;
	T.saved[0] = T.saved[1] = T.c;
	T.top = 0; T.bot = T.rows - 1;
	T.autowrap = true; T.cursor_visible = true;
	T.insert = T.appcursor = T.bracketed = T.focus_events = T.sync = T.mouse_sgr = false;
	T.mouse = 0; T.cursor_shape = 0;
	for (int x = 0; x < T.cols; x++) T.tabs[x] = (x % 8 == 0);
	for (int y = 0; y < T.rows; y++) { clear_cells(pri[y], 0, T.cols); clear_cells(alt[y], 0, T.cols); }
	term_mark_all();
}

// ---- CSI ------------------------------------------------------------------------------
static void csi(uint8_t f) {
	Cell *row = T.lines[T.c.y];
	int n;
	if (inter == ' ' && f == 'q') { T.cursor_shape = P(0, 0); T.changed = true; return; }
	if (inter) return;   // DECRQM etc.: unsupported, ignored
	if (priv && priv != '?' && f != 'c') return;
	switch (f) {
	case '@':
		n = clampi(P(0, 1), 1, T.cols - T.c.x);
		memmove(row + T.c.x + n, row + T.c.x, sizeof(Cell) * (T.cols - T.c.x - n));
		clear_cells(row, T.c.x, T.c.x + n);
		dirty(T.c.y, T.c.y);
		break;
	case 'A': moveto(T.c.x, T.c.y - P(0, 1)); break;
	case 'B': case 'e': moveto(T.c.x, T.c.y + P(0, 1)); break;
	case 'C': case 'a': moveto(T.c.x + P(0, 1), T.c.y); break;
	case 'D': moveto(T.c.x - P(0, 1), T.c.y); break;
	case 'E': moveto(0, T.c.y + P(0, 1)); break;
	case 'F': moveto(0, T.c.y - P(0, 1)); break;
	case 'G': case '`': moveto(P(0, 1) - 1, T.c.y); break;
	case 'H': case 'f': moveto(P(1, 1) - 1, P(0, 1) - 1 + (T.c.origin ? T.top : 0)); break;
	case 'd': moveto(T.c.x, P(0, 1) - 1 + (T.c.origin ? T.top : 0)); break;
	case 'I':
		for (n = P(0, 1); n > 0; n--) {
			int x = T.c.x + 1;
			while (x < T.cols - 1 && !T.tabs[x]) x++;
			moveto(x, T.c.y);
		}
		break;
	case 'Z':
		for (n = P(0, 1); n > 0; n--) {
			int x = T.c.x - 1;
			while (x > 0 && !T.tabs[x]) x--;
			moveto(x, T.c.y);
		}
		break;
	case 'J':
		switch (P(0, 0)) {
		case 0: erase(T.c.x, T.c.y, T.cols - 1, T.rows - 1); break;
		case 1: erase(0, 0, T.c.x, T.c.y); break;
		case 2: erase(0, 0, T.cols - 1, T.rows - 1); break;
		case 3: sb_clear(); term_mark_all(); break;
		}
		break;
	case 'K':
		switch (P(0, 0)) {
		case 0: erase(T.c.x, T.c.y, T.cols - 1, T.c.y); break;
		case 1: erase(0, T.c.y, T.c.x, T.c.y); break;
		case 2: erase(0, T.c.y, T.cols - 1, T.c.y); break;
		}
		break;
	case 'L': if (T.c.y >= T.top && T.c.y <= T.bot) scroll_down(T.c.y, P(0, 1)); break;
	case 'M': if (T.c.y >= T.top && T.c.y <= T.bot) scroll_up(T.c.y, P(0, 1), false); break;
	case 'P':
		n = clampi(P(0, 1), 1, T.cols - T.c.x);
		memmove(row + T.c.x, row + T.c.x + n, sizeof(Cell) * (T.cols - T.c.x - n));
		clear_cells(row, T.cols - n, T.cols);
		dirty(T.c.y, T.c.y);
		break;
	case 'X':
		n = clampi(P(0, 1), 1, T.cols - T.c.x);
		clear_cells(row, T.c.x, T.c.x + n);
		dirty(T.c.y, T.c.y);
		break;
	case 'S': if (!priv) scroll_up(T.top, P(0, 1), true); break;
	case 'T': if (!priv) scroll_down(T.top, P(0, 1)); break;
	case 'b': for (n = clampi(P(0, 1), 1, 65535); n > 0 && lastc; n--) put(lastc); break;
	case 'c':
		if (P(0, 0)) break;
		if (priv == '>') reply("\033[>0;10;0c");
		else if (!priv) reply("\033[?6c");
		break;
	case 'g':
		if (P(0, 0) == 0) T.tabs[T.c.x] = 0;
		else if (P(0, 0) == 3) memset(T.tabs, 0, T.cols);
		break;
	case 'h': set_mode(true); break;
	case 'l': set_mode(false); break;
	case 'm': if (!priv) sgr(); break;
	case 'n':
		if (priv) break;
		if (P(0, 0) == 5) reply("\033[0n");
		else if (P(0, 0) == 6) {
			char b[32];
			snprintf(b, sizeof b, "\033[%d;%dR", T.c.y + 1 - (T.c.origin ? T.top : 0), T.c.x + 1);
			reply(b);
		}
		break;
	case 'r':
		if (priv) break;
		{
			int t = P(0, 1) - 1, b = P(1, T.rows) - 1;
			t = clampi(t, 0, T.rows - 1); b = clampi(b, 0, T.rows - 1);
			if (t < b) { T.top = t; T.bot = b; moveto(0, T.c.origin ? T.top : 0); }
		}
		break;
	case 's': if (!priv) cursor_save(); break;
	case 'u': if (!priv) cursor_restore(); break;
	}
}

// ---- OSC ------------------------------------------------------------------------------
static void osc_color_reply(int which, uint32_t c) {
	char b[64];
	int r = (c >> 16) & 255, g = (c >> 8) & 255, bl = c & 255;
	snprintf(b, sizeof b, "\033]%d;rgb:%02x%02x/%02x%02x/%02x%02x\033\\", which, r, r, g, g, bl, bl);
	reply(b);
}

static void osc_dispatch() {
	osc[osclen] = 0;
	int num = 0;
	char *p = osc;
	while (*p >= '0' && *p <= '9') num = num * 10 + (*p++ - '0');
	if (*p == ';') p++;
	switch (num) {
	case 0: case 2:
		snprintf(T.title, sizeof T.title, "%s", p);
		T.title_changed = true;
		break;
	case 10: if (!strcmp(p, "?")) osc_color_reply(10, cfg.fg); break;
	case 11: if (!strcmp(p, "?")) osc_color_reply(11, cfg.bg); break;
	case 12: if (!strcmp(p, "?")) osc_color_reply(12, cfg.cursor); break;
	}
}

// ---- control + ESC -----------------------------------------------------------------
static void control(uint8_t b) {
	switch (b) {
	case '\b': if (T.c.x > 0) moveto(T.c.x - 1, T.c.y); break;
	case '\t': {
		int x = T.c.x + 1;
		while (x < T.cols - 1 && !T.tabs[x]) x++;
		T.c.x = clampi(x, 0, T.cols - 1);
		T.changed = true;
		break;
	}
	case '\n': case '\v': case '\f': linefeed(); T.c.wrapnext = false; break;
	case '\r': T.c.x = 0; T.c.wrapnext = false; T.changed = true; break;
	case 0x1b: state = S_ESC; break;
	case 0x18: case 0x1a: state = S_GROUND; break;
	}
}

static void esc(uint8_t b) {
	state = S_GROUND;
	switch (b) {
	case '[': state = S_CSI; npar = 0; priv = inter = 0; memset(par, 0, sizeof par); break;
	case ']': state = S_OSC; strkind = 1; osclen = 0; break;
	case 'P': case '_': case '^': case 'X': state = S_STR; strkind = 0; break;
	case '(': state = S_CHARSET; charset_g0_pending = true; break;
	case ')': case '*': case '+': state = S_CHARSET; charset_g0_pending = false; break;
	case '#': state = S_HASH; break;
	case '7': cursor_save(); break;
	case '8': cursor_restore(); break;
	case 'D': linefeed(); break;
	case 'E': T.c.x = 0; linefeed(); break;
	case 'M': reverse_index(); break;
	case 'H': T.tabs[T.c.x] = 1; break;
	case 'c': reset(); break;
	}
}

void term_feed(const uint8_t *s, size_t n) {
	for (size_t i = 0; i < n; i++) {
		uint8_t b = s[i];
		switch (state) {
		case S_GROUND:
			if (uneed) {
				if ((b & 0xC0) == 0x80) {
					ucp = (ucp << 6) | (b & 0x3F);
					if (--uneed == 0) put(ucp > 0x10FFFF ? 0xFFFD : ucp);
					continue;
				}
				uneed = 0;
				put(0xFFFD);
			}
			if (b >= 0x20 && b < 0x7f) put(b);
			else if (b < 0x20 || b == 0x7f) control(b);
			else if ((b & 0xE0) == 0xC0) { ucp = b & 0x1F; uneed = 1; }
			else if ((b & 0xF0) == 0xE0) { ucp = b & 0x0F; uneed = 2; }
			else if ((b & 0xF8) == 0xF0) { ucp = b & 0x07; uneed = 3; }
			else put(0xFFFD);
			break;
		case S_ESC:
			if (b < 0x20) control(b);
			else esc(b);
			break;
		case S_CSI:
			if (b >= '0' && b <= '9') {
				if (!npar) npar = 1;
				int &p = par[npar - 1];
				p = p * 10 + (b - '0');
				if (p > 65535) p = 65535;
			} else if (b == ';' || b == ':') {
				if (!npar) npar = 1;
				if (npar < 16) npar++;
			} else if (b >= '<' && b <= '?') {
				priv = b;
			} else if (b >= 0x20 && b <= 0x2f) {
				inter = b;
			} else if (b >= 0x40 && b <= 0x7e) {
				state = S_GROUND;
				csi(b);
			} else if (b < 0x20) {
				control(b);
			}
			break;
		case S_OSC:
			if (b == 7) { osc_dispatch(); state = S_GROUND; }
			else if (b == 0x1b) state = S_STR_ESC;
			else if (b >= 0x20 && osclen < (int)sizeof osc - 1) osc[osclen++] = b;
			break;
		case S_STR:
			if (b == 0x1b) state = S_STR_ESC;
			else if (b == 0x18 || b == 0x1a) state = S_GROUND;
			break;
		case S_STR_ESC:
			if (strkind == 1) osc_dispatch();
			state = S_GROUND;
			if (b != '\\') esc(b);
			break;
		case S_CHARSET:
			if (charset_g0_pending) T.c.gfx = (b == '0');
			state = S_GROUND;
			break;
		case S_HASH:
			state = S_GROUND;
			break;
		}
	}
}

// ---- init / resize ----------------------------------------------------------------
void term_init(int cols, int rows, int scrollback) {
	memset(&T, 0, sizeof T);
	T.cols = cols; T.rows = rows;
	T.pri = (Cell **)malloc(sizeof(Cell *) * rows);
	T.alt = (Cell **)malloc(sizeof(Cell *) * rows);
	for (int y = 0; y < rows; y++) { T.pri[y] = new_row(cols); T.alt[y] = new_row(cols); }
	T.dirty = (uint8_t *)calloc(rows, 1);
	T.tabs = (uint8_t *)calloc(cols, 1);
	T.sb_cap = scrollback;
	T.sb = scrollback ? (SbLine *)calloc(scrollback, sizeof(SbLine)) : nullptr;
	reset();
}

static Cell *resize_row(Cell *r, int oc, int nc) {
	r = (Cell *)realloc(r, sizeof(Cell) * nc);
	Cell b{ ' ', DEF_FG, DEF_BG };
	for (int x = oc; x < nc; x++) r[x] = b;
	if (nc < oc && nc > 0 && (r[nc - 1].cp & A_WIDE)) r[nc - 1] = b;
	return r;
}

void term_resize(int cols, int rows) {
	if (cols < 1) cols = 1;
	if (rows < 1) rows = 1;
	if (cols == T.cols && rows == T.rows) return;
	int oc = T.cols, orow = T.rows;

	// primary screen: keep the cursor line visible; spill into / pull from scrollback
	Cell **np = (Cell **)malloc(sizeof(Cell *) * rows);
	Cursor *pc = T.altscreen ? &T.saved[0] : &T.c;
	int shift = 0;
	if (rows < orow) shift = clampi(pc->y - (rows - 1), 0, orow - rows);
	for (int y = 0; y < shift; y++) { sb_push(T.pri[y]); free(T.pri[y]); }   // T.cols is still the old width
	int pulled = 0;
	if (rows > orow && !T.altscreen && T.sb_count)
		pulled = clampi(rows - orow, 0, T.sb_count);
	T.cols = cols;
	for (int y = 0; y < pulled; y++) {
		SbLine *l = sb_line(T.sb_count - pulled + y);
		Cell *r = new_row(cols);
		if (l->n) memcpy(r, l->c, sizeof(Cell) * (l->n < cols ? l->n : cols));
		if (l->n > cols && (r[cols - 1].cp & A_WIDE)) r[cols - 1] = Cell{ ' ', DEF_FG, DEF_BG };
		free(l->c); l->c = nullptr; l->n = 0;
		np[y] = r;
	}
	T.sb_count -= pulled;
	T.sb_total -= pulled;
	int keep = orow - shift < rows - pulled ? orow - shift : rows - pulled;
	for (int y = 0; y < keep; y++) np[pulled + y] = resize_row(T.pri[shift + y], oc, cols);
	for (int y = shift + keep; y < orow; y++) free(T.pri[y]);
	for (int y = pulled + keep; y < rows; y++) np[y] = new_row(cols);
	free(T.pri);
	T.pri = np;
	pc->y += pulled - shift;

	// alternate screen: truncate / pad
	Cell **na = (Cell **)malloc(sizeof(Cell *) * rows);
	for (int y = 0; y < rows; y++) na[y] = y < orow ? resize_row(T.alt[y], oc, cols) : new_row(cols);
	for (int y = rows; y < orow; y++) free(T.alt[y]);
	free(T.alt);
	T.alt = na;

	T.lines = T.altscreen ? T.alt : T.pri;
	T.rows = rows;
	T.dirty = (uint8_t *)realloc(T.dirty, rows);
	T.tabs = (uint8_t *)realloc(T.tabs, cols);
	for (int x = 0; x < cols; x++) T.tabs[x] = (x % 8 == 0);
	T.top = 0; T.bot = rows - 1;
	for (int i = 0; i < 2; i++) {
		T.saved[i].x = clampi(T.saved[i].x, 0, cols - 1);
		T.saved[i].y = clampi(T.saved[i].y, 0, rows - 1);
	}
	T.c.x = clampi(T.c.x, 0, cols - 1);
	T.c.y = clampi(T.c.y, 0, rows - 1);
	T.c.wrapnext = false;
	T.view = 0;
	term_mark_all();
}

// ---- view --------------------------------------------------------------------------
const Cell *term_view_line(int y, int *len) {
	int idx = T.sb_count - T.view + y;
	if (idx < T.sb_count) {
		SbLine *l = sb_line(idx);
		*len = l->n;
		return l->c;
	}
	*len = T.cols;
	return T.lines[idx - T.sb_count];
}

void term_scroll_view(int delta) {
	int v = clampi(T.view + delta, 0, T.altscreen ? 0 : T.sb_count);
	if (v != T.view) { T.view = v; term_mark_all(); }
}

// ---- selection ---------------------------------------------------------------------
static const Cell *abs_line(uint64_t a, int *len) {
	uint64_t first = T.sb_total - T.sb_count;
	if (a < first) { *len = 0; return nullptr; }
	uint64_t i = a - first;
	if (i < (uint64_t)T.sb_count) { SbLine *l = sb_line((int)i); *len = l->n; return l->c; }
	i -= T.sb_count;
	if (i < (uint64_t)T.rows) { *len = T.cols; return T.lines[i]; }
	*len = 0;
	return nullptr;
}

static bool is_word(uint32_t cp) {
	cp &= CP_MASK;
	return cp > ' ' && !strchr("\"'`()[]{}<>|;,", cp < 128 ? (int)cp : 'a');
}

static void sel_normalized(uint64_t *y0, int *x0, uint64_t *y1, int *x1) {
	bool fwd = T.sy0 < T.sy1 || (T.sy0 == T.sy1 && T.sx0 <= T.sx1);
	*y0 = fwd ? T.sy0 : T.sy1; *x0 = fwd ? T.sx0 : T.sx1;
	*y1 = fwd ? T.sy1 : T.sy0; *x1 = fwd ? T.sx1 : T.sx0;
	if (T.sel_mode == 2) { *x0 = 0; *x1 = T.cols - 1; }
	else if (T.sel_mode == 1) {
		int len;
		const Cell *l = abs_line(*y0, &len);
		while (l && *x0 > 0 && *x0 < len && is_word(l[*x0 - 1].cp) && is_word(l[*x0].cp)) (*x0)--;
		l = abs_line(*y1, &len);
		while (l && *x1 + 1 < len && is_word(l[*x1 + 1].cp) && is_word(l[*x1].cp)) (*x1)++;
	}
}

void term_sel_start(int x, int y, int mode) {
	T.sel_on = true;
	T.sel_mode = mode;
	T.sel_empty = (mode == 0);
	T.sy0 = T.sy1 = T.sb_total - T.view + y;
	T.sx0 = T.sx1 = x;
	term_mark_all();
}

void term_sel_extend(int x, int y) {
	if (!T.sel_on) return;
	uint64_t a = T.sb_total - T.view + y;
	if (a == T.sy1 && x == T.sx1) return;
	T.sy1 = a; T.sx1 = x;
	T.sel_empty = false;
	term_mark_all();
}

void term_sel_clear() {
	if (!T.sel_on) return;
	T.sel_on = false;
	term_mark_all();
}

bool term_sel_has(uint64_t a, int x) {
	if (!T.sel_on || T.sel_empty) return false;
	uint64_t y0, y1; int x0, x1;
	sel_normalized(&y0, &x0, &y1, &x1);
	if (a < y0 || a > y1) return false;
	if (a == y0 && x < x0) return false;
	if (a == y1 && x > x1) return false;
	return true;
}

static int utf8(uint32_t c, char *o) {
	if (c < 0x80) { o[0] = (char)c; return 1; }
	if (c < 0x800) { o[0] = (char)(0xC0 | c >> 6); o[1] = (char)(0x80 | (c & 63)); return 2; }
	if (c < 0x10000) {
		o[0] = (char)(0xE0 | c >> 12); o[1] = (char)(0x80 | ((c >> 6) & 63)); o[2] = (char)(0x80 | (c & 63));
		return 3;
	}
	o[0] = (char)(0xF0 | c >> 18); o[1] = (char)(0x80 | ((c >> 12) & 63));
	o[2] = (char)(0x80 | ((c >> 6) & 63)); o[3] = (char)(0x80 | (c & 63));
	return 4;
}

char *term_sel_text(size_t *outlen) {
	*outlen = 0;
	if (!T.sel_on || T.sel_empty) return nullptr;
	uint64_t y0, y1; int x0, x1;
	sel_normalized(&y0, &x0, &y1, &x1);
	size_t cap = (size_t)(y1 - y0 + 1) * (T.cols * 4 + 1) + 1, n = 0;
	char *out = (char *)malloc(cap);
	for (uint64_t a = y0; a <= y1; a++) {
		int len;
		const Cell *l = abs_line(a, &len);
		int s = a == y0 ? x0 : 0, e = a == y1 ? x1 : T.cols - 1;
		if (e >= len) e = len - 1;
		int last = s - 1;   // trim trailing blanks
		for (int x = s; x <= e; x++)
			if ((l[x].cp & CP_MASK) != ' ') last = x;
		for (int x = s; x <= last; x++) {
			if (l[x].cp & A_WDUMMY) continue;
			n += utf8(l[x].cp & CP_MASK, out + n);
		}
		if (a != y1) out[n++] = '\n';
	}
	out[n] = 0;
	*outlen = n;
	return out;
}
