# The host for the Android app (process transport): dm/host/Makefile.linux's own host, with the app's front end (host/front_android.c, host/frame_bridge_android.c) linked in
# place of linux/front_linux.c. Read after Makefile.linux, from dm/host, so every variable (objects, flags, libraries, the profile header) is that file's:
#   make -C dm/host -f Makefile.linux -f ../android/app/native/host.mk GAME=<base game title ID> TARGET=android dmhost-app
# Output: gen/android/<GAME>/dmhost-app (git-ignored with the rest of gen/). Interim: once Makefile.linux links these files itself on TARGET=android (README.md, Host changes),
# this file goes and the app packs gen/android/<GAME>/dmhost. When Makefile.linux links the Vulkan replay (dm/gfx/vkr) in place of linux/gfx_null_linux.c, this host has it too.
ifneq ($(TARGET),android)
$(error host.mk is for TARGET=android)
endif
APP_NATIVE = ../android/app/native
APP_HOST_SRC = front_android.c frame_bridge_android.c
APP_HOST_OBJ = $(filter-out %/linux/front_linux.c.o,$(HOST_OBJ)) $(foreach s,$(APP_HOST_SRC),$(OBJ_DIR)/app/$(s).o)
APP_HOST_BIN = $(O)/$(GAME)/dmhost-app
$(OBJ_DIR)/app/%.c.o: $(APP_NATIVE)/host/%.c $(APP_NATIVE)/common/dmfront_proto.h $(wildcard $(APP_NATIVE)/host/*.h) $(COMPAT) $(APP_NATIVE)/host.mk | $(GAME_H)
	@mkdir -p $(dir $@)
	$(LCC) $(HOST_CFLAGS) -I$(APP_NATIVE)/common -I$(APP_NATIVE)/host -I../gfx/vkr -MMD -MP -c $< -o $@
# The link of Makefile.linux's $(HOST_BIN), with libandroid and libnativewindow for the AImageReader's window; no --check-tables run (nothing here runs an Android executable)
$(APP_HOST_BIN): $(APP_HOST_OBJ) $(VPX_LIB) $(DAV1D_LIB) $(OPUS_LIB) linux/compat.c linux/dispatch.c linux/blocks.c linux/audiotoolbox.c $(COMPAT) Makefile.linux $(APP_NATIVE)/host.mk
	$(LCC) $(CFLAGS) -o $@ $(APP_HOST_OBJ) $(VPX_LIB) $(DAV1D_LIB) $(OPUS_LIB) $(TARGET_LIBS) -landroid -lnativewindow
.PHONY: dmhost-app
dmhost-app: $(APP_HOST_BIN)
ifneq ($(strip $(GAME)),)
-include $(foreach s,$(APP_HOST_SRC),$(OBJ_DIR)/app/$(s).d)
endif
