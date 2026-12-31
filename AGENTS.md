# AGENTS.md — Texel contributor instructions

Texel is an engine-independent PNG ⇄ PXL toolchain. The public release supports **PXL wire version 1 only**. The normative language text is `spec/PXL.md`; `spec/PXL.en.md` is a non-authoritative English translation.

## Repository map

- `spec/PXL.md`, `spec/PXL.en.md`: language definition.
- `spec/conformance/`: shared corpus and independent reference tools.
- `importer/`: Python 3.8+ PNG → PXL importer, standard library only.
- `compiler/python/`: independent Python PXL compiler, standard library only.
- `compiler/java/`: Java compiler and CLI; Java 8 bytecode, `java.base` only.
- `integrations/`: thin build-system adapters; language semantics never live here.
- `samples/`: CC0 fixtures with `MANIFEST.tsv` provenance.

## Non-negotiable contracts

1. Equivalence means identical dimensions and row-major RGBA8 bytes, not identical imported PNG bytes.
2. Output is deterministic. Do not depend on clocks, randomness, locale, hash iteration, or filesystem enumeration order.
3. Palette assignment is row-major first occurrence. Only exact `00000000` uses transparent slot 0; alpha-zero pixels with non-zero RGB stay distinct.
4. Encodings are `char` (≤61 colors), `index` (≤255), and `index4` (≤65,535), with transparent tokens `.`, `00`, and `0000`.
5. The eight operations are `fill`, `rect`, `pixel`, `line`, `grid`, `mirror`, `erase`, and `stamp`; all are integer-pixel operations without anti-aliasing.
6. PNG input is 8-bit and non-interlaced. Every chunk CRC is validated. Unsupported bit depth, Adam7, or malformed input is rejected explicitly.
7. Java production code targets class major 52 and may use only `java.base`. Python production code supports 3.8+ and uses only the standard library. Add no runtime dependency.

## Citation convention

Other documents in this repository cite the seven contracts above as `contract N` in English and 「契约 N」 in Chinese (for example `AGENTS.md` contract 7 for the Java/Python runtime constraints). Do not reintroduce numbered sections: the numbered layout that older revisions used (§3.2, §4.1, …) no longer exists, so a bare `AGENTS.md §x.y` reference is stale by construction.

## Change workflow

- Specification first: update the normative Chinese text and its English translation before behavior.
- Corpus first: add positive and negative conformance cases before implementation.
- Keep Java and Python semantically aligned without sharing production code.
- Do not perform unrelated refactors. Preserve existing uncommitted work unless the task explicitly owns it.
- Report tests honestly: list skipped or unavailable checks and never describe an unrun check as passing.

## Self-review before handoff

Read [CONTRIBUTING.md](CONTRIBUTING.md) or [CONTRIBUTING.zh-CN.md](CONTRIBUTING.zh-CN.md). AI is a tool. The human contributor owns the change even when switching models. Before requesting human review, committing, pushing or publishing, inspect the full diff against the target branch, staged and unstaged changes, new files, messages and attachments. Apply the relevant checks to issues, PRs, discussions and replies too.

- **Repository hygiene.** Account for every changed file. Exclude local settings, backups, stray patches and debug output. Preserve intentional non-canonical corpus inputs, generated fixtures and sample attribution.
- **Documentation hygiene.** Update the existing source of truth. Keep personal plans, transcripts and verification logs out of public guides. Confirm limitations before listing them as known issues. Keep both public languages aligned with the normative Chinese specification.
- **Defensive programming.** Identify the real failure each check handles. Avoid redundant validation and silent fallbacks. Preserve file safety, input validation and explicit format errors. Before adding or tightening security restrictions, explain the risk, proposal, affected workflows and compatibility impact to maintainers. Wait for explicit approval before implementation.
- **Scope.** Use the smallest change that meets current requirements. Reuse helpers within each implementation. Keep the Java and Python compilers independent. Avoid speculative dependencies, abstractions, options and unrelated refactors.
- **Commit hygiene.** Keep each commit focused and describe the affected component and behavior. Preserve human authors, co-authors, sign-offs, licenses and provenance. Omit tool prefixes, AI signatures and generated notices. Never sign for anyone else.
- **Comments.** Explain constraints and trade-offs. Remove stale or redundant narration. Keep details needed to understand pixel semantics and intentional malformed cases.
- **Redaction.** Inspect patch headers, text, logs, screenshots and attachments. Remove secrets, identifying details, private paths and internal addresses. Use a shareable minimal input and retain the relevant command, versions and error.
- **Directory layout.** Before adding or moving files, locate similar files and follow the same directory and naming conventions. Keep root files limited to project entry points, licenses and repository-wide configuration.
  - Follow the repository map above. Keep shared cases in `spec/conformance/`, implementations separate in `compiler/java/` and `compiler/python/`, and build adapters in `integrations/`.
  - Create subdirectories within the agreed scope only for distinct purposes. Avoid parallel trees, redundant nesting and personal or AI workspaces. Before creating a top-level directory, including a hidden one, explain its purpose and why existing paths do not fit. Wait for explicit maintainer approval.
  - After moving or renaming files or directories, search for the old paths. Update and verify affected imports, test discovery, build and packaging scripts, `samples/MANIFEST.tsv` and documentation. Report layout changes in the PR.

Fix issues introduced by the task, inspect the result and rerun affected checks after revisions. Report actual results, skipped checks and unresolved findings. In a review-only task, report findings without editing. Self-review does not replace independent review or authorize publication.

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
```

The Java discipline gate checks every class major version and production module dependency. Platform-specific symlink, junction, hardlink, file-lock, and atomic-write gates must run on the platforms to which their claims apply.
