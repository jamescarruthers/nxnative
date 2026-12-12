// The process transport's pictures (frame_bridge_android.c): the window the replay presents to is this process's AImageReader, and each picture goes to the app.
#pragma once
void fbridge_init(int frame_fd);            // the frame socket (DMF_FD_FRAME); starts the thread that takes the app's releases
void *fbridge_open(int width, int height);  // a new reader of that size (the old one closed): its ANativeWindow*, NULL when it could not be made
void fbridge_close(void);                   // no reader: after vkr_front_surface_lost, so the swapchain no longer uses its window
