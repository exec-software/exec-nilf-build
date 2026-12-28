#!/usr/bin/env python3
"""Check the two artifact layouts without a compiler or package network access."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def check(builder, base):
    root = base / 'workspace'
    root.mkdir()
    stats = root.stat()
    guard = ['--workspace-root', root, '--workspace-root-identity', f'{stats.st_dev}:{stats.st_ino}']
    cache = base / 'cache'
    marker = base / 'git-invoked'
    fake_git = base / 'git'
    fake_git.write_text('#!/bin/sh\n: > "$GIT_MARKER"\nexit 2\n', encoding='utf-8')
    fake_git.chmod(0o700)
    env = dict(os.environ, PATH=str(base), GIT_MARKER=str(marker), NIL_PACKAGE_CACHE=str(cache))
    manifest = root / 'nil.project.json'
    entry = root / 'app.hvb'
    entry.touch()

    def write(**extra):
        settings = dict(schema='nil.project.v1', name='app', entry=entry.name, **extra)
        manifest.write_text(json.dumps(settings), encoding='utf-8')

    def describe(*options):
        return subprocess.run([builder, 'describe', '--format', 'json', *options], cwd=root, env=env,
                              timeout=10, capture_output=True, text=True)

    write(dependencies=[])
    for options, vm, native in [([], 'app', 'app.native'), (guard, 'app.nil', 'app')]:
        result = describe(*options)
        assert result.returncode == 0, result
        project = json.loads(result.stdout)
        assert project['vmOutput'] == str(root / 'build' / vm), project
        assert project['nilOutput'] == str(root / 'build/app.nil'), project
        assert project['nativeOutput'] == str(root / 'build' / native), project
        assert project.get('guardedNative', False) == bool(options), project

    write(dependencies=[dict(name='library', git='./library', tag='v1')])
    refused = describe(*guard)
    assert refused.returncode == 2 and 'workspace guard: package resolution' in refused.stderr, refused
    assert not marker.exists() and not cache.exists()
    assert not (root / 'nil.lock.nildata').exists() and not (root / 'build').exists()


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='nilbuild-layout-') as folder:
        check(Path(sys.argv[1]).resolve(), Path(folder).resolve())
