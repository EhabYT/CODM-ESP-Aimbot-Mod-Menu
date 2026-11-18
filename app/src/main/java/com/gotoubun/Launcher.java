package com.gotoubun;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.net.Uri;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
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
    /** deferred menu startup scheduled at most once per process. */
    private static volatile boolean sStartupScheduled = false;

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
            // Marker: proves the game-side hook executed (hang diagnosis when
            // no later PMods/Floating line ever appears in logcat).
            Log.i(TAG, "Launcher.Init entry: " + object);
            if (!(object instanceof Context)) return;
            Context ctx = (Context) object;

            // The native fatal-signal record of the PREVIOUS process (see
            // Diag.h) sits in app storage that adb may not be able to read, so
            // surface it here first: this hook runs again on every launch.
            dumpDiagRecord(ctx);

            // 1) Native engine init - once per process, retry-safe.
            //    (resolves to the native Init(Context) overload registered by JNI_OnLoad)
            if (sLibOk && !sNativeReady) {
                try {
                    Init(ctx);
                    sNativeReady = true;
                    Log.i(TAG, "native Init dispatched");
                } catch (Throwable t) {
                    Log.e(TAG, "native Init failed: " + t);
                }
            }

            // Without the native lib the menu cannot function; skip the rest
            // instead of starting a service that would fail mid-construction.
            if (!sLibOk) return;

            // 2+3) The hook fires inside the game's onCreate/onResume, in the
            //    middle of Unity startup. Building 3 overlay windows + worker
            //    threads on that boot-critical stack stretches it into an ANR,
            //    and opening the overlay Settings prompt there yanks focus
            //    away from the game. Both are scheduled exactly once, off the
            //    boot path, and only after the game's window actually owns
            //    focus: the one reproducible native SIGSEGV observed in this
            //    mod (fault addr 0x0 inside IWindowSession.addToDisplay,
            //    called from our addView) landed right in the display
            //    hand-off window, before focus settled on the activity.
            if (sStartupScheduled) return;
            sStartupScheduled = true;
            final Activity act = (object instanceof Activity) ? (Activity) object : null;
            final Handler h = new Handler(Looper.getMainLooper());
            h.postDelayed(new Runnable() {
                private int mTries = 0;

                @Override
                public void run() {
                    try {
                        // Poll (max ~20 s) until the activity window has focus;
                        // if the activity is finishing/gone, proceed anyway so
                        // the menu still has a chance to come up.
                        boolean gone = (act == null) || act.isFinishing();
                        if (!gone && !act.hasWindowFocus()) {
                            if (++mTries < 40) {
                                h.postDelayed(this, 500L);
                                return;
                            }
                            Log.i(TAG, "focus wait timed out, starting anyway");
                        }

                        // Focus (or timeout) resolved - but window focus
                        // arrives AS PART OF the display hand-off
                        // (onActivityDisplayed), which is exactly the window
                        // where WindowManager.addView trips the SI_KERNEL
                        // fault 0x0 inside IWindowSession.addToDisplay
                        // (observed: crash 7 ms after onActivityDisplayed,
                        // while the Floating service was running). Give the
                        // hand-off time to settle before touching
                        // WindowManager at all.
                        final long settleMs = 4000L;
                        Log.i(TAG, "focus gate passed, settling " + settleMs + "ms");
                        h.postDelayed(new Runnable() {
                            @Override
                            public void run() {
                                try {
                                    // Overlay permission: at most once per process, only
                                    // from a live Activity, and never fatal.
                                    if (Build.VERSION.SDK_INT >= 23 && !sOverlayPrompted && act != null) {
                                        sOverlayPrompted = true;
                                        try {
                                            if (!Settings.canDrawOverlays(act)) {
                                                Intent intent = new Intent(Settings.ACTION_MANAGE_OVERLAY_PERMISSION,
                                                        Uri.parse("package:" + act.getPackageName()));
                                                act.startActivity(intent);
                                            }
                                        } catch (Throwable t) {
                                            Log.e(TAG, "overlay prompt failed: " + t);
                                        }
                                    }

                                    // Start the floating menu service - safe to call
                                    // repeatedly (onCreate runs once; later calls reach
                                    // onStartCommand only).
                                    Log.i(TAG, "starting Floating service");
                                    Intent i = new Intent(ctx.getApplicationContext(), Floating.class);
                                    ctx.getApplicationContext().startService(i);
                                } catch (Throwable t) {
                                    Log.e(TAG, "startService failed: " + t);
                                }
                            }
                        }, settleMs);
                    } catch (Throwable t) {
                        Log.e(TAG, "startup runnable failed: " + t);
                    }
                }
            }, 1500L);
        } catch (Throwable t) {
            // Absolute top-level guard for the hook.
            Log.e(TAG, "Launcher.Init failed: " + t);
        }
    }

    private static native void Init(Context mContext);

    /**
     * Copies the previous process's crash record (written by the native
     * handler, see Diag.h) into logcat and then clears it. Only the header /
     * unwind / marker lines and library ranges are printed - the raw
     * /proc/self/maps dump in the middle of the record is skipped except for
     * lines naming a shared object, which is what symbolization needs.
     *
     * The file must be TRUNCATED, never deleted: the native side keeps the
     * record open with O_APPEND for the whole process lifetime, so an unlink
     * here would silently redirect every later write (including the fatal
     * signal record of THIS process) to an unlinked inode - observed as a
     * record that only ever contains its own "P" header line.
     */
    private static void dumpDiagRecord(Context ctx) {
        try {
            java.io.File dir = ctx.getExternalFilesDir(null);
            if (dir == null) return;
            java.io.File f = new java.io.File(dir, "chitoge_diag.log");
            long len = f.exists() ? f.length() : 0;
            if (len == 0 || len > 4_000_000L) return;
            Log.i(TAG, "DIAG record bytes=" + len);
            java.io.BufferedReader br = new java.io.BufferedReader(new java.io.FileReader(f));
            String line;
            int n = 0;
            while ((line = br.readLine()) != null && n < 400) {
                if (line.startsWith("D ") || line.startsWith("U ")
                        || line.startsWith("P ") || line.startsWith("E ")
                        || line.startsWith("W ") || line.startsWith("DFL ")
                        || line.startsWith("FAIL ")
                        || line.startsWith("M") || line.contains(".so")) {
                    Log.i(TAG, "DIAG " + line);
                    n++;
                }
            }
            br.close();
            // Keep the previous record instead of erasing it: the next launch
            // truncates the file at startup, so a record that is only read
            // once is lost as soon as the following launch does not crash.
            java.io.File keep = new java.io.File(dir, "chitoge_diag_prev.log");
            if (keep.exists()) keep.delete();
            if (!f.renameTo(keep)) {
                java.io.RandomAccessFile raf = new java.io.RandomAccessFile(f, "rw");
                raf.setLength(0);
                raf.close();
            }
        } catch (Throwable t) {
            Log.e(TAG, "diag record dump failed: " + t);
        }
    }
}
