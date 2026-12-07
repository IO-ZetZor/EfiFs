/* file.c - SimpleFileIo Interface */
/*
 *  Copyright © 2014-2020 Pete Batard <pete@akeo.ie>
 *  Based on iPXE's efi_driver.c and efi_file.c:
 *  Copyright © 2011,2013 Michael Brown <mbrown@fensystems.co.uk>.
 *
 *  Note: This file has been relicensed from GPLv3+ to GPLv2+ by formal
 *  agreement of all of the contributors who applied changes on top of
 *  its original GPLv2+ source. The original source can be found at:
 *  https://github.com/ipxe/ipxe/blob/26029658063dcafcca746640a28a76d4f7f4a66e/src/interface/efi/efi_file.c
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

#include "driver.h"
#include "diskcache.h"

static const EFI_FILE FileProtocol;
static VOID DropDirBatch(EFI_GRUB_FILE *File);

static BOOLEAN
RetainVolume(EFI_FS *Fs)
{
	EFI_TPL Tpl = BS->RaiseTPL(TPL_NOTIFY);
	BOOLEAN Open = !Fs->Stopping;

	if (Open)
		Fs->OpenFiles++;
	BS->RestoreTPL(Tpl);
	return Open;
}

static VOID
ReleaseVolume(EFI_FS *Fs)
{
	EFI_TPL Tpl = BS->RaiseTPL(TPL_NOTIFY);

	Fs->OpenFiles--;
	BS->RestoreTPL(Tpl);
}

static EFI_STATUS
AllocateFileHandle(EFI_FS *Fs, EFI_GRUB_FILE **File)
{
	EFI_STATUS Status;

	if (!RetainVolume(Fs))
		return EFI_ACCESS_DENIED;

	Status = GrubCreateFile(File, Fs);
	if (EFI_ERROR(Status)) {
		ReleaseVolume(Fs);
		return Status;
	}

	(*File)->EfiFile = FileProtocol;
	return EFI_SUCCESS;
}

static VOID
DestroyFileHandle(EFI_GRUB_FILE *File)
{
	EFI_FS *Fs = File->FileSystem;

	DropDirBatch(File);
	if (!File->IsRoot && File->path != NULL)
		FreePool(File->path);
	GrubDestroyFile(File);
	ReleaseVolume(Fs);
}

/**
 * Get EFI file name (for debugging)
 *
 * @v file			EFI file
 * @ret Name		Name
 */
static const CHAR16 *
FileName(EFI_GRUB_FILE *File)
{
	EFI_STATUS Status;
	static CHAR16 Path[MAX_FILE_NAME_LEN];

	Status = Utf8ToUtf16NoAlloc(File->path, Path, sizeof(Path));
	if (EFI_ERROR(Status)) {
		PrintStatusError(Status, L"Could not convert filename to UTF16");
		return NULL;
	}

	return Path;
}

/* Simple hook to populate the timestamp and directory flag when opening a file */
static INT32
InfoHook(const CHAR8 *name, const GRUB_DIRHOOK_INFO *Info, VOID *Data)
{
	EFI_GRUB_FILE *File = (EFI_GRUB_FILE *) Data;

	/* Look for a specific file */
	if (strcmpa(name, File->basename) != 0)
		return 0;

	File->IsDir = (BOOLEAN) (Info->Dir);
	if (Info->MtimeSet)
		File->Mtime = Info->Mtime;

	return 1;
}

/**
 * Open file
 *
 * @v This			File handle
 * @ret new			New file handle
 * @v Name			File name
 * @v Mode			File mode
 * @v Attributes	File attributes (for newly-created files)
 * @ret Status		EFI status code
 */
