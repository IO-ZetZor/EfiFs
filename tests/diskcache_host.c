/* Host tests for the real cache, with a memory-backed firmware Disk I/O.
 *
 * cc -O2 -Wall -Wextra -DDISKCACHE_HOST_TEST -o diskcache_host diskcache_host.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>

typedef uint64_t grub_uint64_t;
typedef uint32_t grub_uint32_t;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef uint8_t  UINT8;
typedef size_t   UINTN;
typedef int      CHAR16;   /* host: so L"..." literals match CHAR16 */
typedef int      BOOLEAN;
typedef void     VOID;

#define GRUB_DISK_SECTOR_SIZE 512

typedef int EFI_STATUS;
#define EFI_SUCCESS            0
#define EFI_ERROR(s)           ((s) != 0)
#define EFI_DEVICE_ERROR       10
#define EFI_MEDIA_CHANGED      11
#define EFI_NO_MEDIA           12
#define EFI_INVALID_PARAMETER  13

/* --- the slice of EFI_FS that diskcache.c uses --- */
typedef struct {
	UINT32 BlockSize;
	UINT64 LastBlock;
	UINT32 MediaId;
	BOOLEAN RemovableMedia;
	BOOLEAN MediaPresent;
} EFI_BLOCK_IO_MEDIA;

typedef struct { UINT32 Token; } EFI_DISK_IO2_TOKEN;

typedef struct {
	EFI_STATUS (*ReadDisk)(void *This, UINT32 MediaId, UINT64 Offset,
		UINTN Size, VOID *Buffer);
} EFI_DISK_IO_PROTOCOL;

typedef struct {
	EFI_STATUS (*ReadDiskEx)(void *This, UINT32 MediaId, UINT64 Offset,
		EFI_DISK_IO2_TOKEN *Token, UINTN Size, VOID *Buffer);
	EFI_BLOCK_IO_MEDIA *Media;
} EFI_DISK_IO2_PROTOCOL;

typedef struct { EFI_BLOCK_IO_MEDIA *Media; } EFI_BLOCK_IO_PROTOCOL;
typedef struct { EFI_BLOCK_IO_MEDIA *Media; } EFI_BLOCK_IO2_PROTOCOL;

typedef struct _EFI_FS {
	EFI_BLOCK_IO_PROTOCOL   *BlockIo;
	EFI_BLOCK_IO2_PROTOCOL  *BlockIo2;
	EFI_DISK_IO_PROTOCOL    *DiskIo;
	EFI_DISK_IO2_PROTOCOL   *DiskIo2;
	EFI_DISK_IO2_TOKEN       DiskIo2Token;
} EFI_FS;

/* --- pool allocation, with a switch to fail on demand --- */
static int FailAlloc;
static UINTN AllocTotal;

#ifndef DISKCACHE_DISABLE
static UINTN Allocations;

static VOID *AllocatePool(UINTN Size) {
	if (FailAlloc) return NULL;
	UINTN *p = malloc(Size + sizeof(UINTN));
	if (!p) return NULL;
	*p = Size;
	AllocTotal += Size;
	Allocations++;
	return (VOID *)(p + 1);
}
#endif

VOID FreePool(VOID *Ptr) {
	if (!Ptr) return;
	UINTN *p = (UINTN *) Ptr - 1;
	AllocTotal -= *p;
	free(p);
}

VOID CopyMem(VOID *Dst, VOID *Src, UINTN Len) { memcpy(Dst, Src, Len); }
VOID ZeroMem(VOID *Dst, UINTN Len) { memset(Dst, 0, Len); }

/* only referenced by DiskCachePrintStats, which the test never calls */
static void PrintError(const CHAR16 *Fmt, ...) { (void) Fmt; }

#include "../src/diskcache.c"

/* ------------------------------------------------------------------ */

#define MEDIUM_SIZE (8u * 1024 * 1024)

static UINT8 *Medium, *OtherMedium;
static UINT64 RawReads;
static UINT64 BadByte = UINT64_MAX;
static BOOLEAN PhysicalMediaPresent = 1;
static EFI_FS Fs, OtherFs;
static EFI_BLOCK_IO_MEDIA Media, OtherMedia;
static EFI_DISK_IO_PROTOCOL DiskIo, OtherDiskIo;
static EFI_DISK_IO2_PROTOCOL DiskIo2;
static EFI_BLOCK_IO_PROTOCOL BlockIo, OtherBlockIo;
static EFI_BLOCK_IO2_PROTOCOL BlockIo2;

