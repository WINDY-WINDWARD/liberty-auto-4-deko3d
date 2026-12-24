/* FFmpeg configuration for Nintendo Switch (Horizon, aarch64, devkitA64).
 *
 * The Xenia FFmpeg fork's config.h picks a header per desktop/mobile OS and
 * stops with "no config" on Horizon. This directory is searched before the
 * FFmpeg tree on Switch, so this file replaces it there without touching the
 * submodule. Linux/aarch64 is the closest configuration: same CPU features
 * (NEON, ARMv8, inline assembly) and pthreads, which libnx provides. Only what
 * Horizon lacks is turned off (same set nfsmw-nx verified with devkitA64 on
 * this FFmpeg commit). */
#pragma once
#include "config_linux_aarch64.h"

#undef HAVE_SCHED_GETAFFINITY
#define HAVE_SCHED_GETAFFINITY 0
#undef HAVE_MMAP
#define HAVE_MMAP 0
#undef HAVE_SYSCONF
#define HAVE_SYSCONF 0
