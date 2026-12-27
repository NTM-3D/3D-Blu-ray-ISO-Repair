# 3D Blu-ray ISO Repair

3D Blu-ray ISO Repair repairs UDF allocation tables in 3D Blu-ray ISO images. It finds 3D clip pairs whose `.m2ts` view files and SSIF containers no longer agree, then rewrites the affected file entries, growing the ISO when the metadata needs more room.

It repairs these defects:

- Truncated or missing `.m2ts` or SSIF allocation descriptors
- Blocks that a ripper left AACS-encrypted in the SSIF or the `.m2ts` while the other holds a decrypted copy
- SSIF extents that cut through interleaved chunks
- `.m2ts` view files that point at standalone data instead of the interleaved SSIF data
- Missing volume anchors at the end of the image

The last three leave the data intact and only bother some players. They are listed separately, and `-skip-compat` leaves them alone.

It also reports what cannot be repaired: images that are cut off, filled with zeros or still encrypted, truncated 2D clips and missing SSIF files. Stream data is checked by sampling, so small gaps can go unnoticed; `-full-check` reads all of it.

## Playback problems this fixes

When the allocation tables disagree, the player reads the wrong data from the interleaved base and dependent streams. Depending on the player, the same defect can show up as:

- The picture freezing at a point and never recovering.
- Stuttering or dropped frames during playback.
- The player skipping ahead, jumping over scenes or to the end of the movie.
- Playback failing completely, with the player returning to the menu or showing an error.

The video data itself is usually intact; the problem is in the ISO's file system metadata. Once the `.m2ts` and SSIF allocations agree again, the image can play normally on players and virtual drives that previously failed.

Analysis is read-only by default. Nothing is written to the ISO until `-apply` is given.

## Building

With a C11 compiler on `PATH`:

```
build.bat                 # Windows convenience wrapper
```

or with `make`:

```
make
```

or manually:

```
windres src/version.rc -O coff -o src/version_rc.o
gcc -O2 -std=c11 -Wall -Wextra -o 3d_bluray_iso_repair.exe \
    src/udf.c src/udf_repair.c src/clpi.c src/repair.c src/report.c src/stream.c src/check.c src/main.c src/version_rc.o
```

On Windows the executable carries a `VERSIONINFO` resource from `src/version.rc`. `build.bat` needs `gcc` and `windres` on `PATH`, or the `CC` and `RC` environment variables pointing to them.

When metadata must grow, the tool relocates the small metadata partition and its mirror into contiguous extents, placing the mirror before the primary metadata. It updates the volume integrity sizes and keeps the end anchors outside the physical partition. This avoids readers losing access to allocation descriptors in a second metadata extent, but readers that cannot follow allocation extent descriptors may still not support the repaired stream files. Single descriptors that differ between the metadata and its mirror are kept as they are; growth is refused if the mirror is damaged or the integrity information is inconsistent.

The tool detects an end anchor overlapping an empty mirror block alongside inconsistent integrity sizes. It validates the remaining metadata before staging a contiguous relocation. Other fragmented metadata layouts are reported as potentially incompatible and are not automatically compacted.

## Usage

```
3d_bluray_iso_repair.exe <input> [options]
```

Run with no arguments, `-h` or `-help` to print the built-in help.

### Options

| Option | Description |
| --- | --- |
| `-apply` | Write the repairs (default: dry run) |
| `-undo` | Restore the original sectors of a single ISO |
| `-order DB\|BD` | Force the interleaving chunk order instead of auto-detecting it |
| `-chatty` | Show detailed technical output (single ISO mode) |
| `-no-data-check` | Skip all checks that read stream data |
| `-full-check` | Read all stream data instead of samples; takes as long as copying the image |
| `-skip-compat` | Leave images alone whose data is intact and that differ only in layout |
| `-realtime-streams` | Set `.m2ts` and `.ssif` UDF file types to `RealtimeFile` (249); single ISO mode only |
| `-show-all` | In folder mode, also list ISOs that have no issues |
| `-h`, `-help` | Print help |

