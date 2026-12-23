// Headless tests for the emulator core (term.cpp). Run: make test
#include "../src/li.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

Config cfg;
static char replies[256];
static size_t nreplies;
void pty_write(const char *s, size_t n) {
	if (nreplies + n < sizeof replies) { memcpy(replies + nreplies, s, n); nreplies += n; replies[nreplies] = 0; }
}

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static void feed(const char *s) { term_feed((const uint8_t *)s, strlen(s)); }
static const char *row(int y) {   // visible row as ascii (wide/non-ascii -> '?')
	static char b[512];
	int len;
	const Cell *l = term_view_line(y, &len);
	int n = 0;
	for (int x = 0; x < T.cols; x++) {
		uint32_t cp = x < len ? (l[x].cp & CP_MASK) : ' ';
		if (x < len && (l[x].cp & A_WDUMMY)) continue;
		b[n++] = cp < 128 ? (char)cp : '?';
	}
	while (n && b[n - 1] == ' ') n--;
	b[n] = 0;
	return b;
}

int main() {
	cfg.fg = 0xd8d8d8; cfg.bg = 0; cfg.cursor = 0xd8d8d8;

	term_init(10, 4, 100);
	feed("hello\r\nworld");
	CHECK(!strcmp(row(0), "hello") && !strcmp(row(1), "world"));
	CHECK(T.c.x == 5 && T.c.y == 1);

	// autowrap + scrollback
	feed("\033[2J\033[H");
	for (int i = 0; i < 10; i++) { char b[16]; snprintf(b, sizeof b, "L%d\r\n", i); feed(b); }
	CHECK(T.sb_count == 7);
	CHECK(!strcmp(row(0), "L7") && !strcmp(row(2), "L9"));
	term_scroll_view(3);
	CHECK(!strcmp(row(0), "L4") && !strcmp(row(3), "L7"));
	feed("x\r\n");   // new output keeps the viewport anchored
	CHECK(!strcmp(row(0), "L4"));
	term_scroll_view(-1000);
	CHECK(T.view == 0);
	feed("0123456789AB");
	CHECK(!strcmp(row(2), "0123456789") && !strcmp(row(3), "AB"));

	// wide characters wrap as a unit
	feed("\033[2J\033[H12345678\xe6\x97\xa5\xe6\x9c\xac");   // 日本 needs 4 cols, only 2 left
	CHECK(!strcmp(row(0), "12345678?") && !strcmp(row(1), "?"));
	CHECK(T.lines[0][8].cp & A_WIDE && T.lines[0][9].cp & A_WDUMMY);

	// alternate screen keeps the primary screen and cursor
	feed("\033[2J\033[Hprimary");
	feed("\033[?1049h");
	CHECK(T.altscreen && !strcmp(row(0), ""));
	feed("alt!");
	feed("\033[?1049l");
	CHECK(!T.altscreen && !strcmp(row(0), "primary") && T.c.x == 7);

	// scroll region
	feed("\033[2J\033[H1\r\n2\r\n3\r\n4\033[2;3r\033[3;1H\n");
	CHECK(!strcmp(row(0), "1") && !strcmp(row(1), "3") && !strcmp(row(2), "") && !strcmp(row(3), "4"));
	feed("\033[r");

	// insert/delete lines and characters
	feed("\033[2J\033[Habcdef\033[1;3H\033[2P");
	CHECK(!strcmp(row(0), "abef"));
	feed("\033[1;2H\033[2@");
	CHECK(!strcmp(row(0), "a  bef"));

	// device replies
	nreplies = 0;
	feed("\033[c\033[5;3H\033[6n");
	CHECK(!strcmp(replies, "\033[?6c\033[4;3R"));   // row clamped to 4

	// ED 3 clears scrollback
	feed("\033[3J");
	CHECK(T.sb_count == 0);

	// resize: shrinking pushes the top into scrollback, growing pulls it back
	feed("\033[2J\033[Ha\r\nb\r\nc\r\nd");
	term_resize(10, 2);
	CHECK(T.sb_count == 2 && !strcmp(row(0), "c") && !strcmp(row(1), "d") && T.c.y == 1);
	term_resize(10, 4);
	CHECK(T.sb_count == 0 && !strcmp(row(0), "a") && !strcmp(row(3), "d") && T.c.y == 3);
	term_resize(5, 4);
	feed("\r\033[Kxyzuvw");
	CHECK(!strcmp(row(3), "w") || !strcmp(row(2), "xyzuv"));

	// selection across lines
	term_resize(10, 4);
	feed("\033[3J\033[2J\033[Hfoo bar\r\nbaz");
	term_sel_start(4, 0, 0);
	term_sel_extend(1, 1);
	size_t n;
	char *t = term_sel_text(&n);
	CHECK(t && !strcmp(t, "bar\nba"));
	free(t);
	term_sel_start(5, 0, 1);   // double click = word
	t = term_sel_text(&n);
	CHECK(t && !strcmp(t, "bar"));
	free(t);
	term_sel_clear();

	// copying a selection made before the window got narrower must stay in bounds
	term_resize(40, 4);
	feed("\033[3J\033[2J\033[H");
	for (int i = 0; i < 40; i++) feed("\xe6\x97\xa5" + (i % 2) * 3);
	feed("\r\n\n\n\n\n");
	term_scroll_view(100);
	term_sel_start(0, 0, 0);
	term_sel_extend(39, 0);
	term_resize(4, 4);
	t = term_sel_text(&n);
	CHECK(n <= 4 * 4);
	free(t);
	term_sel_clear();
	term_resize(10, 4);

	// scrollback keeps styles and wide characters
	feed("\033[3J\033[2J\033[H\033[31mr\033[0m\xe6\x97\xa5\xe6\x9c\xac\033[1;48;2;1;2;3m\xc3\xa9\xe2\x94\x82 \033[0m.\r\n\n\n\n\n");
	term_scroll_view(100);
	int len;
	const Cell *l = term_view_line(0, &len);
	CHECK(len == 9 && l[0].cp == 'r' && l[0].fg == 1 && l[1].cp == (0x65e5 | A_WIDE) && l[2].cp == (' ' | A_WDUMMY));
	CHECK(l[3].cp == (0x672c | A_WIDE) && l[5].cp == (0xe9 | A_BOLD) && l[6].cp == (0x2502 | A_BOLD));
	CHECK(l[7].bg == (COL_RGB | 0x010203) && l[8].cp == '.' && l[8].bg == DEF_BG);
	term_scroll_view(-100);

	// overwriting an orphaned wide-character half leaves the cell before it alone
	feed("\033[2J\033[H\xe6\x97\xa5\033[H\033[X" "ab");
	CHECK(!strcmp(row(0), "ab"));

	// SGR colors
	feed("\033[1;38;2;1;2;3;48;5;200mX\033[0m");
	Cell c = T.lines[T.c.y][T.c.x - 1];
	CHECK((c.cp & A_BOLD) && c.fg == (COL_RGB | 0x010203) && c.bg == 200);

	// OSC title, both terminators
	feed("\033]0;hi there\007");
	CHECK(!strcmp(T.title, "hi there"));
	feed("\033]2;x\033\\");
	CHECK(!strcmp(T.title, "x"));

	// fuzz: random bytes must never crash (run under ASan/UBSan)
	srand(1);
	static uint8_t junk[1 << 16];
	for (int round = 0; round < 200; round++) {
		for (size_t i = 0; i < sizeof junk; i++) {
			int r = rand();
			junk[i] = (r & 7) == 0 ? 0x1b : (r & 15) == 1 ? '[' : (uint8_t)(r >> 8);
		}
		term_feed(junk, sizeof junk);
		if (round % 50 == 0) term_resize(1 + rand() % 120, 1 + rand() % 50);
		if (round % 30 == 0) { term_scroll_view(rand() % 50); term_sel_start(0, 0, 0); term_sel_extend(5, 3); free(term_sel_text(&n)); }
	}

	printf(fails ? "%d test(s) failed\n" : "all tests passed\n", fails);
	return fails != 0;
}
