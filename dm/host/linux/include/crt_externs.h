// Linux / Android compat (dm/host/linux): Darwin's _NSGetEnviron / _NSGetArgv / _NSGetArgc. argv and argc are captured by an init_array function, which glibc and bionic
// call with (argc, argv, envp) for the executable and its startup libraries (linux/compat.c).
#pragma once
#ifdef __APPLE__
#error "dm/host/linux/include is for Linux and Android builds only"
#endif
char ***_NSGetEnviron(void);
char ***_NSGetArgv(void);
int *_NSGetArgc(void);
