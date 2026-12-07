/* diskcache.c - a read cache for grub_disk_read()
 *
 *  Copyright © 2026 IO-ZetZor
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

/* Cache filesystem metadata without splitting an ordinary firmware read.
 * Slots are shared by all volumes bound to this driver. At most 256 KiB
 * of data buffers are allocated, and detach drops only the volume's slots.
 * Like the GRUB filesystem code, this path assumes serialized file I/O.
 */
/* The host unit test stands in for these; see tests/diskcache_host.c. */
#ifndef DISKCACHE_HOST_TEST
#include <grub/disk.h>
#include "driver.h"
#endif
#include "diskcache.h"

#ifndef DISKCACHE_BLOCK_SIZE
#define DISKCACHE_BLOCK_SIZE  (8 * GRUB_DISK_SECTOR_SIZE)
#endif
#ifndef DISKCACHE_SLOTS
#define DISKCACHE_SLOTS      64
#endif
#ifndef DISKCACHE_BULK_BYPASS
#define DISKCACHE_BULK_BYPASS (128 * 1024)
#endif

static grub_uint64_t CacheHits, CacheMisses, CacheReads, CacheBypassed;

#ifndef DISKCACHE_DISABLE
typedef struct {
	UINT64 Bytes;
	UINT32 Id;
	UINT32 BlockSize;
} DISKCACHE_MEDIA;

typedef struct {
	EFI_FS *Owner;
	UINT8 *Data;
	UINT64 Block;
	DISKCACHE_MEDIA Media;
} DISKCACHE_SLOT;

static DISKCACHE_SLOT CacheSlots[DISKCACHE_SLOTS];

static DISKCACHE_SLOT *CacheSlot(EFI_FS *Fs, UINT64 Block) {
	UINT64 Key = Block ^ ((UINTN)Fs >> 3);
	UINT64 Hash = Key * 0x9E3779B97F4A7C15ULL;

	/* Scale the high bits into the slot range. */
	return &CacheSlots[((Hash >> 32) * DISKCACHE_SLOTS) >> 32];
}

static BOOLEAN CacheHit(const DISKCACHE_SLOT *Slot, EFI_FS *Fs,
                        UINT64 Block, const DISKCACHE_MEDIA *Media) {
	return Slot->Owner == Fs && Slot->Block == Block &&
		Slot->Media.Id == Media->Id && Slot->Media.BlockSize == Media->BlockSize &&
		Slot->Media.Bytes == Media->Bytes;
}

static UINT64 CacheMediaBytes(const EFI_BLOCK_IO_MEDIA *Media) {
	/* LastBlock counts native blocks. Zero means the size is unknown. */
	if (Media->BlockSize == 0 || Media->LastBlock >= ((UINT64)-1) / Media->BlockSize)
		return 0;
	return (Media->LastBlock + 1) * Media->BlockSize;
}
#endif

VOID DiskCacheDrop(EFI_FS *Fs) {
#ifndef DISKCACHE_DISABLE
	for (UINTN i = 0; i < DISKCACHE_SLOTS; i++) {
		DISKCACHE_SLOT *Slot = &CacheSlots[i];

		if (Slot->Owner != Fs)
			continue;
		FreePool(Slot->Data);
		ZeroMem(Slot, sizeof(*Slot));
	}
#else
	(void)Fs;
#endif
}

VOID DiskCacheGetStats(grub_uint64_t *Hits, grub_uint64_t *Misses,
                       grub_uint64_t *Reads, grub_uint64_t *Bypassed) {
	if (Hits) *Hits = CacheHits;
	if (Misses) *Misses = CacheMisses;
	if (Reads) *Reads = CacheReads;
	if (Bypassed) *Bypassed = CacheBypassed;
}

/* PrintError has no width specifiers to rely on, so format these here. */
static UINTN AppendStr(CHAR16 *Buf, UINTN Pos, const CHAR16 *S) {
	while (*S) Buf[Pos++] = *S++;
	return Pos;
}

