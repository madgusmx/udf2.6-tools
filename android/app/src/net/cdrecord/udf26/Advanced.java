package net.cdrecord.udf26;

import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.text.InputType;
import android.view.View;
import android.widget.AdapterView;
import android.widget.ArrayAdapter;
import android.widget.CheckBox;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.Spinner;
import android.widget.TextView;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * Advanced Settings: what udf26fs and mkudf26 take on the command line, for those who want
 * it. Everything starts as the engine chooses by itself (the slowest speed the disc offers,
 * writes read back, the cache sized to the phone...): nobody has to open this.
 *
 * Settings are Global, or of a kind of disc: its media ID (its maker's, the same for a whole
 * spindle). A disc whose media ID has a profile takes what that profile sets, and Global for
 * the rest; any other disc, and an image, takes Global. A faster speed, or checking writes
 * only after a failure, is on trial until a disc is written with it without a failed write.
 */
public final class Advanced {
    /* Write speed: the slowest offered (the default), one or two steps above it, the fastest, up to Nx. */
    public static final int SPEED_SLOWEST = 0, SPEED_FASTEST = 3, SPEED_UPTO = 4;
    /* Check writes: always (the default on optical discs), only after a failed write, never. */
    public static final int VERIFY_ALWAYS = 0, VERIFY_ONERROR = 1, VERIFY_NEVER = 2;
    /* Close the session at unmount (DVD-RW in order, write-once discs). */
    public static final int CLOSE_ASK = 0, CLOSE_ALWAYS = 1, CLOSE_NEVER = 2;

    private static final String[] REVS = { "2.60", "2.50", "2.01" };
    private static final int[] ARGON = { 0, 256, 512, 1024 };

    /* The kinds of setting */
    private static final int CHOICE = 0, NUMBER = 1, BOOL = 2, TEXT = 3, HEAD = 4;

    private static final class F {
        final String key;
        final int kind, label, items, dflt;
        final boolean globalOnly;

        F(String key, int kind, int label, int items, int dflt, boolean globalOnly) {
            this.key = key;
            this.kind = kind;
            this.label = label;
            this.items = items;
            this.dflt = dflt;
            this.globalOnly = globalOnly;
        }
    }

    private static final F[] FIELDS = {
        new F(null, HEAD, R.string.adv_writing, 0, 0, false),
        new F("speed", CHOICE, R.string.adv_speed, R.array.adv_speeds, SPEED_SLOWEST, false),
        new F("speedx", NUMBER, R.string.adv_speed_upto, 0, 8, false),
        new F("verify", CHOICE, R.string.adv_verify, R.array.adv_verifies, VERIFY_ALWAYS, false),
        new F("close", CHOICE, R.string.adv_close, R.array.adv_closes, CLOSE_ASK, false),
        new F("commit", NUMBER, R.string.adv_commit, 0, 0, false),
        new F("cache", NUMBER, R.string.adv_cache, 0, 0, false),
        new F("ro", BOOL, R.string.adv_ro, 0, 0, false),
        new F(null, HEAD, R.string.adv_formatting, 0, 0, false),
        new F("label", TEXT, R.string.adv_label, 0, 0, false),
        new F("encrypt", BOOL, R.string.adv_encrypt, 0, 0, false),
        new F("rev", CHOICE, R.string.adv_rev, R.array.adv_revs, 0, false),
        new F("dup", BOOL, R.string.adv_dup, 0, 0, false),
        new F("sparable", BOOL, R.string.adv_sparable, 0, 0, false),
        new F("check", BOOL, R.string.adv_check, 0, 1, false),
        new F("argon", CHOICE, R.string.adv_argon, R.array.adv_argons, 0, false),
        new F("wo_image", BOOL, R.string.adv_wo_image, 0, 0, true),
    };

    private Advanced() {
    }

    private static SharedPreferences p(Context c) {
        return c.getSharedPreferences("advanced", Context.MODE_PRIVATE);
    }

    private static boolean has(String media) {
        return media != null && !media.isEmpty();
    }

    /** The key of K in the profile of MEDIA ("" or null: Global). */
    private static String key(String media, String k) {
        return has(media) ? "m:" + media + ":" + k : k;
    }

    private static F field(String k) {
        for (F f : FIELDS)
            if (k.equals(f.key))
                return f;
        throw new IllegalArgumentException(k);
    }

    /* K's value for a disc of MEDIA: its profile's, else Global's, else the default. */
    private static Object get(Map<String, ?> s, String media, String k) {
        Object v = has(media) ? s.get(key(media, k)) : null;
        if (v == null)
            v = s.get(k);
        if (v == null) {
            F f = field(k);
            v = f.kind == BOOL ? (Object) (f.dflt != 0) : f.kind == TEXT ? "" : (Object) f.dflt;
        }
        return v;
    }

