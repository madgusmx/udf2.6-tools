package net.cdrecord.udf26;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.ClipData;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.database.Cursor;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;
import android.text.format.Formatter;
import android.util.Log;
import android.view.View;
import android.view.ViewGroup;
import android.widget.AdapterView;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.EditText;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.Spinner;
import android.widget.TextView;

import java.io.File;
import java.io.InputStream;
import java.io.OutputStream;
import java.text.DateFormat;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Date;
import java.util.List;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/** The volumes (discs on USB drives, image files) and their folders, with copy in and out. */
public class MainActivity extends Activity {
    private static final String TAG = "udf26";
    private static final String ACTION_PERMISSION = "net.cdrecord.udf26.USB_PERMISSION";
    private static final int PICK_IMAGE = 1, PICK_FILES = 2, SAVE_FILE = 3;

    private UsbManager usb;
    private final ExecutorService work = Executors.newSingleThreadExecutor();
    private final List<Volumes.Volume> shown = new ArrayList<>();
    private Volumes.Volume vol;
    private String dir = "";                    /* the folder shown, a path in vol */
    private Volumes.Item[] items = new Volumes.Item[0];
    private Volumes.Item saving;                /* what SAVE_FILE copies out */

    private Spinner volumes;
    private TextView path, status;
    private ArrayAdapter<String> volumeNames, rows;
    private Button add, newFolder, charset, unmount;

    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context c, Intent i) {
            UsbDevice d = i.getParcelableExtra(UsbManager.EXTRA_DEVICE);
            if (d == null)
                return;
            if (UsbManager.ACTION_USB_DEVICE_DETACHED.equals(i.getAction())) {
                Volumes.gone(MainActivity.this, d);
                say(getString(R.string.unplugged));
                refreshVolumes();
            } else if (i.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)) {
                mount(d);
            } else {
                say(getString(R.string.no_permission));
            }
        }
    };

    /* --- the screen --- */

    private Button button(LinearLayout bar, int text, View.OnClickListener l) {
        Button b = new Button(this);
        b.setText(text);
        b.setAllCaps(false);
        b.setOnClickListener(l);
        bar.addView(b);
        return b;
    }

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        usb = (UsbManager) getSystemService(USB_SERVICE);
        Udf.cacheDir(getCacheDir().getAbsolutePath());
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(16, 16, 16, 16);

        LinearLayout bar = new LinearLayout(this);
        HorizontalScrollView scroll = new HorizontalScrollView(this);
        scroll.addView(bar);
        button(bar, R.string.open_image, v -> pickImage());
        add = button(bar, R.string.add_files, v -> pickFiles());
        newFolder = button(bar, R.string.new_folder, v -> askNewFolder());
        charset = button(bar, R.string.charset, v -> askCharset());
        unmount = button(bar, R.string.unmount, v -> unmountShown());
        root.addView(scroll);

        volumes = new Spinner(this);
        volumeNames = new ArrayAdapter<>(this, android.R.layout.simple_spinner_dropdown_item, new ArrayList<>());
        volumes.setAdapter(volumeNames);
        volumes.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
            @Override
            public void onItemSelected(AdapterView<?> p, View v, int pos, long id) {
                if (pos < shown.size() && shown.get(pos) != vol) {
                    vol = shown.get(pos);
                    dir = "";
                    load();
                }
            }

            @Override
            public void onNothingSelected(AdapterView<?> p) {
            }
        });
        root.addView(volumes);

        path = new TextView(this);
        path.setPadding(8, 8, 8, 8);
        root.addView(path);

        ListView list = new ListView(this);
        rows = new ArrayAdapter<>(this, android.R.layout.simple_list_item_1, new ArrayList<>());
        list.setAdapter(rows);
        list.setOnItemClickListener((p, v, pos, id) -> open(pos));
        list.setOnItemLongClickListener((p, v, pos, id) -> {
            menu(pos);
            return true;
        });
        root.addView(list, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));

        status = new TextView(this);
        status.setPadding(8, 8, 8, 8);
        root.addView(status);
        setContentView(root);
        keepClearOfBars(root);

        IntentFilter f = new IntentFilter(ACTION_PERMISSION);
        f.addAction(UsbManager.ACTION_USB_DEVICE_DETACHED);
        if (Build.VERSION.SDK_INT >= 33)
            registerReceiver(receiver, f, Context.RECEIVER_EXPORTED);   /* (DETACHED comes from the system) */
        else
            registerReceiver(receiver, f);
        refreshVolumes();
        lookForDrives();
        testImage();
    }

    @Override
    protected void onNewIntent(Intent i) {
        super.onNewIntent(i);
        setIntent(i);
        lookForDrives();
        testImage();
    }

    @Override
    protected void onDestroy() {
        unregisterReceiver(receiver);
        super.onDestroy();
    }

    /* Back goes up a folder. From Android 13 on (always when targeting 16) the system asks
     * first whether the app wants it (predictive back: onBackPressed is no longer called):
     * a callback registered only while inside a folder; at the top, back leaves the app. */
    private Object backCallback;

    private void up() {
        int s = dir.lastIndexOf('/');
        dir = s < 0 ? "" : dir.substring(0, s);
        load();
    }

    private void backWanted(boolean inFolder) {
        if (Build.VERSION.SDK_INT < 33)
            return;
        android.window.OnBackInvokedDispatcher d = getOnBackInvokedDispatcher();
        if (inFolder && backCallback == null) {
            android.window.OnBackInvokedCallback c = this::up;
            d.registerOnBackInvokedCallback(android.window.OnBackInvokedDispatcher.PRIORITY_DEFAULT, c);
            backCallback = c;
        } else if (!inFolder && backCallback != null) {
            d.unregisterOnBackInvokedCallback((android.window.OnBackInvokedCallback) backCallback);
            backCallback = null;
        }
    }

    @Override
    @SuppressWarnings("deprecation")
    public void onBackPressed() {                       /* (before Android 13) */
        if (vol != null && !dir.isEmpty())
            up();
        else
            super.onBackPressed();
    }

    /* Android 15 on draws the window under the status and navigation bars (16: always, when
     * targeting it): the screen keeps clear of them, and of a display cutout. */
    @SuppressWarnings("deprecation")
    private void keepClearOfBars(final View root) {
        final int pad = root.getPaddingLeft();
        root.setOnApplyWindowInsetsListener((v, in) -> {
            int l, t, r, b;
            if (Build.VERSION.SDK_INT >= 30) {
                android.graphics.Insets i = in.getInsets(android.view.WindowInsets.Type.systemBars()
                                                         | android.view.WindowInsets.Type.displayCutout()
                                                         | android.view.WindowInsets.Type.ime());
                l = i.left; t = i.top; r = i.right; b = i.bottom;
            } else {
                l = in.getSystemWindowInsetLeft(); t = in.getSystemWindowInsetTop();
                r = in.getSystemWindowInsetRight(); b = in.getSystemWindowInsetBottom();
            }
            v.setPadding(pad + l, pad + t, pad + r, pad + b);
            return in;
        });
        root.requestApplyInsets();
    }

    private void say(String s) {
        Log.i(TAG, s);
        runOnUiThread(() -> status.setText(s));
    }

    private void refreshVolumes() {
        runOnUiThread(() -> {
            shown.clear();
            shown.addAll(Volumes.all());
            volumeNames.clear();
            for (Volumes.Volume v : shown)
                volumeNames.add(v.title + " — " + v.kind + (v.writable ? "" : ", " + getString(R.string.read_only)));
            if (!shown.contains(vol)) {
                vol = shown.isEmpty() ? null : shown.get(shown.size() - 1);
                dir = "";
            }
            if (vol != null)
                volumes.setSelection(shown.indexOf(vol));
            load();
        });
    }

    /** The folder shown, again. */
    private void load() {
        final Volumes.Volume v = vol;
        final String d = dir;
        backWanted(v != null && !d.isEmpty());
        boolean w = v != null && v.writable;
        add.setEnabled(w);
        newFolder.setEnabled(w);
        charset.setEnabled(v != null && v.isIso());
        unmount.setEnabled(v != null);
        if (v == null) {
            path.setText(R.string.nothing_mounted);
            rows.clear();
            items = new Volumes.Item[0];
            return;
        }
        path.setText(v.title + "  /" + d);
        work.execute(() -> {
            Volumes.Item[] got = Volumes.list(v, d);
            long[] st;
            synchronized (v) {
                st = Udf.statfs(v.fs);
            }
            final String free = st == null || !v.writable ? ""
                    : getString(R.string.free, Formatter.formatFileSize(this, st[0] * st[2]));
            final Volumes.Item[] shownItems = got == null ? new Volumes.Item[0] : got;
            Arrays.sort(shownItems, (a, b) -> a.isDirectory() != b.isDirectory() ? (a.isDirectory() ? -1 : 1)
                                                                                  : a.name.compareToIgnoreCase(b.name));
            runOnUiThread(() -> {
                if (v != vol || !d.equals(dir) || Volumes.get(v.id) != v)
                    return;                     /* (another folder by now, or unmounted) */
                items = shownItems;
                rows.clear();
                DateFormat df = DateFormat.getDateTimeInstance(DateFormat.SHORT, DateFormat.SHORT);
                for (Volumes.Item x : shownItems) {
                    String link = x.link == null ? "" : "  → " + x.link + (x.target == null ? "  ✗" : "");
                    String icon = x.link != null ? "🔗  " : x.isDirectory() ? "📁  " : "📄  ";
                    rows.add(icon + x.name + link + (x.isDirectory() || x.target == null ? ""
                             : "\n      " + Formatter.formatFileSize(this, x.target.size) + "   "
                               + df.format(new Date(x.target.mtime * 1000))));
                }
                if (got == null)
                    say(getString(R.string.cannot_list));
                else
                    status.setText(getString(R.string.items, shownItems.length) + free);
            });
        });
    }

    /* --- drives --- */

    private void lookForDrives() {
        int n = 0;
        for (UsbDevice d : usb.getDeviceList().values()) {
            if (UsbDrive.massStorage(d) == null || Volumes.get(Volumes.usbId(d)) != null)
                continue;
            n++;
            if (usb.hasPermission(d)) {
                mount(d);
                continue;
            }
            Intent i = new Intent(ACTION_PERMISSION).setPackage(getPackageName());
            int flags = Build.VERSION.SDK_INT >= 31 ? PendingIntent.FLAG_MUTABLE : 0;
            usb.requestPermission(d, PendingIntent.getBroadcast(this, 0, i, flags));
        }
        if (n == 0 && Volumes.all().isEmpty())
            say(getString(R.string.plug_drive));
    }

    private void mount(final UsbDevice d) {
        String p = getIntent().getStringExtra("pass");                 /* (tests) */
        mount(d, p == null ? null : p.toCharArray());
    }

    /** (java.util.function is Android 7 on; the app runs from 5.0) */
    private interface WithPass {
        void accept(char[] pass);
    }

    /** Asks for the passphrase of an encrypted disc or image, then runs AGAIN with it. */
    private void askPassphrase(String title, boolean wrong, final WithPass again) {
        runOnUiThread(() -> {
            final EditText pass = new EditText(this);
            pass.setInputType(android.text.InputType.TYPE_CLASS_TEXT
                              | android.text.InputType.TYPE_TEXT_VARIATION_PASSWORD);
            new AlertDialog.Builder(this).setTitle(title)
                    .setMessage(wrong ? R.string.pass_wrong : R.string.pass_ask).setView(pass)
                    .setPositiveButton(android.R.string.ok, (dl, w) -> {
                        android.text.Editable e = pass.getText();
                        char[] c = new char[e.length()];
                        e.getChars(0, c.length, c, 0);
                        e.clear();
                        again.accept(c);
                    }).setNegativeButton(android.R.string.cancel, null).show();
        });
    }

    private void mount(final UsbDevice d, final char[] pass) {
        say(getString(R.string.reading_disc));
        work.execute(() -> {
            try {
                Udf.maxTransfer(getIntent().getIntExtra("xferkb", 0));     /* (tests) */
                if (pass != null) {
                    say(getString(R.string.unlocking));
                    Udf.passphrase(pass);
                }
                Volumes.Volume v = Volumes.mountUsb(this, usb, d, Udf.CS_AUTO);
                vol = v;
                dir = "";
                say(getString(R.string.mounted, v.title, v.kind));
                refreshVolumes();
                if (getIntent().getBooleanExtra("write", false))
                    SelfTest.write(v);
                if (getIntent().getBooleanExtra("links", false))
                    SelfTest.links(v);
                if (getIntent().getBooleanExtra("tree", false))
                    SelfTest.tree(v);
                if (getIntent().getBooleanExtra("unmount", false))
                    Volumes.unmount(this, v);
            } catch (Volumes.Locked e) {
                say(getString(R.string.cannot_mount, e.getMessage() + " " + Udf.cryptWhy()));
                getIntent().removeExtra("pass");
                askPassphrase(getString(R.string.encrypted_disc), e.wrong, c -> mount(d, c));
            } catch (Exception e) {
                say(getString(R.string.cannot_mount, e.getMessage()));
                Log.w(TAG, e);
            }
        });
    }

    private void unmountShown() {
        final Volumes.Volume v = vol;
        if (v == null)
            return;
        say(getString(R.string.unmounting));
        work.execute(() -> {
            int err = Volumes.unmount(this, v);
            say(err < 0 ? getString(R.string.unmount_failed, Udf.error(err)) : getString(R.string.unmounted));
            refreshVolumes();
        });
    }

    /* --- images --- */

    private void pickImage() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*");
        startActivityForResult(i, PICK_IMAGE);
    }

    /** Tests: an image in the app's own files, named by the extra "image" (it is mounted and listed). */
    private void testImage() {
        final String name = getIntent().getStringExtra("image");
        if (name == null)
            return;
        getIntent().removeExtra("image");
        final File f = new File(getFilesDir(), name);
        final boolean rw = getIntent().getBooleanExtra("rw", false);
        work.execute(() -> {
            try {
                ParcelFileDescriptor pfd = ParcelFileDescriptor.open(f, rw ? ParcelFileDescriptor.MODE_READ_WRITE
                                                                           : ParcelFileDescriptor.MODE_READ_ONLY);
                String p = getIntent().getStringExtra("pass");
                if (p != null) {
                    long t0 = System.nanoTime();
                    Udf.passphrase(p.toCharArray());
                    Log.i(TAG, "unlock: passphrase given");
                    getIntent().putExtra("t0", t0);
                }
                Volumes.Volume v = Volumes.mountImage(this, pfd, name, rw, Udf.CS_AUTO);
                long t0 = getIntent().getLongExtra("t0", 0);
                if (t0 != 0)
                    Log.i(TAG, String.format("unlock: mounted in %.1f s (key derivation included)",
                                             (System.nanoTime() - t0) / 1e9));
                vol = v;
                dir = "";
                refreshVolumes();
                if (getIntent().getBooleanExtra("write", false))
                    SelfTest.write(v);
                SelfTest.tree(v);
                if (getIntent().getBooleanExtra("links", false)) {
                    SelfTest.links(v);
                    SelfTest.tree(v);
                }
                if (getIntent().getBooleanExtra("unmount", false))
                    Volumes.unmount(this, v);
            } catch (Volumes.Locked e) {
                Log.i(TAG, "unlock: " + (e.wrong ? "WRONG" : "NEEDED") + " " + Udf.cryptWhy());
                say(getString(R.string.cannot_mount, e.getMessage()));
            } catch (Exception e) {
                say(getString(R.string.cannot_mount, e.getMessage()));
            }
        });
    }

    private String displayName(Uri u) {
        try (Cursor c = getContentResolver().query(u, new String[] { OpenableColumns.DISPLAY_NAME }, null, null,
                                                   null)) {
            if (c != null && c.moveToFirst())
                return c.getString(0);
        } catch (Exception e) {
            /* fall through */
        }
        String s = u.getLastPathSegment();
        return s == null ? "?" : s.substring(s.lastIndexOf('/') + 1);
    }

    private void mountImage(final Uri u) {
        mountImage(u, null);
    }

    private void mountImage(final Uri u, final char[] pass) {
        final String name = displayName(u);
        say(getString(R.string.reading_image, name));
        work.execute(() -> {
            ParcelFileDescriptor pfd;
            boolean rw = true;
            try {
                try {
                    pfd = getContentResolver().openFileDescriptor(u, "rw");
                } catch (Exception e) {
                    rw = false;
                    pfd = getContentResolver().openFileDescriptor(u, "r");
                }
                if (pass != null) {
                    say(getString(R.string.unlocking));
                    Udf.passphrase(pass);
                }
                Volumes.Volume v = Volumes.mountImage(this, pfd, name, rw, Udf.CS_AUTO);
                vol = v;
                dir = "";
                say(getString(R.string.mounted, v.title, v.kind));
                refreshVolumes();
            } catch (Volumes.Locked e) {
                say(getString(R.string.cannot_mount, e.getMessage()));
                askPassphrase(name, e.wrong, c -> mountImage(u, c));
            } catch (Exception e) {
                say(getString(R.string.cannot_mount, e.getMessage()));
            }
        });
    }

    /* --- folders and files --- */

    private String pathOf(Volumes.Item x) {
        return dir.isEmpty() ? x.name : dir + "/" + x.name;
    }

    private void open(int pos) {
        if (pos >= items.length)
            return;
        Volumes.Item x = items[pos];
        if (x.target == null) {
            say(getString(R.string.broken_link, x.link));
            return;
        }
        if (x.isDirectory()) {
            dir = pathOf(x);
            load();
            return;
        }
        Uri u = Volumes.uri(vol, pathOf(x));
        Intent i = new Intent(Intent.ACTION_VIEW).setDataAndType(u, getContentResolver().getType(u))
                .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        try {
            startActivity(Intent.createChooser(i, x.name));
        } catch (Exception e) {
            say(getString(R.string.no_app));
        }
    }

    private void menu(final int pos) {
        if (pos >= items.length)
            return;
        final Volumes.Item x = items[pos];
        List<String> l = new ArrayList<>();
        if (x.target != null && !x.isDirectory())
            l.add(getString(R.string.copy_out));
        if (vol.writable) {
            l.add(getString(R.string.rename));
            l.add(getString(R.string.delete));
        }
        if (l.isEmpty())
            return;
        final String[] it = l.toArray(new String[0]);
        new AlertDialog.Builder(this).setTitle(x.name).setItems(it, (d, which) -> {
            String s = it[which];
            if (s.equals(getString(R.string.copy_out)))
                saveAs(x);
            else if (s.equals(getString(R.string.rename)))
                askRename(x);
            else
                askDelete(x);
        }).show();
    }

    private void saveAs(Volumes.Item x) {
        saving = x;
        Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE)
                .setType("*/*").putExtra(Intent.EXTRA_TITLE, x.name);
        startActivityForResult(i, SAVE_FILE);
    }

    private void copyOut(final Volumes.Item x, final Uri to) {
        final Volumes.Volume v = vol;
        final long ino = x.target.ino;
        work.execute(() -> {
            byte[] b = new byte[1 << 20];
            long off = 0, t0 = System.nanoTime();
            synchronized (v) {
                Udf.open(v.fs, ino);
            }
            try (OutputStream out = getContentResolver().openOutputStream(to)) {
                while (true) {
                    int n;
                    synchronized (v) {
                        n = Udf.read(v.fs, ino, b, off, b.length);
                    }
                    if (n < 0)
                        throw new java.io.IOException(Udf.error(n));
                    if (n == 0)
                        break;
                    out.write(b, 0, n);
                    off += n;
                    say(getString(R.string.copying, x.name, Formatter.formatFileSize(this, off)));
                }
                say(getString(R.string.copied, x.name, speed(off, t0)));
            } catch (Exception e) {
                say(getString(R.string.copy_failed, x.name, e.getMessage()));
            } finally {
                synchronized (v) {
                    Udf.release(v.fs, ino);
                }
            }
        });
    }

    private String speed(long bytes, long t0) {
        double s = (System.nanoTime() - t0) / 1e9;
        return Formatter.formatFileSize(this, bytes) + String.format(", %.1f s, %.1f MB/s", s, bytes / 1e6 / s);
    }

    private void pickFiles() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*")
                .putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
        startActivityForResult(i, PICK_FILES);
    }

    private void copyIn(final List<Uri> from) {
        final Volumes.Volume v = vol;
        final String d = dir;
        work.execute(() -> {
            byte[] b = new byte[1 << 20];
            long total = 0, t0 = System.nanoTime();
            int done = 0;
            for (Uri u : from) {
                String name = displayName(u);
                Udf.Entry f;
                synchronized (v) {
                    long ino = Volumes.dirIno(v, d);
                    f = ino < 0 || Udf.find(v.fs, ino, name) != null ? null : Udf.createFile(v.fs, ino, name);
                }
                if (f == null) {
                    say(getString(R.string.cannot_create, name));
                    continue;
                }
                synchronized (v) {
                    Udf.open(v.fs, f.ino);
                }
                try (InputStream in = getContentResolver().openInputStream(u)) {
                    long off = 0;
                    int n;
                    while ((n = in.read(b)) > 0) {
                        int r;
                        synchronized (v) {
                            r = Udf.write(v.fs, f.ino, b, off, n);
                        }
                        if (r != n)
                            throw new java.io.IOException(r < 0 ? Udf.error(r) : "short write");
                        off += n;
                        total += n;
                        say(getString(R.string.copying, name, Formatter.formatFileSize(this, off)));
                    }
                    done++;
                } catch (Exception e) {
                    say(getString(R.string.copy_failed, name, e.getMessage()));
                } finally {
                    synchronized (v) {
                        Udf.release(v.fs, f.ino);
                    }
                }
            }
            say(getString(R.string.writing_disc));
            int err;
            synchronized (v) {
                err = Udf.sync(v.fs);
            }
            say(err < 0 ? getString(R.string.copy_failed, "", Udf.error(err))
                        : getString(R.string.copied_n, done, speed(total, t0)));
            runOnUiThread(this::load);
        });
    }

    private void askNewFolder() {
        final EditText name = new EditText(this);
        new AlertDialog.Builder(this).setTitle(R.string.new_folder).setView(name)
                .setPositiveButton(android.R.string.ok, (d, w) -> {
                    final String n = name.getText().toString().trim();
                    final Volumes.Volume v = vol;
                    final String p = dir;
                    if (n.isEmpty() || v == null)
                        return;
                    work.execute(() -> {
                        Udf.Entry e;
                        synchronized (v) {
                            long ino = Volumes.dirIno(v, p);
                            e = ino < 0 ? null : Udf.mkdir(v.fs, ino, n);
                        }
                        if (e == null)
                            say(getString(R.string.cannot_create, n));
                        runOnUiThread(this::load);
                    });
                }).setNegativeButton(android.R.string.cancel, null).show();
    }

    private void askRename(final Volumes.Item x) {
        final EditText name = new EditText(this);
        name.setText(x.name);
        new AlertDialog.Builder(this).setTitle(R.string.rename).setView(name)
                .setPositiveButton(android.R.string.ok, (d, w) -> {
                    final String n = name.getText().toString().trim();
                    final Volumes.Volume v = vol;
                    final String p = dir;
                    work.execute(() -> {
                        int err;
                        synchronized (v) {
                            long ino = Volumes.dirIno(v, p);
                            err = ino < 0 ? -2 : Udf.rename(v.fs, ino, x.name, ino, n);
                        }
                        if (err < 0)
                            say(Udf.error(err));
                        runOnUiThread(this::load);
                    });
                }).setNegativeButton(android.R.string.cancel, null).show();
    }

    private void askDelete(final Volumes.Item x) {
        new AlertDialog.Builder(this).setTitle(x.name).setMessage(R.string.delete_ask)
                .setPositiveButton(R.string.delete, (d, w) -> {
                    final Volumes.Volume v = vol;
                    final String p = dir;
                    work.execute(() -> {
                        int err = Volumes.delete(v, p, x.name);
                        if (err < 0)
                            say(Udf.error(err));
                        runOnUiThread(this::load);
                    });
                }).setNegativeButton(android.R.string.cancel, null).show();
    }

    private void askCharset() {
        final Volumes.Volume v = vol;
        if (v == null)
            return;
        new AlertDialog.Builder(this).setTitle(R.string.charset)
                .setSingleChoiceItems(Udf.CHARSET_NAMES, v.charset, (d, which) -> {
                    d.dismiss();
                    work.execute(() -> {
                        Volumes.setCharset(this, v, which);
                        runOnUiThread(this::load);
                    });
                }).show();
    }

    @Override
    protected void onActivityResult(int req, int result, Intent data) {
        super.onActivityResult(req, result, data);
        if (result != RESULT_OK || data == null)
            return;
        if (req == PICK_IMAGE && data.getData() != null) {
            mountImage(data.getData());
        } else if (req == PICK_FILES) {
            List<Uri> l = new ArrayList<>();
            ClipData c = data.getClipData();
            if (c != null)
                for (int i = 0; i < c.getItemCount(); i++)
                    l.add(c.getItemAt(i).getUri());
            else if (data.getData() != null)
                l.add(data.getData());
            if (!l.isEmpty())
                copyIn(l);
        } else if (req == SAVE_FILE && data.getData() != null && saving != null) {
            copyOut(saving, data.getData());
        }
    }
}