static EFI_STATUS EFIAPI
FileOpen(EFI_FILE_HANDLE This, EFI_FILE_HANDLE *New,
		CHAR16 *Name, UINT64 Mode, UINT64 Attributes)
{
	EFI_STATUS Status;
	EFI_GRUB_FILE *File = _CR(This, EFI_GRUB_FILE, EfiFile);
	EFI_GRUB_FILE *NewFile;

	// TODO: Use dynamic buffers?
	char path[MAX_FILE_NAME_LEN], clean_path[MAX_FILE_NAME_LEN], *dirname;
	INTN i, len;
	BOOLEAN AbsolutePath = (*Name == L'\\');

	PrintInfo(L"Open(" PERCENT_P L"%s, \"%s\")\n", (UINTN) This,
			File->IsRoot?L" <ROOT>":L"", Name);

	/* Fail unless opening read-only */
	if (Mode != EFI_FILE_MODE_READ) {
		PrintWarning(L"File '%s' can only be opened in read-only mode\n", Name);
		return EFI_WRITE_PROTECTED;
	}

	/* Additional failures */
	if ((StrCmp(Name, L"..") == 0) && File->IsRoot) {
		PrintInfo(L"Trying to open <ROOT>'s parent\n");
		return EFI_NOT_FOUND;
	}

	/* If we have an absolute path, don't bother completing with the parent */
	if (AbsolutePath) {
		len = 0;
	} else {
		strcpya(path, File->path);
		len = strlena(path);
		/* Add delimiter if needed */
		if ((len == 0) || (path[len-1] != '/'))
			path[len++] = '/';
	}

	/* Copy the rest of the path (converted to UTF-8) */
	Status = Utf16ToUtf8NoAlloc(Name, &path[len], sizeof(path) - len);
	if (EFI_ERROR(Status)) {
		PrintStatusError(Status, L"Could not convert path to UTF-8");
		return Status;
	}
	/* Convert the delimiters */
	for (i = strlena(path) - 1 ; i >= len; i--) {
		if (path[i] == '\\')
			path[i] = '/';
	}

	/* We only want to handle absolute paths */
	clean_path[0] = '/';
	/* Find out if we're dealing with root by removing the junk */
	CopyPathRelative(&clean_path[1], path, MAX_FILE_NAME_LEN - 1);
	if (clean_path[1] == 0)
		return FileOpenVolume(&File->FileSystem->FileIoInterface, New);

	/* Allocate and initialise an instance of a file */
	Status = AllocateFileHandle(File->FileSystem, &NewFile);
	if (EFI_ERROR(Status)) {
		PrintStatusError(Status, L"Could not instantiate file");
		return Status;
	}

	NewFile->path = AllocatePool(strlena(clean_path)+1);
	if (NewFile->path == NULL) {
		PrintError(L"Could not instantiate path\n");
		Status = EFI_OUT_OF_RESOURCES;
		goto error;
	}
	strcpya(NewFile->path, clean_path);

	/* Isolate the basename and dirname */
	for (i = strlena(clean_path) - 1; i >= 0; i--) {
		if (clean_path[i] == '/') {
			clean_path[i] = 0;
			break;
		}
	}
	dirname = (i <= 0) ? "/" : clean_path;
	NewFile->basename = &NewFile->path[i+1];

	/* Find if we're working with a directory and fill the grub timestamp */
	Status = GrubDir(NewFile, dirname, InfoHook, (VOID *) NewFile);
	if (EFI_ERROR(Status)) {
		if (Status != EFI_NOT_FOUND)
			PrintStatusError(Status, L"Could not get file attributes for '%s'", Name);
		goto error;
	}

	/* Finally we can call on GRUB open() if it's a regular file */
	if (!NewFile->IsDir) {
		Status = GrubOpen(NewFile);
		if (EFI_ERROR(Status)) {
			if (Status != EFI_NOT_FOUND)
				PrintStatusError(Status, L"Could not open file '%s'", Name);
			goto error;
		}
	}

	*New = &NewFile->EfiFile;

	PrintInfo(L"  RET: " PERCENT_P L"\n", (UINTN) *New);
	return EFI_SUCCESS;

error:
	DestroyFileHandle(NewFile);
	return Status;
}

/* Ex version */
static EFI_STATUS EFIAPI
FileOpenEx(EFI_FILE_HANDLE This, EFI_FILE_HANDLE *New, CHAR16 *Name,
	UINT64 Mode, UINT64 Attributes, EFI_FILE_IO_TOKEN *Token)
{
	return FileOpen(This, New, Name, Mode, Attributes);
}


