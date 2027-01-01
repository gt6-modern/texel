"""Extension §5.2: asset params mapping values must be scalars or $name references."""

import sys
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "compiler/python"))

from texel_compiler import pxlcompile, resolver  # noqa: E402
from texel_compiler.errors import PxlError  # noqa: E402


def _entry(assets=None, params=None, ops=None):
    parts = [
        '"format":"PXL","version":1,"width":1,"height":1,"encoding":"char"',
        '"palette":["FF0000FF"]',
    ]
    if params is not None:
        parts.append('"params":' + params)
    if assets is not None:
        parts.append('"assets":' + assets)
    parts.append('"layers":[{"name":"base","blend":"normal","ops":'
                 + (ops or '[{"op":"fill","slot":1}]') + '}]')
    return "{" + ",".join(parts) + "}"


TILE = _entry(
    params='{"n":{"type":"integer"}}',
)


def _compile(entry, extra=None):
    files = {"entry.pxl": entry.encode("utf-8")}
    if extra:
        for path, text in extra.items():
            files[path] = text.encode("utf-8")
    return pxlcompile.compile_target("entry.pxl", resolver.MemoryResolver(files))


class AssetParamsValidationTest(unittest.TestCase):
    def test_plain_document_without_params_or_assets_still_compiles(self):
        _compile(_entry())

    def test_unused_asset_null_value_is_pxl001(self):
        entry = _entry(assets=
            '{"a":{"kind":"pxl","path":"nonexistent.pxl","params":{"x":null}}}')
        with self.assertRaises(PxlError) as caught:
            _compile(entry)
        self.assertEqual("PXL001", caught.exception.code)
        self.assertIn('asset "a" 的 params 值 "x" 必须是常量或参引',
                      caught.exception.message)

    def test_unused_asset_array_value_is_pxl001(self):
        entry = _entry(assets=
            '{"a":{"kind":"pxl","path":"nonexistent.pxl","params":{"!":[]}}}')
        with self.assertRaises(PxlError) as caught:
            _compile(entry)
        self.assertEqual("PXL001", caught.exception.code)
        self.assertIn("必须是常量或参引", caught.exception.message)

    def test_unused_asset_object_value_is_pxl001(self):
        entry = _entry(assets=
            '{"a":{"kind":"pxl","path":"nonexistent.pxl","params":{"x":{}}}}')
        with self.assertRaises(PxlError) as caught:
            _compile(entry)
        self.assertEqual("PXL001", caught.exception.code)

    def test_unused_asset_scalar_mapping_compiles(self):
        entry = _entry(assets=
            '{"a":{"kind":"pxl","path":"nonexistent.pxl","params":{"n":1}}}')
        _compile(entry)

    def test_unused_asset_reference_mapping_compiles(self):
        entry = _entry(
            params='{"n":{"type":"integer","default":1}}',
            assets='{"a":{"kind":"pxl","path":"nonexistent.pxl","params":{"n":"$n"}}}',
        )
        _compile(entry)

    def test_png_asset_with_params_is_pxl001(self):
        entry = _entry(assets=
            '{"a":{"kind":"png","path":"a.png","params":{"n":1}}}')
        with self.assertRaises(PxlError) as caught:
            _compile(entry)
        self.assertEqual("PXL001", caught.exception.code)
        self.assertIn("不得有 params", caught.exception.message)

    def test_selected_child_invalid_mapping_is_pxl001(self):
        entry = _entry(
            assets='{"a":{"kind":"pxl","path":"tile.pxl","params":{"n":null}}}',
            ops='[{"op":"stamp","asset":"a","x":0,"y":0}]',
        )
        with self.assertRaises(PxlError) as caught:
            _compile(entry, {"tile.pxl": TILE})
        self.assertEqual("PXL001", caught.exception.code)
        self.assertIn("必须是常量或参引", caught.exception.message)


if __name__ == "__main__":
    unittest.main()
