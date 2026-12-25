package net.cdrecord.udf26;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.IBinder;
import android.util.Log;

/**
 * A foreground service while anything is mounted, formatted or repaired: what is still to be
 * written lives in this process, and some phones (Xiaomi, among others) end an app's process as
 * soon as it is not on screen. Android leaves a process with a foreground service running; its
 * notification says what is mounted, and opens the app.
 */
public final class KeepAlive extends Service {
    private static final String TAG = "udf26";
    private static final String CHANNEL = "mounted";
    private static final int ID = 1;
    private static int busy;                   /* formats and repairs of a USB drive under way */

    /** Starts, refreshes or stops the service, after what is mounted changed. */
    public static void update(Context c) {
        Context a = c.getApplicationContext();
        Intent i = new Intent(a, KeepAlive.class);
        try {
            if (needed()) {
                if (Build.VERSION.SDK_INT >= 26)
                    a.startForegroundService(i);
                else
                    a.startService(i);
            } else {
                a.stopService(i);
            }
        } catch (RuntimeException e) {
            /* Android 12 and later: not from the background (the app was not on screen) */
            Log.w(TAG, "cannot keep running in the background: " + e);
        }
    }

    /** A format or a repair of a USB drive starts (ON) or ends. */
    public static void busy(Context c, boolean on) {
        synchronized (KeepAlive.class) {
            busy += on ? 1 : -1;
        }
        update(c);
    }

    private static boolean needed() {
        synchronized (KeepAlive.class) {
            if (busy > 0)
                return true;
        }
        return !Volumes.all().isEmpty();
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        show();                                 /* always: startForegroundService wants it */
        if (!needed())
            stopSelf();
        return START_NOT_STICKY;                /* killed anyway: what was mounted is gone */
    }

    private void show() {
        int usb = 0, images = 0;
        for (Volumes.Volume v : Volumes.all()) {
            if (v.drive != null)
                usb++;
            else
                images++;
        }
        boolean working;
        synchronized (KeepAlive.class) {
            working = busy > 0;
        }
        String title = working ? getString(R.string.keep_working)
                     : getString(R.string.keep_mounted, usb + images);
        Notification.Builder b;
        if (Build.VERSION.SDK_INT >= 26) {
            NotificationManager nm = (NotificationManager) getSystemService(NOTIFICATION_SERVICE);
            nm.createNotificationChannel(new NotificationChannel(CHANNEL, getString(R.string.keep_channel),
                                                                 NotificationManager.IMPORTANCE_LOW));
            b = new Notification.Builder(this, CHANNEL);
        } else {
            b = new Notification.Builder(this);
        }
        Intent open = new Intent(this, MainActivity.class).setFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP);
        PendingIntent pi = PendingIntent.getActivity(this, 0, open,
                                                     Build.VERSION.SDK_INT >= 23 ? PendingIntent.FLAG_IMMUTABLE : 0);
        Notification n = b.setSmallIcon(R.drawable.ic_disc)
                          .setContentTitle(title)
                          .setContentText(getString(R.string.keep_text))
                          .setContentIntent(pi)
                          .setOngoing(true)
                          .build();
        if (Build.VERSION.SDK_INT >= 29) {
            int type = usb > 0 || working ? ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE
                                          : ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC;
            try {
                startForeground(ID, n, type);
            } catch (RuntimeException e) {
                /* Android 14 and later check what each type needs: the other one, then */
                Log.w(TAG, "foreground service: " + e);
                startForeground(ID, n, type == ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC
                                       ? ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE
                                       : ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC);
            }
        } else {
            startForeground(ID, n);
        }
    }

    /** Android 15 and later: a data sync service gets 6 hours a day; images stay mounted, unprotected. */
    @Override
    public void onTimeout(int startId, int fgsType) {
        Log.w(TAG, "foreground service: time is up");
        stopSelf();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
