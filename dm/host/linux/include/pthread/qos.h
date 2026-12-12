// Linux / Android compat (dm/host/linux): Darwin's quality-of-service classes (pthread/qos.h). Linux has no QoS: a thread's class is kept so pthread_get_qos_class_np
// reads back what the thread set, and is applied as the thread's nice value (setpriority on its tid; Android's thread priorities are the same nice values). Raising
// priority above the process's needs CAP_SYS_NICE or RLIMIT_NICE on desktop Linux: when the kernel refuses, the first refusal logs a [RED] line and the thread keeps its
// nice value. Priority-inversion overrides (pthread_override_qos_class_start_np) have no Linux counterpart: they return NULL (no override), as Darwin does on failure,
// and log a [RED] line once (linux/compat.c).
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
#include <pthread.h>
typedef enum {
    QOS_CLASS_USER_INTERACTIVE = 0x21,
    QOS_CLASS_USER_INITIATED = 0x19,
    QOS_CLASS_DEFAULT = 0x15,
    QOS_CLASS_UTILITY = 0x11,
    QOS_CLASS_BACKGROUND = 0x09,
    QOS_CLASS_UNSPECIFIED = 0x00,
} qos_class_t;
typedef struct dm_linux_qos_override *pthread_override_t;
int pthread_set_qos_class_self_np(qos_class_t qos, int relpri);
int pthread_get_qos_class_np(pthread_t thread, qos_class_t *qos, int *relpri);   // this thread's class only (as the host uses it); another thread's reads UNSPECIFIED
qos_class_t qos_class_self(void);
qos_class_t qos_class_main(void);
pthread_override_t pthread_override_qos_class_start_np(pthread_t thread, qos_class_t qos, int relpri);
int pthread_override_qos_class_end_np(pthread_override_t ov);
int pthread_attr_set_qos_class_np(pthread_attr_t *attr, qos_class_t qos, int relpri);
