package nxnative.android;

import android.util.SparseArray;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import java.nio.charset.StandardCharsets;

/**
 * Controllers: Android's key codes and axes, by position, into the host's buttons (dm/host/dm_input.h, nn::hid::NpadButton bits) and sticks, one state per input device.
 * Android names a controller's face buttons by an Xbox pad's positions (BUTTON_A bottom, B right, X left, Y top); the Switch's are right A, bottom B, top X, left Y, so each goes to
 * the Switch button at its place. The host turns them into the letters' buttons when the player chose "Buttons by letter" (DM_PAD_LETTERS), except for Nintendo controllers,
 * whose letters are already at the Switch's places (the flag sent with each state). Slots, players, dead zones: the host's (native/host/front_android.c).
 */
final class PadInput {
    // dm_input.h
    static final long A = 1L, B = 1L << 1, X = 1L << 2, Y = 1L << 3, LS = 1L << 4, RS = 1L << 5, L = 1L << 6, R = 1L << 7, ZL = 1L << 8, ZR = 1L << 9,
            PLUS = 1L << 10, MINUS = 1L << 11, LEFT = 1L << 12, UP = 1L << 13, RIGHT = 1L << 14, DOWN = 1L << 15;
    private static final int NINTENDO_VENDOR = 0x057e;

    private static final class Pad {
        long keys, hat, triggers;
        float lx, ly, rx, ry;
        boolean nintendo;
        byte[] name;
    }
    private final SparseArray<Pad> pads = new SparseArray<>();

    static boolean isPad(InputDevice d) {
        if (d == null || d.isVirtual()) return false;
        int s = d.getSources();
        return (s & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD || (s & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
    }

    static long button(int keyCode) {
        switch (keyCode) {
            case KeyEvent.KEYCODE_BUTTON_A: return B;   // bottom
            case KeyEvent.KEYCODE_BUTTON_B: return A;   // right
            case KeyEvent.KEYCODE_BUTTON_X: return Y;   // left
            case KeyEvent.KEYCODE_BUTTON_Y: return X;   // top
            case KeyEvent.KEYCODE_BUTTON_L1: return L;
            case KeyEvent.KEYCODE_BUTTON_R1: return R;
            case KeyEvent.KEYCODE_BUTTON_L2: return ZL;
            case KeyEvent.KEYCODE_BUTTON_R2: return ZR;
            case KeyEvent.KEYCODE_BUTTON_THUMBL: return LS;
            case KeyEvent.KEYCODE_BUTTON_THUMBR: return RS;
            case KeyEvent.KEYCODE_BUTTON_START: return PLUS;
            case KeyEvent.KEYCODE_BUTTON_SELECT: case KeyEvent.KEYCODE_BACK: return MINUS;   // some controllers send BACK for their select / view button
            case KeyEvent.KEYCODE_DPAD_LEFT: return LEFT;
            case KeyEvent.KEYCODE_DPAD_UP: return UP;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return RIGHT;
            case KeyEvent.KEYCODE_DPAD_DOWN: return DOWN;
            default: return 0;
        }
    }

    private Pad pad(InputDevice d) {
        Pad p = pads.get(d.getId());
        if (p == null) {
            p = new Pad();
            p.nintendo = d.getVendorId() == NINTENDO_VENDOR;
            p.name = d.getName().getBytes(StandardCharsets.UTF_8);
            pads.put(d.getId(), p);
        }
        return p;
    }

    private void send(int id, Pad p) {
        NativeHost.pad(id, p.keys | p.hat | p.triggers, p.lx, p.ly, p.rx, p.ry, p.nintendo, p.name);
    }

    /** A key of a controller: true when it was one of the host's buttons (the event is then the game's). */
    boolean key(KeyEvent e) {
        InputDevice d = e.getDevice();
        if (!isPad(d)) return false;
        long b = button(e.getKeyCode());
        if (b == 0) return false;
        if (e.getRepeatCount() > 0) return true;
        Pad p = pad(d);
        if (e.getAction() == KeyEvent.ACTION_DOWN) p.keys |= b; else if (e.getAction() == KeyEvent.ACTION_UP) p.keys &= ~b;
        send(d.getId(), p);
        return true;
    }

    private static float axis(MotionEvent e, InputDevice d, int a) {
        InputDevice.MotionRange r = d.getMotionRange(a, e.getSource());
        return r == null ? 0f : e.getAxisValue(a);   // the host applies its own dead zone (stick_deadzone.h); Android's flat region is not applied twice
    }

    /** A controller's axes: sticks (Y up, as the Switch's), the hat as the direction pad, analogue triggers as ZL / ZR. */
    boolean motion(MotionEvent e) {
        InputDevice d = e.getDevice();
        if (!isPad(d) || (e.getSource() & InputDevice.SOURCE_JOYSTICK) != InputDevice.SOURCE_JOYSTICK || e.getAction() != MotionEvent.ACTION_MOVE) return false;
        Pad p = pad(d);
        p.lx = axis(e, d, MotionEvent.AXIS_X);
        p.ly = -axis(e, d, MotionEvent.AXIS_Y);
        // The right stick: Z / RZ on most controllers (Android's default layout), RX / RY on some
        boolean zrz = d.getMotionRange(MotionEvent.AXIS_RZ, e.getSource()) != null;
        p.rx = zrz ? axis(e, d, MotionEvent.AXIS_Z) : axis(e, d, MotionEvent.AXIS_RX);
        p.ry = -(zrz ? axis(e, d, MotionEvent.AXIS_RZ) : axis(e, d, MotionEvent.AXIS_RY));
        float hx = axis(e, d, MotionEvent.AXIS_HAT_X), hy = axis(e, d, MotionEvent.AXIS_HAT_Y);
        p.hat = (hx < -0.5f ? LEFT : 0) | (hx > 0.5f ? RIGHT : 0) | (hy < -0.5f ? UP : 0) | (hy > 0.5f ? DOWN : 0);
        float lt = Math.max(axis(e, d, MotionEvent.AXIS_LTRIGGER), axis(e, d, MotionEvent.AXIS_BRAKE));
        float rt = Math.max(axis(e, d, MotionEvent.AXIS_RTRIGGER), axis(e, d, MotionEvent.AXIS_GAS));
        p.triggers = (lt > 0.5f ? ZL : 0) | (rt > 0.5f ? ZR : 0);
        send(d.getId(), p);
        return true;
    }

    void removed(int deviceId) {
        if (pads.get(deviceId) == null) return;
        pads.remove(deviceId);
        NativeHost.padGone(deviceId);
    }

    /** The activity lost focus: the host releases every button itself; the next state is sent whole. */
    void clearHeld() {
        for (int i = 0; i < pads.size(); i++) { Pad p = pads.valueAt(i); p.keys = p.hat = p.triggers = 0; }
    }
}
