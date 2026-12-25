#!/usr/bin/env python3
"""Check the fast-build cache gate without building QEMU, Xcode or payloads."""
import ast
from pathlib import Path
import subprocess
import tempfile

import build_freshness as freshness

source = Path(__file__).with_name('build-app')
tree = ast.parse(source.read_text())
function = next(node for node in tree.body if isinstance(node, ast.FunctionDef)
                and node.name == 'runtime_matches_checkout')
OUTPUTS = ('qemu-system-x86_64', 'qemu-img')


class Freshness:
    current = staticmethod(freshness.current)

    @staticmethod
    def snapshot(source, component, checkout):
        inputs = freshness.manifest([('qemu', checkout)])
        return {'Schema': freshness.SCHEMA, 'Component': component,
                'Fingerprint': freshness.identity(inputs)}


namespace = {'subprocess': subprocess, 'freshness': Freshness, 'source': source}
exec(compile(ast.Module(body=[function], type_ignores=[]), str(source), 'exec'), namespace)
check = namespace['runtime_matches_checkout']

with tempfile.TemporaryDirectory(prefix='vim-runtime-receipt-') as fixture:
    checkout, runtime = Path(fixture)/'qemu', Path(fixture)/'runtime'
    checkout.mkdir()
    runtime.mkdir()
    for name in OUTPUTS:
        (runtime/name).write_text(name)

    def git(*arguments):
        return subprocess.check_output(['git', '-C', str(checkout), *arguments], text=True).strip()

    def build():
        state = Freshness.snapshot(source, 'runtime', checkout)
        return {'QEMURevision': git('rev-parse', 'HEAD:./'),
                'Freshness': freshness.seal(state, state, runtime, [runtime/name for name in OUTPUTS])}

    git('init', '-q')
    (checkout/'device.c').write_text('committed')
    git('add', '.')
    git('-c', 'user.name=Runtime Fixture', '-c', 'user.email=fixture@example.invalid',
        '-c', 'commit.gpgsign=false', 'commit', '-qm', 'fixture')
    clean = build()
    assert check(clean, checkout, runtime), 'Reuse a clean matching checkout'
    assert not check({**clean, 'QEMURevision': 'older-build'}, checkout, runtime), 'Reject stale runtime'
    assert not check({}, checkout, runtime), 'Reject missing source provenance'
    assert not check(clean, checkout/'missing', runtime), 'Reject unavailable checkout'
    (checkout/'device.c').write_text('edited')
    assert not check(clean, checkout, runtime), 'Reject a runtime older than an uncommitted edit'
    modified = build()
    assert check(modified, checkout, runtime), 'Reuse a runtime built from uncommitted edits'
    (checkout/'device.c').write_text('edited again')
    assert not check(modified, checkout, runtime), 'Reject a runtime older than the latest edit'
    (checkout/'device.c').write_text('edited')
    (checkout/'new.c').write_text('')
    assert not check(modified, checkout, runtime), 'Reject a runtime older than a new file'

print('Runtime cache checks pass: clean match, stale/missing provenance, missing checkout, uncommitted edits.')
