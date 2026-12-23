// literm — config: ~/.config/literm/config, plain "key = value" lines.
#include "li.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>
#include <sys/stat.h>

Config cfg;

static const char *font_candidates[] = {
	"/usr/share/fonts/TTF/JetBrainsMonoNerdFontMono-Regular.ttf",
	"/usr/share/fonts/TTF/JetBrainsMono-Regular.ttf",
	"/usr/share/fonts/TTF/Hack-Regular.ttf",
	"/usr/share/fonts/TTF/DejaVuSansMono.ttf",
	"/usr/share/fonts/noto/NotoSansMono-Regular.ttf",
	"/usr/share/fonts/liberation/LiberationMono-Regular.ttf",
	"/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
	nullptr,
};
static const char *fallback_candidates[] = {   // every existing one is used, in order
	"/usr/share/fonts/noto/NotoSansMono-Regular.ttf",
	"/usr/share/fonts/TTF/DejaVuSansMono.ttf",
	"/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
	"/usr/share/fonts/adobe-source-han-sans/SourceHanSans.ttc",
	"/usr/share/fonts/wenquanyi/wqy-zenhei/wqy-zenhei.ttc",
	nullptr,
};

// Soft, low-saturation palette for a pitch-black background.
static const uint32_t default_palette[16] = {
	0x1c1c1c, 0xc06c6c, 0x8fa876, 0xc9b071, 0x7896b0, 0xa38bb0, 0x74a8a3, 0xb8b8b8,
	0x5c5c5c, 0xd98080, 0xa5bf8c, 0xdcc48a, 0x91aecb, 0xbba3c9, 0x8cc0bb, 0xd8d8d8,
};

static const char *first_existing(const char **list) {
	for (int i = 0; list[i]; i++)
		if (access(list[i], R_OK) == 0) return list[i];
	return "";
}

static void copy(char *dst, size_t cap, const char *src) {
	snprintf(dst, cap, "%s", src);
}

static bool parse_bool(const char *v) {
	return !strcmp(v, "on") || !strcmp(v, "true") || !strcmp(v, "yes") || !strcmp(v, "1");
}

static uint32_t parse_color(const char *v, uint32_t def) {
	if (*v == '#') v++;
	char *end;
	unsigned long c = strtoul(v, &end, 16);
	return (end != v && *end == 0 && end - v == 6) ? (uint32_t)c : def;
}

static void defaults() {
	memset(&cfg, 0, sizeof cfg);
	copy(cfg.font, sizeof cfg.font, first_existing(font_candidates));
	for (int i = 0; fallback_candidates[i]; i++) {
		if (access(fallback_candidates[i], R_OK)) continue;
		size_t n = strlen(cfg.font_fallback);
		snprintf(cfg.font_fallback + n, sizeof cfg.font_fallback - n, "%s%s", n ? ", " : "", fallback_candidates[i]);
	}
	copy(cfg.prompt_symbol, sizeof cfg.prompt_symbol, "\xe2\x96\xb6");  // ▶
	cfg.font_size = 15;
	cfg.fg = 0xd8d8d8;
	cfg.bg = 0x000000;
	cfg.cursor = 0xd8d8d8;
	cfg.selection = 0x333333;
	memcpy(cfg.palette, default_palette, sizeof default_palette);
	cfg.autocomplete = true;
	cfg.prompt = true;
	cfg.restore_dir = true;
	cfg.scrollback = 3000;
	cfg.padding = 6;
	cfg.fps = 60;
}

