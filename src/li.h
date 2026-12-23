// literm — shared declarations. C-style C++: no STL, no exceptions, no RTTI.
#pragma once
#include <stdint.h>
#include <stddef.h>

// ---- cells ---------------------------------------------------------------
// cp: low 21 bits = codepoint, high bits = attributes.
enum : uint32_t {
	CP_MASK     = 0x1FFFFF,
	A_BOLD      = 1u << 21,
	A_FAINT     = 1u << 22,
	A_ITALIC    = 1u << 23,
	A_UNDER     = 1u << 24,
	A_REVERSE   = 1u << 25,
	A_INVIS     = 1u << 26,
	A_STRIKE    = 1u << 27,
	A_WIDE      = 1u << 28,
	A_WDUMMY    = 1u << 29,
	A_MASK      = 0xFFE00000u,
};
// colors: 0..255 palette index, DEF_FG/DEF_BG, or COL_RGB|0xRRGGBB
enum : uint32_t { DEF_FG = 256, DEF_BG = 257, COL_RGB = 0x01000000u };

struct Cell { uint32_t cp, fg, bg; };

// ---- config --------------------------------------------------------------
struct Config {
	char font[512], font_bold[512], font_fallback[512];
	char shell[256], prompt_symbol[32];
	float font_size;
	uint32_t fg, bg, cursor, selection;
	uint32_t palette[16];
	int cursor_style;          // 0 block, 1 bar, 2 underline
	bool autocomplete, prompt, restore_dir;
	int scrollback, padding, fps;
};
extern Config cfg;
void config_load();

// ---- font ----------------------------------------------------------------
extern int cw, ch, baseline;   // cell size + baseline, in buffer pixels
bool font_init(float px);      // (re)load at pixel size; flushes glyph cache
static inline int glyph_stride(int cells) { return (cw * cells + 3) & ~3; }   // room for 4-pixel SIMD
// Gamma-corrected alpha map, glyph_stride(cells) x ch, zero past cw * cells. NULL = blank.
const uint8_t *glyph(uint32_t cp, bool bold, int cells);

// ---- terminal ------------------------------------------------------------
struct Cursor {
	int x, y;
	uint32_t attr, fg, bg;
	bool wrapnext, origin;
	bool gfx;                   // DEC special graphics in G0
};

struct Term {
	int rows, cols;
	Cell **lines, **pri, **alt; // alt: null unless altscreen
	bool altscreen;
	uint8_t *dirty;             // per screen row
	bool changed;               // something needs drawing
	Cursor c, saved[2];
	int top, bot;
	uint8_t *tabs;
	// modes
	bool autowrap, insert, appcursor, cursor_visible, bracketed, focus_events;
	bool sync;                  // ?2026 synchronized output
	int mouse;                  // 0, 1000, 1002, 1003
	bool mouse_sgr;
	int cursor_shape;           // DECSCUSR value, 0 = config default
	// scrollback ring (oldest at sb_head)
	uint8_t **sb;               // packed lines, see term.cpp
	int sb_cap, sb_count, sb_head;
	uint64_t sb_total;          // lines ever pushed; absolute line of screen row r = sb_total + r
	int view;                   // lines scrolled back
	// selection (absolute line coordinates)
	bool sel_on, sel_empty;
	int sel_mode;               // 0 char, 1 word, 2 line
	uint64_t sy0, sy1; int sx0, sx1;
	// title
	char title[256];
	bool title_changed;
};
extern Term T;

void term_init(int cols, int rows, int scrollback);
void term_resize(int cols, int rows);
void term_feed(const uint8_t *s, size_t n);
// y = visible row. Cells past len are default blanks. Valid until the next call.
const Cell *term_view_line(int y, int *len);
void term_scroll_view(int delta);              // + = back in history
void term_mark_all();
void term_sel_start(int x, int y, int mode);   // visible coords
void term_sel_extend(int x, int y);
void term_sel_clear();
void term_sel_span(uint64_t absy, int *from, int *to);   // selected columns, inclusive; none: to < from
char *term_sel_text(size_t *len);              // malloc'd utf-8

// implemented in main.cpp
void pty_write(const char *s, size_t n);
