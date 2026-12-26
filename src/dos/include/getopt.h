/* getopt.h for MS-DOS (DJGPP has POSIX getopt only): getopt_long, src/dos/getopt.c */
#ifndef UDF_DOS_GETOPT_H
#define UDF_DOS_GETOPT_H

#include <unistd.h>

struct option {
    const char *name;
    int has_arg;
    int *flag;
    int val;
};

#define no_argument       0
#define required_argument 1
#define optional_argument 2

extern int optreset;

int getopt_long(int argc, char *const argv[], const char *shortopts, const struct option *longopts, int *index);

#endif