/**
 * Close file
 *
 * @v This			File handle
 * @ret Status		EFI status code
 */
static EFI_STATUS EFIAPI
FileClose(EFI_FILE_HANDLE This)
{
#ifdef DISKCACHE_STATS
	{
		static int Printed = 0;
		if (!Printed) { Printed = 1; DiskCachePrintStats(); }
	}
#endif
	EFI_GRUB_FILE *File = _CR(This, EFI_GRUB_FILE, EfiFile);

	PrintInfo(L"Close(" PERCENT_P L"|'%s') %s\n", (UINTN) This, FileName(File),
		File->IsRoot?L"<ROOT>":L"");

	if (!File->IsDir)
		GrubClose(File);
	DestroyFileHandle(File);

	return EFI_SUCCESS;
}

/**
 * Close and delete file
 *
 * @v This			File handle
 * @ret Status		EFI status code
 */
static EFI_STATUS EFIAPI
FileDelete(EFI_FILE_HANDLE This)
{
	EFI_GRUB_FILE *File = _CR(This, EFI_GRUB_FILE, EfiFile);

	PrintError(L"Cannot delete '%s'\n", FileName(File));

	/* Close file */
	FileClose(This);

	/* Warn of failure to delete */
	return EFI_WARN_DELETE_FAILURE;
}

/* Collect directory entries in bounded batches. GRUB's callback iterator
 * starts over on each invocation, so retain the entries EFI reads one by one.
 */
#define DIR_BATCH_ENTRIES 128
#define DIR_BATCH_NAME_BYTES 8192

typedef struct {
	GRUB_DIRHOOK_INFO Info;
	UINTN NameOffset;
} DIR_BATCH_ENTRY;

struct _EFI_DIR_BATCH {
	UINTN Next;
	UINTN Count;
	UINTN NameBytes;
	UINT32 MediaId;
	BOOLEAN Complete;
	DIR_BATCH_ENTRY Entries[DIR_BATCH_ENTRIES];
	CHAR8 Names[DIR_BATCH_NAME_BYTES];
};

typedef struct {
	struct _EFI_DIR_BATCH *Batch;
	UINT64 Skip;
} DIR_BATCH_FILL;

static BOOLEAN
SkipDirEntry(const CHAR8 *Name, UINT64 *Skip)
{
	if (Name[0] == '.' && (Name[1] == 0 || (Name[1] == '.' && Name[2] == 0)))
		return TRUE;

	if (*Skip == 0)
		return FALSE;
	(*Skip)--;
	return TRUE;
}

static INT32
DirBatchHook(const CHAR8 *Name, const GRUB_DIRHOOK_INFO *Info, VOID *Data)
{
	DIR_BATCH_FILL *Fill = Data;
	struct _EFI_DIR_BATCH *Batch = Fill->Batch;
	UINTN Size;
	DIR_BATCH_ENTRY *Entry;

	if (SkipDirEntry(Name, &Fill->Skip))
		return 0;
	Size = strlena(Name) + 1;
	if (Batch->Count == DIR_BATCH_ENTRIES || Size > sizeof(Batch->Names) - Batch->NameBytes) {
		Batch->Complete = FALSE;
		return 1;
	}
	Entry = &Batch->Entries[Batch->Count++];
	Entry->NameOffset = Batch->NameBytes;
	Entry->Info = *Info;
	CopyMem(Batch->Names + Batch->NameBytes, (VOID *)Name, Size);
	Batch->NameBytes += Size;
	return 0;
}

static VOID
DropDirBatch(EFI_GRUB_FILE *File)
{
	if (File->DirBatch == NULL)
		return;
	FreePool(File->DirBatch);
	File->DirBatch = NULL;
}

