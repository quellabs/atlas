/*
** Atlas: the interface to SQLite's regular-expression matcher in regexp.c,
** which is in the public domain like that file. A pattern matches anywhere in
** a text unless it is anchored with ^ and $. Matching takes time in
** proportion to the length of the pattern times that of the text, never more.
*/
#ifndef ATLAS_REGEXP_H
#define ATLAS_REGEXP_H

#define AT_REGEXP_MAX_PATTERN 256  /* characters */
#define AT_REGEXP_MAX_STATES  1000 /* of the automaton, which bounds its size */

typedef struct ReCompiled at_regexp;

const char *at_regexp_compile(at_regexp **out, const char *pattern);
int         at_regexp_match(at_regexp *re, const char *text);
void        at_regexp_free(at_regexp *re);

#endif
