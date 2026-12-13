# RUN: %{python} %s
#
# END.

import os
import tempfile
import types
import unittest

from lit.llvm.config import (
    LLVMConfig,
    find_vc_tools_install_dir,
    newest_vs_installation_path,
    path_has_vc_toolchain,
)


class TestNewestVSInstallationPath(unittest.TestCase):
    @staticmethod
    def instance(version, path):
        return {"installationVersion": version, "installationPath": path}

    def test_highest_version_wins(self):
        instances = [
            self.instance("17.14.36811.4", "vs2022"),
            self.instance("18.13.12503.80", "vs2026"),
            self.instance("16.11.1.1", "vs2019"),
        ]
        self.assertEqual(newest_vs_installation_path(instances), "vs2026")

    def test_versions_compare_numerically(self):
        instances = [
            self.instance("17.9.1.1", "older"),
            self.instance("17.10.1.1", "newer"),
        ]
        self.assertEqual(newest_vs_installation_path(instances), "newer")

    def test_first_of_equal_versions_wins(self):
        instances = [
            self.instance("17.1.1.1", "first"),
            self.instance("17.1.1.1", "second"),
        ]
        self.assertEqual(newest_vs_installation_path(instances), "first")

    def test_unusable_instances_are_ignored(self):
        instances = [
            {"installationPath": "no version"},
            self.instance("not a version", "bad version"),
            {"installationVersion": "99.0.0.0"},
            self.instance("17.1.1.1", "good"),
        ]
        self.assertEqual(newest_vs_installation_path(instances), "good")

    def test_nothing_found(self):
        self.assertIsNone(newest_vs_installation_path([]))
        self.assertIsNone(newest_vs_installation_path({}))
        self.assertIsNone(newest_vs_installation_path(None))


class TestPathHasVCToolchain(unittest.TestCase):
    def test_needs_cl_and_link(self):
        with tempfile.TemporaryDirectory() as tmp:
            only_cl = os.path.join(tmp, "only_cl")
            both = os.path.join(tmp, "both")
            for directory in (only_cl, both):
                os.mkdir(directory)
                open(os.path.join(directory, "cl.exe"), "w").close()
            open(os.path.join(both, "link.exe"), "w").close()
            missing = os.path.join(tmp, "missing")

            self.assertFalse(path_has_vc_toolchain(os.pathsep.join([missing, only_cl])))
            self.assertTrue(
                path_has_vc_toolchain(os.pathsep.join([missing, only_cl, both]))
            )
            self.assertFalse(path_has_vc_toolchain(""))


class TestFindVCToolsInstallDir(unittest.TestCase):
    def test_does_not_fail(self):
        # The answer depends on the machine; it must be a directory or None.
        result = find_vc_tools_install_dir()
        self.assertTrue(result is None or os.path.isdir(result))


class TestWithEnvironmentPath(unittest.TestCase):
    @staticmethod
    def llvm_config(path):
        llvm_config = LLVMConfig.__new__(LLVMConfig)
        llvm_config.config = types.SimpleNamespace(environment={"PATH": path})
        return llvm_config

    @staticmethod
    def norm(path):
        return os.path.normcase(os.path.normpath(path))

    def test_duplicates_are_removed_keeping_the_first(self):
        a, b, c, d = (os.path.join(os.sep, name) for name in "abcd")
        llvm_config = self.llvm_config(os.pathsep.join([a, b, a, c, b]))
        llvm_config.with_environment("PATH", [d, c], append_path=True)
        self.assertEqual(
            llvm_config.config.environment["PATH"].split(os.pathsep),
            [self.norm(p) for p in (d, c, a, b)],
        )

    def test_spelling_variants_are_duplicates(self):
        a = os.path.join(os.sep, "a")
        llvm_config = self.llvm_config(os.pathsep.join([a, a + os.sep, a + "x"]))
        llvm_config.with_environment("PATH", [], append_path=True)
        self.assertEqual(
            llvm_config.config.environment["PATH"].split(os.pathsep),
            [self.norm(a), self.norm(a + "x")],
        )

    def test_other_variables_are_not_affected_without_append_path(self):
        llvm_config = self.llvm_config("")
        llvm_config.with_environment("X", "a%sa" % os.pathsep)
        self.assertEqual(llvm_config.config.environment["X"], "a%sa" % os.pathsep)


if __name__ == "__main__":
    unittest.main()
