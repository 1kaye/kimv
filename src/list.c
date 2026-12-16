#include "list.h"
#include "image.h"

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define MAX_SCAN_DEPTH 64
struct dir_id { dev_t dev; ino_t ino; };

void list_init(struct kimv_list *l) { *l = (struct kimv_list){ .loop_input = true }; }
void list_clear(struct kimv_list *l) { for (size_t i = 0; i < l->count; i++) free(l->items[i]); l->count = l->cur = 0; }
void list_free(struct kimv_list *l) { list_clear(l); free(l->items); *l = (struct kimv_list){0}; }
const char *list_current(const struct kimv_list *l) { return (l->count && l->cur < l->count) ? l->items[l->cur] : NULL; }
void list_print_all(const struct kimv_list *l) { for (size_t i = 0; i < l->count; i++) printf("%s\n", l->items[i]); }

static void list_push(struct kimv_list *l, const char *path) {
	if (l->count == l->cap) {
		size_t ncap = l->cap ? l->cap * 2 : 64;
		char **ni = realloc(l->items, ncap * sizeof(*ni));
		if (!ni) return;
		l->items = ni; l->cap = ncap;
	}
	char *dup = strdup(path);
	if (dup) l->items[l->count++] = dup;
}

static void scan_dir(struct kimv_list *l, const char *dir_path, bool recursive, struct dir_id *anc, int depth) {
	struct stat st;
	if (depth >= MAX_SCAN_DEPTH || (!depth && stat(dir_path, &st) != 0)) return;
	if (!depth) anc[depth++] = (struct dir_id){ st.st_dev, st.st_ino };
	struct dirent **ents = NULL;
	int n = scandir(dir_path, &ents, NULL, alphasort);
	if (n < 0) return;
	size_t dlen = strlen(dir_path);
	const char *sep = (dlen && dir_path[dlen - 1] == '/') ? "" : "/";
	for (int i = 0; i < n; i++) {
		const char *nm = ents[i]->d_name; char *full = NULL;
		if (strcmp(nm, ".") && strcmp(nm, "..") && asprintf(&full, "%s%s%s", dir_path, sep, nm) > 0) {
			if (stat(full, &st) == 0) {
				if (S_ISDIR(st.st_mode) && recursive && depth < MAX_SCAN_DEPTH) {
					bool seen = false;
					for (int k = 0; k < depth && !seen; k++) seen = anc[k].dev == st.st_dev && anc[k].ino == st.st_ino;
					if (!seen) { anc[depth] = (struct dir_id){ st.st_dev, st.st_ino }; scan_dir(l, full, true, anc, depth + 1); }
				} else if (S_ISREG(st.st_mode) && image_has_supported_ext(full)) list_push(l, full);
			}
			free(full);
		}
		free(ents[i]);
	}
	free(ents);
}

void list_add_path(struct kimv_list *l, const char *path, bool recursive) {
	struct stat st;
	if (!path || !*path) return;
	if (!strcmp(path, "-")) { list_add_stdin(l); return; }
	if (stat(path, &st) != 0) return;
	if (S_ISDIR(st.st_mode)) { struct dir_id anc[MAX_SCAN_DEPTH]; scan_dir(l, path, recursive, anc, 0); }
	else if (S_ISREG(st.st_mode)) list_push(l, path);
}

void list_add_with_siblings(struct kimv_list *l, const char *file_path, bool recursive) {
	struct stat tst, st;
	if (!file_path || !*file_path) return;
	if (stat(file_path, &tst) != 0 || !S_ISREG(tst.st_mode)) { list_add_path(l, file_path, recursive); return; }
	const char *sl = strrchr(file_path, '/'), *base = sl ? sl + 1 : file_path;
	char *dir = !sl ? strdup(".") : (sl == file_path ? strdup("/") : strndup(file_path, (size_t)(sl - file_path)));
	if (!dir) { list_push(l, file_path); return; }
	size_t start = l->count, ino_hit = SIZE_MAX;
	struct dir_id anc[MAX_SCAN_DEPTH];
	scan_dir(l, dir, false, anc, 0); free(dir);
	for (size_t i = start; i < l->count; i++) {
		const char *ib = strrchr(l->items[i], '/');
		if (!strcmp(l->items[i], file_path) || !strcmp(ib ? ib + 1 : l->items[i], base)) { l->cur = i; return; }
		if (ino_hit == SIZE_MAX && stat(l->items[i], &st) == 0 && st.st_dev == tst.st_dev && st.st_ino == tst.st_ino)
			ino_hit = i;
	}
	if (ino_hit != SIZE_MAX) { l->cur = ino_hit; return; }
	list_push(l, file_path);
	if (l->count) l->cur = l->count - 1;
}

