package net.cdrecord.udf26;

import android.content.Context;
import android.view.View;
import android.view.ViewGroup;

/**
 * A bar of buttons that goes on to another row when they do not fit in one (a phone held
 * upright), left to right.
 */
final class Flow extends ViewGroup {
    Flow(Context c) { super(c); }

    @Override
    protected void onMeasure(int wSpec, int hSpec) {
        int max = MeasureSpec.getSize(wSpec) - getPaddingLeft() - getPaddingRight();
        boolean bounded = MeasureSpec.getMode(wSpec) != MeasureSpec.UNSPECIFIED;
        int x = 0, y = 0, rowH = 0, widest = 0;
        for (int i = 0; i < getChildCount(); i++) {
            View v = getChildAt(i);
            if (v.getVisibility() == GONE)
                continue;
            v.measure(MeasureSpec.makeMeasureSpec(bounded ? max : 0, bounded ? MeasureSpec.AT_MOST : MeasureSpec.UNSPECIFIED),
                      MeasureSpec.makeMeasureSpec(0, MeasureSpec.UNSPECIFIED));
            int w = v.getMeasuredWidth(), h = v.getMeasuredHeight();
            if (bounded && x > 0 && x + w > max) {      /* (on to the next row) */
                y += rowH;
                x = 0;
                rowH = 0;
            }
            x += w;
            rowH = Math.max(rowH, h);
            widest = Math.max(widest, x);
        }
        int w = bounded ? MeasureSpec.getSize(wSpec) : widest + getPaddingLeft() + getPaddingRight();
        setMeasuredDimension(w, resolveSize(y + rowH + getPaddingTop() + getPaddingBottom(), hSpec));
    }

    @Override
    protected void onLayout(boolean changed, int l, int t, int r, int b) {
        int max = r - l - getPaddingRight(), x = getPaddingLeft(), y = getPaddingTop(), rowH = 0;
        for (int i = 0; i < getChildCount(); i++) {
            View v = getChildAt(i);
            if (v.getVisibility() == GONE)
                continue;
            int w = v.getMeasuredWidth(), h = v.getMeasuredHeight();
            if (x > getPaddingLeft() && x + w > max) {
                y += rowH;
                x = getPaddingLeft();
                rowH = 0;
            }
            v.layout(x, y, x + w, y + h);
            x += w;
            rowH = Math.max(rowH, h);
        }
    }
}
