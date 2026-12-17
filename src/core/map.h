/* A hash map from a pair of strings to a pointer, to find what the cluster
 * state and the fence keep in arrays without looking through them.
 *
 * Its own order is never shown: whoever walks what it finds walks the arrays
 * or lists it points into. So it does not touch the determinism of the state.
 * Keys come from managers and workers, who are trusted; the hash has no
 * secret seed. */
#ifndef ATLAS_MAP_H
#define ATLAS_MAP_H

#include <stddef.h>

typedef struct at_map at_map;
typedef void          at_map_free_fn(void *value);

at_map *at_map_create(void);
void    at_map_free(at_map *m, at_map_free_fn *free_value);
void   *at_map_get(const at_map *m, const char *a, const char *b);
int     at_map_put(at_map *m, const char *a, const char *b, void *value);
void    at_map_remove(at_map *m, const char *a, const char *b);
size_t  at_map_count(const at_map *m);

#endif