static VOID
FillDirBatch(EFI_GRUB_FILE *File)
{
	EFI_FS *Fs = File->FileSystem;
	const EFI_BLOCK_IO_MEDIA *Media = (Fs->DiskIo2 != NULL && Fs->BlockIo2 != NULL) ?
		Fs->BlockIo2->Media : Fs->BlockIo->Media;
	struct _EFI_DIR_BATCH *Batch = File->DirBatch;
	EFI_STATUS Status;
	DIR_BATCH_FILL Fill;

	/* Let firmware check for a media change on every read of a removable drive. */
	if (Media->RemovableMedia || !Media->MediaPresent) {
		DropDirBatch(File);
		return;
	}

	if (Batch == NULL) {
		Batch = AllocateZeroPool(sizeof(*Batch));
		if (Batch == NULL)
			return; /* Fall back to reading one entry. */
		Batch->MediaId = Media->MediaId;
		File->DirBatch = Batch;
	}

	if (Batch->MediaId == Media->MediaId && (Batch->Next < Batch->Count || Batch->Complete))
		return;

	Batch->Next = Batch->Count = Batch->NameBytes = 0;
	Batch->MediaId = Media->MediaId;
	Batch->Complete = TRUE;
	Fill.Batch = Batch;
	Fill.Skip = File->DirIndex;
	Status = GrubDir(File, File->path, DirBatchHook, &Fill);
	if (EFI_ERROR(Status)) {
		/* Retry as a single entry so a later bad entry cannot hide this one. */
		DropDirBatch(File);
	}
}

typedef struct {
	const CHAR8 *Directory;
	EFI_FILE_INFO *Info;
	UINTN Size;
	UINT64 Skip;
	EFI_STATUS Status;
	BOOLEAN Found;
	CHAR8 *Path;
	CHAR8 PathBuffer[MAX_FILE_NAME_LEN];
} DIR_READ;

static VOID
FormatDirEntry(const CHAR8 *Name, const GRUB_DIRHOOK_INFO *DirInfo, DIR_READ *Read)
{
	EFI_FILE_INFO *Info = Read->Info;
	EFI_TIME Time = { 1970, 01, 01, 00, 00, 00, 0, 0, 0, 0, 0 };
	UINTN NameBytes = 0;
	CHAR16 Dummy, *FileName = &Dummy;
	UINTN DirLen, PrefixLen;
	BOOLEAN AddSlash;

	Read->Found = TRUE;
	if (Read->Size > SIZE_OF_EFI_FILE_INFO) {
		NameBytes = Read->Size - SIZE_OF_EFI_FILE_INFO;
		FileName = Info->FileName;
	}
	Read->Status = Utf8ToUtf16NoAllocUpdateLen((CHAR8 *)Name, FileName, &NameBytes);
	Read->Size = SIZE_OF_EFI_FILE_INFO + NameBytes;
	if (EFI_ERROR(Read->Status))
		return;

	ZeroMem(Info, SIZE_OF_EFI_FILE_INFO);
	Info->Size = Read->Size;
	if (DirInfo->MtimeSet)
		GrubTimeToEfiTime(DirInfo->Mtime, &Time);
	CopyMem(&Info->CreateTime, &Time, sizeof(Time));
	CopyMem(&Info->LastAccessTime, &Time, sizeof(Time));
	CopyMem(&Info->ModificationTime, &Time, sizeof(Time));

	Info->Attribute = EFI_FILE_READ_ONLY;
	if (DirInfo->Dir) {
		Info->Attribute |= EFI_FILE_DIRECTORY;
		return;
	}
	if (DirInfo->SizeSet) {
		Info->FileSize = DirInfo->Size;
		Info->PhysicalSize = DirInfo->Size;
		return;
	}

	/* Keep the full path alive until the directory callback has returned. */
	DirLen = strlena(Read->Directory);
	AddSlash = DirLen == 0 || Read->Directory[DirLen - 1] != '/';
	PrefixLen = DirLen + AddSlash;
	NameBytes = strlena(Name) + 1;
	if (NameBytes > ((UINTN)-1) - PrefixLen) {
		Read->Status = EFI_OUT_OF_RESOURCES;
		return;
	}
	Read->Path = Read->PathBuffer;
	if (PrefixLen + NameBytes > sizeof(Read->PathBuffer)) {
		Read->Path = AllocatePool(PrefixLen + NameBytes);
		if (Read->Path == NULL) {
			Read->Status = EFI_OUT_OF_RESOURCES;
			return;
		}
	}
	CopyMem(Read->Path, (VOID *)Read->Directory, DirLen);
	if (AddSlash)
		Read->Path[DirLen] = '/';
	CopyMem(Read->Path + PrefixLen, (VOID *)Name, NameBytes);
}