    private static int i(Context c, String media, String k) {
        Object v = get(p(c).getAll(), media, k);
        return v instanceof Integer ? (Integer) v : field(k).dflt;
    }

    private static boolean b(Context c, String media, String k) {
        Object v = get(p(c).getAll(), media, k);
        return v instanceof Boolean ? (Boolean) v : field(k).dflt != 0;
    }

    private static boolean hasProfile(Map<String, ?> all, String media) {
        if (!has(media))
            return false;
        String pre = "m:" + media + ":";
        for (String k : all.keySet())
            if (k.startsWith(pre))
                return true;
        return false;
    }

    public static int close(Context c, String media) {
        return i(c, media, "close");
    }

    public static boolean readOnly(Context c, String media) {
        return b(c, media, "ro");
    }

    /** The volume name a format starts with ("": none). */
    public static String label(Context c, String media) {
        Object v = get(p(c).getAll(), media, "label");
        return v instanceof String ? (String) v : "";
    }

    /** Whether a format starts with Encrypt ticked (the passphrase is always asked). */
    public static boolean encrypt(Context c, String media) {
        return b(c, media, "encrypt");
    }

    /** Hands the settings for a disc of MEDIA ("" or null: an image, or no ID) to the engine. */
    public static void apply(Context c, String media) {
        Udf.settings(new int[] { i(c, media, "speed"), i(c, media, "speedx"), i(c, media, "verify"),
                                 i(c, media, "commit"), i(c, media, "cache") });
    }

    /** mkudf26's options for a format of a disc of MEDIA; IMAGE: an image file. */
    public static String[] format(Context c, String media, boolean image) {
        List<String> a = new ArrayList<>();
        int rev = i(c, media, "rev");
        if (rev > 0 && rev < REVS.length) {
            a.add("-r");
            a.add(REVS[rev]);
        }
        if (b(c, media, "dup") && rev != 2)
            a.add("-d");
        if (b(c, media, "sparable"))
            a.add("-S");
        if (!b(c, media, "check"))
            a.add("--no-check");
        int argon = i(c, media, "argon");
        if (argon > 0 && argon < ARGON.length) {
            a.add("--argon-memory");
            a.add(String.valueOf(ARGON[argon]));
        }
        if (image && b(c, null, "wo_image"))
            a.add("-w");
        return a.toArray(new String[0]);
    }

    /** What the settings change for a format, in a line or two; null: nothing. */
    public static String formatSummary(Context c, String media, boolean image) {
        String[] a = format(c, media, image);
        String own = profileLine(c, media);
        if (a.length == 0)
            return own;
        StringBuilder b = new StringBuilder(c.getString(R.string.adv_title)).append(':');
        for (String x : a)
            b.append(' ').append(x);
        return own == null ? b.toString() : own + "\n" + b;
    }

    /** "RITEK BR3: settings of their own (…)" when that media ID has a profile; null otherwise. */
    public static String profileLine(Context c, String media) {
        if (!has(media))
            return null;
        String pre = "m:" + media + ":";
        List<String> what = new ArrayList<>();
        for (Map.Entry<String, ?> e : p(c).getAll().entrySet())
            if (e.getKey().startsWith(pre))
                what.add(e.getKey().substring(pre.length()) + " " + e.getValue());
        if (what.isEmpty())
            return null;
        java.util.Collections.sort(what);
        return c.getString(R.string.adv_profile_line, media, android.text.TextUtils.join(", ", what));
    }

    /**
     * A disc of MEDIA was written and unmounted; OK: without a failed or wrong write. A speed
     * or a check on trial is kept if it went well, and dropped (the user told) otherwise.
     */
    public static void tried(final Context c, String media, boolean ok) {
        SharedPreferences s = p(c);
        Map<String, ?> all = s.getAll();
        SharedPreferences.Editor ed = s.edit();
        boolean dropped = false;
        for (String k : new String[] { "speed", "verify" }) {
            /* the setting in effect: the profile's, or Global's */
            String in = has(media) && all.containsKey(key(media, k)) ? key(media, k) : k;
            if (!Boolean.TRUE.equals(all.get("trial:" + in)))
                continue;
            ed.remove("trial:" + in);
            if (!ok) {
                ed.remove(in);
                if (k.equals("speed"))
                    ed.remove(in + "x");
                dropped = true;
            }
        }
        ed.apply();
        if (dropped) {
            final String m = c.getString(R.string.adv_failed, has(media) ? media : c.getString(R.string.adv_global));
            android.util.Log.w("udf26", m);
            new android.os.Handler(android.os.Looper.getMainLooper())
                    .post(() -> android.widget.Toast.makeText(c, m, android.widget.Toast.LENGTH_LONG).show());
        }
    }

