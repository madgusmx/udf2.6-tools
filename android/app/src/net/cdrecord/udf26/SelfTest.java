package net.cdrecord.udf26;

import android.util.Log;

import java.util.zip.CRC32;

/**
 * Tests run from adb (am start ... --ez write true, --ez tree true, --es image NAME --ez links true):
 * the results go to logcat, tag udf26, as lines "PASS ..." or "FAIL ...".
 */
final class SelfTest {
    private static final String TAG = "udf26";
    private static int failures;

    private SelfTest() {
    }

    private static void check(boolean ok, String what) {
        if (!ok)
            failures++;
        Log.i(TAG, (ok ? "PASS  " : "FAIL  ") + what);
    }

    /** CRC32 and size of file INO: { crc, size }, or null. */
    private static long[] crc(Volumes.Volume v, long ino) {
        CRC32 c = new CRC32();
        byte[] b = new byte[1 << 20];
        long off = 0;
        synchronized (v) {
            if (Udf.open(v.fs, ino) < 0)
                return null;
            try {
                int n;
                long inRead = 0, calls = 0, t;
                while (true) {
                    t = System.nanoTime();
                    n = Udf.read(v.fs, ino, b, off, b.length);
                    inRead += System.nanoTime() - t;
                    calls++;
                    if (n <= 0)
                        break;
                    c.update(b, 0, n);
                    off += n;
                }
                Log.i(TAG, String.format("read: %d calls, %.2f s in Udf.read", calls, inRead / 1e9));
                if (n < 0)
                    return null;
            } finally {
                Udf.release(v.fs, ino);
            }
        }
        return new long[] { c.getValue(), off };
    }

    /** Every file of V, as "tree: CRC32 SIZE PATH" (links: "tree: LINK PATH -> TARGET"), to compare with the host. */
    static void tree(Volumes.Volume v) {
        UsbDrive.stats();
        long t0 = System.nanoTime();
        long[] total = { 0, 0 };
        walk(v, "", total, 0);
        double s = (System.nanoTime() - t0) / 1e9;
        Log.i(TAG, String.format("tree: done, %d files, %d bytes, %.1f s, %.1f MB/s", total[0], total[1], s,
                                 total[1] / 1e6 / s));
        Log.i(TAG, "tree: drive " + UsbDrive.stats());
    }

    private static void walk(Volumes.Volume v, String dir, long[] total, int depth) {
        Volumes.Item[] l = Volumes.list(v, dir);
        if (l == null) {
            Log.i(TAG, "tree: FAIL cannot list /" + dir);
            return;
        }
        java.util.Arrays.sort(l, (a, b) -> a.name.compareTo(b.name));
        for (Volumes.Item x : l) {
            String p = dir.isEmpty() ? x.name : dir + "/" + x.name;
            if (x.link != null) {
                Log.i(TAG, "tree: LINK " + p + " -> " + x.link + (x.target == null ? " (broken)" : ""));
            } else if (x.isDirectory()) {
                if (depth < 64)
                    walk(v, p, total, depth + 1);
            } else {
                long[] c = crc(v, x.entry.ino);
                Log.i(TAG, c == null ? "tree: FAIL cannot read " + p
                                     : String.format("tree: %08x %d %s", c[0], c[1], p));
                if (c != null) {
                    total[0]++;
                    total[1] += c[1];
                }
            }
        }
    }

