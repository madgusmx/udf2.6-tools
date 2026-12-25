package net.cdrecord.udf26;

import android.app.Activity;
import android.content.Context;

/**
 * Writing, formatting and encrypting discs: in this build (outside Google Play, the
 * donors' APK and anyone building it from source) always unlocked. The Google Play build
 * (android/play) has its own Write, with the one-time purchase.
 */
final class Write {
    private Write() {}

    /** True when this build sells writing (and so may show a purchase). */
    static boolean sold() { return false; }

    static boolean unlocked(Context c) { return true; }

    /** The price shown on the purchase button, or null when it is not known yet. */
    static String price() { return null; }

    /** Connects to the store and calls CHANGED (on any thread) when unlocked() changes. */
    static void start(Activity a, Runnable changed) {}

    /** Shows the store's purchase sheet. */
    static void buy(Activity a) {}

    /** The activity that gave CHANGED to start() is going away. */
    static void stop(Runnable changed) {}
}
