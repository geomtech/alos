#ifndef _SETJMP_H
#define _SETJMP_H

#include <stdint.h>

/* buffer for rbx, rbp, r12, r13, r14, r15, rsp, rip */
typedef uint64_t jmp_buf[8];

#ifdef __cplusplus
extern "C" {
#endif

int setjmp(jmp_buf env) __attribute__((returns_twice));
void longjmp(jmp_buf env, int val) __attribute__((noreturn));

#ifdef __cplusplus
}
#endif

#define _setjmp setjmp
#define _longjmp longjmp

#endif
