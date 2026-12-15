#include "list.h"
#include "image.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

void list_init(struct kimv_list *l) {
	memset(l, 0, sizeof(*l));
	l->loop_input = true;
}

void list_clear(struct kimv_list *l) {
	for (size_t i = 0; i < l->count; i++)
		free(l->items[i]);
	l->count = 0;
	l->cur = 0;
}

void list_free(struct kimv_list *l) {
	list_clear(l);
	free(l->items);
	memset(l, 0, sizeof(*l));
}

static void list_push(struct kimv_list *l, const char *path) {
	if (l->count == l->cap) {
		size_t ncap = l->cap ? l->cap * 2 : 64;
		char **nitems = realloc(l->items, ncap * sizeof(char *));
		if (!nitems)
			return;
		l->items = nitems;
		l->cap = ncap;
	}
	char *dup = strdup(path);
	if (!dup)
		return;
	l->items[l->count++] = dup;
}

static void scan_dir(struct kimv_list *l, const char *dir_path, bool recursive) {
	struct dirent **entries = NULL;
	int n = scandir(dir_path, &entries, NULL, alphasort);
	if (n < 0)
		return;

	size_t dlen = strlen(dir_path);
	bool trailing = (dlen > 0 && dir_path[dlen - 1] == '/');

	for (int i = 0; i < n; i++) {
		const char *name = entries[i]->d_name;
		if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
			free(entries[i]);
			continue;
		}
		size_t full_len = dlen + (trailing ? 0 : 1) + strlen(name) + 1;
		char *full = malloc(full_len);
		if (full) {
			snprintf(full, full_len, "%s%s%s", dir_path, trailing ? "" : "/", name);
			struct stat st;
			if (stat(full, &st) == 0) {
				if (S_ISDIR(st.st_mode)) {
					if (recursive)
						scan_dir(l, full, true);
				} else if (S_ISREG(st.st_mode) && image_has_supported_ext(full)) {
					list_push(l, full);
				}
			}
			free(full);
		}
		free(entries[i]);
	}
	free(entries);
}

void list_add_path(struct kimv_list *l, const char *path, bool recursive) {
	if (!path || path[0] == '\0')
		return;
	if (strcmp(path, "-") == 0) {
		list_add_stdin(l);
		return;
	}
	struct stat st;
	if (stat(path, &st) != 0)
		return;
	if (S_ISDIR(st.st_mode)) {
		scan_dir(l, path, recursive);
	} else if (S_ISREG(st.st_mode)) {
		list_push(l, path);
	}
}

void list_add_with_siblings(struct kimv_list *l, const char *file_path, bool recursive) {
	if (!file_path || file_path[0] == '\0')
		return;
	struct stat target_st;
	if (stat(file_path, &target_st) != 0 || !S_ISREG(target_st.st_mode)) {
		list_add_path(l, file_path, recursive);
		return;
	}

	const char *slash = strrchr(file_path, '/');
	char *dir = NULL;
	if (!slash) {
		dir = strdup(".");
	} else if (slash == file_path) {
		dir = strdup("/");
	} else {
		dir = strndup(file_path, (size_t)(slash - file_path));
	}
	if (!dir) {
		list_push(l, file_path);
		return;
	}

	size_t start = l->count;
	scan_dir(l, dir, false);
	free(dir);

	/* Match target file by (st_dev, st_ino) regardless of relative/absolute path spelling. */
	for (size_t i = start; i < l->count; i++) {
		struct stat st;
		if (stat(l->items[i], &st) == 0 &&
		    st.st_dev == target_st.st_dev && st.st_ino == target_st.st_ino) {
			l->cur = i;
			return;
		}
	}

	/* File had a non-standard extension not matched by scan_dir: add and select it. */
	list_push(l, file_path);
	if (l->count > 0)
		l->cur = l->count - 1;
}

void list_add_stdin(struct kimv_list *l) {
	char *line = NULL;
	size_t cap = 0;
	ssize_t n;
	while ((n = getline(&line, &cap, stdin)) > 0) {
		while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
			line[--n] = '\0';
		if (n > 0)
			list_add_path(l, line, false);
	}
	free(line);
}