static INT32
DirHook(const CHAR8 *Name, const GRUB_DIRHOOK_INFO *Info, VOID *Data)
{
	DIR_READ *Read = Data;

	if (SkipDirEntry(Name, &Read->Skip))
		return 0;
	FormatDirEntry(Name, Info, Read);
	return 1;
}

static EFI_STATUS
FileReadDir(EFI_GRUB_FILE *File, UINTN *Len, VOID *Data)
{
	EFI_STATUS Status;
	struct _EFI_DIR_BATCH *Batch;
	BOOLEAN Cached;
	DIR_READ Read = { .Directory = File->path, .Info = Data, .Size = *Len, .Skip = File->DirIndex };

	if (Data == NULL && *Len != 0)
		return EFI_INVALID_PARAMETER;

	FillDirBatch(File);
	Batch = File->DirBatch;
	Cached = Batch != NULL && Batch->Next < Batch->Count;
	if (Cached) {
		DIR_BATCH_ENTRY *Entry = &Batch->Entries[Batch->Next];

		FormatDirEntry(Batch->Names + Entry->NameOffset, &Entry->Info, &Read);
	} else if (Batch == NULL || !Batch->Complete) {
		Status = GrubDir(File, File->path, DirHook, &Read);
		if (EFI_ERROR(Status))
			goto done;
	}

	Status = Read.Status;
	if (Status == EFI_BUFFER_TOO_SMALL)
		*Len = Read.Size;
	if (EFI_ERROR(Status))
		goto done;
	if (!Read.Found) {
		*Len = 0;
		goto done;
	}

	if (Read.Path != NULL) {
		EFI_STATUS OpenStatus = GrubGetPathFileSize(File->FileSystem, Read.Path, &Read.Info->FileSize);

		if (EFI_ERROR(OpenStatus)) {
			PrintStatusError(OpenStatus, L"Unable to obtain the size of '%s'", Read.Info->FileName);
		} else {
			Read.Info->PhysicalSize = Read.Info->FileSize;
		}
	}

	if (Cached)
		Batch->Next++;
	File->DirIndex++;
	*Len = Read.Size;

done:
	if (Read.Path != NULL && Read.Path != Read.PathBuffer)
		FreePool(Read.Path);
	return Status;
}

/**
 * Read from file
 *
 * @v This			File handle
 * @v Len			Length to read
 * @v Data			Data buffer
 * @ret Status		EFI status code
 */
static EFI_STATUS EFIAPI
FileRead(EFI_FILE_HANDLE This, UINTN *Len, VOID *Data)
{
	EFI_GRUB_FILE *File = _CR(This, EFI_GRUB_FILE, EfiFile);

	if (LogLevel >= FS_LOGLEVEL_INFO)
		PrintInfo(L"Read(" PERCENT_P L"|'%s', %d) %s\n", (UINTN) This, FileName(File),
				*Len, File->IsDir?L"<DIR>":L"");

	/* If this is a directory, then fetch the directory entries */
	if (File->IsDir)
		return FileReadDir(File, Len, Data);

	return GrubRead(File, Data, Len);
}

/* Ex version */
static EFI_STATUS EFIAPI
FileReadEx(IN EFI_FILE_PROTOCOL *This, IN OUT EFI_FILE_IO_TOKEN *Token)
{
	return FileRead(This, &(Token->BufferSize), Token->Buffer);
}

/**
 * Write to file
 *
 * @v This			File handle
 * @v Len			Length to write
 * @v Data			Data buffer
 * @ret Status		EFI status code
 */
static EFI_STATUS EFIAPI
FileWrite(EFI_FILE_HANDLE This, UINTN *Len, VOID *Data)
{
	EFI_GRUB_FILE *File = _CR(This, EFI_GRUB_FILE, EfiFile);

	PrintError(L"Cannot write to '%s'\n", FileName(File));
	return EFI_WRITE_PROTECTED;
}

