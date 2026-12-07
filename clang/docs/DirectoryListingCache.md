---
orphan: true
---

# Directory listing cache for the header search (prototype)

This describes a prototype, the measurements made with it, and what is left
before it could become a patch. It is not user documentation.

- State: prototype, measured on Windows and Linux in December 2026.
- Option: `-fcache-directory-listings`, `-fno-cache-directory-listings`.
- Code: `DirectoryListingCache` in `clang/lib/Lex`, called from
  `HeaderSearch::getFileAndSuggestModule`.

## Summary

To find a header, clang asks the file system for it in each search directory
in turn until one has it. With many search directories, most of these
lookups fail. The prototype lists a directory the first time a header is
looked up in it, and from then on answers "not there" from the list without
asking the file system.

| Workload | Change in compiler time |
|---|---|
| Unreal Engine on Windows, no precompiled headers, full build | −16% to −19% |
| Unreal Engine on Windows, with precompiled headers, full build | −3% |
| LLVM and clang on Windows, full build | not measurable |
| LLVM files on Linux (ext4) | not measurable (within ±0.2%) |
| Small compiles, Windows and Linux | up to +0.5 ms |
| 240 search directories on a slow file system (a Windows drive seen from WSL) | 326 s to 5.4 s |

The gain is the number of failed lookups times the cost of one. A failed
lookup costs about 30 µs on NTFS, more when many compilers run at once, and
2 µs on ext4. One Unreal Engine file makes 136,000 to 232,000 of them; one
LLVM file makes 400 to 7,500.

Objects and the list of headers found are identical with and without the
cache in every build compared. clang's test suite passes with the cache
forced on for every header lookup, on Windows and on Linux.

## The problem

`FileManager` remembers every path it was asked for, found or not. That does
not help here, because each failed lookup is for a different path: the same
header name under another search directory.

Counts for single files of Unreal Engine (UnrealGame, Win64, Development,
no precompiled headers), parse only:

| File | `/I` directories | Lookups the cache answers | Failing lookups that still reach the file manager | Directories listed | Listing time |
|---|---|---|---|---|---|
| AIModule, file 1 | 160 | 136,125 | 2 | 326 | 82 ms |
| Engine, file 10 | 201 | 154,053 | 2 | 409 | 156 ms |
| InterchangeImport, file 1 | 224 | 231,912 | 9 | 434 | 89 ms |
| A sample of 107 files | | 10,195,698 | 383 | 25,744 | 9.9 s |

The InterchangeImport file finds 2,665 headers. The lookups that still fail
in the file manager are for a name that is in its directory as a directory
(`concepts`, `ios`).

Part of this comes from clang's own headers. The Windows SDK's `wchar.h`
includes `<intrin.h>`, which reaches about 150 of clang's intrinsics
headers, and each is looked for in every `/I` directory before clang's own.
Alone, `#include <intrin.h>` takes 273 ms without the 160 directories of
AIModule and 1,132 ms with them.

## What the prototype does

`HeaderSearch::getFileAndSuggestModule` is where every header lookup goes:
search directories, the includer's directory, absolute paths. Before it asks
the file manager, it asks the cache, and only for lookups that accept that a
header that was not found stays not found (`CacheFailures`).

- A directory is listed the first time a header is looked up in it, through
  the file manager's file system, so VFS overlays apply.
- A name that is not in the listing does not exist. The file manager is not
  asked.
- A name that is in the listing always goes to the file manager.
- A directory that does not exist, or that is a file, has nothing in it.
- A directory whose name is not in the listing of the directory above it
  does not exist, and is not listed. Only listings that already exist are
  consulted for this.
- A directory that cannot be listed for another reason is left to the file
  manager.
- Only plain names are answered for: ASCII letters, digits and `_.-+`, not
  ending with a dot, and not a device name of Windows. Any other name goes
  to the file manager, and so does every name of a directory that holds a
  name outside ASCII.
- Names are compared without case. Where the file system tells case apart,
  a name that differs only by case goes to the file manager, which gives the
  right answer.
- A path that the file manager already knows a file at goes to the file
  manager. Such a file can be a remapped file or the unsaved buffer of an
  editor, which is in no directory (`FileManager::hasSeenFile`).
