
# Architecture

Texel has four independent product paths: the Python PNG importer and three compilers (Python, Java, C++). The importer reads external PNG files and emits canonical PXL. Every compiler reads PXL version 1, resolves its static dependency graph, substitutes typed bindings, renders integer RGBA8 pixels, and encodes deterministic PNG output. They share only the normative specification and conformance corpus.

`texel-core` has no runtime module beyond `java.base`; both Python packages use only the standard library; the C++ tree uses only the C++17 standard library and vendors no third-party source. Build integrations enumerate targets and map outputs but never reimplement language semantics.

`compiler/cpp/` exists because the other two compilers need a runtime unpacked on the build machine. It ships one CLI plus `include/texel.h`, a C ABI that Unity can P/Invoke and Unreal can link, so an engine build copies a binary instead of provisioning an interpreter. The ABI deliberately carries no policy of its own: it takes an entry logical path, a resolver callback and typed bindings, and returns RGBA8, the dependency manifest and a PXL error code. Three phases run inside it — parse and account, fix the dependency graph and judge budgets, then rasterize — because judging budgets only at the end would render an over-budget graph first, and judging them mid-parse would report a missing dependency as an over-budget session.