static UINT32 RandState = 12345;
static UINT32 NextRand(void) {
	RandState = RandState * 1103515245u + 12345u;
	return RandState >> 8;
}

static EFI_STATUS FakeReadDisk(void *This, UINT32 MediaId, UINT64 Offset,
                               UINTN Size, VOID *Buffer) {
	BOOLEAN Other = This == &OtherDiskIo;
	EFI_BLOCK_IO_MEDIA *Info = Other ? &OtherMedia : &Media;
	RawReads++;
	if (!Info->MediaPresent || (!Other && !PhysicalMediaPresent))
		return EFI_NO_MEDIA;
	if (MediaId != Info->MediaId)
		return EFI_MEDIA_CHANGED;
	if (Offset > MEDIUM_SIZE || Size > MEDIUM_SIZE - Offset)
		return EFI_DEVICE_ERROR;
	if (!Other && Offset <= BadByte && BadByte - Offset < Size) {
		memset(Buffer, 0, Size);
		return EFI_DEVICE_ERROR;
	}
	memcpy(Buffer, (Other ? OtherMedium : Medium) + Offset, Size);
	return EFI_SUCCESS;
}

static EFI_STATUS FakeReadDiskEx(void *This, UINT32 MediaId, UINT64 Offset,
                                 EFI_DISK_IO2_TOKEN *Token, UINTN Size, VOID *Buffer) {
	(void)Token;
	return FakeReadDisk(This, MediaId, Offset, Size, Buffer);
}

/* The uncached behaviour the cache must reproduce. */
static EFI_STATUS ReferenceRead(UINT64 Offset, UINTN Size, VOID *Buf) {
	if (Fs.DiskIo2)
		return FakeReadDiskEx(&DiskIo2, Media.MediaId, Offset, &Fs.DiskIo2Token, Size, Buf);
	return FakeReadDisk(&DiskIo, Media.MediaId, Offset, Size, Buf);
}

static void SetupMedium(void) {
	Medium = malloc(MEDIUM_SIZE);
	OtherMedium = malloc(MEDIUM_SIZE);
	if (!Medium || !OtherMedium) exit(EXIT_FAILURE);
	memset(OtherMedium, 0xA5, MEDIUM_SIZE);
	for (UINTN i = 0; i < MEDIUM_SIZE; i++) Medium[i] = (UINT8)NextRand();
	Media.BlockSize = 512;
	Media.LastBlock = MEDIUM_SIZE / 512 - 1;
	Media.MediaId = 7;
	Media.MediaPresent = 1;
	DiskIo.ReadDisk = FakeReadDisk;
	DiskIo2.ReadDiskEx = FakeReadDiskEx;
	DiskIo2.Media = &Media;
	BlockIo.Media = &Media;
	BlockIo2.Media = &Media;
	Fs.BlockIo = &BlockIo;
	Fs.BlockIo2 = &BlockIo2;
	Fs.DiskIo = &DiskIo;
	Fs.DiskIo2 = &DiskIo2;
	OtherMedia = Media;
	OtherDiskIo.ReadDisk = FakeReadDisk;
	OtherBlockIo.Media = &OtherMedia;
	OtherFs.BlockIo = &OtherBlockIo;
	OtherFs.DiskIo = &OtherDiskIo;
}

static int Failures;
static int Checks;

static void ExpectEq(const char *What, UINT64 Off, UINTN Len,
                     EFI_STATUS Got, EFI_STATUS Want, const UINT8 *GotBuf,
                     const UINT8 *WantBuf) {
	Checks++;
	int ok = (Got == Want);
	if (ok && Want == EFI_SUCCESS)
		ok = (memcmp(GotBuf, WantBuf, Len) == 0);
	if (!ok) {
		Failures++;
		printf("  FAIL %s off=%llu len=%zu status got=%d want=%d%s\n",
		       What, (unsigned long long) Off, (size_t) Len, Got, Want,
		       (Want == EFI_SUCCESS && Got == Want) ? " (data differs)" : "");
	}
}

