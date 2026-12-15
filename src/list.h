#ifndef KIMV_LIST_H
#define KIMV_LIST_H

#include <stdbool.h>
#include <stddef.h>

struct kimv_list {
	char **items;
	size_t count;
	size_t cap;
	size_t cur;
	bool loop_input;
};

void list_init(struct kimv_list *l);
void list_free(struct kimv_list *l);
void list_clear(struct kimv_list *l);

void list_add_path(struct kimv_list *l, const char *path, bool recursive);
void list_add_with_siblings(struct kimv_list *l, const char *file_path, bool recursive);
void list_add_stdin(struct kimv_list *l);
/* Parse text/uri-list (or newline-separated paths) from drag-and-drop.
 * Returns number of newly added entries. */
size_t list_add_uri_list(struct kimv_list *l, const char *data, size_t len, bool recursive);

const char *list_current(const struct kimv_list *l);
bool list_move(struct kimv_list *l, long delta);
bool list_goto(struct kimv_list *l, long index_1based);
bool list_select_spec(struct kimv_list *l, const char *spec);
bool list_remove_index(struct kimv_list *l, size_t idx);
void list_print_all(const struct kimv_list *l);

#endif