/* Ex version */
static EFI_STATUS EFIAPI
FileWriteEx(IN EFI_FILE_PROTOCOL *This, IN OUT EFI_FILE_IO_TOKEN *Token)
{
	return FileWrite(This, &(Token->BufferSize), Token->Buffer);
}

/**
 * Set file position
 *
 * @v This			File handle
 * @v Position		New file position
 * @ret Status		EFI status code
 */
static EFI_STATUS EFIAPI
FileSetPosition(EFI_FILE_HANDLE This, UINT64 Position)
{
	EFI_GRUB_FILE *File = _CR(This, EFI_GRUB_FILE, EfiFile);
	UINT64 FileSize;

	PrintInfo(L"SetPosition(" PERCENT_P L"|'%s', %lld) %s\n", (UINTN) This,
		FileName(File), Position, (File->IsDir)?L"<DIR>":L"");

	/* If this is a directory, reset the Index to the start */
	if (File->IsDir) {
		if (Position != 0)
			return EFI_INVALID_PARAMETER;
		DropDirBatch(File);
		File->DirIndex = 0;
		return EFI_SUCCESS;
	}

	/* Fail if we attempt to seek past the end of the file (since
	 * we do not support writes).
	 */
	FileSize = GrubGetFileSize(File);
	/* Per specs */
	if (Position == 0xFFFFFFFFFFFFFFFFULL) {
		Position = FileSize;
	} else if (Position > FileSize) {
		PrintError(L"'%s': Cannot seek to #%llx of %llx\n",
				FileName(File), Position, FileSize);
		return EFI_UNSUPPORTED;
	}

	/* Set position */
	GrubSetFileOffset(File, Position);
	PrintDebug(L"'%s': Position set to %llx\n",
			FileName(File), Position);

	return EFI_SUCCESS;
}

/**
 * Get file position
 *
 * @v This			File handle
 * @ret Position	New file position
 * @ret Status		EFI status code
 */
static EFI_STATUS EFIAPI
FileGetPosition(EFI_FILE_HANDLE This, UINT64 *Position)
{
	EFI_GRUB_FILE *File = _CR(This, EFI_GRUB_FILE, EfiFile);

	PrintInfo(L"GetPosition(" PERCENT_P L"|'%s')\n", (UINTN) This, FileName(File));

	if (File->IsDir)
		*Position = File->DirIndex;
	else
		*Position = GrubGetFileOffset(File);
	return EFI_SUCCESS;
}

/**
 * Get file information
 *
 * @v This			File handle
 * @v Type			Type of information
 * @v Len			Buffer size
 * @v Data			Buffer
 * @ret Status		EFI status code
 */
