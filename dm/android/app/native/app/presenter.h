// The process transport's presenter (presenter.cpp): shows the host's pictures on the SurfaceView's window and gives each back when it is off screen.
#pragma once
#include <android/native_window.h>
#include <android/hardware_buffer.h>
#ifdef __cplusplus
extern "C" {
#endif
void presenter_init(int frame_fd);                       // the app's end of the frame socket; starts the thread that receives the pictures
void presenter_window(ANativeWindow *win, int w, int h); // a window to show them on (NULL: none any more). The presenter takes its own child surface of it
void presenter_size(int w, int h);                       // the window's new size: the pictures are scaled to it
#ifdef __cplusplus
}
#endif
