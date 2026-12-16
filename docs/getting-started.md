
# Getting started

Install the two Python tools with `python -m pip install texel-importer texel-compiler`. Run `texel-import image.png` to create `image.pxl`, then compile it with `python -m texel_compiler compile image.pxl --asset-root . -o image.png`. The importer is a migration path; normal builds compile checked-in PXL sources.

The Java CLI is distributed in GitHub Releases. Extract it and run `bin/texel-compiler capabilities --json` to inspect its supported profile. Libraries may depend on `io.github.gt6-modern:texel-core:0.1.0`; the command-line application is `io.github.gt6-modern:texel-cli:0.1.0`.

## Engine build chains (Unreal, Unity)

`compiler/cpp/` builds a CLI, a static library and a C ABI shared library (`texel_c.dll` / `libtexel_c.so`). An engine build machine needs neither a JVM nor a Python interpreter; on Windows the MSVC build still links the MSVC/UCRT runtime, which every UE and Unity installation already has.

Verified on Linux (gcc) and Windows (MSVC 19.x). macOS is untested — treat it as unsupported until someone runs the gates there.

```console
cmake -S compiler/cpp -B build/cpp && cmake --build build/cpp --config Release
build/cpp/texel-compiler-cpp capabilities --json
build/cpp/texel-compiler-cpp compile ui/panel.pxl --asset-root assets -o build/panel.png --deps build/panel.deps.tsv
```

With the Visual Studio generator (the MSVC default) every artifact lands in a per-configuration
subdirectory and `ctest` needs `-C`: use `build/cpp/Release/texel-compiler-cpp.exe` and
`ctest --test-dir build/cpp -C Release`.

<!-- coderabbit-ai-generated:v1 -->

<!-- coderabbit-ai-generated-section:v1:ccfbf1ccbf70bb687c5e8d648e1ff7f7a4cdf34d25f53896d176dbafb13200e6 -->

The C++ CLI supports `capabilities --json`, `compile ENTRY --asset-root ROOT -o OUT`, and `check ENTRY --asset-root ROOT`. Exit codes are `0` for success, `2` for a usage error, `3` for a PXL error, and `4` for a host failure. The C++ CLI does not support the Java CLI's legacy `texel-compiler [-o OUT] PATH...` invocation. Feed the manifest to your build graph to track the `.pxl` entry and its dependencies. The manifest does not record `--bind` values or the compiler version. Track each binding value and the compiler build separately in the build graph, or force a rebuild whenever either changes.

<!-- /coderabbit-ai-generated:v1 -->

**Unreal.** Run the CLI from a pre-build step (UAT/premake `Target.cs` hook or your own commandlet) and let the editor import the generated PNG from `Content/`. The library links statically if you would rather compile in-process: `texel_compile` returns RGBA8 plus the manifest, and `texel_result_free` releases it.

<!-- coderabbit-ai-generated:v1 -->

<!-- coderabbit-ai-generated-section:v1:43037ad7ffaec7e4c6762160cad4dd19053b33916e950f7167b08188dd6ad36d -->

**Unity.** Run the CLI from `IPreprocessBuildWithReport` or an `AssetPostprocessor`, and let the importer treat the generated PNG as any other sprite. For in-process use, P/Invoke the C ABI in `include/texel.h`: supply a `texel_read_asset_fn` that maps logical paths under your `Assets/` root, and keep each buffer returned by the host callback valid until `texel_compile` or `texel_check` returns. Verify that the file actually opened is still inside the `Assets/` root, and return `TEXEL_ASSET_ESCAPE` if it is outside. Verify and read through the same file handle so a path replacement cannot redirect the read. Report `TEXEL_ASSET_CASE_MISMATCH` separately from `TEXEL_ASSET_MISSING` — the first is a spelling bug (`PXL008`), the second a missing dependency (`PXL009`).

<!-- /coderabbit-ai-generated:v1 -->

Neither engine gets a second PXL implementation: the adapter maps targets, paths and outputs, and the compiler owns every pixel rule. See [`integrations/README.md`](../integrations/README.md).
PXL paths are logical, slash-separated paths below an explicit asset root. Use `--deps dependencies.tsv` to write the deterministic dependency manifest used for incremental builds. See [architecture](architecture.md) and the [normative specification](../spec/PXL.md).
