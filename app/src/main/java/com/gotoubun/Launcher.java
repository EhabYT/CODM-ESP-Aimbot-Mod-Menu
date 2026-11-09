package com.gotoubun;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.net.Uri;
import android.os.Build;
import android.provider.Settings;
import android.util.Log;

public class Launcher {

    private static final String TAG = "PMods";

    /** true only after System.loadLibrary("nino") succeeded in this process. */
    private static volatile boolean sLibOk = false;
    /** true after the native engine accepted its one-time init. */
    private static volatile boolean sNativeReady = false;
    /** overlay-permission prompt shown at most once per process. */
    private static volatile boolean sOverlayPrompted = false;

    static {
        try {
            System.loadLibrary("nino");
            sLibOk = true;
        } catch (Throwable t) {
            // A linker failure must never take the game process down.
            Log.e(TAG, "loadLibrary(nino) failed: " + t);
        }
    }

    /**
     * Injection entry point (called from game smali). Contract: NEVER throws.
     * Any exception escaping here propagates into the game's onCreate/onResume
     * and kills the whole process, so every step is isolated.
     */
    public static void Init(Object object) {
        try {
            if (!(object instanceof Context)) return;
            Context ctx = (Context) object;

            // 1) Native engine init - once per process, retry-safe.
            //    (resolves to the native Init(Context) overload registered by JNI_OnLoad)
            if (sLibOk && !sNativeReady) {
                try {
                    Init(ctx);
                    sNativeReady = true;
                } catch (Throwable t) {
                    Log.e(TAG, "native Init failed: " + t);
                }
            }

            // Without the native lib the menu cannot function; skip the rest
            // instead of starting a service that would fail mid-construction.
            if (!sLibOk) return;

            // 2) Overlay permission: prompt once, only from a real Activity.
            if (Build.VERSION.SDK_INT >= 23 && !sOverlayPrompted && ctx instanceof Activity) {
                sOverlayPrompted = true;
                try {
                    if (!Settings.canDrawOverlays(ctx)) {
                        Intent intent = new Intent(Settings.ACTION_MANAGE_OVERLAY_PERMISSION,
                                Uri.parse("package:" + ctx.getPackageName()));
                        ctx.startActivity(intent);
                    }
                } catch (Throwable t) {
                    Log.e(TAG, "overlay prompt failed: " + t);
                }
            }

            // 3) Start the floating menu service - safe to call repeatedly
            //    (onCreate runs once; later calls reach onStartCommand only).
            try {
                Intent i = new Intent(ctx.getApplicationContext(), Floating.class);
                ctx.startService(i);
            } catch (Throwable t) {
                Log.e(TAG, "startService failed: " + t);
            }
        } catch (Throwable t) {
            // Absolute top-level guard for the hook.
            Log.e(TAG, "Launcher.Init failed: " + t);
        }
    }

    private static native void Init(Context mContext);
}
