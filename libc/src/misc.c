#include <setjmp.h>
#include <signal.h>
#include <locale.h>
#include <stdlib.h>

/* jmp_buf: rbx rbp r12 r13 r14 r15 rsp rip */
__asm__(
    ".text\n.global setjmp\nsetjmp:\n"
    "  mov %rbx, 0(%rdi)\n  mov %rbp, 8(%rdi)\n  mov %r12, 16(%rdi)\n"
    "  mov %r13, 24(%rdi)\n  mov %r14, 32(%rdi)\n  mov %r15, 40(%rdi)\n"
    "  lea 8(%rsp), %rdx\n  mov %rdx, 48(%rdi)\n  mov (%rsp), %rdx\n  mov %rdx, 56(%rdi)\n"
    "  xor %eax, %eax\n  ret\n"
    ".global longjmp\nlongjmp:\n"
    "  mov %esi, %eax\n  test %eax, %eax\n  jnz 1f\n  inc %eax\n1:\n"
    "  mov 0(%rdi), %rbx\n  mov 8(%rdi), %rbp\n  mov 16(%rdi), %r12\n"
    "  mov 24(%rdi), %r13\n  mov 32(%rdi), %r14\n  mov 40(%rdi), %r15\n"
    "  mov 48(%rdi), %rsp\n  jmp *56(%rdi)\n");

/* Emuru delivers faults to the parent as a contained exit result, not as
 * asynchronous signals; handlers are recorded so `raise` behaves per ISO C. */
static sighandler_t handlers[32];
sighandler_t signal(int number, sighandler_t handler) {
    if (number <= 0 || number >= 32) return SIG_ERR;
    sighandler_t old = handlers[number];
    handlers[number] = handler;
    return old;
}
int raise(int number) {
    if (number <= 0 || number >= 32) return -1;
    sighandler_t h = handlers[number];
    if (h == SIG_IGN) return 0;
    if (h == SIG_DFL) { if (number == SIGABRT) abort(); exit(128 + number); }
    h(number);
    return 0;
}

static struct lconv c_locale = { ".", "" };
char *setlocale(int category, const char *locale) { (void)category; (void)locale; return "C"; }
struct lconv *localeconv(void) { return &c_locale; }
