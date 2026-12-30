import contextlib
import io
from pathlib import Path
import sys
import tempfile
import unittest
import zipfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
from package_github import README_DROPS, build, clean_readme


class SourcePackageTests(unittest.TestCase):
    def test_tessera_build_dependency_is_staged_and_archived(self):
        relative = Path('third_party/tessera/Tessera/Api.h')
        expected = (ROOT / relative).read_bytes()
        with tempfile.TemporaryDirectory() as temp:
            output = Path(temp) / 'package'
            with contextlib.redirect_stdout(io.StringIO()):
                build(output, overwrite=False)
            self.assertEqual((output / 'LLLayerRidge' / relative).read_bytes(), expected)
            with zipfile.ZipFile(output / 'LLLayerRidge-source.zip') as archive:
                self.assertEqual(archive.read((Path('LLLayerRidge') / relative).as_posix()), expected)


class SourceReadmeTests(unittest.TestCase):
    def test_published_tree_can_be_repackaged(self):
        text = (ROOT / 'README.md').read_text(encoding='utf-8')
        self.assertEqual(clean_readme(clean_readme(text)), clean_readme(text))

    def test_internal_links_removed_but_unknown_links_rejected(self):
        self.assertEqual(clean_readme('README\n\n' + ''.join(README_DROPS)), 'README\n\n')
        with self.assertRaises(SystemExit):
            clean_readme('[unknown](docs/unknown.md)')
        with self.assertRaises(SystemExit):
            clean_readme(README_DROPS[0] * 2)
