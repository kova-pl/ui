"""Regression tests for the Apple public API audit."""

import unittest

import inspect_public_api as audit


class DeclarationTests(unittest.TestCase):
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
