package net.cdrecord.udf26;

import android.content.Context;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbManager;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.DocumentsContract;
import android.util.Log;

import java.io.IOException;
import java.util.ArrayList;
import java.util.List;

/**
 * What is mounted: discs in USB drives and image files. Shared by the screen
 * and by DiscProvider (other apps), in the app's one process. Every call into
 * the engine for a volume holds that volume's lock.
 */
public final class Volumes {
    private static final String TAG = "udf26";

    /** One mounted volume. */
    public static final class Volume {
        public final String id;             /* "usb-VID-PID-SERIAL" or "image-N" */
        public final String title;          /* what the user sees: label, or the drive or file */
        public final String kind;           /* "UDF", "ISO 9660, Joliet"... */
        public final long fs;
        public final boolean writable;
        /** Mounted read-only only because writing is not unlocked (Write) */
        public final boolean forSale;
        /** The disc's media ID (its maker's, the same for a whole spindle); "" for an image. */
        public volatile String mediaId = "";
        final UsbDrive drive;               /* or */
        final ParcelFileDescriptor image;
        public int charset;
        private final Object watch = new Object();  /* monitor() against unmount */
        private boolean leaving;

        Volume(String id, String title, String kind, long fs, boolean writable, boolean forSale, UsbDrive drive,
               ParcelFileDescriptor image, int charset) {
            this.id = id;
            this.title = title;
            this.kind = kind;
            this.fs = fs;
            this.writable = writable;
            this.forSale = forSale;
            this.drive = drive;
            this.image = image;
            this.charset = charset;
        }

        public boolean isIso() {
            return !kind.startsWith("UDF");
        }

        /** What it is doing (udf_fs_monitor), or null once it is being unmounted. Never waits. */
        public Progress progress() {
            synchronized (watch) {
                if (leaving)
                    return null;
                String m = Udf.monitor(fs);
                return m == null ? null : new Progress(m);
            }
        }

        void leave() {
            synchronized (watch) {                  /* (waits for a monitor() under way) */
                leaving = true;
            }
        }
    }

    /** One look at a volume's counters, as udf26top shows them. */
    public static final class Progress {
        public final long blockSize, pending, committing, written, verified, verifyErrors, errors, ramBytes,
                spillBytes;
        public final boolean verify, absent;

        Progress(String m) {
            java.util.HashMap<String, String> k = new java.util.HashMap<>();
            for (String line : m.split("\n")) {
                int sp = line.indexOf(' ');
                if (sp > 0)
                    k.put(line.substring(0, sp), line.substring(sp + 1));
            }
            blockSize = num(k, "block_size", 2048);
            long frozen = num(k, "frozen_blocks", 0) - num(k, "frozen_written", 0);
            pending = num(k, "dirty_blocks", 0) + Math.max(frozen, 0);
            committing = num(k, "frozen_blocks", 0);    /* written, perhaps still being read back */
            written = num(k, "blocks_written", 0);
            verified = num(k, "blocks_verified", 0);
            verifyErrors = num(k, "verify_errors", 0);
            errors = num(k, "errors", 0) + num(k, "commit_errors", 0);
            ramBytes = num(k, "ram_dirty_bytes", 0);
            spillBytes = num(k, "spill_bytes", 0);
            verify = num(k, "verify", 0) != 0;
            absent = num(k, "absent", 0) != 0;
        }

        private static long num(java.util.Map<String, String> k, String key, long dflt) {
            try {
                String v = k.get(key);
                return v == null ? dflt : Long.parseLong(v.trim());
            } catch (NumberFormatException e) {
                return dflt;
            }
        }
    }

    private static final List<Volume> volumes = new ArrayList<>();
    private static int images;

    private Volumes() {
    }

    public static synchronized List<Volume> all() {
        return new ArrayList<>(volumes);
    }

    public static synchronized Volume get(String id) {
        for (Volume v : volumes)
            if (v.id.equals(id))
                return v;
        return null;
    }

    private static void changed(Context c) {
        c.getContentResolver().notifyChange(DocumentsContract.buildRootsUri(DiscProvider.AUTHORITY), null);
        KeepAlive.update(c);
    }

    public static String usbId(UsbDevice d) {
        String serial = null;
        try {
            serial = d.getSerialNumber();
        } catch (SecurityException e) {
            /* (before permission) */
        }
        return String.format("usb-%04x-%04x-%s", d.getVendorId(), d.getProductId(),
                             serial == null ? d.getDeviceName().replace('/', '_') : serial);
    }

    /** An encrypted disc or image: a passphrase is needed (wrong: the last one was not it). */
    public static final class Locked extends IOException {
        public final boolean wrong;

        Locked(boolean wrong) {
            super(wrong ? "wrong passphrase" : "encrypted: a passphrase is needed");
            this.wrong = wrong;
        }
    }

