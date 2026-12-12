// The Android front end's messages: what the app (Java activity and its JNI library, native/app) tells the host's front end (native/host/front_android.c), and what the host asks back.
// One fixed-size record per message. Two transports carry them, the same records in both (README.md, "Process model"):
//   process  the host is its own process (the dmhost executable, started by the app): records travel over two SOCK_SEQPACKET socket pairs the app hands the child as
//            fd DMF_FD_CTL (control: app -> host events, host -> app requests and their answers) and fd DMF_FD_FRAME (frames: host -> app pictures, app -> host releases).
//            A file descriptor that goes with a record (a fence, a picture's AHardwareBuffer) follows it on the same socket (SCM_RIGHTS / AHardwareBuffer_sendHandleToUnixSocket).
//   inproc   the host is a library in the app's process: dmf_host_post() takes each record by direct call, and a surface record carries the ANativeWindow* itself (DMF_SURFACE_WINDOW).
// Plain C, no host or Android headers, so both sides and the tests include it.
#pragma once
#include <stdint.h>

#define DMF_VERSION 1
#define DMF_FD_CTL 3     // process transport: the child's control socket
#define DMF_FD_FRAME 4   // process transport: the child's frame socket

enum {
    // app -> host (control)
    DMF_HELLO = 1,        // a = DMF_VERSION; the first record. The host answers DMF_HELLO with its own version
    DMF_DISPLAY,          // the display: a = width, b = height (pixels, as the device is held now), c = refresh rate in millihertz
    DMF_SURFACE,          // a window to present to: a = width, b = height in pixels; inproc: win = the ANativeWindow* (the app holds a reference until DMF_SURFACE_LOST returns)
    DMF_SURFACE_LOST,     // the window is going away (surfaceDestroyed): answered by DMF_SURFACE_LOST once the host no longer presents to it
    DMF_RESIZE,           // the window's size changed: a = width, b = height
    DMF_FOCUS,            // a = DMF_FOCUS_*: the activity's lifecycle, the order of front_ios.m's scene events
    DMF_PAD,              // a controller's state: a = the controller's InputDevice id, buttons = DM_BTN_* by position (dm_input.h), f[0..3] = lx, ly, rx, ry in -1..1 (y up), name = its name
    DMF_PAD_GONE,         // a = the InputDevice id of a controller that went away
    DMF_TOUCH,            // the touch points now down: n points of (id = the pointer id, x, y = pixels in the surface); n = 0: all lifted
    DMF_TEXT_ANSWER,      // the answer to DMF_TEXT_ASK: a = 1 confirmed, 0 cancelled; text = the UTF-8 result
    DMF_MESSAGE_ANSWER,   // the answer to DMF_MESSAGE_ASK: a = 1 closed
    DMF_QUIT,             // the player left the game (the activity finishes): the host ends as at a graceful exit
    // host -> app (control)
    DMF_TEXT_ASK = 64,    // software keyboard: name = the heading (the title, else the sub text, else the guide), text = the initial text, a = max characters (0 no limit). The guest thread waits for DMF_TEXT_ANSWER
    DMF_MESSAGE_ASK,      // error applet: name = title, text = the message. The guest thread waits for DMF_MESSAGE_ANSWER
    DMF_PICTURE_SHAPE,    // the picture's shape changed: a = width, b = height (front_picture_shape), so the app can lay touches out on it
    // host -> app (frame socket)
    DMF_FRAME = 96,       // a picture: a = its id (the host's image slot), b = 1 when a fence fd follows; then the AHardwareBuffer (AHardwareBuffer_sendHandleToUnixSocket)
    // app -> host (frame socket)
    DMF_RELEASE = 112,    // picture a is no longer shown: b = 1 when a release-fence fd follows
};
enum { DMF_FOCUS_RESIGN = 0, DMF_FOCUS_BACKGROUND = 1, DMF_FOCUS_FOREGROUND = 2, DMF_FOCUS_ACTIVE = 3 };   // onPause, onStop, onStart, onResume

#define DMF_TOUCH_MAX 10
typedef struct { int32_t id; float x, y; } dmf_point;

typedef struct {
    uint32_t type;
    int32_t a, b, c;
    uint64_t buttons;
    float f[4];
    uint64_t win;                       // inproc DMF_SURFACE: the ANativeWindow*; 0 in the process transport
    int32_t n;
    dmf_point pt[DMF_TOUCH_MAX];
    char name[96];
    char text[512];
} dmf_msg;
