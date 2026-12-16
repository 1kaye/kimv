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

void list_clear(struct kimv_list *l) {
	for (size_t i = 0; i < l->count; i++) free(l->items[i]);
	l->count = l->cur = 0;
}

void list_free(struct kimv_list *l) { list_clear(l); free(l->items); *l = (struct kimv_list){0}; }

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

static void scan_dir(struct kimv_list *l, const char *dir_path, bool recursive,
                     struct dir_id *anc, int depth) {
	struct stat st;
	if (depth >= MAX_SCAN_DEPTH || (depth == 0 && stat(dir_path, &st) != 0)) return;
	if (depth == 0) anc[depth++] = (struct dir_id){ st.st_dev, st.st_ino };
	struct dirent **ents = NULL;
	int n = scandir(dir_path, &ents, NULL, alphasort);
	if (n < 0) return;
	size_t dlen = strlen(dir_path);
	const char *sep = (dlen > 0 && dir_path[dlen - 1] == '/') ? "" : "/";
	for (int i = 0; i < n; i++) {
		const char *nm = ents[i]->d_name;
		char *full = NULL;
		if (strcmp(nm, ".") != 0 && strcmp(nm, "..") != 0 &&
		    asprintf(&full, "%s%s%s", dir_path, sep, nm) > 0) {
			if (stat(full, &st) == 0) {
				if (S_ISDIR(st.st_mode) && recursive && depth < MAX_SCAN_DEPTH) {
					bool seen = false;
					for (int k = 0; k < depth && !seen; k++)
						seen = (anc[k].dev == st.st_dev && anc[k].ino == st.st_ino);
					if (!seen) {
						anc[depth] = (struct dir_id){ st.st_dev, st.st_ino };
						scan_dir(l, full, true, anc, depth + 1);
					}
				} else if (S_ISREG(st.st_mode) && image_has_supported_ext(full)) {
					list_push(l, full);
				}
			}
			free(full);
		}
		free(ents[i]);
	}
	free(ents);
}

void list_add_path(struct kimv_list *l, const char *path, bool recursive) {
	if (!path || !path[0]) return;
	if (strcmp(path, "-") == 0) { list_add_stdin(l); return; }
	struct stat st;
	if (stat(path, &st) != 0) return;
	if (S_ISDIR(st.st_mode)) {
		struct dir_id anc[MAX_SCAN_DEPTH];
		scan_dir(l, path, recursive, anc, 0);
	} else if (S_ISREG(st.st_mode)) {
		list_push(l, path);
	}
}

void list_add_with_siblings(struct kimv_list *l, const char *file_path, bool recursive) {
	struct stat tst, st;
	if (!file_path || !file_path[0]) return;
	if (stat(file_path, &tst) != 0 || !S_ISREG(tst.st_mode)) { list_add_path(l, file_path, recursive); return; }
	const char *sl = strrchr(file_path, '/'), *base = sl ? sl + 1 : file_path;
	char *dir = !sl ? strdup(".") : (sl == file_path ? strdup("/") : strndup(file_path, (size_t)(sl - file_path)));
	if (!dir) { list_push(l, file_path); return; }
	size_t start = l->count, ino_hit = SIZE_MAX;
	struct dir_id anc[MAX_SCAN_DEPTH];
	scan_dir(l, dir, false, anc, 0);
	free(dir);
	for (size_t i = start; i < l->count; i++) {
		const char *ib = strrchr(l->items[i], '/');
		if (strcmp(l->items[i], file_path) == 0 || strcmp(ib ? ib + 1 : l->items[i], base) == 0) {
			l->cur = i; return;
		}
		if (ino_hit == SIZE_MAX && stat(l->items[i], &st) == 0 &&
		    st.st_dev == tst.st_dev && st.st_ino == tst.st_ino)
			ino_hit = i;
	}
	if (ino_hit != SIZE_MAX) { l->cur = ino_hit; return; }
	list_push(l, file_path);
	if (l->count > 0) l->cur = l->count - 1;
}

