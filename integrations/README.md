# Build integrations

Integrations are thin adapters around a conforming Texel compiler. They enumerate targets, pass an asset root and bindings, map outputs, and use the dependency manifest for incremental builds. They must not reimplement PXL parsing, rendering, PNG handling, error priority, or budgets.

A conforming compiler may be reached two ways: by invoking the CLI, or through the C ABI in [`compiler/cpp/include/texel.h`](../compiler/cpp/include/texel.h). For image output, the C ABI exposes raw RGBA8 pixels through `texel_result_pixels` and does not encode PNG. Adapters that need PNG should use the CLI. If PNG must be produced in-process through the ABI, extend the ABI with a PNG encoding entry point.

The current Gradle example is in [`gradle/`](gradle/). Its verification scripts build a compiler distribution and exercise incremental invalidation and path/output conflict handling in isolated temporary copies.
