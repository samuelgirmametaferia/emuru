#ifndef _LOCALE_H
#define _LOCALE_H
#define LC_ALL 0
#define LC_CTYPE 1
#define LC_NUMERIC 2
#define LC_TIME 3
struct lconv { char *decimal_point; char *thousands_sep; };
char *setlocale(int category, const char *locale);
struct lconv *localeconv(void);
#endif
