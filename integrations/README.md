# Build integrations

Integrations are thin adapters around a conforming Texel compiler. They enumerate targets, pass an asset root and bindings, map outputs, and use the dependency manifest for incremental builds. They must not reimplement PXL parsing, rendering, PNG handling, error priority, or budgets.

A conforming compiler may be reached two ways: by invoking the CLI, or through the C ABI in [`compiler/cpp/include/texel.h`](../compiler/cpp/include/texel.h). Both are complete surfaces for an adapter; neither may be bypassed by a partial reimplementation, and an adapter that needs a rule the ABI does not express should extend the ABI instead of parsing PXL itself.

The current Gradle example is in [`gradle/`](gradle/). Its verification scripts build a compiler distribution and exercise incremental invalidation and path/output conflict handling in isolated temporary copies.
