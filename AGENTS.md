# AGENTS.md — Texel contributor instructions

Texel is an engine-independent PNG ⇄ PXL toolchain. The public release supports **PXL wire version 1 only**. The normative language text is `spec/PXL.md`; `spec/PXL.en.md` is a non-authoritative English translation.

## Repository map

- `spec/PXL.md`, `spec/PXL.en.md`: language definition.
- `spec/conformance/`: shared corpus and independent reference tools.
- `importer/`: Python 3.8+ PNG → PXL importer, standard library only.
- `compiler/python/`: independent Python PXL compiler, standard library only.
- `compiler/java/`: Java compiler and CLI; Java 8 bytecode, `java.base` only.
- `compiler/cpp/`: C++17 compiler, C ABI library (`include/texel.h`) and CLI for UE/Unity build chains; no third-party source.
- `integrations/`: thin build-system adapters; language semantics never live here.
- `samples/`: CC0 fixtures with `MANIFEST.tsv` provenance.

## Non-negotiable contracts

1. Equivalence means identical dimensions and row-major RGBA8 bytes, not identical imported PNG bytes.
2. Output is deterministic. Do not depend on clocks, randomness, locale, hash iteration, or filesystem enumeration order.
3. Palette assignment is row-major first occurrence. Only exact `00000000` uses transparent slot 0; alpha-zero pixels with non-zero RGB stay distinct.
4. Encodings are `char` (≤61 colors), `index` (≤255), and `index4` (≤65,535), with transparent tokens `.`, `00`, and `0000`.
5. The eight operations are `fill`, `rect`, `pixel`, `line`, `grid`, `mirror`, `erase`, and `stamp`; all are integer-pixel operations without anti-aliasing.
6. PNG input is 8-bit and non-interlaced. Every chunk CRC is validated. Unsupported bit depth, Adam7, or malformed input is rejected explicitly.
7. Java production code targets class major 52 and may use only `java.base`. Python production code supports 3.8+ and uses only the standard library. C++ production code is C++17, compiles with `-Wall -Wextra` warning-free, uses the standard library plus the listed platform file APIs below, and must not vendor third-party source: the PNG codec, the JSON reader and the SHA-256 implementation are written in-tree. Add no runtime dependency.

   The C++ platform-API exception is narrow and load-bearing: Win32 (`CreateFileW`, `CreateDirectoryW`, `GetFinalPathNameByHandleW`, `GetFileSizeEx`, `SetFilePointerEx`, `MoveFileExW`, `ReadFile`, `CloseHandle`, `_open_osfhandle`, `_fdopen`, `_close`, `_setmode`, `GetCurrentProcessId`, `GetLastError`, `_fileno`, `GetFileInformationByHandleEx`, `LCMapStringEx`, `CreateSymbolicLinkW`) and POSIX (`open`, `fstat`, `readlink`, `flock`, `rename`, `read`, `close`, `lseek`, `getpid`, `fdopen`). Handle-based identity is the only way to prove that the file opened is the file whose path was validated, which is what stops a junction or symlink from redirecting a read outside the asset root. Atomic replacement is what keeps a half-written PNG from being observed. An exclusive lock is what keeps two builds from interleaving one publish. `std::filesystem` has no equivalent for any of the three. These are the operating system's own headers: no third-party source, nothing added at runtime.
    `ReadFile`/`read`, `CloseHandle`/`close` and `lseek` are the streaming half of the same handle: a file is classified by size and then read through the handle that was validated, so the identity that was checked is the one that is read. `_open_osfhandle`/`_fdopen` turn that handle into a `FILE*` for the exclusive create, `_close` releases the CRT descriptor if `_fdopen` fails, and `_fileno` supplies the stdout/stderr descriptors to `_setmode` to keep both streams binary so a diagnostic never gains a CRLF the Java CLI does not emit. `GetCurrentProcessId`/`getpid` distinguish temporary file candidates across processes; the process ID never enters the output. `GetLastError` distinguishes lock contention and other file errors. `CreateDirectoryW` creates missing output parent directories prefix by prefix with a trailing separator, because Win32 resolves a path component differently when it is intermediate (`dir..\\out.png`) than when it ends a path (`dir..`); `std::filesystem::create_directories` opens each prefix without that separator and would create the dotless sibling directory instead. `GetFileInformationByHandleEx` enumerates names on the validated directory handle; the POSIX resolver enumerates through the open directory descriptor in `/proc/self/fd`. On Linux, the CLI uses `fdopen` only to transfer an exclusively created staging file descriptor to a `FILE*`; if conversion fails, it closes the descriptor and removes the staging file.

## Citation convention

Other documents in this repository cite the seven contracts above as `contract N` in English and 「契约 N」 in Chinese (for example `AGENTS.md` contract 7 for the Java/Python runtime constraints). Do not reintroduce numbered sections: the numbered layout that older revisions used (§3.2, §4.1, …) no longer exists, so a bare `AGENTS.md §x.y` reference is stale by construction.

## Change workflow

- Specification first: update the normative Chinese text and its English translation before behavior.
- Corpus first: add positive and negative conformance cases before implementation.
- Keep Java, Python and C++ semantically aligned without sharing production code.
- Do not perform unrelated refactors. Preserve existing uncommitted work unless the task explicitly owns it.
- Report tests honestly: list skipped or unavailable checks and never describe an unrun check as passing.

## Required verification

From the repository root:

```console
python spec/conformance/tools/gen_cases.py --all
python spec/conformance/tools/check_spec_sync.py
python tools/check_release_metadata.py
python -m unittest discover -s tests
python spec/conformance/tools/python_ref_verify.py
python compiler/python/tools/conformance.py
```

Then with JDK 21:

```console
cd compiler/java
./gradlew --no-daemon clean check -Ppython=python
cd ../..
```

Then with a C++17 toolchain and CMake 3.20+:

```console
cmake -S compiler/cpp -B build/cpp -DCMAKE_BUILD_TYPE=Release
cmake --build build/cpp --config Release
ctest --test-dir build/cpp -C Release --output-on-failure
python spec/conformance/tools/gen_cases.py --all
python compiler/cpp/tools/conformance.py --binary build/cpp/texel-compiler-cpp
```

The project minimum remains CMake 3.20 for compatible generators; the `Visual Studio 17 2022` generator requires CMake 3.21 or later.

With a multi-config generator such as Visual Studio, use the Release subdirectory for the conformance runner: `--binary build/cpp/Release/texel-compiler-cpp.exe` on Windows (omit `.exe` on other platforms).

On Windows the same checks run under MSVC (`-G "Visual Studio 17 2022"`) and additionally exercise `windows_resolver_tests`: junctions, hardlinks, and NTFS case folding have no `std::filesystem` entry point, so that gate builds them with Win32 calls and asserts the resolver's verdicts. Junctions and hardlinks need no privilege; `CreateSymbolicLinkW` is still attempted with `SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE` because MSVC's `create_symlink` never passes that flag and therefore fails even with Developer Mode on, which is why `resolver_tests` reports Skipped there instead of red.

The C++ conformance runner classifies every corpus directory by its artifacts (expected pixels, expected error, dependency manifest) rather than by an index column, checks accepted `input.png` files with the sibling `png_probe` executable, and skips cases that only test importer behavior explicitly. On mounted or network volumes pass `--conformance-dir` a container-local copy: the runner spawns one process per case and 9p/SMB metadata makes the corpus walk itself the bottleneck.

The Java discipline gate checks every class major version and production module dependency. Platform-specific symlink, junction, hardlink, file-lock, and atomic-write gates must run on the platforms to which their claims apply.
