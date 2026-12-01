// Host test of the PS5 layer: FreeBSD's pthread_np.h, the two calls the layer makes (ps5_fake.c).
#pragma once
#include <pthread.h>
int pthread_getthreadid_np(void);

void pthread_set_name_np(pthread_t thread, const char *name);