    private static void locked(long fs) throws Locked {
        if (fs == Udf.ENOKEY || fs == Udf.EACCES)
            throw new Locked(fs == Udf.EACCES);
    }

    /** Mounts the disc in drive D (permission given): read-write if it can be written. */
    public static Volume mountUsb(Context c, UsbManager m, UsbDevice d, int charset) throws IOException {
        String id = usbId(d);
        Volume old = get(id);
        if (old != null)
            return old;
        UsbDrive drive = new UsbDrive(m, d);
        String name;
        try {
            name = drive.inquiry();
            for (int i = 0; i < 40 && !drive.ready(); i++)
                Thread.sleep(500);                       /* a disc spinning up */
        } catch (InterruptedException e) {
            drive.close();
            throw new IOException("interrupted");
        } catch (IOException e) {
            drive.close();
            throw e;
        }
        String media = Udf.mediaId(drive);              /* its settings: Global, or its own (Advanced) */
        boolean ro = !Write.unlocked(c);                 /* reading is free; writing, a purchase (Write) */
        boolean mro = ro || Advanced.readOnly(c, media);
        Advanced.apply(c, media);
        long fs = Udf.mount(drive, mro, charset);
        if (Udf.failed(fs) && !mro && fs != Udf.ENOKEY && fs != Udf.EACCES)
            fs = Udf.mount(drive, true, charset);        /* (a volume this engine only reads) */
        Udf.passphrase((char[]) null);
        if (Udf.failed(fs)) {
            drive.close();
            locked(fs);
            throw new IOException(Udf.error((int) fs));
        }
        Volume v = add(c, id, name, fs, ro, drive, null, charset);
        v.mediaId = media;
        return v;
    }

    /**
     * Formats the disc in drive D (unmounted first, if it was mounted): everything on it is lost.
     * PASS not null: encrypted with it.
     */
    public static Udf.Result formatUsb(Context c, UsbManager m, UsbDevice d, String label, char[] pass)
            throws IOException {
        Volume old = get(usbId(d));
        if (old != null) {
            int err = unmount(c, old);
            if (err < 0)
                throw new IOException(Udf.error(err));
        }
        UsbDrive drive = new UsbDrive(m, d);
        KeepAlive.busy(c, true);
        try {
            drive.inquiry();
            for (int i = 0; i < 40 && !drive.ready(); i++)
                Thread.sleep(500);                       /* a disc spinning up */
            Log.i(TAG, "format: " + usbId(d) + (pass != null ? ", encrypted" : ""));
            String media = Udf.mediaId(drive);
            Advanced.apply(c, media);
            return Udf.format(drive, null, label, pass, Advanced.format(c, media, false));
        } catch (InterruptedException e) {
            throw new IOException("interrupted");
        } finally {
            drive.close();
            KeepAlive.busy(c, false);
        }
    }

    /** The media ID of the disc in drive D (as mounted, or asked of the drive), "" if none. */
    public static String mediaIdOf(Context c, UsbManager m, UsbDevice d) {
        Volume v = get(usbId(d));
        if (v != null)
            return v.mediaId;
        UsbDrive drive;
        try {
            drive = new UsbDrive(m, d);
        } catch (IOException e) {
            return "";
        }
        try {
            drive.inquiry();
            for (int i = 0; i < 20 && !drive.ready(); i++)
                Thread.sleep(500);
            return Udf.mediaId(drive);
        } catch (IOException | InterruptedException e) {
            return "";
        } finally {
            drive.close();
        }
    }

    /** Repairs the volume on the disc in drive D (unmounted first): fsck.udf26 -y. */
    public static Udf.Result repairUsb(Context c, UsbManager m, UsbDevice d, char[] pass) throws IOException {
        Volume old = get(usbId(d));
        if (old != null)
            unmount(c, old);                        /* (read only: nothing to commit) */
        UsbDrive drive = new UsbDrive(m, d);
        KeepAlive.busy(c, true);
        try {
            drive.inquiry();
            for (int i = 0; i < 40 && !drive.ready(); i++)
                Thread.sleep(500);
            Log.i(TAG, "repair: " + usbId(d));
            return Udf.repair(drive, null, pass);
        } catch (InterruptedException e) {
            throw new IOException("interrupted");
        } finally {
            drive.close();
            KeepAlive.busy(c, false);
        }
    }

    /** Formats the image file behind PFD (left open for the caller to close). */
    public static Udf.Result formatImage(Context c, ParcelFileDescriptor pfd, String label, char[] pass) {
        Log.i(TAG, "format: image" + (pass != null ? ", encrypted" : ""));
        Advanced.apply(c, null);
        return Udf.format(null, "/proc/self/fd/" + pfd.getFd(), label, pass, Advanced.format(c, null, true));
    }

