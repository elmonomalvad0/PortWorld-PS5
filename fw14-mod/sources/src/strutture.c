#include <dirent.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/socket.h>
_Static_assert(offsetof(struct dirent, d_name) == 8, "dirent");
_Static_assert(offsetof(struct stat, st_mode) == 8, "stat mode");
_Static_assert(offsetof(struct stat, st_size) == 72, "stat size");
_Static_assert(sizeof(struct stat) == 120, "stat");