- A directory is listed as it is spelled, `..` and symbolic links included.
  The file system resolves the spelling of the listing as it would resolve
  the spelling of the file.

A directory is listed once per compile. A header that appears in a listed
directory later in the same compile is not seen.

### Options

- `-fcache-directory-listings` and `-fno-cache-directory-listings` are
  driver options, also accepted by `clang-cl` and by `-cc1`.
- The driver turns the cache on by default when clang runs on Windows, and
  off elsewhere. In `-cc1` it is off unless asked for.
- The dependency scanner turns it off for its own scan, because its file
  system already remembers failed lookups for all the files it scans. The
  command lines it reports keep the option.
- With `-Xclang -print-stats`, the cache prints what it listed, what it
  answered, and what it passed on, by reason.

### Files

| File | Change |
|---|---|
| `clang/include/clang/Lex/DirectoryListingCache.h`, `clang/lib/Lex/DirectoryListingCache.cpp` | the class |
| `clang/lib/Lex/HeaderSearch.cpp`, `clang/include/clang/Lex/HeaderSearch.h` | the call, and the statistics |
| `clang/include/clang/Basic/FileManager.h`, `clang/lib/Basic/FileManager.cpp` | `hasSeenFile` |
| `clang/include/clang/Lex/HeaderSearchOptions.h`, `clang/include/clang/Options/Options.td` | the option |
| `clang/lib/Driver/ToolChains/Clang.cpp` | the default by host |
| `clang/lib/DependencyScanning/DependencyScanningWorker.cpp` | off for the scan |
| `clang/test/Preprocessor/cache-directory-listings.c`, `clang/test/ClangScanDeps/cache-directory-listings.c` | tests |

## Design decisions

**In the header search, not in the file system.** The first form of the
prototype was a `llvm::vfs` layer under the file manager, for the search
directories only. It could serve a stale listing: a module file written and
read back in one process, through a directory listed before the write. With
that form on for every directory, seven of clang's tests failed for this
reason. The listing cannot be kept up to date from a file system layer:
about 35 source files of `clang/lib` write files without going through the
VFS output backend, and other processes write too. The file manager's
`CacheFailure` flag does not separate these lookups either, because module
files are looked up with it on. In the header search, only header lookups
are answered, in any directory, and the list of search directories and its
matching by spelling are not needed.

**No update on write.** For the same reason. Headers that a compile looks
for are not written by that compile.

**No "list only from the Nth lookup" rule.** Nothing is listed before the
first lookup in a directory, and a listing costs about 1 µs per name. The
worst case measured is 0.5 ms on a small compile.

**On by default on Windows hosts only.** That is where a failed lookup is
expensive. On Linux the gain per lookup is fifteen times smaller and a
`<stdio.h>` compile gets 3% slower. The negative option is for sandboxes and
build systems that watch which files a compile asks for: with the cache they
see a directory being listed where they saw one lookup per header.

**Off in the dependency scanner.** See Options.

**Not listed ahead on several threads.** The 453 directories of one file
take 62 ms to list on one thread and 14 ms on eight. The gain is at most
50 ms a file, and none when every core already runs a compiler.

**Not handed to clang by the build system.** A VFS overlay
(`-ivfsoverlay`, `'redirecting-with': 'redirect-only'`) that names every
file of the search directories works with a clang that has no cache, and
gets most of the gain. But reading the overlay costs each compile more than
listing the directories does, and it has to name every file a compile
reads, generated ones included. Figures are below.

## Results on Windows

Windows 11, one NTFS volume, 32 hardware threads, real-time antivirus
scanning off. The workload is Unreal Engine (UnrealGame, Win64,
Development), with the compile actions and response files that
UnrealBuildTool exports, run directly, 32 at a time. Unless noted, clang is
built from this branch without assertions.

### Tests

`check-clang`, clang built with assertions, X86 target:

| Run | Passed | Failed |
|---|---|---|
| Cache forced on for every header lookup | 51,494 | 1 |
| The branch as it is (on by default through the driver) | 51,496 | 0 |

The forced run was made before a measurement trace was removed from the
class; the second run and both Linux runs below are of the code as it is.

The one failure of the forced run is the prototype's own test that
`-fno-cache-directory-listings` prints no statistics, which cannot pass
while the cache is forced. The first forced run found two defects, both
fixed: a header that exists only as a remapped file or an unsaved buffer was
reported missing, and the driver put the option between two arguments that
a driver test expects side by side.