    /* --- the dialog --- */

    /** One setting on screen, for one scope: puts what it shows into WORK. */
    private interface Control {
        void save(Map<String, Object> work);
    }

    private static Spinner spinner(Context c, List<CharSequence> items, int sel) {
        Spinner s = new Spinner(c);
        ArrayAdapter<CharSequence> ad = new ArrayAdapter<>(c, android.R.layout.simple_spinner_item, items);
        ad.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
        s.setAdapter(ad);
        s.setSelection(sel);
        return s;
    }

    private static int num(String t, int max) {
        try {
            int n = Integer.parseInt(t.trim());
            return n < 0 ? 0 : n > max ? max : n;
        } catch (NumberFormatException x) {
            return -1;
        }
    }

    /** The controls of scope MEDIA (null: Global) into BOX, from WORK. */
    private static List<Control> form(final Context c, LinearLayout box, final Map<String, Object> work,
                                      final String media) {
        List<Control> out = new ArrayList<>();
        final boolean prof = has(media);
        final String inherit = c.getString(R.string.adv_as_global);
        for (final F f : FIELDS) {
            if (f.kind == HEAD) {
                TextView t = new TextView(c);
                t.setText(f.label);
                t.setPadding(0, 32, 0, 0);
                t.setTypeface(null, android.graphics.Typeface.BOLD);
                box.addView(t);
                continue;
            }
            if (prof && f.globalOnly)
                continue;
            final String k = key(media, f.key);
            final Object v = work.get(k);
            if (f.kind == BOOL && !prof) {
                final CheckBox cb = new CheckBox(c);
                cb.setText(f.label);
                cb.setChecked(v instanceof Boolean ? (Boolean) v : f.dflt != 0);
                box.addView(cb);
                out.add(w -> w.put(k, cb.isChecked()));
                continue;
            }
            TextView t = new TextView(c);
            t.setText(f.label);
            t.setPadding(0, 24, 0, 0);
            box.addView(t);
            if (f.kind == CHOICE || f.kind == BOOL) {
                List<CharSequence> items = new ArrayList<>();
                if (prof)
                    items.add(inherit);
                if (f.kind == CHOICE) {
                    java.util.Collections.addAll(items, c.getResources().getTextArray(f.items));
                } else {
                    items.add(c.getString(R.string.adv_yes));
                    items.add(c.getString(R.string.adv_no));
                }
                int sel;
                if (f.kind == CHOICE)
                    sel = v instanceof Integer ? (Integer) v + (prof ? 1 : 0) : prof ? 0 : f.dflt;
                else
                    sel = v instanceof Boolean ? ((Boolean) v ? 1 : 2) : 0;
                final Spinner s = spinner(c, items, sel);
                box.addView(s);
                out.add(w -> {
                    int pos = s.getSelectedItemPosition();
                    if (prof && pos == 0)
                        w.remove(k);
                    else if (f.kind == CHOICE)
                        w.put(k, pos - (prof ? 1 : 0));
                    else
                        w.put(k, pos == 1);
                });
            } else {
                final EditText e = new EditText(c);
                e.setSingleLine(true);
                if (f.kind == NUMBER)
                    e.setInputType(InputType.TYPE_CLASS_NUMBER);
                e.setHint(prof ? inherit : f.kind == TEXT ? c.getString(R.string.adv_none)
                                         : f.key.equals("speedx") ? "8" : c.getString(R.string.adv_automatic));
                if (v instanceof String || (v instanceof Integer && (Integer) v > 0))
                    e.setText(String.valueOf(v));
                box.addView(e);
                out.add(w -> {
                    String x = e.getText().toString().trim();
                    int n = f.kind == NUMBER ? num(x, f.key.equals("speedx") ? 64 : f.key.equals("commit") ? 3600 : 65536) : 0;
                    if (x.isEmpty() || n < 0 || (f.kind == NUMBER && n == 0))
                        w.remove(k);                        /* as Global, or automatic */
                    else if (f.kind == TEXT)
                        w.put(k, x);
                    else
                        w.put(k, n);
                });
            }
        }
        return out;
    }