void list_add_stdin(struct kimv_list *l) {
	char *line = NULL;
	size_t cap = 0;
	ssize_t n;
	while ((n = getline(&line, &cap, stdin)) > 0) {
		while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
		if (n > 0 && strcmp(line, "-") != 0) list_add_path(l, line, false);
	}
	free(line);
}

static int hex_val(char c) {
	if (c >= '0' && c <= '9') return c - '0';
	return ((c | 32) >= 'a' && (c | 32) <= 'f') ? (c | 32) - 'a' + 10 : -1;
}

size_t list_add_uri_list(struct kimv_list *l, const char *data, size_t len, bool recursive) {
	if (!data || len == 0) return 0;
	size_t before = l->count, pos = 0;
	while (pos < len) {
		size_t start = pos;
		while (pos < len && data[pos] != '\n' && data[pos] != '\r') pos++;
		size_t llen = pos - start;
		while (pos < len && (data[pos] == '\n' || data[pos] == '\r')) pos++;
		if (llen == 0 || data[start] == '#') continue;
		const char *s = data + start;
		if (llen >= 7 && strncmp(s, "file://", 7) == 0) {
			s += 7; llen -= 7;
			if (llen > 0 && s[0] != '/') {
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
			else
				dec[di++] = s[i];
		}
		dec[di] = '\0';
		if (di > 0 && strcmp(dec, "-") != 0) list_add_path(l, dec, recursive);
		free(dec);
	}
	return l->count - before;
}

const char *list_current(const struct kimv_list *l) {
	return (l->count > 0 && l->cur < l->count) ? l->items[l->cur] : NULL;
}

bool list_move(struct kimv_list *l, long delta) {
	if (l->count == 0 || delta == 0) return false;
	size_t n = l->count, cur = l->cur < n ? l->cur : 0, idx;
	if (delta > 0) {
		size_t s = (size_t)delta;
		idx = l->loop_input ? ((s %= n) >= n - cur ? s - (n - cur) : cur + s)
		                    : (s >= n - 1 - cur ? n - 1 : cur + s);
	} else {
		size_t m = (size_t)(-(delta + 1)); /* overflow-free for LONG_MIN */
		size_t b = l->loop_input ? (m % n + 1) % n : m + 1;
		idx = l->loop_input ? (cur >= b ? cur - b : cur + (n - b))
		                    : (b >= cur ? 0 : cur - b);
	}
	if (idx == l->cur) return false;
	l->cur = idx;
	return true;
}

bool list_goto(struct kimv_list *l, long index_1based) {
	if (l->count == 0 || index_1based == 0) return false;
	size_t idx = index_1based > 0
		? ((size_t)index_1based - 1 < l->count ? (size_t)index_1based - 1 : l->count - 1)
		: ((size_t)(-(index_1based + 1)) + 1 < l->count ? l->count - ((size_t)(-(index_1based + 1)) + 1) : 0);
	if (idx == l->cur) return false;
	l->cur = idx;
	return true;
}

bool list_select_spec(struct kimv_list *l, const char *spec) {
	if (!spec || l->count == 0) return false;
	for (size_t i = 0; i < l->count; i++)
		if (strcmp(l->items[i], spec) == 0) { l->cur = i; return true; }
	char *end = NULL;
	long idx = strtol(spec, &end, 10);
	return (end && *end == '\0' && idx != 0) ? (list_goto(l, idx), true) : false;
}

bool list_remove_index(struct kimv_list *l, size_t idx) {
	if (idx >= l->count) return false;
	free(l->items[idx]);
	if (idx + 1 < l->count)
		memmove(&l->items[idx], &l->items[idx + 1], (l->count - idx - 1) * sizeof(char *));
	l->count--;
	if (idx < l->cur) l->cur--;
	if (l->count == 0) l->cur = 0;
	else if (l->cur >= l->count) l->cur = l->count - 1;
	return true;
}

void list_print_all(const struct kimv_list *l) {
	for (size_t i = 0; i < l->count; i++) printf("%s\n", l->items[i]);
}
