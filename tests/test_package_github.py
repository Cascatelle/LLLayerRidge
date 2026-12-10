from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
from package_github import README_DROPS, clean_readme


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
