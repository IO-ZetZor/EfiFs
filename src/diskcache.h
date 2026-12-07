/* diskcache.h - read cache for grub_disk_read()
 *
 *  Copyright © 2026 IO-ZetZor
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef DISKCACHE_H
#define DISKCACHE_H 1

#ifndef DISKCACHE_HOST_TEST
#include <grub/types.h>
#endif

struct _EFI_FS;

/* Read Size bytes at absolute ByteOffset on the volume. */
EFI_STATUS DiskCacheRead(struct _EFI_FS *Fs, UINT64 ByteOffset, UINTN Size, VOID *Buf);

/* Drop this volume's cached blocks before its instance is freed. */
VOID DiskCacheDrop(struct _EFI_FS *Fs);

/* Print the counters on one line. */
VOID DiskCachePrintStats(VOID);

/* Counters, for measuring what the cache is actually doing. */
VOID DiskCacheGetStats(grub_uint64_t *Hits, grub_uint64_t *Misses,
                       grub_uint64_t *Reads, grub_uint64_t *Bypassed);

#endif /* ! DISKCACHE_H */
