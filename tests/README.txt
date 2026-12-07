This directory contains the support files and information used to generate
and run the EfiFs tests.

Directory and unload regression
=================================

Set the GRUB CPU as described in the build instructions, then build the test
application in the EDK2 workspace:

    build -a X64 -b RELEASE -t GCC -p EfiFsPkg/EfiFsPkg.dsc \
      -D EFIFS_DIRECTORY_TEST=TRUE -m EfiFsPkg/tests/DirectoryTest.inf

Use the following fixture tree with mkfs.ext4 -d or mkfs.btrfs --rootdir.
Populate a 32 MiB ext4 image or a 128 MiB Btrfs image.

    python3 - <<'PY'
    from pathlib import Path

    root = Path("fixture")
    directory = root / "efifs-test"
    directory.mkdir(parents=True)
    (root / "sentinel").write_text("EfiFs test fixture\n")
    for n in range(1200):
        (directory / f"file{n:04}").write_bytes(b"x" * (n + 1))
    (directory / "latest").symlink_to("file0023")
    PY

Attach the image as a second disk. Put DirectoryTest.efi and the matching
EfiFs driver on the FAT boot disk. Load the driver in the EFI Shell, run
map -r, and launch DirectoryTest.efi from the FAT disk. The test checks the
complete directory listing, file sizes, the symlink, short-buffer retries,
independent directory handles, and both rejected and successful unloads.
The two listing messages bracket the directory-read workload.
