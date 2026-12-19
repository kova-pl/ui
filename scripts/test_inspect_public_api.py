"""Regression tests for the Apple public API audit."""

import unittest

import inspect_public_api as audit


class DeclarationTests(unittest.TestCase):
    def test_only_direct_exported_engine_functions_are_local(self):
        function = {"kind": "FunctionDecl", "name": "draw", "mangledName": "_draw", "loc": {}}
        ast = {"inner": [function]}
        self.assertEqual(audit.declared_engine_symbols(ast, {"_draw"}), {"_draw"})
        self.assertFalse(audit.declared_engine_symbols(ast, {"_draw_extra"}))
        for change in ({"storageClass": "static"}, {"loc": {"includedFrom": {}}},
                       {"kind": "VarDecl"}, {"mangledName": "_alias"}):
            ast = {"inner": [{**function, **change}]}
            self.assertFalse(audit.declared_engine_symbols(ast, {"_draw", "_alias"}))

    def test_private_and_dynamic_references_remain_forbidden(self):
        for source in ("@selector(_hide:)", "NSSelectorFromString(name)", "@interface NSView (Custom)"):
            self.assertTrue(list(audit.inspect_source("host.mm", source)))

    def test_local_selector_requires_implementation_on_host_class(self):
        metadata = """
            name    0x001 l_OBJC_METH_VAR_NAME_.61 declaredOnly:
            imp     0x001 -[KovaField showTextDefinition:]
            imp     0x100 -[KovaField onEvent]
            imp     0x101 -[KovaField setOnEvent:]
            imp     0x102 +[KovaField send:to:]
            imp     0x103 -[NSView override:]
            imp     0x104 -[KovaOther missing:]
        """
        local = set(audit.implemented_selectors(metadata, {"KovaField"}))
        self.assertEqual(local, {"showTextDefinition:", "onEvent", "setOnEvent:", "send:to:"})
        self.assertNotIn("send:elsewhere:", local)


if __name__ == "__main__":
    unittest.main()
