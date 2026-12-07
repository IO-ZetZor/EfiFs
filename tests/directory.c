/* Exercise directory cursors and driver unload using the UEFI protocols. */
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <Uefi.h>
#include <Guid/FileInfo.h>
#include <Library/BaseLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Protocol/DiskIo.h>
#include <Protocol/SimpleFileSystem.h>

#define FILES 1200

typedef union {
	UINT64 Align;
	UINT8 Bytes[SIZE_OF_EFI_FILE_INFO + 512];
} DIR_BUFFER;

static EFI_STATUS
FindTestDirectory(EFI_HANDLE *Volume, EFI_SIMPLE_FILE_SYSTEM_PROTOCOL **Fs, EFI_FILE_PROTOCOL **Dir)
{
	EFI_HANDLE *Handles;
	UINTN Count, i;
	EFI_STATUS Status;

	Status = gBS->LocateHandleBuffer(ByProtocol, &gEfiSimpleFileSystemProtocolGuid,
					NULL, &Count, &Handles);
	if (EFI_ERROR(Status))
		return Status;

	for (i = 0; i < Count; i++) {
		EFI_FILE_PROTOCOL *Root;

		Status = gBS->HandleProtocol(Handles[i], &gEfiSimpleFileSystemProtocolGuid, (VOID **)Fs);
		if (EFI_ERROR(Status))
			continue;
		Status = (*Fs)->OpenVolume(*Fs, &Root);
		if (EFI_ERROR(Status))
			continue;
		Status = Root->Open(Root, Dir, L"\\efifs-test", EFI_FILE_MODE_READ, 0);
		Root->Close(Root);
		if (!EFI_ERROR(Status)) {
			*Volume = Handles[i];
			break;
		}
	}

	FreePool(Handles);
	return i < Count ? EFI_SUCCESS : EFI_NOT_FOUND;
}

static EFI_STATUS
ReadEntry(EFI_FILE_PROTOCOL *Dir, DIR_BUFFER *Buffer)
{
	UINTN Size = sizeof(Buffer->Bytes);
	EFI_STATUS Status = Dir->Read(Dir, &Size, Buffer->Bytes);

	if (!EFI_ERROR(Status) && Size == 0)
		return EFI_END_OF_FILE;
	return Status;
}

static EFI_STATUS
CheckListing(EFI_FILE_PROTOCOL *Dir)
{
	DIR_BUFFER Buffer;
	EFI_FILE_INFO *Info = (EFI_FILE_INFO *)Buffer.Bytes;
	BOOLEAN Seen[FILES] = {0};
	BOOLEAN Link = FALSE;
	EFI_STATUS Status;
	UINTN Count = 0;

	Print(L"Directory listing started\n");
	while ((Status = ReadEntry(Dir, &Buffer)) == EFI_SUCCESS) {
		UINTN Number;

		if (StrCmp(Info->FileName, L"latest") == 0) {
			if (Link || Info->FileSize != 24)
				return EFI_COMPROMISED_DATA;
			Link = TRUE;
			continue;
		}
		if (StrLen(Info->FileName) != 8 || StrnCmp(Info->FileName, L"file", 4) != 0)
			return EFI_COMPROMISED_DATA;
		Number = StrDecimalToUintn(Info->FileName + 4);
		if (Number >= FILES || Seen[Number] || Info->FileSize != Number + 1)
			return EFI_COMPROMISED_DATA;
		Seen[Number] = TRUE;
		Count++;
	}

	if (Status != EFI_END_OF_FILE || Count != FILES || !Link)
		return EFI_COMPROMISED_DATA;
	Print(L"Directory listing complete (%u files)\n", Count);
	return EFI_SUCCESS;
}

static EFI_STATUS
CheckIndependentReads(EFI_FILE_PROTOCOL *First, EFI_FILE_PROTOCOL *Second)
{
	DIR_BUFFER A, B;
	EFI_FILE_INFO *Left = (EFI_FILE_INFO *)A.Bytes;
	EFI_FILE_INFO *Right = (EFI_FILE_INFO *)B.Bytes;
	UINTN Size = 0;
	EFI_STATUS Status;

	if (First == Second)
		return EFI_COMPROMISED_DATA;
	Status = First->Read(First, &Size, NULL);
	if (Status != EFI_BUFFER_TOO_SMALL || Size > sizeof(A.Bytes))
		return EFI_COMPROMISED_DATA;
	Status = First->Read(First, &Size, A.Bytes);
	if (EFI_ERROR(Status) || EFI_ERROR(ReadEntry(Second, &B)) ||
	    StrCmp(Left->FileName, Right->FileName) != 0)
		return EFI_COMPROMISED_DATA;
	if (EFI_ERROR(ReadEntry(First, &A)) || StrCmp(Left->FileName, Right->FileName) == 0)
		return EFI_COMPROMISED_DATA;
	if (EFI_ERROR(Second->SetPosition(Second, 0)) || EFI_ERROR(ReadEntry(Second, &A)) ||
	    StrCmp(Left->FileName, Right->FileName) != 0)
		return EFI_COMPROMISED_DATA;
	return EFI_SUCCESS;
}