static UINTN AppendU64(CHAR16 *Buf, UINTN Pos, grub_uint64_t V) {
	CHAR16 Tmp[24];
	UINTN N = 0;
	if (V == 0) {
		Tmp[N++] = L'0';
	} else {
		while (V != 0 && N < sizeof(Tmp) / sizeof(Tmp[0])) {
			Tmp[N++] = (CHAR16)(L'0' + (V % 10));
			V /= 10;
		}
	}
	while (N) Buf[Pos++] = Tmp[--N];
	return Pos;
}

/* Report what the cache did: reads that reached the firmware, and the rest.
 * In a DISKCACHE_STATS build this is also called from the file-close path,
 * because a shell script cannot unload the driver (it wants a handle, not a
 * path). */
VOID DiskCachePrintStats(VOID) {
	CHAR16 Buf[192];
	UINTN P = 0;

	if (CacheReads == 0 && CacheHits == 0 && CacheBypassed == 0)
		return;

	P = AppendStr(Buf, P, L"cache: firmware reads ");
	P = AppendU64(Buf, P, CacheReads);
	P = AppendStr(Buf, P, L", hits ");
	P = AppendU64(Buf, P, CacheHits);
	P = AppendStr(Buf, P, L", misses ");
	P = AppendU64(Buf, P, CacheMisses);
	P = AppendStr(Buf, P, L", uncached ");
	P = AppendU64(Buf, P, CacheBypassed);
	Buf[P] = 0;
	PrintError(L"%s\n", Buf);
}

static EFI_STATUS DiskRawRead(EFI_FS *Fs, UINT32 MediaId, UINT64 ByteOffset,
                              UINTN Size, VOID *Buf) {
	EFI_STATUS Status;

	CacheReads++;
	if (Fs->DiskIo2 != NULL) {
		Status = Fs->DiskIo2->ReadDiskEx(Fs->DiskIo2, MediaId, ByteOffset,
			&Fs->DiskIo2Token, Size, Buf);
	} else {
		Status = Fs->DiskIo->ReadDisk(Fs->DiskIo, MediaId, ByteOffset, Size, Buf);
	}
	if (Status == EFI_MEDIA_CHANGED || Status == EFI_NO_MEDIA)
		DiskCacheDrop(Fs);
	return Status;
}

#ifndef DISKCACHE_DISABLE
static BOOLEAN CachePrepare(DISKCACHE_SLOT *Slot) {
	if (Slot->Data == NULL)
		Slot->Data = AllocatePool(DISKCACHE_BLOCK_SIZE);
	return Slot->Data != NULL;
}

static VOID CachePublish(DISKCACHE_SLOT *Slot, EFI_FS *Fs, UINT64 Block,
                         const DISKCACHE_MEDIA *Media) {
	Slot->Block = Block;
	Slot->Media = *Media;
	Slot->Owner = Fs;
}

static EFI_STATUS CacheReadOne(EFI_FS *Fs, UINT64 Offset, UINTN Size, VOID *Buf,
                               const DISKCACHE_MEDIA *Media) {
	UINT64 Block = Offset / DISKCACHE_BLOCK_SIZE;
	UINTN InBlock = (UINTN)(Offset % DISKCACHE_BLOCK_SIZE);
	UINT64 Base = Offset - InBlock;
	DISKCACHE_SLOT *Slot = CacheSlot(Fs, Block);
	EFI_STATUS Status;

	if (CacheHit(Slot, Fs, Block, Media)) {
		CacheHits++;
		CopyMem(Buf, Slot->Data + InBlock, Size);
		return EFI_SUCCESS;
	}

	if (DISKCACHE_BLOCK_SIZE <= Media->Bytes - Base && CachePrepare(Slot)) {
		CacheMisses++;
		/* Keep the buffer attached to this volume if the fill fails. */
		Slot->Owner = Fs;
		Slot->Media.Bytes = 0;
		Status = DiskRawRead(Fs, Media->Id, Base, DISKCACHE_BLOCK_SIZE, Slot->Data);
		if (Status == EFI_SUCCESS) {
			CachePublish(Slot, Fs, Block, Media);
			CopyMem(Buf, Slot->Data + InBlock, Size);
			return EFI_SUCCESS;
		}
		if (Status == EFI_MEDIA_CHANGED || Status == EFI_NO_MEDIA ||
		    (InBlock == 0 && Size == DISKCACHE_BLOCK_SIZE))
			return Status;
		/* Read-ahead can hit a bad sector outside the caller's range. */
	}

	CacheBypassed++;
	return DiskRawRead(Fs, Media->Id, Offset, Size, Buf);
}

