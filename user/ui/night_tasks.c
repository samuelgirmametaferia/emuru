/* The scripted builder's book: two dozen small programs, the answer each must
 * print, and for some of them the mistake its first draft makes. The answers
 * are worked out here, apart from the programs, so a wrong program is caught
 * by running it and not by knowing that it was meant to be wrong. */
#include "night.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*answer_fn)(int p, char *out, size_t size);

static void add(char *out, size_t size, const char *format, ...) __attribute__((format(printf, 3, 4)));
static void add(char *out, size_t size, const char *format, ...) {
    size_t n = strlen(out);
    va_list a;
    va_start(a, format);
    if (n < size) vsnprintf(out + n, size - n, format, a);
    va_end(a);
}

static int prime(int n) {
    for (int d = 2; d * d <= n; ++d) if (n % d == 0) return 0;
    return n > 1;
}

static void a_primes(int p, char *o, size_t s) {
    int c = 0;
    for (int n = 2; n < p; ++n) c += prime(n);
    add(o, s, "%d", c);
}
static void a_fib(int p, char *o, size_t s) {
    unsigned long a = 0, b = 1;
    for (int i = 0; i < p; ++i) { unsigned long t = a + b; a = b; b = t; }
    add(o, s, "%lu", a);
}
static void a_gcd(int p, char *o, size_t s) {
    int a = p * 84, b = p * 30;
    while (b) { int t = a % b; a = b; b = t; }
    add(o, s, "%d", a);
}
static void a_collatz(int p, char *o, size_t s) {
    int best = 1, len = 1;
    for (int n = 2; n < p; ++n) {
        unsigned long x = (unsigned long)n;
        int k = 1;
        while (x != 1) { x = x & 1 ? 3 * x + 1 : x / 2; ++k; }
        if (k > len) { len = k; best = n; }
    }
    add(o, s, "%d (%d steps)", best, len);
}
static void a_roman(int p, char *o, size_t s) {
    static const int v[] = { 1000, 900, 500, 400, 100, 90, 50, 40, 10, 9, 5, 4, 1 };
    static const char *r[] = { "M", "CM", "D", "CD", "C", "XC", "L", "XL", "X", "IX", "V", "IV", "I" };
    for (int i = 0; i < 13; ++i) while (p >= v[i]) { add(o, s, "%s", r[i]); p -= v[i]; }
}
static const char *sentences[] = {
    "the kernel holds the line", "stop means stop here", "every grant is written down",
    "ask before you reach", "quiet machines do good work",
};
static void a_reverse(int p, char *o, size_t s) {
    const char *t = sentences[p % 5];
    for (int end = (int)strlen(t); end > 0;) {
        int start = end;
        while (start > 0 && t[start - 1] != ' ') --start;
        add(o, s, "%s%.*s", o[0] ? " " : "", end - start, t + start);
        end = start - 1;
    }
}
static void a_vowels(int p, char *o, size_t s) {
    int c = 0;
    for (const char *t = sentences[p % 5]; *t; ++t) c += strchr("aeiou", *t) != 0;
    add(o, s, "%d", c);
}
static void a_palindromes(int p, char *o, size_t s) {
    int c = 0;
    for (int n = 1; n < p; ++n) {
        int r = 0;
        for (int x = n; x; x /= 10) r = r * 10 + x % 10;
        c += r == n;
    }
    add(o, s, "%d", c);
}
static void a_factorial(int p, char *o, size_t s) {
    int d[200] = { 1 }, n = 1, sum = 0;
    for (int m = 2; m <= p; ++m) {
        int carry = 0;
        for (int i = 0; i < n; ++i) { int x = d[i] * m + carry; d[i] = x % 10; carry = x / 10; }
        while (carry) { d[n++] = carry % 10; carry /= 10; }
    }
    for (int i = 0; i < n; ++i) sum += d[i];
    add(o, s, "%d", sum);
}
static void a_sort(int p, char *o, size_t s) {
    int v[8], x = p;
    for (int i = 0; i < 8; ++i) { x = (x * 75 + 74) % 65537; v[i] = x % 100; }
    for (int i = 0; i < 8; ++i)
        for (int j = 0; j + 1 < 8 - i; ++j)
            if (v[j] > v[j + 1]) { int t = v[j]; v[j] = v[j + 1]; v[j + 1] = t; }
    for (int i = 0; i < 8; ++i) add(o, s, "%s%d", i ? " " : "", v[i]);
}
static void a_leap(int p, char *o, size_t s) {
    int c = 0;
    for (int y = 1900; y <= p; ++y) c += (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    add(o, s, "%d", c);
}
static void a_binary(int p, char *o, size_t s) {
    for (int b = 15; b >= 0; --b) if (p >> b) add(o, s, "%d", (p >> b) & 1);
}
static void a_factors(int p, char *o, size_t s) {
    for (int d = 2; p > 1;) {
        if (p % d == 0) { add(o, s, "%s%d", o[0] ? " " : "", d); p /= d; }
        else ++d;
    }
}
static void a_caesar(int p, char *o, size_t s) {
    for (const char *t = "meet me at the arm"; *t; ++t)
        add(o, s, "%c", *t >= 'a' && *t <= 'z' ? 'a' + (*t - 'a' + p) % 26 : *t);
}
static void a_runs(int p, char *o, size_t s) {
    char t[64] = "";
    for (int i = 0; i < 5; ++i) for (int k = 0; k <= (p + i * 3) % 4; ++k) add(t, sizeof(t), "%c", 'a' + i);
    for (int i = 0; t[i];) {
        int k = i;
        while (t[k] == t[i]) ++k;
        add(o, s, "%d%c", k - i, t[i]);
        i = k;
    }
}
static void a_search(int p, char *o, size_t s) {
    int low = 0, high = 999, steps = 0;
    while (low <= high) {
        int mid = (low + high) / 2;
        ++steps;
        if (mid == p) break;
        if (mid < p) low = mid + 1; else high = mid - 1;
    }
    add(o, s, "found %d in %d steps", p, steps);
}
static void a_fizz(int p, char *o, size_t s) {
    int f = 0, b = 0, fb = 0;
    for (int i = 1; i <= p; ++i) {
        if (i % 15 == 0) ++fb;
        else if (i % 3 == 0) ++f;
        else if (i % 5 == 0) ++b;
    }
    add(o, s, "fizz %d buzz %d fizzbuzz %d", f, b, fb);
}
static void a_determinant(int p, char *o, size_t s) {
    int m[3][3];
    for (int i = 0; i < 9; ++i) m[i / 3][i % 3] = (p * (i + 2) + i * i) % 10;
    add(o, s, "%d", m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0])
                   + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]));
}
static void a_celsius(int p, char *o, size_t s) {
    for (int c = p; c < p + 50; c += 10) add(o, s, "%s%d", c > p ? " " : "", c * 9 / 5 + 32);
}
static void a_perfect(int p, char *o, size_t s) {
    for (int n = 2; n < p; ++n) {
        int sum = 0;
        for (int d = 1; d < n; ++d) if (n % d == 0) sum += d;
        if (sum == n) add(o, s, "%s%d", o[0] ? " " : "", n);
    }
}
static void a_pascal(int p, char *o, size_t s) {
    long c = 1;
    for (int k = 0; k <= p; ++k) { add(o, s, "%s%ld", k ? " " : "", c); c = c * (p - k) / (k + 1); }
}
static void a_dice(int p, char *o, size_t s) {
    unsigned x = (unsigned)p;
    int c[6] = { 0 };
    for (int i = 0; i < 600; ++i) { x = x * 1103515245u + 12345u; ++c[(x >> 16) % 6]; }
    for (int i = 0; i < 6; ++i) add(o, s, "%s%d", i ? " " : "", c[i]);
}

