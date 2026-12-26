#ifndef _HAKIOS_LINUX_CONST_H
#define _HAKIOS_LINUX_CONST_H
#define _AC(X, Y) (X##Y)
#define _UL(x)    ((unsigned long)(x))
#define _ULL(x)   ((unsigned long long)(x))
#define _BITUL(x) (_UL(1) << (x))
#define _BITULL(x) (_ULL(1) << (x))
#endif
