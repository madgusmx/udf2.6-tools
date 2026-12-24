package net.cdrecord.udf26;

import android.content.Context;
import android.content.res.AssetFileDescriptor;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.graphics.Point;
import android.os.Build;
import android.os.CancellationSignal;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.ParcelFileDescriptor;
import android.os.ProxyFileDescriptorCallback;
import android.os.storage.StorageManager;
import android.provider.DocumentsContract.Document;
import android.provider.DocumentsContract.Root;
import android.provider.DocumentsProvider;
import android.system.ErrnoException;
import android.system.OsConstants;
import android.util.Log;
import android.webkit.MimeTypeMap;

import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;

/**
 * The mounted volumes for every other app (file managers, players, the system
 * file picker): one root each. Document ids are "VOLUME/path/in/it" ("VOLUME/"
 * is its root). Files are opened seekable from Android 8 on (a proxy file
 * descriptor: VLC can jump around a video), as a pipe before.
 */
public class DiscProvider extends DocumentsProvider {
    public static final String AUTHORITY = "net.cdrecord.udf26.documents";
    private static final String TAG = "udf26";

    private static final String[] ROOT_COLUMNS = { Root.COLUMN_ROOT_ID, Root.COLUMN_FLAGS, Root.COLUMN_TITLE,
            Root.COLUMN_SUMMARY, Root.COLUMN_DOCUMENT_ID, Root.COLUMN_ICON, Root.COLUMN_AVAILABLE_BYTES };
    private static final String[] DOC_COLUMNS = { Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME,
            Document.COLUMN_MIME_TYPE, Document.COLUMN_SIZE, Document.COLUMN_LAST_MODIFIED, Document.COLUMN_FLAGS };

    private HandlerThread io;
    private Handler ioHandler;

    @Override
    public boolean onCreate() {
        Udf.cacheDir(getContext().getCacheDir().getAbsolutePath());     /* (started before the screen) */
        io = new HandlerThread("udf26-documents");
        io.start();
        ioHandler = new Handler(io.getLooper());
        return true;
    }

    /* --- ids --- */

    private static Volumes.Volume volumeOf(String id) throws FileNotFoundException {
        int s = id.indexOf('/');
        Volumes.Volume v = Volumes.get(s < 0 ? id : id.substring(0, s));
        if (v == null)
            throw new FileNotFoundException("no such volume (unplugged?): " + id);
        return v;
    }

    private static String pathOf(String id) {
        int s = id.indexOf('/');
        return s < 0 ? "" : id.substring(s + 1);
    }

    private static String parentPath(String path) {
        int s = path.lastIndexOf('/');
        return s < 0 ? "" : path.substring(0, s);
    }

    private static String nameOf(String path) {
        return path.substring(path.lastIndexOf('/') + 1);
    }

    private static String join(String dir, String name) {
        return dir.isEmpty() ? name : dir + "/" + name;
    }

    private static String mime(String name, boolean dir) {
        if (dir)
            return Document.MIME_TYPE_DIR;
        int dot = name.lastIndexOf('.');
        String m = dot < 0 ? null
                : MimeTypeMap.getSingleton().getMimeTypeFromExtension(name.substring(dot + 1).toLowerCase());
        return m != null ? m : "application/octet-stream";
    }

    /* --- what there is --- */

    @Override
    public Cursor queryRoots(String[] projection) {
        MatrixCursor c = new MatrixCursor(projection != null ? projection : ROOT_COLUMNS);
        for (Volumes.Volume v : Volumes.all()) {
            long[] st;
            synchronized (v) {
                st = Udf.statfs(v.fs);
            }
            MatrixCursor.RowBuilder r = c.newRow();
            r.add(Root.COLUMN_ROOT_ID, v.id);
            r.add(Root.COLUMN_FLAGS, (v.writable ? Root.FLAG_SUPPORTS_CREATE : 0) | Root.FLAG_LOCAL_ONLY
                                     | Root.FLAG_SUPPORTS_IS_CHILD);
            r.add(Root.COLUMN_TITLE, v.title);
            r.add(Root.COLUMN_SUMMARY, v.kind + (v.writable ? "" : ", read only"));
            r.add(Root.COLUMN_DOCUMENT_ID, v.id + "/");
            r.add(Root.COLUMN_ICON, R.drawable.ic_disc);
            r.add(Root.COLUMN_AVAILABLE_BYTES, st == null ? 0 : st[0] * st[2]);
        }
        c.setNotificationUri(getContext().getContentResolver(),
                             android.provider.DocumentsContract.buildRootsUri(AUTHORITY));
        return c;
    }

