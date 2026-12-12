// The Vulkan replay's entry points for a platform front end (the Android app): the window the frames are presented to. VULKAN.md ("Presentation") documents them.
// These three signatures are stable: the Android front end is written against them. Plain C, no Vulkan types, so a front end can include it without the Vulkan headers.
// Threading: call them from the front end's UI thread (the surface callbacks); the replay takes its own lock and presents from the thread that submits frames.
#pragma once
#ifdef __cplusplus
extern "C" {
#endif

// A window to present to: anative_window is an ANativeWindow* (the surface vkCreateAndroidSurfaceKHR makes holds its own reference while it lives; the front end keeps the
// window valid until vkr_front_surface_lost returns), width and height its size in pixels, used when the surface reports no size. Makes the VkSurfaceKHR (VK_KHR_android_surface) and the swapchain at the next present. 1 = the surface is made, 0 = it could not be
// (a red line says why). Calling it again with a new window replaces the old surface. On platforms other than Android it returns 0.
int vkr_front_surface_android(void *anative_window, int width, int height);
// The window is going away (surfaceDestroyed): the swapchain and surface are destroyed before this returns; frames finished from now on are not presented until a new surface.
void vkr_front_surface_lost(void);
// The window's size changed (surfaceChanged): the swapchain is remade at the next present.
void vkr_front_resize(int width, int height);

#ifdef __cplusplus
}
#endif
