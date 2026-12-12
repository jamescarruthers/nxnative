# The app's native libraries, staged for Gradle (build.gradle's jniLibs folder): make -C dm/android/app/native GAME=<base game title ID> [TRANSPORT=process|inproc] [GFX=vk|null]
#   libdmapp.so   the JNI library (app/dmapp_jni.c, app/presenter.cpp), built here with the NDK
#   libdmhost.so  the host. process (default): dm/host/Makefile.linux's TARGET=android dmhost (the host with this app's front end, host/front_android.c and
#                 host/frame_bridge_android.c, and the Vulkan replay unless GFX=null), packed under a library's name so that the package installer puts it in the app's native
#                 library folder, the one place an app may run a program from. inproc: HOST_LIB=<the host built as a shared library>, which Makefile.linux does not make yet
#                 (README.md, Host changes)
# Outputs under $(OUT) (default ../build/native, git-ignored): jniLibs/arm64-v8a/ and the objects. The NDK is $(NDK) (default the host Makefile's); the prebuilt folder follows the
# machine, and the host's build is given the same one.
NDK ?= $(or $(ANDROID_NDK_HOME),/opt/ndk/android-ndk-r27c)
HOSTTAG ?= $(if $(filter Darwin,$(shell uname -s)),darwin-x86_64,linux-x86_64)
API = 29
BIN = $(NDK)/toolchains/llvm/prebuilt/$(HOSTTAG)/bin
CC = $(BIN)/aarch64-linux-android$(API)-clang
CXX = $(BIN)/aarch64-linux-android$(API)-clang++
TRANSPORT ?= process
OUT ?= ../build/native
JNI = $(OUT)/jniLibs/arm64-v8a
O = $(OUT)/obj/$(TRANSPORT)
CFLAGS = -O2 -g -Wall -Wextra -Werror -fPIC -fstack-protector-strong
ifeq ($(TRANSPORT),inproc)
CFLAGS += -DDMAPP_INPROC
else ifneq ($(TRANSPORT),process)
$(error TRANSPORT must be process or inproc)
endif
LDFLAGS = -shared -Wl,-z,defs -Wl,-z,max-page-size=16384 -Wl,--build-id=sha1

.PHONY: all app host check clean FORCE
all: app host
app: $(JNI)/libdmapp.so

$(O)/dmapp_jni.o: app/dmapp_jni.c app/presenter.h common/dmfront_proto.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -std=gnu11 -c $< -o $@
$(O)/presenter.o: app/presenter.cpp app/presenter.h common/dmfront_proto.h Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CFLAGS) -std=c++17 -fno-exceptions -fno-rtti -c $< -o $@
# Linked by clang, not clang++: presenter.cpp uses no C++ library, so the app ships none
$(JNI)/libdmapp.so: $(O)/dmapp_jni.o $(O)/presenter.o
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS) -o $@ $^ -landroid -lnativewindow -llog

ifeq ($(TRANSPORT),process)
ifeq ($(strip $(GAME)),)
host:
	$(error GAME is not set: make GAME=<base game title ID>)
else
host: FORCE
	$(MAKE) -C ../../../host -f Makefile.linux GAME=$(GAME) TARGET=android NDK=$(NDK) NDK_HOST=$(HOSTTAG) $(if $(GFX),GFX=$(GFX)) dmhost
	@mkdir -p $(JNI)
	cp ../../../host/gen/android/$(GAME)/dmhost $(JNI)/libdmhost.so
endif
else
host: FORCE
	@test -n "$(HOST_LIB)" -a -f "$(HOST_LIB)" || { echo "TRANSPORT=inproc needs HOST_LIB=<the host built as a shared library>: dm/android/app/README.md, Host changes" >&2; exit 1; }
	@mkdir -p $(JNI)
	cp "$(HOST_LIB)" $(JNI)/libdmhost.so
endif

# What can be checked without a phone: both transports of the JNI library build (the host, with the front end compiled against the host's headers, is the host target's)
check:
	$(MAKE) TRANSPORT=process OUT=$(OUT)/check app
	$(MAKE) TRANSPORT=inproc OUT=$(OUT)/check app
	$(BIN)/llvm-readelf -d $(OUT)/check/jniLibs/arm64-v8a/libdmapp.so | grep -q 'NEEDED.*libandroid.so'

clean:
	rm -rf $(OUT)