    /** Mounts the image file behind PFD (kept open while mounted). */
    public static Volume mountImage(Context c, ParcelFileDescriptor pfd, String name, boolean rw, int charset)
            throws IOException {
        String path = "/proc/self/fd/" + pfd.getFd();
        boolean forSale = rw && !Write.unlocked(c);
        if (forSale || Advanced.readOnly(c, null))
            rw = false;
        Advanced.apply(c, null);
        long fs = Udf.mountImage(path, !rw, charset);
        if (Udf.failed(fs) && rw && fs != Udf.ENOKEY && fs != Udf.EACCES)
            fs = Udf.mountImage(path, true, charset);
        Udf.passphrase((char[]) null);
        if (Udf.failed(fs)) {
            pfd.close();
            locked(fs);
            throw new IOException(Udf.error((int) fs));
        }
        String id;
        synchronized (Volumes.class) {
            id = "image-" + (++images);
        }
        return add(c, id, name, fs, forSale, null, pfd, charset);
    }

    /* LOCKED: mounted read-only because writing is not unlocked; it matters for UDF only (ISO
     * 9660 is read-only anyway). */
    private static Volume add(Context c, String id, String name, long fs, boolean locked, UsbDrive drive,
                              ParcelFileDescriptor pfd, int charset) {
        String[] k = Udf.describe(fs);
        String title = k[1].isEmpty() ? name : k[1] + " (" + name + ")";
        Volume v = new Volume(id, title, k[0], fs, Udf.writable(fs), locked && k[0].startsWith("UDF"), drive, pfd,
                              charset);
        synchronized (Volumes.class) {
            volumes.add(v);
        }
        Log.i(TAG, "mounted " + id + ": " + k[0] + " " + title + (v.writable ? ", read-write" : ", read only"));
        changed(c);
        return v;
    }

    /** Commits what was written and lets the volume go. */
    public static int unmount(Context c, Volume v) {
        int err;
        synchronized (Volumes.class) {
            if (!volumes.remove(v))
                return 0;
        }
        Progress before = v.progress();             /* (what was written, and how it went) */
        v.leave();
        synchronized (v) {
            err = Udf.unmount(v.fs);
        }
        if (v.writable && before != null && before.written > 0)
            Advanced.tried(c, v.mediaId, err >= 0 && before.errors == 0 && before.verifyErrors == 0);
        if (v.drive != null)
            v.drive.close();
        if (v.image != null) {
            try {
                v.image.close();
            } catch (IOException e) {
                /* gone already */
            }
        }
        Log.i(TAG, "unmounted " + v.id + (err < 0 ? ": " + Udf.error(err) : ""));
        changed(c);
        return err;
    }

    /** The drive was unplugged: what it held is gone (nothing more can be committed). */
    public static void gone(Context c, UsbDevice d) {
        Volume v = get(usbId(d));
        if (v != null)
            unmount(c, v);
    }

    public static void setCharset(Context c, Volume v, int charset) {
        synchronized (v) {
            v.charset = charset;
            Udf.charset(v.fs, charset);
        }
        c.getContentResolver().notifyChange(DocumentsContract.buildChildDocumentsUri(DiscProvider.AUTHORITY,
                                                                                    v.id + "/"), null);
    }

    /** A document of volume V: "ID/" is its root, "ID/a/b" a path in it. */
    public static Uri uri(Volume v, String path) {
        return DocumentsContract.buildDocumentUri(DiscProvider.AUTHORITY, v.id + "/" + path);
    }

    /** An entry as it is shown: its own name, and for a symbolic link its text and what it leads to. */
    public static final class Item {
        public final String name;
        public final Udf.Entry entry;       /* itself (a link: the link) */
        public final String link;           /* a link: where it points; else null */
        public final Udf.Entry target;      /* what it is or leads to (a link: null if broken) */

        Item(String name, Udf.Entry entry, String link, Udf.Entry target) {
            this.name = name;
            this.entry = entry;
            this.link = link;
            this.target = target;
        }

        public boolean isDirectory() {
            return target != null && target.isDirectory();
        }
    }

    private static final int MAX_LINKS = 40;            /* as Linux: more is a loop */

