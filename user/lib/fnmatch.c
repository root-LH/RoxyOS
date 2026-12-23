#include <ctype.h>
#include <fnmatch.h>
#include <string.h>

static int fold(int c, int flags)
{
    return flags & FNM_CASEFOLD ? tolower(c) : c;
}

static int in_class(const char *name, size_t len, int c)
{
    static const struct { const char *name; int (*is)(int); } classes[] =
    {
        { "alnum", isalnum }, { "alpha", isalpha }, { "blank", isblank }, { "cntrl", iscntrl },
        { "digit", isdigit }, { "graph", isgraph }, { "lower", islower }, { "print", isprint },
        { "punct", ispunct }, { "space", isspace }, { "upper", isupper }, { "xdigit", isxdigit },
    };

    for (size_t i = 0; i < sizeof(classes) / sizeof(classes[0]); i++)
    {
        if (strlen(classes[i].name) == len && memcmp(classes[i].name, name, len) == 0)
            return classes[i].is(c);
    }

    return 0;
}

/*
 * Matches c with the bracket expression after the '['. Returns what follows
 * the ']' and sets *matched, or NULL if there is no ']' (then '[' is an
 * ordinary character).
 */
static const char *bracket(const char *p, int c, int flags, int *matched)
{
    int negate = *p == '!' || *p == '^';
    int found = 0;

    if (negate)
        p++;

    /* A ']' that comes first stands for itself. */
    for (int first = 1; first || *p != ']'; first = 0)
    {
        if (!*p || ((flags & FNM_PATHNAME) && *p == '/'))
            return NULL;

        if (p[0] == '[' && p[1] == ':')
        {
            const char *end = strstr(p + 2, ":]");

            if (end)
            {
                size_t len = (size_t)(end - p - 2);

                found |= in_class(p + 2, len, c) ||
                         ((flags & FNM_CASEFOLD) && (in_class(p + 2, len, tolower(c)) ||
                                                     in_class(p + 2, len, toupper(c))));
                p = end + 2;
                continue;
            }
        }

        if (*p == '\\' && !(flags & FNM_NOESCAPE) && p[1])
            p++;

        int from = (unsigned char)*p++;
        int to = from;

        if (p[0] == '-' && p[1] && p[1] != ']')
        {
            p++;

            if (*p == '\\' && !(flags & FNM_NOESCAPE) && p[1])
                p++;

            to = (unsigned char)*p++;
        }

        found |= (c >= from && c <= to) ||
                 ((flags & FNM_CASEFOLD) && ((tolower(c) >= from && tolower(c) <= to) ||
                                             (toupper(c) >= from && toupper(c) <= to)));
    }

    *matched = found != negate;
    return p + 1;
}

int fnmatch(const char *pattern, const char *string, int flags)
{
    const char *p = pattern, *s = string;
    const char *star = NULL, *star_s = NULL;    /* after the last '*', and what it was tried with */

    for (;;)
    {
        int c = (unsigned char)*s;
        int period = c == '.' && (flags & FNM_PERIOD) &&
                     (s == string || ((flags & FNM_PATHNAME) && s[-1] == '/'));
        int slash = c == '/' && (flags & FNM_PATHNAME);
        int ok = 0;

        if (*p == '*' && !period)
        {
            star = ++p;
            star_s = s;
            continue;
        }

        if (!c)
        {
            if (!*p)
                return 0;
        }
        else if (*p == '?')
        {
            ok = !period && !slash;
            p += ok;
        }
        else
        {
            const char *after = NULL;

            if (*p == '[')
                after = bracket(p + 1, c, flags, &ok);

            if (after)
            {
                ok = ok && !period && !slash;
            }
            else
            {
                const char *q = p;

                if (*q == '\\' && !(flags & FNM_NOESCAPE) && q[1])
                    q++;

                ok = *q && fold((unsigned char)*q, flags) == fold(c, flags);
                after = q + 1;
            }

            if (ok)
                p = after;
        }

        if (ok)
        {
            s++;
            continue;
        }

        /* Let the last '*' take one character more. A '*' never takes a '/' with FNM_PATHNAME. */
        if (!star || !*star_s || ((flags & FNM_PATHNAME) && *star_s == '/'))
            return FNM_NOMATCH;

        s = ++star_s;
        p = star;
    }
}
