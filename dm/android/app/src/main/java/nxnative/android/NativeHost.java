package nxnative.android;

import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Surface;

/**
 * The app's native library (native/app/dmapp_jni.c): it starts the host and carries the activity's records to it (native/common/dmfront_proto.h). Every call may come from the
 * main thread; none blocks on the host except surfaceLost in the in-process transport, which returns once the replay no longer presents to the window.
 */
final class NativeHost {
    static { System.loadLibrary("dmapp"); }

    // dmfront_proto.h's record types the app hears, and the library's own end event
    static final int HELLO = 1, SURFACE_LOST = 4, TEXT_ASK = 64, MESSAGE_ASK = 65, PICTURE_SHAPE = 66, EXITED = 1000;
    // dmfront_proto.h's DMF_FOCUS_*: onPause, onStop, onStart, onResume
    static final int FOCUS_RESIGN = 0, FOCUS_BACKGROUND = 1, FOCUS_FOREGROUND = 2, FOCUS_ACTIVE = 3;

    /** What the activity does with the host's records, on the main thread. */
    interface Listener { void onHostEvent(int type, int a, int b, String name, String text); }

    private static final Handler MAIN = new Handler(Looper.getMainLooper());
    private static Listener listener;
    private static boolean running;

    static void setListener(Listener l) { listener = l; }
    static boolean running() { return running; }

    /** Starts the host: host = the program (process) or library (inproc) path, args = its argv, env = KEY=VALUE entries, cwd = its working folder, log = its stderr. 0 = started. */
    static int launch(String host, String[] args, String[] env, String cwd, String log) {
        int rc = start(host, args, env, cwd, log);
        running = rc == 0;
        return rc;
    }

    // Called by the library's event thread
    @SuppressWarnings("unused")
    private static void onHostEvent(int type, int a, int b, byte[] name, byte[] text) {
        String n = new String(name, java.nio.charset.StandardCharsets.UTF_8), t = new String(text, java.nio.charset.StandardCharsets.UTF_8);
        if (type == EXITED) Log.i("dmapp", "host ended, status " + a);
        MAIN.post(() -> {
            if (type == EXITED) running = false;
            if (listener != null) listener.onHostEvent(type, a, b, n, t);
        });
    }

    private static native int start(String host, String[] args, String[] env, String cwd, String log);
    static native int transport();   // 0 process, 1 inproc
    static native void display(int width, int height, int milliHz);
    static native void surface(Surface surface, int width, int height);
    static native void surfaceLost();
    static native void resize(int width, int height);
    static native void focus(int event);
    static native void pad(int device, long buttons, float lx, float ly, float rx, float ry, boolean nintendo, byte[] name);
    static native void padGone(int device);
    static native void touch(int n, int[] ids, float[] xs, float[] ys);
    static native void answerText(boolean ok, byte[] utf8);
    static native void answerMessage();
    static native void quit();

    private NativeHost() {}
}