static EFI_STATUS EFIAPI
FileGetInfo(EFI_FILE_HANDLE This, EFI_GUID *Type, UINTN *Len, VOID *Data)
{
	EFI_STATUS Status;
	EFI_GRUB_FILE *File = _CR(This, EFI_GRUB_FILE, EfiFile);
	EFI_FILE_SYSTEM_INFO *FSInfo = (EFI_FILE_SYSTEM_INFO *) Data;
	EFI_FILE_INFO *Info = (EFI_FILE_INFO *) Data;
	EFI_FILE_SYSTEM_VOLUME_LABEL_INFO *VLInfo = (EFI_FILE_SYSTEM_VOLUME_LABEL_INFO *)Data;
	EFI_TIME Time;
	CHAR8* label;
	UINTN tmpLen;

	PrintInfo(L"GetInfo(" PERCENT_P L"|'%s', %d) %s\n", (UINTN) This,
		FileName(File), *Len, File->IsDir?L"<DIR>":L"");

	/* Determine information to return */
	if (CompareMem(Type, &gEfiFileInfoGuid, sizeof(*Type)) == 0) {

		/* Fill file information */
		PrintExtra(L"Get regular file information\n");
		if (*Len < MINIMUM_INFO_LENGTH) {
			*Len = MINIMUM_INFO_LENGTH;
			return EFI_BUFFER_TOO_SMALL;
		}

		ZeroMem(Data, SIZE_OF_EFI_FILE_INFO);
		Info->Size = *Len;
		Info->Attribute = EFI_FILE_READ_ONLY;
		GrubTimeToEfiTime(File->Mtime, &Time);
		CopyMem(&Info->CreateTime, &Time, sizeof(Time));
		CopyMem(&Info->LastAccessTime, &Time, sizeof(Time));
		CopyMem(&Info->ModificationTime, &Time, sizeof(Time));

		if (File->IsDir) {
			Info->Attribute |= EFI_FILE_DIRECTORY;
		} else {
			Info->FileSize = GrubGetFileSize(File);
			Info->PhysicalSize = GrubGetFileSize(File);
		}

		tmpLen = (UINTN)(Info->Size - SIZE_OF_EFI_FILE_INFO);
		Status = Utf8ToUtf16NoAllocUpdateLen(File->basename, Info->FileName, &tmpLen);
		if (EFI_ERROR(Status)) {
			if (Status != EFI_BUFFER_TOO_SMALL)
				PrintStatusError(Status, L"Could not convert basename to UTF-16");
			return Status;
		}

		Info->Size = SIZE_OF_EFI_FILE_INFO + tmpLen;
		*Len = (INTN)Info->Size;
		return EFI_SUCCESS;

	} else if (CompareMem(Type, &gEfiFileSystemInfoGuid, sizeof(*Type)) == 0) {

		/* Get file system information */
		PrintExtra(L"Get file system information\n");
		if (*Len < MINIMUM_FS_INFO_LENGTH) {
			*Len = MINIMUM_FS_INFO_LENGTH;
			return EFI_BUFFER_TOO_SMALL;
		}

		ZeroMem(Data, SIZE_OF_EFI_FILE_SYSTEM_INFO);
		FSInfo->Size = *Len;
		FSInfo->ReadOnly = 1;
		/* NB: This should really be cluster size, but we don't have access to that */
		if (File->FileSystem->BlockIo2 != NULL) {
			FSInfo->BlockSize = File->FileSystem->BlockIo2->Media->BlockSize;
		} else {
			FSInfo->BlockSize = File->FileSystem->BlockIo->Media->BlockSize;
		}
		if (FSInfo->BlockSize  == 0) {
			PrintWarning(L"Corrected Media BlockSize\n");
			FSInfo->BlockSize = 512;
		}
		if (File->FileSystem->BlockIo2 != NULL) {
			FSInfo->VolumeSize = (File->FileSystem->BlockIo2->Media->LastBlock + 1) *
				FSInfo->BlockSize;
		} else {
			FSInfo->VolumeSize = (File->FileSystem->BlockIo->Media->LastBlock + 1) *
				FSInfo->BlockSize;
		}
		/* No idea if we can easily get this for GRUB, and the device is RO anyway */
		FSInfo->FreeSpace = 0;

		Status = GrubLabel(File, &label);
		if (EFI_ERROR(Status)) {
			PrintStatusError(Status, L"Could not read disk label");
			FSInfo->VolumeLabel[0] = 0;
			*Len = SIZE_OF_EFI_FILE_SYSTEM_INFO + sizeof(CHAR16);
		} else {
			tmpLen = (INTN)(FSInfo->Size - SIZE_OF_EFI_FILE_SYSTEM_INFO);
			Status = Utf8ToUtf16NoAllocUpdateLen(label, FSInfo->VolumeLabel, &tmpLen);
			if (EFI_ERROR(Status)) {
				if (Status != EFI_BUFFER_TOO_SMALL)
					PrintStatusError(Status, L"Could not convert label to UTF-16");
				return Status;
			}
			FSInfo->Size = SIZE_OF_EFI_FILE_SYSTEM_INFO + tmpLen;
			*Len = (INTN)FSInfo->Size;
		}
		return EFI_SUCCESS;

	} else if (CompareMem(Type, &gEfiFileSystemVolumeLabelInfoIdGuid, sizeof(*Type)) == 0) {

		/* Get the volume label */
		Status = GrubLabel(File, &label);
		if (EFI_ERROR(Status)) {
			PrintStatusError(Status, L"Could not read disk label");
		} else {
			Status = Utf8ToUtf16NoAllocUpdateLen(label, VLInfo->VolumeLabel, Len);
			if (EFI_ERROR(Status)) {
				if (Status != EFI_BUFFER_TOO_SMALL)
					PrintStatusError(Status, L"Could not convert label to UTF-16");
				return Status;
			}
		}
		return EFI_SUCCESS;

	} else {

		Print(L"'%s': Cannot get information of type ", FileName(File));
		PrintGuid(Type);
		Print(L"\n");
		return EFI_UNSUPPORTED;

	}
}

