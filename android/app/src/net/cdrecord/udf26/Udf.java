package net.cdrecord.udf26;

import java.nio.charset.StandardCharsets;
import java.util.ArrayList;

/**
 * The engine (libudf26.so): UDF read and write (the same C code as udf26fs),
 * ISO 9660 read only, on a drive held by a UsbDrive or on an image file.
 * Functions return 0 or more on success and -errno on failure. Names cross as
 * UTF-8 bytes.
 */
public final class Udf {
    static {
        System.loadLibrary("udf26");
    }

    public static final long ROOT = 1;

    /** What the bytes of an ISO 9660 name (Rock Ridge or plain) are; Joliet and UDF need none. */
    public static final int CS_AUTO = 0, CS_UTF8 = 1, CS_UTF16BE = 2, CS_UTF16LE = 3, CS_CP1252 = 4,
            CS_ISO8859_1 = 5, CS_ISO8859_15 = 6, CS_CP437 = 7, CS_CP850 = 8;
    public static final String[] CHARSET_NAMES = { "Automatic (UTF-8, else Windows-1252)", "UTF-8",
            "UTF-16 big endian", "UTF-16 little endian", "Windows-1252", "ISO-8859-1", "ISO-8859-15",
            "DOS (CP437)", "DOS Latin-1 (CP850)" };

    /** One entry of a directory. */
    public static final class Entry {
        public final String name;
        public final long ino, size, mtime;
        public final int mode;

        Entry(byte[] b) {
            int[] tab = new int[4];
            for (int i = 0, k = 0; i < b.length && k < 4; i++)
                if (b[i] == '\t')
                    tab[k++] = i;
            String head = new String(b, 0, tab[3], StandardCharsets.US_ASCII);
            String[] f = head.split("\t");
            ino = Long.parseLong(f[0]);
            mode = Integer.parseInt(f[1], 8);
            size = Long.parseLong(f[2]);
            mtime = Long.parseLong(f[3]);
            name = new String(b, tab[3] + 1, b.length - tab[3] - 1, StandardCharsets.UTF_8);
        }

        private Entry(long ino) {
            name = "";
            this.ino = ino;
            mode = 0040555;
            size = 0;
            mtime = 0;
        }

        /** The root of a volume. */
        public static Entry root() {
            return new Entry(ROOT);
        }

        public boolean isDirectory() {
            return (mode & 0170000) == 0040000;
        }

        public boolean isLink() {
            return (mode & 0170000) == 0120000;
        }
    }

    private Udf() {
    }

    private static byte[] utf8(String s) {
        return s.getBytes(StandardCharsets.UTF_8);
    }

    /** What an encrypted medium answers: no passphrase given, or not this one. */
    public static final int ENOKEY = -126, EACCES = -13;

    /** A volume handle is a native pointer: on arm64 its top byte may be a memory tag
     *  (0xb4...), which makes it negative as a long. Only -4095..-1 is an error. */
    public static boolean failed(long h) {
        return h < 0 && h >= -4095;
    }

    private static native void passphrase(byte[] pass);

    /** For the next mount of an encrypted disc or image; null forgets it. The array is wiped. */
    public static void passphrase(char[] pass) {
        if (pass == null) {
            passphrase((byte[]) null);
            return;
        }
        java.nio.ByteBuffer b = StandardCharsets.UTF_8.encode(java.nio.CharBuffer.wrap(pass));
        byte[] a = new byte[b.remaining()];
        b.get(a);
        java.util.Arrays.fill(pass, '\0');
        if (b.hasArray())
            java.util.Arrays.fill(b.array(), (byte) 0);
        passphrase(a);
        java.util.Arrays.fill(a, (byte) 0);
    }

    public static native String cryptWhy();

    private static native void cacheDir(byte[] dir);

    /** Where changes that do not fit in RAM wait (the app's cache folder); before mounting. */
    public static void cacheDir(String dir) {
        cacheDir(utf8(dir));
    }

    /** The most KiB one command to a drive moves, for the next mount (0: the default). */
    public static native void maxTransfer(int kb);

    /** The disc in DRIVE: a handle, or -errno. */
    public static native long mount(UsbDrive drive, boolean readOnly, int charset);

    /** An image file; PATH: /proc/self/fd/N of an open descriptor. */
    private static native long mountImage(byte[] path, boolean readOnly, int charset);

    public static long mountImage(String path, boolean readOnly, int charset) {
        return mountImage(utf8(path), readOnly, charset);
    }

    public static native int unmount(long fs);

    private static native int format(UsbDrive drive, byte[] image, byte[] label, byte[] pass, String[] extra);

    /** Advanced Settings for the next mount or format: { speed, x, verify, commit s, RAM MiB } (Advanced.apply). */
    public static native void settings(int[] s);

    /** The media ID of the disc in DRIVE (its maker's, the same for a whole spindle), or "". */
    public static native String mediaId(UsbDrive drive);

    private static native byte[] said();

    private static native int repair(UsbDrive drive, byte[] image, byte[] pass);

    /** Mounted read-only because it was not closed cleanly (repair() makes it writable again). */
    public static native boolean needsRepair(long fs);

    private static byte[] bytes(char[] pass) {
        if (pass == null)
            return null;
        java.nio.ByteBuffer b = StandardCharsets.UTF_8.encode(java.nio.CharBuffer.wrap(pass));
        byte[] p = new byte[b.remaining()];
        b.get(p);
        java.util.Arrays.fill(pass, '\0');
        if (b.hasArray())
            java.util.Arrays.fill(b.array(), (byte) 0);
        return p;
    }

