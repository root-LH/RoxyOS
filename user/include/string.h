#ifndef _STRING_H
#define _STRING_H

#include <stddef.h>

void *memcpy(void *dest, const void *src, size_t n);
void *memmove(void *dest, const void *src, size_t n);
void *memset(void *dest, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
void *memchr(const void *s, int c, size_t n);

size_t strlen(const char *s);
size_t strnlen(const char *s, size_t max);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t n);
int strcoll(const char *a, const char *b);      /* = strcmp (no locales) */
char *strcpy(char *dest, const char *src);
char *strncpy(char *dest, const char *src, size_t n);
char *strcat(char *dest, const char *src);
char *strncat(char *dest, const char *src, size_t n);
char *strchr(const char *s, int c);
char *strrchr(const char *s, int c);
char *strstr(const char *haystack, const char *needle);

/* Length of the leading run of s made of (spn) / not made of (cspn) chars in set. */
size_t strspn(const char *s, const char *set);
size_t strcspn(const char *s, const char *set);
char *strpbrk(const char *s, const char *set);

/* Splits s at characters in delim (NULL continues the previous string). */
char *strtok(char *s, const char *delim);
char *strtok_r(char *s, const char *delim, char **save);

/* malloc'ed copies */
char *strdup(const char *s);
char *strndup(const char *s, size_t n);

/* ASCII case-insensitive comparison (POSIX <strings.h>) */
int strcasecmp(const char *a, const char *b);
int strncasecmp(const char *a, const char *b, size_t n);

/* Message for an errno code ("No such file or directory"). */
char *strerror(int code);

#endif
