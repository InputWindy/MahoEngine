package org.maho.runtime;

import android.app.NativeActivity;
import android.os.Build;
import android.os.Bundle;
import android.window.OnBackInvokedCallback;
import android.window.OnBackInvokedDispatcher;
import org.maho.hal.MahoInput;

/** Keep the NDK lifecycle and native state bundle owned by NativeActivity. */
public final class MahoActivity extends NativeActivity {
    public final MahoInput mahoInput = new MahoInput(this);
    private Runnable unregisterBack;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        if (Build.VERSION.SDK_INT >= 33) {
            unregisterBack = Api33.register(this);
        }
    }

    @Override
    protected void onPause() {
        mahoInput.pause();
        super.onPause();
    }

    @Override
    protected void onResume() {
        super.onResume();
        mahoInput.resume();
    }

    @Override
    protected void onDestroy() {
        mahoInput.close();
        if (unregisterBack != null) {
            unregisterBack.run();
            unregisterBack = null;
        }
        super.onDestroy();
    }

    @Override
    @SuppressWarnings("deprecation")
    public void onBackPressed() {
        if (!mahoInput.dismissText()) finish();
    }

    @Override
    @SuppressWarnings("deprecation")
    public void onTrimMemory(int level) {
        super.onTrimMemory(level);
        // UI_HIDDEN alone is a visibility change. Forward memory pressure through
        // NativeActivity's existing onLowMemoryNative -> APP_CMD_LOW_MEMORY path.
        if ((level > 0 && level < TRIM_MEMORY_UI_HIDDEN) || level >= TRIM_MEMORY_BACKGROUND) {
            super.onLowMemory();
        }
    }

    // Keep API 33 types out of the class loaded by older devices.
    private static final class Api33 {
        static Runnable register(MahoActivity activity) {
            OnBackInvokedDispatcher dispatcher = activity.getOnBackInvokedDispatcher();
            OnBackInvokedCallback callback = activity::onBackPressed;
            dispatcher.registerOnBackInvokedCallback(OnBackInvokedDispatcher.PRIORITY_DEFAULT, callback);
            return () -> dispatcher.unregisterOnBackInvokedCallback(callback);
        }
    }
}