/* One read, compared against the uncached reference. */
static void CheckRead(const char *What, UINT64 Off, UINTN Len) {
	UINT8 *a = malloc(Len ? Len : 1), *b = malloc(Len ? Len : 1);
	EFI_STATUS got = DiskCacheRead(&Fs, Off, Len, a);
	EFI_STATUS want = ReferenceRead(Off, Len, b);
	ExpectEq(What, Off, Len, got, want, a, b);
	free(a); free(b);
}

static void Matrix(void) {
	static const UINT64 Offs[] = {
		0, 1, 7, 511, 512, 513, 1023, 1024, 2048, 4095, 4096, 4097,
		8191, 8192, 8193, 12288, 65535, 65536, 100000, 1u << 20
	};
	static const UINTN Sizes[] = {
		1, 2, 7, 64, 511, 512, 513, 1024, 4095, 4096, 4097, 8191,
		8192, 8193, 65536, 131071, 131072, 131073, 262144, 1048576
	};
	printf("- offset x size matrix\n");
	for (UINTN i = 0; i < sizeof(Offs) / sizeof(Offs[0]); i++) {
		for (UINTN j = 0; j < sizeof(Sizes) / sizeof(Sizes[0]); j++) {
			if (Offs[i] + Sizes[j] > MEDIUM_SIZE) continue;
			CheckRead("matrix", Offs[i], Sizes[j]);
			/* again: the second pass must be served identically, from cache */
			CheckRead("matrix-repeat", Offs[i], Sizes[j]);
		}
	}
}

#ifndef DISKCACHE_DISABLE
static void RepeatsAndEvictions(void) {
	printf("- repeated reads hit, interleaved reads evict\n");
	DiskCacheDrop(&Fs);
	grub_uint64_t h0, m0, h1, m1;
	DiskCacheGetStats(&h0, &m0, NULL, NULL);
	for (int i = 0; i < 200; i++) CheckRead("hot-block", 4096 * 8, 4096);
	DiskCacheGetStats(&h1, &m1, NULL, NULL);
	if (m1 - m0 != 1) {
		Failures++; printf("  FAIL hot block: %llu misses, expected 1\n",
		                   (unsigned long long)(m1 - m0));
	}
	Checks++;
	if (h1 - h0 != 199) {
		Failures++; printf("  FAIL hot block: %llu hits, expected 199\n",
		                   (unsigned long long)(h1 - h0));
	}
	Checks++;

	/* 400 distinct blocks evict entries and reuse their buffers. */
	UINTN InitialAllocations = Allocations;
	for (int i = 0; i < 400; i++)
		CheckRead("evicting", (UINT64)i * 4096, 4096);
	Checks++;
	if (Allocations - InitialAllocations > DISKCACHE_SLOTS) {
		Failures++;
		printf("  FAIL eviction reallocated cache buffers\n");
	}
	/* and the survivors must still be right */
	for (int i = 0; i < 400; i += 7)
		CheckRead("after-evict", (UINT64)i * 4096, 4096);
}

#endif

static void PastTheEnd(void) {
	printf("- reads that run off the medium behave as before\n");
	static const UINT64 Offs[] = {
		MEDIUM_SIZE - 1, MEDIUM_SIZE - 512, MEDIUM_SIZE - 4096,
		MEDIUM_SIZE, MEDIUM_SIZE + 1, MEDIUM_SIZE + 4096
	};
	static const UINTN Sizes[] = { 1, 512, 4096, 8192, 131072 };
	for (UINTN i = 0; i < sizeof(Offs) / sizeof(Offs[0]); i++)
		for (UINTN j = 0; j < sizeof(Sizes) / sizeof(Sizes[0]); j++)
			CheckRead("past-end", Offs[i], Sizes[j]);
}

static void MediumChanges(void) {
	printf("- a different medium never sees another's cached blocks\n");
	DiskCacheDrop(&Fs);
	CheckRead("identity", 4096 * 3, 4096);

	/* The firmware detected a new media ID and a different block size. */
	Media.MediaId = 9;
	Media.BlockSize = 4096;
	Media.LastBlock = MEDIUM_SIZE / 4096 - 1;
	for (UINTN i = 0; i < MEDIUM_SIZE; i++) Medium[i] = (UINT8)(i * 7 + 3);
	CheckRead("identity-changed", 4096 * 3, 4096);
	CheckRead("identity-changed-2", 4096 * 3, 4096);
	CheckRead("identity-other", 4096 * 40, 4096);
}