    /**
     * The entry PATH leads to in V ("" the root), symbolic links followed: a relative one from
     * its own folder, an absolute one from the root of the volume. Null: not there, or a link
     * broken or in a loop. Holds V's lock.
     */
    public static Udf.Entry resolve(Volume v, String path) {
        synchronized (v) {
            java.util.ArrayDeque<String> todo = new java.util.ArrayDeque<>(java.util.Arrays.asList(path.split("/")));
            java.util.ArrayList<Udf.Entry> stack = new java.util.ArrayList<>();
            stack.add(Udf.Entry.root());
            int links = 0;
            while (!todo.isEmpty()) {
                String part = todo.pollFirst();
                if (part.isEmpty() || part.equals("."))
                    continue;
                if (part.equals("..")) {
                    if (stack.size() > 1)
                        stack.remove(stack.size() - 1);
                    continue;
                }
                Udf.Entry dir = stack.get(stack.size() - 1);
                if (!dir.isDirectory())
                    return null;
                Udf.Entry e = Udf.find(v.fs, dir.ino, part);
                if (e == null)
                    return null;
                if (e.isLink()) {
                    String t = Udf.readlink(v.fs, e.ino);
                    if (t == null || ++links > MAX_LINKS)
                        return null;
                    if (t.startsWith("/")) {
                        stack.clear();
                        stack.add(Udf.Entry.root());
                    }
                    String[] parts = t.split("/");
                    for (int i = parts.length - 1; i >= 0; i--)
                        todo.addFirst(parts[i]);
                    continue;
                }
                stack.add(e);
            }
            return stack.get(stack.size() - 1);
        }
    }

    /** The entries of folder PATH, links resolved; null if it is not there. */
    public static Item[] list(Volume v, String path) {
        synchronized (v) {
            Udf.Entry d = resolve(v, path);
            if (d == null || !d.isDirectory())
                return null;
            Udf.Entry[] l = Udf.entries(v.fs, d.ino);
            if (l == null)
                return null;
            Item[] out = new Item[l.length];
            for (int i = 0; i < l.length; i++) {
                Udf.Entry e = l[i];
                if (e.isLink()) {
                    String t = Udf.readlink(v.fs, e.ino);
                    out[i] = new Item(e.name, e, t == null ? "?" : t,
                                      t == null ? null : resolve(v, path.isEmpty() ? e.name : path + "/" + e.name));
                } else {
                    out[i] = new Item(e.name, e, null, e);
                }
            }
            return out;
        }
    }

    /** The entry PATH names itself (a link: the link, not followed); null if not there. */
    public static Udf.Entry walk(Volume v, String path) {
        synchronized (v) {
            int s = path.lastIndexOf('/');
            Udf.Entry d = resolve(v, s < 0 ? "" : path.substring(0, s));
            return d == null || !d.isDirectory() ? null : Udf.find(v.fs, d.ino, path.substring(s + 1));
        }
    }

    /** The inode of the folder PATH leads to ("" the root), or -1. */
    public static long dirIno(Volume v, String path) {
        Udf.Entry e = resolve(v, path);
        return e != null && e.isDirectory() ? e.ino : -1;
    }

    private static int removeTree(Volume v, long parent, Udf.Entry e) {
        if (e.isDirectory()) {                      /* (a link is removed itself, never what it leads to) */
            Udf.Entry[] l = Udf.entries(v.fs, e.ino);
            if (l != null)
                for (Udf.Entry c : l) {
                    int err = removeTree(v, e.ino, c);
                    if (err < 0)
                        return err;
                }
        }
        return Udf.remove(v.fs, parent, e.name, e.isDirectory());
    }

    public static final String TRASH = ".trash";

    /** A name for NAME in the trash that is not taken there: NAME, then "NAME (2)", ... */
    static String freeName(java.util.Set<String> taken, String name) {
        if (!taken.contains(name))
            return name;
        int dot = name.lastIndexOf('.');
        String base = dot > 0 ? name.substring(0, dot) : name, ext = dot > 0 ? name.substring(dot) : "";
        for (int i = 2; ; i++)
            if (!taken.contains(base + " (" + i + ")" + ext))
                return base + " (" + i + ")" + ext;
    }

    /** Moves NAME from folder DIR to /.trash (made if missing): 0 or -errno. */
    public static int trash(Volume v, String dir, String name) {
        synchronized (v) {
            long parent = dirIno(v, dir), root = dirIno(v, "");
            if (parent < 0 || root < 0)
                return -2;
            Udf.Entry t = Udf.find(v.fs, root, TRASH);
            if (t == null)
                t = Udf.mkdir(v.fs, root, TRASH);
            if (t == null || !t.isDirectory())
                return -20;                 /* (ENOTDIR) */
            java.util.Set<String> taken = new java.util.HashSet<>();
            Udf.Entry[] l = Udf.entries(v.fs, t.ino);
            if (l != null)
                for (Udf.Entry e : l)
                    taken.add(e.name);
            return Udf.rename(v.fs, parent, name, t.ino, freeName(taken, name));
        }
    }

    /** Removes NAME from folder DIR: a file or a link, or a folder and all in it. */
    public static int delete(Volume v, String dir, String name) {
        synchronized (v) {
            long parent = dirIno(v, dir);
            Udf.Entry e = parent < 0 ? null : Udf.find(v.fs, parent, name);
            return e == null ? -2 : removeTree(v, parent, e);
        }
    }
}
