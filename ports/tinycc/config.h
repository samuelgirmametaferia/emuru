/* TinyCC configured for Emuru (hand-written; upstream generates this with
 * ./configure). The compiler runs on Emuru and produces Emuru programs:
 * static ELF64 at Emuru's user address, Emuru's crt0 and libc. */
#define TCC_EMURU 1
#define TCC_VERSION "0.9.28rc-emuru"
#define TCC_TARGET_X86_64 1
#define ONE_SOURCE 1
#define CONFIG_TCC_STATIC 1           /* no dlopen */
#define CONFIG_TCC_SEMLOCK 0          /* single-threaded */
#define CONFIG_TCC_BACKTRACE 0
#define CONFIG_TCC_BCHECK 0
#define CONFIG_TCC_PREDEFS 1          /* tccdefs_.h compiled in */
#define CONFIG_TCCDIR "/system/lib/tcc"
#define CONFIG_TCC_SYSINCLUDEPATHS "/system/lib/tcc/include:/system/include"
#define CONFIG_TCC_LIBPATHS "/system/lib/tcc:/system/lib"
#define CONFIG_TCC_CRTPREFIX "/system/lib"
#define CONFIG_TCC_ELFINTERP "-"
#define TCC_LIBTCC1 "libtcc1.a"
#define GCC_MAJOR 0
#define CC_NAME CC_clang
