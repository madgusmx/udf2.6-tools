/* sys/ioctl.h - Windows: no ioctl; the callers have Windows paths too */
#pragma once
#include <errno.h>
static inline int ioctl(int fd, unsigned long req, ...) { (void)fd; (void)req; errno = ENOTTY; return -1; }
