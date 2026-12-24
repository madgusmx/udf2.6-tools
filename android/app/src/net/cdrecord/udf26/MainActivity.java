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
            } catch (Exception e) {
                say("  error: " + e.getMessage());
                Log.w(TAG, e);
            }
        }).start();
    }
}
