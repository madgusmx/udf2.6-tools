package net.cdrecord.udf26;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.ClipData;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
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
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.Spinner;
import android.widget.TextView;

import java.io.File;
import java.io.IOException;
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
    private static final int PICK_IMAGE = 1, PICK_FILES = 2, SAVE_FILE = 3, NEW_IMAGE = 4, PICK_FOLDER = 5, TO_PHONE = 6;

    private UsbManager usb;
    /* One worker for the whole app, not one per activity: Android recreates the
     * activity (a rotation, a new screen size) while a format or a write is
     * still running, and two jobs must never talk to the drive at once. */
    private static final ExecutorService work = Executors.newSingleThreadExecutor();
    private static final String[] TEST_EXTRAS = { "format", "label", "fmtpass", "pass", "write", "links",
        "tree", "close", "unmount", "repair", "monlog", "xferkb", "formatimage", "sizemb", "image", "rw" };
    private final List<Volumes.Volume> shown = new ArrayList<>();
    private Volumes.Volume vol;
    private String dir = "";                    /* the folder shown, a path in vol */
    private Volumes.Item[] items = new Volumes.Item[0];
    private Volumes.Item saving;                /* what SAVE_FILE copies out */

    private Spinner volumes;
    private TextView path, status, activity;
    /* the activity line: what the volume shown (or the one being unmounted) still has to write */
    private final java.util.concurrent.ScheduledExecutorService ticker =
            Executors.newSingleThreadScheduledExecutor();
    private volatile Volumes.Volume leaving;
    private Volumes.Volume ticked;
    private long lastWritten, lastVerified, lastTick, verifyBase;
    private double rate, vrate;                 /* bytes per second written, read back; smoothed */
    private ArrayAdapter<String> volumeNames, rows;
    private final Picks picks = new Picks(this::picked);
    private android.widget.ImageButton pCopy, pMove, pRename, pDelete, pClear;
    private Button unmount, unlock;
    private Flow bar;
    private boolean canCharset, canFormat;      /* the menu's Names and Format */
    private android.widget.ImageButton upButton, add, addFolder, newFolder;
    private final Runnable writeChanged = () -> runOnUiThread(this::writeChanged);
    private UsbDevice lastDrive;                /* the drive last seen: what Format formats */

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

    private Button button(ViewGroup bar, int text, View.OnClickListener l) {
        Button b = new Button(this);
        b.setText(text);
        b.setAllCaps(false);
        b.setOnClickListener(l);
        bar.addView(b);
        return b;
    }

    /** A button with an icon; its name for accessibility, and shown on a long press. */
    private android.widget.ImageButton icon(ViewGroup bar, int drawable, int name, View.OnClickListener l) {
        android.widget.ImageButton b = new android.widget.ImageButton(this) {
            @Override
            public void setEnabled(boolean on) {
                super.setEnabled(on);
                setImageAlpha(on ? 255 : 90);   /* (an icon shows no grey by itself) */
            }
        };
        b.setImageResource(drawable);
        b.setContentDescription(getString(name));
        if (Build.VERSION.SDK_INT >= 26)
            b.setTooltipText(getString(name));
        b.setOnClickListener(l);
        bar.addView(b);
        return b;
    }

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        if (state != null)                      /* recreated: the tests already ran (or run) */
            for (String k : TEST_EXTRAS)
                getIntent().removeExtra(k);
        usb = (UsbManager) getSystemService(USB_SERVICE);
        Udf.cacheDir(getCacheDir().getAbsolutePath());
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(16, 16, 16, 16);

        /* the buttons used most; the others in the menu (⋮); rows enough for them */
        bar = new Flow(this);
        upButton = icon(bar, R.drawable.ic_up, R.string.up, v -> {
            if (!dir.isEmpty())
                up();
        });
        button(bar, R.string.open_image, v -> pickImage());
        add = icon(bar, R.drawable.ic_add_files, R.string.add_files, v -> pickFiles());
        addFolder = icon(bar, R.drawable.ic_add_folder, R.string.add_folder, v -> pickFolder());
        newFolder = icon(bar, R.drawable.ic_new_folder, R.string.new_folder, v -> askNewFolder());
        /* what was picked (a long press on a row): shown only then */
        pCopy = icon(bar, R.drawable.ic_copy_phone, R.string.copy_to_phone, v -> toPhone(false));
        pMove = icon(bar, R.drawable.ic_move_phone, R.string.move_to_phone, v -> toPhone(true));
        pRename = icon(bar, R.drawable.ic_rename, R.string.rename, v -> {
            List<Volumes.Item> l = pickedItems();
            if (l.size() == 1)
                askRename(l.get(0));
        });
        pDelete = icon(bar, R.drawable.ic_delete, R.string.delete, v -> askDelete(pickedItems()));
        pClear = icon(bar, R.drawable.ic_clear, R.string.pick_none, v -> picks.clear());
        unmount = button(bar, R.string.unmount, v -> unmountShown());
        Network.addButton(this, bar);
        unlock = button(bar, R.string.unlock, v -> askUnlock());
        unlock.setVisibility(View.GONE);
        root.addView(bar);
        bar.setVisibility(barHidden(this) ? View.GONE : View.VISIBLE);
        picked();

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
        rows = picks.adapter(this);
        list.setAdapter(rows);
        list.setOnItemClickListener((p, v, pos, id) -> {
            if (picks.any())
                picks.toggle(pos);
            else
                open(pos);
        });
        list.setOnItemLongClickListener((p, v, pos, id) -> {
            picks.toggle(pos);
            return true;
        });
        root.addView(list, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));

        activity = new TextView(this);
        activity.setPadding(8, 8, 8, 0);
        activity.setVisibility(View.GONE);
        root.addView(activity);
        status = new TextView(this);
        status.setPadding(8, 8, 8, 8);
        root.addView(status);
        ticker.scheduleWithFixedDelay(this::tick, 1, 1, java.util.concurrent.TimeUnit.SECONDS);
        setContentView(root);
        keepClearOfBars(root);

        IntentFilter f = new IntentFilter(ACTION_PERMISSION);
        f.addAction(UsbManager.ACTION_USB_DEVICE_DETACHED);
        if (Build.VERSION.SDK_INT >= 33)
            registerReceiver(receiver, f, Context.RECEIVER_EXPORTED);   /* (DETACHED comes from the system) */
        else
            registerReceiver(receiver, f);
        refreshVolumes();
        Write.start(this, writeChanged);
        writeChanged();
        lookForDrives();
        testImage();
    }

    /* --- the menu (⋮): what is used less; hiding the buttons --- */

    private static final int M_NEW_IMAGE = 1, M_FORMAT = 2, M_NAMES = 3, M_ADVANCED = 4, M_BAR = 5;

    static boolean barHidden(android.content.Context c) {
        return c.getSharedPreferences("ui", MODE_PRIVATE).getBoolean("barHidden", false);
    }

    /** Hides or shows a screen's buttons (kept for the next time). */
    static void toggleBar(Activity a, View bar) {
        boolean hide = !barHidden(a);
        a.getSharedPreferences("ui", MODE_PRIVATE).edit().putBoolean("barHidden", hide).apply();
        bar.setVisibility(hide ? View.GONE : View.VISIBLE);
        a.invalidateOptionsMenu();
    }

    @Override
    public boolean onCreateOptionsMenu(android.view.Menu m) {
        m.add(0, M_NEW_IMAGE, 0, R.string.new_image);
        m.add(0, M_FORMAT, 0, R.string.format);
        m.add(0, M_NAMES, 0, R.string.charset);
        m.add(0, M_ADVANCED, 0, R.string.adv_title);
        m.add(0, M_BAR, 0, R.string.hide_buttons);
        return true;
    }

    @Override
    public boolean onPrepareOptionsMenu(android.view.Menu m) {
        m.findItem(M_FORMAT).setEnabled(canFormat);
        m.findItem(M_NAMES).setEnabled(canCharset);
        m.findItem(M_BAR).setTitle(barHidden(this) ? R.string.show_buttons : R.string.hide_buttons);
        return true;
    }

    @Override
    public boolean onOptionsItemSelected(android.view.MenuItem i) {
        switch (i.getItemId()) {
        case M_NEW_IMAGE: askNewImage(); return true;
        case M_FORMAT: askFormat(); return true;
        case M_NAMES: askCharset(); return true;
        case M_ADVANCED: Advanced.show(this, vol != null ? vol.mediaId : null, null); return true;
        case M_BAR: toggleBar(this, bar); return true;
        default: return super.onOptionsItemSelected(i);
        }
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
        Write.stop(writeChanged);
        ticker.shutdownNow();
        unregisterReceiver(receiver);
        super.onDestroy();
    }

    /* Back goes up a folder. From Android 13 on (always when targeting 16) the system asks
     * first whether the app wants it (predictive back: onBackPressed is no longer called):
     * a callback registered only while inside a folder; at the top, back leaves the app. */
    private Object backCallback;

    private void up() {
        if (picks.any()) {
            picks.clear();
            return;
        }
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
        if (picks.any() || (vol != null && !dir.isEmpty()))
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
        picks.clear();
        backWanted(v != null && !d.isEmpty());
        upButton.setEnabled(v != null && !d.isEmpty());
        boolean w = v != null && v.writable;
        add.setEnabled(w);
        addFolder.setEnabled(w);
        newFolder.setEnabled(w);
        canCharset = v != null && v.isIso();
        unmount.setEnabled(v != null);
        canFormat = lastDrive != null;
        invalidateOptionsMenu();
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
        lastDrive = d;
        runOnUiThread(() -> {
            canFormat = true;
            invalidateOptionsMenu();
        });
        if (getIntent().getBooleanExtra("format", false)) {           /* (tests) */
            getIntent().removeExtra("format");
            String fp = getIntent().getStringExtra("fmtpass");
            formatDrive(d, getIntent().getStringExtra("label"), fp == null ? null : fp.toCharArray());
            return;
        }
        String p = getIntent().getStringExtra("pass");                 /* (tests) */
        mount(d, p == null ? null : p.toCharArray());
    }

    /* Android 13 and later: the notification that keeps udf26 running while a disc is mounted
     * (KeepAlive) needs this permission to be seen; the service runs without it. Asked once. */
    private void askNotifications() {
        if (Build.VERSION.SDK_INT < 33 ||
            checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS) == PackageManager.PERMISSION_GRANTED)
            return;
        android.content.SharedPreferences p = getSharedPreferences("asked", MODE_PRIVATE);
        if (p.getBoolean("notifications", false))
            return;
        p.edit().putBoolean("notifications", true).apply();
        runOnUiThread(() -> requestPermissions(new String[] { android.Manifest.permission.POST_NOTIFICATIONS }, 7));
    }

    /* --- formatting --- */

    /** Asks what the new volume is called and whether it is encrypted, then formats the drive. */
    /* --- writing: free outside Google Play; there, a one-time purchase (Write) --- */

    private void writeChanged() {
        boolean locked = Write.sold() && !Write.unlocked(this);
        unlock.setVisibility(locked ? View.VISIBLE : View.GONE);
        if (locked)
            return;
        /* just bought: a disc mounted read-only because of it is mounted again, writable */
        for (final Volumes.Volume v : Volumes.all()) {
            if (!v.forSale)
                continue;
            if (v.drive == null) {
                say(getString(R.string.unlocked_reopen));
                continue;
            }
            work.execute(() -> {
                Volumes.unmount(this, v);
                runOnUiThread(() -> {
                    refreshVolumes();
                    lookForDrives();
                });
            });
        }
    }

    private void askUnlock() {
        String p = Write.price();
        new AlertDialog.Builder(this).setTitle(R.string.unlock_title)
                .setMessage(R.string.unlock_why)
                .setPositiveButton(p == null ? getString(R.string.unlock_buy) : getString(R.string.unlock_buy_price, p),
                                   (x, y) -> {
                                       if (Write.price() == null)
                                           say(getString(R.string.store_wait));
                                       Write.buy(this);
                                   })
                .setNegativeButton(R.string.not_now, null).show();
    }

    private void askFormat() {
        final UsbDevice d = lastDrive;
        if (d == null)
            return;
        if (!Write.unlocked(this)) {
            askUnlock();
            return;
        }
        final String name = d.getProductName() != null ? d.getProductName() : d.getDeviceName();
        work.execute(() -> {                    /* the disc's media ID: its settings (Advanced) */
            final String media = Volumes.mediaIdOf(this, usb, d);
            runOnUiThread(() -> askFormatting(R.string.format_title, getString(R.string.format_warning, name), false,
                                              media, (label, pass, mb) -> formatDrive(d, label, pass)));
        });
    }

    /** What the format dialog asked: the label ("" for none), PASS (null: not encrypted), the size. */
    private interface FormatChoice {
        void go(String label, char[] pass, int mb);
    }

    /** The format dialog, for a disc or (SIZE) a new image. */
    private void askFormatting(int title, String message, boolean size, String media, final FormatChoice then) {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(48, 16, 48, 0);
        final EditText label = new EditText(this);
        label.setHint(R.string.format_label);
        label.setSingleLine(true);
        box.addView(label);
        if (size) {
            TextView sz = new TextView(this);
            sz.setText(R.string.new_image_size);
            sz.setPadding(0, 16, 0, 0);
            box.addView(sz);
        }
        final EditText mb = new EditText(this);
        mb.setHint(R.string.new_image_size);
        mb.setText("512");
        mb.setInputType(android.text.InputType.TYPE_CLASS_NUMBER);
        mb.setVisibility(size ? View.VISIBLE : View.GONE);
        box.addView(mb);
        final android.widget.CheckBox enc = new android.widget.CheckBox(this);
        enc.setText(R.string.format_encrypt);
        box.addView(enc);
        final EditText p1 = new EditText(this), p2 = new EditText(this);
        for (EditText e : new EditText[] { p1, p2 }) {
            e.setInputType(android.text.InputType.TYPE_CLASS_TEXT
                           | android.text.InputType.TYPE_TEXT_VARIATION_PASSWORD);
            e.setVisibility(View.GONE);
            box.addView(e);
        }
        p1.setHint(R.string.format_pass);
        p2.setHint(R.string.format_pass_again);
        String adv = Advanced.formatSummary(this, media, size);    /* what Advanced Settings change */
        if (adv != null) {
            TextView a = new TextView(this);
            a.setText(adv);
            a.setPadding(0, 16, 0, 0);
            box.addView(a);
        }
        final TextView note = new TextView(this);
        note.setText(R.string.format_encrypt_note);
        note.setVisibility(View.GONE);
        box.addView(note);
        enc.setOnCheckedChangeListener((b, on) -> {
            int vis = on ? View.VISIBLE : View.GONE;
            p1.setVisibility(vis);
            p2.setVisibility(vis);
            note.setVisibility(vis);
        });
        label.setText(Advanced.label(this, media));             /* what Advanced Settings start with */
        enc.setChecked(Advanced.encrypt(this, media));
        new AlertDialog.Builder(this).setTitle(title)
                .setMessage(message).setView(box)
                .setPositiveButton(R.string.format, (dl, w) -> {
                    int megs = 0;
                    if (size) {
                        try {
                            megs = Integer.parseInt(mb.getText().toString().trim());
                        } catch (NumberFormatException e) {
                            megs = 0;
                        }
                        if (megs < 1 || megs > 65536) {
                            say(getString(R.string.new_image_bad_size));
                            return;
                        }
                    }
                    char[] pass = null;
                    if (enc.isChecked()) {
                        android.text.Editable a = p1.getText(), b = p2.getText();
                        if (a.length() == 0 || !a.toString().equals(b.toString())) {
                            int why = a.length() == 0 ? R.string.format_no_pass : R.string.format_pass_differ;
                            a.clear();
                            b.clear();
                            say(getString(why));
                            return;
                        }
                        pass = new char[a.length()];
                        a.getChars(0, pass.length, pass, 0);
                        a.clear();
                        b.clear();
                    }
                    then.go(label.getText().toString().trim(), pass, megs);
                }).setNegativeButton(android.R.string.cancel, null).show();
    }

    /* --- a new image: a file formatted as UDF, opened like a disc (for anyone without a drive) --- */

    private String newLabel;
    private char[] newPass;
    private int newMb;

    private void askNewImage() {
        if (!Write.unlocked(this)) {
            askUnlock();
            return;
        }
        askFormatting(R.string.new_image_title, getString(R.string.new_image_msg), true, null, (label, pass, mb) -> {
            newLabel = label;
            newPass = pass;
            newMb = mb;
            Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE)
                    .setType("application/octet-stream")
                    .putExtra(Intent.EXTRA_TITLE, (label.isEmpty() ? "udf26" : label) + ".udf");
            startActivityForResult(i, NEW_IMAGE);
        });
    }

    private void createImage(final Uri u) {
        final String label = newLabel;
        final char[] pass = newPass;
        final long bytes = (long) newMb << 20;
        newPass = null;
        final String name = displayName(u);
        say(getString(R.string.creating_image, name));
        work.execute(() -> {
            char[] again = pass == null ? null : pass.clone();      /* (formatting wipes PASS) */
            try (ParcelFileDescriptor pfd = getContentResolver().openFileDescriptor(u, "rw")) {
                android.system.Os.ftruncate(pfd.getFileDescriptor(), bytes);
                Udf.Result r = Volumes.formatImage(this, pfd, label.isEmpty() ? null : label, pass);
                Log.i(TAG, "new image: status " + r.status);
                if (r.status != 0) {
                    say(getString(R.string.format_failed, lastLine(r.said)));
                    showSaid(r.said);
                    if (again != null)
                        java.util.Arrays.fill(again, '\0');
                    return;
                }
            } catch (Exception e) {
                say(getString(R.string.format_failed, e.getMessage()));
                if (again != null)
                    java.util.Arrays.fill(again, '\0');
                return;
            }
            mountImage(u, again);
        });
    }

    /** Formats the disc in D (PASS not null: encrypted), then mounts the new volume. */
    private void formatDrive(final UsbDevice d, final String label, final char[] pass) {
        say(getString(R.string.formatting));
        work.execute(() -> {
            char[] again = pass == null ? null : pass.clone();   /* (Udf.format wipes PASS) */
            long t0 = System.nanoTime();
            try {
                Udf.Result f = Volumes.formatUsb(this, usb, d, label == null || label.isEmpty() ? null : label,
                                                    pass);
                refreshVolumes();
                String last = lastLine(f.said);
                Log.i(TAG, String.format("format: status %d in %.0f s", f.status, (System.nanoTime() - t0) / 1e9));
                if (f.status != 0) {
                    say(getString(R.string.format_failed, last));
                    showSaid(f.said);
                    if (again != null)
                        java.util.Arrays.fill(again, '\0');
                    return;
                }
                say(getString(R.string.formatted));
                mount(d, again);
            } catch (Exception e) {
                if (again != null)
                    java.util.Arrays.fill(again, '\0');
                say(getString(R.string.format_failed, e.getMessage()));
                Log.w(TAG, e);
            }
        });
    }

    /** The disc was not closed cleanly (unplugged, or the app stopped while it wrote). */
    private void offerRepair(final UsbDevice d, final char[] pass) {
        runOnUiThread(() -> new AlertDialog.Builder(this).setTitle(R.string.repair_title)
                .setMessage(R.string.repair_why)
                .setPositiveButton(R.string.repair, (dl, w) -> repairDrive(d, pass))
                .setNegativeButton(R.string.repair_later, (dl, w) -> {
                    if (pass != null)
                        java.util.Arrays.fill(pass, '\0');
                }).show());
    }

    /** Repairs the volume on the disc in D (as fsck.udf26 -y), then mounts it again. */
    private void repairDrive(final UsbDevice d, final char[] pass) {
        say(getString(R.string.repairing));
        work.execute(() -> {
            char[] again = pass == null ? null : pass.clone();
            long t0 = System.nanoTime();
            try {
                Udf.Result r = Volumes.repairUsb(this, usb, d, pass);
                refreshVolumes();
                Log.i(TAG, String.format("repair: status %d in %.0f s", r.status, (System.nanoTime() - t0) / 1e9));
                if (r.status > 1) {
                    say(getString(R.string.repair_failed, lastLine(r.said)));
                    showSaid(r.said);
                    if (again != null)
                        java.util.Arrays.fill(again, '\0');
                    return;
                }
                say(getString(r.status == 1 ? R.string.repaired : R.string.repair_clean));
                mount(d, again);
            } catch (Exception e) {
                if (again != null)
                    java.util.Arrays.fill(again, '\0');
                say(getString(R.string.repair_failed, e.getMessage()));
                Log.w(TAG, e);
            }
        });
    }

    private static String lastLine(String s) {
        String t = s.trim();
        int i = t.lastIndexOf('\n');
        return i < 0 ? t : t.substring(i + 1);
    }

    private void showSaid(final String said) {
        runOnUiThread(() -> new AlertDialog.Builder(this).setTitle(R.string.format_title).setMessage(said)
                .setPositiveButton(android.R.string.ok, null).show());
    }

    /** (java.util.function is Android 7 on; the app runs from 5.0) */
    private interface WithPass {
        void accept(char[] pass);
    }

    /** Asks for the passphrase of an encrypted disc or image, then runs AGAIN with it. */
    private void askPassphrase(String title, boolean wrong, final WithPass again) {
        if (!Write.unlocked(this)) {            /* Google Play: encrypted discs come with the purchase */
            say(getString(R.string.encrypted_paid));
            runOnUiThread(this::askUnlock);
            return;
        }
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
                char[] again = pass == null ? null : pass.clone();     /* (for a repair) */
                Volumes.Volume v = Volumes.mountUsb(this, usb, d, Udf.CS_AUTO);
                vol = v;
                dir = "";
                String own = Advanced.profileLine(this, v.mediaId);     /* settings of its own */
                say(getString(R.string.mounted, v.title, v.kind) + (own != null ? "\n" + own : ""));
                askNotifications();
                refreshVolumes();
                boolean unclean;
                synchronized (v) {
                    unclean = Udf.needsRepair(v.fs);
                }
                if (unclean) {
                    if (getIntent().getBooleanExtra("repair", false)) {     /* (tests) */
                        getIntent().removeExtra("repair");
                        repairDrive(d, again);
                        return;
                    }
                    offerRepair(d, again);
                } else if (again != null) {
                    java.util.Arrays.fill(again, '\0');
                }
                if (getIntent().getBooleanExtra("write", false))
                    SelfTest.write(v);
                if (getIntent().getBooleanExtra("links", false))
                    SelfTest.links(v);
                if (getIntent().getBooleanExtra("tree", false))
                    SelfTest.tree(v);
                if (getIntent().getBooleanExtra("close", false)) {      /* (tests) */
                    synchronized (v) {
                        Log.i(TAG, "close: " + (Udf.canClose(v.fs) ? "the session is closed at unmount"
                                                                     : "nothing to close"));
                        Udf.closeAtUnmount(v.fs, true);
                    }
                }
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
        boolean can;
        synchronized (v) {
            can = Udf.canClose(v.fs);
        }
        int choice = Advanced.close(this, v.mediaId);
        if (!can || choice != Advanced.CLOSE_ASK) {
            unmountShown(v, can && choice == Advanced.CLOSE_ALWAYS);
            return;
        }
        new AlertDialog.Builder(this).setTitle(R.string.close_title).setMessage(R.string.close_why)
                .setPositiveButton(R.string.close_disc, (d, w) -> unmountShown(v, true))
                .setNeutralButton(R.string.unmount_only, (d, w) -> unmountShown(v, false))
                .setNegativeButton(android.R.string.cancel, null).show();
    }

    /** Unmounts V; CLOSE: its session is closed first, so that other systems read the disc. */
    /**
     * The safe unmount: everything waiting is written first (the activity line shows how much is
     * left and when it ends), then the session is closed if asked, and only then is the user told
     * the drive can be unplugged.
     */
    private void unmountShown(final Volumes.Volume v, final boolean close) {
        if (close) {
            synchronized (v) {
                Udf.closeAtUnmount(v.fs, true);
            }
        }
        say(getString(R.string.writing_before_unmount));
        leaving = v;
        work.execute(() -> {
            int err = 0;
            if (v.writable) {
                synchronized (v) {
                    err = Udf.sync(v.fs);
                }
            }
            if (err < 0) {
                leaving = null;
                say(getString(R.string.unmount_failed, Udf.error(err)));
                return;                         /* still mounted: nothing is lost, it can be tried again */
            }
            say(getString(close ? R.string.closing : R.string.unmounting));
            err = Volumes.unmount(this, v);     /* (stops the activity line's questions first) */
            leaving = null;
            final int e = err;
            say(e < 0 ? getString(R.string.unmount_failed, Udf.error(e)) : getString(R.string.unmounted));
            refreshVolumes();
            if (e == 0 && v.drive != null)
                runOnUiThread(() -> new AlertDialog.Builder(this).setTitle(R.string.safe_title)
                        .setMessage(R.string.safe_unplug).setPositiveButton(android.R.string.ok, null).show());
        });
    }

    /* --- the activity line (as udf26top: what is left to write, how fast, when it ends) --- */

    private void tick() {
        try {
            tickOnce();
        } catch (RuntimeException e) {         /* (an exception would end the schedule) */
            Log.w(TAG, "activity line", e);
        }
    }

    private void tickOnce() {
        Volumes.Volume v = leaving != null ? leaving : vol;
        final String text = v == null || !v.writable ? null : describe(v);
        runOnUiThread(() -> {
            activity.setVisibility(text == null ? View.GONE : View.VISIBLE);
            if (text != null)
                activity.setText(text);
        });
    }

    private String describe(Volumes.Volume v) {
        Volumes.Progress p = v.progress();
        if (p == null)
            return null;
        if (getIntent().getBooleanExtra("monlog", false))                  /* (tests) */
            Log.i(TAG, "monitor: pending " + p.pending + " committing " + p.committing + " written " + p.written
                       + " verified " + p.verified + " ram " + p.ramBytes + " spill " + p.spillBytes);
        long now = System.nanoTime();
        if (v != ticked) {
            ticked = v;
            lastWritten = p.written;
            lastVerified = verifyBase = p.verified;
            lastTick = now;
            rate = vrate = 0;
        } else if (now > lastTick) {
            double sec = (now - lastTick) / 1e9;
            double r = (p.written - lastWritten) * (double) p.blockSize / sec;
            double q = (p.verified - lastVerified) * (double) p.blockSize / sec;
            rate = rate == 0 ? r : 0.7 * rate + 0.3 * r;
            vrate = vrate == 0 ? q : 0.7 * vrate + 0.3 * q;
            lastWritten = p.written;
            lastVerified = p.verified;
            lastTick = now;
        }
        if (p.committing == 0)
            verifyBase = p.verified;            /* (the next commit's read-back counts from here) */
        if (p.absent)
            return getString(R.string.act_absent);
        StringBuilder b = new StringBuilder();
        if (p.pending == 0 && p.committing > 0 && p.verify) {
            long left = Math.max(p.committing - (p.verified - verifyBase), 0) * p.blockSize;
            b.append(getString(R.string.act_checking, Formatter.formatShortFileSize(this, left)));
            if (vrate >= 1024)
                b.append(" · ").append(getString(R.string.act_eta, Formatter.formatShortFileSize(this, (long) vrate),
                                                 duration((long) (left / vrate))));
        } else if (p.pending == 0 && p.committing > 0) {
            b.append(getString(R.string.act_finishing));
        } else if (p.pending == 0) {
            b.append(getString(R.string.act_done));
        } else {
            long left = p.pending * p.blockSize;
            b.append(getString(R.string.act_writing, Formatter.formatShortFileSize(this, left)));
            b.append(" · ").append(rate < 1024 ? getString(R.string.act_starting)
                    : getString(R.string.act_eta, Formatter.formatShortFileSize(this, (long) rate),
                                duration((long) (left / rate))));
        }
        if (p.verify && p.verified > 0)
            b.append(" · ").append(getString(R.string.act_verified,
                    Formatter.formatShortFileSize(this, p.verified * p.blockSize), p.verifyErrors));
        if (p.errors > 0)
            b.append(" · ").append(getString(R.string.act_errors, p.errors));
        return b.toString();
    }

    private String duration(long s) {
        if (s < 60)
            return s + " s";
        if (s < 3600)
            return (s / 60) + " min " + (s % 60) + " s";
        return (s / 3600) + " h " + (s % 3600 / 60) + " min";
    }

    /* --- images --- */

    private void pickImage() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*");
        startActivityForResult(i, PICK_IMAGE);
    }

    /** Tests: an image in the app's own files, named by the extra "image" (it is mounted and listed). */
    /** (tests) --es formatimage NAME --ei sizemb N [--es fmtpass P] [--es label L]: a new image. */
    private void testFormatImage() {
        final String name = getIntent().getStringExtra("formatimage");
        if (name == null)
            return;
        getIntent().removeExtra("formatimage");
        final File f = new File(getFilesDir(), name);
        try (java.io.RandomAccessFile r = new java.io.RandomAccessFile(f, "rw")) {
            r.setLength((long) getIntent().getIntExtra("sizemb", 64) << 20);
            String fp = getIntent().getStringExtra("fmtpass");
            try (ParcelFileDescriptor pfd = ParcelFileDescriptor.open(f, ParcelFileDescriptor.MODE_READ_WRITE)) {
                long t0 = System.nanoTime();
                Udf.Result x = Volumes.formatImage(this, pfd, getIntent().getStringExtra("label"),
                                                      fp == null ? null : fp.toCharArray());
                Log.i(TAG, String.format("format: status %d in %.1f s: %s", x.status,
                                         (System.nanoTime() - t0) / 1e9, lastLine(x.said)));
            }
        } catch (IOException e) {
            Log.w(TAG, e);
        }
    }

    private void testImage() {
        testFormatImage();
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
                askNotifications();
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

    /** The icons for what is picked: shown while something is; the bar if it was hidden, too. */
    private void picked() {
        boolean any = picks.any(), w = vol != null && vol.writable;
        int vis = any ? View.VISIBLE : View.GONE;
        for (View b : new View[] { pCopy, pMove, pRename, pDelete, pClear })
            b.setVisibility(vis);
        pMove.setEnabled(w);
        pDelete.setEnabled(w);
        pRename.setEnabled(w && picks.count() == 1);
        if (any)
            bar.setVisibility(View.VISIBLE);
        else if (barHidden(this))
            bar.setVisibility(View.GONE);
        backWanted(any || (vol != null && !dir.isEmpty()));
    }

    private List<Volumes.Item> pickedItems() {
        List<Volumes.Item> l = new ArrayList<>();
        for (int i : picks.all())
            if (i < items.length)
                l.add(items[i]);
        return l;
    }

    private boolean moving;
    private List<Volumes.Item> sending = new ArrayList<>();

    private void toPhone(boolean move) {
        sending = pickedItems();
        if (sending.isEmpty())
            return;
        moving = move;
        startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), TO_PHONE);
    }

    /** XS (files, or folders and all in them) into the phone's folder TREE; moved: then off the
     * disc, each only once all of it came. */
    private void toPhone(final List<Volumes.Item> xs, final Uri tree, final boolean move) {
        final Volumes.Volume v = vol;
        final String d = dir;
        work.execute(() -> {
            byte[] b = new byte[1 << 20];
            long[] bytes = { 0 };
            int[] files = { 0 };
            long t0 = System.nanoTime();
            String at = "";
            try {
                Uri top = PhoneDocs.top(tree);
                for (Volumes.Item x : xs) {
                    at = x.name;
                    if (x.target == null)
                        continue;               /* (a broken link) */
                    toPhone(v, x.target, x.name, top, b, bytes, files);
                    if (move) {
                        int err = Volumes.delete(v, d, x.name);
                        if (err < 0)
                            throw new java.io.IOException(Udf.error(err));
                    }
                }
                if (move) {
                    int err;
                    synchronized (v) {
                        err = Udf.sync(v.fs);
                    }
                    if (err < 0)
                        throw new java.io.IOException(Udf.error(err));
                }
                say(getString(move ? R.string.moved_n : R.string.copied_n, files[0], speed(bytes[0], t0)));
            } catch (Exception e) {
                say(getString(R.string.copy_failed, at, e.getMessage()));
            } finally {
                runOnUiThread(this::load);
            }
        });
    }

    private void toPhone(Volumes.Volume v, Udf.Entry e, String name, Uri parent, byte[] b, long[] bytes, int[] files)
            throws java.io.IOException {
        if (e.isDirectory()) {
            Uri here = PhoneDocs.mkdir(this, parent, name);
            Udf.Entry[] l;
            synchronized (v) {
                l = Udf.entries(v.fs, e.ino);
            }
            if (l != null)
                for (Udf.Entry c : l)
                    toPhone(v, c, c.name, here, b, bytes, files);
            return;
        }
        Uri to = PhoneDocs.file(this, parent, name);
        long off = 0;
        synchronized (v) {
            Udf.open(v.fs, e.ino);
        }
        try (OutputStream out = getContentResolver().openOutputStream(to)) {
            for (;;) {
                int n;
                synchronized (v) {
                    n = Udf.read(v.fs, e.ino, b, off, b.length);
                }
                if (n < 0)
                    throw new java.io.IOException(name + ": " + Udf.error(n));
                if (n == 0)
                    break;
                out.write(b, 0, n);
                off += n;
                bytes[0] += n;
                say(getString(R.string.copying, name, Formatter.formatFileSize(this, off)));
            }
        } finally {
            synchronized (v) {
                Udf.release(v.fs, e.ino);
            }
        }
        if (off != e.size)                      /* (a move takes it off the disc only if all came) */
            throw new java.io.IOException(getString(R.string.not_all_copied, name));
        files[0]++;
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

    private void pickFolder() {
        startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), PICK_FOLDER);
    }

    /** A folder the user picked, with all in it, into the folder shown. */
    private void copyFolderIn(final Uri tree) {
        final Volumes.Volume v = vol;
        final String d = dir;
        if (v == null)
            return;
        work.execute(() -> {
            byte[] b = new byte[1 << 20];
            long t0 = System.nanoTime();
            long[] total = { 0 };
            int[] done = { 0 };
            String root = android.provider.DocumentsContract.getTreeDocumentId(tree);
            String top = displayName(android.provider.DocumentsContract.buildDocumentUriUsingTree(tree, root));
            long ino;
            synchronized (v) {
                ino = Volumes.dirIno(v, d);
            }
            if (ino >= 0)
                copyTree(v, ino, tree, root, top, b, total, done);
            say(getString(R.string.writing_disc));
            int err;
            synchronized (v) {
                err = Udf.sync(v.fs);
            }
            say(err < 0 ? getString(R.string.copy_failed, "", Udf.error(err))
                        : getString(R.string.copied_n, done[0], speed(total[0], t0)));
            runOnUiThread(this::load);
        });
    }

    /* the folder ID of TREE as NAME in the folder PARENT (made, or the one there), then what is in it */
    private void copyTree(Volumes.Volume v, long parent, Uri tree, String id, String name, byte[] b, long[] total,
                          int[] done) {
        Udf.Entry e;
        synchronized (v) {
            e = Udf.find(v.fs, parent, name);
            if (e == null)
                e = Udf.mkdir(v.fs, parent, name);
        }
        if (e == null) {
            say(getString(R.string.cannot_create, name));
            return;
        }
        Uri kids = android.provider.DocumentsContract.buildChildDocumentsUriUsingTree(tree, id);
        String[] cols = { android.provider.DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                          android.provider.DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                          android.provider.DocumentsContract.Document.COLUMN_MIME_TYPE };
        try (Cursor c = getContentResolver().query(kids, cols, null, null, null)) {
            while (c != null && c.moveToNext()) {
                String kid = c.getString(0), n = c.getString(1);
                if (android.provider.DocumentsContract.Document.MIME_TYPE_DIR.equals(c.getString(2)))
                    copyTree(v, e.ino, tree, kid, n, b, total, done);
                else if (copyOne(v, e.ino, android.provider.DocumentsContract.buildDocumentUriUsingTree(tree, kid), n,
                                 b, total))
                    done[0]++;
            }
        } catch (Exception x) {
            say(getString(R.string.copy_failed, name, x.getMessage()));
        }
    }

    /* one file into the folder PARENT; false if not copied (said why) */
    private boolean copyOne(Volumes.Volume v, long parent, Uri u, String name, byte[] b, long[] total) {
        Udf.Entry f;
        synchronized (v) {
            f = Udf.find(v.fs, parent, name) != null ? null : Udf.createFile(v.fs, parent, name);
        }
        if (f == null) {
            say(getString(R.string.cannot_create, name));
            return false;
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
                total[0] += n;
                say(getString(R.string.copying, name, Formatter.formatFileSize(this, off)));
            }
            return true;
        } catch (Exception e) {
            say(getString(R.string.copy_failed, name, e.getMessage()));
            return false;
        } finally {
            synchronized (v) {
                Udf.release(v.fs, f.ino);
            }
        }
    }

    private void askNewFolder() {
        final EditText name = new EditText(this);
        name.setSingleLine(true);               /* (Enter must not put a line break in the name) */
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
        name.setSingleLine(true);
        name.setText(x.name);
        name.setSelectAllOnFocus(true);         /* (what is typed replaces the name) */
        name.requestFocus();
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

    /** To the trash (/.trash), or for good; in the trash itself only for good. */
    private void askDelete(final List<Volumes.Item> xs) {
        if (xs.isEmpty())
            return;
        if (dir.equals(Volumes.TRASH) || dir.startsWith(Volumes.TRASH + "/")) {
            askDeleteForGood(xs);
            return;
        }
        String[] how = { getString(R.string.trash_move), getString(R.string.delete_for_good) };
        new AlertDialog.Builder(this).setTitle(title(xs)).setItems(how, (d, w) -> {
            if (w == 1) {
                askDeleteForGood(xs);
                return;
            }
            final Volumes.Volume v = vol;
            final String p = dir;
            work.execute(() -> {
                String err = null;
                for (Volumes.Item x : xs) {
                    int e = Volumes.trash(v, p, x.name);
                    if (e < 0)
                        err = x.name + ": " + Udf.error(e);
                }
                synchronized (v) {
                    Udf.sync(v.fs);
                }
                say(err != null ? err : getString(R.string.trash_done, title(xs)));
                runOnUiThread(this::load);
            });
        }).setNegativeButton(android.R.string.cancel, null).show();
    }

    private String title(List<Volumes.Item> xs) {
        return xs.size() == 1 ? xs.get(0).name : getString(R.string.n_picked, xs.size());
    }

    private void askDeleteForGood(final List<Volumes.Item> xs) {
        new AlertDialog.Builder(this).setTitle(title(xs)).setMessage(R.string.delete_ask)
                .setPositiveButton(R.string.delete_for_good, (d, w) -> {
                    final Volumes.Volume v = vol;
                    final String p = dir;
                    work.execute(() -> {
                        for (Volumes.Item x : xs) {
                            int err = Volumes.delete(v, p, x.name);
                            if (err < 0)
                                say(x.name + ": " + Udf.error(err));
                        }
                        synchronized (v) {
                            Udf.sync(v.fs);
                        }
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
        } else if (req == NEW_IMAGE && data.getData() != null) {
            createImage(data.getData());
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
        } else if (req == PICK_FOLDER && data.getData() != null) {
            copyFolderIn(data.getData());
        } else if (req == TO_PHONE && data.getData() != null && !sending.isEmpty()) {
            toPhone(sending, data.getData(), moving);
        } else if (req == SAVE_FILE && data.getData() != null && saving != null) {
            copyOut(saving, data.getData());
        }
    }
}