    /* A faster speed, or checking only after a failure, newly chosen in WORK (vs OLD): on trial. */
    private static void markTrials(Map<String, Object> work, Map<String, ?> old) {
        for (String k : new ArrayList<>(work.keySet())) {
            boolean sp = k.equals("speed") || k.endsWith(":speed");
            boolean ve = k.equals("verify") || k.endsWith(":verify");
            if (!sp && !ve)
                continue;
            Object v = work.get(k);
            boolean risky = v instanceof Integer && (sp ? (Integer) v != SPEED_SLOWEST : (Integer) v == VERIFY_ONERROR);
            boolean changed = !v.equals(old.get(k)) || (sp && !eq(work.get(k + "x"), old.get(k + "x")));
            if (risky && changed)
                work.put("trial:" + k, true);
            else if (!risky)
                work.remove("trial:" + k);
        }
        for (String k : new ArrayList<>(work.keySet()))
            if (k.startsWith("trial:") && !work.containsKey(k.substring(6)))
                work.remove(k);
    }

    private static boolean eq(Object a, Object b) {
        return a == null ? b == null : a.equals(b);
    }

    /**
     * The Advanced Settings dialog. MEDIA: the media ID of the disc mounted (its profile can be
     * edited), or null. THEN runs after they are saved (they apply to the next mount or format).
     */
    public static void show(final Context c, final String media, final Runnable then) {
        final SharedPreferences s = p(c);
        final Map<String, ?> old = s.getAll();
        final Map<String, Object> work = new HashMap<>(old);
        final LinearLayout outer = new LinearLayout(c);
        outer.setOrientation(LinearLayout.VERTICAL);
        outer.setPadding(48, 8, 48, 8);
        TextView why = new TextView(c);
        why.setText(R.string.adv_why);
        outer.addView(why);

        final String[] scope = { null };                 /* the scope on screen: null Global, or MEDIA */
        final List<List<Control>> shown = new ArrayList<>();
        final LinearLayout box = new LinearLayout(c);
        box.setOrientation(LinearLayout.VERTICAL);
        if (has(media)) {
            TextView t = new TextView(c);
            t.setText(R.string.adv_scope);
            t.setPadding(0, 24, 0, 0);
            outer.addView(t);
            List<CharSequence> items = new ArrayList<>();
            items.add(c.getString(R.string.adv_global_all));
            items.add(c.getString(R.string.adv_media, media));
            final Spinner sc = spinner(c, items, hasProfile(old, media) ? 1 : 0);
            outer.addView(sc);
            sc.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
                @Override
                public void onItemSelected(AdapterView<?> a, View v, int pos, long id) {
                    String want = pos == 1 ? media : null;
                    if (!shown.isEmpty()) {
                        if (eq(want, scope[0]))
                            return;
                        for (Control x : shown.get(0))
                            x.save(work);               /* (kept while the other scope is shown) */
                    }
                    scope[0] = want;
                    box.removeAllViews();
                    shown.clear();
                    shown.add(form(c, box, work, want));
                }

                @Override
                public void onNothingSelected(AdapterView<?> a) {
                }
            });
        } else {
            shown.add(form(c, box, work, null));
        }
        TextView trial = new TextView(c);
        trial.setText(R.string.adv_trial);
        trial.setPadding(0, 16, 0, 0);
        outer.addView(box);
        outer.addView(trial);

        ScrollView sv = new ScrollView(c);
        sv.addView(outer);
        new AlertDialog.Builder(c).setTitle(R.string.adv_title).setView(sv)
                .setPositiveButton(R.string.adv_save, (d, w) -> {
                    if (!shown.isEmpty())
                        for (Control x : shown.get(0))
                            x.save(work);
                    markTrials(work, old);
                    SharedPreferences.Editor ed = s.edit().clear();
                    for (Map.Entry<String, Object> e : work.entrySet()) {
                        Object v = e.getValue();
                        if (v instanceof Integer)
                            ed.putInt(e.getKey(), (Integer) v);
                        else if (v instanceof Boolean)
                            ed.putBoolean(e.getKey(), (Boolean) v);
                        else if (v instanceof String)
                            ed.putString(e.getKey(), (String) v);
                    }
                    ed.apply();
                    if (then != null)
                        then.run();
                })
                .setNeutralButton(R.string.adv_defaults, (d, w) -> {
                    /* the scope on screen back to its defaults: Global's, or the profile removed */
                    SharedPreferences.Editor ed = s.edit();
                    for (String k : old.keySet()) {
                        boolean inProfile = k.startsWith("m:") || k.startsWith("trial:m:");
                        boolean mine = scope[0] == null ? !inProfile
                                                        : k.startsWith("m:" + scope[0] + ":") ||
                                                          k.startsWith("trial:m:" + scope[0] + ":");
                        if (mine)
                            ed.remove(k);
                    }
                    ed.apply();
                    if (then != null)
                        then.run();
                })
                .setNegativeButton(android.R.string.cancel, null).show();
    }
}
