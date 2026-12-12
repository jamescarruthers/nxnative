# Phase 0 Android probes: arm64-v8a, API 29, built with the NDK.
#   make              build all probes for Android into build/android/
#   make host-check   build va_reserve and tls_slot for glibc arm64 and run them under qemu
#   make clean
ANDROID_NDK_HOME ?= /opt/ndk/android-ndk-r27c
API      ?= 29
HOSTTAG  ?= linux-x86_64
NDK_BIN  := $(ANDROID_NDK_HOME)/toolchains/llvm/prebuilt/$(HOSTTAG)/bin
CC       := $(NDK_BIN)/aarch64-linux-android$(API)-clang
CFLAGS   ?= -O2 -g -Wall -Wextra -std=gnu11
LDFLAGS  ?=

GLIBC_CC ?= aarch64-linux-gnu-gcc
QEMU     ?= qemu-aarch64-static -L /usr/aarch64-linux-gnu

OUT  := build/android
HOUT := build/glibc

all: $(OUT)/vk_pool $(OUT)/vk_features $(OUT)/va_reserve $(OUT)/tls_slot \
     $(OUT)/libtlsprobe_ie.so $(OUT)/libtlsprobe_gd.so

$(OUT) $(HOUT):
	mkdir -p $@

$(OUT)/vk_pool: vk_pool.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS) -lvulkan -landroid -llog

$(OUT)/vk_features: vk_features.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS) -lvulkan

$(OUT)/va_reserve: va_reserve.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

$(OUT)/tls_slot: tls_slot.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS) -ldl

$(OUT)/libtlsprobe_ie.so: tls_slot_lib.c | $(OUT)
	$(CC) $(CFLAGS) -DTLS_IE -fPIC -shared -o $@ $<

$(OUT)/libtlsprobe_gd.so: tls_slot_lib.c | $(OUT)
	$(CC) $(CFLAGS) -fPIC -shared -o $@ $<

# glibc arm64 smoke test under qemu: va_reserve and the parts of tls_slot that are not bionic's.
host-check: $(HOUT)/va_reserve $(HOUT)/tls_slot $(HOUT)/libtlsprobe_ie.so $(HOUT)/libtlsprobe_gd.so
	$(QEMU) $(HOUT)/va_reserve
	$(QEMU) $(HOUT)/tls_slot

$(HOUT)/va_reserve: va_reserve.c | $(HOUT)
	$(GLIBC_CC) $(CFLAGS) -o $@ $<

$(HOUT)/tls_slot: tls_slot.c | $(HOUT)
	$(GLIBC_CC) $(CFLAGS) -pthread -o $@ $< -ldl

$(HOUT)/libtlsprobe_ie.so: tls_slot_lib.c | $(HOUT)
	$(GLIBC_CC) $(CFLAGS) -DTLS_IE -fPIC -shared -o $@ $<

$(HOUT)/libtlsprobe_gd.so: tls_slot_lib.c | $(HOUT)
	$(GLIBC_CC) $(CFLAGS) -fPIC -shared -o $@ $<

clean:
	rm -rf build

.PHONY: all host-check clean
