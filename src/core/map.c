#include "core/map.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* A key is both strings with the zero byte of the first between them, so
 * that no two pairs make the same key. */
typedef struct {
    uint64_t hash;
    char    *key; /* NULL: the slot is empty */
    size_t   len;
    void    *value;
} slot;

struct at_map {
    slot  *slots;
    size_t cap; /* a power of two, or 0 */
    size_t count;
};

/**
 * Creates an empty map.
 * @return  the map, or NULL if out of memory
 */
at_map *at_map_create(void) {
    return calloc(1, sizeof(at_map));
}

/**
 * Frees a map, and with a function what its keys lead to.
 * @param m           the map, or NULL
 * @param free_value  called for every value, or NULL
 */
void at_map_free(at_map *m, at_map_free_fn *free_value) {
    if (!m) {
        return;
    }

    for (size_t i = 0; i < m->cap; i++) {
        if (!m->slots[i].key) {
            continue;
        }
        free(m->slots[i].key);
        if (free_value) {
            free_value(m->slots[i].value);
        }
    }

    free(m->slots);
    free(m);
}

/**
 * Hashes a key, with FNV-1a as at_text_hash.
 * @param a  its first string
 * @param b  its second
 * @return   the hash
 */
static uint64_t hash_of(const char *a, const char *b) {
    uint64_t h = 14695981039346656037u;
    for (const char *p = a; *p; p++) {
        h = (h ^ (uint8_t)*p) * 1099511628211u;
    }

    /* The zero between them. */
    h *= 1099511628211u;
    for (const char *p = b; *p; p++) {
        h = (h ^ (uint8_t)*p) * 1099511628211u;
    }
    return h;
}

/**
 * Checks whether a slot holds a key.
 * @param s  the slot, which is not empty
 * @param h  the key's hash
 * @param a  its first string
 * @param b  its second
 * @return   nonzero if it does
 */
static int holds(const slot *s, uint64_t h, const char *a, const char *b) {
    size_t la = strlen(a);
    if (s->hash != h || s->len != la + 1 + strlen(b)) {
        return 0;
    }
    return memcmp(s->key, a, la + 1) == 0 && strcmp(s->key + la + 1, b) == 0;
}

/**
 * Finds the slot of a key, or the empty one where it would go.
 * @param m  the map, which has slots
 * @param h  the key's hash
 * @param a  its first string
 * @param b  its second
 * @return   the slot's place
 */
static size_t find(const at_map *m, uint64_t h, const char *a, const char *b) {
    size_t mask = m->cap - 1;
    size_t i    = h & mask;
    while (m->slots[i].key && !holds(&m->slots[i], h, a, b)) {
        i = (i + 1) & mask;
    }
    return i;
}

/**
 * Finds what a key leads to.
 * @param m  the map
 * @param a  the key's first string
 * @param b  its second
 * @return   the value, or NULL if there is none
 */
void *at_map_get(const at_map *m, const char *a, const char *b) {
    if (!m->count) {
        return NULL;
    }
    const slot *s = &m->slots[find(m, hash_of(a, b), a, b)];
    return s->key ? s->value : NULL;
}

/**
 * Finds the first empty slot for a hash.
 * @param m  the map, which has an empty slot
 * @param h  the hash
 * @return   the slot's place
 */
static size_t empty_slot(const at_map *m, uint64_t h) {
    size_t mask = m->cap - 1;
    size_t i    = h & mask;
    while (m->slots[i].key) {
        i = (i + 1) & mask;
    }
    return i;
}

/**
 * Doubles the slots, or makes the first ones.
 * @param m  the map
 * @return   nonzero, or 0 if out of memory
 */
static int grow(at_map *m) {
    size_t cap   = m->cap ? m->cap * 2 : 16;
    slot  *slots = calloc(cap, sizeof *slots);
    if (!slots) {
        return 0;
    }

    /* Every key goes where it would have gone in a map of this size. */
    slot  *old = m->slots;
    size_t n   = m->cap;
    m->slots   = slots;
    m->cap     = cap;
    for (size_t i = 0; i < n; i++) {
        if (!old[i].key) {
            continue;
        }
        m->slots[empty_slot(m, old[i].hash)] = old[i];
    }

    free(old);
    return 1;
}

/**
 * Makes a copy of a key.
 * @param a    its first string
 * @param b    its second
 * @param len  set to its length, without the last zero
 * @return     the copy, or NULL if out of memory
 */
static char *copy_key(const char *a, const char *b, size_t *len) {
    size_t la = strlen(a), lb = strlen(b);
    char  *key = malloc(la + lb + 2);
    if (!key) {
        return NULL;
    }
    memcpy(key, a, la + 1);
    memcpy(key + la + 1, b, lb + 1);
    *len = la + 1 + lb;
    return key;
}

/**
 * Lets a key lead to a value, in place of any it led to.
 * @param m      the map
 * @param a      the key's first string, which is copied
 * @param b      its second, which is copied
 * @param value  the value
 * @return       nonzero, or 0 if out of memory
 */
int at_map_put(at_map *m, const char *a, const char *b, void *value) {
    /* At most three quarters of the slots are used, so that a search ends soon. */
    if ((m->count + 1) * 4 > m->cap * 3 && !grow(m)) {
        return 0;
    }

    uint64_t h = hash_of(a, b);
    slot    *s = &m->slots[find(m, h, a, b)];
    if (s->key) {
        s->value = value;
        return 1;
    }

    size_t len = 0;
    char  *key = copy_key(a, b, &len);
    if (!key) {
        return 0;
    }
    *s = (slot){ h, key, len, value };
    m->count++;
    return 1;
}

/**
 * Removes a key. A key that is not there is no error.
 * @param m  the map
 * @param a  the key's first string
 * @param b  its second
 */
void at_map_remove(at_map *m, const char *a, const char *b) {
    if (!m->count) {
        return;
    }
    size_t mask = m->cap - 1;
    size_t i    = find(m, hash_of(a, b), a, b);
    if (!m->slots[i].key) {
        return;
    }
    free(m->slots[i].key);
    m->count--;

    /* The keys after it that were pushed past their own slot move into the
     * gap, so that a search never stops at it too early. */
    for (size_t j = (i + 1) & mask; m->slots[j].key; j = (j + 1) & mask) {
        size_t home = m->slots[j].hash & mask;
        if (((j - home) & mask) >= ((j - i) & mask)) {
            m->slots[i] = m->slots[j];
            i           = j;
        }
    }
    m->slots[i] = (slot){ 0 };
}

/**
 * Counts the keys.
 * @param m  the map
 * @return   how many
 */
size_t at_map_count(const at_map *m) {
    return m->count;
}