static void write_default(const char *dir, const char *path) {
	mkdir(dir, 0755);
	FILE *f = fopen(path, "w");
	if (!f) return;
	fprintf(f,
		"# literm config — key = value, '#' starts a comment.\n"
		"# Restart li to apply changes.\n\n"
		"# Font: any TrueType/OpenType file. Size is in pixels.\n"
		"font = %s\n"
		"# font_bold = /path/to/Bold.ttf   (unset = synthetic bold)\n"
		"# Comma-separated fonts tried in order for glyphs the main font lacks (e.g. CJK).\n"
		"font_fallback = %s\n"
		"font_size = %g\n\n"
		"# Colors (hex RRGGBB). color0 .. color15 override the 16-color palette.\n"
		"background = %06x\n"
		"foreground = %06x\n"
		"cursor = %06x\n"
		"selection = %06x\n\n"
		"# block | bar | underline\n"
		"cursor_style = block\n\n"
		"# Shell prompt: current directory name, then the symbol on the next line.\n"
		"# prompt = off keeps your shell's own prompt.\n"
		"prompt = on\n"
		"prompt_symbol = %s\n\n"
		"# Inline autocomplete (fish autosuggestions): on | off\n"
		"autocomplete = on\n\n"
		"# Open new windows in the directory last worked in: on | off\n"
		"restore_dir = on\n\n"
		"# Lines of history kept for scrollback.\n"
		"scrollback = %d\n\n"
		"padding = %d\n"
		"fps = %d\n\n"
		"# Shell to run (default: your login shell).\n"
		"# shell = /usr/bin/fish\n",
		cfg.font, cfg.font_fallback, cfg.font_size, cfg.bg, cfg.fg, cfg.cursor,
		cfg.selection, cfg.prompt_symbol, cfg.scrollback, cfg.padding, cfg.fps);
	fclose(f);
}

static char *trim(char *s) {
	while (isspace((unsigned char)*s)) s++;
	char *e = s + strlen(s);
	while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
	return s;
}

void config_load() {
	defaults();
	char dir[512], path[600];
	const char *xdg = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");
	if (xdg && *xdg) snprintf(dir, sizeof dir, "%s/literm", xdg);
	else snprintf(dir, sizeof dir, "%s/.config/literm", home ? home : "/tmp");
	snprintf(path, sizeof path, "%s/config", dir);

	FILE *f = fopen(path, "r");
	if (!f) { write_default(dir, path); return; }
	char line[1024];
	while (fgets(line, sizeof line, f)) {
		char *s = trim(line);
		if (!*s || *s == '#') continue;
		char *eq = strchr(s, '=');
		if (!eq) continue;
		*eq = 0;
		char *k = trim(s), *v = trim(eq + 1);
		if (!strcmp(k, "font")) copy(cfg.font, sizeof cfg.font, v);
		else if (!strcmp(k, "font_bold")) copy(cfg.font_bold, sizeof cfg.font_bold, v);
		else if (!strcmp(k, "font_fallback")) copy(cfg.font_fallback, sizeof cfg.font_fallback, v);
		else if (!strcmp(k, "font_size")) { float x = strtof(v, nullptr); if (x >= 4 && x <= 200) cfg.font_size = x; }
		else if (!strcmp(k, "background")) cfg.bg = parse_color(v, cfg.bg);
		else if (!strcmp(k, "foreground")) cfg.fg = parse_color(v, cfg.fg);
		else if (!strcmp(k, "cursor")) cfg.cursor = parse_color(v, cfg.cursor);
		else if (!strcmp(k, "selection")) cfg.selection = parse_color(v, cfg.selection);
		else if (!strncmp(k, "color", 5) && isdigit((unsigned char)k[5])) {
			int i = atoi(k + 5);
			if (i >= 0 && i < 16) cfg.palette[i] = parse_color(v, cfg.palette[i]);
		}
		else if (!strcmp(k, "cursor_style"))
			cfg.cursor_style = !strcmp(v, "bar") ? 1 : !strcmp(v, "underline") ? 2 : 0;
		else if (!strcmp(k, "prompt")) cfg.prompt = parse_bool(v);
		else if (!strcmp(k, "restore_dir")) cfg.restore_dir = parse_bool(v);
		else if (!strcmp(k, "prompt_symbol")) copy(cfg.prompt_symbol, sizeof cfg.prompt_symbol, v);
		else if (!strcmp(k, "autocomplete")) cfg.autocomplete = parse_bool(v);
		else if (!strcmp(k, "scrollback")) { int x = atoi(v); cfg.scrollback = x < 0 ? 0 : x > 100000 ? 100000 : x; }
		else if (!strcmp(k, "padding")) { int x = atoi(v); cfg.padding = x < 0 ? 0 : x > 100 ? 100 : x; }
		else if (!strcmp(k, "fps")) { int x = atoi(v); cfg.fps = x < 1 ? 1 : x > 240 ? 240 : x; }
		else if (!strcmp(k, "shell")) copy(cfg.shell, sizeof cfg.shell, v);
	}
	fclose(f);
}
