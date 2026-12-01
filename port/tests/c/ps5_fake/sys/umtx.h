// Host test of the PS5 layer: FreeBSD's _umtx_op, the two operations ps5_sync.c uses (ps5_fake.c: Linux futex).
#pragma once
#define UMTX_OP_WAIT_UINT_PRIVATE 15
#define UMTX_OP_WAKE_PRIVATE 16
int _umtx_op(void *obj, int op, unsigned long val, void *uaddr, void *uaddr2);
