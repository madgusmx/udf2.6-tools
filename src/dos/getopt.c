/*
 * getopt_long for MS-DOS: DJGPP has only POSIX getopt. Options end at the
 * first word that is not one, or at "--" (no reordering, as POSIX getopt).
 * It keeps optind, optarg and optopt of the C library; optreset = 1 (or
 * optind = 0) starts again, as in a new process.
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "getopt.h"

int optreset;

int getopt_long(int argc, char *const argv[], const char *shortopts, const struct option *longopts, int *index)
{
    static const char *next;            /* the rest of a word of short options */
    const char *prog = argv[0];
    int quiet = *shortopts == ':';

    if (optreset || optind == 0) {
        optreset = 0;
        optind = 1;
        next = NULL;
    }
    optarg = NULL;
    if (!next || !*next) {
        next = NULL;
        if (optind >= argc || argv[optind][0] != '-' || !argv[optind][1])
            return -1;
        if (!strcmp(argv[optind], "--")) {
            optind++;
            return -1;
        }
        if (argv[optind][1] == '-') {   /* --name, --name=value, --name value */
            const char *name = argv[optind] + 2, *eq = strchr(name, '=');
            size_t len = eq ? (size_t)(eq - name) : strlen(name);
            const struct option *hit = NULL;
            int n = 0;
            for (const struct option *o = longopts; o && o->name; o++) {
                if (strncmp(o->name, name, len))
                    continue;
                if (strlen(o->name) == len) {   /* exact: no doubt */
                    hit = o;
                    n = 1;
                    break;
                }
                if (!hit)
                    hit = o;
                n++;                            /* a prefix of more than one */
            }
            optind++;
            if (!hit || n > 1) {
                if (!quiet)
                    fprintf(stderr, "%s: %s option '--%.*s'\n", prog, hit ? "ambiguous" : "unrecognized", (int)len,
                            name);
                optopt = 0;
                return '?';
            }
            if (eq) {
                if (hit->has_arg == no_argument) {
                    if (!quiet)
                        fprintf(stderr, "%s: option '--%s' takes no argument\n", prog, hit->name);
                    optopt = hit->val;
                    return '?';
                }
                optarg = (char *)eq + 1;
            } else if (hit->has_arg == required_argument) {
                if (optind >= argc) {
                    if (!quiet)
                        fprintf(stderr, "%s: option '--%s' needs an argument\n", prog, hit->name);
                    optopt = hit->val;
                    return quiet ? ':' : '?';
                }
                optarg = argv[optind++];
            }
            if (index)
                *index = (int)(hit - longopts);
            if (hit->flag) {
                *hit->flag = hit->val;
                return 0;
            }
            return hit->val;
        }
        next = argv[optind] + 1;
    }
    int c = (unsigned char)*next++;
    const char *spec = c == ':' ? NULL : strchr(shortopts, c);
    if (!*next) {
        optind++;
        next = NULL;
    }
    if (!spec) {
        if (!quiet)
            fprintf(stderr, "%s: invalid option -- '%c'\n", prog, c);
        optopt = c;
        return '?';
    }
    if (spec[1] == ':') {
        if (next) {                     /* -xVALUE */
            optarg = (char *)next;
            optind++;
            next = NULL;
        } else if (spec[2] != ':') {    /* -x VALUE (an optional one only joined) */
            if (optind >= argc) {
                if (!quiet)
                    fprintf(stderr, "%s: option requires an argument -- '%c'\n", prog, c);
                optopt = c;
                return quiet ? ':' : '?';
            }
            optarg = argv[optind++];
        }
    }
    return c;
}
