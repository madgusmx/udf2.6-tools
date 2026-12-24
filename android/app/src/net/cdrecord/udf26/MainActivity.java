package net.cdrecord.udf26;

import android.app.Activity;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbManager;
import android.os.Build;
import android.os.Bundle;
import android.util.Log;
import android.widget.ScrollView;
import android.widget.TextView;

import java.nio.charset.StandardCharsets;

/** First step: find the optical drive on USB, ask for it, and say what it holds. */
public class MainActivity extends Activity {
    private static final String TAG = "udf26";
    private static final String ACTION_PERMISSION = "net.cdrecord.udf26.USB_PERMISSION";

    private UsbManager usb;
    private TextView text;

    private final BroadcastReceiver permission = new BroadcastReceiver() {
        @Override
        public void onReceive(Context c, Intent i) {
            UsbDevice d = i.getParcelableExtra(UsbManager.EXTRA_DEVICE);
            if (d != null && i.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false))
                probe(d);
            else
                say("permission to use the drive was not given");
        }
    };

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        usb = (UsbManager) getSystemService(USB_SERVICE);
        text = new TextView(this);
        text.setTextIsSelectable(true);
        text.setPadding(32, 32, 32, 32);
        text.setTypeface(android.graphics.Typeface.MONOSPACE);
        ScrollView s = new ScrollView(this);
        s.addView(text);
        setContentView(s);
        IntentFilter f = new IntentFilter(ACTION_PERMISSION);
        if (Build.VERSION.SDK_INT >= 33)
            registerReceiver(permission, f, Context.RECEIVER_NOT_EXPORTED);
        else
            registerReceiver(permission, f);
        look();
    }

    @Override
    protected void onNewIntent(Intent i) {
        super.onNewIntent(i);
        look();
    }

    @Override
    protected void onDestroy() {
        unregisterReceiver(permission);
        super.onDestroy();
    }

    private void say(String line) {
        Log.i(TAG, line);
        runOnUiThread(() -> text.append(line + "\n"));
    }

    private void look() {
        text.setText("");
        int n = 0;
        for (UsbDevice d : usb.getDeviceList().values()) {
            if (UsbDrive.massStorage(d) == null)
                continue;
            n++;
            say(String.format("USB device %04x:%04x %s", d.getVendorId(), d.getProductId(),
                              d.getProductName() == null ? "" : d.getProductName()));
            if (usb.hasPermission(d)) {
                probe(d);
                continue;
            }
            Intent i = new Intent(ACTION_PERMISSION).setPackage(getPackageName());
            int flags = Build.VERSION.SDK_INT >= 31 ? PendingIntent.FLAG_MUTABLE : 0;
            usb.requestPermission(d, PendingIntent.getBroadcast(this, 0, i, flags));
            say("  asking for permission to use it");
        }
        if (n == 0)
            say("no USB drive: plug one in (with its own power)");
    }

    /**
     * Writes android-test/random-N.bin (20 MB, reproducible), commits, and checks it after mounting
     * again; started with: am start -n net.cdrecord.udf26/.MainActivity --ez write true
     */
    private void writeTest(UsbDrive drive) {
        long fs = Udf.mount(drive, false);
        if (fs < 0) {
            say("  mount (read-write): " + Udf.error((int) fs));
            return;
        }
        java.util.zip.CRC32 crc = new java.util.zip.CRC32();
        String name = "random-" + (System.currentTimeMillis() / 1000) + ".bin";
        long size = 20L << 20;
        try {
            if (!Udf.writable(fs)) {
                say("  the volume is read only here");
                return;
            }
            Udf.Entry dir = Udf.find(fs, Udf.ROOT, "android-test");
            if (dir == null)
                dir = Udf.mkdir(fs, Udf.ROOT, "android-test");
            Udf.Entry f = dir == null ? null : Udf.createFile(fs, dir.ino, name);
            if (f == null) {
                say("  cannot create android-test/" + name);
                return;
            }
            java.util.Random r = new java.util.Random(size);
            byte[] b = new byte[1 << 20];
            long t0 = System.nanoTime();
            Udf.open(fs, f.ino);
            for (long off = 0; off < size; off += b.length) {
                r.nextBytes(b);
                crc.update(b);
                int n = Udf.write(fs, f.ino, b, off, b.length);
                if (n != b.length) {
                    say("  write at " + off + ": " + (n < 0 ? Udf.error(n) : n + " bytes"));
                    return;
                }
            }
            Udf.release(fs, f.ino);
            int err = Udf.sync(fs);
            double s = (System.nanoTime() - t0) / 1e9;
            say(String.format("  wrote android-test/%s: %d MB, CRC32 %08x, %.1f s (%.1f MB/s)%s", name, size >> 20,
                              crc.getValue(), s, size / 1e6 / s, err < 0 ? ", sync: " + Udf.error(err) : ""));
        } finally {
            int err = Udf.unmount(fs);
            if (err < 0)
                say("  unmount: " + Udf.error(err));
        }
        fs = Udf.mount(drive, true);
        if (fs < 0) {
            say("  mount again: " + Udf.error((int) fs));
            return;
        }
        try {
            Udf.Entry dir = Udf.find(fs, Udf.ROOT, "android-test");
            Udf.Entry f = dir == null ? null : Udf.find(fs, dir.ino, name);
            if (f == null) {
                say("  FAIL: android-test/" + name + " is not there after mounting again");
                return;
            }
            java.util.zip.CRC32 back = new java.util.zip.CRC32();
            byte[] b = new byte[1 << 20];
            long off = 0;
            int n;
            Udf.open(fs, f.ino);
            while ((n = Udf.read(fs, f.ino, b, off, b.length)) > 0) {
                back.update(b, 0, n);
                off += n;
            }
            Udf.release(fs, f.ino);
            boolean ok = off == size && back.getValue() == crc.getValue();
            say(String.format("  %s: read back %d bytes, CRC32 %08x", ok ? "PASS" : "FAIL", off, back.getValue()));
        } finally {
            Udf.unmount(fs);
        }
    }

    /** Mounts the volume (read only), lists its root and reads the first file in it. */
    private void browse(UsbDrive drive) {
        long fs = Udf.mount(drive, true);
        if (fs < 0) {
            say("  mount: " + Udf.error((int) fs));
            return;
        }
        try {
            long[] st = Udf.statfs(fs);
            if (st != null)
                say(String.format("  UDF volume: %.1f GB, %.1f GB free", st[0] * st[1] / 1e9, st[0] * st[2] / 1e9));
            Udf.Entry[] root = Udf.entries(fs, Udf.ROOT);
            if (root == null) {
                say("  cannot list the root");
                return;
            }
            say("  / (" + root.length + " entries):");
            Udf.Entry first = null;
            for (Udf.Entry e : root) {
                say(String.format("    %s %12d  %s", e.isDirectory() ? "d" : "-", e.size, e.name));
                if (first == null && !e.isDirectory() && e.size > 0)
                    first = e;
            }
            if (first != null) {
                java.util.zip.CRC32 crc = new java.util.zip.CRC32();
                byte[] b = new byte[1 << 20];
                long t0 = System.nanoTime(), off = 0;
                Udf.open(fs, first.ino);
                int n;
                while ((n = Udf.read(fs, first.ino, b, off, b.length)) > 0) {
                    crc.update(b, 0, n);
                    off += n;
                }
                Udf.release(fs, first.ino);
                double s = (System.nanoTime() - t0) / 1e9;
                say(String.format("  read %s: %d bytes, CRC32 %08x, %.1f s (%.1f MB/s)%s", first.name, off,
                                  crc.getValue(), s, off / 1e6 / s, n < 0 ? " error " + Udf.error(n) : ""));
            }
        } finally {
            Udf.unmount(fs);
        }
    }

    private void probe(UsbDevice d) {
        new Thread(() -> {
            try (UsbDrive drive = new UsbDrive(usb, d)) {
                say("  drive: " + drive.inquiry());
                boolean ready = false;
                for (int i = 0; i < 20 && !(ready = drive.ready()); i++)
                    Thread.sleep(500);                    /* a disc spinning up */
                int p = drive.profile();
                say("  disc: " + UsbDrive.profileName(p) + (ready ? "" : " (not ready)"));
                if (!ready)
                    return;
                long[] c = drive.capacity();
                say(String.format("  capacity: %d blocks of %d bytes (%.1f GB)", c[0] + 1, c[1],
                                  (c[0] + 1) * c[1] / 1e9));
                byte[] vrs = drive.read(16, 1);           /* the volume recognition sequence */
                say("  block 16: " + new String(vrs, 1, 5, StandardCharsets.US_ASCII));
                byte[] avdp = drive.read(256, 1);         /* the anchor of a UDF volume */
                int tagId = (avdp[0] & 0xFF) | (avdp[1] & 0xFF) << 8;
                say("  block 256: " + (tagId == 2 ? "UDF anchor (AVDP)" : "tag " + tagId));
                if (tagId == 2 && getIntent().getBooleanExtra("write", false))
                    writeTest(drive);
                if (tagId == 2)
                    browse(drive);
            } catch (Exception e) {
                say("  error: " + e.getMessage());
                Log.w(TAG, e);
            }
        }).start();
    }
}
