# 3D Blu-ray ISO Repair

3D Blu-ray ISO Repair repairs UDF allocation tables in 3D Blu-ray ISO images. It finds 3D clip pairs whose `.m2ts` view files and SSIF containers no longer agree, then rewrites the affected file entries, growing the ISO when the metadata needs more room.

It repairs these defects:

- Truncated or missing `.m2ts` or SSIF allocation descriptors
- Blocks that a ripper left AACS-encrypted in the SSIF or the `.m2ts` while the other holds a decrypted copy
- SSIF extents that cut through interleaved chunks
- `.m2ts` view files that point at standalone data instead of the interleaved SSIF data
- Missing volume anchors at the end of the image

The last three leave the data intact and only bother some players. They are listed as `OPTIONAL` and left alone unless `-optional` is given. [The repairs explained](#the-repairs-explained) shows what each problem looks like and what it can cause.

It also reports what cannot be repaired: images that are cut off, filled with zeros or still encrypted, truncated 2D clips and missing SSIF files. Stream data is checked by sampling, so small gaps can go unnoticed; `-full-check` reads all of it.

## Playback problems this fixes

When the allocation tables disagree, the player reads the wrong data from the interleaved base and dependent streams. Depending on the player, the same defect can show up as:

- The picture freezing at a point and never recovering.
- Stuttering or dropped frames during playback.
- The player skipping ahead, jumping over scenes or to the end of the movie.
- Playback failing completely, with the player returning to the menu or showing an error.

The video data itself is usually intact; the problem is in the ISO's file system metadata. Once the `.m2ts` and SSIF allocations agree again, the image can play normally on players and virtual drives that previously failed.

Analysis is read-only by default. Nothing is written to the ISO until `-apply` is given.

## The repairs explained

A 3D movie is stored as alternating blocks for the two eyes. Three files share those blocks:

```
SSIF (3D playback):     [right][left][right][left][right][left]
Base .m2ts (2D):               [left]       [left]       [left]
Dependent .m2ts:        [right]      [right]      [right]
```

The base `.m2ts` holds the view that 2D playback uses, and the dependent `.m2ts` adds the other eye. Which eye comes first differs between discs. The video is stored only once; the ISO's file table lists which pieces belong to which file. Most repairs correct that list and leave the video data alone.

| Problem | Affects | Changed by |
| --- | --- | --- |
| [Cut short](#cut-short) | 2D and 3D | `-apply` |
| [Incomplete SSIF](#incomplete-ssif) | 3D | `-apply` |
| [Partly encrypted](#partly-encrypted) | 2D or 3D | `-apply` |
| [Partly damaged](#partly-damaged) | 2D or 3D | `-apply` |
| [File system metadata overlaps the end of the image](#file-system-metadata-overlaps-the-end-of-the-image) | Opening the ISO | `-apply` |
| [Split at odd points](#split-at-odd-points) | 3D on some players | `-apply -optional` |
| [Stored separately from the SSIF](#stored-separately-from-the-ssif) | 3D on some players | `-apply -optional` |
| [End anchors missing](#end-anchors-missing) | Opening the ISO on some players | `-apply -optional` |
| [Files without the RealtimeFile type](#files-without-the-realtimefile-type) | Some players | `-apply -realtime-streams` |

Each entry below starts with the line the program shows.

### Repairs made by `-apply`

These are shown as `REPAIR`. Players read wrong or incomplete data until they are fixed.

#### Cut short

```
REPAIR    Main movie cut short: 1.99 GiB of 33.62 GiB readable (00339)
```

The file table lists only the first part of a `.m2ts` file. The rest of the movie is still in the ISO, because the SSIF lists all of it.

```
SSIF:    [right][left][right][left][right][left][right][left]
Base:           [left]  <- the list ends here
Repaired:       [left]       [left]       [left]       [left]
```

- **What you may notice:** the movie freezes, stops or jumps to the end after a few minutes, or does not start.
- **What the repair does:** it rebuilds the list from the SSIF, so the whole file can be read again. The longer list can make the ISO grow by a few megabytes.

#### Incomplete SSIF

```
REPAIR    Main movie with an incomplete SSIF: 1.99 GiB of 42.54 GiB readable (00339)
```

The opposite case: both `.m2ts` files are complete, but the SSIF is empty or cut short.

```
Base:           [left]       [left]       [left]
Dependent:      [right]      [right]      [right]
SSIF:           [right][left]  <- the list ends here
Repaired:       [right][left][right][left][right][left]
```

- **What you may notice:** 2D works, but 3D stops early or does not start.
- **What the repair does:** it rebuilds the list for the SSIF from the two `.m2ts` files.

#### Partly encrypted

```
REPAIR    2 clips partly encrypted
```

Some blocks are still encrypted in one place, while the ISO holds the same blocks decrypted in another.

```
SSIF:    [right][left][ ???  ][ ??? ]
.m2ts:   [right][left][right ][left ]
```

- **What you may notice:** the picture breaks up, freezes or skips at that point, often only in 3D or only in 2D.
- **What the repair does:** it copies the decrypted blocks over the encrypted ones, so they are no longer encrypted. This is the only repair that writes video data. It does not break any encryption, so it cannot help if there is no decrypted copy.

#### Partly damaged

```
REPAIR    1 clip partly damaged (00339)
```

The SSIF and a `.m2ts` file use separate copies of the same blocks, and one copy is empty or unreadable.

```
SSIF:      [right][left][right][left]
.m2ts:            [left]       [empty]
Repaired:         [left]       [left]  <- now uses the block in the SSIF
```

- **What you may notice:** the picture breaks up, freezes or skips at that point.
- **What the repair does:** it makes both files use the good copy.

#### File system metadata overlaps the end of the image

```
REPAIR    File system metadata overlaps the end of the image
```

An ISO holds two copies of its file table. Here the second copy runs into the last sector of the ISO, which is reserved for an anchor, the signpost that tells a player where the file system is.

```
Normal:    [video][table][copy of table] [anchor]
Here:      [video][table][copy of tab|anchor]  <- both want the last sector
Repaired:  [video]..........[copy of table][table] [anchor]
```

- **What you may notice:** some players or virtual drives cannot open the ISO, or do not find all files.
- **What the repair does:** it moves both copies to a free place at the end of the ISO, which grows by a few megabytes.

### Changes made by `-apply -optional`

These are shown as `OPTIONAL`. All video data is intact, and many players do not care. If an ISO plays well, it can be left as it is.

#### Split at odd points

```
OPTIONAL  Main movie split at odd points; 3D may stutter on some players (00007)
```

The file table lists the SSIF in several pieces. Each piece should end between two blocks, but here some end in the middle of one.

```
Normal:  [right][left][right][left] | [right][left][right][left]
Here:    [right][left][right][le | ft][right][left][right][left]
```

- **What you may notice:** a player that expects whole blocks can stutter, freeze or refuse to play in 3D. 2D playback does not use the SSIF.
- **What the change does:** it moves the split points in the file table.

#### Stored separately from the SSIF

```
OPTIONAL  12 clips stored separately from the SSIF
```

The ISO holds a second copy of the clip, instead of one that is shared by 2D and 3D playback as on a disc.

```
Normal:  SSIF and .m2ts -> the same blocks
Here:    SSIF -> blocks,   .m2ts -> a copy of those blocks elsewhere
```

- **What you may notice:** usually nothing. A player that relies on the shared blocks can have trouble in 3D.
- **What the change does:** it makes the `.m2ts` files use the blocks in the SSIF. The second copy stays in the ISO unused, so the ISO does not get smaller.

#### End anchors missing

```
OPTIONAL  End anchors missing
```

An anchor tells a player where to find the file system. A Blu-ray has one near the start and two near the end. Here, both at the end are missing.

```
Normal:  [anchor]......................[anchor]...[anchor]
Here:    [anchor]......................
```

- **What you may notice:** most players use the first anchor. One that looks at the end may not recognise the ISO.
- **What the change does:** it writes the missing anchors into empty sectors near the end. If those are in use, nothing is changed.

### Set by `-realtime-streams`

#### Files without the RealtimeFile type

```
NOTE      133 stream files without the RealtimeFile type (-realtime-streams sets it)
```

Blu-ray discs mark their video files with the file type `RealtimeFile`. Some ISOs mark them as ordinary files.

```
Normal:  00001.m2ts  type: RealtimeFile
Here:    00001.m2ts  type: ordinary file
```

- **What you may notice:** usually nothing. A player that checks the type may treat the files differently.
- **What the change does:** it sets the type of all `.m2ts` and `.ssif` files. The video data stays the same.

### What cannot be repaired

These are shown as `RE-RIP`. The data is not in the ISO, so the disc has to be ripped again.

| Message | Meaning |
| --- | --- |
| Video data is missing | Parts of the video are filled with zeros |
| Video data is still encrypted | There is no decrypted copy in the ISO |
| Video data is damaged | Parts of the video are not valid, and there is no good copy |
| Image cut short | The end of the ISO file is missing, often after an interrupted copy |
| Incomplete 2D clip | A clip is shorter than the disc says, and there is no second copy |
| SSIF file missing | A 3D playlist needs an SSIF that is not in the ISO |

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
    src/udf.c src/udf_repair.c src/clpi.c src/repair.c src/report.c src/stream.c src/check.c src/output.c src/main.c src/version_rc.o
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
| `-optional` | Also make optional changes, for images whose data is intact |
| `-undo` | Restore the original sectors of a single ISO |
| `-order DB\|BD` | Force the interleaving chunk order instead of auto-detecting it |
| `-chatty` | List every clip that has a problem (single ISO mode) |
| `-no-data-check` | Skip all checks that read stream data |
| `-full-check` | Read all stream data instead of samples; takes as long as copying the image |
| `-realtime-streams` | Set `.m2ts` and `.ssif` UDF file types to `RealtimeFile` (249); single ISO mode only |
| `-show-all` | In folder mode, also list ISOs that have no issues |
| `-h`, `-help` | Print help |

### Single ISO

The default run shows what is wrong, worst first:

```
Mortal Engines.iso   46.82 GiB, 13 3D clips

REPAIR    Main movie cut short: 1.99 GiB of 33.62 GiB readable (00339)
OPTIONAL  12 clips stored separately from the SSIF

Add -apply to repair, or -apply -optional to include optional changes.
```

A line starts with one of these words:

| Word | Meaning |
| --- | --- |
| `OK` | Nothing is wrong |
| `REPAIR` | Players read wrong data; `-apply` repairs it |
| `OPTIONAL` | The data is intact, but some players may stumble; `-apply -optional` changes it |
| `RE-RIP` | Data is missing from the image, so the disc has to be ripped again |
| `ERROR` | The image cannot be read or repaired; the reason follows |
| `NOTE` | Worth knowing, but not changed by `-apply` |
| `FIXED`, `FAILED` | The result of `-apply` |
| `SKIPPED` | Not a 3D Blu-ray |

A clip that needs a repair is repaired completely, including its layout. `-optional` only decides about clips and images whose data is intact.

[The repairs explained](#the-repairs-explained) describes each problem in plain words.

`-chatty` adds a table with one line for each clip that has a problem:

```
CLIP         STATUS    PROBLEM           CHANGE
00173/00344  OPTIONAL  Separate copy     Base 1 -> 14 extents, Dependent 1 -> 14 extents
00339/00340  REPAIR    Cut short         Base 1.99 GiB -> 33.62 GiB, Dependent 544.50 MiB -> 8.93 GiB
```

Colours are only used on a console, and not if the environment variable `NO_COLOR` is set.

Before anything is written, the planned changes are checked against the original image: no other file may change, repaired files must keep the data they had, and no readable stream data may be overwritten. With `-apply`, files that will be replaced by another copy are compared in full first. Then the changes are written and the image is read again to confirm them.

`-realtime-streams` sets the UDF file type of `.m2ts` and `.ssif` entries to `RealtimeFile` (249) and updates their descriptor checksums. It does not change media data and works with one ISO at a time. A note is shown for images that lack this type.

### Undo

An `-apply` run writes a journal next to the ISO:

```
test.iso.udffix-undo
```

`-undo` writes the original sectors back, truncates the image to its original size, and renames the journal to `.udffix-undo.done`:

```
3d_bluray_iso_repair.exe test.iso -undo
99 sectors restored. The image is back to its previous state.
```

The journal only works on the image it was made for. `-undo` refuses if the image was replaced or changed since. Journals from version 0.2 and earlier still work, but cannot be matched to their image.

Keep the journal until the repaired image has been tested. An existing journal prevents a second `-apply` from overwriting it.
If a `.udffix-undo.done` file already exists, archive it before running `-undo`; the tool will not overwrite the previous journal.

### Folder mode

A folder path processes every `.iso` file directly inside it and prints one row for each ISO that is not `OK`, with its worst problem and the number of others. Rows appear as soon as an ISO has been checked, and on a console the last line shows the current ISO and the number of findings so far:

```
3D Blu-ray ISO Repair v0.3: Scanning 306 ISOs in D:\3D

REPAIR    Cars 2                                    2 clips partly encrypted
OPTIONAL  Minions                                   End anchors missing
REPAIR    Mortal Engines                            Main movie cut short (+12 optional)
RE-RIP    The Boxtrolls                             About 24% of the video data is missing

306 ISOs scanned: 302 OK, 2 to repair, 1 optional, 1 to re-rip
Add -apply to repair, or -apply -optional to include optional changes.
```

With `-apply`, ISOs marked `REPAIR` are repaired and verified, and the others are left untouched. `-show-all` also lists the ISOs that are `OK`. The exit code is 1 if an image could not be read or repaired; images that are not 3D Blu-rays do not count.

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