    /**
     * Repairs the volume on the disc in DRIVE, or in the image at IMAGE when DRIVE is null, as
     * fsck.udf26 -y does; status 0 (clean) or 1 (repaired) is good. PASS: of an encrypted medium.
     */
    public static Result repair(UsbDrive drive, String image, char[] pass) {
        byte[] p = bytes(pass);
        int r = repair(drive, image == null ? null : utf8(image), p);
        if (p != null)
            java.util.Arrays.fill(p, (byte) 0);
        return new Result(r, new String(said(), StandardCharsets.UTF_8));
    }

    /** The result of a format or repair: the tool's exit status and what it said. */
    public static final class Result {
        public final int status;
        public final String said;

        Result(int status, String said) {
            this.status = status;
            this.said = said;
        }
    }

    /**
     * Formats the disc in DRIVE, or the image at IMAGE (/proc/self/fd/N) when DRIVE is null, as
     * mkudf26 does (UDF 2.60). PASS not null: encrypted with it (LUKS2); the array is wiped.
     */
    public static Result format(UsbDrive drive, String image, String label, char[] pass, String[] extra) {
        byte[] p = null;
        if (pass != null) {
            java.nio.ByteBuffer b = StandardCharsets.UTF_8.encode(java.nio.CharBuffer.wrap(pass));
            p = new byte[b.remaining()];
            b.get(p);
            java.util.Arrays.fill(pass, '\0');
            if (b.hasArray())
                java.util.Arrays.fill(b.array(), (byte) 0);
        }
        int r = format(drive, image == null ? null : utf8(image), label == null ? null : utf8(label), p, extra);
        if (p != null)
            java.util.Arrays.fill(p, (byte) 0);
        return new Result(r, new String(said(), StandardCharsets.UTF_8));
    }

    private static native byte[] kind(long fs);

    /** { "UDF" or the kind of ISO 9660, its label }. */
    public static String[] describe(long fs) {
        String k = new String(kind(fs), StandardCharsets.UTF_8);
        int t = k.indexOf('\t');
        return new String[] { k.substring(0, t), k.substring(t + 1) };
    }

    public static native void charset(long fs, int charset);

    private static native int list(long fs, long ino, ArrayList<byte[]> out);

    private static native byte[] lookup(long fs, long parent, byte[] name);

    private static native byte[] readlink(long fs, long ino, int dummy);

    /** Where symbolic link INO points, or null. */
    public static String readlink(long fs, long ino) {
        byte[] b = readlink(fs, ino, 0);
        return b == null ? null : new String(b, StandardCharsets.UTF_8);
    }

    public static native int open(long fs, long ino);

    public static native int release(long fs, long ino);

    public static native int read(long fs, long ino, byte[] buf, long off, int len);

    /** { block size, blocks, free blocks }, or null. */
    public static native long[] statfs(long fs);

    public static native String error(int err);

    public static native boolean writable(long fs);

    /** "key value" lines about what the volume is doing (as udf26top shows); null for an ISO. */
    public static native String monitor(long fs);

    /** A disc written in order (a quick-formatted DVD-RW, a write-once disc) whose session can be closed. */
    public static native boolean canClose(long fs);

    /** Close that session at the next unmount, so that other systems read the disc (it stays writable). */
    public static native void closeAtUnmount(long fs, boolean on);

    private static native byte[] create(long fs, long parent, byte[] name, boolean dir);

    public static native int write(long fs, long ino, byte[] buf, long off, int len);

    private static native byte[] symlink(long fs, long parent, byte[] name, byte[] target);

    private static native byte[] link(long fs, long ino, long newParent, byte[] newName);

    /** A symbolic link NAME in PARENT to TARGET. */
    public static Entry symlink(long fs, long parent, String name, String target) {
        byte[] b = symlink(fs, parent, utf8(name), utf8(target));
        return b == null ? null : new Entry(b);
    }

    /** A hard link: NAME in PARENT for file INO. */
    public static Entry link(long fs, long ino, long parent, String name) {
        byte[] b = link(fs, ino, parent, utf8(name));
        return b == null ? null : new Entry(b);
    }

    private static native int remove(long fs, long parent, byte[] name, boolean dir);

    private static native int rename(long fs, long parent, byte[] name, long newParent, byte[] newName);

    /** Commits everything and waits for the disc. */
    public static native int sync(long fs);

    /** The entries of directory INO, or null (*err: why). */
    public static Entry[] entries(long fs, long ino) {
        ArrayList<byte[]> l = new ArrayList<>();
        if (list(fs, ino, l) < 0)
            return null;
        Entry[] e = new Entry[l.size()];
        for (int i = 0; i < e.length; i++)
            e[i] = new Entry(l.get(i));
        return e;
    }

    public static Entry find(long fs, long parent, String name) {
        byte[] b = lookup(fs, parent, utf8(name));
        return b == null ? null : new Entry(b);
    }

    public static Entry mkdir(long fs, long parent, String name) {
        byte[] b = create(fs, parent, utf8(name), true);
        return b == null ? null : new Entry(b);
    }

    public static Entry createFile(long fs, long parent, String name) {
        byte[] b = create(fs, parent, utf8(name), false);
        return b == null ? null : new Entry(b);
    }

    public static int remove(long fs, long parent, String name, boolean dir) {
        return remove(fs, parent, utf8(name), dir);
    }

    public static int rename(long fs, long parent, String name, long newParent, String newName) {
        return rename(fs, parent, utf8(name), newParent, utf8(newName));
    }
}