static EFI_STATUS
CheckRoots(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs)
{
	EFI_FILE_PROTOCOL *First, *Second;
	EFI_STATUS Status = Fs->OpenVolume(Fs, &First);

	if (EFI_ERROR(Status))
		return Status;
	Status = Fs->OpenVolume(Fs, &Second);
	if (!EFI_ERROR(Status)) {
		Status = CheckIndependentReads(First, Second);
		Second->Close(Second);
	}
	First->Close(First);
	return Status;
}

static EFI_STATUS
FindDriver(EFI_HANDLE Volume, EFI_HANDLE *Driver)
{
	EFI_OPEN_PROTOCOL_INFORMATION_ENTRY *Entries;
	UINTN Count, i;
	EFI_STATUS Status;

	Status = gBS->OpenProtocolInformation(Volume, &gEfiDiskIoProtocolGuid, &Entries, &Count);
	if (EFI_ERROR(Status))
		return Status;

	for (i = 0; i < Count; i++) {
		if ((Entries[i].Attributes & EFI_OPEN_PROTOCOL_BY_DRIVER) != 0) {
			*Driver = Entries[i].AgentHandle;
			break;
		}
	}

	if (Entries != NULL)
		FreePool(Entries);
	return i < Count ? EFI_SUCCESS : EFI_NOT_FOUND;
}

EFI_STATUS EFIAPI
UefiMain(EFI_HANDLE Image, EFI_SYSTEM_TABLE *SystemTable)
{
	EFI_HANDLE Volume, Driver;
	EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs;
	EFI_FILE_PROTOCOL *Dir, *Second;
	EFI_STATUS Status;
	VOID *Interface;

	Status = FindTestDirectory(&Volume, &Fs, &Dir);
	if (EFI_ERROR(Status))
		goto done;
	Status = CheckListing(Dir);
	if (!EFI_ERROR(Status))
		Status = CheckRoots(Fs);
	if (!EFI_ERROR(Status))
		Status = Dir->SetPosition(Dir, 0);
	if (!EFI_ERROR(Status)) {
		Status = Dir->Open(Dir, &Second, L".", EFI_FILE_MODE_READ, 0);
		if (!EFI_ERROR(Status)) {
			Status = CheckIndependentReads(Dir, Second);
			Second->Close(Second);
		}
	}

	if (!EFI_ERROR(Status))
		Status = FindDriver(Volume, &Driver);
	if (!EFI_ERROR(Status) && gBS->UnloadImage(Driver) != EFI_ACCESS_DENIED) {
		Status = EFI_COMPROMISED_DATA;
		goto done; /* A broken driver may already have freed Dir. */
	}
	Dir->Close(Dir);
	if (EFI_ERROR(Status))
		goto done;

	Status = gBS->OpenProtocol(Volume, &gEfiSimpleFileSystemProtocolGuid, &Interface,
				   Image, NULL, EFI_OPEN_PROTOCOL_EXCLUSIVE);
	if (EFI_ERROR(Status))
		goto done;
	if (!EFI_ERROR(gBS->UnloadImage(Driver))) {
		Status = EFI_COMPROMISED_DATA;
		goto done;
	}
	Status = gBS->CloseProtocol(Volume, &gEfiSimpleFileSystemProtocolGuid, Image, NULL);
	if (EFI_ERROR(Status))
		goto done;
	Status = CheckRoots(Fs);
	if (EFI_ERROR(Status))
		goto done;

	Status = gBS->UnloadImage(Driver);
	if (!EFI_ERROR(Status) &&
	    gBS->HandleProtocol(Volume, &gEfiSimpleFileSystemProtocolGuid, &Interface) != EFI_UNSUPPORTED)
		Status = EFI_COMPROMISED_DATA;

done:
	if (EFI_ERROR(Status))
		Print(L"EfiFs directory or unload test failed (%r)\n", Status);
	else
		Print(L"EfiFs directory and unload tests passed\n");
	return Status;
}
