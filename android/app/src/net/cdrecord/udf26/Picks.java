package net.cdrecord.udf26;

import android.content.Context;
import android.graphics.drawable.GradientDrawable;
import android.view.View;
import android.view.ViewGroup;
import android.widget.ArrayAdapter;

import java.util.ArrayList;
import java.util.List;
import java.util.TreeSet;

/**
 * The rows the user picked in a list: a long press picks one (and starts picking), then a tap
 * picks or leaves one more. Picked rows have a thick green frame with round corners.
 */
final class Picks {
    private final TreeSet<Integer> on = new TreeSet<>();
    private final Runnable changed;
    private ArrayAdapter<String> rows;

    Picks(Runnable changed) { this.changed = changed; }

    /** The list's adapter: plain rows, framed when picked. */
    ArrayAdapter<String> adapter(Context c) {
        final float dp = c.getResources().getDisplayMetrics().density;
        rows = new ArrayAdapter<String>(c, android.R.layout.simple_list_item_1, new ArrayList<>()) {
            @Override
            public View getView(int pos, View convert, ViewGroup parent) {
                View v = super.getView(pos, convert, parent);
                if (on.contains(pos)) {
                    GradientDrawable g = new GradientDrawable();
                    g.setColor(0x2243A047);
                    g.setStroke(Math.round(4 * dp), 0xFF43A047);
                    g.setCornerRadius(12 * dp);
                    v.setBackground(g);
                } else
                    v.setBackground(null);
                return v;
            }
        };
        return rows;
    }

    boolean any() { return !on.isEmpty(); }

    int count() { return on.size(); }

    /** The rows picked, in order. */
    List<Integer> all() { return new ArrayList<>(on); }

    void toggle(int pos) {
        if (!on.remove(pos))
            on.add(pos);
        rows.notifyDataSetChanged();
        changed.run();
    }

    void clear() {
        if (on.isEmpty())
            return;
        on.clear();
        rows.notifyDataSetChanged();
        changed.run();
    }
}
