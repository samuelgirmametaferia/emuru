#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int output(const char *text,size_t length) { return write(1,text,length)<0 ? -1 : (int)length; }
int putchar(int c) { char ch=(char)c; return output(&ch,1)<0 ? -1 : (unsigned char)ch; }
int puts(const char *s) { size_t n=strlen(s); return output(s,n)<0 || putchar('\n')<0 ? -1 : (int)(n+1); }
int fputs(const char *s, void *stream) { (void)stream; size_t n=strlen(s); return output(s,n)<0 ? -1 : (int)n; }
static int number(unsigned long value,unsigned base,int negative) { char buf[32]; unsigned n=0; do { unsigned digit=(unsigned)(value%base);buf[n++]=(char)(digit<10?'0'+digit:'a'+digit-10);value/=base;}while(value); int out=0;if(negative){if(putchar('-')<0)return -1;++out;}while(n){if(putchar(buf[--n])<0)return -1;++out;}return out; }
int vprintf(const char *fmt,va_list ap) { int out=0; for(;*fmt;++fmt){if(*fmt!='%'){if(putchar(*fmt)<0)return -1;++out;continue;} ++fmt; if(*fmt=='%'){if(putchar('%')<0)return -1;++out;continue;} if(*fmt=='s'){const char *s=va_arg(ap,const char *);if(!s)s="(null)";int n=fputs(s,stdout);if(n<0)return -1;out+=n;continue;} if(*fmt=='c'){if(putchar(va_arg(ap,int))<0)return -1;++out;continue;} unsigned base=*fmt=='x'||*fmt=='p'?16:10; unsigned long v;int neg=0; if(*fmt=='d'||*fmt=='i'){long x=va_arg(ap,int);if(x<0){neg=1;v=(unsigned long)-x;}else v=(unsigned long)x;}else if(*fmt=='p')v=(unsigned long)va_arg(ap,void *);else v=va_arg(ap,unsigned);int n=number(v,base,neg);if(n<0)return -1;out+=n;} return out; }
int printf(const char *fmt,...) { va_list ap;va_start(ap,fmt);int n=vprintf(fmt,ap);va_end(ap);return n; }