    /** A row for PATH: E is what it leads to (null: the root); symbolic links are shown as what they lead to. */
    private void row(MatrixCursor c, Volumes.Volume v, String path, Udf.Entry e) {
        boolean dir = e == null || e.isDirectory();
        String name = path.isEmpty() ? v.title : nameOf(path);
        int flags = 0;
        if (v.writable) {
            flags |= dir ? Document.FLAG_DIR_SUPPORTS_CREATE : Document.FLAG_SUPPORTS_WRITE;
            if (!path.isEmpty())
                flags |= Document.FLAG_SUPPORTS_DELETE | Document.FLAG_SUPPORTS_RENAME;
        }
        MatrixCursor.RowBuilder r = c.newRow();
        r.add(Document.COLUMN_DOCUMENT_ID, v.id + "/" + path);
        r.add(Document.COLUMN_DISPLAY_NAME, name);
        r.add(Document.COLUMN_MIME_TYPE, mime(name, dir));
        r.add(Document.COLUMN_SIZE, dir ? null : e.size);
        r.add(Document.COLUMN_LAST_MODIFIED, e == null || e.mtime == 0 ? null : e.mtime * 1000);
        r.add(Document.COLUMN_FLAGS, flags);
    }

    @Override
    public Cursor queryDocument(String id, String[] projection) throws FileNotFoundException {
        Volumes.Volume v = volumeOf(id);
        String path = pathOf(id);
        MatrixCursor c = new MatrixCursor(projection != null ? projection : DOC_COLUMNS);
        Udf.Entry e = path.isEmpty() ? null : Volumes.resolve(v, path);
        if (!path.isEmpty() && e == null)
            throw new FileNotFoundException(id);
        row(c, v, path, e);
        return c;
    }

    @Override
    public Cursor queryChildDocuments(String parentId, String[] projection, String sortOrder)
            throws FileNotFoundException {
        Volumes.Volume v = volumeOf(parentId);
        String path = pathOf(parentId);
        MatrixCursor c = new MatrixCursor(projection != null ? projection : DOC_COLUMNS);
        Volumes.Item[] list = Volumes.list(v, path);
        if (list == null)
            throw new FileNotFoundException(parentId);
        for (Volumes.Item x : list)
            if (x.target != null)                   /* (a broken link: nothing to show) */
                row(c, v, join(path, x.name), x.target);
        c.setNotificationUri(getContext().getContentResolver(),
                             android.provider.DocumentsContract.buildChildDocumentsUri(AUTHORITY, parentId));
        return c;
    }

    @Override
    public boolean isChildDocument(String parentId, String id) {
        return id.startsWith(parentId.endsWith("/") ? parentId : parentId + "/");
    }

    @Override
    public String getDocumentType(String id) throws FileNotFoundException {
        Volumes.Volume v = volumeOf(id);
        String path = pathOf(id);
        if (path.isEmpty())
            return Document.MIME_TYPE_DIR;
        Udf.Entry e = Volumes.resolve(v, path);
        if (e == null)
            throw new FileNotFoundException(id);
        return mime(nameOf(path), e.isDirectory());
    }

    private void notifyDir(Volumes.Volume v, String dirPath) {
        getContext().getContentResolver().notifyChange(
                android.provider.DocumentsContract.buildChildDocumentsUri(AUTHORITY, v.id + "/" + dirPath), null);
    }

    /* --- changes (UDF only) --- */

    @Override
    public String createDocument(String parentId, String mimeType, String displayName)
            throws FileNotFoundException {
        Volumes.Volume v = volumeOf(parentId);
        String dir = pathOf(parentId);
        if (!v.writable)
            throw new FileNotFoundException("read only");
        boolean isDir = Document.MIME_TYPE_DIR.equals(mimeType);
        Udf.Entry e;
        String name = displayName;
        synchronized (v) {
            long ino = Volumes.dirIno(v, dir);
            if (ino < 0)
                throw new FileNotFoundException(parentId);
            /* a name in use: "name (1).ext", as the system's own providers do */
            for (int n = 1; Udf.find(v.fs, ino, name) != null && n < 1000; n++) {
                int dot = displayName.lastIndexOf('.');
                name = dot > 0 && !isDir ? displayName.substring(0, dot) + " (" + n + ")" + displayName.substring(dot)
                                         : displayName + " (" + n + ")";
            }
            e = isDir ? Udf.mkdir(v.fs, ino, name) : Udf.createFile(v.fs, ino, name);
        }
        if (e == null)
            throw new FileNotFoundException("cannot create " + name);
        notifyDir(v, dir);
        return v.id + "/" + join(dir, name);
    }

    @Override
    public void deleteDocument(String id) throws FileNotFoundException {
        Volumes.Volume v = volumeOf(id);
        String path = pathOf(id);
        int err = Volumes.delete(v, parentPath(path), nameOf(path));
        if (err < 0)
            throw new FileNotFoundException("cannot delete: " + Udf.error(err));
        notifyDir(v, parentPath(path));
    }

    @Override
    public String renameDocument(String id, String displayName) throws FileNotFoundException {
        Volumes.Volume v = volumeOf(id);
        String path = pathOf(id), dir = parentPath(path);
        int err;
        synchronized (v) {
            long parent = Volumes.dirIno(v, dir);
            if (parent < 0)
                throw new FileNotFoundException(id);
            err = Udf.rename(v.fs, parent, nameOf(path), parent, displayName);
        }
        if (err < 0)
            throw new FileNotFoundException("cannot rename: " + Udf.error(err));
        notifyDir(v, dir);
        return v.id + "/" + join(dir, displayName);
    }

