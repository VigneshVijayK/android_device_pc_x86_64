package org.lineageos.pcusblock;

import android.app.Application;
import android.app.KeyguardManager;
import android.os.SystemProperties;
import android.util.Log;

/**
 * Persistent: publishes the lock screen's state from boot in sys.pc.usb_lock.locked ("1" locked, "0" unlocked), for
 * the USB protection while locked (pc-usb-lock.rc). It only publishes; whether new USB devices are kept off is
 * decided by init from persist.sys.pc.usb_lock.enabled. The keyguard's state is the window manager's, the same for
 * every user, so the system user's process sees the person's lock screen (HSUM, user 10).
 */
public class UsbLockApp extends Application {
    private static final String TAG = "PcUsbLock";
    private static final String PROP_LOCKED = "sys.pc.usb_lock.locked";

    @Override
    public void onCreate() {
        super.onCreate();
        KeyguardManager keyguard = getSystemService(KeyguardManager.class);
        publish(keyguard.isKeyguardLocked());
        keyguard.addKeyguardLockedStateListener(getMainExecutor(), this::publish);
    }

    private void publish(boolean isLocked) {
        try {
            SystemProperties.set(PROP_LOCKED, isLocked ? "1" : "0");
        } catch (RuntimeException e) {
            Log.w(TAG, "could not publish the lock state: " + e.getMessage());
        }
    }
}