    /** 20 MB of random data into android-test/, committed and read back. */
    static void write(Volumes.Volume v) {
        failures = 0;
        if (!v.writable) {
            check(false, "write: the volume is read only here");
            return;
        }
        String name = "random-" + (System.currentTimeMillis() / 1000) + ".bin";
        long size = 20L << 20;
        CRC32 crc = new CRC32();
        Udf.Entry f;
        synchronized (v) {
            Udf.Entry dir = Udf.find(v.fs, Udf.ROOT, "android-test");
            if (dir == null)
                dir = Udf.mkdir(v.fs, Udf.ROOT, "android-test");
            f = dir == null ? null : Udf.createFile(v.fs, dir.ino, name);
        }
        if (f == null) {
            check(false, "write: cannot create android-test/" + name);
            return;
        }
        java.util.Random r = new java.util.Random(size);
        byte[] b = new byte[1 << 20];
        long t0 = System.nanoTime();
        UsbDrive.stats();
        synchronized (v) {
            Udf.open(v.fs, f.ino);
            for (long off = 0; off < size; off += b.length) {
                r.nextBytes(b);
                crc.update(b);
                int n = Udf.write(v.fs, f.ino, b, off, b.length);
                if (n != b.length) {
                    check(false, "write at " + off + ": " + (n < 0 ? Udf.error(n) : n + " bytes"));
                    Udf.release(v.fs, f.ino);
                    return;
                }
            }
            Udf.release(v.fs, f.ino);
        }
        int err;
        synchronized (v) {
            err = Udf.sync(v.fs);
        }
        double s = (System.nanoTime() - t0) / 1e9;
        Log.i(TAG, "write: drive " + UsbDrive.stats());
        check(err == 0, String.format("write: android-test/%s, %d MB, CRC32 %08x, %.1f s (%.1f MB/s)%s", name,
                                      size >> 20, crc.getValue(), s, size / 1e6 / s,
                                      err < 0 ? ", sync: " + Udf.error(err) : ""));
        long[] back = crc(v, f.ino);
        check(back != null && back[1] == size && back[0] == crc.getValue(),
              "write: read back " + (back == null ? "nothing" : String.format("%d bytes, CRC32 %08x", back[1], back[0])));
    }

    private static Udf.Entry file(Volumes.Volume v, long dir, String name, String text) {
        Udf.Entry f = Udf.createFile(v.fs, dir, name);
        if (f == null)
            return null;
        byte[] b = text.getBytes(java.nio.charset.StandardCharsets.UTF_8);
        Udf.open(v.fs, f.ino);
        int n = Udf.write(v.fs, f.ino, b, 0, b.length);
        Udf.release(v.fs, f.ino);
        return n == b.length ? f : null;
    }

    private static String text(Volumes.Volume v, String path) {
        Udf.Entry e = Volumes.resolve(v, path);
        if (e == null || e.isDirectory())
            return null;
        byte[] b = new byte[(int) Math.min(e.size, 1 << 16)];
        synchronized (v) {
            Udf.open(v.fs, e.ino);
            int n = Udf.read(v.fs, e.ino, b, 0, b.length);
            Udf.release(v.fs, e.ino);
            return n < 0 ? null : new String(b, 0, n, java.nio.charset.StandardCharsets.UTF_8);
        }
    }

    private static boolean has(Volumes.Item[] l, String name) {
        if (l != null)
            for (Volumes.Item x : l)
                if (x.name.equals(name))
                    return true;
        return false;
    }