### Single files

Parse only (`/Zs`), one at a time, warm file cache, median of 5:

| File | Without the cache | With the cache | Change |
|---|---|---|---|
| AIModule, file 1 | 12.00 s | 9.59 s | −2.40 s (−20.0%) |
| Engine, file 10 | 16.52 s | 13.69 s | −2.83 s (−17.1%) |
| InterchangeImport, file 1 | 16.44 s | 11.98 s | −4.47 s (−27.2%) |

### Full build

Every clang compile action of the build. The objects of both runs of a row
go to the same paths. Every object and every list of headers found is
identical between the two runs of a row: 940 objects (16.0 GB) without
precompiled headers, 918 (18.4 GB) with them. Four files fail in all runs
with the same errors, which come from this trunk clang and not from the
cache. The link, the ISPC compiles and the header tool are not in these
figures.

| Build | Files | Elapsed without | Elapsed with | Compiler time |
|---|---|---|---|---|
| No precompiled headers, without the cache first | 940 | 1,124 s | 952 s | 35,305 s to 29,619 s (−16.1%) |
| No precompiled headers, with the cache first | 940 | 1,116 s | 911 s | 34,902 s to 28,399 s (−18.6%) |
| Precompiled headers: creating the 12 | 12 | 38.6 s | 35.4 s | 218.0 s to 195.3 s (−10.4%) |
| Precompiled headers: the other files | 918 | 830 s | 800 s | 25,888 s to 25,081 s (−3.1%) |

The saving grows with a file's number of search directories, which a change
in the state of the machine between two runs would not do:

| Search directories | Files | No precompiled headers, first and second pair | Precompiled headers |
|---|---|---|---|
| Under 20 | 67 | −4.2%, −7.7% | −0.7% |
| 20 to 59 | 192 | −2.8%, −4.9% | −1.4% |
| 140 to 179 | 481 | −19.7%, −23.1% | −3.1% |
| 180 and more | 200 | −16.4%, −17.9% | −3.8% |

In the files with many directories the saving is 7 to 11 s per file when 32
compile at once, against 2.4 to 4.5 s for the three files above parsed
alone: a failed lookup costs more when many compilers make them at once.

With the cache, the compile phase without precompiled headers takes 911 to
952 s, against 836 s with them (868 s without the cache).

### LLVM and clang

`ninja clang` from an empty directory, Release, X86 only, 3,195 compiles,
built by the clang of this branch. LLVM's build uses precompiled headers.

- Six builds took 648, 670 and 576 s without the cache and 549, 670 and
  664 s with it. Two builds of one configuration differ by up to 15% on
  this machine, so a full build cannot show a small effect.
- Five files parsed alone change by −1.1% to +0.2%, with 400 to 5,300
  lookups answered each.
- The 3,192 objects that clang compiles are identical in all six builds.

### Small compiles

Parse only, median of 60 runs:

| Source | Without | With | Directories listed, names | Lookups answered |
|---|---|---|---|---|
| Empty | 34.4 ms | 34.1 ms | 0 | 0 |
| `<stdio.h>` | 57.6 ms | 58.0 ms | 5, 947 | 19 |
| `<string>` | 556.7 ms | 552.4 ms | 6, 952 | 163 |
| `<iostream>` | 631.9 ms | 627.5 ms | 6, 952 | 203 |
| `<windows.h>` | 353.2 ms | 326.4 ms | 8, 3,410 | 931 |

### Listings handed in as a VFS overlay

InterchangeImport file 1, parse only. All four find the same 2,665 headers.

| Variant | Time |
|---|---|
| No cache, no overlay | 16.9 s |
| The cache | 12.0 s |
| Overlay of the 425 directories the compile lists (2.6 MB) | 12.4 s |
| Overlay of every directory below its 237 search directories (18,164 directories, 174,555 names, 36 MB) | 12.8 s |

Reading the overlay costs 0.4 to 0.8 s per compile; listing the directories
costs 0.09 s.

### Earlier measurements, with the first form

These were made with the file system layer and a clang with assertions,
which is slower overall. They are kept for what they show about cost.