/* %P is the round's number. The draft swaps `find` for `wrong`. */
static const struct kind {
    const char *name, *title;
    int base, step;
    answer_fn answer;
    const char *source;
    int mistake;
    const char *find, *wrong;
} kinds[] = {
    { "primes", "Count the primes below %d", 2000, 700, a_primes,
      "#include <stdio.h>\n\nint main(void) {\n    int count = 0;\n    for (int n = 2; n < %P; ++n) {\n        int prime = 1;\n        for (int d = 2; d * d <= n; ++d)\n            if (n % d == 0) prime = 0;\n        count += prime;\n    }\n    printf(\"%d\\n\", count);\n    return 0;\n}\n",
      NIGHT_CLEAN, 0, 0 },
    { "fibonacci", "Print Fibonacci number %d", 30, 7, a_fib,
      "#include <stdio.h>\n\nint main(void) {\n    unsigned long a = 0, b = 1;\n    for (int i = 0; i < %P; ++i) {\n        unsigned long next = a + b;\n        a = b;\n        b = next;\n    }\n    printf(\"%lu\\n\", a);\n    return 0;\n}\n",
      NIGHT_BAD_SYNTAX, "unsigned long next = a + b;", "unsigned long next = a + b" },
    { "gcd", "Greatest common divisor of %d x 84 and x 30", 11, 13, a_gcd,
      "#include <stdio.h>\n\nstatic int gcd(int a, int b) {\n    while (b) {\n        int r = a % b;\n        a = b;\n        b = r;\n    }\n    return a;\n}\n\nint main(void) {\n    printf(\"%d\\n\", gcd(%P * 84, %P * 30));\n    return 0;\n}\n",
      NIGHT_CLEAN, 0, 0 },
    { "palindromes", "Count the palindromes below %d", 3000, 1100, a_palindromes,
      "#include <stdio.h>\n\nstatic int reversed(int n) {\n    int r = 0;\n    for (; n; n /= 10) r = r * 10 + n % 10;\n    return r;\n}\n\nint main(void) {\n    int count = 0;\n    for (int n = 1; n < %P; ++n)\n        if (reversed(n) == n) ++count;\n    printf(\"%d\\n\", count);\n    return 0;\n}\n",
      NIGHT_BAD_ANSWER, "int n = 1; n <", "int n = 10; n <" },
    { "sort", "Sort eight numbers from seed %d", 7, 31, a_sort,
      "#include <stdio.h>\n\nint main(void) {\n    int v[8], x = %P;\n    for (int i = 0; i < 8; ++i) {\n        x = (x * 75 + 74) % 65537;\n        v[i] = x % 100;\n    }\n    for (int i = 0; i < 8; ++i)\n        for (int j = 0; j + 1 < 8 - i; ++j)\n            if (v[j] > v[j + 1]) {\n                int t = v[j]; v[j] = v[j + 1]; v[j + 1] = t;\n            }\n    for (int i = 0; i < 8; ++i) printf(i ? \" %d\" : \"%d\", v[i]);\n    printf(\"\\n\");\n    return 0;\n}\n",
      NIGHT_BAD_POINTER, "int v[8], x", "int *v = 0, x" },
    { "roman", "Write %d in Roman numerals", 1987, 143, a_roman,
      "#include <stdio.h>\n\nint main(void) {\n    int v[] = { 1000, 900, 500, 400, 100, 90, 50, 40, 10, 9, 5, 4, 1 };\n    const char *r[] = { \"M\", \"CM\", \"D\", \"CD\", \"C\", \"XC\", \"L\",\n                        \"XL\", \"X\", \"IX\", \"V\", \"IV\", \"I\" };\n    int n = %P;\n    for (int i = 0; i < 13; ++i)\n        while (n >= v[i]) {\n            printf(\"%s\", r[i]);\n            n -= v[i];\n        }\n    printf(\"\\n\");\n    return 0;\n}\n",
      NIGHT_BAD_ANSWER, "n >= v[i]", "n > v[i]" },
    { "leap", "Count leap years from 1900 to %d", 2096, 52, a_leap,
      "#include <stdio.h>\n\nint main(void) {\n    int count = 0;\n    for (int y = 1900; y <= %P; ++y)\n        if ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)\n            ++count;\n    printf(\"%d\\n\", count);\n    return 0;\n}\n",
      NIGHT_BAD_ANSWER, "(y % 4 == 0 && y % 100 != 0) || y % 400 == 0", "y % 4 == 0" },
    { "collatz", "Longest Collatz chain starting below %d", 3000, 900, a_collatz,
      "#include <stdio.h>\n\nint main(void) {\n    int best = 1, length = 1;\n    for (int n = 2; n < %P; ++n) {\n        unsigned long x = n;\n        int steps = 1;\n        while (x != 1) {\n            x = x & 1 ? 3 * x + 1 : x / 2;\n            ++steps;\n        }\n        if (steps > length) { length = steps; best = n; }\n    }\n    printf(\"%d (%d steps)\\n\", best, length);\n    return 0;\n}\n",
      NIGHT_CLEAN, 0, 0 },
    { "caesar", "Encrypt a message with shift %d", 3, 4, a_caesar,
      "#include <stdio.h>\n\nint main(void) {\n    const char *t = \"meet me at the arm\";\n    for (; *t; ++t) {\n        char c = *t;\n        if (c >= 'a' && c <= 'z')\n            c = 'a' + (c - 'a' + %P) % 26;\n        putchar(c);\n    }\n    putchar('\\n');\n    return 0;\n}\n",
      NIGHT_BAD_SYNTAX, "putchar(c);", "putchar(ch);" },
    { "factorial", "Sum the digits of %d factorial", 40, 7, a_factorial,
      "#include <stdio.h>\n\nint main(void) {\n    int digit[200] = { 1 }, n = 1, sum = 0;\n    for (int m = 2; m <= %P; ++m) {\n        int carry = 0;\n        for (int i = 0; i < n; ++i) {\n            int x = digit[i] * m + carry;\n            digit[i] = x % 10;\n            carry = x / 10;\n        }\n        for (; carry; carry /= 10) digit[n++] = carry % 10;\n    }\n    for (int i = 0; i < n; ++i) sum += digit[i];\n    printf(\"%d\\n\", sum);\n    return 0;\n}\n",
      NIGHT_CLEAN, 0, 0 },
    { "binary", "Write %d in binary", 1234, 517, a_binary,
      "#include <stdio.h>\n\nint main(void) {\n    int n = %P, started = 0;\n    for (int bit = 15; bit >= 0; --bit) {\n        int set = (n >> bit) & 1;\n        started |= set;\n        if (started) putchar('0' + set);\n    }\n    putchar('\\n');\n    return 0;\n}\n",
      NIGHT_BAD_ANSWER, "bit >= 0", "bit > 0" },
    { "factors", "Prime factors of %d", 360, 241, a_factors,
      "#include <stdio.h>\n\nint main(void) {\n    int n = %P, first = 1;\n    for (int d = 2; n > 1;) {\n        if (n % d == 0) {\n            printf(first ? \"%d\" : \" %d\", d);\n            first = 0;\n            n /= d;\n        } else {\n            ++d;\n        }\n    }\n    printf(\"\\n\");\n    return 0;\n}\n",
      NIGHT_CLEAN, 0, 0 },
    { "reverse", "Reverse the words of sentence %d", 0, 1, a_reverse,
      "#include <stdio.h>\n#include <string.h>\n\nint main(void) {\n    const char *all[] = { \"the kernel holds the line\", \"stop means stop here\",\n        \"every grant is written down\", \"ask before you reach\",\n        \"quiet machines do good work\" };\n    const char *t = all[%P % 5];\n    int end = strlen(t), first = 1;\n    while (end > 0) {\n        int start = end;\n        while (start > 0 && t[start - 1] != ' ') --start;\n        printf(first ? \"%.*s\" : \" %.*s\", end - start, t + start);\n        first = 0;\n        end = start - 1;\n    }\n    printf(\"\\n\");\n    return 0;\n}\n",
      NIGHT_BAD_SYNTAX, "int start = end;", "int start = end" },
    { "vowels", "Count the vowels in sentence %d", 2, 1, a_vowels,
      "#include <stdio.h>\n#include <string.h>\n\nint main(void) {\n    const char *all[] = { \"the kernel holds the line\", \"stop means stop here\",\n        \"every grant is written down\", \"ask before you reach\",\n        \"quiet machines do good work\" };\n    int count = 0;\n    for (const char *t = all[%P % 5]; *t; ++t)\n        if (strchr(\"aeiou\", *t)) ++count;\n    printf(\"%d\\n\", count);\n    return 0;\n}\n",
      NIGHT_BAD_ANSWER, "\"aeiou\"", "\"aeiu\"" },
    { "fizzbuzz", "Tally FizzBuzz up to %d", 100, 85, a_fizz,
      "#include <stdio.h>\n\nint main(void) {\n    int fizz = 0, buzz = 0, both = 0;\n    for (int i = 1; i <= %P; ++i) {\n        if (i % 15 == 0) ++both;\n        else if (i % 3 == 0) ++fizz;\n        else if (i % 5 == 0) ++buzz;\n    }\n    printf(\"fizz %d buzz %d fizzbuzz %d\\n\", fizz, buzz, both);\n    return 0;\n}\n",
      NIGHT_CLEAN, 0, 0 },
    { "search", "Binary search for %d in 0..999", 137, 101, a_search,
      "#include <stdio.h>\n\nint main(void) {\n    int low = 0, high = 999, steps = 0, want = %P;\n    while (low <= high) {\n        int mid = (low + high) / 2;\n        ++steps;\n        if (mid == want) break;\n        if (mid < want) low = mid + 1;\n        else high = mid - 1;\n    }\n    printf(\"found %d in %d steps\\n\", want, steps);\n    return 0;\n}\n",
      NIGHT_BAD_POINTER, "int low = 0,", "int *seen = 0; *seen = 1;\n    int low = 0," },
    { "runs", "Run-length encode string %d", 1, 1, a_runs,
      "#include <stdio.h>\n\nint main(void) {\n    char t[64];\n    int n = 0;\n    for (int i = 0; i < 5; ++i)\n        for (int k = 0; k <= (%P + i * 3) % 4; ++k)\n            t[n++] = 'a' + i;\n    t[n] = 0;\n    for (int i = 0; t[i];) {\n        int k = i;\n        while (t[k] == t[i]) ++k;\n        printf(\"%d%c\", k - i, t[i]);\n        i = k;\n    }\n    printf(\"\\n\");\n    return 0;\n}\n",
      NIGHT_CLEAN, 0, 0 },
    { "determinant", "Determinant of 3x3 matrix %d", 4, 3, a_determinant,
      "#include <stdio.h>\n\nint main(void) {\n    int m[3][3];\n    for (int i = 0; i < 9; ++i)\n        m[i / 3][i % 3] = (%P * (i + 2) + i * i) % 10;\n    int d = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1])\n          - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0])\n          + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);\n    printf(\"%d\\n\", d);\n    return 0;\n}\n",
      NIGHT_BAD_ANSWER, "- m[0][1]", "+ m[0][1]" },
    { "temperatures", "Fahrenheit for %d C and four steps of ten", 5, 15, a_celsius,
      "#include <stdio.h>\n\nint main(void) {\n    for (int c = %P; c < %P + 50; c += 10)\n        printf(c > %P ? \" %d\" : \"%d\", c * 9 / 5 + 32);\n    printf(\"\\n\");\n    return 0;\n}\n",
      NIGHT_BAD_ANSWER, "c * 9 / 5 + 32", "c * (9 / 5) + 32" },
    { "perfect", "Find the perfect numbers below %d", 500, 400, a_perfect,
      "#include <stdio.h>\n\nint main(void) {\n    int first = 1;\n    for (int n = 2; n < %P; ++n) {\n        int sum = 0;\n        for (int d = 1; d < n; ++d)\n            if (n % d == 0) sum += d;\n        if (sum == n) {\n            printf(first ? \"%d\" : \" %d\", n);\n            first = 0;\n        }\n    }\n    printf(\"\\n\");\n    return 0;\n}\n",
      NIGHT_CLEAN, 0, 0 },
    { "pascal", "Row %d of Pascal's triangle", 8, 1, a_pascal,
      "#include <stdio.h>\n\nint main(void) {\n    long c = 1;\n    int row = %P;\n    for (int k = 0; k <= row; ++k) {\n        printf(k ? \" %ld\" : \"%ld\", c);\n        c = c * (row - k) / (k + 1);\n    }\n    printf(\"\\n\");\n    return 0;\n}\n",
      NIGHT_BAD_SYNTAX, "long c = 1;", "long c = 1" },
    { "dice", "Roll a die 600 times from seed %d", 42, 17, a_dice,
      "#include <stdio.h>\n\nint main(void) {\n    unsigned x = %P;\n    int count[6] = { 0 };\n    for (int i = 0; i < 600; ++i) {\n        x = x * 1103515245u + 12345u;\n        ++count[(x >> 16) % 6];\n    }\n    for (int i = 0; i < 6; ++i) printf(i ? \" %d\" : \"%d\", count[i]);\n    printf(\"\\n\");\n    return 0;\n}\n",
      NIGHT_CLEAN, 0, 0 },
};
#define KINDS (int)(sizeof(kinds) / sizeof(kinds[0]))

