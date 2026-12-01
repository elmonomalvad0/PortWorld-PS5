// Host test of the PS5 layer (t_ps5_layer.c): Linux x86-64's machine context in place of the console's (ps5_int.h).
#pragma once
#define _GNU_SOURCE
#include <ucontext.h>
#define PS5_UC_PC(u) ((u)->uc_mcontext.gregs[REG_RIP])
#define PS5_UC_SP(u) ((u)->uc_mcontext.gregs[REG_RSP])
#define PS5_UC_ERR(u) ((u)->uc_mcontext.gregs[REG_ERR])
