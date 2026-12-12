// Linux / Android compat (dm/host/linux): the one CoreFoundation use that is not Apple-specific in kind, the app's Info dictionary (main.c's commit line, session_events.c's
// start event): CFBundleGetMainBundle / CFBundleGetValueForInfoDictionaryKey with string values. A Linux program has no bundle, so the dictionary is the environment: the value of
// key K is DM_INFO_<K> (DM_INFO_DMCommit, DM_INFO_DMTitleID, DM_INFO_CFBundleShortVersionString, DM_INFO_DMChain), which the packer's launcher or the Android front end sets;
// unset, the key is absent, as for a Mac run outside an app. Nothing else of CoreFoundation is declared: other uses (CFURL, CFTimeZone, CGImage) have Linux branches (linux/compat.c).
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
#include <stdint.h>
typedef const struct dm_cf_object *CFTypeRef, *CFStringRef;
typedef const struct dm_cf_bundle *CFBundleRef;
typedef long CFIndex;
typedef unsigned long CFTypeID;
typedef unsigned char Boolean, UInt8;
typedef uint32_t CFStringEncoding;
#define kCFStringEncodingUTF8 ((CFStringEncoding)0x08000100)
CFStringRef dm_cf_string_literal(const char *s);   // a constant string; the same text gives the same object
#define CFSTR(s) dm_cf_string_literal("" s "")
CFBundleRef CFBundleGetMainBundle(void);
CFTypeRef CFBundleGetValueForInfoDictionaryKey(CFBundleRef bundle, CFStringRef key);   // owned by the bundle, as on Apple: not released
CFTypeID CFGetTypeID(CFTypeRef v);
CFTypeID CFStringGetTypeID(void);
Boolean CFStringGetCString(CFStringRef s, char *buf, CFIndex size, CFStringEncoding enc);
