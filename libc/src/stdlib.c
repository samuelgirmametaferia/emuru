#include <errno.h>
#include <emuru/bootstrap.h>
#include <stdlib.h>
#include <string.h>

int errno;
static unsigned char heap[256 * 1024];
static size_t heap_used;

void *malloc(size_t size) { size = (size + 15u) & ~(size_t)15u; if (!size || size > sizeof(heap)-heap_used) { errno=ENOMEM; return 0; } void *p=heap+heap_used; heap_used+=size; return p; }
void *calloc(size_t count,size_t size) { if(size && count > (size_t)-1/size) { errno=ENOMEM; return 0; } void *p=malloc(count*size); if(p) memset(p,0,count*size); return p; }
void free(void *pointer) { (void)pointer; }
void *realloc(void *pointer,size_t size) { if(!pointer) return malloc(size); if(!size) return 0; errno=ENOSYS; return 0; }
int atoi(const char *s) { return (int)strtol(s,0,10); }
long strtol(const char *s,char **end,int base) { long value=0; int sign=1; if(*s=='-'){sign=-1;++s;} else if(*s=='+')++s; if(base==0) base=10; if(base<2||base>36){errno=EINVAL;return 0;} while(*s){int n=(*s>='0'&&*s<='9')?*s-'0':(*s>='a'&&*s<='z')?*s-'a'+10:(*s>='A'&&*s<='Z')?*s-'A'+10:base; if(n>=base)break; value=value*base+n;++s;} if(end)*end=(char *)s; return value*sign; }
void abort(void) { emuru_exit(134); }
