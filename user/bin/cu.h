/* Shared helpers for Emuru's command-line tools in /system/bin.
 *
 * Every tool is a separate ring-3 ELF that the shell spawns with its
 * environment (PWD, PATH, COLUMNS ...) and a stdin pipe. Paths given on the
 * command line are resolved against $PWD here, so tools behave like their
 * POSIX counterparts even though ObjectFS itself only knows absolute paths. */
#ifndef EMURU_CU_H
#define EMURU_CU_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <emuru/object.h>

#define CU_PATH 256

/* ---- options (POSIX getopt, plus --long names mapped by the caller) ---- */
extern char *cu_optarg;
extern int cu_optind, cu_optopt;
int cu_getopt(int argc, char **argv, const char *spec);
/* Returns 1 and prints usage when argv contains --help. */
int cu_help(int argc, char **argv, const char *usage);

/* ---- paths ---------------------------------------------------------------- */
/* Absolute, normalised ('.', '..', '//' removed). Returns 0 on success. */
int cu_resolve(const char *path, char *out, size_t size);
const char *cu_basename(const char *path);
void cu_join(char *out, size_t size, const char *dir, const char *name);
const char *cu_cwd(void);

/* ---- filesystem ------------------------------------------------------------- */
typedef struct { char name[128]; int dir; uint64_t size; } cu_entry;
/* 1 directory, 2 file, 0 missing. Size filled when non-null. */
int cu_stat(const char *abs, uint64_t *size);
/* Sorted directory listing; caller frees. Returns count or -1. */
int cu_list(const char *abs, cu_entry **out);
int cu_mkdir(const char *abs);
int cu_remove(const char *abs);
/* Last namespace error from cu_mkdir/cu_remove, and a sentence for it. */
extern long cu_last_error;
const char *cu_reason(void);
/* Whole file into a NUL-terminated heap buffer. */
char *cu_read_file(const char *abs, size_t *length);
int cu_write_file(const char *abs, const void *data, size_t length, int append);
/* Opens a path for reading; "-" or NULL is stdin. */
FILE *cu_open_input(const char *path, const char *tool);

/* ---- output --------------------------------------------------------------- */
int cu_tty(void);            /* stdout reaches a terminal (colours allowed) */
int cu_columns(void);
int cu_lines(void);
void cu_human(uint64_t bytes, char *out, size_t size);
void cu_error(const char *tool, const char *format, ...) __attribute__((format(printf, 2, 3)));
long cu_read_line(char **line, size_t *capacity, FILE *stream);

#define CU_RESET "\033[0m"
#define CU_BOLD "\033[1m"
#define CU_DIM "\033[2m"
#define CU_RED "\033[31m"
#define CU_GREEN "\033[32m"
#define CU_YELLOW "\033[33m"
#define CU_BLUE "\033[34m"
#define CU_MAGENTA "\033[35m"
#define CU_CYAN "\033[36m"

/* ---- regular expressions ---------------------------------------------------
 * POSIX ERE subset with backtracking: . [] [^] ^ $ * + ? {m,n} | ( ) \b
 * \d \w \s \D \W \S and class names [[:alpha:]] etc. Captures \1..\9. */
#define CU_RE_GROUPS 10
typedef struct cu_regex cu_regex;
cu_regex *cu_regcomp(const char *pattern, int icase, const char **error);
void cu_regfree(cu_regex *re);
/* Searches text[start..]; fills match offsets (start,end pairs, -1 unused). */
int cu_regexec(cu_regex *re, const char *text, size_t start, int match[CU_RE_GROUPS * 2]);
/* Translates a basic RE (grep/sed default) to the extended syntax above. */
char *cu_bre_to_ere(const char *pattern);

/* ---- running commands (env, time, xargs) -------------------------------------- */
/* Finds `name` like the shell does: a path if it contains '/', else $PATH. */
int cu_which(const char *name, char *out, size_t size);
/* Runs a command with the authority this process holds (files, launcher, ark;
 * GPU/input only for /system/apps programs), copies its output to stdout and
 * returns its exit status (127 not found, 126 cannot start). `args` is the
 * already-quoted argument string. */
int cu_run(const char *name, const char *args);
/* Appends `word` to `out` as one shell-quoted argument. */
void cu_quote_append(char *out, size_t size, const char *word);

/* ---- small text utilities --------------------------------------------------- */
int cu_glob_match(const char *pattern, const char *text);
uint64_t cu_parse_size(const char *text, int *ok);
#endif