    /* --- contents --- */

    @Override
    public ParcelFileDescriptor openDocument(String id, String mode, CancellationSignal signal)
            throws FileNotFoundException {
        Volumes.Volume v = volumeOf(id);
        String path = pathOf(id);
        boolean write = mode.contains("w");
        if (write && !v.writable)
            throw new FileNotFoundException("read only");
        Udf.Entry e = Volumes.resolve(v, path);
        if (e == null || e.isDirectory())
            throw new FileNotFoundException(id);
        synchronized (v) {
            int err = Udf.open(v.fs, e.ino);
            if (err < 0)
                throw new FileNotFoundException(Udf.error(err));
        }
        if (Build.VERSION.SDK_INT >= 26)
            return proxy(v, e, mode, path);
        return pipe(v, e, write);
    }

    /** Android 8 and later: a seekable descriptor; every read and write comes back here. */
    private ParcelFileDescriptor proxy(final Volumes.Volume v, final Udf.Entry e, String mode, final String path)
            throws FileNotFoundException {
        StorageManager sm = (StorageManager) getContext().getSystemService(Context.STORAGE_SERVICE);
        final boolean truncate = mode.contains("t") || mode.equals("w");
        final long[] size = { truncate ? 0 : e.size };
        try {
            return sm.openProxyFileDescriptor(ParcelFileDescriptor.parseMode(mode), new ProxyFileDescriptorCallback() {
                private byte[] buf = new byte[0];
                private boolean wrote;

                @Override
                public long onGetSize() {
                    return size[0];
                }

                @Override
                public int onRead(long offset, int n, byte[] data) throws ErrnoException {
                    if (buf.length < n)
                        buf = new byte[n];
                    int r;
                    synchronized (v) {
                        r = Udf.read(v.fs, e.ino, buf, offset, n);
                    }
                    if (r < 0)
                        throw new ErrnoException("read", -r);
                    System.arraycopy(buf, 0, data, 0, r);
                    return r;
                }

                @Override
                public int onWrite(long offset, int n, byte[] data) throws ErrnoException {
                    byte[] b = data.length == n ? data : java.util.Arrays.copyOf(data, n);
                    int r;
                    synchronized (v) {
                        r = Udf.write(v.fs, e.ino, b, offset, n);
                    }
                    if (r < 0)
                        throw new ErrnoException("write", -r);
                    wrote = true;
                    size[0] = Math.max(size[0], offset + r);
                    return r;
                }

                @Override
                public void onFsync() throws ErrnoException {
                    int r;
                    synchronized (v) {
                        r = Udf.sync(v.fs);
                    }
                    if (r < 0)
                        throw new ErrnoException("fsync", -r);
                }

                @Override
                public void onRelease() {
                    synchronized (v) {
                        Udf.release(v.fs, e.ino);
                    }
                    if (wrote)
                        notifyDir(v, parentPath(path));
                }
            }, ioHandler);
        } catch (IOException x) {
            throw new FileNotFoundException(x.getMessage());
        }
    }

    /** Before Android 8: a pipe, read (or written) from start to end. */
    private ParcelFileDescriptor pipe(final Volumes.Volume v, final Udf.Entry e, final boolean write)
            throws FileNotFoundException {
        final ParcelFileDescriptor[] p;
        try {
            p = ParcelFileDescriptor.createReliablePipe();
        } catch (IOException x) {
            throw new FileNotFoundException(x.getMessage());
        }
        new Thread(() -> {
            byte[] b = new byte[1 << 20];
            try {
                if (write) {
                    try (InputStream in = new ParcelFileDescriptor.AutoCloseInputStream(p[0])) {
                        long off = 0;
                        int n;
                        while ((n = in.read(b)) > 0) {
                            int r;
                            synchronized (v) {
                                r = Udf.write(v.fs, e.ino, b, off, n);
                            }
                            if (r < 0)
                                throw new IOException(Udf.error(r));
                            off += n;
                        }
                    }
                } else {
                    try (FileOutputStream out = new ParcelFileDescriptor.AutoCloseOutputStream(p[1])) {
                        long off = 0;
                        int n;
                        while (true) {
                            synchronized (v) {
                                n = Udf.read(v.fs, e.ino, b, off, b.length);
                            }
                            if (n < 0) {
                                p[1].closeWithError(Udf.error(n));
                                return;
                            }
                            if (n == 0)
                                break;
                            out.write(b, 0, n);
                            off += n;
                        }
                    }
                }
            } catch (IOException x) {
                Log.w(TAG, "pipe: " + x.getMessage());
            } finally {
                synchronized (v) {
                    Udf.release(v.fs, e.ino);
                }
            }
        }, "udf26-pipe").start();
        return write ? p[1] : p[0];
    }

    @Override
    public AssetFileDescriptor openDocumentThumbnail(String id, Point size, CancellationSignal signal)
            throws FileNotFoundException {
        throw new FileNotFoundException("no thumbnails");
    }
}