void list_add_stdin(struct kimv_list *l) {
	char *line = NULL; size_t cap = 0;
	for (ssize_t n; (n = getline(&line, &cap, stdin)) > 0; ) {
		while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
		if (n > 0 && strcmp(line, "-")) list_add_path(l, line, false);
	}
	free(line);
}

static int hex_val(char c) {
	return (c >= '0' && c <= '9') ? c - '0' : (((c | 32) >= 'a' && (c | 32) <= 'f') ? (c | 32) - 'a' + 10 : -1);
}

size_t list_add_uri_list(struct kimv_list *l, const char *data, size_t len, bool recursive) {
	if (!data || !len) return 0;
	size_t before = l->count, pos = 0;
	while (pos < len) {
		size_t start = pos;
		while (pos < len && data[pos] != '\n' && data[pos] != '\r') pos++;
		size_t llen = pos - start;
		while (pos < len && (data[pos] == '\n' || data[pos] == '\r')) pos++;
		if (!llen || data[start] == '#') continue;
		const char *s = data + start;
		if (llen >= 7 && !strncmp(s, "file://", 7)) {
			s += 7; llen -= 7;
			if (llen && *s != '/') {
				const char *sl = memchr(s, '/', llen);
				if (!sl) continue;
				llen -= (size_t)(sl - s); s = sl;
			}
		}
		char *dec = malloc(llen + 1);
		if (!dec) continue;
		size_t di = 0;
		for (size_t i = 0; i < llen; i++) {
			int hi, lo;
			if (s[i] == '%' && i + 2 < llen && (hi = hex_val(s[i + 1])) >= 0 && (lo = hex_val(s[i + 2])) >= 0)
				dec[di++] = (char)((hi << 4) | lo), i += 2;
			else dec[di++] = s[i];
		}
		dec[di] = '\0';
		if (di && strcmp(dec, "-")) list_add_path(l, dec, recursive);
		free(dec);
	}
	return l->count - before;
}

bool list_move(struct kimv_list *l, long delta) {
	if (!l->count || !delta) return false;
	size_t n = l->count, cur = l->cur < n ? l->cur : 0;
	size_t mag = delta < 0 ? (size_t)(-(delta + 1)) + 1 : (size_t)delta, idx;
	if (l->loop_input) {
		size_t m = mag % n;
		idx = delta > 0 ? (m >= n - cur ? m - (n - cur) : cur + m) : (cur >= m ? cur - m : cur + (n - m));
	} else {
		idx = delta > 0 ? (mag >= n - 1 - cur ? n - 1 : cur + mag) : (mag >= cur ? 0 : cur - mag);
	}
	return idx != l->cur ? (l->cur = idx, true) : false;
}

bool list_goto(struct kimv_list *l, long index_1based) {
	if (!l->count || !index_1based) return false;
	size_t b = index_1based < 0 ? (size_t)(-(index_1based + 1)) + 1 : 0;
	size_t idx = index_1based > 0
		? ((size_t)index_1based - 1 < l->count ? (size_t)index_1based - 1 : l->count - 1)
		: (b < l->count ? l->count - b : 0);
	return idx != l->cur ? (l->cur = idx, true) : false;
}

bool list_select_spec(struct kimv_list *l, const char *spec) {
	if (!spec || !l->count) return false;
	for (size_t i = 0; i < l->count; i++) if (!strcmp(l->items[i], spec)) { l->cur = i; return true; }
	char *end = NULL; long idx = strtol(spec, &end, 10);
	return (end && !*end && idx) ? (list_goto(l, idx), true) : false;
}

bool list_remove_index(struct kimv_list *l, size_t idx) {
	if (idx >= l->count) return false;
	free(l->items[idx]);
	if (idx + 1 < l->count) memmove(&l->items[idx], &l->items[idx + 1], (l->count - idx - 1) * sizeof(char *));
	l->count--;
	if (idx < l->cur) l->cur--;
	if (!l->count) l->cur = 0;
	else if (l->cur >= l->count) l->cur = l->count - 1;
	return true;
}