| No precompiled headers | Without the cache | With it |
|---|---|---|
| 107 files, 32 at a time, compiler time | 6,736 s | 5,733 s (−14.9%) |
| The same, elapsed | 339 s | 309 s |
| 6 files, one at a time | 208.5 s | 196.4 s (−5.8%) |
| `#include <intrin.h>` alone, 160 directories | 1,696 ms | 733 ms |

With an empty file cache. Before every run the Windows file cache was
emptied with RAMMap, which evicts file data and NTFS metadata, and the
compiler was paged back in with a small compile. Parse only, median of 3:

| File | Without the cache, cold | With it, cold | Saved, cold | Saved, warm, same session |
|---|---|---|---|---|
| AIModule, file 1 | 22.0 s | 19.1 s | 2.9 s (13.1%) | 2.5 s (11.7%) |
| Engine, file 10 | 30.5 s | 27.1 s | 3.4 s (11.1%) | 3.0 s (10.2%) |
| InterchangeImport, file 1 | 29.1 s | 24.0 s | 5.1 s (17.6%) | 4.8 s (17.1%) |

On the 453 directories of the InterchangeImport file, right after a purge:
listing them takes 187 ms instead of 68 ms. Without the cache, the first
failed lookup in each directory costs 250 µs instead of 35 µs, and the
67,500 lookups after it cost 29 µs as they do warm. So cold, the cache
trades 2.1 s of lookups for 0.19 s of listing.

Costs on this machine with a warm file cache: a failed lookup 30 µs,
listing a directory 0.14 ms.

### Names that reach a file under another name

Checked on Windows 11, NTFS. These spellings open a file that the listing
shows under another name: another case, also for letters outside ASCII; a
trailing dot or space; `::$DATA`; the short name (`LONGHE~1.HEA`); and `nul`
in any directory. This is why the cache answers for plain names only. Over
the 107-file sample, 114 lookups were passed on for a name outside the plain
set, and all found their file. None was passed on for a name outside ASCII:
the Unreal Engine tree has none among 289,782 names.

## Results on Linux

WSL 2, Ubuntu 26.04, 16 processors, 12 GB, sources and builds on ext4, built
by the distribution's clang 21. ClangIR was off in these builds.

### Tests

`check-clang`, clang built with assertions, X86, AArch64 and ARM targets.
These runs include the tests that need symbolic links or a shell, which are
unsupported on Windows.

| Run | Passed | Failed |
|---|---|---|
| Cache forced on for every header lookup | 51,464 | 1 |
| The branch as it is (off by default) | 51,465 | 0 |

The one failure is the same test as on Windows.

### File system rules

19 header lookups that depend on POSIX rules, each preprocessed without and
with the cache. The exit code, the diagnostics, the output and the
dependency file are compared.

| Case | Without and with the cache |
|---|---|
| A search directory that is a symbolic link | same |
| A header that is a symbolic link; a dangling link before a real file | same |
| `link/../x.h`, where the system resolves the link first: found, not found, by angle include, and below a link (4 cases) | same |
| `FOO.h` is not `foo.h`, `Sub/` is not `sub/` (3 cases) | same |
| A directory with search but no read permission, which cannot be listed | same |
| A directory with read but no search permission, header not in it | **differs** |
| The same, header in it | same: `Permission denied` |
| A directory with no permission | same: `Permission denied` |
| Search directories that are a file, missing, or spelled with `//`, `./`, `sub/../`; `__has_include` of missing headers | same |
| A link that points to itself | same: `Too many levels of symbolic links` |
| `d.h.`, `d.h ` (trailing space), `con`, `nul.h`, a backslash in a name, a name outside ASCII | same |
| `-working-directory` with relative search directories | same |
| A directory on a Windows drive, where names are not case sensitive: found under another case, and missing (2 cases) | same |

The case that differs: a search directory that can be listed but not
searched (`chmod 644`), when the header is not in it. Without the cache the
compile stops with `fatal error: cannot open file 'nosearch/q.h': Permission
denied`. With the cache the listing shows that the header is not there, the
directory is skipped, and the header is found in the next one. A compile
that fails without the cache can succeed with it; a compile that succeeds
without the cache finds the same headers.

### Timing

clang built without assertions, parse only.

