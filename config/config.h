/*
 * config.h for the subset of e2fsprogs that gizlet-card builds
 * (third_party/e2fsprogs). Written by hand from the output of e2fsprogs'
 * configure on macOS, Linux and MinGW-w64, keeping only what the vendored
 * files test. CONFIG_MMP and HAVE_PTHREAD stay undefined on purpose: the
 * card never uses MMP, and gizlet-card is single-threaded.
 */
#ifndef GIZLET_CARD_CONFIG_H
#define GIZLET_CARD_CONFIG_H

#define PACKAGE "e2fsprogs"
#define VERSION "0.14.1"
#define STDC_HEADERS 1

#define HAVE_ERRNO_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_STDARG_H 1
#define HAVE_STDINT_H 1
#define HAVE_STDIO_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRINGS_H 1
#define HAVE_STRING_H 1
#define HAVE_SYS_STAT_H 1
#define HAVE_SYS_TIME_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_UNISTD_H 1
#define HAVE_UTIME_H 1
#define HAVE_SETJMP_H 1
#define HAVE_SIGNAL_H 1
#define HAVE_DIRENT_H 1

#define HAVE_INTPTR_T 1
#define HAVE_TYPE_SSIZE_T 1
#define HAVE_SNPRINTF 1
#define HAVE_VPRINTF 1
#define HAVE_STRDUP 1
#define HAVE_STRNLEN 1
#define HAVE_STRTOULL 1
#define HAVE_STRCASECMP 1
#define HAVE_GETCWD 1
#define HAVE_MBSTOWCS 1
#define HAVE_UTIME 1
#define HAVE_USLEEP 1

#define SIZEOF_SHORT 2
#define SIZEOF_INT 4
#define SIZEOF_LONG_LONG 8
#define SIZEOF_OFF_T 8
#define SIZEOF_TIME_T 8
#define SIZEOF_VOID_P 8

#if defined(_WIN32)
#define SIZEOF_LONG 4
#define HAVE_MALLOC_H 1
#else
#define SIZEOF_LONG 8
#define HAVE_POSIX_MEMALIGN 1
#define HAVE_NETINET_IN_H 1
#define HAVE_SYS_IOCTL_H 1
#define HAVE_SYS_FILE_H 1
#define HAVE_FCNTL 1
#define HAVE_FSYNC 1
#define HAVE_PREAD 1
#define HAVE_PWRITE 1
#define HAVE_NANOSLEEP 1
#define HAVE_SYS_MMAN_H 1
#define HAVE_SYS_RESOURCE_H 1
#define HAVE_SYS_SELECT_H 1
#define HAVE_SYS_SOCKET_H 1
#define HAVE_SYS_WAIT_H 1
#endif

#if defined(__APPLE__)
#define HAVE_SYS_DISK_H 1
#define HAVE_SYS_MOUNT_H 1
#define HAVE_STAT_FLAGS 1
#define HAVE_SA_LEN 1
#endif

#if defined(__linux__)
#define HAVE_MALLOC_H 1
#define HAVE_SYS_SYSMACROS_H 1
#define HAVE_SYS_MOUNT_H 1
#define HAVE_LINUX_FD_H 1
#define HAVE_FDATASYNC 1
#endif

#endif /* GIZLET_CARD_CONFIG_H */