static int hex_val(char c) {
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

size_t list_add_uri_list(struct kimv_list *l, const char *data, size_t len, bool recursive) {
	if (!data || len == 0)
		return 0;
	size_t before = l->count;
	size_t pos = 0;
	while (pos < len) {
		size_t start = pos;
		while (pos < len && data[pos] != '\n' && data[pos] != '\r')
			pos++;
		size_t llen = pos - start;
		while (pos < len && (data[pos] == '\n' || data[pos] == '\r'))
			pos++;
		if (llen == 0 || data[start] == '#')
			continue;

		const char *s = data + start;
		if (llen >= 7 && strncmp(s, "file://", 7) == 0) {
			s += 7;
			llen -= 7;
			/* Strip optional host (e.g. file://localhost/...) up to leading '/'. */
			if (llen > 0 && s[0] != '/') {
				const char *slash = memchr(s, '/', llen);
				if (!slash)
					continue;
				llen -= (size_t)(slash - s);
				s = slash;
			}
		}

		char *decoded = malloc(llen + 1);
		if (!decoded)
			continue;
		size_t di = 0;
		for (size_t i = 0; i < llen; i++) {
			if (s[i] == '%' && i + 2 < llen) {
				int hi = hex_val(s[i + 1]);
				int lo = hex_val(s[i + 2]);
				if (hi >= 0 && lo >= 0) {
					decoded[di++] = (char)((hi << 4) | lo);
					i += 2;
					continue;
				}
			}
			decoded[di++] = s[i];
		}
		decoded[di] = '\0';
		if (di > 0)
			list_add_path(l, decoded, recursive);
		free(decoded);
	}
	return l->count - before;
}

const char *list_current(const struct kimv_list *l) {
	if (l->count == 0 || l->cur >= l->count)
		return NULL;
	return l->items[l->cur];
}

bool list_move(struct kimv_list *l, long delta) {
	if (l->count == 0 || delta == 0)
		return false;
	long idx = (long)l->cur + delta;
	if (l->loop_input) {
		long n = (long)l->count;
		idx = ((idx % n) + n) % n;
	} else {
		if (idx < 0) idx = 0;
		if (idx >= (long)l->count) idx = (long)l->count - 1;
	}
	if ((size_t)idx == l->cur)
		return false;
	l->cur = (size_t)idx;
	return true;
}

bool list_goto(struct kimv_list *l, long index_1based) {
	if (l->count == 0 || index_1based == 0)
		return false;
	long idx;
	if (index_1based > 0)
		idx = index_1based - 1;
	else
		idx = (long)l->count + index_1based;
	if (idx < 0) idx = 0;
	if (idx >= (long)l->count) idx = (long)l->count - 1;
	if ((size_t)idx == l->cur)
		return false;
	l->cur = (size_t)idx;
	return true;
}

bool list_select_spec(struct kimv_list *l, const char *spec) {
	if (!spec || l->count == 0)
		return false;
	/* Match exact path first, then fall back to 1-based index. */
	for (size_t i = 0; i < l->count; i++) {
		if (strcmp(l->items[i], spec) == 0) {
			l->cur = i;
			return true;
		}
	}
	char *end = NULL;
	long idx = strtol(spec, &end, 10);
	if (end && *end == '\0' && idx != 0) {
		list_goto(l, idx);
		return true;
	}
	return false;
}

bool list_remove_index(struct kimv_list *l, size_t idx) {
	if (idx >= l->count)
		return false;
	free(l->items[idx]);
	if (idx + 1 < l->count)
		memmove(&l->items[idx], &l->items[idx + 1], (l->count - idx - 1) * sizeof(char *));
	l->count--;
	if (l->count == 0)
		l->cur = 0;
	else if (l->cur >= l->count)
		l->cur = l->count - 1;
	return true;
}

void list_print_all(const struct kimv_list *l) {
	for (size_t i = 0; i < l->count; i++)
		printf("%s\n", l->items[i]);
}