| Compile | Without the cache | With | |
|---|---|---|---|
| 240 search directories of 30 names, 1,440 headers, 172,080 failed lookups | 404.8 ms | 61.5 ms | 2.0 µs per failed lookup; 22 µs to list a directory |
| 60 search directories, 360 headers, 10,620 failed lookups | 35.8 ms | 16.0 ms | 1.9 µs per failed lookup |
| The 240-directory tree on a Windows drive seen from WSL (9p) | 325.7 s | 5.4 s | 1.9 ms per failed lookup; 2.7 ms to list a directory |
| Empty file | 8.6 ms | 8.6 ms | |
| `<stdio.h>` | 11.8 ms | 12.1 ms | 8 directories, 732 names listed; 58 lookups answered |
| `<string>` | 142.6 ms | 143.1 ms | 19 directories, 1,875 names; 445 answered |
| `<iostream>` | 208.0 ms | 208.6 ms | 20 directories, 1,876 names; 622 answered |
| `<bits/stdc++.h>` | 885.7 ms | 886.1 ms | 21 directories, 1,938 names; 1,029 answered |

Files of LLVM, 15 runs each way:

| File | Median without | Median with | Fastest without | Fastest with | Lookups answered |
|---|---|---|---|---|---|
| `X86ISelLowering.cpp` | 7.95 s | 8.05 s | 7.89 s | 7.87 s | 5,313 |
| `SemaExpr.cpp` | 8.73 s | 8.74 s | 8.69 s | 8.70 s | 6,546 |
| `clang/tools/driver/driver.cpp` | 5.48 s | 5.48 s | 5.44 s | 5.44 s | 7,502 |
| `llvm/lib/Support/Path.cpp` | 1.18 s | 1.19 s | 1.18 s | 1.18 s | 4,322 |

For `driver.cpp` the cache lists 70 directories and 4,480 names in 4.2 ms.

Listing costs 0.75 µs per name on ext4, and a failed lookup 2 µs. A large
directory with few lookups, such as `/usr/include` for a `<stdio.h>`
compile, costs more to list than it saves. That is the 0.4 ms.

Unreal Engine was not compiled on Linux. At 2 µs, the lookup counts measured
on Windows would give 0.3 to 0.5 s per file without precompiled headers,
2 to 3% of the parse. This is an estimate.

## Known limits and risks

- **One listing per compile.** A header created in a listed directory while
  the compile runs is not found. The file manager already behaves this way
  for a path it has been asked for.
- **A directory that can be listed but not searched** no longer stops the
  compile. See above.
- **Tools that watch file accesses.** A sandbox or a build system that
  records which files a compile asked for sees a directory being listed
  where it saw one lookup per header. Dependencies on a header that does not
  exist yet ("if this file appears, rebuild") are no longer visible as
  lookups. The negative option is for them.
- **File systems where a listing does not show every name that opens.**
  Automounted directories are one. Not tested.
- **Unreal Build Accelerator.** Its detours already answer whether a file
  exists from a directory table of its own, so the gain under it may be
  smaller. That is read from its source, not measured.
- **Not measured:** NFS and SMB, real-time antivirus scanning on, a
  distributed build, Chromium.

## Plan

Decided so far:

1. The cache lives in the header search and answers header lookups only.
2. It is on by default where clang runs on Windows, with a negative option
   for tools that it gets in the way of. Whether the first patch lands with
   that default or with the option off is for review to settle.
3. The dependency scanner does not use it.
4. No rule that delays the listing of a directory.

Left before a patch:

1. Unit tests of `DirectoryListingCache` against an in-memory file system:
   the rules above, one test each.
2. Decide whether a directory that can be listed but not searched should
   keep stopping the compile. One way to keep that is to check the directory
   with one more system call when it is listed; not tried.
3. Decide what stays of the statistics. They are useful to see why a
   compile gains or does not; the listing time in them is a measurement aid.
4. Measure with real-time antivirus scanning on, on a network file system,
   and under a distributed build.
5. Documentation of the option and a release note.
6. An RFC with the figures above, since the option changes what a build
   system can observe.

Related, and independent of the cache: if clang's intrinsics headers
included each other with quotes instead of angle brackets, they would be
found beside their includer first. `#include <intrin.h>` alone with 160
`/I` directories goes from 1,132 ms to 376 ms that way.