static void Flushes(void) {
	printf("- flush mid-stream keeps every read correct\n");
	for (int i = 0; i < 30; i++) {
		CheckRead("pre-flush", (UINT64)i * 4096, 4096);
		if (i % 7 == 0) { DiskCacheDrop(&Fs); CheckRead("post-flush", (UINT64)i * 4096, 4096); }
	}
}

static void OutOfMemory(void) {
	printf("- allocation failure degrades to pass-through\n");
	DiskCacheDrop(&Fs);
	FailAlloc = 1;
	for (UINTN i = 0; i < 12; i++)
		CheckRead("no-memory", 4096 * i, 4096);
	FailAlloc = 0;
	/* and it recovers once memory comes back */
	DiskCacheDrop(&Fs);
	for (UINTN i = 0; i < 12; i++)
		CheckRead("memory-back", 4096 * i, 4096);
}

static void ExpectNumber(const char *What, UINT64 Got, UINT64 Want) {
	Checks++;
	if (Got == Want)
		return;
	Failures++;
	printf("  FAIL %s: got %llu, expected %llu\n", What,
	       (unsigned long long)Got, (unsigned long long)Want);
}

static void InterleavedVolumes(void) {
	const UINT64 Offset = 3 * 4096;
	UINT8 A[64], B[64];

	printf("- interleaved volumes with identical media IDs and geometry\n");
	DiskCacheDrop(&Fs);
	OtherMedia = Media;
	CheckRead("first volume", Offset, sizeof(A));
	EFI_STATUS Got = DiskCacheRead(&OtherFs, Offset, sizeof(A), A);
	EFI_STATUS Want = FakeReadDisk(&OtherDiskIo, OtherMedia.MediaId, Offset, sizeof(B), B);
	ExpectEq("second volume", Offset, sizeof(A), Got, Want, A, B);

	CheckRead("first volume again", Offset, sizeof(A));
	DiskCacheDrop(&OtherFs);
	UINT64 Before = RawReads;
	Got = DiskCacheRead(&Fs, Offset, sizeof(A), A);
#ifndef DISKCACHE_DISABLE
	ExpectNumber("other volume detach preserved hot block", RawReads - Before, 0);
#else
	ExpectNumber("counting pass-through", RawReads - Before, 1);
#endif
	Want = ReferenceRead(Offset, sizeof(B), B);
	ExpectEq("first volume after second detach", Offset, sizeof(A), Got, Want, A, B);
}

static void ReadAheadFailure(void) {
	const UINT64 Base = 5 * 4096;
	UINT8 Buffer[512], Reference[512];
	UINT64 Before;

	printf("- read-ahead failure retries the original byte range\n");
	DiskCacheDrop(&Fs);
	BadByte = Base + 1024;
	Before = RawReads;
	EFI_STATUS Got = DiskCacheRead(&Fs, Base, sizeof(Buffer), Buffer);
#ifndef DISKCACHE_DISABLE
	ExpectNumber("read-ahead plus exact retry", RawReads - Before, 2);
#else
	ExpectNumber("counting pass-through", RawReads - Before, 1);
#endif
	EFI_STATUS Want = ReferenceRead(Base, sizeof(Reference), Reference);
	ExpectEq("read-ahead failure", Base, sizeof(Buffer), Got, Want, Buffer, Reference);
	CheckRead("read intersects bad byte", BadByte, 1);

	BadByte = UINT64_MAX;
	CheckRead("recovery after failed fill", Base, sizeof(Buffer));
}

