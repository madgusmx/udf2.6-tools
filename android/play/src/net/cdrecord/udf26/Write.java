package net.cdrecord.udf26;

import android.app.Activity;
import android.content.Context;
import android.content.SharedPreferences;
import android.util.Log;

import com.android.billingclient.api.AcknowledgePurchaseParams;
import com.android.billingclient.api.BillingClient;
import com.android.billingclient.api.BillingClientStateListener;
import com.android.billingclient.api.BillingFlowParams;
import com.android.billingclient.api.BillingResult;
import com.android.billingclient.api.PendingPurchasesParams;
import com.android.billingclient.api.ProductDetails;
import com.android.billingclient.api.Purchase;
import com.android.billingclient.api.QueryProductDetailsParams;
import com.android.billingclient.api.QueryPurchasesParams;

import java.util.Collections;
import java.util.List;

/**
 * Writing, formatting and encrypting discs, in the Google Play build: unlocked by the
 * one-time product "write". Reading is free. No server of our own: Play keeps the purchase
 * with the user's Google account, and the app asks Play each time it starts. The last answer
 * is kept, so that a phone without network still writes after buying once.
 */
final class Write {
    private Write() {}

    private static final String TAG = "udf26";
    static final String PRODUCT = "write";
    private static final String PREFS = "write", KEY = "unlocked";

    private static BillingClient client;
    private static ProductDetails product;
    private static Runnable changed;
    private static Context app;

    static boolean sold() { return true; }

    static synchronized boolean unlocked(Context c) {
        return prefs(c).getBoolean(KEY, false);
    }

    static synchronized String price() {
        if (product == null)
            return null;
        ProductDetails.OneTimePurchaseOfferDetails o = product.getOneTimePurchaseOfferDetails();
        return o == null ? null : o.getFormattedPrice();
    }

    private static SharedPreferences prefs(Context c) {
        return c.getApplicationContext().getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    static synchronized void start(Activity a, Runnable onChange) {
        changed = onChange;
        app = a.getApplicationContext();
        if (client != null) {
            if (client.isReady())
                refresh();
            return;
        }
        client = BillingClient.newBuilder(app)
                .setListener((r, purchases) -> {
                    if (r.getResponseCode() == BillingClient.BillingResponseCode.OK && purchases != null)
                        seen(purchases, false);
                    else if (r.getResponseCode() != BillingClient.BillingResponseCode.USER_CANCELED)
                        Log.w(TAG, "purchase: " + r.getResponseCode() + " " + r.getDebugMessage());
                })
                .enablePendingPurchases(PendingPurchasesParams.newBuilder().enableOneTimeProducts().build())
                .enableAutoServiceReconnection()
                .build();
        client.startConnection(new BillingClientStateListener() {
            @Override
            public void onBillingSetupFinished(BillingResult r) {
                if (r.getResponseCode() == BillingClient.BillingResponseCode.OK)
                    refresh();
                else
                    Log.w(TAG, "store: " + r.getResponseCode() + " " + r.getDebugMessage());
            }

            @Override
            public void onBillingServiceDisconnected() {}
        });
    }

    /** What Play says the user owns, and the product's price. */
    private static void refresh() {
        BillingClient c = client;
        if (c == null)
            return;
        c.queryPurchasesAsync(QueryPurchasesParams.newBuilder().setProductType(BillingClient.ProductType.INAPP).build(),
                (r, purchases) -> {
                    if (r.getResponseCode() == BillingClient.BillingResponseCode.OK)
                        seen(purchases, true);
                });
        QueryProductDetailsParams.Product p = QueryProductDetailsParams.Product.newBuilder()
                .setProductId(PRODUCT).setProductType(BillingClient.ProductType.INAPP).build();
        c.queryProductDetailsAsync(QueryProductDetailsParams.newBuilder()
                        .setProductList(Collections.singletonList(p)).build(),
                (r, res) -> {
                    List<ProductDetails> l = res == null ? null : res.getProductDetailsList();
                    synchronized (Write.class) {
                        product = l == null || l.isEmpty() ? null : l.get(0);
                    }
                    notifyChanged();
                });
    }

    /** ALL: the complete list of what the user owns (a refund takes the product away). */
    private static void seen(List<Purchase> purchases, boolean all) {
        boolean owned = false;
        for (Purchase p : purchases) {
            if (!p.getProducts().contains(PRODUCT) || p.getPurchaseState() != Purchase.PurchaseState.PURCHASED)
                continue;
            owned = true;
            if (!p.isAcknowledged() && client != null)     /* unacknowledged, Play refunds it in 3 days */
                client.acknowledgePurchase(AcknowledgePurchaseParams.newBuilder()
                        .setPurchaseToken(p.getPurchaseToken()).build(),
                        r -> Log.i(TAG, "purchase acknowledged: " + r.getResponseCode()));
        }
        if (!owned && !all)
            return;
        boolean was;
        synchronized (Write.class) {
            was = prefs(app).getBoolean(KEY, false);
            if (was != owned)
                prefs(app).edit().putBoolean(KEY, owned).apply();
        }
        if (was != owned) {
            Log.i(TAG, "write: " + (owned ? "unlocked" : "locked"));
            notifyChanged();
        }
    }

    private static void notifyChanged() {
        Runnable r = changed;
        if (r != null)
            r.run();
    }

    static void buy(Activity a) {
        ProductDetails p;
        synchronized (Write.class) {
            p = product;
        }
        if (client == null || p == null) {
            Log.w(TAG, "purchase: the store did not answer yet");
            return;
        }
        BillingFlowParams.ProductDetailsParams.Builder b = BillingFlowParams.ProductDetailsParams.newBuilder()
                .setProductDetails(p);
        ProductDetails.OneTimePurchaseOfferDetails o = p.getOneTimePurchaseOfferDetails();
        if (o != null && o.getOfferToken() != null)
            b.setOfferToken(o.getOfferToken());
        BillingResult r = client.launchBillingFlow(a, BillingFlowParams.newBuilder()
                .setProductDetailsParamsList(Collections.singletonList(b.build())).build());
        if (r.getResponseCode() != BillingClient.BillingResponseCode.OK)
            Log.w(TAG, "purchase: " + r.getResponseCode() + " " + r.getDebugMessage());
    }

    /** The activity that gave ON_CHANGE to start() is going away (a recreated one may have
     * started already). */
    static synchronized void stop(Runnable onChange) {
        if (changed == onChange)
            changed = null;
    }
}