static EFI_STATUS CacheReadMultiple(EFI_FS *Fs, UINT64 Offset, UINTN Size, UINT8 *Buf,
                                    const DISKCACHE_MEDIA *Media) {
	UINT64 End = Offset + Size;
	UINT64 First = Offset / DISKCACHE_BLOCK_SIZE;
	UINT64 Last = (End - 1) / DISKCACHE_BLOCK_SIZE;
	UINT64 Block;
	EFI_STATUS Status;

	for (Block = First; Block <= Last; Block++) {
		if (!CacheHit(CacheSlot(Fs, Block), Fs, Block, Media))
			break;
	}
	if (Block > Last) {
		CacheHits += Last - First + 1;
		while (Size != 0) {
			UINTN InBlock = (UINTN)(Offset % DISKCACHE_BLOCK_SIZE);
			UINTN Len = DISKCACHE_BLOCK_SIZE - InBlock;
			DISKCACHE_SLOT *Slot = CacheSlot(Fs, Offset / DISKCACHE_BLOCK_SIZE);

			if (Len > Size)
				Len = Size;
			CopyMem(Buf, Slot->Data + InBlock, Len);
			Buf += Len;
			Offset += Len;
			Size -= Len;
		}
		return EFI_SUCCESS;
	}

	/* One I/O on a miss. Seed the cache with complete blocks already read. */
	CacheMisses++;
	Status = DiskRawRead(Fs, Media->Id, Offset, Size, Buf);
	if (Status != EFI_SUCCESS)
		return Status;

	if (Offset % DISKCACHE_BLOCK_SIZE != 0)
		First++;
	for (Block = First; Block < End / DISKCACHE_BLOCK_SIZE; Block++) {
		DISKCACHE_SLOT *Slot = CacheSlot(Fs, Block);

		if (!CachePrepare(Slot))
			continue;
		CopyMem(Slot->Data, Buf + (UINTN)(Block * DISKCACHE_BLOCK_SIZE - Offset),
			DISKCACHE_BLOCK_SIZE);
		CachePublish(Slot, Fs, Block, Media);
	}
	return EFI_SUCCESS;
}
#endif

EFI_STATUS DiskCacheRead(EFI_FS *Fs, UINT64 ByteOffset, UINTN Size, VOID *Buf) {
	const EFI_BLOCK_IO_MEDIA *Media;

	if (Size == 0)
		return EFI_SUCCESS;
	if (ByteOffset > ((UINT64)-1) - Size)
		return EFI_INVALID_PARAMETER;

	Media = (Fs->DiskIo2 != NULL && Fs->BlockIo2 != NULL) ?
		Fs->BlockIo2->Media : Fs->BlockIo->Media;

#ifdef DISKCACHE_DISABLE
	return DiskRawRead(Fs, Media->MediaId, ByteOffset, Size, Buf);
#else
	/* Let firmware detect media changes on drives with removable media. */
	if (!Media->MediaPresent)
		DiskCacheDrop(Fs);
	DISKCACHE_MEDIA Key = { CacheMediaBytes(Media), Media->MediaId, Media->BlockSize };
	if (Media->RemovableMedia || !Media->MediaPresent || Key.Bytes == 0 ||
	    ByteOffset + Size > Key.Bytes || Size >= DISKCACHE_BULK_BYPASS) {
		CacheBypassed++;
		return DiskRawRead(Fs, Key.Id, ByteOffset, Size, Buf);
	}

	if (Size <= DISKCACHE_BLOCK_SIZE - ByteOffset % DISKCACHE_BLOCK_SIZE)
		return CacheReadOne(Fs, ByteOffset, Size, Buf, &Key);
	return CacheReadMultiple(Fs, ByteOffset, Size, Buf, &Key);
#endif
}
