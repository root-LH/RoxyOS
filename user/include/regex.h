#ifndef _REGEX_H
#define _REGEX_H

#include <stddef.h>

/*
 * POSIX regular expressions, basic and extended (user/lib/regex.c), on
 * bytes. Also GNU's \w \W \s \S \b \B \< \> \` \' and, in basic ones,
 * \+ \? \|.
 */

typedef __PTRDIFF_TYPE__ regoff_t;

typedef struct
{
    size_t re_nsub;         /* number of ( ) groups */
    void *re_program;       /* private */
} regex_t;

typedef struct
{
    regoff_t rm_so;         /* start and end offsets, -1 if the group took no part */
    regoff_t rm_eo;
} regmatch_t;

/* regcomp flags */
#define REG_EXTENDED 1
#define REG_ICASE    2
#define REG_NEWLINE  4      /* ^ and $ also match at '\n', . and [^a] do not match it */
#define REG_NOSUB    8      /* regexec only says whether it matches */

/* regexec flags */
#define REG_NOTBOL   1      /* the string's start is not the start of a line */
#define REG_NOTEOL   2
#define REG_STARTEND 4      /* the string is string[pmatch[0].rm_so .. rm_eo), NULs allowed */

enum
{
    REG_NOERROR, REG_NOMATCH, REG_BADPAT, REG_ECOLLATE, REG_ECTYPE, REG_EESCAPE, REG_ESUBREG,
    REG_EBRACK, REG_EPAREN, REG_EBRACE, REG_BADBR, REG_ERANGE, REG_ESPACE, REG_BADRPT,
};

#define RE_DUP_MAX 1000     /* largest count in {m,n} */

/* Compiles pattern. 0, or a REG_* error (nothing to free then). */
int regcomp(regex_t *re, const char *pattern, int flags);

/*
 * Finds the leftmost match in string, the longest there. 0 and the
 * offsets of the match and its groups in pmatch[nmatch], or REG_NOMATCH.
 * Offsets count from string, with REG_STARTEND too. With REG_STARTEND and
 * REG_NOTBOL the text before rm_so counts for \< \> \b \B, and for ^ after
 * a newline.
 */
int regexec(const regex_t *re, const char *string, size_t nmatch, regmatch_t *pmatch, int flags);

/* Copies the message for a regcomp or regexec error; returns the size it needs. */
size_t regerror(int code, const regex_t *re, char *buf, size_t size);

void regfree(regex_t *re);

#endif
