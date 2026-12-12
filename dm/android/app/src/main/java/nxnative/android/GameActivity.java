package nxnative.android;

import android.annotation.SuppressLint;
import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.hardware.input.InputManager;
import android.os.Build;
import android.os.Bundle;
import android.text.InputFilter;
import android.util.Log;
import android.view.Display;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.EditText;
import android.widget.Toast;
import java.nio.charset.StandardCharsets;

/**
 * The game: a full-screen SurfaceView whose window goes to the host (NativeHost.surface), the activity's lifecycle (NativeHost.focus: pause, stop, start, resume, the order of the
 * iPhone app's scene events), controllers (PadInput) and touches, and the dialogs the host asks for (software keyboard, error message). The host is started once, by the first
 * onCreate, and outlives the activity's configuration changes (the manifest keeps the activity across them).
 */
public final class GameActivity extends Activity implements SurfaceHolder.Callback, NativeHost.Listener, InputManager.InputDeviceListener {
    private static final String TAG = "dmapp";
    private SurfaceView view;
    private final PadInput pads = new PadInput();
    private InputManager inputManager;
    private boolean haveSurface;
    private final int[] ids = new int[10];
    private final float[] xs = new float[10], ys = new float[10];

    @Override
    @SuppressLint("ClickableViewAccessibility")   // touches are the game's, never a click
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) getWindow().setDecorFitsSystemWindows(false);
        getWindow().getAttributes().layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        view = new SurfaceView(this);
        view.getHolder().addCallback(this);
        view.setFocusable(true);
        view.setFocusableInTouchMode(true);
        view.setOnTouchListener((v, e) -> { touch(e); return true; });
        setContentView(view);
        NativeHost.setListener(this);
        inputManager = (InputManager) getSystemService(Context.INPUT_SERVICE);
        inputManager.registerInputDeviceListener(this, null);
        if (!NativeHost.running()) {
            GameFiles f = new GameFiles(this);
            String problem = f.problem();
            if (problem != null) { Toast.makeText(this, problem, Toast.LENGTH_LONG).show(); finish(); return; }
            f.rotateLog();
            int rc = NativeHost.launch(f.hostPath(), f.args(), f.env(), getFilesDir().getPath(), f.log().getPath());
            if (rc != 0) { Toast.makeText(this, "The game could not start (" + rc + "): see the log", Toast.LENGTH_LONG).show(); finish(); return; }
        }
        sendDisplay();
    }

    @Override
    protected void onDestroy() {
        inputManager.unregisterInputDeviceListener(this);
        NativeHost.setListener(null);
        super.onDestroy();
    }

    private void hideBars() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            WindowInsetsController c = getWindow().getInsetsController();
            if (c != null) {
                c.hide(WindowInsets.Type.systemBars());
                c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        } else {
            getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                    | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_LAYOUT_STABLE | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
        }
    }

    @SuppressWarnings("deprecation")
    private void sendDisplay() {
        Display d = Build.VERSION.SDK_INT >= Build.VERSION_CODES.R ? getDisplay() : getWindowManager().getDefaultDisplay();
        if (d == null) return;
        Display.Mode m = d.getMode();
        int w = m.getPhysicalWidth(), h = m.getPhysicalHeight();
        NativeHost.display(Math.max(w, h), Math.min(w, h), Math.round(m.getRefreshRate() * 1000f));   // landscape, as the game is shown
    }

    // ---- lifecycle ----
    @Override protected void onStart() { super.onStart(); NativeHost.focus(NativeHost.FOCUS_FOREGROUND); }
    @Override protected void onResume() { super.onResume(); hideBars(); NativeHost.focus(NativeHost.FOCUS_ACTIVE); view.requestFocus(); }
    @Override protected void onPause() { NativeHost.focus(NativeHost.FOCUS_RESIGN); pads.clearHeld(); super.onPause(); }
    @Override protected void onStop() { NativeHost.focus(NativeHost.FOCUS_BACKGROUND); super.onStop(); }
    @Override public void onWindowFocusChanged(boolean focus) { super.onWindowFocusChanged(focus); if (focus) hideBars(); }
    @Override public void onConfigurationChanged(android.content.res.Configuration c) { super.onConfigurationChanged(c); sendDisplay(); }

    // ---- the window ----
    @Override public void surfaceCreated(SurfaceHolder h) {}
    @Override
    public void surfaceChanged(SurfaceHolder h, int format, int w, int hgt) {
        if (!haveSurface) { NativeHost.surface(h.getSurface(), w, hgt); haveSurface = true; }
        else NativeHost.resize(w, hgt);
        Log.i(TAG, "surface " + w + "x" + hgt);
    }
    @Override
    public void surfaceDestroyed(SurfaceHolder h) {
        if (haveSurface) NativeHost.surfaceLost();
        haveSurface = false;
    }

    // ---- input ----
    @Override
    public boolean dispatchKeyEvent(KeyEvent e) {
        if (pads.key(e)) return true;
        return super.dispatchKeyEvent(e);
    }
    @Override
    public boolean dispatchGenericMotionEvent(MotionEvent e) {
        if (pads.motion(e)) return true;
        return super.dispatchGenericMotionEvent(e);
    }
    @Override public void onInputDeviceAdded(int id) {}
    @Override public void onInputDeviceChanged(int id) {}
    @Override public void onInputDeviceRemoved(int id) { pads.removed(id); }

    private void touch(MotionEvent e) {
        if ((e.getSource() & InputDevice.SOURCE_TOUCHSCREEN) != InputDevice.SOURCE_TOUCHSCREEN) return;
        int act = e.getActionMasked(), gone = -1, n = 0;
        if (act == MotionEvent.ACTION_UP || act == MotionEvent.ACTION_CANCEL) { NativeHost.touch(0, ids, xs, ys); return; }
        if (act == MotionEvent.ACTION_POINTER_UP) gone = e.getActionIndex();
        for (int i = 0; i < e.getPointerCount() && n < ids.length; i++) {
            if (i == gone) continue;
            ids[n] = e.getPointerId(i); xs[n] = e.getX(i); ys[n] = e.getY(i); n++;
        }
        NativeHost.touch(n, ids, xs, ys);
    }

    @Override
    @SuppressWarnings("deprecation")
    public void onBackPressed() {   // the system's back gesture (a controller's BACK is the game's minus button, PadInput)
        new AlertDialog.Builder(this).setTitle(R.string.quit_title)
                .setPositiveButton(R.string.quit, (d, w) -> NativeHost.quit())
                .setNegativeButton(R.string.cancel, null).show();
    }

    // ---- the host's records ----
    @Override
    public void onHostEvent(int type, int a, int b, String name, String text) {
        switch (type) {
            case NativeHost.HELLO: Log.i(TAG, "host speaks version " + a); break;
            case NativeHost.TEXT_ASK: askText(name, text, a); break;
            case NativeHost.MESSAGE_ASK:
                new AlertDialog.Builder(this).setTitle(name).setMessage(text).setCancelable(false)
                        .setPositiveButton(R.string.ok, (d, w) -> NativeHost.answerMessage()).show();
                break;
            case NativeHost.EXITED:
                if (a != 0) Toast.makeText(this, "The game ended (status " + a + "): see the log", Toast.LENGTH_LONG).show();
                finish();
                break;
            default: break;   // SURFACE_LOST, PICTURE_SHAPE: nothing for the activity to do (the host lays touches out itself)
        }
    }

    private void askText(String title, String initial, int maxChars) {
        EditText edit = new EditText(this);
        edit.setSingleLine(false);
        edit.setText(initial);
        if (maxChars > 0) edit.setFilters(new InputFilter[] { new InputFilter.LengthFilter(maxChars) });
        new AlertDialog.Builder(this).setTitle(title).setView(edit).setCancelable(false)
                .setPositiveButton(R.string.ok, (d, w) -> NativeHost.answerText(true, edit.getText().toString().getBytes(StandardCharsets.UTF_8)))
                .setNegativeButton(R.string.cancel, (d, w) -> NativeHost.answerText(false, new byte[0])).show();
    }
}
