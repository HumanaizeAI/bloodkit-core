"""Pin failing Blood tests by source identity. Never turn logs into executable code."""
import hashlib
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path


def digest(name):
    return hashlib.sha256(name.encode()).hexdigest()


def definitions(root):
    names = set()
    for pattern in ('*.blood', 'runtime/*.blood', 'providers/*/*.blood'):
        for source in root.glob(pattern):
            if source.is_symlink():
                continue
            text = source.read_text()
            scope = re.search(r'^namespace ([\w.]+)', text, re.M)
            if scope:
                for name in re.findall(r'^test "([^"\n]+)"', text, re.M):
                    names.add(scope[1] + '.' + name)
    return names


def failures(lines, known):
    # Blood 0.0.26 prints a test header before the verdict, including for non-assert failures.
    current = None
    for line in lines:
        if line.startswith('  fail cases=') and current:
            yield current
        name, sep, _ = line.partition(' (depth ')
        current = name if sep and name in known else None


def write(path, text):
    path.parent.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=path.parent) as directory:
        tmp = Path(directory) / path.name
        tmp.write_text(text)
        tmp.replace(path)


def run(root, command):
    registry = root / 'scripts/regression-tests.json'
    cache = root / 'dist/failed-tests.txt'
    if cache.parent.is_symlink() or cache.is_symlink() or registry.is_symlink():
        return 1
    names = definitions(root)
    index = {digest(name): name for name in names}
    pinned = json.loads(registry.read_text())
    pending = set(cache.read_text().splitlines()) if cache.exists() else set()
    if (not isinstance(pinned, list) or not all(isinstance(k, str) and k in names for k in pinned)
            or not pending <= index.keys()):
        print('BKT001 missing previously failing Blood test or invalid regression index', file=sys.stderr)
        print('For a reviewed rename, commit the replacement guard and remove stale blood-tests-v1 '
              'caches for this ref in Actions > Caches before retrying.', file=sys.stderr)
        return 1

    def stream(pipe):
        for raw in pipe:
            sys.stdout.buffer.write(raw)
            sys.stdout.buffer.flush()
            yield raw.decode(errors='replace')

    with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as proc:
        for name in failures(stream(proc.stdout), names):
            pending.add(digest(name))
            write(cache, ''.join(k + '\n' for k in sorted(pending)))
        status = proc.wait()
    if status:
        return status if status > 0 else 128 - status
    updated = sorted(set(pinned) | {index[key] for key in pending})
    if updated != pinned:
        write(registry, json.dumps(updated, indent=2) + '\n')
        print('Include scripts/regression-tests.json with the fix.')
    return 0


if __name__ == '__main__':
    sys.exit(run(Path(__file__).resolve().parents[1], sys.argv[1:]))