    /**
     * Symbolic and hard links, to files and to folders: made here on a writable UDF volume, under
     * "android-links/", then followed, listed, removed. On a read-only volume (an ISO 9660 with Rock
     * Ridge links, or a UDF made elsewhere) only what is there is followed: see tree().
     */
    static void links(Volumes.Volume v) {
        failures = 0;
        if (!v.writable) {
            Log.i(TAG, "links: read only; the tree above shows the links there are");
            return;
        }
        String top = "android-links-" + (System.currentTimeMillis() / 1000);
        synchronized (v) {
            Udf.Entry d = Udf.mkdir(v.fs, Udf.ROOT, top);
            check(d != null, "links: folder " + top);
            if (d == null)
                return;
            Udf.Entry a = file(v, d.ino, "a.txt", "contents of a\n");
            Udf.Entry sub = Udf.mkdir(v.fs, d.ino, "folder");
            Udf.Entry inner = sub == null ? null : file(v, sub.ino, "inner.txt", "inside the folder\n");
            check(a != null && inner != null, "links: files a.txt and folder/inner.txt");
            if (a == null || inner == null)
                return;
            Udf.Entry hard = Udf.link(v.fs, a.ino, d.ino, "hard-a.txt");
            Udf.Entry hardIn = Udf.link(v.fs, inner.ino, d.ino, "hard-inner.txt");
            check(hard != null && hard.ino == a.ino && hardIn != null && hardIn.ino == inner.ino,
                  "links: hard links hard-a.txt and hard-inner.txt (same inode)");
            check(Udf.link(v.fs, sub.ino, d.ino, "hard-folder") == null,
                  "links: a hard link to a folder is refused");
            check(Udf.symlink(v.fs, d.ino, "soft-a.txt", "a.txt") != null, "links: soft-a.txt -> a.txt");
            check(Udf.symlink(v.fs, d.ino, "soft-folder", "folder") != null, "links: soft-folder -> folder");
            check(Udf.symlink(v.fs, sub.ino, "up-a.txt", "../a.txt") != null, "links: folder/up-a.txt -> ../a.txt");
            check(Udf.symlink(v.fs, d.ino, "absolute", "/" + top + "/folder/inner.txt") != null,
                  "links: absolute -> /" + top + "/folder/inner.txt");
            check(Udf.symlink(v.fs, d.ino, "chain", "soft-folder/up-a.txt") != null,
                  "links: chain -> soft-folder/up-a.txt (a link through a link)");
            check(Udf.symlink(v.fs, d.ino, "broken", "nowhere.txt") != null, "links: broken -> nowhere.txt");
            check(Udf.symlink(v.fs, d.ino, "loop1", "loop2") != null
                  && Udf.symlink(v.fs, d.ino, "loop2", "loop1") != null, "links: loop1 <-> loop2");
            check(Udf.symlink(v.fs, d.ino, "ñandú →", "a.txt") != null, "links: a link with a non-ASCII name");
        }
        String a = "contents of a\n", in = "inside the folder\n";
        check(a.equals(text(v, top + "/hard-a.txt")), "links: read through the hard link");
        check(in.equals(text(v, top + "/hard-inner.txt")), "links: read through the hard link to folder/inner.txt");
        check(a.equals(text(v, top + "/soft-a.txt")), "links: read through the soft link to a file");
        check(in.equals(text(v, top + "/soft-folder/inner.txt")), "links: read through the soft link to a folder");
        check(has(Volumes.list(v, top + "/soft-folder"), "inner.txt"), "links: list a folder through its soft link");
        check(a.equals(text(v, top + "/folder/up-a.txt")), "links: a relative link with ..");
        check(in.equals(text(v, top + "/absolute")), "links: an absolute link (from the volume's root)");
        check(a.equals(text(v, top + "/chain")), "links: a link through a link");
        check(a.equals(text(v, top + "/ñandú →")), "links: a link with a non-ASCII name");
        check(Volumes.resolve(v, top + "/broken") == null, "links: a broken link leads nowhere");
        check(Volumes.resolve(v, top + "/loop1") == null, "links: a loop ends (no hang)");
        String target;
        synchronized (v) {
            Udf.Entry l = Udf.find(v.fs, Volumes.dirIno(v, top), "soft-folder");
            target = l == null ? null : Udf.readlink(v.fs, l.ino);
        }
        check("folder".equals(target), "links: readlink soft-folder = " + target);

        /* removing: one name of a hard link leaves the other; a link to a folder goes alone */
        check(Volumes.delete(v, top, "a.txt") == 0, "links: remove a.txt");
        check(a.equals(text(v, top + "/hard-a.txt")), "links: hard-a.txt still there after a.txt is removed");
        check(Volumes.resolve(v, top + "/soft-a.txt") == null, "links: soft-a.txt broken after a.txt is removed");
        check(Volumes.delete(v, top, "soft-folder") == 0, "links: remove the link soft-folder");
        check(in.equals(text(v, top + "/folder/inner.txt")), "links: the folder is still there, with its file");
        int err;
        synchronized (v) {
            err = Udf.sync(v.fs);
        }
        check(err == 0, "links: sync" + (err < 0 ? ": " + Udf.error(err) : ""));
        Log.i(TAG, "links: " + (failures == 0 ? "all passed" : failures + " failed") + " (" + top + ")");
    }
}
