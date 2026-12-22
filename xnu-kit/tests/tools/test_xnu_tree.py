#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Tests for tools/xnu-tree sync and topic-named export."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
XNU_TREE = REPO / 'tools/xnu-tree'


def run_git(repo, *args):
    return subprocess.run(
        ['git', '-C', str(repo), *args],
        check=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    ).stdout


def make_commit(repo, rel_path, content, subject):
    path = repo / rel_path
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding='utf-8')
    run_git(repo, 'add', rel_path)
    run_git(repo, 'commit', '-q', '-m', subject)
    return run_git(repo, 'rev-parse', 'HEAD').strip()


def snapshot_dir(root):
    return {
        p.relative_to(root).as_posix(): p.read_bytes()
        for p in sorted(root.rglob('*'))
        if p.is_file()
    }


def init_fixture(tmp):
    base = Path(tmp)
    upstream = base / 'upstream'
    upstream.mkdir()
    run_git(upstream, 'init', '-q', '-b', 'main')
    run_git(upstream, 'config', 'user.name', 'Test User')
    run_git(upstream, 'config', 'user.email', 'test@example.invalid')
    base_sha = make_commit(upstream, 'base.txt', 'base\n', 'upstream base')

    # Build four commits on a scratch branch to generate realistic patches.
    run_git(upstream, 'checkout', '-q', '-b', 'gen')
    c_imp1 = make_commit(upstream, 'imp1.txt', 'import 1\n', 'droidvm: first import')
    c_loc1 = make_commit(upstream, 'loc1.txt', 'local 1\n', 'local: first local change')
    c_imp2 = make_commit(upstream, 'imp2.txt', 'import 2\n', 'sm8750: second import')
    c_loc2 = make_commit(upstream, 'loc2.txt', 'local 2\n', 'local: second local change')

    proj = base / 'proj'
    (proj / 'tools').mkdir(parents=True)
    shutil.copy2(XNU_TREE, proj / 'tools/xnu-tree')
    (proj / 'pins').mkdir()
    (proj / 'pins/kernel.lock.toml').write_text(
        f'[xnu]\nversion = "xnu-test"\nurl = "{upstream}"\ncommit = "{base_sha}"\n',
        encoding='utf-8',
    )

    patches = proj / 'kernel/patches/xnu-test'
    entries = [
        ('droidvm/0001-first-import.patch', c_imp1, 'SPDX-License-Identifier: APSL-2.0\n# upstream 1\n'),
        ('local/local-first-local-change.patch', c_loc1, 'SPDX-License-Identifier: APSL-2.0\n# keep custom\n'),
        ('sm8750/0002-second-import.patch', c_imp2, 'SPDX-License-Identifier: APSL-2.0\n# upstream 2\n'),
        ('local/local-second-local-change.patch', c_loc2, 'SPDX-License-Identifier: APSL-2.0\n'),
    ]
    for rel, sha, lic in entries:
        text = run_git(upstream, 'format-patch', '-1', '--stdout', '--no-signature', '--zero-commit', '--no-stat', sha)
        p = patches / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text, encoding='utf-8')
        (patches / (rel + '.license')).write_text(lic, encoding='utf-8')
    (patches / 'series').write_text(
        '# SPDX-License-Identifier: APSL-2.0\n' + ''.join(f'{rel}\n' for rel, _, _ in entries),
        encoding='utf-8',
    )

    run_git(upstream, 'checkout', '-q', 'main')
    run_git(upstream, 'branch', '-q', '-D', 'gen')
    return proj, upstream, patches, base_sha


