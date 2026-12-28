/* What a Linux program calxc builds takes from C beside the runtime in runtime/: what the generated
 * code calls on Windows, as Linux has it, and cx_start with the arguments the program was given,
 * which only C's start-up code sees. calxc builds it into libcalx_rt.so (see crt.calx). */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void cx_start(int argc, char** argv);
static int the_argc;
static char** the_argv;
__attribute__((constructor)) static void keep_args(int argc, char** argv, char** env) {
    (void)env;
    the_argc = argc;
    the_argv = argv;
}
void cx_w_start(void) { cx_start(the_argc, the_argv); }

/* Generated code passes the string as a pointer to it, as Windows does with a struct of 16 bytes */
typedef struct { const unsigned char* ptr; size_t len; } cx_str;
typedef struct { unsigned char* ptr; size_t len, cap; } cx_String;
cx_String cx_string_interned(cx_str s);
void cx_w_string_interned(cx_String* to, const cx_str* s) { *to = cx_string_interned(*s); }

void* const cx_runtime_fns[1] = {0};
const size_t cx_runtime_count = 0;
const unsigned long long cx_runtime_abi = 0;

void* cx_w_LoadLibraryA(const char* path) { return *path ? dlopen(path, RTLD_NOW) : NULL; }
int cx_w_CloseHandle(void* h) { (void)h; return 1; }
unsigned cx_w_TlsAlloc(void) {
    pthread_key_t k;
    return pthread_key_create(&k, NULL) ? 0xFFFFFFFFu : (unsigned)k;
}
void* cx_w_TlsGetValue(unsigned k) { return pthread_getspecific((pthread_key_t)k); }
int cx_w_TlsSetValue(unsigned k, void* v) { return !pthread_setspecific((pthread_key_t)k, v); }
unsigned cx_w_GetCurrentProcessId(void) { return (unsigned)getpid(); }
unsigned cx_w_GetEnvironmentVariableA(const char* name, char* to, unsigned size) {
    const char* v = getenv(name);
    if (!v) return 0;
    size_t n = strlen(v);
    if (n >= size) return (unsigned)n + 1;
    memcpy(to, v, n + 1);
    return (unsigned)n;
}
int cx_w_SetEnvironmentVariableA(const char* name, const char* v) {
    return !(v ? setenv(name, v, 1) : unsetenv(name));
}
void cx_w_GetCurrentThreadStackLimits(size_t* low, size_t* high) {
    pthread_attr_t a;
    void* base = NULL;
    size_t size = 0;
    if (!pthread_getattr_np(pthread_self(), &a)) {
        pthread_attr_getstack(&a, &base, &size);
        pthread_attr_destroy(&a);
    }
    *low = (size_t)base;
    *high = (size_t)base + size;
}
/* The runtime handles signals itself */
void* cx_w_AddVectoredExceptionHandler(unsigned first, void* f) { (void)first; (void)f; return (void*)1; }
int cx_w_UnhandledExceptionFilter(void* info) { (void)info; return 0; }

/* setjmp for generated code, which keeps xmm6 to xmm15, RSI and RDI across a call. Its call sites
 * save them in the 176 bytes above the return address and load them from there once the call is
 * back, so those bytes are kept here and put back too. The buffer is 256 bytes, as on Windows. */
__asm__(
    ".text\n.globl cx_w__setjmp\n.type cx_w__setjmp,@function\ncx_w__setjmp:\n"
    "mov %rbx,(%rdi)\nmov %rbp,8(%rdi)\nmov %r12,16(%rdi)\nmov %r13,24(%rdi)\nmov %r14,32(%rdi)\nmov %r15,40(%rdi)\n"
    "lea 8(%rsp),%rdx\nmov %rdx,48(%rdi)\nmov (%rsp),%rcx\nmov %rcx,56(%rdi)\n"
    "xor %eax,%eax\n"
    "1: mov (%rdx,%rax),%rcx\nmov %rcx,64(%rdi,%rax)\nadd $8,%eax\ncmp $176,%eax\njb 1b\n"
    "xor %eax,%eax\nret\n.size cx_w__setjmp,.-cx_w__setjmp\n"
    ".globl cx_w_longjmp\n.type cx_w_longjmp,@function\ncx_w_longjmp:\n"
    "mov %esi,%eax\ntest %eax,%eax\njnz 1f\ninc %eax\n"
    "1: mov (%rdi),%rbx\nmov 8(%rdi),%rbp\nmov 16(%rdi),%r12\nmov 24(%rdi),%r13\nmov 32(%rdi),%r14\nmov 40(%rdi),%r15\n"
    "mov 48(%rdi),%rsp\nxor %edx,%edx\n"
    "2: mov 64(%rdi,%rdx),%rcx\nmov %rcx,(%rsp,%rdx)\nadd $8,%edx\ncmp $176,%edx\njb 2b\n"
    "jmp *56(%rdi)\n.size cx_w_longjmp,.-cx_w_longjmp\n");
