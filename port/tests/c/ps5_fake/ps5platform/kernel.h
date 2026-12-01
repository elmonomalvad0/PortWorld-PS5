// Host test of the PS5 layer: the console kernel calls the layer makes (ps5_fake.c).
#pragma once
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
int32_t scePthreadGetaffinity(pthread_t thread, uint64_t *mask);
int32_t scePthreadSetaffinity(pthread_t thread, uint64_t mask);