static void MediaRemoval(void) {
	const UINT64 Offset = 3 * 4096;
	UINT8 Buffer[64];

	printf("- removable media consults firmware even with unchanged media info\n");
	Media.RemovableMedia = 1;
	CheckRead("removable media present", Offset, sizeof(Buffer));
	PhysicalMediaPresent = 0;
	ExpectNumber("removable media removed",
	             DiskCacheRead(&Fs, Offset, sizeof(Buffer), Buffer), EFI_NO_MEDIA);
	PhysicalMediaPresent = 1;
	Media.RemovableMedia = 0;

	CheckRead("fixed media present", Offset, sizeof(Buffer));
	Media.MediaPresent = 0;
	ExpectNumber("media reported absent",
	             DiskCacheRead(&Fs, Offset, sizeof(Buffer), Buffer), EFI_NO_MEDIA);
	Medium[Offset] ^= 1;
	Media.MediaPresent = 1;
	CheckRead("fixed media present again", Offset, sizeof(Buffer));
}

static void MultiBlockAndBounds(void) {
	static UINT8 Buffer[128 * 1024];
	const UINT64 Offset = 1024 * 1024;
	UINT64 Before;
	UINTN Size = 128 * 1024 - 512;

	printf("- coalesced cold reads, warm reads, and size limits\n");
	DiskCacheDrop(&Fs);
	Before = RawReads;
	EFI_STATUS Status = DiskCacheRead(&Fs, Offset, Size, Buffer);
	ExpectNumber("cold multi-block firmware calls", RawReads - Before, 1);
	ExpectEq("cold multi-block", Offset, Size, Status, EFI_SUCCESS, Buffer, Medium + Offset);

	Size = 16 * 1024;
	Before = RawReads;
	Status = DiskCacheRead(&Fs, Offset, Size, Buffer);
#ifndef DISKCACHE_DISABLE
	ExpectNumber("warm metadata firmware calls", RawReads - Before, 0);
#else
	ExpectNumber("counting pass-through", RawReads - Before, 1);
#endif
	ExpectEq("warm metadata", Offset, Size, Status, EFI_SUCCESS, Buffer, Medium + Offset);

	Before = RawReads;
	Status = DiskCacheRead(&Fs, Offset, sizeof(Buffer), Buffer);
	ExpectNumber("bulk firmware calls", RawReads - Before, 1);
	ExpectEq("bulk", Offset, sizeof(Buffer), Status, EFI_SUCCESS, Buffer, Medium + Offset);

	Before = RawReads;
	Status = DiskCacheRead(&Fs, UINT64_MAX - 8, 16, Buffer);
	ExpectNumber("wrapped range status", Status, EFI_INVALID_PARAMETER);
	ExpectNumber("wrapped range firmware calls", RawReads - Before, 0);
	Media.LastBlock = UINT64_MAX / Media.BlockSize + MEDIUM_SIZE / Media.BlockSize;
	Before = RawReads;
	CheckRead("overflowing reported capacity", Offset, 64);
	ExpectNumber("uncacheable geometry and reference read", RawReads - Before, 2);
	Media.BlockSize = 512;
	Media.LastBlock = MEDIUM_SIZE / Media.BlockSize - 2;
	CheckRead("partial final cache block", MEDIUM_SIZE - 1024, 512);
	Media.LastBlock++;
}

static void RandomSoak(void) {
	printf("- 20000 randomised reads against the reference\n");
	RandState = 999;
	for (int i = 0; i < 20000; i++) {
		UINT64 off = (UINT64)(NextRand() % (MEDIUM_SIZE - 300000));
		UINTN len = 1 + (NextRand() % 200000);
		CheckRead("soak", off, len);
	}
}

int main(void) {
	SetupMedium();
	Matrix();
#ifndef DISKCACHE_DISABLE
	RepeatsAndEvictions();
#endif
	PastTheEnd();
	MediumChanges();
	InterleavedVolumes();
	ReadAheadFailure();
	MediaRemoval();
	MultiBlockAndBounds();
	Flushes();
	OutOfMemory();
	RandomSoak();

#ifndef DISKCACHE_DISABLE
	ExpectNumber("cache memory stays bounded", AllocTotal <= DISKCACHE_SLOTS * DISKCACHE_BLOCK_SIZE, 1);
#endif
	DiskCacheDrop(&Fs);
	DiskCacheDrop(&OtherFs);
	ExpectNumber("no owned buffers after detach", AllocTotal, 0);
	free(OtherMedium);
	free(Medium);

	printf("\n%d checks, %d failure(s)\n", Checks, Failures);
	return Failures ? 1 : 0;
}
