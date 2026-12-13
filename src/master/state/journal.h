/* A file of records that survives crashes. What the records mean is up to
 * whoever uses it. */
#ifndef ATLAS_JOURNAL_H
#define ATLAS_JOURNAL_H

#include "master/state/record.h"

struct uv_loop_s;
typedef struct at_journal at_journal;

/* Records have a type of 2 or higher, and are numbered from 1 as they are
 * appended, starting anew when the file is opened. */
typedef struct {
    /* Called at the start for each record in the file, in order. */
    void (*load)(const at_record *r, void *ctx);
    /* Called when records are on disk: all up to and including this one. */
    void (*stored)(uint64_t number, void *ctx);
    /* Called when the file has become too large, or is to be replaced. Must call
     * at_journal_save with records that stand for everything appended until now. */
    void   (*save)(at_journal *j, void *ctx);
    void  *ctx;
    size_t max_size; /* bytes; more if what was saved is large */
} at_journal_options;

at_journal *at_journal_open(struct uv_loop_s *loop, const char *path, const at_journal_options *o);
uint64_t    at_journal_append(at_journal *j, const at_record *r);
void        at_journal_compact(at_journal *j);
uint64_t    at_journal_replace(at_journal *j);
void        at_journal_save(at_journal *j, const at_record *r);
void        at_journal_close(at_journal *j);

#endif
