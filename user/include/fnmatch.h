#ifndef _FNMATCH_H
#define _FNMATCH_H

#define FNM_NOMATCH  1

#define FNM_PATHNAME 0x01   /* '/' is matched only by '/' */
#define FNM_NOESCAPE 0x02   /* '\\' is an ordinary character */
#define FNM_PERIOD   0x04   /* a leading '.' is matched only by '.' */
#define FNM_CASEFOLD 0x10   /* ignore the case of letters */

/*
 * Whether all of string matches the file name pattern: * ? [abc] [a-z]
 * [!a] [[:alpha:]] and \c for c itself. Returns 0 or FNM_NOMATCH.
 */
int fnmatch(const char *pattern, const char *string, int flags);

#endif
