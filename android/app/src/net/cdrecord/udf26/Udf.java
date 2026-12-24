package net.cdrecord.udf26;

/**
 * The UDF engine (libudf26.so, the same C code as udf26fs) on a drive held by
 * a UsbDrive. Functions return 0 or more on success and -errno on failure.
 */
public final class Udf {
    static {
        System.loadLibrary("udf26");
    }

    public static final long ROOT = 1;

    /** One entry of a directory. */
    public static final class Entry {
        public final String name;
        public final long ino, size, mtime;
        public final int mode;

        Entry(String line) {
            String[] f = line.split("\t");
            name = f[0];
            ino = Long.parseLong(f[1]);
            mode = Integer.parseInt(f[2], 8);
            size = Long.parseLong(f[3]);
            mtime = Long.parseLong(f[4]);
        }

        public boolean isDirectory() {
            return (mode & 0170000) == 0040000;
        }
    }

    private Udf() {
    }

    /** A handle of the mounted volume, or -errno. */
    public static native long mount(UsbDrive drive, boolean readOnly);

    public static native int unmount(long fs);

    private static native String[] list(long fs, long ino);

    private static native String lookup(long fs, long parent, String name);

    public static native int open(long fs, long ino);

    public static native int release(long fs, long ino);

    public static native int read(long fs, long ino, byte[] buf, long off, int len);

    /** { block size, blocks, free blocks }, or null. */
    public static native long[] statfs(long fs);

    public static native String error(int err);

    private static native String create(long fs, long parent, String name, boolean dir);

    public static native int write(long fs, long ino, byte[] buf, long off, int len);

    public static native int unlink(long fs, long parent, String name);

    /** Commits everything and waits for the disc. */
    public static native int sync(long fs);

    public static native boolean writable(long fs);

    public static Entry mkdir(long fs, long parent, String name) {
        String l = create(fs, parent, name, true);
        return l == null ? null : new Entry(l);
    }

    public static Entry createFile(long fs, long parent, String name) {
        String l = create(fs, parent, name, false);
        return l == null ? null : new Entry(l);
    }

    public static Entry[] entries(long fs, long ino) {
        String[] l = list(fs, ino);
        if (l == null)
            return null;
        Entry[] e = new Entry[l.length];
        for (int i = 0; i < l.length; i++)
            e[i] = new Entry(l[i]);
        return e;
    }

    public static Entry find(long fs, long parent, String name) {
        String l = lookup(fs, parent, name);
        return l == null ? null : new Entry(l);
    }
}