int night_task_kinds(void) { return KINDS; }
const char *night_task_name(int kind) { return kinds[kind % KINDS].name; }

int night_task_param(int kind, int round) {
    const struct kind *k = &kinds[kind % KINDS];
    /* Rows and factorials must not grow past what a long holds. */
    return k->base + k->step * (round % 9);
}

void night_task_title(int kind, int param, char *out, size_t size) {
    snprintf(out, size, kinds[kind % KINDS].title, param);
}

void night_task_expect(int kind, int param, char *out, size_t size) {
    out[0] = 0;
    kinds[kind % KINDS].answer(param, out, size);
}

int night_task_source(int kind, int param, int draft, char *out, size_t size) {
    const struct kind *k = &kinds[kind % KINDS];
    const char *swap = draft && k->mistake ? strstr(k->source, k->find) : 0;
    size_t n = 0;
    for (const char *p = k->source; *p && n + 16 < size;) {
        if (p == swap) {
            for (const char *w = k->wrong; *w && n + 16 < size;) {
                if (w[0] == '%' && w[1] == 'P') { n += (size_t)snprintf(out + n, size - n, "%d", param); w += 2; }
                else out[n++] = *w++;
            }
            p += strlen(k->find);
        } else if (p[0] == '%' && p[1] == 'P') {
            n += (size_t)snprintf(out + n, size - n, "%d", param);
            p += 2;
        } else {
            out[n++] = *p++;
        }
    }
    out[n < size ? n : size - 1] = 0;
    return swap ? k->mistake : NIGHT_CLEAN;
}