class XnuTreeTests(unittest.TestCase):
    def run_tool(self, proj, *args):
        return subprocess.run(
            [sys.executable, str(proj / 'tools/xnu-tree'), *args],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )

    def test_sync_then_export_unchanged_is_byte_identical(self):
        with tempfile.TemporaryDirectory() as tmp:
            proj, upstream, patches, _ = init_fixture(tmp)
            before = snapshot_dir(patches)
            work = Path(tmp) / 'work'

            res = self.run_tool(proj, 'sync', str(work), '--reference', str(upstream))
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            res = self.run_tool(proj, 'export', str(work))
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

            self.assertEqual(snapshot_dir(patches), before)

    def test_insert_local_before_import_keeps_existing_and_names_by_subject(self):
        with tempfile.TemporaryDirectory() as tmp:
            proj, upstream, patches, base_sha = init_fixture(tmp)
            before = snapshot_dir(patches)
            work = Path(tmp) / 'work'

            res = self.run_tool(proj, 'sync', str(work), '--reference', str(upstream))
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            run_git(work, 'config', 'user.name', 'Test User')
            run_git(work, 'config', 'user.email', 'test@example.invalid')

            # Insert a local commit right before sm8750/0002-second-import.patch.
            commits = run_git(work, 'rev-list', '--reverse', f'{base_sha}..HEAD').split()
            self.assertEqual(len(commits), 4)
            run_git(work, 'checkout', '-q', '-B', 'work', commits[1])
            make_commit(work, 'inserted.txt', 'inserted before import\n', 'arm64: add early probe helper')
            run_git(work, 'cherry-pick', commits[2], commits[3])

            res = self.run_tool(proj, 'export', str(work))
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

            after = snapshot_dir(patches)
            new_patch = 'local/arm64-add-early-probe-helper.patch'
            self.assertIn(new_patch, after)
            self.assertIn(new_patch + '.license', after)
            for name, content in before.items():
                if name == 'series':
                    continue
                self.assertEqual(after.get(name), content, f'{name} changed unexpectedly')
            self.assertEqual(
                (patches / 'series').read_text(encoding='utf-8').splitlines(),
                [
                    '# SPDX-License-Identifier: APSL-2.0',
                    'droidvm/0001-first-import.patch',
                    'local/local-first-local-change.patch',
                    new_patch,
                    'sm8750/0002-second-import.patch',
                    'local/local-second-local-change.patch',
                ],
            )

    def test_duplicate_local_subject_fails_without_modifying_series(self):
        with tempfile.TemporaryDirectory() as tmp:
            proj, upstream, patches, _ = init_fixture(tmp)
            before = snapshot_dir(patches)
            work = Path(tmp) / 'work'

            self.assertEqual(self.run_tool(proj, 'sync', str(work), '--reference', str(upstream)).returncode, 0)
            run_git(work, 'config', 'user.name', 'Test User')
            run_git(work, 'config', 'user.email', 'test@example.invalid')
            make_commit(work, 'dup.txt', 'dup\n', 'local: second local change')

            res = self.run_tool(proj, 'export', str(work))
            self.assertNotEqual(res.returncode, 0)
            self.assertIn('duplicate local patch name', res.stderr)
            self.assertEqual(snapshot_dir(patches), before)

    def test_modified_import_fails_without_modifying_series(self):
        with tempfile.TemporaryDirectory() as tmp:
            proj, upstream, patches, base_sha = init_fixture(tmp)
            before = snapshot_dir(patches)
            work = Path(tmp) / 'work'

            self.assertEqual(self.run_tool(proj, 'sync', str(work), '--reference', str(upstream)).returncode, 0)
            run_git(work, 'config', 'user.name', 'Test User')
            run_git(work, 'config', 'user.email', 'test@example.invalid')

            commits = run_git(work, 'rev-list', '--reverse', f'{base_sha}..HEAD').split()
            run_git(work, 'checkout', '-q', '-B', 'work', commits[2])
            (work / 'imp2.txt').write_text('import 2 altered\n', encoding='utf-8')
            run_git(work, 'add', 'imp2.txt')
            run_git(work, 'commit', '--amend', '--no-edit', '-q')
            run_git(work, 'cherry-pick', commits[3])

            res = self.run_tool(proj, 'export', str(work))
            self.assertNotEqual(res.returncode, 0)
            self.assertIn('sm8750/0002-second-import.patch', res.stderr)
            self.assertEqual(snapshot_dir(patches), before)


if __name__ == '__main__':
    unittest.main()
