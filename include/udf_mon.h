/*
 * udf_mon.h - what udf26fs tells udf26top while it runs.
 *
 * Copyright (C) 2026 madgusmx
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * A running udf26fs listens on the abstract Unix socket "@udf26fs.<pid>"
 * (nothing in the filesystem), on Windows on the named pipe
 * "\\.\pipe\udf26fs.<pid>". Root (an administrator), the process's own user and the owner
 * of the mount may connect; each request is one line, each answer ends
 * with a line "end":
 *   stats        "key value" lines: the medium, the cache, the counters
 *   log SEQ      the messages after number SEQ: "seq ms text"
 */
#ifndef UDF_MON_H
#define UDF_MON_H

#include <stdatomic.h>
#include <stdint.h>
#include <sys/types.h>

#include "udf_fs.h"

#define UDF_MON_PREFIX "udf26fs."

/* the drive's INQUIRY strings, where udf26top cannot find them by itself
 * (Windows: the drive's letter is the mount's by then); "" = not told */
extern char udf_mon_drive[96];

enum udf_mon_op {
    MON_LOOKUP, MON_GETATTR, MON_SETATTR, MON_READLINK, MON_MKNOD, MON_MKDIR, MON_SYMLINK, MON_LINK,
    MON_UNLINK, MON_RMDIR, MON_RENAME, MON_OPEN, MON_CREATE, MON_READ, MON_WRITE, MON_FLUSH,
    MON_RELEASE, MON_FSYNC, MON_OPENDIR, MON_READDIR, MON_RELEASEDIR, MON_STATFS, MON_FORGET,
    MON_NOPS
};

extern atomic_uint_fast64_t udf_mon_ops[MON_NOPS];
extern atomic_uint_fast64_t udf_mon_op_errors;      /* operations answered with an error */
extern atomic_uint_fast64_t udf_mon_app_read, udf_mon_app_written;   /* bytes, as applications asked */

static inline void udf_mon_op(enum udf_mon_op op) { atomic_fetch_add_explicit(&udf_mon_ops[op], 1, memory_order_relaxed); }

/*
 * Starts listening and keeping the messages: everything written to stderr
 * from now on is kept (the last few hundred lines) and still goes where
 * stderr went. owner: the mount's owner, who may connect too.
 */
int udf_mon_start(udf_fs_t *fs, const char *device, const char *mountpoint, uid_t owner);

/* Before the program ends: stderr is itself again, with every message passed on. */
void udf_mon_stop(void);

#endif /* UDF_MON_H */