### Single ISO

The default run reports the image size, the number of clips, playlists and 3D clip pairs, and a summary of what can be repaired:

```
test.iso (42.86 GiB)
72 clips, 62 playlists, 10 3D clip pairs.

Broken, can be repaired: 1 clip pair(s).
  Stream file table repair: 1
Intact, but laid out in a way some players dislike: 9 clip pair(s).
  Stream file table repair: 9

Run again with -apply to write the repairs.
```

`-chatty` adds the per-pair analysis, including the detected interleaving order and each file's expected and actual allocation.

Before anything is written, the planned changes are checked against the original image: no other file may change, repaired files must keep the data they had, and no readable stream data may be overwritten. With `-apply`, files that will be replaced by another copy are compared in full first. Then the changes are written and the image is read again to confirm them:

```
The planned changes were checked against the original image.
Repairs written and verified.
```

`-realtime-streams` sets the UDF file type of `.m2ts` and `.ssif` entries to `RealtimeFile` (249) and updates their descriptor checksums. It does not change media data and works with one ISO at a time. A note is shown for images that lack this type.

### Undo

An `-apply` run writes a journal next to the ISO:

```
test.iso.udffix-undo
```

`-undo` writes the original sectors back, truncates the image to its original size, and renames the journal to `.udffix-undo.done`:

```
3d_bluray_iso_repair.exe test.iso -undo
Restored 99 sector(s). Image is back to its previous state.
```

The journal only works on the image it was made for. `-undo` refuses if the image was replaced or changed since. Journals from version 0.2 and earlier still work, but cannot be matched to their image.

Keep the journal until the repaired image has been tested. An existing journal prevents a second `-apply` from overwriting it.
If a `.udffix-undo.done` file already exists, archive it before running `-undo`; the tool will not overwrite the previous journal.

### Folder mode

A folder path processes every `.iso` file directly inside it and prints one row per ISO with issues:

```
ISO           Issues  Status
------------  ------  ----------------------------
a_broken.iso      10  Fixable: Stream file table repair: 1; Layout only: Stream file table repair: 9
b_layout.iso       1  Compatibility only, fixable: Layout only: SSIF extent alignment repair: 1
c_damaged.iso      1  Unrecoverable: About 64% of the stream data is missing (filled with zeros)
```

Without `-apply`, the status is `Fixable`, `Compatibility only`, `Not fixable` or `Unrecoverable`. With `-apply`, fixable ISOs are repaired and verified; unfixable ISOs are left untouched and reported. Clean ISOs are skipped unless `-show-all` is given.

### Interleaving order

The chunk order follows from the sectors the SSIF shares with its `.m2ts` files. Where they share none, it is detected from the video stream IDs of the base (0x1011) and dependent (0x1012) view. `-order` limits this detection to `DB` or `BD`, and a wrong choice is refused. `-no-data-check` skips it.

## Safety

- Always work on a copy of the ISO.
- Keep the generated `.udffix-undo` journal until playback has been verified.
- Use `-undo` to revert changes and restore the original image size.

## Credits

The following projects provided reference implementations and validation tools:

- [tsMuxer, teaching-droid fork](https://github.com/teaching-droid/tsMuxer) — reference for Blu-ray 3D metadata, interleaving, and UDF stream file types.
- [libudfread](https://code.videolan.org/videolan/libudfread) — independent UDF reader used to validate file reads.
- [edge264-mvc](https://github.com/jens-duttke/edge264-mvc) — MVC decoder used to verify both video views.
- [NanaZip](https://github.com/M2Team/NanaZip) — independent UDF compatibility checks.
- [FFmpeg](https://ffmpeg.org/) and [libbluray](https://code.videolan.org/videolan/libbluray) — media and Blu-ray navigation probing.
