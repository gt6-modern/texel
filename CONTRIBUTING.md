
# Contributing to Texel

[简体中文](CONTRIBUTING.zh-CN.md)

Thank you for improving Texel. By participating, you agree to the [Code of Conduct](CODE_OF_CONDUCT.md).

## Ground rules

1. The normative Chinese specification changes before implementations.
2. Add or update conformance cases before changing behavior.
3. Keep Java and Python semantically aligned without sharing production code.
4. Add no production runtime dependency. A release-tool dependency requires an explicit decision record.
5. Preserve deterministic output and report exactly which checks were run.

## Before submitting

Review the final diff, including new files, commit messages and attachments. If you use AI, have it run the [self-review](AGENTS.md#self-review-before-handoff) first. Check the result yourself and repeat affected checks after revisions. Record relevant evidence and gaps in the PR.

- **Repository.** Leave out local settings, backups, debugging output and unused patches. Preserve intentional non-canonical corpus inputs, generated fixtures and sample attribution.
- **Documentation.** Update the existing guide. Avoid duplicate instructions, personal work logs and unconfirmed claims. Keep both public languages aligned with the normative Chinese specification.
- **Safeguards.** Check for real failure modes, preserve useful diagnostics and avoid redundant checks or hidden failures. Preserve file safety, input validation and explicit format errors. Explain any new or stricter security restriction, its rationale, affected workflows and compatibility impact. Obtain explicit maintainer approval before implementing it.
- **Scope.** Solve the current problem with the smallest adequate change. Reuse helpers within each implementation. Keep the Java and Python compilers independent. Separate unrelated refactoring. Avoid speculative abstractions, options and dependencies.
- **Commits.** Keep one purpose per commit. Name the component and change. Credit the actual authors, preserving human co-authors, sign-offs, licenses and sources. AI tools and models may change without changing authorship. Omit tool prefixes, AI credits and generation notices.
- **Comments.** Explain non-obvious constraints and trade-offs. Remove boilerplate and stale explanations. Keep details needed to understand pixel semantics and intentional malformed cases.
- **Redaction.** Check patches, posts, replies, logs, screenshots and files for credentials, personal data, private paths and addresses. Use a shareable minimal input and retain the relevant command, versions and error.
- **Directory layout.** Before adding or moving a file, find a similar file and reuse its directory and naming pattern. Keep only project entry points, licenses and repository-wide configuration at the root.
  - Keep the language definition in `spec/`, shared cases in `spec/conformance/` and the importer in `importer/`. Keep `compiler/java/` and `compiler/python/` independent. Put build adapters in `integrations/`, samples with provenance in `samples/` and guides in `docs/`. Follow each implementation’s test layout.
  - Within the approved scope, add a subdirectory only for a distinct purpose. Avoid redundant nesting, parallel trees such as `scripts_v2/` and directories named after a contributor, AI tool or task. Keep temporary reports and local build output out of Git.
  - Before creating a top-level directory, including a hidden one, explain what it will contain and why no existing location fits. Wait for explicit maintainer approval. Describe the change in the PR.
  - After a move or rename, update and verify affected imports, test discovery, build and packaging scripts, `samples/MANIFEST.tsv` and documentation. Search for stale references to the old path.

Use Discussions for questions and early design ideas. Search existing threads, use the [issue forms](https://github.com/gt6-modern/texel/issues/new/choose) for actionable reports and link related work. See [support](SUPPORT.md) for details.

## Development setup

- Python 3.8 or newer
- JDK 21 for building Java 8 bytecode
- Git; Bash is required for the Gradle integration probes

```console
python spec/conformance/tools/gen_cases.py --all
python spec/conformance/tools/check_spec_sync.py
python tools/check_release_metadata.py
python -m unittest discover -s tests
python spec/conformance/tools/python_ref_verify.py
python compiler/python/tools/conformance.py
cd compiler/java
./gradlew --no-daemon clean check -Ppython=python
```

Pull requests must explain the behavior change, link the corresponding specification clauses and corpus cases, update both language implementations when applicable, and update both English and Chinese public documentation.