/**
 * Set file information
 *
 * @v This			File handle
 * @v Type			Type of information
 * @v Len			Buffer size
 * @v Data			Buffer
 * @ret Status		EFI status code
 */
static EFI_STATUS EFIAPI
FileSetInfo(EFI_FILE_HANDLE This, EFI_GUID *Type, UINTN Len, VOID *Data)
{
	EFI_GRUB_FILE *File = _CR(This, EFI_GRUB_FILE, EfiFile);

	Print(L"Cannot set information of type ");
	PrintGuid(Type);
	Print(L" for file '%s'\n", FileName(File));

	return EFI_WRITE_PROTECTED;
}

/**
 * Flush file modified data
 *
 * @v This			File handle
 * @v Type			Type of information
 * @v Len			Buffer size
 * @v Data			Buffer
 * @ret Status		EFI status code
 */
static EFI_STATUS EFIAPI
FileFlush(EFI_FILE_HANDLE This)
{
	EFI_GRUB_FILE *File = _CR(This, EFI_GRUB_FILE, EfiFile);

	PrintInfo(L"Flush(" PERCENT_P L"|'%s')\n", (UINTN) This, FileName(File));
	return EFI_SUCCESS;
}

/* Ex version */
static EFI_STATUS EFIAPI
FileFlushEx(EFI_FILE_HANDLE This, EFI_FILE_IO_TOKEN *Token)
{
	return FileFlush(This);
}

/**
 * Open root directory
 *
 * @v This			EFI simple file system
 * @ret Root		File handle for the root directory
 * @ret Status		EFI status code
 */
EFI_STATUS EFIAPI
FileOpenVolume(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *This, EFI_FILE_HANDLE *Root)
{
	EFI_FS *Fs = _CR(This, EFI_FS, FileIoInterface);
	EFI_GRUB_FILE *File;
	EFI_STATUS Status;

	PrintInfo(L"OpenVolume\n");
	Status = AllocateFileHandle(Fs, &File);
	if (EFI_ERROR(Status))
		return Status;

	File->path = "/";
	File->basename = File->path + 1;
	File->IsDir = TRUE;
	File->IsRoot = TRUE;
	*Root = &File->EfiFile;
	return EFI_SUCCESS;
}

static const EFI_FILE FileProtocol = {
	.Revision = EFI_FILE_PROTOCOL_REVISION2,
	.Open = FileOpen,
	.Close = FileClose,
	.Delete = FileDelete,
	.Read = FileRead,
	.Write = FileWrite,
	.GetPosition = FileGetPosition,
	.SetPosition = FileSetPosition,
	.GetInfo = FileGetInfo,
	.SetInfo = FileSetInfo,
	.Flush = FileFlush,
	.OpenEx = FileOpenEx,
	.ReadEx = FileReadEx,
	.WriteEx = FileWriteEx,
	.FlushEx = FileFlushEx,
};

EFI_STATUS
FSInstall(EFI_FS *This, EFI_HANDLE ControllerHandle)
{
	if (!GrubFSProbe(This))
		return EFI_UNSUPPORTED;

	if (LogLevel >= FS_LOGLEVEL_INFO) {
		CHAR16 *DevicePathString = ToDevicePathString(This->DevicePath);

		if (DevicePathString != NULL) {
			PrintInfo(L"FSInstall: %s\n", DevicePathString);
			FreePool(DevicePathString);
		}
	}

	return BS->InstallMultipleProtocolInterfaces(&ControllerHandle,
			&gEfiSimpleFileSystemProtocolGuid, &This->FileIoInterface, NULL);
}
